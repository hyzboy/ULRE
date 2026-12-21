#pragma once

/**
 * ResourceIdentity —— Vulkan 用途账本 / 帧事务使用的**核心资源身份**。
 *
 * 为什么需要这个头：
 *  - 旧的 `scene::ResourceKey`（`uint64 owner_id` + `uint32 generation`）把「谁」和
 *    「第几代」压进两套互不相干的数字空间：buffer 的对象序号、纹理的 unique_id、
 *    同步注册表的描述 id 各自从 1 开始，键相等仅比较这两个字段。于是三个来源的
 *    首项完全可能取出同一个键，账本会把它们当成同一资源（误去重、错误独占冲突、
 *    互相代替完成证明）。
 *  - 核心身份 `hgl::ResourceRef` 是 128 位：高字是注册域（进程内唯一且永不复用），
 *    低字含 kind、24 位槽位索引与 32 位槽位代际。域不同则身份不同，代际不同则
 *    同槽复用不会命中，kind 参与比较则跨类型误用直接失效。
 *
 * 本头**不引入任何新的代际或权威状态**：它只是把「什么算一个可用身份」这一判定
 * 收成唯一入口，供 FrameSubmission / ResourceUseSet / 生产者共用。
 *
 * 有效性契约（分层，必须区分）：
 *  - `IsValid()`          —— 有域。仅说明"像某个域里的东西"。
 *  - `IsStructureValid()` —— 有域、kind 已定义、代际非 0。**账本准入的下限**。
 *  - 存活 / 可借用 / 准入开放 —— 由注册域与生命周期机制判定，本头不负责。
 *    结构有效绝不等于资源仍活着，也不等于可以销毁它。
 *
 * 纪律：
 *  - 任何超限索引/代际都必须显式失败，禁止掩码截断；本头不含截断路径；
 *  - 身份只能来自注册表分配的句柄，不接受「两个数随手一塞」；
 *  - 引用不取得销毁权：业务层不得直接或间接销毁管理侧托管资源。
 */

#include <hgl/core/ResourceHandle.h>
#include <hgl/core/ResourceDependencyGraph.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /// 用途账本与帧事务的唯一身份类型（核心 128 位资源引用，无类型擦除损失）。
    using ResourceIdentity = hgl::ResourceRef;

    /// 身份判定结论。字符串供 `FrameDiag.reason` / 日志使用。
    enum class ResourceIdentityStatus : uint8
    {
        Ok = 0,
        Empty,            ///< 高字为 0：没有注册域
        UndefinedKind,    ///< kind 不在已定义区间（含 Invalid/Count 及越界值）
        ZeroGeneration,   ///< 代际 0 保留给无效身份，不得作为真实身份
    };

    inline const char * GetResourceIdentityStatusName(const ResourceIdentityStatus status) noexcept
    {
        switch (status)
        {
            case ResourceIdentityStatus::Ok:              return "ok";
            case ResourceIdentityStatus::Empty:           return "identity-empty";
            case ResourceIdentityStatus::UndefinedKind:   return "identity-kind-undefined";
            case ResourceIdentityStatus::ZeroGeneration:  return "identity-generation-zero";
        }
        return "identity-invalid";
    }

    /**
     * 账本准入判定。
     *
     * 只做结构级检查（域、kind、代际）。调用方**不得**把 `Ok` 当作"资源还活着"：
     * 存活与借用要走注册表，销毁权归管理侧。
     */
    inline ResourceIdentityStatus ValidateResourceIdentity(const ResourceIdentity &identity) noexcept
    {
        if (identity.high == 0)
            return ResourceIdentityStatus::Empty;

        if (!identity.HasDefinedKind())
            return ResourceIdentityStatus::UndefinedKind;

        if (identity.Generation() == 0)
            return ResourceIdentityStatus::ZeroGeneration;

        return ResourceIdentityStatus::Ok;
    }

    inline bool IsUsableResourceIdentity(const ResourceIdentity &identity) noexcept
    {
        return ValidateResourceIdentity(identity) == ResourceIdentityStatus::Ok;
    }

    /// 由强类型句柄铸造身份。无效句柄（含未登记）⇒ 默认（空）身份，调用方 fail-closed。
    template<typename Tag>
    inline ResourceIdentity MakeResourceIdentity(const ResourceHandle<Tag> &handle) noexcept
    {
        if (!handle.IsValid() || !handle.IsKindOfTag())
            return ResourceIdentity();

        return ResourceIdentity::Of(handle);
    }

    /// 128 位全量比较（唯一比较口径；禁止退化成单字段比较）。
    inline bool SameResourceIdentity(const ResourceIdentity &a, const ResourceIdentity &b) noexcept
    {
        return a.low == b.low && a.high == b.high;
    }
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
