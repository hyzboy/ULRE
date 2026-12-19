// ─────────────────────────────────────────────────────────────────────────────
// @ulre-codegen begin
//   由 src/Tools/BufferGen/buffer_gen.py 生成，请勿手工修改。
//   源：inc/hgl/scene/ubo/ModelExpansionArena.h → ModelExpansionArena
//   布局：kind=ssbo bda=1 access=readwrite size=144 align=16 ref_align=16
//   说明：GPU 模型展开竞技场（世界私有，地址 WorldAddresses.addr_model_expansion）：**读写**块（展开侧写 flags/l2w 段指针的消费者是剔除 shader 自己不算写入，但段内矩阵写的是 L2W 池，故本块用 HGL_SSBO_ROW 保持 readwrite 权限以免后续追加可变列时再改一次 ABI）。按 HGL_FRAME_SLOT_TOTAL 多份，pc_root 已指向本帧槽。
// @ulre-codegen end
// ─────────────────────────────────────────────────────────────────────────────
#ifndef HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_MODEL_EXPANSION_ARENA_GLSL
#define HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_MODEL_EXPANSION_ARENA_GLSL

struct ModelExpansionArenaData
{
    uint flags;
    uint l2w_base_row;
    uint l2w_row_capacity;
    uint bucket_base_count;
    uint64_t bucket_base_addr;
    uint64_t prev_l2w_base_row;
    uint64_t custom_data_addr;
    uint64_t group_bucket_base_addr;
    uint64_t part_history_read_addr;
    uint64_t part_history_write_addr;
    uint64_t late_meshlet_work_items_addr;
    uint64_t late_meshlet_work_item_count_addr;
    uint late_l2w_base_row;
    uint history_flags;
    uint late_instance_sector_offset;
    uint shadow_l2w_base_row;
    uint64_t cluster_lod_early_addr;
    uint64_t cluster_lod_late_addr;
    uint64_t batch_entity_desc_addr;
    uint64_t batch_matrix_addr;
    uint batch_matrix_capacity;
    uint batch_padding;
};

layout(buffer_reference, scalar, buffer_reference_align=16) buffer ModelExpansionArenaRef
{
    ModelExpansionArenaData arena;
};

#endif // HGL_SHADERLIB_MODULE_DESCRIPTOR_SSBO_MODEL_EXPANSION_ARENA_GLSL
