/**
 * PipelineMaterialRenderer.h - ECS Pipeline材质渲染器
 *
 * 参照 PipelineMaterialRenderer 设计，但支持 ECS 版本的 Assignment Buffers
 * 职责：
 * - 执行ECS渲染命令
 * - 管理渲染状态（VertexAttribBuffer绑定、IBO绑定等）
 * - 处理直接绘制和间接绘制
 * - 与 TransformAssignmentBuffer 配合
 */

#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/ecs/support/pipeline/RenderPassSlot.h>

#include<hgl/render/vulkan/VK.h>
#include <hgl/ecs/core/render/RenderItem.h>
#include<hgl/mtl/MeshShaderLimits.h>
#include <hgl/mtl/PipelineConfig.h>
#include<hgl/scene/geo/VKGeometry.h>
#include <hgl/core/ResourceHandle.h>
#include<hgl/render/vulkan/VKFrameSubmission.h>
#include <hgl/shader/contract/GpuCullContract.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class RenderContext;
    class BufferManager;
}

namespace hgl
{

    namespace ecs
    {
        class TransformAssignmentBuffer;
    }
}

namespace hgl::ecs
{
    struct MaterialBatch;

    enum class CullOutputStreamMask : uint32_t
    {
        EarlyOnly = 1u,
        LateOnly = 2u,
        EarlyAndLate = 3u
    };

    /// 本批 dispatch 档的**组大小**（唯一真源）：线（LineQuad）1 线程 1 段 ⇒ 64 段/组；
    /// 其余（VertexPassthrough）跨步协作 ⇒ 192 顶点/组。**GPU gather 侧不吃硬编码**：
    /// 该值经 `GPUCullSystem::SetBatchLayout` 下发进批信息行（`BatchInfoRow.group_size`）。
    inline uint32_t MeshDispatchGroupSize(const bool is_lines)
    {
        return is_lines ? ::hgl::mtl::kMeshLineQuadMaxInvocations
                        : ::hgl::mtl::kMeshVertexPassthroughMaxVertices;
    }


    /**
     * ECS Pipeline材质渲染器
     *
     * 与 PipelineMaterialRenderer 功能相同，但接受 ECS 版本的 Assignment Buffers
     */
    class PipelineMaterialRenderer
    {
    private:
        // === 核心标识 ===
        ::hgl::render::vulkan::ShaderProgram* material;                          ///<材质
        ::hgl::render::vulkan::Pipeline* pipeline;                          ///<管线

        /// 管线的**本体身份**（图形管线句柄由所属 `::hgl::render::vulkan::RenderPass` 分配）。
        /// 绘制前必须据此登记 Read 用途：`::hgl::render::vulkan::Pipeline*` 只是裸指针，退休侧看不到它。
        PipelineHandle pipeline_handle;

        // === 渲染状态缓存 ===
        ::hgl::render::vulkan::RenderCmdBuffer* cmd_buf;                    ///<当前渲染命令缓冲

        bool material_is_mesh = false;                      ///<材质是否含 mesh stage（间接 flush 分派）
        const MaterialBatch *cur_owner_batch = nullptr;     ///<当前材质批（间接 flush 取 icb_mesh_tasks）
        uint32_t cur_pass_index = RenderPassSlot::Main;     ///<T4c3c：当前 render pass（切片按 pass 取）
        CullOutputStreamMask cur_output_stream_mask = CullOutputStreamMask::EarlyOnly;
        bool engaged_logged_ = false;                       ///<批 1.3 C5：一次性「间接 flush 已启用」日志闩（每实例，非进程级）
        bool indirect_use_refused_logged_ = false;           ///<rh6-main-draw：一次性「ICB 用途登记被拒」日志闩（每实例）
        bool model_indirect_use_refused_logged_ = false;     ///<rh6-model-indirect：一次性「模型数据用途登记被拒」日志闩（每实例）

        /**
         * 处理间接渲染（mesh：一条 vkCmdDrawMeshTasksIndirectEXT multi-draw）
         */
        void ProcIndirectRender(hgl::shader::contract::CullOutputStream stream);


    public:
        PipelineMaterialRenderer(::hgl::render::vulkan::ShaderProgram* m, ::hgl::render::vulkan::Pipeline* p,
                                 PipelineHandle h = PipelineHandle());

        /**
         * 执行渲染
         * @param rcb 渲染命令缓冲
         * @param transform_buffer ECS Transform分配缓冲（可为空）
         * @param owner_batch 所属材质批（间接命令 + 参数表）
         */
        /// T4c4-3：CPU 绘制批（`DrawBatch`）已删 ⇒ 不再有 `batches`/`batch_count` 入参；
        /// 批的绘制一律走 GPU 剔除输出的切片（接管批），无 CPU 兜底。
        void Render(::hgl::render::vulkan::RenderCmdBuffer* rcb,
                    TransformAssignmentBuffer* transform_buffer,
                    const MaterialBatch *owner_batch,
                    scene::RenderContext *render_context,
                    uint32_t camera_row,
                    uint32_t pass_index,
                    CullOutputStreamMask output_stream_mask = CullOutputStreamMask::EarlyOnly,
                    const ::hgl::mtl::MaterialPipelineConfig *pipeline_config_override = nullptr,
                    bool enable_meshlet_hiz = false);

        /**
         * rh6-main-draw「提交登记」：把本次间接绘制对 ICB 的**读依赖**登记进命令缓冲的资源用途集合。
         *
         * 为什么必须登记：`DrawMeshTasksIndirect` 只吃裸 `VkBuffer`，资源身份（owner_id +
         * generation）只有在还持有 `BufferHandle` 的这里才取得到。登记之后 `VKQueue` 提交时
         * 才会把该用途与真实提交 token 绑定，退休闸门才可能拿到「已证明完成」的证据；
         * 不登记则提交证据覆盖不到 icb，行号/缓冲复用只能继续靠启发式
         * （见 doc/resource-handle-r4-reference-gate.md §B/§F）。
         *
         * 口径（与 `GpuUploadQueue` 的登记路径同语义）：
         *  - 同键 `Read` 去重并累加复用计数 ⇒ 返回 `Already`（多流/多批共用一个 ICB 时天然幂等）；
         *  - 同命令同代际已有 `Write` ⇒ 返回 `Already`，复用 compute 写的保活，不重新申请独占用途；
         *  - 用途集合不在 `Recording` ⇒ `Rejected`；槽位用满 ⇒ `Blocked` 且不改动任何状态；
         *  - 句柄借不到（已失效/被回收）⇒ `Invalid`。
         *
         * 失败**不阻断绘制**：三种失败都只让本轮证据缺失，不影响这条绘制命令本身的有效性；
         * 跳过绘制换来的是画面缺失而非安全。调用方按返回值记账告警即可。
         *
         * 公开为静态入口，是为了让契约测试跑**同一份实现**，而不是复刻一份语义。
         */
        static ::hgl::render::vulkan::FrameDiag RecordIndirectDrawUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                     scene::BufferManager *buffer_manager,
                                                     BufferHandle icb_handle);

        /**
         * 同一登记逻辑的身份入口：调用方已经持有 `::hgl::render::vulkan::BufferOwner`（真机测试、或已自行借用的路径）
         * 时直接用它取 `GetResourceIdentity()`，省掉一次句柄借用。
         *
         * 拆成两层是为了让「身份 → 用途」这段可在没有 `BufferManager`（即没有
         * `GraphicsContext`）的环境下被真实命令缓冲验证；上面那个入口只负责
         * 「句柄 → 借用 → 委托」，生产下发点用的仍是它。
         */
        static ::hgl::render::vulkan::FrameDiag RecordIndirectDrawUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                     const ::hgl::render::vulkan::BufferOwner *icb_owner);

        /**
         * rh6-model-indirect「模型数据登记」：间接绘制除了读 ICB，mesh/task 阶段还按根地址读
         * 本批的模型数据缓冲（per-draw 参数表、L2W 索引表、DataIndex 行表、L2W 变换表）。
         * 这些读依赖此前完全不在用途集合里 ⇒ 提交完成证据覆盖不到它们，行/缓冲复用只能靠启发式。
         *
         * 与 `RecordIndirectDrawUse` 同语义（Read 共享、同键去重返回 `Already`、非 Recording 拒绝），
         * 只是 reason 前缀换成 `model-indirect-`，便于证据链区分是哪一类读缺口。
         */
        static ::hgl::render::vulkan::FrameDiag RecordModelIndirectUse(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                      const ::hgl::render::vulkan::BufferOwner *data_owner);

        /**
         * 批级聚合入口：把本批本次间接绘制会读到的模型数据缓冲逐个登记。
         *
         * 覆盖四类（缺省为空指针的跳过，不算失败——批本来就可能没有该类数据）：
         *  `mesh_draw_params_buffer` / `l2w_index_buffer` / `material_data_index_rows_buffer`
         *  以及 `transform_buffer->GetTransformDataBuffer()`。
         *
         * 返回首个非 Ok 诊断（全部成功时返回 Ok/"model-indirect-uses-registered"）；
         * `refused_count` 非空时回填被拒条数。失败同样**不阻断绘制**。
         */
        static ::hgl::render::vulkan::FrameDiag RecordModelIndirectUses(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                       const MaterialBatch *batch,
                                                       TransformAssignmentBuffer *transform_buffer,
                                                       uint32_t *refused_count = nullptr);
    };
}//namespace hgl::ecs
