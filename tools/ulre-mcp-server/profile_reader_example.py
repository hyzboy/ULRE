"""Runnable read-only unified profiling reader example.

Polls a bounded frame range through the in-process debug bridge, prints revision,
serial gaps and metric dictionary summary, and exits. It does not create a GUI.
"""

import argparse
import json
import sys

import mcp_server
from profile_reader import ProfileReaderError, poll_frames


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--session", type=int, required=True)
    parser.add_argument("--start-frame", type=int, required=True)
    parser.add_argument("--count", type=int, default=1)
    parser.add_argument("--revision", type=int, default=None)
    args = parser.parse_args(argv)

    try:
        for value, gaps in poll_frames(
                mcp_server.call_engine, args.session, args.start_frame,
                args.count, args.revision):
            summary = {
                "key": value["key"],
                "serial": value["serial"],
                "revision": value["revision"],
                "overall": value["overall"],
                "source_states": [source["status"]["state"] for source in value["sources"]],
                "dictionary_version": value["dictionary"]["version"],
                "metric_count": len(value["dictionary"]["metrics"]),
                "gaps": gaps,
            }
            print(json.dumps(summary, ensure_ascii=False))
    except (ProfileReaderError, OSError) as exc:
        print(json.dumps({"valid": False, "error": str(exc)}, ensure_ascii=False),
              file=sys.stderr)
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
