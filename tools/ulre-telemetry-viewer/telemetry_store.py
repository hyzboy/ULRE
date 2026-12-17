"""Thread-safe session store for ULRE telemetry viewer."""

from collections import deque
import json
import threading

LEVELS = ("verbose", "debug", "info", "notice", "warning", "error", "fatal")
LEVEL_RANK = {name: index for index, name in enumerate(LEVELS)}


def level_rank(name):
    return LEVEL_RANK.get(str(name or "verbose").lower(), 0)


def _int_or_none(value):
    if value is None or value == "":
        return None
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


class JsonlRecorder:
    def __init__(self, path, metadata=None):
        self._file = open(path, "w", encoding="utf-8", newline="\n")
        self.write({"type": "meta", "version": 1, "metadata": metadata or {}})

    def write(self, entry):
        self._file.write(json.dumps(entry, ensure_ascii=False) + "\n")
        self._file.flush()

    def write_metadata(self, metadata):
        self.write({"type": "meta", "version": 1, "metadata": metadata or {}})

    def write_log(self, record):
        self.write({"type": "log", "record": record})

    def write_frame(self, frame):
        self.write({"type": "frame", "record": frame})

    def close(self):
        if self._file:
            self._file.close()
            self._file = None


class TelemetryStore:
    def __init__(self, max_logs=20000, max_frames=600):
        self.max_logs = max_logs
        self.max_frames = max_frames
        self._lock = threading.RLock()
        self._logs = []
        self._log_sequences = set()
        self._frames = deque(maxlen=max_frames)
        self.metadata = {}
        self.latest_sequence = 0
        self.dropped_count = 0
        self.ring_capacity = 0
        self.connected = False
        self.last_error = None
        self.last_poll_time = 0.0
        self.dict_seq = 0
        self.boot_wall_time_us = 0
        self.files = {}
        self.categories = {}
        self.threads = {}

    def apply_dictionary(self, delta):
        """Apply a dict_delta from DebugBridge (or a legacy snapshot)."""
        if not isinstance(delta, dict):
            return
        with self._lock:
            if delta.get("full"):
                self.files = {}
                self.categories = {}
                self.threads = {}
                self.dict_seq = 0
            for entry in delta.get("files") or []:
                if isinstance(entry, dict) and entry.get("id") is not None:
                    self.files[int(entry["id"])] = str(entry.get("name") or "")
            for entry in delta.get("categories") or []:
                if isinstance(entry, dict) and entry.get("id") is not None:
                    self.categories[int(entry["id"])] = str(entry.get("name") or "")
            for entry in delta.get("threads") or []:
                if isinstance(entry, dict) and entry.get("id") is not None:
                    self.threads[int(entry["id"])] = str(entry.get("name") or "")
            if delta.get("seq") is not None:
                self.dict_seq = int(delta["seq"])
            if delta.get("boot_wall_time_us") is not None:
                self.boot_wall_time_us = int(delta["boot_wall_time_us"])

    def snapshot_dictionary(self):
        with self._lock:
            return {
                "seq": self.dict_seq,
                "boot_wall_time_us": self.boot_wall_time_us,
                "files": [{"id": k, "name": v} for k, v in sorted(self.files.items())],
                "categories": [{"id": k, "name": v} for k, v in sorted(self.categories.items())],
                "threads": [{"id": k, "name": v} for k, v in sorted(self.threads.items())],
            }

    def resolve_record(self, record):
        """Return a record with IDs resolved to display text where possible."""
        if not isinstance(record, dict):
            return record
        resolved = dict(record)
        with self._lock:
            file_id = _int_or_none(resolved.get("file_id"))
            if file_id and not resolved.get("file"):
                resolved["file"] = self.files.get(file_id, "")
            category_id = _int_or_none(resolved.get("category_id"))
            if category_id and not resolved.get("category_name"):
                resolved["category_name"] = self.categories.get(category_id, "")
            thread_id = _int_or_none(resolved.get("thread_id"))
            if thread_id is not None and not resolved.get("thread_name"):
                resolved["thread_name"] = self.threads.get(thread_id, "")
            if not resolved.get("thread_name") and thread_id is not None:
                resolved["thread_name"] = f"thread {thread_id}"
            level = resolved.get("level")
            if isinstance(level, int):
                resolved["level"] = LEVELS[level] if 0 <= level < len(LEVELS) else "info"
            elif isinstance(level, str):
                resolved["level"] = level.lower()
            else:
                resolved["level"] = "info"
            timestamp_us = _int_or_none(resolved.get("timestamp_us")) or 0
            resolved["timestamp_us"] = timestamp_us
            boot_wall = self.boot_wall_time_us
            if timestamp_us > 0 and boot_wall > 0:
                resolved["wall_time_us"] = boot_wall + timestamp_us
            elif not resolved.get("wall_time_us"):
                resolved["wall_time_us"] = 0
        return resolved

    def add_log(self, record):
        if not isinstance(record, dict):
            return False
        seq = _int_or_none(record.get("sequence_id"))
        if seq is None:
            return False
        resolved = self.resolve_record(record)
        with self._lock:
            if seq in self._log_sequences:
                return False
            self._logs.append(resolved)
            self._log_sequences.add(seq)
            if len(self._logs) > self.max_logs:
                old = self._logs.pop(0)
                self._log_sequences.discard(old.get("sequence_id"))
            if seq > self.latest_sequence:
                self.latest_sequence = seq
            return True

    def update_log_status(self, latest_sequence=None, dropped_count=None,
                          ring_capacity=None):
        with self._lock:
            if latest_sequence is not None and latest_sequence > self.latest_sequence:
                self.latest_sequence = int(latest_sequence)
            if dropped_count is not None:
                self.dropped_count = int(dropped_count)
            if ring_capacity is not None:
                self.ring_capacity = int(ring_capacity)

    def add_frame(self, frame):
        if not isinstance(frame, dict) or not frame.get("valid", False):
            return False
        with self._lock:
            self._frames.append(frame)
            return True

    def set_status(self, connected, error=None):
        with self._lock:
            self.connected = bool(connected)
            self.last_error = error

    def filtered_logs(self, min_level=None, category=None, thread_id=None,
                      frame_serial=None, keyword=None, after_sequence=None,
                      limit=500):
        min_rank = level_rank(min_level)
        category_text = (category or "").strip().lower()
        keyword_text = (keyword or "").strip().lower()
        thread_value = _int_or_none(thread_id)
        frame_value = _int_or_none(frame_serial)
        after_value = _int_or_none(after_sequence)
        max_count = max(1, min(int(limit or 500), 5000))

        with self._lock:
            result = []
            for rec in self._logs:
                seq = _int_or_none(rec.get("sequence_id")) or 0
                if after_value is not None and seq <= after_value:
                    continue
                if level_rank(rec.get("level")) < min_rank:
                    continue
                if category_text:
                    cat_name = str(rec.get("category_name") or rec.get("category") or "").lower()
                    if category_text not in cat_name:
                        continue
                if thread_value is not None and thread_value != 0 \
                        and _int_or_none(rec.get("thread_id")) != thread_value:
                    continue
                if frame_value is not None and frame_value != -1 \
                        and _int_or_none(rec.get("frame_serial")) != frame_value:
                    continue
                if keyword_text:
                    haystack = " ".join(str(rec.get(k, "")) for k in
                                        ("text", "category_name", "file", "thread_name")).lower()
                    if keyword_text not in haystack:
                        continue
                result.append(rec)
            if len(result) > max_count:
                result = result[-max_count:]
            return list(result)

    def summary(self, **filters):
        logs = self.filtered_logs(**filters)
        with self._lock:
            frames = list(self._frames)
            thread_data = {}
            for rec in self._logs:
                tid = _int_or_none(rec.get("thread_id")) or 0
                item = thread_data.setdefault(tid, {
                    "thread_id": tid,
                    "thread_name": rec.get("thread_name") or "",
                    "count": 0,
                    "first_timestamp_us": rec.get("timestamp_us", 0) or 0,
                    "last_timestamp_us": rec.get("timestamp_us", 0) or 0,
                    "levels": {},
                })
                if not item["thread_name"] and rec.get("thread_name"):
                    item["thread_name"] = rec["thread_name"]
                item["count"] += 1
                ts = rec.get("timestamp_us", 0) or 0
                item["first_timestamp_us"] = min(item["first_timestamp_us"], ts) \
                    if item["first_timestamp_us"] else ts
                item["last_timestamp_us"] = max(item["last_timestamp_us"], ts)
                level = rec.get("level") or "info"
                item["levels"][level] = item["levels"].get(level, 0) + 1
            threads = sorted(thread_data.values(), key=lambda x: x["thread_id"])
            categories = sorted({
                str(rec.get("category_name") or "") for rec in self._logs
                if rec.get("category_name")
            })
            health = None
            gpu_profile = None
            if frames:
                health = frames[-1].get("render_health")
                gpu_profile = frames[-1].get("gpu_profile")
            return {
                "connected": self.connected,
                "error": self.last_error,
                "latest_sequence": self.latest_sequence,
                "dropped_count": self.dropped_count,
                "ring_capacity": self.ring_capacity,
                "total_log_count": len(self._logs),
                "log_count": len(logs),
                "frame_count": len(frames),
                "dict_seq": self.dict_seq,
                "boot_wall_time_us": self.boot_wall_time_us,
                "logs": logs,
                "threads": threads,
                "categories": categories,
                "frames": frames[-240:],
                "health": health,
                "gpu_profile": gpu_profile,
            }

    def metadata_snapshot(self):
        with self._lock:
            meta = {"latest_sequence": self.latest_sequence,
                    "dropped_count": self.dropped_count,
                    "ring_capacity": self.ring_capacity,
                    "dict_seq": self.dict_seq,
                    "boot_wall_time_us": self.boot_wall_time_us,
                    "dictionary": self.snapshot_dictionary()}
        return meta

    def export_jsonl(self, path):
        with self._lock:
            logs = list(self._logs)
            frames = list(self._frames)
        meta = self.metadata_snapshot()
        recorder = JsonlRecorder(path, meta)
        try:
            for rec in logs:
                recorder.write_log(rec)
            for frame in frames:
                recorder.write_frame(frame)
        finally:
            recorder.close()

    @classmethod
    def load_jsonl(cls, path):
        store = cls()
        with open(path, "r", encoding="utf-8") as stream:
            for line_no, line in enumerate(stream, 1):
                line = line.strip()
                if not line:
                    continue
                try:
                    entry = json.loads(line)
                except json.JSONDecodeError as exc:
                    raise ValueError(f"{path}:{line_no}: {exc}") from exc
                if not isinstance(entry, dict):
                    continue
                kind = entry.get("type")
                if kind == "meta":
                    meta = entry.get("metadata") or {}
                    if isinstance(meta, dict):
                        store.metadata.update(meta)
                        if "dropped_count" in meta:
                            store.dropped_count = int(meta.get("dropped_count") or 0)
                        if "ring_capacity" in meta:
                            store.ring_capacity = int(meta.get("ring_capacity") or 0)
                        if "latest_sequence" in meta:
                            store.latest_sequence = max(
                                store.latest_sequence,
                                int(meta.get("latest_sequence") or 0))
                        dictionary = meta.get("dictionary")
                        if isinstance(dictionary, dict):
                            full = dict(dictionary)
                            full["full"] = True
                            store.apply_dictionary(full)
                elif kind == "dict":
                    store.apply_dictionary(entry.get("delta"))
                elif kind == "log":
                    store.add_log(entry.get("record"))
                elif kind == "frame":
                    store.add_frame(entry.get("record"))
        store.set_status(True, None)
        return store
