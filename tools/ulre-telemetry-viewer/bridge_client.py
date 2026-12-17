"""Named-pipe JSON-RPC client for ULRE DebugBridge."""

import json
import os
import queue
import threading
import time

DEFAULT_PIPE = r"\\.\pipe\ulre_render_debug"
MAX_REQUEST = 1024 * 1024 - 1
MAX_RESPONSE = 1024 * 1024


class DebugBridgeError(RuntimeError):
    pass


class DebugBridgeClient:
    """Synchronous RPC client with reconnect-friendly one-request-per-call pipes.

    ``transport`` may be supplied for tests: a callable ``(method, params) -> result``.
    """

    def __init__(self, pipe_name=DEFAULT_PIPE, timeout=3.0, transport=None):
        self.pipe_name = pipe_name
        self.timeout = timeout
        self.transport = transport
        self.last_error = None

    def _open_pipe(self):
        if os.name != "nt":
            raise DebugBridgeError("ULRE named pipe is available on Windows only")
        deadline = time.monotonic() + 2.0
        while True:
            try:
                return open(self.pipe_name, "r+b", buffering=0)
            except OSError as exc:
                code = getattr(exc, "winerror", None)
                if code not in (2, 231) and not (code is None and exc.errno in (2, 22)):
                    raise DebugBridgeError(str(exc)) from exc
                if time.monotonic() >= deadline:
                    raise DebugBridgeError(str(exc)) from exc
                time.sleep(0.01)

    def _call_once(self, method, params):
        if self.transport is not None:
            result = self.transport(method, params)
            if not isinstance(result, dict):
                raise DebugBridgeError("Invalid bridge result")
            return result

        payload = {"jsonrpc": "2.0", "id": 1, "method": method}
        if params:
            payload["params"] = params
        request = json.dumps(payload, ensure_ascii=False).encode("utf-8")
        if len(request) > MAX_REQUEST:
            raise DebugBridgeError("ULRE bridge request exceeds the size limit")
        try:
            with self._open_pipe() as pipe:
                if pipe.write(request) != len(request):
                    raise DebugBridgeError("Incomplete ULRE bridge request")
                chunks = bytearray()
                while len(chunks) < MAX_RESPONSE:
                    data = pipe.read(min(4096, MAX_RESPONSE - len(chunks)))
                    if not data:
                        break
                    chunks.extend(data)
                    try:
                        envelope = json.loads(chunks)
                    except (json.JSONDecodeError, UnicodeDecodeError):
                        continue
                    if not isinstance(envelope, dict) or envelope.get("id") != 1:
                        raise DebugBridgeError("Invalid ULRE bridge response ID")
                    if "error" in envelope:
                        detail = envelope["error"]
                        raise DebugBridgeError(f"ULRE bridge RPC error: {detail}")
                    result = envelope.get("result")
                    if not isinstance(result, dict):
                        raise DebugBridgeError("Invalid ULRE bridge result")
                    return result
        except OSError as exc:
            raise DebugBridgeError(f"ULRE bridge unavailable: {exc}") from exc
        raise DebugBridgeError("Incomplete or oversized ULRE bridge response")

    def call(self, method, params=None):
        box = queue.Queue(maxsize=1)

        def worker():
            try:
                box.put_nowait(("ok", self._call_once(method, params)))
            except BaseException as exc:  # noqa: BLE001 - propagated to caller
                box.put_nowait(("err", exc))

        thread = threading.Thread(target=worker, name="ulre-telemetry-rpc", daemon=True)
        thread.start()
        thread.join(self.timeout)
        if thread.is_alive():
            self.last_error = f"timeout after {self.timeout:.1f}s"
            raise DebugBridgeError(self.last_error)
        try:
            status, value = box.get_nowait()
        except queue.Empty as exc:
            raise DebugBridgeError("ULRE bridge call failed") from exc
        if status == "err":
            self.last_error = str(value)
            raise value if isinstance(value, DebugBridgeError) else DebugBridgeError(str(value))
        self.last_error = None
        return value
