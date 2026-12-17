import json
import os
import tempfile
import threading
import unittest
import urllib.request

from bridge_client import DebugBridgeClient
from telemetry_store import JsonlRecorder, TelemetryStore
from viewer_state import ViewerState
from viewer import ViewerHTTPServer


def make_log(seq, **overrides):
    record = {
        "sequence_id": seq,
        "timestamp_us": 1_000_000 + seq * 1000,
        "thread_id": 101,
        "thread_name": "main",
        "frame_serial": 10 + (seq // 2),
        "category_name": "Render",
        "level": "info",
        "text": f"message {seq}",
        "file": "render.cpp",
        "line": 42,
    }
    record.update(overrides)
    return record


def make_frame(serial, total_us=1200, slot_us=300, samples=5):
    return {
        "valid": True,
        "frame_serial": serial,
        "cpu_profile": {
            "valid": True,
            "total_us": total_us,
            "samples": samples,
            "dropped": 0,
            "slots": [{"name": "Render", "us": slot_us}, {"name": "AppTick", "us": total_us - slot_us}],
            "counts": [{"name": "Batches", "value": 12}],
        },
        "gpu_profile": {"valid": True, "passes": [{"name": "Main", "ms": 0.5}]},
        "render_health": {"valid": True, "warnings": []},
        "logs": {"valid": True, "count": 0, "logs": []},
    }


class StoreTests(unittest.TestCase):
    def test_dedupe_and_filters(self):
        store = TelemetryStore()
        self.assertTrue(store.add_log(make_log(1)))
        self.assertFalse(store.add_log(make_log(1)))
        store.add_log(make_log(2, level="warning", text="cull warning"))
        store.add_log(make_log(3, level="error", thread_id=202, thread_name="worker",
                               category_name="Vulkan", frame_serial=22, text="device lost"))
        store.add_log(make_log(4, level="debug", text="verbose detail"))

        self.assertEqual([r["sequence_id"] for r in store.filtered_logs()], [1, 2, 3, 4])
        self.assertEqual([r["sequence_id"] for r in store.filtered_logs(min_level="warning")], [2, 3])
        self.assertEqual([r["sequence_id"] for r in store.filtered_logs(category="vulk")], [3])
        self.assertEqual([r["sequence_id"] for r in store.filtered_logs(thread_id=202)], [3])
        self.assertEqual([r["sequence_id"] for r in store.filtered_logs(frame_serial=22)], [3])
        self.assertEqual([r["sequence_id"] for r in store.filtered_logs(keyword="cull")], [2])
        self.assertEqual([r["sequence_id"] for r in store.filtered_logs(after_sequence=2)], [3, 4])
        self.assertEqual([r["sequence_id"] for r in store.filtered_logs(limit=2)], [3, 4])

        summary = store.summary()
        self.assertEqual(summary["total_log_count"], 4)
        self.assertEqual(len(summary["threads"]), 2)
        self.assertIn("Vulkan", summary["categories"])

    def test_record_replay_roundtrip(self):
        store = TelemetryStore()
        for i in range(1, 6):
            store.add_log(make_log(i))
        store.update_log_status(latest_sequence=5, dropped_count=3, ring_capacity=2048)
        store.add_frame(make_frame(100, total_us=1500, slot_us=400))
        store.add_frame(make_frame(101, total_us=1700, slot_us=500))

        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "session.jsonl")
            store.export_jsonl(path)
            loaded = TelemetryStore.load_jsonl(path)
            summary = loaded.summary()
            self.assertEqual(summary["total_log_count"], 5)
            self.assertEqual(summary["frame_count"], 2)
            self.assertEqual(summary["dropped_count"], 3)
            self.assertEqual(summary["ring_capacity"], 2048)
            self.assertEqual(summary["frames"][-1]["frame_serial"], 101)
            self.assertEqual(summary["logs"][0]["text"], "message 1")

    def test_id_dictionary_and_timestamp_suppression(self):
        store = TelemetryStore()
        store.apply_dictionary({
            "seq": 3, "full": True,
            "boot_wall_time_us": 1_700_000_000_000_000,
            "files": [{"id": 1, "name": "src/render/foo.cpp"}],
            "categories": [{"id": 2, "name": "RenderCategory"}],
            "threads": [{"id": 9, "name": "render-main"}],
        })
        self.assertTrue(store.add_log({
            "sequence_id": 1, "timestamp_us": 5000, "thread_id": 9,
            "frame_serial": 7, "category_id": 2, "file_id": 1,
            "line": 42, "level": 4, "text": "id only",
        }))
        self.assertTrue(store.add_log({
            "sequence_id": 2, "timestamp_us": 0, "thread_id": 9,
            "frame_serial": 7, "category_id": 2, "file_id": 1,
            "line": 43, "level": 2, "text": "no timestamp",
        }))
        logs = store.filtered_logs()
        self.assertEqual(len(logs), 2)
        first = logs[0]
        self.assertEqual(first["file"], "src/render/foo.cpp")
        self.assertEqual(first["category_name"], "RenderCategory")
        self.assertEqual(first["thread_name"], "render-main")
        self.assertEqual(first["level"], "warning")
        self.assertEqual(first["wall_time_us"], 1_700_000_000_005_000)
        second = logs[1]
        self.assertEqual(second["level"], "info")
        self.assertEqual(second["timestamp_us"], 0)
        self.assertEqual(second["wall_time_us"], 0)

        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "id_session.jsonl")
            store.export_jsonl(path)
            loaded = TelemetryStore.load_jsonl(path)
            loaded_logs = loaded.filtered_logs()
            self.assertEqual(loaded_logs[0]["file"], "src/render/foo.cpp")
            self.assertEqual(loaded_logs[0]["category_name"], "RenderCategory")
            self.assertEqual(loaded_logs[1]["timestamp_us"], 0)
            self.assertEqual(loaded.dict_seq, 3)
            self.assertEqual(loaded.boot_wall_time_us, 1_700_000_000_000_000)

    def test_live_recorder(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "record.jsonl")
            recorder = JsonlRecorder(path, {"test": True})
            next_seq = {"value": 0}

            def transport(method, params):
                if method == "get_logs":
                    after = params.get("after_sequence", 0)
                    if after >= 3:
                        return {"valid": True, "logs": [], "next_sequence": 3,
                                "latest_sequence": 3, "dropped_count": 0, "ring_capacity": 2048}
                    records = [make_log(after + 1), make_log(after + 2)]
                    return {"valid": True, "logs": records, "next_sequence": after + 2,
                            "latest_sequence": after + 2, "dropped_count": 0, "ring_capacity": 2048}
                if method == "get_telemetry_frame":
                    return make_frame(500)
                if method == "set_log_filter":
                    return {"valid": True, "level": params.get("level"),
                            "category_id": 1, "outputter_id": 0}
                raise AssertionError(method)

            client = DebugBridgeClient(transport=transport)
            state = ViewerState(TelemetryStore(), client=client, recorder=recorder)
            state.poll_once()
            recorder.close()

            self.assertTrue(state.store.connected)
            self.assertEqual(state.store.summary()["total_log_count"], 2)
            self.assertEqual(state.store.summary()["frame_count"], 1)
            state.poll_once()
            self.assertEqual(state.store.summary()["total_log_count"], 3)
            result = state.set_filter("info", "Global")
            self.assertTrue(result["valid"])
            self.assertEqual(result["level"], "info")

            loaded = TelemetryStore.load_jsonl(path)
            # recorder was closed after the first poll; later live logs stay in-memory only
            self.assertEqual(loaded.summary()["total_log_count"], 2)
            self.assertEqual(loaded.summary()["frame_count"], 1)

    def test_live_recorder_persists_dictionary_for_replay(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "dict_record.jsonl")
            recorder = JsonlRecorder(path, {"pipe": "test-pipe"})
            dict_sent = {"value": False}

            def transport(method, params):
                if method == "get_logs":
                    after = params.get("after_sequence", 0)
                    if dict_sent["value"]:
                        return {"valid": True, "logs": [], "next_sequence": after,
                                "latest_sequence": after, "dropped_count": 0,
                                "ring_capacity": 2048,
                                "dict_delta": {"seq": 3, "full": False, "boot_wall_time_us": 0,
                                               "files": [], "categories": [], "threads": []}}
                    dict_sent["value"] = True
                    return {
                        "valid": True, "count": 1, "next_sequence": 1,
                        "latest_sequence": 1, "dropped_count": 0, "ring_capacity": 2048,
                        "dict_delta": {
                            "seq": 3, "full": True,
                            "boot_wall_time_us": 1_700_000_000_000_000,
                            "files": [{"id": 1, "name": "src/render/foo.cpp"}],
                            "categories": [{"id": 2, "name": "RenderCategory"}],
                            "threads": [{"id": 9, "name": "render-main"}],
                        },
                        "logs": [{
                            "sequence_id": 1, "timestamp_us": 5000, "thread_id": 9,
                            "frame_serial": 7, "category_id": 2, "file_id": 1,
                            "line": 42, "level": 4, "text": "id only",
                        }],
                    }
                if method == "get_telemetry_frame":
                    return make_frame(500)
                raise AssertionError(method)

            state = ViewerState(TelemetryStore(), client=DebugBridgeClient(transport=transport),
                                recorder=recorder)
            state.poll_once()
            state.close()

            loaded = TelemetryStore.load_jsonl(path)
            logs = loaded.filtered_logs()
            self.assertEqual(len(logs), 1)
            self.assertEqual(logs[0]["file"], "src/render/foo.cpp")
            self.assertEqual(logs[0]["category_name"], "RenderCategory")
            self.assertEqual(logs[0]["thread_name"], "render-main")
            self.assertEqual(logs[0]["wall_time_us"], 1_700_000_000_005_000)
            self.assertEqual(loaded.dict_seq, 3)
            self.assertEqual(loaded.boot_wall_time_us, 1_700_000_000_000_000)
            self.assertEqual(loaded.metadata.get("pipe"), "test-pipe")

    def test_http_server_snapshot_and_control(self):
        store = TelemetryStore()
        store.add_log(make_log(1))
        store.add_frame(make_frame(100))
        store.set_status(True)
        calls = []

        def transport(method, params):
            calls.append((method, params))
            return {"valid": True, "level": params["level"], "category_id": 1}

        state = ViewerState(store, client=DebugBridgeClient(transport=transport))
        server = ViewerHTTPServer(("127.0.0.1", 0), state)
        thread = threading.Thread(target=server.serve_forever, daemon=True)
        thread.start()
        port = server.server_address[1]
        try:
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/snapshot") as response:
                snapshot = json.loads(response.read().decode("utf-8"))
            self.assertEqual(snapshot["total_log_count"], 1)
            self.assertEqual(snapshot["frame_count"], 1)

            with urllib.request.urlopen(f"http://127.0.0.1:{port}/") as response:
                html = response.read().decode("utf-8")
            self.assertIn("ULRE Telemetry Viewer", html)

            request = urllib.request.Request(
                f"http://127.0.0.1:{port}/api/control",
                data=json.dumps({"level": "warning", "category": "Global"}).encode("utf-8"),
                headers={"Content-Type": "application/json"},
                method="POST")
            with urllib.request.urlopen(request) as response:
                result = json.loads(response.read().decode("utf-8"))
            self.assertTrue(result["valid"])
            self.assertEqual(calls[-1][0], "set_log_filter")
            self.assertEqual(calls[-1][1]["level"], "warning")

            with urllib.request.urlopen(f"http://127.0.0.1:{port}/api/export") as response:
                exported = response.read().decode("utf-8")
            self.assertIn('"type": "meta"', exported)
        finally:
            server.shutdown()
            server.server_close()


if __name__ == "__main__":
    unittest.main()
