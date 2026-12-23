#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

// RootAddressPush.h — RootAddresses push constant 填充与下发（地址根入口）
//
// SSBO 全 BDA 化后，shader 每个 buffer_reference 起点都需要一个地址来源。地址分两类：
//   · **全局 / 长期有效**：全部收在全局地址表（GlobalAddresses SSBO）里，push 只带该表
//     的基址（addr_global_addresses，表内寻址）；
//   · **每批 / 每材质 / 本字体**：同帧内逐批不同，只能随 push 走（本批的 8 个表地址）。
// 二者合成一个 92B push constant block（RootAddresses，ShaderBufferSources.h X 列表），渲染路径
// 每 MaterialBatch/每绘制路径渲染前 PushConstants 一次（每材质一次的开销可忽略——
// push 的是当批表地址，不是 per-draw 数据；一次 vkCmdDrawMeshTasksIndirectEXT 内
// N 命令共享同一份，gl_DrawID 仍查行表，不违反间接合批）。
//
// 前提：
//   - 表 buffer 以 SHADER_DEVICE_ADDRESS usage 创建（A1，CreateSSBO 全带）；
//   - GetBufferDeviceAddressAligned16 对非 16B 对齐基址 fail-fast（A2）；
//   - 未拥有的表传 nullptr → 地址 0：shader 只在被本材质消费的地址上解引用，
//     0 地址不触达即安全（与 MeshDrawParams 行整表清零同语义）。
//
// 参数统一取 GPUBuffer*：调用方持有 Buffer*，经 GetGPUBuffer() 得到该接口，
// null 检查后传入即可（文本三表同样是 Buffer + 数组视图，不再有镜像容器）。

#include<hgl/mtl/ShaderBufferSources.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/buffer/GPUBuffer.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/shader/contract/GpuCullContract.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    inline void PushRootAddresses(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                  ::hgl::render::vulkan::Device *dev,
                                  const VkPipelineLayout layout,
                                  const uint64_t addr_global_addresses,
                                  const uint64_t addr_world_addresses,
                                  ::hgl::render::vulkan::GPUBuffer *mesh_draw_params,
                                  ::hgl::render::vulkan::GPUBuffer *l2w                     = nullptr,
                                  ::hgl::render::vulkan::GPUBuffer *l2w_index               = nullptr,
                                  ::hgl::render::vulkan::GPUBuffer *mtl_data_addrs          = nullptr,
                                  uint64_t    addr_texture_references = 0,
                                  ::hgl::render::vulkan::GPUBuffer *text_char_info          = nullptr,
                                  ::hgl::render::vulkan::GPUBuffer *text_char_style         = nullptr,
                                  ::hgl::render::vulkan::GPUBuffer *text_char_inst          = nullptr,
                                  uint32_t    camera_row              = 0,
                                  // T3i（③ 多批）：共享竞技场切片偏移（字节）。追加在末尾
                                  // ⇒ 既有位置参数调用不受影响。调用方负责保证偏移后
                                  // 地址仍满足各引用声明的对齐（row_base % 4 == 0）。
                                  VkDeviceSize mesh_draw_params_offset = 0,
                                  VkDeviceSize l2w_index_offset        = 0,
                                  VkDeviceSize mtl_data_addrs_offset   = 0,
                                  uint32_t draw_pass_flags = static_cast<uint32_t>(
                                      hgl::shader::contract::DrawPassFlag::EnableMeshletHiz),
                                  // Optional already-resolved BDA override for per-instance
                                  // material rows owned by BufferManager handles.
                                  uint64_t mtl_data_addrs_addr_override = 0,
                                  // Optional second camera row for view-dependent instance
                                  // transforms. UINT32_MAX keeps the active camera row.
                                  uint32_t reference_camera_row = UINT32_MAX,
                                  // Optional already-resolved BDA overrides for pooled
                                  // ranges (BufferRangePool); 0 keeps the GPUBuffer-derived address.
                                  uint64_t mesh_draw_params_addr_override = 0,
                                  uint64_t text_char_info_addr_override = 0,
                                  uint64_t text_char_style_addr_override = 0,
                                  uint64_t text_char_instance_addr_override = 0)
    {
        if (!cmd || !dev || !layout)
            return;

        // 全局地址表基址是本次 push 的根入口：为 0 时 shader 解引用 0 基址 = UB / 设备丢失
        //（0 VUID 判据抓不到），因此缺地址要显式吼一次，而不是静默当「未绑定」。
        if (addr_global_addresses == 0)
        {
            static bool warned_missing_table = false;
            if (!warned_missing_table)
            {
                warned_missing_table = true;
                MLogWarningF(ECSCore,"[PushRootAddresses] addr_global_addresses=0 —— 全局地址表地址缺失（shader 解引用即 UB；查 GlobalSSBOBufferRegistry 是否已初始化）");
            }
        }

        ::hgl::mtl::RootAddresses ra{};

        const auto fill = [&](uint64_t &slot, ::hgl::render::vulkan::GPUBuffer *gpu, VkDeviceSize offset = 0)
        {
            if (gpu)
                slot = dev->GetBufferDeviceAddressAligned16(gpu->GetVkDeviceBuffer()) + offset;
        };

        ra.addr_global_addresses     = addr_global_addresses;
        ra.addr_world_addresses      = addr_world_addresses;
        fill(ra.addr_batch_mesh_draw_params, mesh_draw_params, mesh_draw_params_offset);
        fill(ra.addr_l2w,                 l2w);
        fill(ra.addr_l2w_index,           l2w_index,          l2w_index_offset);
        fill(ra.addr_mtl_data_addrs,      mtl_data_addrs,     mtl_data_addrs_offset);
        if (mtl_data_addrs_addr_override != 0)
            ra.addr_mtl_data_addrs = mtl_data_addrs_addr_override;
        ra.addr_texture_references = addr_texture_references;
        fill(ra.addr_text_char_info,      text_char_info);
        fill(ra.addr_text_char_style,     text_char_style);
        fill(ra.addr_text_char_instance,  text_char_inst);
        if (mesh_draw_params_addr_override != 0)
            ra.addr_batch_mesh_draw_params = mesh_draw_params_addr_override;
        if (text_char_info_addr_override != 0)
            ra.addr_text_char_info = text_char_info_addr_override;
        if (text_char_style_addr_override != 0)
            ra.addr_text_char_style = text_char_style_addr_override;
        if (text_char_instance_addr_override != 0)
            ra.addr_text_char_instance = text_char_instance_addr_override;
        ra.camera_row   = camera_row;
        ra.draw_pass_flags = draw_pass_flags;
        ra.reference_camera_row = reference_camera_row == UINT32_MAX
            ? camera_row : reference_camera_row;

        cmd->PushConstants(layout, &ra, sizeof(ra));
    }

    /// Per-record callers that already registered raw BDA reads through a BufferRangePool
    /// (for example TransformReadBinding) push those verified addresses directly instead of
    /// deriving an address from an unrelated whole-buffer pointer.
    inline void PushRootAddressesWithRawTransform(::hgl::render::vulkan::RenderCmdBuffer *cmd,
                                                  ::hgl::render::vulkan::Device *dev,
                                                  const VkPipelineLayout layout,
                                                  const uint64_t addr_global_addresses,
                                                  const uint64_t addr_world_addresses,
                                                  ::hgl::render::vulkan::GPUBuffer *mesh_draw_params,
                                                  const uint64_t raw_l2w_address,
                                                  const uint64_t raw_l2w_index_address,
                                                  const uint32_t camera_row)
    {
        if (!cmd || !dev || !layout || raw_l2w_address == 0 || raw_l2w_index_address == 0
            || (raw_l2w_address % 16u) != 0 || (raw_l2w_index_address % 16u) != 0)
            return;

        ::hgl::mtl::RootAddresses ra{};
        ra.addr_global_addresses = addr_global_addresses;
        ra.addr_world_addresses = addr_world_addresses;
        if (mesh_draw_params)
            ra.addr_batch_mesh_draw_params =
                dev->GetBufferDeviceAddressAligned16(mesh_draw_params->GetVkDeviceBuffer());
        ra.addr_l2w = raw_l2w_address;
        ra.addr_l2w_index = raw_l2w_index_address;
        ra.camera_row = camera_row;
        ra.draw_pass_flags = static_cast<uint32_t>(
            hgl::shader::contract::DrawPassFlag::EnableMeshletHiz);
        ra.reference_camera_row = camera_row;
        cmd->PushConstants(layout, &ra, sizeof(ra));
    }
}//namespace hgl::scene
