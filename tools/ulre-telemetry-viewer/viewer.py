#!/usr/bin/env python3
"""ULRE telemetry viewer: live/replay log + frame profile dashboard."""

import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
import tempfile
import threading
import urllib.parse

from bridge_client import DebugBridgeClient, DEFAULT_PIPE
from telemetry_store import JsonlRecorder, TelemetryStore
from viewer_state import ViewerState


class ViewerHTTPServer(ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, address, state):
        self.state = state
        super().__init__(address, ViewerRequestHandler)


class ViewerRequestHandler(BaseHTTPRequestHandler):
    server_version = "UlreTelemetryViewer/1.0"

    def log_message(self, fmt, *args):  # quiet default HTTP logging
        return

    @property
    def state(self):
        return self.server.state

    def _send(self, status, body, content_type="application/json; charset=utf-8",
              extra_headers=None):
        if isinstance(body, str):
            body = body.encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", content_type)
        self.send_header("Content-Length", str(len(body)))
        self.send_header("Cache-Control", "no-store")
        for key, value in (extra_headers or {}).items():
            self.send_header(key, value)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        parsed = urllib.parse.urlparse(self.path)
        path = parsed.path
        if path in ("/", "/index.html"):
            self._send(200, self.state.html(), "text/html; charset=utf-8")
            return
        if path == "/api/snapshot":
            query = urllib.parse.parse_qs(parsed.query)
            def first(name, default=None):
                values = query.get(name)
                return values[0] if values else default
            try:
                snapshot = self.state.snapshot(
                    min_level=first("min_level", "verbose"),
                    category=first("category"),
                    thread_id=first("thread_id"),
                    frame_serial=first("frame_serial"),
                    keyword=first("keyword"),
                    after_sequence=first("after_sequence"),
                    limit=int(first("limit", "500") or 500))
            except Exception as exc:  # noqa: BLE001
                snapshot = {"valid": False, "error": str(exc)}
            self._send(200, json.dumps(snapshot, ensure_ascii=False))
            return
        if path == "/api/export":
            try:
                fd, temp_path = tempfile.mkstemp(suffix=".jsonl")
                os.close(fd)
                self.state.store.export_jsonl(temp_path)
                with open(temp_path, "r", encoding="utf-8") as stream:
                    text = stream.read()
                os.unlink(temp_path)
                self._send(200, text, "application/x-ndjson; charset=utf-8",
                           {"Content-Disposition": 'attachment; filename="ulre-telemetry.jsonl"'})
            except Exception as exc:  # noqa: BLE001
                self._send(500, json.dumps({"valid": False, "error": str(exc)}))
            return
        self._send(404, json.dumps({"valid": False, "error": "not found"}))

    def do_POST(self):
        parsed = urllib.parse.urlparse(self.path)
        if parsed.path != "/api/control":
            self._send(404, json.dumps({"valid": False, "error": "not found"}))
            return
        try:
            length = int(self.headers.get("Content-Length", "0") or 0)
            payload = json.loads(self.rfile.read(length).decode("utf-8") or "{}")
            result = self.state.set_filter(
                payload.get("level"),
                payload.get("category"),
                payload.get("category_id"),
                payload.get("outputter"),
                payload.get("outputter_id"))
        except Exception as exc:  # noqa: BLE001
            result = {"valid": False, "error": str(exc)}
        self._send(200, json.dumps(result, ensure_ascii=False))


def create_argument_parser():
    parser = argparse.ArgumentParser(
        description="ULRE structured log / frame profile viewer (live named pipe or JSONL replay)")
    parser.add_argument("--pipe", default=DEFAULT_PIPE, help="DebugBridge named pipe")
    parser.add_argument("--replay", help="offline JSONL session file (read-only)")
    parser.add_argument("--record", help="record live session to JSONL")
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8765,
                        help="HTTP dashboard port (0 = ephemeral; default 8765)")
    parser.add_argument("--poll-seconds", type=float, default=0.5)
    parser.add_argument("--once", action="store_true",
                        help="collect/load one snapshot as JSON and exit without HTTP server")
    parser.add_argument("--limit", type=int, default=500)
    return parser


def build_state(args):
    recorder = None
    if args.replay:
        store = TelemetryStore.load_jsonl(args.replay)
        return ViewerState(store, replay_mode=True)
    if args.record:
        recorder = JsonlRecorder(args.record, {"pipe": args.pipe})
    client = DebugBridgeClient(args.pipe)
    store = TelemetryStore()
    return ViewerState(store, client=client, recorder=recorder,
                       replay_mode=False, poll_interval=args.poll_seconds)


def run_server(state, host, port):
    server = ViewerHTTPServer((host, port), state)
    actual_port = server.server_address[1]
    print(f"ULRE telemetry viewer: http://{host}:{actual_port}/", flush=True)
    if state.replay_mode:
        print("Mode: replay (read-only)", flush=True)
    else:
        print("Mode: live", flush=True)
    try:
        server.serve_forever()
    finally:
        server.server_close()


def main(argv=None):
    args = create_argument_parser().parse_args(argv)
    if args.poll_seconds < 0.05:
        args.poll_seconds = 0.05
    state = build_state(args)
    stop_event = threading.Event()
    poll_thread = None

    if args.once:
        if not state.replay_mode:
            state.poll_once()
        print(json.dumps(state.snapshot(limit=args.limit), ensure_ascii=False, indent=2))
        if state.recorder:
            state.recorder.close()
        return 0

    if not state.replay_mode:
        poll_thread = threading.Thread(target=state.run_poll_loop, args=(stop_event,),
                                       name="ulre-telemetry-poller", daemon=True)
        poll_thread.start()
    try:
        run_server(state, args.host, args.port)
    except KeyboardInterrupt:
        pass
    finally:
        stop_event.set()
        if poll_thread:
            poll_thread.join(timeout=2.0)
        if state.recorder:
            state.recorder.close()
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
