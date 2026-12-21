import unittest

import profile_reader
from profile_reader import ProfileReaderError, poll_frames, read_frame


def make_response(session, frame, serial, revision=1):
    return {
        "valid": True,
        "schema": "ulre.profile.frame",
        "schema_version": 1,
        "dictionary": {"version": 1, "metrics": []},
        "key": {"session": session, "frame": frame},
        "serial": serial,
        "revision": revision,
        "overall": {"state": "complete", "reason": 0},
        "sources": [],
    }


class ProfileReaderTests(unittest.TestCase):
    def test_selector_requires_key_and_valid_revision(self):
        with self.assertRaises(ProfileReaderError):
            profile_reader.build_selector(0, 1)
        with self.assertRaises(ProfileReaderError):
            profile_reader.build_selector(1, 1, 0)

    def test_read_validates_schema_and_forwards_revision(self):
        calls = []

        def engine(method, params):
            calls.append((method, params))
            return make_response(1, 2, 10, revision=3)

        value = read_frame(engine, 1, 2, 3)
        self.assertEqual(calls, [("get_profile_frame", {"session": 1, "frame": 2, "revision": 3})])
        self.assertEqual(value["revision"], 3)

    def test_invalid_response_is_an_error_not_latest_fallback(self):
        def engine(method, params):
            return {"valid": False, "error": "frame_or_revision_not_found"}

        with self.assertRaises(ProfileReaderError):
            read_frame(engine, 1, 2)

    def test_poll_reports_serial_gap(self):
        serials = iter([10, 13])

        def engine(method, params):
            return make_response(params["session"], params["frame"], next(serials))

        results = list(poll_frames(engine, 7, 20, 2))
        self.assertEqual(len(results), 2)
        self.assertEqual(results[0][1], [])
        self.assertEqual(results[1][1], [{"after": 10, "before": 13}])


if __name__ == "__main__":
    unittest.main()
