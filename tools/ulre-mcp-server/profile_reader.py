"""Read-only client helpers for the versioned unified profiling frame protocol."""

SCHEMA = "ulre.profile.frame"
SCHEMA_VERSION = 1


class ProfileReaderError(RuntimeError):
    pass


def build_selector(session, frame, revision=None):
    if not isinstance(session, int) or session <= 0:
        raise ProfileReaderError("session must be a positive integer")
    if not isinstance(frame, int) or frame <= 0:
        raise ProfileReaderError("frame must be a positive integer")
    selector = {"session": session, "frame": frame}
    if revision is not None:
        if not isinstance(revision, int) or revision <= 0:
            raise ProfileReaderError("revision must be a positive integer")
        selector["revision"] = revision
    return selector


def read_frame(call_engine, session, frame, revision=None):
    response = call_engine("get_profile_frame", build_selector(session, frame, revision))
    if not isinstance(response, dict) or not response.get("valid"):
        error = response.get("error", "unknown_error") if isinstance(response, dict) else "invalid_response"
        raise ProfileReaderError(str(error))
    if response.get("schema") != SCHEMA or response.get("schema_version") != SCHEMA_VERSION:
        raise ProfileReaderError("unsupported profile frame schema")
    dictionary = response.get("dictionary")
    if not isinstance(dictionary, dict) or not isinstance(dictionary.get("metrics"), list):
        raise ProfileReaderError("missing metric dictionary")
    return response


def poll_frames(call_engine, session, start_frame, count, revision=None):
    if not isinstance(start_frame, int) or start_frame <= 0:
        raise ProfileReaderError("start_frame must be a positive integer")
    if not isinstance(count, int) or count <= 0:
        raise ProfileReaderError("count must be a positive integer")

    previous_serial = None
    gaps = []
    for frame in range(start_frame, start_frame + count):
        value = read_frame(call_engine, session, frame, revision)
        serial = value.get("serial")
        if isinstance(serial, int):
            if previous_serial is not None and serial != previous_serial + 1:
                gaps.append({"after": previous_serial, "before": serial})
            previous_serial = serial
        yield value, list(gaps)
