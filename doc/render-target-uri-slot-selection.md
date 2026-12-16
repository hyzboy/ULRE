# PerFrame RenderTarget URI 槽选择接口评估（R6，可选扩展）

## 当前语义（已确认）

`RenderTargetManager::CreateAttachments` 在创建全部附件后仅把第 0 个附件集合（`colors[0..color_count)` 与 `depths[0]`）绑定到 `rt:<name>` URI。代码注释明确写明：

> URI 寻址保留单附件语义：共享模式绑定唯一集合，PerFrame 模式绑定第 0 帧。

即 PerFrame 多槽目标通过 `rt:` 名称采样时读取槽 0，而不是“跟随当前提交槽”。已有测试与文档按此单附件语义工作，不属于回归。共享/逐帧多槽的真实内容验证使用 `OffscreenRenderTarget::GetFrameColorTexture(slot)` / `GetFrameDepthTexture(slot)` 与显式读回完成（见 `TestMultiframeOffscreenGPU`）。

## 需求判断

- 当前需求（多视图/多离屏 RT 独立与逐槽结果验证）不需要 URI 跟随或选择非零槽；强制让 `rt:` 随提交轮转反而会让异步采样/材质缓存出现不可判定时序。
- 若未来需要采样历史槽、特定在途槽或调试输出指定槽，显式槽选择比隐式跟随更安全：调用方明确知道自己要哪一帧。
- 若要新增，必须保证默认 `rt:<name>:color0` 与 `rt:<name>:depth` 仍绑定槽 0（零兼容破坏）。

## 建议 API 形态（仅设计，不在本轮实现）

1. **显式槽选择绑定 API（优先）**：在纹理/材质绑定层提供 `BindRenderTargetSlot(target, attachment, slot)` 或在 `TextureAsset` 增加槽索引字段，由使用方显式选择槽；`TextureManager` 维护每槽独立 asset handle 或在解析时按槽索引取纹理。
2. **URI 语法扩展（次选）**：例如 `rt:<name>:color0@<slot>`；必须由 `TextureURI` 正规解析、验证 `slot < attachment_frame_count`，缺省无 `@` 时仍为槽 0；共享模式（frame count=1）传 `@1` 返回明确错误，不静默退化。
3. 无论哪种方式，槽选择结果都必须参与 RT 重建/释放的句柄失效与 revision 更新，避免旧纹理句柄悬挂。

## 本轮结论

R6 作为可选扩展**暂不实现代码**：当前没有需要采样非零槽的真实消费者，且 URI 槽语义需要与材质缓存/重建修订号一起评审。若后续有需求，按“显式槽选择 API 优先、URI 扩展次选”的方案单独立项并补兼容性测试。
