"""捕获组（ulre.capture_group.v1）离线回归：清单核对、三态判定、MCP 协议契约。

不依赖运行中的引擎：全部用例用合成清单验证分析器与 MCP 层的语义，
包括「证据不足只能 UNKNOWN，不能伪造 PASS」这条硬约束。
"""

import json
import tempfile
import unittest
from pathlib import Path

import capture_manifest
import mcp_server

GROUP_ID = "group_1700000000000000_7"


def build_member(root, name, *, attachment=None, index=0, request_id=7, target_id=3,
                 frame_id=11, group_id=GROUP_ID, vk_format=37, width=2, height=2,
                 row_pitch=None, byte_count=None, source="offscreen", **overrides):
    """按引擎实际写出的字段形状合成一份 ulre.capture.v1 成员清单与其数据文件。"""
    layout = capture_manifest.VK_FORMAT_LAYOUTS.get(vk_format)
    if layout is None:
        encoding, kind, color_space, pixel_size = "rgba32uint", "color", "unknown", 16
    else:
        encoding, kind, color_space = layout
        pixel_size = capture_manifest.PIXEL_SIZES[encoding]
    attachment = attachment or kind
    row_pitch = row_pitch or width * pixel_size
    byte_count = byte_count or row_pitch * height
    data_file = name + ".raw"
    manifest = {
        "schema": "ulre.capture.v1",
        "request_id": request_id,
        "target_id": target_id,
        "frame_id": frame_id,
        "device": None,
        "source": source,
        "attachment": attachment,
        "capture_id": data_file,
        "data_file": data_file,
        "width": width,
        "height": height,
        "vk_format": vk_format,
        "encoding": encoding,
        "color_space": color_space,
        "byte_order": "little",
        "samples": 1,
        "mip": 0,
        "layer": 0,
        "pixel_size": pixel_size,
        "row_pitch": row_pitch,
        "byte_count": byte_count,
        "mask": "unavailable",
        "viewport": None,
        "camera_status": "unavailable",
        "camera": None,
    }
    if index:
        manifest["attachment_index"] = index
    manifest["capture_group_id"] = group_id
    if layout is None:
        manifest["channel_semantics"] = ["entity_index", "entity_generation",
                                        "part_row", "meshlet_descriptor_row"]
    if attachment == "depth":
        manifest["copy_aspect"] = "depth"
        manifest["clear_depth"] = 1.0
    manifest.update(overrides)
    root = Path(root)
    (root / (name + ".json")).write_text(json.dumps(manifest), encoding="utf-8")
    (root / data_file).write_bytes(bytes(byte_count))
    member = {
        "attachment": attachment,
        "index": index,
        "published": True,
        "data_file": data_file,
        "metadata_file": name + ".json",
        "vk_format": vk_format,
        "width": manifest["width"],
        "height": manifest["height"],
        "pixel_size": manifest["pixel_size"],
        "row_pitch": manifest["row_pitch"],
        "byte_count": manifest["byte_count"],
    }
    if attachment == "depth":
        member["copy_aspect"] = "depth"
    return member


def build_group(root, members, **overrides):
    group = {
        "schema": capture_manifest.GROUP_SCHEMA,
        "request_id": 7,
        "target_id": 3,
        "target_generation": 1,
        "frame_id": 11,
        "capture_group_id": GROUP_ID,
        "same_frame": True,
        "source_world_id": 4,
        "source_frame_serial": 11,
        "submission_serial": 6,
        "source": "offscreen",
        "device": None,
        "member_count": len(members),
        "members": members,
    }
    group.update(overrides)
    path = Path(root) / (GROUP_ID + ".json")
    path.write_text(json.dumps(group), encoding="utf-8")
    return path


def check_of(result, name):
    return next(item for item in result["checks"] if item["name"] == name)


class CaptureGroupManifestTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.root = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def analyze(self, members=None, **overrides):
        if members is None:
            members = [
                build_member(self.root, "color0", index=0, vk_format=43),
                build_member(self.root, "color1", index=1, vk_format=109),
                build_member(self.root, "depth", attachment="depth", vk_format=125),
            ]
        return capture_manifest.analyze_capture_group(
            build_group(self.root, members, **overrides))

    def test_valid_group_passes_without_decoding_pixels(self):
        result = self.analyze()
        self.assertEqual(result["schema_version"], capture_manifest.GROUP_ANALYSIS_SCHEMA)
        self.assertEqual(result["verdict"], "PASS", result["checks"])
        self.assertFalse(result["pixel_data_decoded"])
        self.assertEqual([entry["label"] for entry in result["members"]],
                         ["color0", "color1", "depth"])
        self.assertEqual([entry["interpretation"] for entry in result["members"]],
                         ["color", "color", "depth"])
        self.assertEqual(result["members"][1]["color_space"], "linear")
        self.assertEqual(result["group"]["submission_serial"], 6)
        self.assertEqual(result["group"]["target_generation"], 1)

    def test_member_count_mismatch_is_fail(self):
        result = self.analyze(members=[build_member(self.root, "color0")], member_count=3)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertEqual(result["checks"][0]["name"], "group_structure")
        self.assertIn("member_count", result["error"])

    def test_unpublished_member_is_fail(self):
        member = build_member(self.root, "color0")
        member["published"] = False
        member["error"] = "readback_timeout"
        result = self.analyze(members=[member])
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("was not published", result["error"])
        self.assertIn("readback_timeout", result["error"])

    def test_truncated_member_data_is_fail(self):
        member = build_member(self.root, "color0")
        (self.root / member["data_file"]).write_bytes(b"short")
        result = self.analyze(members=[member])
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("size does not match", result["error"])

    def test_member_group_id_mismatch_is_fail(self):
        result = self.analyze(members=[build_member(self.root, "color0", group_id="group_other")])
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("another capture group", result["error"])

    def test_missing_frozen_identity_is_fail(self):
        path = build_group(self.root, [build_member(self.root, "color0")])
        group = json.loads(path.read_text(encoding="utf-8"))
        group.pop("submission_serial")
        path.write_text(json.dumps(group), encoding="utf-8")
        result = capture_manifest.analyze_capture_group(path)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertEqual(check_of(result, "frame_identity")["status"], "fail")
        self.assertIsNone(result["group"]["submission_serial"])

    def test_unknown_group_schema_is_unknown(self):
        member = build_member(self.root, "color0")
        result = self.analyze(members=[member], schema="ulre.capture_group.v2")
        self.assertEqual(result["verdict"], "UNKNOWN")
        self.assertEqual(result["checks"][0]["name"], "group_schema")
        self.assertIn("ulre.capture_group.v2", result["error"])

    def test_legacy_single_capture_manifest_is_not_a_group(self):
        path = build_group(self.root, [build_member(self.root, "color0")],
                           schema="ulre.capture.v1")
        with self.assertRaises(capture_manifest.UnsupportedGroupSchema):
            capture_manifest.load_group_manifest(path)

    def test_unsupported_member_manifest_schema_is_fail(self):
        member = build_member(self.root, "color0")
        (self.root / member["metadata_file"]).write_text(
            json.dumps({"schema": "ulre.capture.v0"}), encoding="utf-8")
        result = self.analyze(members=[member])
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("Unsupported capture manifest schema", result["error"])

    def test_oversized_group_manifest_is_rejected(self):
        path = build_group(self.root, [build_member(self.root, "color0")],
                           pad="x" * (capture_manifest.MAX_MANIFEST_BYTES + 8))
        result = capture_manifest.analyze_capture_group(path)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("size limit", result["error"])
        with self.assertRaises(ValueError):
            capture_manifest.load_group_manifest(path)

    def test_duplicate_attachment_member_is_fail(self):
        depth = build_member(self.root, "depth", attachment="depth", vk_format=125)
        result = self.analyze(members=[build_member(self.root, "color0"), depth, dict(depth)])
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("duplicate attachment", result["error"])

    def test_color_index_out_of_range_is_fail(self):
        result = self.analyze(members=[build_member(self.root, "color9", index=9)])
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("out of range", result["error"])

    def test_depth_member_index_must_be_zero(self):
        member = build_member(self.root, "depth", attachment="depth", vk_format=125)
        member["index"] = 1
        result = self.analyze(members=[member])
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("depth member index", result["error"])

    def test_member_manifest_disagreement_is_fail(self):
        member = build_member(self.root, "color0")
        member["byte_count"] = member["byte_count"] + 4
        result = self.analyze(members=[member])
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("disagrees", result["error"])

    def test_attachment_extent_conflict_is_fail(self):
        members = [build_member(self.root, "color0"),
                   build_member(self.root, "color1", index=1, vk_format=109, width=4)]
        result = self.analyze(members=members)
        self.assertEqual(result["verdict"], "FAIL")
        self.assertEqual(check_of(result, "attachment_extent")["status"], "fail")

    def test_single_member_group_is_unknown(self):
        result = self.analyze(members=[build_member(self.root, "color0")])
        self.assertEqual(result["verdict"], "UNKNOWN", result["checks"])
        self.assertEqual(check_of(result, "multi_attachment")["status"], "unknown")

    def test_integer_identity_member_is_never_decoded_as_color(self):
        members = [
            build_member(self.root, "color0", vk_format=43),
            build_member(self.root, "color2", index=2, vk_format=25),
            build_member(self.root, "depth", attachment="depth", vk_format=125),
        ]
        result = self.analyze(members=members)
        # 身份附件的数值语义未被验证，整组只能给 UNKNOWN
        self.assertEqual(result["verdict"], "UNKNOWN", result["checks"])
        identity = [entry for entry in result["members"] if entry["index"] == 2][0]
        self.assertEqual(identity["interpretation"], "integer_identity")
        self.assertFalse(identity["pixel_data_decoded"])
        self.assertFalse(identity["decoded_as_color"])
        self.assertEqual(identity["channel_semantics"][0], "entity_index")
        self.assertEqual(check_of(result, "interpret_color2")["status"], "unknown")

    def test_unknown_format_without_semantics_is_rejected(self):
        member = build_member(self.root, "color2", index=2, vk_format=25)
        metadata_path = self.root / member["metadata_file"]
        metadata = json.loads(metadata_path.read_text(encoding="utf-8"))
        metadata.pop("channel_semantics")
        metadata_path.write_text(json.dumps(metadata), encoding="utf-8")
        result = self.analyze(members=[member])
        self.assertEqual(result["verdict"], "FAIL")
        self.assertIn("channel_semantics", result["error"])

    def test_unknown_color_space_needs_explicit_override(self):
        path = build_group(self.root, [build_member(self.root, "color0", vk_format=37)])
        result = capture_manifest.analyze_capture_group(path)
        self.assertEqual(check_of(result, "interpret_color0")["status"], "unknown")
        result = capture_manifest.analyze_capture_group(path, "srgb")
        self.assertEqual(check_of(result, "interpret_color0")["status"], "pass")
        self.assertEqual(result["members"][0]["color_space"], "srgb")
        conflict = build_group(self.root, [build_member(self.root, "color0", vk_format=109)])
        with self.assertRaises(ValueError):
            capture_manifest.analyze_capture_group(conflict, "srgb")

    def test_load_group_manifest_returns_records(self):
        path = build_group(self.root, [
            build_member(self.root, "color0"),
            build_member(self.root, "depth", attachment="depth", vk_format=125),
        ])
        group, records = capture_manifest.load_group_manifest(path)
        self.assertEqual(group["member_count"], 2)
        self.assertEqual(len(records), 2)
        self.assertTrue(records[0]["data_path"].is_file())
        self.assertEqual(records[1]["metadata"]["attachment"], "depth")


class McpGroupProtocolTests(unittest.TestCase):
    def tool(self, name):
        return next(item for item in mcp_server.TOOLS if item["name"] == name)

    def call(self, name, arguments):
        response = mcp_server.handle({
            "jsonrpc": "2.0", "id": 1, "method": "tools/call",
            "params": {"name": name, "arguments": arguments},
        })
        return (response["result"].get("isError", False),
                json.loads(response["result"]["content"][0]["text"]))

    def test_group_tools_are_registered(self):
        names = {item["name"] for item in mcp_server.TOOLS}
        self.assertIn("get_capture_group", names)
        self.assertIn("analyze_capture_group", names)
        self.assertEqual(self.tool("get_capture_group")["inputSchema"]["required"], ["request_id"])
        self.assertEqual(self.tool("analyze_capture_group")["inputSchema"]["required"],
                         ["metadata_path"])

    def test_capture_frame_schema_accepts_group_selector(self):
        schema = self.tool("capture_frame")["inputSchema"]
        self.assertEqual(schema["required"], ["target_id"])
        self.assertIn("attachments", schema["properties"])
        self.assertEqual(schema["properties"]["attachments"]["maxItems"],
                         capture_manifest.GROUP_MEMBER_LIMIT)
        self.assertTrue(schema["properties"]["attachments"]["uniqueItems"])

    def test_legacy_attachment_selector_is_forwarded_unchanged(self):
        error, forwarded = mcp_server.preflight_capture_frame(
            {"target_id": 3, "attachment": "color_depth"})
        self.assertIsNone(error)
        self.assertEqual(forwarded, {"target_id": 3, "attachment": "color_depth"})

    def test_selector_preflight_matrix(self):
        cases = [
            ({"target_id": 3, "attachment": "color", "attachments": ["depth"]},
             "ambiguous_attachment_selector"),
            ({"target_id": 3, "attachments": "depth"}, "invalid_attachment_list"),
            ({"target_id": 3, "attachments": []}, "invalid_attachment_list"),
            ({"target_id": 3, "attachments": ["bogus"]}, "invalid_attachment_selector"),
            ({"target_id": 3, "attachments": ["color8"]}, "attachment_out_of_range"),
            ({"target_id": 3, "attachments": ["color0", "color0"]}, "duplicate_attachment"),
            ({"target_id": 3, "attachments": ["color", "color0"]}, "duplicate_attachment"),
            ({"target_id": 3, "attachments": ["depth", "depth"]}, "duplicate_attachment"),
            ({"target_id": 3, "attachments": [{"attachment": "depth", "index": 2}]},
             "invalid_attachment_selector"),
            ({"target_id": 3, "attachments": [1]}, "invalid_attachment_selector"),
            ({"target_id": 3, "attachments": ["depth"] * 10}, "too_many_attachments"),
            ({"attachments": ["depth"]}, "missing_target_id"),
            ({"target_id": 3, "attachments": ["color"], "unknown_param": 1}, None),
        ]
        for arguments, expected in cases:
            with self.subTest(arguments=arguments):
                error, forwarded = mcp_server.preflight_capture_frame(arguments)
                self.assertEqual(error, expected)
                if expected is None:
                    self.assertNotIn("unknown_param", forwarded)

    def test_group_selector_preflight_accepts_valid_lists(self):
        error, forwarded = mcp_server.preflight_capture_frame(
            {"target_id": 5, "attachments": ["color0", "color1", "depth"]})
        self.assertIsNone(error)
        self.assertEqual(forwarded["attachments"], ["color0", "color1", "depth"])
        self.assertIsNone(mcp_server.preflight_capture_frame(
            {"target_id": 5,
             "attachments": [{"attachment": "color", "index": 2}, "depth"]})[0])

    def test_ambiguous_selector_is_rejected_without_engine_call(self):
        is_error, payload = self.call("capture_frame", {
            "target_id": 3, "attachment": "color", "attachments": ["depth"]})
        self.assertTrue(is_error)
        self.assertEqual(payload["error"], "ambiguous_attachment_selector")

    def test_get_capture_group_requires_request_id(self):
        is_error, payload = self.call("get_capture_group", {})
        self.assertTrue(is_error)
        self.assertIn("request_id", payload["error"])

    def test_analyze_capture_group_tool_reports_verdict(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            path = build_group(root, [
                build_member(root, "color0", vk_format=43),
                build_member(root, "color1", index=1, vk_format=109),
                build_member(root, "depth", attachment="depth", vk_format=125),
            ])
            is_error, payload = self.call("analyze_capture_group", {"metadata_path": str(path)})
            self.assertFalse(is_error, payload)
            self.assertEqual(payload["verdict"], "PASS")
            self.assertEqual(payload["member_count"], 3)

    def test_analyze_capture_group_requires_metadata_path(self):
        is_error, payload = self.call("analyze_capture_group", {})
        self.assertTrue(is_error)
        self.assertIn("metadata_path", payload["error"])

    def test_status_documentation_separates_submitted_and_completed(self):
        description = self.tool("get_capture_status")["description"]
        self.assertIn("submitted", description)
        self.assertIn("completed", description)
        self.assertIn("ulre.capture_group.v1", self.tool("capture_frame")["description"])


if __name__ == "__main__":
    unittest.main()
