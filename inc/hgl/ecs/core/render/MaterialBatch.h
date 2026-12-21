#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/ecs/support/pipeline/RenderPassSlot.h>

#include<hgl/ecs/core/render/ShaderProgramPipelineKey.h>
#include<hgl/ecs/support/pipeline/PipelineMaterialRenderer.h>
#include<hgl/render/contracts/DescriptorSetTypeDef.h>
#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/type/ValueArray.h>
#include<hgl/core/ResourceHandle.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class BufferManager;
}

namespace hgl
{
    namespace graph { struct CameraInfo; }

    namespace ecs
    {
        class TransformAssignmentBuffer;
        class PipelineMaterialRenderer;
    }
}

namespace hgl::ecs
{
    // Forward declaration
    class RenderItem;

    /**
     * ::hgl::render::vulkan::ShaderProgram batch - holds render items with same material/pipeline
     * Similar to hgl::scene::PipelineMaterialBatch
     *
     * Manages rendering of all items with the same material/pipeline combination
     * Supports both direct and indirect rendering
     */
    struct MaterialBatch
    {
    public:

        ShaderProgramPipelineKey                key;                                        ///<材质/管线键

        /// EDS 1/2/3：本批的**动态渲染状态**（cull / depth test / depth write / depth compare /
        /// blend / overlay / wireframe ...）。管线对象不带状态（见
        /// `inc/hgl/render/vulkan/pipeline/VKPipeline.h`），绘制期由 `PipelineMaterialRenderer` 用本字段
        /// 下发一次 `ApplyPipelineState`。它来自 `key`（合批键的一部分）⇒ 形态不同的图元
        /// 不会落进同一批。
        ::hgl::mtl::MaterialPipelineConfig      pipeline_config;                            ///<本批动态渲染状态

        hgl::shader::contract::MaterialDepthPrepassRole depth_prepass_role =
            hgl::shader::contract::MaterialDepthPrepassRole::None;
        ::hgl::render::vulkan::Pipeline *                       depth_prepass_pipeline = nullptr;           ///<深度预通道管线（非拥有）
        ::hgl::mtl::MaterialPipelineConfig      depth_prepass_config;                       ///<深度预通道动态状态

        ValueArray<RenderItem *>                items;                                      ///<渲染项列表
        ::hgl::render::vulkan::Device *                   device                  = nullptr;          ///<设备指针
        scene::BufferManager *                  buffer_manager          = nullptr;          ///<缓冲区管理器

        // IndirectMeshDraw：mesh shader 间接命令（{X=组数, Y=实例数, Z=1}）+ per-draw 参数表。
        // ⚠ 本组指针**非拥有**：接管后指向 GPU 剔除的输出（`GPUCullSystem::ApplyGPUCullOverrideHook`），
        //   CPU 侧构建链已随 T4c4-3 的遗留整删（非接管批不画 ⇒ 无需 CPU 表）。
        ::hgl::render::vulkan::IndirectMeshTaskBuffer *          icb_mesh_tasks          = nullptr;          ///<mesh 间接命令缓冲（非拥有；CPU 侧观测）
        BufferHandle                             icb_mesh_tasks_handle;                      ///<mesh 间接命令缓冲句柄（GPU 侧门控访问凭证）
        ::hgl::render::vulkan::Buffer *                    icb_count_buffer        = nullptr;          ///<mesh 间接绘制计数缓冲（非拥有；GPU 动态计数）
        ::hgl::render::vulkan::Buffer *                    mesh_draw_params_buffer = nullptr;          ///<mesh per-draw 参数表 SSBO（非拥有）

        // Per-batch L2W index rows SSBO — written in draw order so gl_InstanceIndex
        // directly maps to the correct L2W matrix slot.
        ::hgl::render::vulkan::Buffer *                   l2w_index_buffer        = nullptr;      ///<每批 L2W 索引表 SSBO（非拥有；接管后 = 剔除输出）

        // Per-batch material instance address rows SSBO — each row carries the
        // payload and texture-reference index for one draw item.
        ::hgl::render::vulkan::Buffer *                   material_data_index_rows_buffer   = nullptr;  ///<每批 DataIndex 行表 SSBO（非拥有；接管后 = 剔除输出）
        uint64_t                                texture_reference_base_addr       = 0;        ///<当前材质对应的 MaterialTextureReferencePool GPU 基址
        uint64_t                                world_addresses_address           = 0;        ///<本批次所属**世界表**（WorldAddresses）本帧槽的基址；pc_root 用

        // GPU-Driven 渲染管线覆盖支持
        bool                                     gpu_driven_override               = false;    ///<该批次是否为 GPU-Driven 托管（ICB / 行表全由剔除输出提供；CPU 侧生成链已删）

        // T3i（③ 多批）：本批在剔除输出里的切片。**实例化渲染（T5）起切成两个
        // 互不相交的编号空间**——它们落在**不同的 GPU 缓冲**上，因此可以各自独立编址：
        //
        //   · **命令空间** `cmd_base/cmd_count`：ICB 与 `cmds_out`（每桶一条命令）。
        //     下标 = pass 块内绝对桶号（`BatchBlockBase(pass) + bucket`）。绘制侧
        //     `first = cmd_base × 12`、`maxDrawCount = cmd_count`、cmds push 偏移
        //     `cmd_base × 8` ⇒ 着色器内 `gl_DrawID` 是**桶在块内的相对序号**。
        //   · **实例空间** `inst_base/inst_rows`：`l2w_out` 与 `mtl_out`（每实例一行）。
        //     行号是 arena 绝对行号，push 偏移恒为 **0** ⇒ 着色器直接用
        //     `gl_InstanceIndex` 寻址，一条命令即可承载整桶实例（`groupCountY = 幸存数`）。
        //
        // 为什么必须切成两套编号：一条 draw 命令现在承载 N 个实例 ⇒ "每实例一行命令"
        // 的前提消失，命令行与实例行不可能再共用同一个行号（否则 N 个实例会覆盖掉
        // 相邻桶的命令行）。
        //
        // T4c3c：切片**按 pass 存**（下标 = `RenderPassSlot`）。
        // 为什么必须按 pass：批对象**跨 pass 共享**（主帧与阴影复用同一张 `materialBatches`
        // 表），而两个 pass 各有自己的批块与竞技场扇区（`BatchBlockBase` / `ArenaSectorBase`）
        // ⇒ 只存一套的话，后接管的 pass 会**覆盖**前一个的切片 ⇒ 绘制侧拿别的 pass 的行基址
        // 画（实测：CascadeShadowMap 挂死）。
        // 注意 `gpu_driven_override` **保持单份**：它是"本帧装配是否被接管"的批级事实，
        // 批装配侧的跳过判据读的就是它，与 pass 无关（2026-10-14 批 D 删掉 CPU 侧 ensure/write 后判据点变少）。
        struct GpuSlice
        {
            uint32_t cmd_base   = 0;   ///<命令空间起点（pass 块内**绝对**桶号；ICB/cmds 行号）
            uint32_t cmd_count  = 0;   ///<命令条数（= 本批素材桶数；绘制 maxDrawCount）
            uint32_t inst_base  = 0;   ///<实例空间起点（arena 绝对行号；本批首个桶的实例行）
            uint32_t inst_rows  = 0;   ///<本批占用的实例行数（= Σ 桶容量）
        };

        GpuSlice                                 gpu_slice[RenderPassSlot::Count];

        /// 本 pass 的切片（越界 pass 由调用点 fail-fast；这里不做钳位，下标直取）。
        const GpuSlice &GetGpuSlice(uint32_t pass_index) const { return gpu_slice[pass_index]; }

        TransformAssignmentBuffer *          transform_buffer        = nullptr;          ///<Transform分配缓冲(非拥有；由 TransformSystem 持有——系统销毁后此指针失效，勿跨帧缓存系统指针，A6)



        PipelineMaterialRenderer *           renderer                = nullptr;          ///<ECS渲染器实例
        PipelineMaterialRenderer *           depth_prepass_renderer  = nullptr;          ///<深度预通道专用渲染器（非拥有管线）

    public:

        MaterialBatch(const ShaderProgramPipelineKey& k, ::hgl::render::vulkan::Device* dev = nullptr, scene::BufferManager* bm = nullptr);
        ~MaterialBatch();

        void Clear();
        void AddItem(RenderItem* item);
    };
}//namespace hgl::ecs
