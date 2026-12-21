#pragma once

/**
 * BufferContentSource —— GPU 载荷的**内容来源**（阶段 C11 试点前提）。
 *
 * 为什么需要它：`IndexBuffer` 只保存 type/stride/count，**不保留创建时提交的
 * 索引字节**；`CreateIndexBuffer(..., const void *data, ...)` 只表达「上传过这份数据」。
 * 于是「卸载 GPU 载荷后再恢复」缺少可恢复的最新内容 —— 没有镜像就无法证明恢复
 * 的是同一版本，也无从判断 GPU 写后镜像是否已过期。
 *
 * 本类只做三件事：
 *   1. 保存创建/重传时提交的字节（CPU 镜像）；
 *   2. 记录单调递增的内容版本；
 *   3. 在内容发生变化但镜像不可用时**明确作废**，使无损卸载被拒绝。
 *
 * 它不拥有 GPU 分配，不决定生命周期，也不参与退休判定。生命周期仍由句柄表与
 * 管理器掌握；本类只是「能不能无损卸载」这一问题的证据。
 *
 * 写入权威边界：CPU `Write`/`Map`/`Flush`、staged source 直接写入、以及本队列
 * 的 BufferToBuffer GPU copy 都会让镜像失效。**着色器侧写**（SSBO 等）没有任何
 * 可观测回调，因此只有在内容确实不被 GPU 改写、或调用方在改写后自行
 * `InvalidateContent()` 时才允许捕获镜像并宣称可无损恢复。
 *
 * 成本：镜像按需分配（未捕获时为空），所以挂在 `BufferOwner` 上每份载荷只多出
 * 一个空容器与几个计数；一旦捕获才按实际字节数占用内存，并在作废时保留容量以便
 * 同尺寸重传不再分配。
 *
 * 严禁 STL：使用 `<hgl/type/ValueArray.h>`。
 */

#include <hgl/CoreType.h>
#include <hgl/type/ValueArray.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /// 内容可恢复能力。没有能力时不得声称「无损卸载」。
    enum class BufferContentAbility : uint8
    {
        NoSource = 0,   ///< 未捕获 / 已作废：只能有损丢弃或拒绝卸载
        CpuMirror,      ///< 保留最新提交字节，可同版本重传
        Rebuildable,    ///< 可由外部确定性重建（需要上游提供证明，本步不实现）
    };

    inline const char *GetBufferContentAbilityName(const BufferContentAbility ability) noexcept
    {
        switch (ability)
        {
            case BufferContentAbility::NoSource:   return "NoSource";
            case BufferContentAbility::CpuMirror:  return "CpuMirror";
            case BufferContentAbility::Rebuildable:return "Rebuildable";
        }
        return "Unknown";
    }

    class BufferContentSource
    {
        ValueArray<uint8>     mirror;
        uint64                version = 0;  ///< 已观测到的最高内容版本（作废后保留，防止版本回退）
        uint64                bytes   = 0;
        BufferContentAbility  ability = BufferContentAbility::NoSource;

    public:

        BufferContentAbility GetAbility()    const noexcept { return ability; }
        uint64               GetVersion()    const noexcept { return version; }
        uint64               GetByteSize()   const noexcept { return bytes; }

        /// 是否持有可恢复的最新内容（能力非 NoSource 且版本有效）。
        bool HasLatestContent() const noexcept
        {
            return ability != BufferContentAbility::NoSource && version != 0 && bytes != 0;
        }

        /// 下一个可被接受的版本号（尚无内容时为 1）。
        ///
        /// 调用方在捕获前用它取版本，避免自己维护一份版本计数而与作废水位脱节。
        /// 水位用尽（UINT64_MAX）时返回 0：0 永远不是合法版本，`Capture` 会拒绝，
        /// 从而不会因回绕把旧镜像重新当成“最新内容”。
        uint64 NextVersion() const noexcept
        {
            return version == UINT64_MAX ? 0 : version + 1;
        }

        /**
         * 捕获一份 CPU 镜像（覆盖旧镜像并推进版本）。
         *
         * 版本必须**严格大于**已观测到的最高版本：同版本重传无法区分内容是否相同，
         * 更低的版本意味着调用方把旧内容当成了最新内容——两者都拒绝。作废后该水位
         * 仍保留，所以「作废 → 用旧版本重新捕获」不会让陈旧内容变回可恢复状态。
         *
         * @return false = 参数无效、版本不前移或分配失败；**现有状态不变**
         */
        bool Capture(const void *data, const uint64 byte_size, const uint64 content_version) noexcept;

        /**
         * 内容已变但镜像不可用（GPU 侧写入、外部重传失败等）：作废镜像并保留版本水位。
         * 之后 `HasLatestContent()` 为假，无损卸载必须被拒绝，直到出现更高版本的内容。
         */
        void Invalidate() noexcept;

        /**
         * 只读拷出最新镜像。
         *
         * @param wanted_version 期望版本；0 = 不校验
         * @return false = 无镜像 / 版本不符 / 容量不足；**不写坏 out**
         */
        bool CopyLatest(void *out, const uint64 capacity,
                        const uint64 wanted_version, uint64 &out_version) const noexcept;
    };
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
