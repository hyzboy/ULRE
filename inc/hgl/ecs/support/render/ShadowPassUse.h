#pragma once

#include <hgl/render/vulkan/VKRenderTarget.h>

/**
 * rh6-shadow：阴影 pass 的**附件用途登记**入口（消费方统一走这里）。
 *
 * 做什么：把「本命令单元在这一次阴影 pass 里写了哪张附件」记进命令缓冲自带的
 * `::hgl::render::vulkan::ResourceUseSet`，使这些附件在用途账上被保活，成为 `rh8-retire-gate` 退休门禁
 * 在阴影路径的输入。
 *
 * 为什么缺这一步：级联阴影深度图此前只在 **Vulkan 事务**（`::hgl::render::vulkan::RenderTargetData::TxOpen`
 * 的 `AcquireResource`）里有引用，命令单元用途集合始终为空。两套账各记各的：
 * 事务侧知道「这一帧碰过这张图」，用途侧却不知道「这条命令缓冲写过它」。
 * 退休门禁读的是后者，于是阴影附件在用途口径下等于从未被使用。
 *
 * 为什么单独成文件：登记语义只在这里落地一次，接线处才能被源码钉逐字钉住；
 * 在 `RenderTo` 里内联展开、日后再被离屏路径复刻一遍，必然漂移。
 *
 * 不做什么：不提交、不等待、不代替调用方收敛已提交的用途。阴影/离屏提交的
 * 凭据保存与完成回报属 `rh6-offscreen`（其前置含 `rh3-multi-queue`），本节点
 * 只补登记。登记后未提交的用途在命令缓冲下一次 `Begin()` 的
 * `ConfirmUseReset("cmd-begin")` 处自然销账，不会悬挂。
 *
 * 口径：
 *   * `cmd` / `attachment` / `target` 为空 ⇒ `Invalid`，reason 指名缺什么；
 *   * 命令单元不在 `Recording` 态 ⇒ `Rejected`，reason 是**当前状态名**
 *     （`ResourceUseSetStateName`），不猜完成、也不替调用方丢弃旧用途；
 *   * 目标既无颜色也无深度附件 ⇒ `Invalid`，reason=`shadow-target-no-attachment`
 *     （没有附件的目标不可能被渲染，属调用方缺陷，不静默放过）；
 *   * 其余交 `::hgl::render::vulkan::CommandBuffer::RecordResourceUse` → `::hgl::render::vulkan::ResourceUseSet::AddUse`：
 *     同一录制内同一附件键只保留一份持有；重复 Read/Write 合并进访问掩码并返回
 *     `Already`/`hold-reused`，既有槽位与租约不变。Snapshot/Present 混用才报
 *     `exclusive-usage-conflict`；跨录制仍保持原有独占约束。
 *
 * 附件身份统一取 `scene::MakeAttachmentResourceIdentity`——与事务侧同一实现，
 * 不存在第二套附件键规则。
 */
namespace hgl::ecs
{
    /// 身份入口：单张附件 → 用途登记（测试与已持有纹理的调用方使用）。
    ::hgl::render::vulkan::FrameDiag RecordShadowAttachmentUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                               ::hgl::render::vulkan::Texture2D *attachment,
                                               ::hgl::render::vulkan::ResourceUsage usage);

    /**
     * 目标入口：登记本 pass 写入的**全部**附件（颜色按下标序，其后深度），
     * 顺序与 `::hgl::render::vulkan::RenderTargetData::TxOpen` 取得事务引用的顺序一致。
     *
     * 返回首个被拒的诊断；全部成功时返回 `Ok` / `shadow-uses-registered`。
     * `refused_count` 非空时回填被拒条数（缺省附件跳过不计入）。
     */
    ::hgl::render::vulkan::FrameDiag RecordShadowTargetUses(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                            ::hgl::render::vulkan::IRenderTarget *target,
                                            uint32_t *refused_count = nullptr);
}//namespace hgl::ecs