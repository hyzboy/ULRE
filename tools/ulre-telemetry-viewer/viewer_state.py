"""Live polling and replay state shared by CLI and HTTP dashboard."""

import os
import threading
import time

from bridge_client import DebugBridgeClient, DebugBridgeError
from telemetry_store import JsonlRecorder, TelemetryStore


class ViewerState:
    def __init__(self, store, client=None, recorder=None, replay_mode=False,
                 poll_interval=0.5):
        self.store = store
        self.client = client
        self.recorder = recorder
        self.replay_mode = replay_mode
        self.poll_interval = poll_interval
        self.cursor = store.latest_sequence
        self._record_lock = threading.Lock()
        self._poll_lock = threading.Lock()
        self._next_frame_at = 0.0
        self._last_frame_serial = None
        self._recorded_dict_seq = -1
        self._ui_path = os.path.join(os.path.dirname(__file__), "ui.html")

    def _record_metadata(self, force=False):
        if not self.recorder:
            return
        seq = self.store.dict_seq
        if not force and seq == self._recorded_dict_seq:
            return
        metadata = self.store.metadata_snapshot()
        metadata.update(self.store.metadata)
        with self._record_lock:
            if self.recorder:
                self.recorder.write_metadata(metadata)
        self._recorded_dict_seq = seq

    def close(self):
        self._record_metadata(force=True)
        with self._record_lock:
            if self.recorder:
                self.recorder.close()

    def _record_log(self, record):
        if not self.recorder:
            return
        with self._record_lock:
            if self.recorder:
                self.recorder.write_log(record)

    def _record_frame(self, frame):
        if not self.recorder:
            return
        with self._record_lock:
            if self.recorder:
                self.recorder.write_frame(frame)

    def poll_once(self):
        if self.replay_mode or not self.client:
            return
        with self._poll_lock:
            try:
                pages = 0
                while pages < 4:
                    result = self.client.call("get_logs", {
                        "after_sequence": self.cursor,
                        "max_count": 512,
                        "known_dict_seq": self.store.dict_seq,
                    })
                    if not result.get("valid"):
                        raise DebugBridgeError(result.get("error") or "get_logs failed")
                    delta = result.get("dict_delta")
                    if isinstance(delta, dict):
                        self.store.apply_dictionary(delta)
                    logs = result.get("logs") or []
                    for rec in logs:
                        resolved = self.store.resolve_record(rec)
                        if self.store.add_log(resolved):
                            self._record_log(resolved)
                    self.store.update_log_status(
                        latest_sequence=result.get("latest_sequence"),
                        dropped_count=result.get("dropped_count"),
                        ring_capacity=result.get("ring_capacity"))
                    next_seq = int(result.get("next_sequence") or self.cursor)
                    if next_seq > self.cursor:
                        self.cursor = next_seq
                    if len(logs) < 512:
                        break
                    pages += 1

                now = time.monotonic()
                if now >= self._next_frame_at:
                    frame = self.client.call("get_telemetry_frame", {"max_count": 1})
                    if frame.get("valid"):
                        self.store.add_frame(frame)
                        self._record_frame(frame)
                        serial = frame.get("frame_serial")
                        if serial and serial != self._last_frame_serial:
                            self._last_frame_serial = serial
                    self._next_frame_at = now + max(self.poll_interval, 1.0)

                self._record_metadata()
                self.store.set_status(True, None)
                self.store.last_poll_time = time.time()
            except Exception as exc:  # noqa: BLE001 - surfaced in dashboard
                self.store.set_status(False, str(exc))

    def run_poll_loop(self, stop_event):
        while not stop_event.is_set():
            self.poll_once()
            stop_event.wait(self.poll_interval)

    def set_filter(self, level, category=None, category_id=None,
                   outputter=None, outputter_id=None):
        if self.replay_mode:
            return {"valid": False, "error": "replay is read-only"}
        if not level:
            return {"valid": False, "error": "level is required"}
        params = {"level": str(level).lower()}
        if category:
            params["category"] = category
        if category_id:
            params["category_id"] = int(category_id)
        if outputter:
            params["outputter"] = outputter
        if outputter_id:
            params["outputter_id"] = int(outputter_id)
        if not any(k in params for k in ("category", "category_id", "outputter", "outputter_id")):
            return {"valid": False, "error": "category or outputter is required"}
        try:
            return self.client.call("set_log_filter", params)
        except DebugBridgeError as exc:
            return {"valid": False, "error": str(exc)}

    def snapshot(self, **filters):
        data = self.store.summary(**filters)
        data["replay_mode"] = self.replay_mode
        data["last_poll_time"] = self.store.last_poll_time
        return data

    def html(self):
        with open(self._ui_path, "r", encoding="utf-8") as stream:
            return stream.read()
