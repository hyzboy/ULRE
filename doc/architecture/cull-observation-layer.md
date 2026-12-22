# 剔除诊断观测层（P14）

## 归属调整

- 新增 `ULRE.Render.CullDiagnostics`，承接 `inc/hgl/ecs/support/cull` 下的剔除诊断、HZB 对照/历史闸门与历史可见性实现。`ULRE.ECS.Core` 清单已移除这些源文件和头文件，不再持有诊断会话、对拍/验收或 HZB oracle 的实现。
- 类型仍使用 `hgl::ecs` 命名空间与既有头文件路径，避免本轮改变调用点语义；目标是编译和链接归属的边界。
- `CullDiagnosticContract.h`、`HZBDiagnosticOracle`、`HZBDiagnosticHistoryGate`、`HistoryVisibilityBuffer` 是生产 GPU 剔除两阶段与 HZB 布局所需的基础设施，随观测层目标始终编译；`HZBDiagnosticHistoryGate`/历史缓冲仍是生产门控的唯一实现，不复制账本。
- 观测会话与对拍实现（`CullDiagnosticController`、`CullDiagnosticComparator`、`CullAcceptanceRunner`、`CullDiagnosticIdentityMap`、`CullDiagnosticPartition`、`CullDiagnosticMeshletLane`）继续受既有 `ULRE_ENABLE_DEBUG_BRIDGE` 开关控制；关闭时从目标源码清单裁剪，`GPUCullSystem` 的诊断会话/fault 配置/容量查询分支按同一宏条件编译，不产生对上述符号的引用。
- `ULRE.ECS.Render.Vulkan`、`ULRE.Render.DebugBridge` 显式链接该目标；观测层只公开链接 `CMCore`，不依赖 Vulkan、ECS 或 DebugBridge。

## 验证证据

- **诊断 ON（默认）**：构建 `ULRE.Render.CullDiagnostics`、`ULRE.ECS.Render.Vulkan`、`ULRE.Render.DebugBridge`、相关测试；13 个选定 CTest 全部通过，包括身份映射、分区、Meshlet lane、比较器、验收运行器、HZB oracle/history gate、历史可见性与边界/示例检查。
- **诊断 OFF（`ULRE_ENABLE_DEBUG_BRIDGE=OFF`）**：干净配置成功（Jolt/TexConv 关闭仅减少验证面）；`ULRE.ECS.Core`、`ULRE.Render.CullDiagnostics`、`ULRE.ECS.Render.Vulkan` 的符号表对六个观测会话/对拍类型匹配数为 0；`TestCullDiagnosticController`/`Comparator`/`AcceptanceRunner`/`IdentityMap`/`Partition`/`MeshletLane` 不注册目标或 CTest；保留的 7 个测试全部通过。
- 本包只在 `GPUCullSystem` 诊断块外增加既有宏守卫，没有新增 GPU 等待、回读或正常帧提交同步；ON 路径的录制定时和调用顺序保持不变。

## G12 GPU 剔除迁移证据

GPU 剔除继续由现有 `GPUCullSystem`、两阶段 HZB/可见性缓冲与同步边规范驱动，没有新增 CPU 回读、替代剔除路径或第二份 GPU 状态。`GPUDrivenCull` 示例保持原流程并构建通过；`TestSyncHZBDependency`、`TestCullOutputStreamContract`、`TestHZBDiagnosticOracle`、`TestHZBDiagnosticHistoryGate`、`TestCullDiagnosticComparator`、`TestCullAcceptanceRunner`、`TestCullDiagnosticContract`、`TestCullDiagnosticPartition` 全部通过，覆盖可见数对照、HZB 同步依赖与输出流契约。
