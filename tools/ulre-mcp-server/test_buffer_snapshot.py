"""Pass 边界缓冲快照（ulre.buffer_snapshot_group.v1）MCP 层离线回归。

不依赖运行中的引擎：验证四个快照工具的注册、schema 契约（64 位十进制字符串 ID、
预算上限、选择器枚举）与参数透传；离线调用必须显式报错，绝不伪造成功。
"""

import json
import os
import struct
import tempfile
import unittest

import buffer_snapshot
import mcp_server

SNAPSHOT_TOOLS = (
    "list_snapshot_points",
    "request_buffer_snapshots",
    "get_snapshot_status",
    "release_snapshot",
    "decode_buffer_snapshot",
    "compare_buffer_snapshots",
)

RAW_TOOLS = ("decode_buffer_snapshot", "compare_buffer_snapshots")

DECIMAL_PATTERN = "^[0-9]+$"
# 超过 2^53 的 64 位 ID：必须以字符串透传，不得被 JSON 数字化截断
BIG_ID = "18446744073709551615"


class SnapshotSchemaTests(unittest.TestCase):
    def tool(self, name):
        return next(item for item in mcp_server.TOOLS if item["name"] == name)

    def call(self, name, arguments):
        response = mcp_server.handle({
            "jsonrpc": "2.0", "id": 1, "method": "tools/call",
            "params": {"name": name, "arguments": arguments},
        })
        return (response["result"].get("isError", False),
                json.loads(response["result"]["content"][0]["text"]))

    def test_snapshot_tools_are_registered(self):
        names = {item["name"] for item in mcp_server.TOOLS}
        listed = mcp_server.handle({"jsonrpc": "2.0", "id": 2, "method": "tools/list"})
        listed_names = {item["name"] for item in listed["result"]["tools"]}
        for name in SNAPSHOT_TOOLS:
            self.assertIn(name, names)
            self.assertIn(name, listed_names)

    def test_decimal_string_id_contracts(self):
        for name in ("list_snapshot_points",):
            schema = self.tool(name)["inputSchema"]
            self.assertEqual(schema["required"], ["world_id"])
            self.assertEqual(schema["properties"]["world_id"]["type"], "string")
            self.assertEqual(schema["properties"]["world_id"]["pattern"], DECIMAL_PATTERN)
        for name in ("get_snapshot_status", "release_snapshot"):
            schema = self.tool(name)["inputSchema"]
            self.assertEqual(schema["required"], ["snapshot_id"])
            self.assertEqual(schema["properties"]["snapshot_id"]["type"], "string")
            self.assertEqual(schema["properties"]["snapshot_id"]["pattern"], DECIMAL_PATTERN)

    def test_request_plan_schema_and_budgets(self):
        schema = self.tool("request_buffer_snapshots")["inputSchema"]
        self.assertEqual(schema["required"], ["world_id", "points", "buffers"])
        props = schema["properties"]
        self.assertEqual(props["schema"]["enum"], ["ulre.buffer_snapshot_group.v1"])
        self.assertEqual(props["world_id"]["pattern"], DECIMAL_PATTERN)
        self.assertEqual(props["frames"]["properties"]["selector"]["enum"], ["next"])
        self.assertEqual(props["frames"]["properties"]["count"]["minimum"], 1)
        self.assertEqual(props["frames"]["properties"]["count"]["maximum"], 4)
        self.assertEqual(props["timeout_ms"]["minimum"], 1)
        self.assertEqual(props["timeout_ms"]["maximum"], 30000)

        points = props["points"]
        self.assertEqual(points["minItems"], 1)
        self.assertEqual(points["maxItems"], 16)
        self.assertEqual(points["items"]["required"], ["pass"])
        self.assertEqual(points["items"]["properties"]["pass"]["maxLength"], 63)
        self.assertEqual(points["items"]["properties"]["boundary"]["enum"],
                         ["before", "after"])

        buffers = props["buffers"]
        self.assertEqual(buffers["minItems"], 1)
        self.assertEqual(buffers["maxItems"], 16)
        self.assertEqual(buffers["items"]["required"],
                         ["resource_id", "generation", "offset", "size"])
        self.assertEqual(buffers["items"]["properties"]["resource_id"]["pattern"],
                         DECIMAL_PATTERN)
        self.assertEqual(buffers["items"]["properties"]["generation"]["pattern"],
                         DECIMAL_PATTERN)
        self.assertEqual(buffers["items"]["properties"]["offset"]["minimum"], 0)
        self.assertEqual(buffers["items"]["properties"]["size"]["minimum"], 4)

    def test_arguments_forwarded_unchanged(self):
        captured = []

        def fake_engine(method, params=None):
            captured.append((method, params))
            return {"valid": True, "echo": params}

        original = mcp_server.call_engine
        mcp_server.call_engine = fake_engine
        try:
            plan = {
                "schema": "ulre.buffer_snapshot_group.v1",
                "world_id": BIG_ID,
                "frames": {"selector": "next", "count": 2},
                "points": [{"pass": "ShadowCull", "boundary": "after",
                            "occurrence": "all"}],
                "buffers": [{"resource_id": BIG_ID, "generation": "3",
                             "offset": 0, "size": 4096}],
                "timeout_ms": 5000,
            }
            cases = [
                ("list_snapshot_points", {"world_id": BIG_ID}),
                ("request_buffer_snapshots", plan),
                ("get_snapshot_status", {"snapshot_id": BIG_ID}),
                ("release_snapshot", {"snapshot_id": BIG_ID}),
            ]
            for name, arguments in cases:
                with self.subTest(tool=name):
                    captured.clear()
                    error, value = self.call(name, arguments)
                    self.assertFalse(error)
                    self.assertTrue(value["valid"])
                    self.assertEqual(len(captured), 1)
                    self.assertEqual(captured[0][0], name)
                    self.assertEqual(captured[0][1], arguments)
        finally:
            mcp_server.call_engine = original

    def test_offline_call_reports_explicit_error(self):
        # 无引擎时不得伪造成功：isError=True 且 valid=False，错误口径显式
        error, value = self.call("get_snapshot_status", {"snapshot_id": "1"})
        self.assertTrue(error)
        self.assertIs(value.get("valid"), False)
        self.assertIn(value.get("error"), (
            "ULRE bridge unavailable",
            "ULRE bridge call failed",
            "ULRE bridge call timeout",
            "ULRE named pipe is available on Windows only",
        ))


def _identity(resource_id=100, generation=3, offset=0, size=16, **extra):
    ident = {"resource_id": resource_id, "resource_generation": generation,
             "offset": offset, "size": size, "pass": "Shadow", "boundary": "after",
             "pass_type": "compute", "pass_source": "scheduler", "frame_index": 0}
    ident.update(extra)
    return ident


def _write_snapshot(dirpath, name, members, schema=buffer_snapshot.SCHEMA):
    """members: list of (index, file_name, data_bytes, identity)。"""
    manifest = {"schema": schema, "request_id": 1, "world_id": 7,
                "state": "succeeded", "members": []}
    for index, file_name, data, ident in members:
        with open(os.path.join(dirpath, file_name), "wb") as handle:
            handle.write(data)
        manifest["members"].append({
            "index": index, "state": "published", "file_name": file_name,
            "byte_count": len(data), "identity": ident})
    path = os.path.join(dirpath, name)
    with open(path, "w", encoding="utf-8") as handle:
        json.dump(manifest, handle)
    return path


class BufferSnapshotRawTests(unittest.TestCase):
    def call(self, name, arguments):
        response = mcp_server.handle({
            "jsonrpc": "2.0", "id": 1, "method": "tools/call",
            "params": {"name": name, "arguments": arguments},
        })
        return (response["result"].get("isError", False),
                json.loads(response["result"]["content"][0]["text"]))

    def test_raw_tools_registered_with_schema(self):
        names = {item["name"] for item in mcp_server.TOOLS}
        for name in RAW_TOOLS:
            self.assertIn(name, names)
        decode = next(t for t in mcp_server.TOOLS if t["name"] == "decode_buffer_snapshot")
        self.assertEqual(decode["inputSchema"]["required"], ["manifest_path", "index"])
        self.assertEqual(decode["inputSchema"]["properties"]["view"]["enum"],
                         ["hex", "uint32", "float32", "mat4"])
        compare = next(t for t in mcp_server.TOOLS
                       if t["name"] == "compare_buffer_snapshots")
        self.assertEqual(compare["inputSchema"]["required"],
                         ["manifest_a", "index_a", "manifest_b", "index_b"])

    def test_decode_views(self):
        with tempfile.TemporaryDirectory() as tmp:
            u32 = struct.pack("<4I", 1, 2, 3, 4)
            path = _write_snapshot(tmp, "m.json", [(0, "m0.bin", u32, _identity(size=16))])
            hexed = buffer_snapshot.decode_buffer_snapshot(path, 0, view="hex")
            self.assertTrue(hexed["valid"])
            self.assertEqual(hexed["hex"], u32.hex())
            ints = buffer_snapshot.decode_buffer_snapshot(path, 0, view="uint32")
            self.assertEqual(ints["values"], [1, 2, 3, 4])
            self.assertEqual(ints["element_count"], 4)
            floats = struct.pack("<4f", 1.5, -2.0, 0.25, 3.0)
            fpath = _write_snapshot(tmp, "f.json", [(0, "f0.bin", floats, _identity(size=16))])
            decoded = buffer_snapshot.decode_buffer_snapshot(fpath, 0, view="float32")
            self.assertEqual(decoded["values"], [1.5, -2.0, 0.25, 3.0])
            mat = struct.pack("<16f", *range(16))
            mpath = _write_snapshot(tmp, "mat.json", [(0, "mat0.bin", mat, _identity(size=64))])
            mats = buffer_snapshot.decode_buffer_snapshot(mpath, 0, view="mat4")
            self.assertEqual(mats["element_count"], 1)
            self.assertEqual(mats["matrices"][0], [float(i) for i in range(16)])

    def test_decode_big_endian(self):
        with tempfile.TemporaryDirectory() as tmp:
            data = struct.pack(">2I", 0x01020304, 0x05060708)
            path = _write_snapshot(tmp, "be.json", [(0, "be0.bin", data, _identity(size=8))])
            little = buffer_snapshot.decode_buffer_snapshot(path, 0, view="uint32")
            big = buffer_snapshot.decode_buffer_snapshot(path, 0, view="uint32", endian="big")
            self.assertEqual(big["values"], [0x01020304, 0x05060708])
            self.assertNotEqual(little["values"], big["values"])

    def test_decode_validation_errors(self):
        with tempfile.TemporaryDirectory() as tmp:
            data = struct.pack("<4I", 1, 2, 3, 4)
            path = _write_snapshot(tmp, "v.json", [(0, "v0.bin", data, _identity(size=16))])
            cases = [
                ({"view": "uint32", "offset": 1}, "misaligned_offset"),
                ({"view": "uint32", "count": 3}, "misaligned_count"),
                ({"view": "uint32", "offset": 16}, "offset_out_of_range"),
                ({"view": "uint32", "count": 20}, "count_out_of_range"),
                ({"view": "bogus"}, "invalid_view"),
                ({"view": "uint32", "endian": "middle"}, "invalid_endian"),
                ({"index": 9}, "unknown_member_index"),
            ]
            for extra, code in cases:
                with self.subTest(code=code):
                    args = {"manifest_path": path, "index": 0}
                    args.update(extra)
                    if "index" in extra:
                        args["index"] = extra["index"]
                    result = buffer_snapshot.decode_buffer_snapshot(**args)
                    self.assertIs(result["valid"], False)
                    self.assertEqual(result["error"], code)

    def test_byte_count_string_hostile_inputs(self):
        # "²".isdigit() 为 True 但 int() 抛 ValueError；超长数字串触发 Python 转换上限。
        # 两者必须判为未发布并显式报错，不得抛异常降级为通用 -32603。
        self.assertIsNone(buffer_snapshot._as_byte_count("²"))
        self.assertIsNone(buffer_snapshot._as_byte_count("12³"))
        self.assertIsNone(buffer_snapshot._as_byte_count("9" * 5000))
        self.assertEqual(buffer_snapshot._as_byte_count("16"), 16)
        self.assertEqual(buffer_snapshot._as_byte_count("18446744073709551615"),
                         18446744073709551615)
        with tempfile.TemporaryDirectory() as tmp:
            data = struct.pack("<4I", 1, 2, 3, 4)
            path = _write_snapshot(tmp, "h.json", [(0, "h0.bin", data, _identity(size=16))])
            with open(path, "r", encoding="utf-8") as handle:
                manifest = json.load(handle)
            for hostile in ("²", "9" * 5000):
                manifest["members"][0]["byte_count"] = hostile
                with open(path, "w", encoding="utf-8") as handle:
                    json.dump(manifest, handle)
                result = buffer_snapshot.decode_buffer_snapshot(path, 0, view="uint32")
                self.assertIs(result["valid"], False)
                self.assertEqual(result["error"], "member_not_published")
            is_error, payload = self.call("decode_buffer_snapshot",
                                          {"manifest_path": path, "index": 0, "view": "uint32"})
            self.assertTrue(is_error)
            self.assertEqual(payload["error"], "member_not_published")

    def test_member_file_name_path_traversal_rejected(self):
        # manifest 是不可信输入：file_name 只允许纯文件名，任何路径分量都必须拒绝，
        # 不得读取快照目录之外的文件（此处放置真实诱饵验证不会越界）。
        with tempfile.TemporaryDirectory() as tmp:
            secret = struct.pack("<4I", 7, 7, 7, 7)
            with open(os.path.join(tmp, "secret.bin"), "wb") as handle:
                handle.write(secret)
            snap = os.path.join(tmp, "snap")
            os.mkdir(snap)
            data = struct.pack("<4I", 1, 2, 3, 4)
            path = _write_snapshot(snap, "m.json", [(0, "m0.bin", data, _identity(size=16))])
            with open(path, "r", encoding="utf-8") as handle:
                manifest = json.load(handle)
            hostile = ["../secret.bin", "..\\secret.bin",
                       os.path.join(tmp, "secret.bin"), "sub/m0.bin", "..",
                       "C:secret.bin", "m0\0.bin"]
            for name in hostile:
                with self.subTest(name=repr(name)):
                    manifest["members"][0]["file_name"] = name
                    with open(path, "w", encoding="utf-8") as handle:
                        json.dump(manifest, handle)
                    result = buffer_snapshot.decode_buffer_snapshot(path, 0, view="uint32")
                    self.assertIs(result["valid"], False)
                    self.assertEqual(result["error"], "invalid_member_file_name")
            manifest["members"][0]["file_name"] = "m0.bin"
            with open(path, "w", encoding="utf-8") as handle:
                json.dump(manifest, handle)
            ok = buffer_snapshot.decode_buffer_snapshot(path, 0, view="uint32")
            self.assertTrue(ok["valid"])
            self.assertEqual(ok["values"], [1, 2, 3, 4])

    def test_decode_budget_exceeded(self):
        with tempfile.TemporaryDirectory() as tmp:
            big = b"\x00" * (buffer_snapshot.MAX_DECODE_BYTES + 8)
            path = _write_snapshot(tmp, "big.json",
                                   [(0, "big0.bin", big, _identity(size=len(big)))])
            result = buffer_snapshot.decode_buffer_snapshot(
                path, 0, view="hex", count=buffer_snapshot.MAX_DECODE_BYTES + 4)
            self.assertIs(result["valid"], False)
            self.assertEqual(result["error"], "decode_budget_exceeded")

    def test_decode_no_schema_raw_only_and_truncated(self):
        with tempfile.TemporaryDirectory() as tmp:
            data = struct.pack("<4I", 1, 2, 3, 4)
            path = _write_snapshot(tmp, "ns.json", [(0, "ns0.bin", data, _identity(size=16))],
                                   schema="ulre.unknown.v9")
            result = buffer_snapshot.decode_buffer_snapshot(path, 0, view="uint32")
            self.assertTrue(result["valid"])
            self.assertEqual(result["view"], "hex")
            self.assertEqual(result["note"], "no_schema_raw_only")
            good = _write_snapshot(tmp, "g.json", [(0, "g0.bin", data, _identity(size=16))])
            part = buffer_snapshot.decode_buffer_snapshot(good, 0, view="uint32", count=8)
            self.assertTrue(part["truncated"])
            self.assertEqual(part["values"], [1, 2])
            full = buffer_snapshot.decode_buffer_snapshot(good, 0, view="uint32")
            self.assertFalse(full["truncated"])

    def test_compare_equal_diff_and_tolerance(self):
        with tempfile.TemporaryDirectory() as tmp:
            a = struct.pack("<4I", 1, 2, 3, 4)
            b = struct.pack("<4I", 1, 9, 3, 8)
            pa = _write_snapshot(tmp, "a.json", [(0, "a0.bin", a, _identity(size=16))])
            pb = _write_snapshot(tmp, "b.json", [(0, "b0.bin", b, _identity(size=16))])
            same = buffer_snapshot.compare_buffer_snapshots(pa, 0, pa, 0, view="uint32")
            self.assertTrue(same["equal"])
            self.assertEqual(same["diff_count"], 0)
            diff = buffer_snapshot.compare_buffer_snapshots(pa, 0, pb, 0, view="uint32")
            self.assertFalse(diff["equal"])
            self.assertEqual(diff["diff_count"], 2)
            self.assertEqual([d["element_index"] for d in diff["diffs"]], [1, 3])
            fa = struct.pack("<2f", 1.0, 2.0)
            fb = struct.pack("<2f", 1.001, 2.0)
            fpa = _write_snapshot(tmp, "fa.json", [(0, "fa0.bin", fa, _identity(size=8))])
            fpb = _write_snapshot(tmp, "fb.json", [(0, "fb0.bin", fb, _identity(size=8))])
            loose = buffer_snapshot.compare_buffer_snapshots(fpa, 0, fpb, 0, view="float32",
                                                             tolerance=0.01)
            self.assertTrue(loose["equal"])
            strict = buffer_snapshot.compare_buffer_snapshots(fpa, 0, fpb, 0, view="float32")
            self.assertFalse(strict["equal"])
            self.assertEqual(strict["diff_count"], 1)

    def test_compare_infinity_identical_and_opposite(self):
        # inf-inf=nan：仅靠绝对差会把相同无穷误判为不等；异号无穷与 NaN 则绝不可判相等。
        with tempfile.TemporaryDirectory() as tmp:
            inf = float("inf")
            a = struct.pack("<4f", inf, -inf, 1.0, 0.0)
            pa = _write_snapshot(tmp, "ia.json", [(0, "ia0.bin", a, _identity(size=16))])
            same = buffer_snapshot.compare_buffer_snapshots(pa, 0, pa, 0, view="float32")
            self.assertTrue(same["equal"])
            self.assertEqual(same["diff_count"], 0)
            b = struct.pack("<4f", -inf, inf, 1.0, 0.0)
            pb = _write_snapshot(tmp, "ib.json", [(0, "ib0.bin", b, _identity(size=16))])
            opp = buffer_snapshot.compare_buffer_snapshots(pa, 0, pb, 0, view="float32")
            self.assertFalse(opp["equal"])
            self.assertEqual(opp["diff_count"], 2)
            nan = struct.pack("<4f", float("nan"), inf, 1.0, 0.0)
            pn = _write_snapshot(tmp, "in.json", [(0, "in0.bin", nan, _identity(size=16))])
            loose = buffer_snapshot.compare_buffer_snapshots(pn, 0, pa, 0, view="float32",
                                                             tolerance=1e9)
            self.assertFalse(loose["equal"])
            self.assertEqual(loose["diff_count"], 2)

    def test_string_encoded_byte_count_matches_engine_manifest(self):
        # 引擎 AppendU64 把 byte_count 等 u64 写成十进制字符串；离线解析/比较必须兼容，
        # 否则真实 manifest 会被误判 member_not_published（整数 fixture 掩盖了该缺陷）。
        with tempfile.TemporaryDirectory() as tmp:
            a = struct.pack("<4I", 1, 2, 3, 4)
            b = struct.pack("<4I", 1, 2, 9, 4)
            pa = _write_snapshot(tmp, "a.json", [(0, "a0.bin", a, _identity(size=16))])
            pb = _write_snapshot(tmp, "b.json", [(0, "b0.bin", b, _identity(size=16))])
            for path in (pa, pb):
                with open(path, encoding="utf-8") as handle:
                    manifest = json.load(handle)
                for member in manifest["members"]:
                    member["byte_count"] = str(member["byte_count"])
                with open(path, "w", encoding="utf-8") as handle:
                    json.dump(manifest, handle)
            decoded = buffer_snapshot.decode_buffer_snapshot(pa, 0, view="uint32")
            self.assertTrue(decoded["valid"])
            self.assertEqual(decoded["values"], [1, 2, 3, 4])
            self.assertEqual(decoded["byte_count"], 16)
            compared = buffer_snapshot.compare_buffer_snapshots(pa, 0, pb, 0, view="uint32")
            self.assertTrue(compared["valid"])
            self.assertFalse(compared["equal"])
            self.assertEqual(compared["diff_count"], 1)
            self.assertEqual([d["element_index"] for d in compared["diffs"]], [2])

    def test_compare_mismatch_errors(self):
        with tempfile.TemporaryDirectory() as tmp:
            data = struct.pack("<4I", 1, 2, 3, 4)
            base = _write_snapshot(tmp, "base.json", [(0, "base0.bin", data, _identity(size=16))])
            variants = {
                "source_mismatch": _identity(resource_id=999, size=16),
                "layout_version_mismatch": _identity(generation=4, size=16),
                "range_mismatch": _identity(offset=4, size=16),
            }
            for code, ident in variants.items():
                with self.subTest(code=code):
                    other = _write_snapshot(tmp, code + ".json",
                                            [(0, code + ".bin", data, ident)])
                    result = buffer_snapshot.compare_buffer_snapshots(base, 0, other, 0)
                    self.assertIs(result["valid"], False)
                    self.assertEqual(result["error"], code)
            # 范围一致但实际字节数不足（文件被截断）⇒ length_mismatch
            shorter = _write_snapshot(tmp, "short.json",
                                      [(0, "short0.bin", data[:8], _identity(size=16))])
            length = buffer_snapshot.compare_buffer_snapshots(base, 0, shorter, 0)
            self.assertEqual(length["error"], "length_mismatch")
            unknown = _write_snapshot(tmp, "unk.json", [(0, "unk0.bin", data, _identity(size=16))],
                                      schema="ulre.unknown.v9")
            schema = buffer_snapshot.compare_buffer_snapshots(base, 0, unknown, 0)
            self.assertEqual(schema["error"], "schema_mismatch")

    def test_raw_tools_via_mcp_dispatch(self):
        with tempfile.TemporaryDirectory() as tmp:
            a = struct.pack("<4I", 1, 2, 3, 4)
            b = struct.pack("<4I", 1, 2, 3, 5)
            pa = _write_snapshot(tmp, "da.json", [(0, "da0.bin", a, _identity(size=16))])
            pb = _write_snapshot(tmp, "db.json", [(0, "db0.bin", b, _identity(size=16))])
            error, decoded = self.call("decode_buffer_snapshot",
                                       {"manifest_path": pa, "index": 0, "view": "uint32"})
            self.assertFalse(error)
            self.assertEqual(decoded["values"], [1, 2, 3, 4])
            error, compared = self.call("compare_buffer_snapshots",
                                        {"manifest_a": pa, "index_a": 0,
                                         "manifest_b": pb, "index_b": 0, "view": "uint32"})
            self.assertFalse(error)
            self.assertFalse(compared["equal"])
            self.assertEqual(compared["diff_count"], 1)
            error, bad = self.call("decode_buffer_snapshot",
                                   {"manifest_path": pa, "index": 0, "view": "uint32",
                                    "offset": 1})
            self.assertTrue(error)
            self.assertEqual(bad["error"], "misaligned_offset")


if __name__ == "__main__":
    unittest.main()