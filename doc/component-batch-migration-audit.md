# 实例/Impostor/Spline/粒子旧入口盘点

基线 `feat/spline-mesh-component`，仅盘点不宣称行为已验证。

## 写入口与归属

|入口|生产调用方|迁移归属|
|---|---|---|
|InstanceRenderPipeline::CreateBatch / AddBatchInstance / SetBatch* / DestroyBatch|BillboardShowcase、BillboardSpiralShowcase、GPUInstanceBatch、GPUInstanceTextureArray、GPUInstanceStaticParticles、InstanceShadowShowcase、CardShadowSelfExclusion、MultiviewSharedWorld、ImpostorShowcase、ImpostorBillboardBatch、InstanceRenderPipeline 内部卡片代理|InstanceBatchComponent + 实例同步系统；管线只保留内部代际存储|
|ImpostorBillboardBatch|ImpostorShowcase、ImpostorComponentSystem|私有 Impostor 批次适配器，由正式组件系统管理|
|ParticleRenderPipeline::BindSimulation / UnbindSimulation|GPUInstanceDynamicParticles、TestParticleRenderGPU|ParticleEmitterComponent + 世界模拟调度|
|GPUParticleSimulation::Step / Shutdown|GPUInstanceDynamicParticles、TestParticleRenderGPU、对拍探针|场景由粒子调度提交；数值探针保留独立同步验证|
|SplineMeshRenderPipeline 手动入口|已删除；剩余只读诊断供示例和测试读取|System 内部写入；仅在系统装配、退休和诊断内使用|

`src/ecs/tests` 中的批次调用属于测试夹具，也必须在旧接口封闭前迁移；`TestInstance*`、`TestBillboard*`、`TestCardShadow*`、`TestImpostor*`、`TestMultiframeOffscreenGPU`、`TestMultiviewIsolationGPU`、`TestResourceVersionGroup`、`TestTextureUseCoverageAudit`、`TestCullOutputStreamContract` 都需保留对实际提交、屏障和退休的断言，不能转成空壳测试。`GPUParticleSimulation` 的 100+60 步 CPU/GPU 数值对拍是计算探针，不是场景生产者。

## 读取与非批次相似符号

- `WorldRenderRunner` 在渲染前以只读批次视图登记 GPU indirect；`MainLightShadowSystem` 消费卡片代理；`ResourceVersionGroup` 是通用资源版本工具，不承载批次所有权。
- `GPUInstancedModelBatchComponent` / `ModelBatchSystem` 是模型模板批次，不同于通用图元/Billboard 行；Impostor 森林继续使用它。
- `InstanceRenderPipeline::GetBatch`、`GetBatchHandle`、`ReadBatchProxyDiagnostics` 只能收为内部视图；外部诊断改为实体/视图快照。
- 同名的 `CreateBatch` 若不属于实例管线，应按符号归属核实，不用文本替换处理。

## 基础边界

1. 组件行身份为 `(实体, 类型, 挂载代际)`，跨帧绑定必须核验当前行与代际；同实体同类型替换也会换代。
2. CPU 描述、修订、状态归组件；批次槽、GPU 数据和命令归系统/管线。业务不持有 Vulkan 对象，不决定最终资源销毁。
3. 旧入口迁移完成后从公开头删除，不用转发头、默认参数或 friend 测试保留双轨。
4. 每阶段通过当前 checkout 构建及有限帧验证；缺少真实 GPU 证据的包不算完成。
