# 工具源码权威归属核定（rh0-tool-source）

## 1. 结论

`tools/ulre-mcp-server`（渲染诊断 MCP Server，对外名 `ulre-render`）的权威源码
**就是本仓库**，不是需要另行获取的外部工程。此前「源码归属未知」的判断来自按
`Tools\ulre-mcp-server` 大写路径检索：Windows 大小写不敏感掩盖了实际入库路径
`tools/ulre-mcp-server`，而 `.gitignore` 又整体忽略 `/Tools`，两条线索叠加造成了
「本地有副本、仓库无权威版本」的错误印象。

## 2. 归属证据链

| 事实 | 位置 | 说明 |
|---|---|---|
| 18 个 Python 文件已入库 | `git ls-files tools/ulre-mcp-server` | 首个入库提交为 `d82485f44`（2026-12-02，P4 快照原始字节离线解析/比较工具） |
| 仓库级 MCP 注册 | `.github/mcp.json:3-8` | `ulre-render` 以 `python -B tools/ulre-mcp-server/mcp_server.py` 启动，使用仓库相对路径 |
| 忽略规则只针对缓存 | `.gitignore:42-48` | `/Tools/*` 之后用 `!/Tools/ulre-mcp-server/` 反排除，仅忽略 `__pycache__` 与 `.pyc` |
| 对外契约文档 | `doc/ulre-mcp-server-integration.md` | 客户端配置、协议上限、测试入口与工具清单 |
| 配置与忽略规则收敛提交 | `f297c04a5`（2026-12-06） | 新增 `.github/mcp.json`，并把 `/Tools` 的整体忽略改为反排除本工具目录 |

结论口径：源码、注册、契约文档、忽略规则四者同在本仓库，且由同一份提交历史维护，
不存在「主仓库之外还有权威版本」的未决问题。因此不需要额外的仓库、版本号或外部权限。

## 3. 验证入口

工具自带两套离线验证，均不依赖引擎进程或 GPU：

- 单元测试：`python -B -m unittest discover -s tools/ulre-mcp-server -p "test_*.py"`
- 服务器自检：`python -B tools/ulre-mcp-server/selftest.py`

自 `rh10-tool-metrics` 起，这两条入口另有 pwsh 载体
`scripts/ci/run-tool-tests.ps1`（产出 `ulre.tool-tests/1`），用于把结果作为门禁可接受的
测试证据入库；`-ResourceOnly` 只跑资源遥测模块。裸 `python` 命令不被
`check-resource-task-evidence.ps1` 的 `Assert-TestCommand` 接受，详见
`doc/resource-handle-r4-correction.md` §103.6。

## 4. 本轮实测

环境：Windows，Python 3.14.7；日志与会话文件 `tool-source-verify.log` 对应。

| 时间 | 命令 | 结果 |
|---|---|---|
| 2026-12-06T11:09:52 至 11:09:59 | `python -B -m unittest discover -s tools/ulre-mcp-server -p "test_*.py"` | `Ran 223 tests in 6.315s`，`OK (skipped=11)`，退出码 0 |
| 2026-12-06T11:09:59 | `python -B tools/ulre-mcp-server/selftest.py` | 7 项 `[PASS]`，末行 `ULRE MCP selftest complete`，退出码 0 |

11 项 skip 均为既有环境相关跳过（无 GPU / 无引擎进程时该用例不成立），不是本轮引入。

### 4.1 rh10-tool-metrics 交付后的基线

上表是 `rh0-tool-source` 当时的历史记录，保留不改写。`rh10-tool-metrics`
（实现提交 `0e765a974822c4b418ea77e6fd1ca91059f70945`）新增
`resource_telemetry.py`、`test_resource_telemetry.py` 与 `run-tool-tests.ps1` 后，
以载体重跑的结果是：

| 入口 | 命令 | 结果 |
|---|---|---|
| 全量 | `pwsh -NoProfile -File scripts/ci/run-tool-tests.ps1 -Out <abs>/tt.json -LogDir <abs>/tt` | `Ran 259 tests`，`OK (skipped=11)`，selftest 7 项 `[PASS]`，退出码 0 |
| 聚焦 | 同上追加 `-ResourceOnly` | `Ran 36 tests`，`skipped=0`，selftest 7 项 `[PASS]`，退出码 0 |
| 失败路径 | 同上追加 `-Pattern test_no_such_module.py` | 退出码 1，`unittest` 项 `exit=5 tests=0 passed=False`，`failure_count=1` |

259 = 既有 223 加新增 36；11 项 skip 与上表同源，未新增跳过。
新增 36 项分四类：注册与转发 3、契约漂移 18、规范文本 6、基线比对 9。
失败路径一行用于证明载体能真实报错，不是恒真通过。

### 4.2 rh10-tool-audit 交付后的基线

4.1 是 `rh10-tool-metrics` 当时的记录，保留不改写。`rh10-tool-audit`
（实现提交 `8cdbf7b2d0652408017c0ffc1a86df402749a88b`）把 `audit_resource_dangling`
接入契约表并新增 `ResourceDanglingAuditContractTest` 后，以同一载体重跑的结果是：

| 入口 | 命令 | 结果 |
|---|---|---|
| 全量 | `pwsh -NoProfile -File scripts/ci/run-tool-tests.ps1 -Out <abs>/tt.json -LogDir <abs>/tt` | `Ran 266 tests`，`OK (skipped=11)`，selftest 7 项 `[PASS]`，退出码 0 |
| 聚焦 | 同上追加 `-ResourceOnly` | `Ran 43 tests`，`skipped=0`，selftest 7 项 `[PASS]`，退出码 0 |
| 失败路径 | 同上追加 `-Pattern test_no_such_module.py` | 退出码 1，`check_failed=1`，`failure_count=1` |

266 = 4.1 的 259 加新增 7；11 项 skip 与 4 节同源，未新增跳过。
资源遥测模块 43 项分五类：注册与转发 3、契约漂移 18、悬垂审计 7、规范文本 6、基线比对 9。
读侧注册的资源工具由 5 条增至 6 条，加 `compare_resource_baseline` 共 7 条。
详见 `doc/resource-handle-r4-correction.md` §104。

### 4.3 rh10-tool-contract 交付后的基线

4.1 与 4.2 是各自节点当时的记录，保留不改写。`rh10-tool-contract`
（实现提交 `f2f8dc2ab89ef49e5517e8b76ae7661f3ee6d5ac`）新增
`test_tool_engine_contract.py` 与 `doc/resource-handle-tool-contract.md` 后，
以同一载体重跑的结果是：

| 入口 | 命令 | 结果 |
|---|---|---|
| 全量 | `pwsh -NoProfile -File scripts/ci/run-tool-tests.ps1 -Out <abs>/tt.json -LogDir <abs>/tt` | `Ran 288 tests`，`OK (skipped=11)`，selftest 7 项 `[PASS]`，退出码 0 |
| 聚焦 | 同上追加 `-Pattern test_tool_engine_contract.py` | `Ran 22 tests`，`skipped=0`，退出码 0 |
| 失败路径 | 同上追加 `-Pattern test_no_such_module.py` | 退出码 1，`check_failed=1`，`failure_count=1` |

288 = 4.2 的 266 加新增 22（17 项基础契约 + 5 项变异）；
11 项 skip 与 4 节同源，未新增跳过。
`-ResourceOnly` 的语义仍是「只跑 `test_resource_telemetry.py`」（载体 `:49`），
本节点不改该开关，故聚焦新模块用 `-Pattern`。
详见 `doc/resource-handle-r4-correction.md` §105。

### 4.4 rh10-tool-e2e：实机端到端（已交付）

新增 `scripts/ci/run-resource-e2e.ps1` 与 `tools/ulre-mcp-server/test_resource_e2e.py` 后，
以 `build-bridge`/Debug 的 `RenderDiagnosticsFixture` 实机进程重跑：

| 入口 | 命令 | 结果 |
|---|---|---|
| 端到端 | `pwsh -NoProfile -File scripts/ci/run-resource-e2e.ps1 -Out <abs>/e2e-final.json -LogDir <abs>/e2e-final` | 七项检查 7/7，`Ran 6 tests`，`skipped=0`，退出码 0，17.6 秒，设备 AMD Radeon RX 6700 XT |
| 全量 | `pwsh -NoProfile -File scripts/ci/run-tool-tests.ps1 -Out <abs>/e2e-full2.json -LogDir <abs>/e2e-full2` | `Ran 294 tests`，`OK (skipped=17)`，selftest 7 项 `[PASS]`，退出码 0 |
| 缺 fixture | 端到端命令追加 `-BuildDir build` | 退出码 1，checks 0/3（fail-closed） |
| 无门控 env | 全量命令追加 `-Pattern test_resource_e2e.py` | 退出码 0 但 `skipped=6`，故 wrapper 另设 `no_skip` 闸门 |

294 = 4.3 的 288 加新增 6；17 = 11 加 6（无 `ULRE_RESOURCE_E2E_EXE` 时整类 skip）。
六条工具在实机上全部 valid，schema 与离线契约一致；snapshot 的 canonical 是无段头单段、
kind 为枚举整数且按数值升序；来源账本为空是当前真实状态（生产侧无登记方）。
fixture 关闭时退出码 3221225477（0xC0000005），只记录不门禁，归 `rh11-multiworld-close`。
详见 `doc/resource-handle-r4-correction.md` §106。

## 5. 未覆盖范围

本任务只解除「源码归属未知」这一外部阻塞，**不**代表工具链功能验收完成：

- `rh10-tool-metrics` 的**离线**读侧指标与基线回归已交付（见 4.1 与
  `doc/resource-handle-r4-correction.md` §103）；真实引擎进程与 GPU 上的端到端验收
  已由 `rh10-tool-e2e` 交付（见 4.4 与 §106）。
- `rh10-tool-audit` 的**离线**悬垂审计读侧已交付（见 4.2 与
  `doc/resource-handle-r4-correction.md` §104）。
- `rh10-tool-contract` 的**离线**协议一致性契约已交付（见 4.3 与
  `doc/resource-handle-r4-correction.md` §105，协议说明见
  `doc/resource-handle-tool-contract.md`）；端到端验收已由 `rh10-tool-e2e` 补齐（见 4.4）。
- 引擎侧管道对端 `src/Vulkan/DebugBridgeServer.cpp` 的协议一致性已由
  `rh10-tool-contract` 以离线源码比对覆盖，连真实进程的验证已由 `rh10-tool-e2e` 覆盖。
- 仍未覆盖的两项：来源账本的**生产登记接线**（当前生产侧只读不写，空账本为真实状态），
  以及 fixture 关闭尾段的 0xC0000005（归 `rh11-multiworld-close`）。
- `rh11-push-remotes` 仍依赖全部节点完成，不因本任务解除而可执行。

## 6. 对计划的影响

- `rh0-tool-source` 的硬前置已满足，`rh10-tool-metrics`、`rh10-tool-audit` 与
  `rh10-tool-contract` 均已在其余依赖（`rh9-metrics`、`rh9-audit`、
  `rh9-dispatch-lifecycle`）完成后交付。
- 后续新增工具文件不再需要「先确认归属再入库」的前置讨论，直接按仓库既有规范提交，
  但必须保持 `.gitignore` 中反排除条目与 `.github/mcp.json` 的路径一致。
