# ULRE Policy Guard MCP Server Setup

Policy Guard exposes 16 tools, 8 resources, and 4 prompts for logger, hash,
C-string, and HGL string policy reviews. It communicates over stdio.

## Build

Install Node.js 20 or later, then run from the repository root:

```powershell
npm ci --prefix .ai/mcp/policy-guard-ts
npm run build --prefix .ai/mcp/policy-guard-ts
```

The shared configuration starts `node .ai/mcp/policy-guard-ts/dist/index.js`.
Rebuild after changing the TypeScript source. `node_modules` and `dist` are
local build outputs and are not tracked.

## Client configuration

`.github/mcp.json` registers both `ulre-policy-guard` and `ulre-render` for
clients supporting GitHub Copilot CLI project-level MCP configuration. Start
the client from the repository root so the relative command arguments resolve
there. Project-level servers require the client's workspace trust approval;
closer `.mcp.json` files can override the shared configuration.

VS Code uses a different `.vscode/mcp.json` format with a `servers` object and
does not read the CLI's shared file. For a local VS Code setup, use the absolute
path to `dist/index.js` in its `ulre-policy-guard` server entry, alongside the
render server configuration shown in
[the render integration guide](../../doc/ulre-mcp-server-integration.md).
The repository ignores `.vscode`; no preconfigured task is required. Starting
the server in an ordinary terminal does not register it with an MCP client.

GitHub's hosted coding agent uses its own repository MCP settings; it does not
automatically inherit this local project configuration. Follow the relevant
client's documentation and do not store credentials in the repository.

## Verify and troubleshoot

From the repository root, `.smoke-test.mts` connects to the built server,
checks its tool, resource, and prompt names, and exercises policy reviews and
invalid-input handling:

```powershell
npm exec --prefix .ai/mcp/policy-guard-ts -- tsx .ai/mcp/policy-guard-ts/.smoke-test.mts
```

If `node` or `python` is unavailable, install it or adjust the client's local
configuration. If the built entry or SDK is missing, repeat the build steps.
If tools do not appear, check workspace trust and the client's MCP status.
Both servers use stdio, not a TCP port.
