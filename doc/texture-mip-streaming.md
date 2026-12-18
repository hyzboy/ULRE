# 非 Sparse 纹理 Mip 流送契约

## 两层独立策略

- **分配上限**在创建句柄时确定，由离线源尺寸和画质/输出策略映射到真实源 Mip。目标图像一次创建，之后不缩容、不重建。
- **当前需求**只控制继续读取/上传到哪个级别。需求消失暂停后续细化，已有可采样内容继续使用，不标记失败。重新进入只补齐缺失级别。
- 例如 4K 完整链按上限 1K 创建 1K 图像（11 级），4K/2K 两级绝不读取或上传；高速经过时可停在 512 或更小级别。
- 非 Sparse 图像仍为分配上限的完整链保留显存；流送节省的是暂未需要的读取、上传与首显延迟，不是随驻留级别浮动分配显存。

## 严格资产错误

分类要求 Mip 时，源资产必须提供覆盖到 1x1 的完整链，并由 `BuildTextureMipLayout` / `PlanTextureMipAllocation` 校验。分配 1K 而资产只有单级 2K、只有部分链、尺寸/偏移非法或来源不支持真实范围读取，均直接报错并使该流送资产失败。

运行时**不**自动生成 Mip、不缩放、不改用较大源级别、不整读后丢弃高 Mip、不静默切到非流送模式。错误由后续资产 Bake 工具修复；合法的非流送分类沿用原加载语义。

## 链路

1. `BuildTextureMipLayout` 给出每级尺寸、面和文件偏移、存储字节；兼容小级别最少 8 字节、BC 格式与 Cube mip-major 六面。
2. `PlanTextureMipAllocation` 固定分配尺寸与初始低清尾部。默认展示将 <=64 的小级别尾部合并首读。
3. `LoadedFileManager::SubmitRange/SubmitRangeDirect` 只读取精确 `[offset,offset+length)`。缓存/合并键包含范围；`AsyncFileByteSource` 必须显式支持 `ReadRange`，否则返回 `UnsupportedRange`。
4. `TextureManager::CreateStreamingTexture2D/CreateStreamingTextureCube` 固定分配空图像；`UploadTextureMipRange` 用子资源范围只初始化新 Mip，不重置已发布内容。渐进任务记录真实提交 token，且仅有原件完成才结算（`require_submission_proof`）。
5. `TextureMipStreamer` 复用 `LoadedFileManager` 和 `GpuUploadQueue`。它在 `TextureStreamingSystem` 的帧驱动器内准入范围 IO/上传，并安全地移动连续可采样尾部。视图 `baseMipLevel` 随发布尾部变化，旧伴生视图保留至纹理管理侧销毁，不直接由业务释放。
6. 只有上一渲染提交前缀已被证明完成时，才刷新已注册纹理的 Bindless 描述符；未证明时延迟到下一可证明帧边界，不在录制中改写视图。未注册纹理在首次绑定时直接取得当前已发布范围。

## 状态

`TextureAsset::IsReady()` 仍表示内容可采样；首次低清尾部六面/整链完成时进入 Resident。`TextureMipStreamStatus` 额外报告固定分配尺寸、`published_base_mip/count`、实际读取/上传字节和需求状态。细化失败只暂停并保留已经发布的内容；首次覆盖失败或严格资产错误进入失败。

## 展示与验证

- `TextureMipStream2D`：512 源 RGBA8 完整链，固定分配 256；先采样 64，发布 128 后撤销需求验证暂停/不缩容，随后重入补齐 256。
- `TextureMipStreamCube`：128 六面完整链，固定分配 128；32 低清六面整级发布后细化到 128，按面完整进度发布。
- `TextureMipStreamOcta`：2D 完整链保持 Octa 投影身份，固定分配 128；32 → 64 → 128。
- `TextureMipStreamArray`：两层 512 RGBA8 完整链按完整规约异步加载；固定分配 256，全部层共同 64 尾部完成后才首次可采样，再共同到 128 / 256。任意层 32/格式/Mip 链不合契约即整组失败；逐层状态只作进度，不作为共同尾部提前公开依据。
- `IBLEnvironmentMipStream`：仅辐照度（漫反射低频）按固定 64 / 初始 32 流送，32 尾部先绑定到环境 provider，再细化到 64；预滤波 cubemap 携带粗糙度→LOD 语义，继续完整加载，BRDF LUT 不流送。环境系统在 Setup 前接受显式策略，流送失败不切换整读兜底。
- 运行时大 Mip：细化级别超过 IO/上传/在途硬预算时由 `PlanTextureMipChunk` 拆成紧凑行区域，逐块读取并上传到目标偏移；全部区域真实完成后才推进可采样 baseMip。2D、Cube（一次一个面并保持面内行区域，六面全部完成后发布）以及 Array（逐层拆区域，全部层整级完成后发布共同尾部）均已接入。纯规划函数覆盖布局边界，运行时仍要求不可分块的单块本身不超预算。

运行时的视图刷新依赖已绑定的渲染提交完成证明时钟；未绑定时保守地不刷新已注册描述符。`TestTextureMipStreaming` 覆盖布局/预算规划/严格错误及范围 IO。四个有界展示均已完成渐进发布并干净关闭。`SetScreenDemand` 接受可见候选世界尺寸、相机距离、视场和目标高度，经 `EstimateTextureDemandDimension` 计算 2 的幂需求并裁剪到固定上限；调用方撤销活动需求即可停止细化。TextureStreamingSystem 在门禁前遍历材质授权资源与几何包围球/世界矩阵，使用主相机位置、朝向、远裁面和视口高度自动调用该入口；显式 SetDemand/ClearDemand 优先且不会被自动生产者覆盖。`TextureMipStreamAuto` 展示不调用显式需求，仍自动完成 64→128→256 并干净关闭。尚未执行真实画面截图/读回与双描述符后端完整验收。
