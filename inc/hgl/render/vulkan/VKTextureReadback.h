#pragma once

#include<hgl/render/vulkan/VK.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VkContractAliases.h>

/**
 * 纹理/渲染目标读回（GPU → CPU）。
 *
 * 引擎基础功能：把整幅纹理（颜色或深度附件）同步读回 CPU 字节流，
 * 供离线处理与诊断取证使用（写图、逐像素契约、与参考数据比对）。
 *
 * 设计要点：
 * - **不改动布局跟踪**：内部从纹理跟踪的当前布局转到 TRANSFER_SRC，读完还原。
 *   布局跟踪由 `RenderCmdBuffer::EndRenderingPresent` 在渲染结束时维护
 *   （交换链颜色 → PRESENT_SRC_KHR；离屏颜色/深度 → SHADER_READ_ONLY_OPTIMAL）。
 * - **像素为原始字节**：按行主序、自上而下（与 Vulkan 图像坐标一致，无需翻转），
 *   不做任何格式转换；每像素字节数取 `GetStrideByFormat(纹理格式)`。
 * - 每次调用新建 staging buffer 与一次性命令缓冲，读完即释放，并在提交前排空图形队列
 *   ⇒ 只用于**离线/诊断**，不要放进每帧渲染热路径。
 *
 * **交换链颜色图（可呈现图）只能在帧内读回**：它只在「acquire 之后、Present 之前」是
 * 「已 acquire」状态，窗口外做布局转换/拷贝会触发真 VUID（presentable image has not been
 * acquired）。`ReadbackColorTarget` 按 `IRenderTarget::IsColorReadbackWindowOpen()` 直接拒绝
 * 窗口外的请求；帧内入口是 `SwapchainRenderTarget::SetInFrameReadbackHook()`——在该回调里
 * 调用 `ReadbackColorTarget` 即可。离屏 RT 不受此限（其附件不是可呈现图）。
 */
namespace hgl::render::vulkan
{
    /// 读回结果描述（像素本体在调用方的 ValueArray 里）
    struct TextureReadbackInfo
    {
        uint32_t width      = 0;                    ///<纹理宽（像素）
        uint32_t height     = 0;                    ///<纹理高（像素）
        uint32_t pixel_size = 0;                    ///<每像素字节数（GetStrideByFormat）
        uint32_t row_pitch  = 0;                    ///<行字节数（= width * pixel_size，本 API 不做行对齐）
        VkFormat format     = VK_FORMAT_UNDEFINED;  ///<纹理格式
        bool     is_depth   = false;                ///<是否深度（含模板）附件
        bool     valid      = false;                ///<本结构是否已填写
    };

    /**
     * 读回一张纹理的整幅内容。
     * @param device 所属设备（纹理自身不回落设备，需显式给出）
     * @param tex 目标纹理（需为 2D、单 mip、单层；格式的每像素字节数必须可知，压缩格式不支持）
     *         **且必须带 `VK_IMAGE_USAGE_TRANSFER_SRC_BIT`** —— `TextureCreateInfo` 的默认 usage 只有
     *         `TRANSFER_DST|SAMPLED`，用它建的普通纹理（含 `CreateTexture2DArray(w,h,l,…)`）回读会触发
     *         `VUID-VkImageMemoryBarrier2-oldLayout-01212` / `VUID-vkCmdCopyImageToBuffer-srcImage-00186`
     *         （驱动仍会照做，但非法）。需要时在建纹理处 `tci->usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT`；
     *         附件类（`ColorAttachmentTextureCreateInfo` / `DepthAttachmentTextureCreateInfo`）自带该位。
     * @param out_pixels 输出原始像素字节（尺寸 = row_pitch * height）
     * @param out_info 可选：尺寸/格式/步长信息
     */
    bool ReadbackTexture(Device *device, Texture *tex,
                         hgl::ValueArray<uint8_t> &out_pixels,
                         TextureReadbackInfo *out_info = nullptr);

    /// 读回渲染目标的颜色附件（color_index 越界或该附件不存在返回 false）
    ///
    /// @note 交换链 RT：只允许在 `SetInFrameReadbackHook()` 的回调（帧内提交后、Present 前）里
    ///       调用；窗口外调用被拒绝（真 VUID 的护栏），见文件头说明。
    bool ReadbackColorTarget(IRenderTarget *rt, hgl::ValueArray<uint8_t> &out_pixels,
                             uint32_t color_index = 0,
                             TextureReadbackInfo *out_info = nullptr);

    /// 读回渲染目标的深度附件
    bool ReadbackDepthTarget(IRenderTarget *rt, hgl::ValueArray<uint8_t> &out_pixels,
                             TextureReadbackInfo *out_info = nullptr);

    /**
     * 一组附件的读回条目（批次捕获的最小单位）。
     *
     * 输入：`texture`（必填，需带 TRANSFER_SRC usage）。
     * 输出：`info`（几何/格式）、`offset`/`byte_count`（在合并缓冲里的区间）、
     *       `error`（失败时的稳定原因串，成功为 nullptr）。
     */
    struct TextureBatchReadbackItem
    {
        Texture *texture        = nullptr;    ///<待读回的纹理（输入）
        TextureReadbackInfo info;             ///<几何与格式（输出）
        uint64_t offset         = 0;          ///<在合并像素缓冲里的字节偏移（输出）
        uint64_t byte_count     = 0;          ///<本条目字节数（输出）
        const char *error       = nullptr;    ///<条目级失败原因（输出，成功为 null）
    };

    /**
     * **一批**附件一次性读回：一张 staging buffer、一条命令缓冲、一次提交、一次**有界**等待。
     *
     * 与 `ReadbackTexture` 的区别（批次 D 的硬约束）：
     * - 不用 `vkQueueWaitIdle`：同队列的提交天然按提交顺序执行，捕获命令缓冲在本帧
     *   提交之后入队即可保证读到本帧结果，排空整条队列会把无关工作一起卡住。
     * - 不用 `UINT64_MAX` 的无界 fence 等待：`timeout_ms` 到点即失败，且 GPU 仍可能引用的
     *   fence/命令缓冲/staging 一律**不销毁**，转入限容退休队列，等信号量到齐后再回收；
     *   退休队列满时直接拒绝新批次（背压），不会泄漏也不会 use-after-free。
     * - 屏障端点取纹理**真实跟踪到的当前布局**，还原到同一布局；不改布局镜像、不猜前驱。
     * - 整批要么全部成功，要么整批失败（同帧一致性优先于部分结果）。
     *
     * @param device       所属设备
     * @param items        条目数组，`count` 项；就地填写输出
     * @param count        条目数（0 视为非法）
     * @param out_pixels   合并像素输出（长度 = 所有条目区间之和，含按 256 对齐的间隙）
     * @param max_total_bytes 批次字节硬上限（含对齐间隙），超限整批失败
     * @param timeout_ms   fence 等待上限（毫秒，0 视为非法）
     * @param out_error    失败原因（稳定字符串）
     * @return 全部条目成功才为 true
     */
    bool ReadbackTextureBatch(Device *device,
                              TextureBatchReadbackItem *items,
                              uint32_t count,
                              hgl::ValueArray<uint8_t> &out_pixels,
                              uint64_t max_total_bytes,
                              uint64_t timeout_ms,
                              const char **out_error = nullptr);

    /// 有界等待缺省值（毫秒）；批次捕获用它把「GPU 卡死」变成可见失败而不是挂死。
    constexpr uint64_t kTextureBatchReadbackTimeoutMs = 15000;

    /// 尝试回收已到期的退休项（在每次批次读回入口自动调用；也可由帧边界显式调用）。
    /// @return 本轮回收掉的条目数
    uint32_t RetirePendingReadbacks();

    /// 当前在途（GPU 仍可能引用）的退休项数量，用于背压判定与诊断。
    uint32_t GetPendingReadbackRetirementCount();

    /// 指定设备的挂账数量（不创建账本）。多设备时必须用这个重载，不能取全局和。
    uint32_t GetPendingReadbackRetirementCount(Device *device);
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
