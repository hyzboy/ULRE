"""Pass 边界缓冲快照（ulre.buffer_snapshot_group.v1）MCP 层离线回归。

不依赖运行中的引擎：验证四个快照工具的注册、schema 契约（64 位十进制字符串 ID、
预算上限、选择器枚举）与参数透传；离线调用必须显式报错，绝不伪造成功。
"""

import json
import unittest

import mcp_server

SNAPSHOT_TOOLS = (
    "list_snapshot_points",
    "request_buffer_snapshots",
    "get_snapshot_status",
    "release_snapshot",
)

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


if __name__ == "__main__":
    unittest.main()