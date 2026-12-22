# 迁移前示例运行基线（B02）

## 基线来源与复现条件

- 代码基线：`b67845372`（`refactor/example-dependency-cleanup` 末次提交，2026-12-23T01:13:22+08:00）。
- 使用该基线构建的 Windows x64 Debug 二进制；文件时间均早于 A01，SHA256 固定如下。运行环境为仓库根 `E:\ULRE`，有限帧数与 20 秒进程超时，超时会终止对应进程。本次五例均在超时前结束。
- 原始 stdout/stderr 日志保存于会话产物 `files/example-baseline/`；下表记录可直接复现的命令、退出状态和关键输出。退出码与症状只作比较基线，不推断根因，不修改示例或资产。

| 示例 | 基线二进制 SHA256 | 命令与环境 | 结果 / 关键证据 |
|---|---|---|---|
| CascadeShadowMap | `06D6FA02D3276BA57A797DDFF6A5BAACF5BF5414C17AE5DB89FA17E4996B9C7E` | `CSM_FRAMES=12 CSM_SELFCHECK=1 CascadeShadowMap.exe` | 退出 1。自检已触发：`[CSMSELF] 1600x900 ... fnv1a64=0x17111E9DEB24EC73`，随后 `[CSMSELF] FAIL（期望 ... fnv=0xE3F90B49348EE047）`。关闭日志还报告 1 个材质程序借用保留（fail-closed）。 |
| RenderToTexture | `972C8A0D62A9A7B5CAD74FA04190DAF367D7D1D75FEFEC0F4F59934094A9382A` | `RTT_FRAMES=12 RTT_SELFCHECK=1 RenderToTexture.exe` | 退出 1。`[RTTORT] FAIL`；`[RTTSELF] 1280x720 ... fnv1a64=0x2FE508B8C8EF5568`，`[RTTSELF] FAIL（期望 ... fnv=0x2D730BDC6D96FD49）`。 |
| ImpostorShowcase | `F2BD240EB02D2C5F4397E3D7827174473AFB4CC9DE4036B95C6570DCA8905059` | `IMP_FRAMES=12 IMP_SELFCHECK=1 ImpostorShowcase.exe` | 退出 1。`[IMPSELF] 1280x720 ... fnv1a64=0x00C2D0608F51283D`，随后 FAIL（期望帧摘要为全零）。纹理仍在后台加载，自检帧未等纹理完成。 |
| DualWorldShadows | `E9598DBD4E6131322B6806673462A2940CDC78043C3B34E145B8FDFC5F10A67F` | `DWS_FRAMES=12 DWS_SELFCHECK=1 DualWorldShadows.exe` | 进程退出码 `0xC0000005`（-1073741819，访问冲突）。日志有主/子世界采样和关闭日志，但未到 `[DWS] PASS/FAIL` 结论。 |
| GPUInstanceStaticParticles | `9806BED81722E80DA9994AA68823F5F2759DFD317AF3064CB9AD0821EC4C92BD` | `GSP_FRAMES=48 GSP_SELFCHECK=1 GPUInstanceStaticParticles.exe` | 退出 1。`[GSPSELF] 1600x800 ... fnv1a64=0x765F9A1624C04555`，随后 FAIL（期望摘要/最低差异值为默认零）。本次有完整关闭日志，未复现访问冲突；此前记录的崩溃不能当作本配置的症状。 |
| LoadModelMeshletPipelineCheck | LoadModel `572CCA735A4835F09152873E2A05A08BD0E884E769A4CFDD043C8DE915BF2B4C`；GLTFConvert `8DCB5FC599A0D8FE52BD4A6C66ED798DA9C46CBE572CEF20BB88390CB7FC89F2` | `python example/Assets/LoadModel/VerifyMeshletPipeline.py --converter build/out/Windows_64_Debug/GLTFConvert.exe --loader build/out/Windows_64_Debug/LoadModel.exe` | 退出 1。转换后未找到任何 `*.model`：脚本在 `output.rglob("*.model")` 解包时得到 0 项，`ValueError: not enough values to unpack (expected 1, got 0)`。失败发生在加载器启动前；本检查缺少可加载的模型产物。 |

## 后续对照口径

- R05/R06/R07 等迁移包使用相同帧数、环境变量和超时重跑对应示例，比较候选/批次/Pass/画面与上表关键摘要；症状相同只记同症状，不当作通过。
- DualWorldShadows 在进入自检结论前崩溃；只有重新取得完整自检输出才能判定隔离行为是否改变。GPUInstanceStaticParticles 的摘要失败与旧访问冲突是两种观察结果，需分别记录。
- Meshlet 检查当前停在转换产物缺失。取得可用的转换输入/产物后重跑该命令，再比较加载器输出；在此之前记为未验证。
