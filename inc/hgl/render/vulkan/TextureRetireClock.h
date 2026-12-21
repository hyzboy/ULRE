#pragma once

#include<cstdint>
#include<hgl/render/vulkan/VkContractAliases.h>

/**
 * @brief 纹理 / bindless 槽位的退休时钟（rh7-texture-bindless-clock-migration，R3-G）。
 *
 * 为什么单独立一个头：`TextureManager` 的待删纹理表与 `BindlessSlotAllocator` 的退休槽表
 * 是**同一所有权切片** —— 一张纹理退休时，它的 bindless 槽号同时进入退休表。两边若各用
 * 一套时钟（一边帧计数、一边提交计数），就会出现「槽号已复用、纹理本体还没删」或反过来的
 * 窗口，shader 采到别人的图（ABA）。所以阈值算法必须**只有一份**，两边共用。
 *
 * ── epoch 时钟契约（R3-G）────────────────────────────────────────────────
 * `ready_epoch` / `proven_completed_epoch` 必须是**同一个** `Queue` 实例的
 * 「已成功提交」计数（`Queue::GetSubmitCount`，未提交 / 提交失败的帧不推进）
 * 与「已证明完成」水位（`Queue::GetProvenCompletedSerial`）。
 * **禁止使用帧计数**（如 `WorldRenderRunner::GetRenderSubmissionSerial`、
 * `TextureManager` 旧有的 `texture_frame_serial_`）—— 帧计数在跳过渲染、渲染失败、
 * 多世界交替时照样推进，用它当凭据等于把「过了几帧」当成「GPU 用完了」。
 *
 * 口径与 `GeometryRetirement.h`（R5-c/d）、`ActiveRowPool.h` 完全一致：
 *   · 没有凭据（提交计数 0）⇒ 不造阈值，退回 `UINT64_MAX` 永久 pin；
 *   · 没有水位（已证明完成 0）⇒ 一个都不回收；
 *   · `UINT64_MAX` 阈值 = 永久 pin，运行期水位永不放行，由关闭序列整体清理。
 *
 * ⚠ 与 geometry 同样的已知边界（S1 结论，本步不消除）：固定宽限**不是完成证明**。
 * 「已录制但尚未提交」的命令不进 `GetSubmitCount()`，宽限再大也覆盖不了。真正的
 * 不可变提交 token + 完成证明租约由 `rh7-production-retire-wiring` 接线；在那之前
 * 本时钟只把「帧计数」这一**错误基准**换成「提交计数」这一**正确基准**，
 * 不声称已经具备完整的 GPU 完成证明。
 */

namespace hgl::render::vulkan
{
    /**
     * @brief 有界退休的宽限：以「已成功提交」次数计。
     *
     * 与 `kGeometryRetireEpochDelay` / `MaterialTextureConfigurationRetireEpochDelay`
     * 同一量级（3 次提交），覆盖「提交 → 完成」的抖动。
     * 不得因为「等得起更多帧」就调大它来换取运行期可卸载。
     */
    constexpr uint64_t kTextureRetireEpochDelay=3ull;

    /**
     * @brief 由「退休那一刻的提交计数」推出有界阈值 —— 全套逻辑的**唯一算法**。
     *
     * `submit_serial == 0` ⇒ `UINT64_MAX`：队列未绑定、或从未成功提交过。此时
     * 「0 + 3」会被误当成一个真实且很容易追平的水位（假证明 = UAF 方向），必须退回 pin。
     *
     * 提出来成纯函数是为了能逐个边界断言（0 不造凭据、+delay、单调），
     * 而不是把安全性定义藏进 `Destory` / `Retire` 里靠读源码相信。
     */
    inline uint64_t TextureRetireEpochFromSubmit(const uint64_t submit_serial)
    {
        return (submit_serial>0ull)?(submit_serial+kTextureRetireEpochDelay):UINT64_MAX;
    }

    /**
     * @brief 运行期凭据判定：纯函数，无设备依赖 ⇒ 单测可直接钉边界。
     *
     * 三个条件缺一不可：
     * - `ready_epoch` 必须**有限**：`UINT64_MAX` 是 pin 的阈值，任何有限水位都不能放行；
     * - `proven_completed_epoch` 必须**非 0**：0 是「没有水位」的 fail-closed 哨兵，
     *   不是「第 0 次提交已完成」。少这一条，未绑定队列时 `ready_epoch==0` 的记录会被误收；
     * - 水位必须**追平**阈值：`>=` 而不是 `>`，因为 `ready_epoch` 本身就是「最早可回收」。
     */
    inline bool TextureRetireEpochProven(const uint64_t ready_epoch,
                                         const uint64_t proven_completed_epoch)
    {
        return UINT64_MAX!=ready_epoch
            && 0ull!=proven_completed_epoch
            && proven_completed_epoch>=ready_epoch;
    }
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
