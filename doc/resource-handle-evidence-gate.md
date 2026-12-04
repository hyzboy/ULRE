# 任务完成证据门禁（rh0-evidence-gate）

计划 §4.2 要求每一步都有可追溯证据，但过去把「有提交」「测试全绿」当成了完成。
本门禁把可自动核对的部分固定下来，**只拒绝不完整证据，不证明验收语义正确**。

工具：`scripts/ci/check-resource-task-evidence.ps1`

```
pwsh scripts/ci/check-resource-task-evidence.ps1 -Evidence <证据.json>
```

退出码 0 = 证据结构齐全；1 = 任一项缺失、过期或被绕过，任务不得标记 done。
没有 `--force`、`--skip` 之类的绕过开关。

权威任务图：`doc/resource-handle-task-graph.json`（114 项 / 439 条依赖）。
门禁从它读取「本任务应有哪些前置」，**不再采信证据文件自报的前置集合**；
缺项、多项、未知任务一律 FAIL。

## 1. 证据格式

```json
{
  "task": "rh1-result-contract",
  "kind": "implementation",
  "commit": "<完整 SHA>",
  "prerequisites": [
    { "id": "rh0-reconcile", "status": "done", "evidence": "<证据 JSON 路径或说明>", "commit": "<该任务提交>" }
  ],
  "acceptance": [
    { "item": "Blocked 与准备失败可区分", "status": "met", "evidence": "TestX:42 断言 ..." }
  ],
  "sources": [ "inc/hgl/core/ResourceHandle.h", "src/ecs/tests/TestX.cpp" ],
  "build": {
    "config": "build",
    "command": "cmake --build build --config Debug --target TestX --parallel 2",
    "exit_code": 0,
    "verified_at": "2026-12-04T20:10:00"
  },
  "tests": [
    { "name": "TestX", "command": "ctest --test-dir build -C Debug -R ^TestX$", "exit_code": 0, "passed": true, "skipped": false }
  ]
}
```

前置的证据必须是**可验证的链**，二选一：

- `commit`：该提交存在、是 HEAD 祖先，且提交主题以任务 id 开头；
- `evidence` 指向另一份证据 JSON：门禁递归校验它（深度上限 6，防循环），并要求其
  `task` 与前置 id 一致。

只有自由文本而没有 `commit` / 证据文件时，前置不成立。

调查任务（`kind: "investigation"`）用 `deliverables` 代替 `sources/build/tests`，
`commit` 可选（只验证对象存在）。推送任务（`kind: "push"`）用 `remotes`：

```json
"remotes": [
  { "remote": "github", "ref": "refs/heads/feat/x", "expected_sha": "<SHA>", "actual_sha": "<SHA>", "exit_code": 0 }
]
```

外部工具工程需显式 `"external": true`，否则要求 `expected_sha == HEAD`。

## 2. 自动校验的规则

| 规则 | 为什么必须自动核对 |
| :--- | :--- |
| 任务在权威任务图中，且 kind 一致 | 防止自造任务或把实现任务降级为调查 |
| 前置集合与任务图完全一致，逐项 `status=done` | 过去两项任务在前置 pending 时被标 done |
| 前置证据链（提交主题/递归子证据）成立 | 「声称 done」不等于完成，必须能追到交付 |
| 验收条目非空且 `status=met` | 空表曾以「机制已有」通过 |
| 提交存在、是 HEAD 祖先 | 未提交的改动不能算完成 |
| 提交确实修改了声明的 sources | 防止证据引用与改动不相干 |
| sources 工作区内容 == 提交内容 | 验证后又改动会让证据过期 |
| `cmake --build`、exit 0、时间不早于源文件 | 只跑历史 exe 曾冒充新验证 |
| 构建/测试命令不含管道 | 管道会让 `$LASTEXITCODE` 被下游命令覆盖 |
| 至少一条测试且 `passed=true`、`skipped=false` | GPU SKIP 不能当通过 |
| 推送远端 ref == 期望 SHA | 部分推送成功不等于全部完成 |

`scripts/ci/test-resource-task-evidence.ps1` 自测覆盖上述拒绝路径，并校验任务图
自身（114 节点 / 439 边 / 无环 / `rh11-push-remotes` 依赖其余全部 113 项）。

## 3. 明确不校验的部分

- 验收条目写得对不对、测试是否真的覆盖该场景。这仍需人工审查；脚本只保证
  「声称的场景」有对应交付物。
- 会话 SQL 的真实状态。前置必须经任务图 + 证据链验证，但「证据文件是否真的由
  该步执行产生」仍需复核；每个任务仍按 `rh0-reaudit` 的方式对照源码。
- 性能、真实 GPU 行为、外部工具是否实际加载。这些由对应验收步骤与真机证据负责。
- 外部阻塞（如 `rh0-tool-source`）只传播到真实依赖它的任务，不会让无关任务连坐。

## 4. 使用纪律

1. 先完成实现与测试，再导出证据；不得先写证据再补代码。
2. 同一任务若在证据生成后修改了任何 source，必须重新构建、重跑测试并更新
   `verified_at` 与 commit，否则门禁判 FAIL。
3. 门禁 FAIL 时的正确处理是补证据或把任务留在 pending，不是修改证据字段。
4. 复核发现反例时，重开该任务及受影响的下游任务。
