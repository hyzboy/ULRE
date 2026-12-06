# 任务完成证据门禁（rh0-evidence-gate）

计划 §4.2 要求每一步都有可追溯证据，但过去把「有提交」「测试全绿」当成了完成。
本门禁把可自动核对的部分固定下来，**只拒绝不完整证据，不证明验收语义正确**。

工具：`scripts/ci/check-resource-task-evidence.ps1`

```
pwsh scripts/ci/check-resource-task-evidence.ps1 -Evidence <证据.json>
```

退出码 0 = 证据结构齐全；1 = 任一项缺失、过期或被绕过，任务不得标记 done。
没有 `--force`、`--skip` 之类的绕过开关。

权威任务图：`doc/resource-handle-task-graph.json`（131 项 / 520 条依赖；显式 `status=done` 的项即已通过证据门禁的项）。
门禁从它读取「本任务应有哪些前置」，**不再采信证据文件自报的前置集合**；
缺项、多项、未知任务一律 FAIL。
任务图同时是任务状态的唯一权威来源：证据文件不得单方面把自己（或它的前置）声明为完成，
见 §1.1。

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

测试也可以不经 CTest、直接跑构建产物（本仓库现行做法，避免 CTest 汇总掩盖单个用例输出）：
`command` 写成绝对 exe 路径，门禁要求它位于 `build` 或 `build-bridge` 的 `out` 目录之下、文件名与
`name` 一致、且该文件当前确实存在；逐次运行的日志由会话侧脚本留存。

```json
{ "name": "TestX", "command": "E:\\ULRE\\build-bridge\\out\\Windows_64_Debug\\TestX.exe", "exit_code": 0, "passed": true, "skipped": false }
```

前置的证据必须是**可验证的链**，二选一：

- `commit`：该提交存在、是 HEAD 祖先，且提交主题以任务 id 开头；
- `evidence` 指向另一份证据 JSON：门禁递归校验它（深度上限 6，防循环），并要求其
  `task` 与前置 id 一致。

只有自由文本而没有 `commit` / 证据文件时，前置不成立。

调查任务（`kind: "investigation"`）用 `deliverables` 代替 `sources/tests`；`commit`
可选，但一旦声明必须存在且是 HEAD 祖先（交付未进入当前历史就不算交付）。若调查
任务记录了 `build`，该构建同样要真实可核（真实目标、无占位符）。GPU 类测试额外
要求 `"device": "AMD Radeon RX 6700 XT"` 这样的实际设备名。推送任务
（`kind: "push"`）用 `remotes`：

```json
"remotes": [
  { "remote": "github", "ref": "refs/heads/feat/x", "expected_sha": "<SHA>", "actual_sha": "<SHA>", "exit_code": 0 }
]
```

> 上面的 `<SHA>`、`<证据 JSON 路径或说明>` 只是本文档的书写约定。**真实证据文件里
> 出现 `<...>`、`{x}`、`…`、`TBD`、`<each target>`、`16 resource targets` 这类
> 占位写法会被门禁直接拒绝**——它们意味着该命令从未实际执行。`verified_at` 必须是
> 本地 ISO 秒级时间（`yyyy-MM-ddTHH:mm:ss`），既不晚于当前时间，也不早于源文件的
> 最后一次提交。
>
> 占位符检查覆盖证据的全部字段（含 `acceptance[].evidence` 说明文本），因此**说明
> 被拒绝的写法时不要原样引用其字面量**，改用描述性说法，否则证据自身会被自己的规则
> 拦下。唯一例外是紧跟标识符的尖括号：`hgl::SharedPtr<BufferLiveness>`、
> `BufferHandle<BufferTag>` 这类 C++ 模板实参是具体类型名，不判为占位符（P9/N58 两侧覆盖）；
> 独立出现的尖括号（前面是空格、`=` 或括号）仍按占位符拒绝。

外部工具工程需显式 `"external": true`，否则要求 `expected_sha == HEAD`。

## 1.1 状态与更正字段（`rh4-correct-baseline` 引入）

证据文件与任务图节点都可带 `status`。**证据缺省按 `done` 处理**，历史证据不需要回填字段。

```json
{
  "task": "rh4-decouple-identity",
  "status": "withdrawn",
  "withdrawn_at": "2026-12-05T14:20:00",
  "withdrawn_reason": "复核发现版本身份未参与判定，句柄绑定仅存在于测试代码",
  "superseded_by": [ "rh4-weakptr-fix", "rh4-buffer-access-contract" ],
  "corrections": [
    {
      "scope": "验收条款「绑定身份复核不再解引用载荷裸指针」",
      "verdict": "不成立",
      "basis": "inc/hgl/vk/buffer/BufferView.h:132-138 只判 owner_id 非零与弱引用可锁",
      "required": "用版本字段参与判定，并补能区分同址重建的结构测试"
    }
  ]
}
```

| 字段 | 取值 | 门禁行为 |
| :--- | :--- | :--- |
| `status` | 证据：`done` / `withdrawn` / `partial` | 非 `done` 一律拒绝充当完成证据 |
| `withdrawn_at` | 本地 ISO 秒级时间 | 仅在声明撤回时校验格式 |
| `withdrawn_reason` | 具体说明 | 过短或写成 `已验证`/`N/A` 之类即拒绝 |
| `superseded_by` | 任务 id 数组 | 逐项必须存在于权威任务图 |
| `corrections[]` | 每条含 `scope`/`verdict`/`basis`/`required` | 四字段缺一不可，且各自不得笼统或含占位符 |
| 任务图节点 `status` | `planned` / `partial` / `withdrawn` / `done` / `blocked` | 非法值拒绝；证据自报完成时该节点必须为 `done` |

三条连带规则，用来堵住「换了个字段继续宣称完成」：

- `corrections` 非空却仍标 `done` → 拒绝（有更正记录说明原结论不可信）；
- 前置节点在图内 `status` 非 `done` → 拒绝，即使证据自报该前置 `done`；
- 前置的约定路径证据文件（`scripts/ci/evidence/<id>.json`）为非 `done` → 拒绝，
  即使证据把该前置的 `evidence` 字段改写成提交引用；
- 前置的约定路径证据文件**无法解析为 JSON 或为空** → 拒绝（fail-closed）。损坏的证据
  既不能证明 `done`，也不能证明撤回，不得静默让给提交捷径。

撤回示例见 `scripts/ci/evidence/rh4-decouple-identity.json` 等三份文件，
更正内容汇总见 `doc/resource-handle-r4-correction.md`。

## 2. 自动校验的规则

| 规则 | 为什么必须自动核对 |
| :--- | :--- |
| 任务在权威任务图中，且 kind 一致 | 防止自造任务或把实现任务降级为调查 |
| 前置集合与任务图完全一致，逐项 `status=done` | 过去两项任务在前置 pending 时被标 done |
| 前置证据链（提交主题/递归子证据）成立 | 「声称 done」不等于完成，必须能追到交付 |
| 验收条目非空、`status=met`、证据具体 | 空表曾以「机制已有」通过；`已验证`/`同表`/`B11` 之类无法复核 |
| 任何字段不得含占位符 | `<each target>`、`16 resource targets`、`…`、`TBD` 说明命令从未执行 |
| 占位符判定放过紧跟标识符的尖括号 | C++ 模板实参是具体类型名；一律拒绝会让真实证据被无关理由拦下 |
| 提交存在、是 HEAD 祖先 | 未提交的改动不能算完成 |
| 提交确实修改了声明的 sources | 防止证据引用与改动不相干 |
| sources 相对 HEAD 无未提交漂移 | 验证过却未提交的内容不构成证据 |
| `--target` 的目标确实存在于该构建目录 | 不存在的目标不可能是「刚构建过的」 |
| `cmake --build`、exit 0、`verified_at` 为本地 ISO 且不晚于当前时间 | 只跑历史 exe、以及自报的未来时间都不能算新验证 |
| 构建时间不早于该源文件在提交链中的最后改动 | 用提交代际替代易被 checkout 污染的 mtime |
| 测试命令可照抄复现：`ctest --test-dir build\|build-bridge -R ^名$` | 缺 `-R` 会跑整个套件；未锚定会误匹配 |
| 直接跑 exe 时：绝对路径在 `build`/`build-bridge` 的 out 目录下、exe 名 == 测试名、文件确在 | 否则「跑过 exe」无法与「跑过某个旧 exe」区分 |
| 声明的测试名存在于该目录的 CTest 清单 | `TestX (bridge)` 这类自造标签无法与真实测试对应 |
| 名称含 `GPU` 的测试必须有 `--timeout N` 且记录 `device` | 无界挂死与「无显卡环境跳过」都无法与通过区分；直接跑 exe 无法限时，故被拒绝 |
| 改动 `inc/hgl/core|vk|ecs|math` 公共头须有 build-bridge 测试证据 | 公共头的 ABI/桥接影响只在双配置下暴露 |
| 调查交付文件存在、已被 git 跟踪且无未提交漂移 | 只写在本地磁盘的报告随时可被改写 |
| 推送远端 ref == 期望完整 SHA 且 `exit_code=0` | 部分推送成功不等于全部完成；短 SHA 无法核对 |
| 证据 `status` 合法，`withdrawn` / `partial` 拒绝充当完成证据 | 复核发现结论不实时必须能撤回，而不是留着继续被当成已满足依赖 |
| `withdrawn_reason` 具体、`superseded_by` 逐项在图中 | 只写「已作废」等于没说，接手者找不到替代路径 |
| `corrections[]` 四字段齐备且各自具体 | 只写结论不写代码位置与要求的更正无法复核 |
| `corrections` 非空却标 `done` 即拒绝 | 同一条证据不能既承认有错又宣称完成 |
| 证据自报完成时，任务图内该节点 `status=done` | 否则「证据单方面宣布完成」可绕开任务图与计划 |
| 前置节点图内 `status` 合法且为 `done`；前置的约定路径证据非 `done` 亦拒绝 | 把撤回过的证据改写成提交引用，曾是唯一未被堵住的传播路径 |
| 前置的约定路径证据无法解析或为空即拒绝 | 静默跳过解析等于把「损坏/空文件 + 任意提交」当成已满足依赖 |

`scripts/ci/test-resource-task-evidence.ps1` 在临时沙箱（自建 `.git`、两个构建目录的假
`*.vcxproj` 目标清单与假 CTest 清单、以及 `out\Windows_64_Debug` 下的假 exe）里跑
**共 93 项断言**：9 个正例（调查、单配置实现、公共头双配置、推送、pwsh 脚本证据、
GPU 完整记录、直接跑 exe 的双配置证据、带 `status=done` 的实现证据、含 C++ 模板类型名的
验收说明）必须 PASS，
58 个负例必须被拒绝并点名原因（编号 N1–N60，N30/N34 已并入其他用例），其中多条直接
复现本次审计在历史证据里发现的写法（`--target <each target>`、`-R ^(16 resource targets)$`、
未来 `verified_at`、`--target x` 的调查构建、`TestX (bridge)` 自造测试名），
另有 4 条专门堵「直接跑 exe」这条路可能留下的口子（exe 不在 out 目录、exe 名与测试名不符、
exe 不存在、公共头只有 build 配置的直接证据），8 条状态类负例（图内/证据内
非法状态、撤回证据、`partial` 证据、撤回传染前置、更正字段缺失、更正与 `done` 共存），
1 条独立尖括号占位符负例（与正例成对，证明放宽没有把口子一起放开），
2 条前置证据损坏/为空的 fail-closed 负例（N59/N60，防止「坏证据 + 提交捷径」通过）。
另有 19 项断言把仓库内 `scripts/ci/evidence/` 下的真实证据逐个送门禁观察（当前 56 份），
并要求本轮已重新验收的 19 个样本必须 PASS；撤回样本集合当前为空，非空时仍逐项要求被拒绝
—— 防止「把证据改到能通过」这种自欺式修复。

脚本还包含两组任务图核验：G1 校验图自身（131 节点 / 520 边 / 无环 / 无重复 id /
无悬空依赖 / `rh11-push-remotes` 依赖其余全部 130 项），并用含环、含悬空依赖、
含重复 id 的三份合成反例证明检查不是空转；G2 把图内声明了 `status` 的节点与
`scripts/ci/evidence/` 下的证据文件逐份交叉核验（`done` 节点必须有约定路径证据且证据为
`done`，非 `done` 节点不得有 `done` 证据，证据不得指向图中不存在的任务，必要边必须在、
禁止边必须不在），并用两组合成矛盾（状态与证据互斥、孤儿证据、缺边/多边）验证该检查会报错。

## 3. 明确不校验的部分

- 验收条目写得对不对、测试是否真的覆盖该场景。这仍需人工审查；脚本只保证
  「声称的场景」有对应交付物。**门禁 PASS 只代表证据结构完整且可复现，不代表语义验收
  通过**——`rh4-decouple-*` 三步正是在门禁 PASS 的情况下被复核出部分实现的。
- **原始构建/测试日志不可复核**：`.gitignore` 第 2 行是 `*.log`，`logs/` 从未入库，
  历史证据里「日志显示 0 failed」这类表述在当前工作副本上无法验证。门禁因此**不**新增
  「log 文件必须存在」这条规则（它会误杀 17 份使用 `logs/` 表述的历史 `done` 证据），
  而是要求新证据把可复现信息写进 `command` 与 `exit_code`。是否把日志入库（或改用仓库内
  短摘要文件）留待 R4 之后决策。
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
5. 每新增一条拒绝能力，必须同时补一个负例；每放宽一条规则，必须同时补一个
   正例，防止门禁在严格与宽松之间随手漂移。
6. 证据文件应随任务提交入库（`scripts/ci/evidence/<task-id>.json`），否则复核只在本机
   会话存在，他人无法重跑门禁。该目录只放任务证据：门禁自测会把目录内 `rh*.json`
   当作真实样本逐个送门禁观察，批量审计报告（如 `*-audit.json`）不得放入，
   避免被误判为任务证据。
