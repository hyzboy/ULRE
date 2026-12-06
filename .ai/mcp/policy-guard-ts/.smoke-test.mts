import assert from "node:assert/strict";
import path from "node:path";
import { Client } from "@modelcontextprotocol/sdk/client/index.js";
import { StdioClientTransport } from "@modelcontextprotocol/sdk/client/stdio.js";

const serverCwd = path.resolve(process.cwd(), ".ai/mcp/policy-guard-ts");
const transport = new StdioClientTransport({
  command: "node",
  args: ["dist/index.js"],
  cwd: serverCwd,
});
const client = new Client({ name: "policy-guard-smoke", version: "1.0.0" });
const options = { timeout: 5000 };

const toolNames = [
  "get_logger_guide",
  "get_hash_guide",
  "get_cstring_guide",
  "get_hgl_string_guide",
  "scan_workspace_for_forbidden_logging",
  "check_file_for_forbidden_logging",
  "review_code_for_logger_misuse",
  "scan_workspace_for_forbidden_hashing",
  "check_file_for_forbidden_hashing",
  "review_code_for_hash_misuse",
  "scan_workspace_for_forbidden_cstring_usage",
  "check_file_for_forbidden_cstring_usage",
  "review_code_for_cstring_misuse",
  "scan_workspace_for_forbidden_std_string_usage",
  "check_file_for_forbidden_std_string_usage",
  "review_code_for_std_string_misuse",
];
const resourceUris = [
  "logger://guide",
  "logger://forbidden-patterns",
  "hash://guide",
  "hash://forbidden-patterns",
  "cstring://guide",
  "cstring://forbidden-patterns",
  "hglstring://guide",
  "hglstring://forbidden-patterns",
];
const promptNames = [
  "logger_usage_review",
  "hash_usage_review",
  "cstring_usage_review",
  "hgl_string_usage_review",
];

try {
  await client.connect(transport, options);
  const tools = await client.listTools(undefined, options);
  const resources = await client.listResources(undefined, options);
  const prompts = await client.listPrompts(undefined, options);
  assert.deepEqual(tools.tools.map((item) => item.name).sort(), toolNames.sort());
  assert.deepEqual(resources.resources.map((item) => item.uri).sort(), resourceUris.sort());
  assert.deepEqual(prompts.prompts.map((item) => item.name).sort(), promptNames.sort());

  const cases = [
    { name: "review_code_for_logger_misuse", valid: 'GLogInfo(u8"hello");', invalid: 'printf("hello");' },
    { name: "review_code_for_hash_misuse", valid: "hgl::hash::FNV1aHasher64 hash;", invalid: "uint64 hash = 0x12345678;" },
    { name: "review_code_for_cstring_misuse", valid: "AnsiString value;", invalid: "#include <cstring>" },
    { name: "review_code_for_std_string_misuse", valid: "AnsiString value;", invalid: "std::string value;" },
  ];
  for (const test of cases) {
    for (const [code, verdict] of [[test.valid, "pass"], [test.invalid, "fail"]] as const) {
      const result = await client.callTool({ name: test.name, arguments: { code } }, undefined, options);
      assert.notEqual(result.isError, true, test.name);
      const data = result.structuredContent;
      assert.ok(data !== null && typeof data === "object", test.name);
      assert.ok("verdict" in data && "summary" in data && "matches" in data, test.name);
      assert.equal(data.verdict, verdict, test.name);
      const summary = data.summary;
      assert.ok(summary !== null && typeof summary === "object" &&
        "total_matches" in summary && typeof summary.total_matches === "number", test.name);
      assert.ok(Array.isArray(data.matches), test.name);
      assert.equal(summary.total_matches > 0, verdict === "fail", test.name);
    }
  }

  const invalid = await client.callTool(
    { name: "review_code_for_logger_misuse", arguments: { code: 123 } },
    undefined,
    options
  );
  assert.equal(invalid.isError, true);

  const resource = await client.readResource({ uri: "logger://guide" }, options);
  assert.ok(resource.contents.some((item) => item.uri === "logger://guide" && "text" in item && item.text.length > 0));
  const prompt = await client.getPrompt({ name: "logger_usage_review", arguments: { source: "example source" } }, options);
  assert.ok(prompt.messages.some((item) => item.content.type === "text" && item.content.text.includes("example source")));
  console.log("Policy Guard MCP: tool, resource, prompt, validation and review checks passed.");
} finally {
  await client.close();
}
