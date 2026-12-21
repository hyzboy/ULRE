#pragma once

#include <cstdint>
#include <hgl/type/String.h>
#include <hgl/scene/ubo/WorldAddresses.h>
#include <hgl/scene/ubo/ShadowInfo.h>
#include <hgl/scene/ubo/LightRow.h>
#include <hgl/scene/render/RenderItemDescriptor.h>
#include <hgl/ecs/core/entity/EntityGPU.h>
#include <hgl/render/vulkan/buffer/StructView.h>
#include <vulkan/vulkan.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class BufferManager;
    class GraphicsContext;
    class EnvironmentManager;
}


namespace hgl::ecs
{
    class EntityGPUTable;
    class EntityRenderIDTable;
    class LightRowTable;
    class CameraInfoStorage;
    class WorldEntityRenderState;
    class WorldRenderData;
    class WorldRenderEnvironment;

    /**
     * @brief 世界 GPU 资源底座
     *
     * 封装世界私有的设备镜像缓冲（SSBO）、持久 ::hgl::render::vulkan::StructView、BDA 设备地址，
     * 以及每帧地址表（WorldAddresses）同步与脏行上传。
     */
    class WorldGPUResources
    {
    private:
        WorldRenderEnvironment *environment = nullptr;
        WorldEntityRenderState *entity_render_state = nullptr;
        WorldRenderData *render_data = nullptr;
        AnsiString world_name;

        // 1. 世界地址表
        ::hgl::render::vulkan::StructView<scene::WorldAddresses> *world_addresses_table = nullptr;
        ::hgl::render::vulkan::Buffer *world_addresses_buffer = nullptr;
        uint64_t world_addresses_addr = 0;

        // 2. 实体行表
        ::hgl::render::vulkan::StructView<EntityGPU> *entity_gpu_view = nullptr;
        ::hgl::render::vulkan::Buffer *entity_gpu_buffer = nullptr;
        uint64_t entity_gpu_table_addr = 0;

        // 3. 实体 4-ID 表
        ::hgl::render::vulkan::StructView<scene::RenderItemDescriptor> *entity_render_id_view = nullptr;
        ::hgl::render::vulkan::Buffer *entity_render_id_buffer = nullptr;
        uint64_t entity_render_id_table_addr = 0;

        // 4. 光源行表
        ::hgl::render::vulkan::StructView<scene::LightRow> *light_row_view = nullptr;
        ::hgl::render::vulkan::Buffer *light_row_buffer = nullptr;
        uint64_t light_row_table_addr = 0;

        // 5. 影子数据表
        ::hgl::render::vulkan::StructView<scene::ShadowInfo> *shadow_info_view = nullptr;
        ::hgl::render::vulkan::Buffer *shadow_info_buffer = nullptr;
        uint64_t shadow_info_addr = 0;

        /// P4 诊断快照注册 id（DebugBridge 关闭时恒为 0）。仅接入 P0 §2.3 点名的
        /// 世界地址表与实体行表；逐 world 资源以 name 中的 world_name 区分，owner_world=0
        /// 与既有逐 world cull 缓冲注册口径一致。Release 时先注销再释放缓冲（渲染线程，
        /// 见 ::hgl::render::vulkan::DebugCaptureQueue 生命周期契约）。
        uint64_t world_addresses_capture_id = 0;
        uint64_t entity_gpu_capture_id = 0;

    public:
        explicit WorldGPUResources(WorldRenderEnvironment *environment = nullptr,
                                   WorldEntityRenderState *entity_render_state = nullptr,
                                   WorldRenderData *render_data = nullptr,
                                   const AnsiString &world_name = "World");
        ~WorldGPUResources();

        bool InitializeWorldAddressesTable();
        bool InitializeEntityGPUTable();
        bool InitializeEntityRenderIDTable();
        bool InitializeLightRowTable();
        bool InitializeShadowInfoTable();

        void UploadEntityGPUDirtyRows(const uint32_t frame_slot);
        void UploadEntityRenderIDDirtyRows();
        void UploadLightRowDirtyRows();

        void CommitShadowInfo();
        bool SyncWorldAddresses(uint64_t transform_address = 0,
                                uint64_t model_expansion_address = 0,
                                uint64_t meshlet_work_item_address = 0,
                                uint64_t meshlet_work_item_count_address = 0,
                                uint64_t hzb_depth_address = 0,
                                uint32_t hzb_width = 0,
                                uint32_t hzb_height = 0,
                                uint32_t hzb_mip_count = 0,
                                uint64_t cull_diagnostic_address = 0,
                                uint32_t cull_diagnostic_capacity = 0,
                                uint64_t bone_offset_out_address = 0);

        uint64_t GetWorldAddressesAddress() const;

        void Release(scene::BufferManager *bm);

        // ── 访问器 ──
        ::hgl::render::vulkan::StructView<scene::WorldAddresses> *GetWorldAddressesTable() const { return world_addresses_table; }
        ::hgl::render::vulkan::Buffer *GetWorldAddressesBuffer() const { return world_addresses_buffer; }
        uint64_t GetWorldAddressesAddr() const { return world_addresses_addr; }

        ::hgl::render::vulkan::StructView<EntityGPU> *GetEntityGPUView() const { return entity_gpu_view; }
        ::hgl::render::vulkan::Buffer *GetEntityGPUBuffer() const { return entity_gpu_buffer; }
        uint64_t GetEntityGPUTableAddr() const { return entity_gpu_table_addr; }

        ::hgl::render::vulkan::StructView<scene::RenderItemDescriptor> *GetEntityRenderIDView() const { return entity_render_id_view; }
        ::hgl::render::vulkan::Buffer *GetEntityRenderIDBuffer() const { return entity_render_id_buffer; }
        uint64_t GetEntityRenderIDTableAddr() const { return entity_render_id_table_addr; }

        ::hgl::render::vulkan::StructView<scene::LightRow> *GetLightRowView() const { return light_row_view; }
        ::hgl::render::vulkan::Buffer *GetLightRowBuffer() const { return light_row_buffer; }
        uint64_t GetLightRowTableAddr() const { return light_row_table_addr; }

        ::hgl::render::vulkan::StructView<scene::ShadowInfo> *GetShadowInfoView() const { return shadow_info_view; }
        ::hgl::render::vulkan::Buffer *GetShadowInfoBuffer() const { return shadow_info_buffer; }
        uint64_t GetShadowInfoAddr() const { return shadow_info_addr; }
    };
} // namespace hgl::ecs
