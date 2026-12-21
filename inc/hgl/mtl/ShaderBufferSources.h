#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/render/contracts/ShaderBufferContract.h>
#include <cstddef>

namespace hgl::mtl
{
    // mesh per-draw 参数行——与 MeshTemplateEmitter 生成的 GLSL struct MeshDrawParams
    // 严格同构（std430 头部 9×4B 成员 + 4B 对齐填充 + 11×uint64 设备地址 + 实例参数，对齐后 144B；
    // offsetof 连续性由下方 MeshDrawParamsLayoutValid() 断言）。
    //
    // 单一真源（X 列表）：CPU struct 成员 / GLSL 字段名 / GLSL 字段类型 /
    // std430 布局断言全部从这一份生成——改字段只改这里，GLSL 发射侧
    // （MeshShaderVertexAdapter 的 EmitVertexAdapter）遍历名字+类型表发射，
    // 漂移（改名/调序/漏字段）由下方 static_assert 编译期抓死。
    #define HGL_MESH_DRAW_PARAMS_FIELD_LIST(M)   \
        M(index_base,             "uint",     uint32_t) \
        M(vertex_base,            "uint",     uint32_t) \
        M(is_indexed,             "uint",     uint32_t) \
        M(index_count,            "uint",     uint32_t) \
        M(vertex_count,           "uint",     uint32_t) \
        M(data_index_count,       "uint",     uint32_t) \
        M(data_vertex_count,      "uint",     uint32_t) \
        M(char_height,            "float",    float)    \
        M(first_instance,         "uint",     uint32_t) \
        M(addr_position,          "uint64_t", uint64_t) \
        M(addr_uv,                "uint64_t", uint64_t) \
        M(addr_ntb,               "uint64_t", uint64_t) \
        M(addr_color,             "uint64_t", uint64_t) \
        M(addr_luminance,         "uint64_t", uint64_t) \
        M(addr_transform_id,      "uint64_t", uint64_t) \
        M(addr_size,              "uint64_t", uint64_t) \
        M(addr_index,             "uint64_t", uint64_t) \
        M(addr_skin_joints,       "uint64_t", uint64_t) \
        M(addr_skin_weights,      "uint64_t", uint64_t) \
        M(addr_instance_transforms, "uint64_t", uint64_t) \
        M(instance_transform_flags, "uint32_t", uint32_t) \
        M(instance_reference_extent_x, "float", float) \
        M(instance_reference_extent_y, "float", float)

    struct MeshDrawParams
    {
    #define HGL_MDP_CPU_FIELD(name, glsl_type, cpu_type) cpu_type name;
        HGL_MESH_DRAW_PARAMS_FIELD_LIST(HGL_MDP_CPU_FIELD)

    #undef HGL_MDP_CPU_FIELD
    };

    // GLSL 字段名（发射器遍历，顺序 = std430 布局顺序）
    constexpr const char *const kMeshDrawParamsFieldNames[] =
    {
    #define HGL_MDP_NAME_FIELD(name, glsl_type, cpu_type) #name,
        HGL_MESH_DRAW_PARAMS_FIELD_LIST(HGL_MDP_NAME_FIELD)
    #undef HGL_MDP_NAME_FIELD
    };

    // GLSL 字段类型（std430 scalar/vec 基元）
    constexpr const char *const kMeshDrawParamsFieldGLSLTypes[] =
    {
    #define HGL_MDP_GLSL_FIELD(name, glsl_type, cpu_type) glsl_type,
        HGL_MESH_DRAW_PARAMS_FIELD_LIST(HGL_MDP_GLSL_FIELD)
    #undef HGL_MDP_GLSL_FIELD
    };

    constexpr uint32 kMeshDrawParamsFieldCount =
        static_cast<uint32>(sizeof(kMeshDrawParamsFieldNames) / sizeof(kMeshDrawParamsFieldNames[0]));

    // 布局断言（std430 规则）：
    //   头部 9×4B（offset 0..32，逐字段连续）+ 4B 对齐填充 + 10×uint64 基址（offset 40 起，8B 步进）= 120B。
    //   头部字段数 / 基址首偏移 / 总大小三处若漂移，本断言直接编译失败（GLSL 侧同构由发射器按同一份 X 列表生成）。
    constexpr bool MeshDrawParamsLayoutValid() noexcept
    {
        const size_t offsets[] =
        {
    #define HGL_MDP_OFFSET_FIELD(name, glsl_type, cpu_type) offsetof(MeshDrawParams, name),
            HGL_MESH_DRAW_PARAMS_FIELD_LIST(HGL_MDP_OFFSET_FIELD)
    #undef HGL_MDP_OFFSET_FIELD
        };
        constexpr size_t kCount = sizeof(offsets)/sizeof(offsets[0]);
        // 头部 9 字段必须严格 4B 连续（0..32）
        for (uint32 i = 0; i < 9; ++i)
        {
            if (offsets[i] != i * 4u)
                return false;
        }
        // 设备地址字段必须 8B 连续（首地址 offset 40，11 个 uint64 到 offset 127）
        for (uint32 i = 9; i < 20; ++i)
        {
            if (offsets[i] != 40u + (i - 9u) * 8u)
                return false;
        }
        // 实例变换尾部标量字段从 offset 128 起逐字段 4B 连续
        if (offsets[20] != 128u || offsets[21] != 132u || offsets[22] != 136u)
            return false;
        return sizeof(MeshDrawParams) == 144;
    }
    static_assert(MeshDrawParamsLayoutValid(),
        "MeshDrawParams 布局必须与 GLSL std430 声明逐字段一致（36B 头部 + 4B 填充 + 11×uint64 地址 + 16B 实例参数 = 144B）");

    // mesh per-draw 命令参数行（IndirectMeshDraw）：
    // 几何体的 112B 顶点流参数与 BDA 已池化在全局 GlobalSSBOBufferRegistry 中，
    // 每个 draw batch 仅需下发 GeometryID 与 first_instance（8B）。
    #define HGL_MESH_DRAW_COMMAND_FIELD_LIST(M) \
        M(geometry_id,    "uint", uint32_t)     \
        M(first_instance, "uint", uint32_t)

    struct MeshDrawCommand
    {
    #define HGL_MDC_CPU_FIELD(name, glsl_type, cpu_type) cpu_type name;
        HGL_MESH_DRAW_COMMAND_FIELD_LIST(HGL_MDC_CPU_FIELD)
    #undef HGL_MDC_CPU_FIELD
    };

    constexpr const char *const kMeshDrawCommandFieldNames[] =
    {
    #define HGL_MDC_NAME_FIELD(name, glsl_type, cpu_type) #name,
        HGL_MESH_DRAW_COMMAND_FIELD_LIST(HGL_MDC_NAME_FIELD)
    #undef HGL_MDC_NAME_FIELD
    };

    constexpr const char *const kMeshDrawCommandFieldGLSLTypes[] =
    {
    #define HGL_MDC_GLSL_FIELD(name, glsl_type, cpu_type) glsl_type,
        HGL_MESH_DRAW_COMMAND_FIELD_LIST(HGL_MDC_GLSL_FIELD)
    #undef HGL_MDC_GLSL_FIELD
    };

    constexpr uint32 kMeshDrawCommandFieldCount =
        static_cast<uint32>(sizeof(kMeshDrawCommandFieldNames) / sizeof(kMeshDrawCommandFieldNames[0]));

    constexpr bool MeshDrawCommandLayoutValid() noexcept
    {
        return sizeof(MeshDrawCommand) == 8
            && offsetof(MeshDrawCommand, geometry_id) == 0
            && offsetof(MeshDrawCommand, first_instance) == 4;
    }
    static_assert(MeshDrawCommandLayoutValid(), "MeshDrawCommand 布局必须为 2×uint32 (8B)");

    // 每个 draw item 的材质实例索引行（24B）。
    // payload_index 指向全局池（PBRSurface / EmissiveSurface / TransmissionSurface）的行号；
    // texture_reference_index 指向每材质 MaterialTextureReferencePool 的行号。
    //
    // 后四个字段是**接收侧阴影参数**：shadow_bias_multiplier / shadow_flags 是
    // 既有接收旋钮（D3）；shadow_owner_lo/hi 是 64 位 ShadowOwnerId 的两半
    // （bit63=1 实体命名空间，bit62=1 逐实例命名空间，0/0=无身份）。
    // 接收者是逐图元着色决策，不是材质业务数据，也不是逐批次共享量。
    //
    // 零值即引擎默认，任何零初始化的行（文本/线条/示例自建行）行为与 D3 之前一致：
    //   shadow_bias_multiplier 0 → 视为 1.0（引擎默认倍率）
    //   shadow_flags            0 → 未置位 = 正常接收阴影
    //   shadow_owner_lo/hi      0 → 无自身身份（不排除任何遮挡）
    //
    // 单一真源（X 列表）：CPU struct / 布局断言全部从这一份生成——改字段只改这里。
    //
    // ⚠ GLSL 侧（ShaderLibrary/domain/root_bindings.glsl 的 struct MaterialInstanceAddresses）
    //   在域固定架构下是**物理固定手写文本**，不再由发射器遍历本列表生成。
    //   因此那份文本必须与本列表**顺序逐字段**一致；这条不变量由
    //   `TestCSMIncrementalPass` Test 14 ②（CheckMaterialInstanceAddressesRowMirror）
    //   跨文件比对守住——改字段请两侧同时改，否则 BDA 寻址会静默错位。
    #define HGL_MATERIAL_INSTANCE_ADDRESSES_FIELD_LIST(M)  \
        M(payload_index,           "uint",  uint32_t)      \
        M(texture_reference_index, "uint",  uint32_t)      \
        M(shadow_bias_multiplier,  "float", float)         \
        M(shadow_flags,            "uint",  uint32_t)      \
        M(shadow_owner_lo,         "uint",  uint32_t)      \
        M(shadow_owner_hi,         "uint",  uint32_t)

    /// shadow_flags 位定义
    enum MaterialShadowFlags : uint32
    {
        /// 置位 = 该图元**不接收**阴影（着色时恒按全受光处理）。
        /// 不置位（含零初始化行）= 正常接收。
        kMaterialShadowFlagNoReceive = 1u << 0,
        /// 置位 = 接收者请求排除自己的卡片阴影层；owner 为 0 时不排除任何卡片。
        kMaterialShadowFlagExcludeSelf = 1u << 1,
    };

    struct MaterialInstanceAddresses
    {
    #define HGL_MIA_CPU_FIELD(name, glsl_type, cpu_type) cpu_type name = 0;
        HGL_MATERIAL_INSTANCE_ADDRESSES_FIELD_LIST(HGL_MIA_CPU_FIELD)
    #undef HGL_MIA_CPU_FIELD
    };

    constexpr const char *const kMaterialInstanceAddressesFieldNames[] =
    {
    #define HGL_MIA_NAME_FIELD(name, glsl_type, cpu_type) #name,
        HGL_MATERIAL_INSTANCE_ADDRESSES_FIELD_LIST(HGL_MIA_NAME_FIELD)
    #undef HGL_MIA_NAME_FIELD
    };

    constexpr const char *const kMaterialInstanceAddressesFieldGLSLTypes[] =
    {
    #define HGL_MIA_GLSL_FIELD(name, glsl_type, cpu_type) glsl_type,
        HGL_MATERIAL_INSTANCE_ADDRESSES_FIELD_LIST(HGL_MIA_GLSL_FIELD)
    #undef HGL_MIA_GLSL_FIELD
    };

    constexpr uint32 kMaterialInstanceAddressesFieldCount =
        static_cast<uint32>(sizeof(kMaterialInstanceAddressesFieldNames)
                           / sizeof(kMaterialInstanceAddressesFieldNames[0]));

    // 布局断言（scalar 布局，全标量成员无 padding）：6×4B = 24B，逐字段 4B 连续。
    constexpr bool MaterialInstanceAddressesLayoutValid() noexcept
    {
        const size_t offsets[] =
        {
    #define HGL_MIA_OFFSET_FIELD(name, glsl_type, cpu_type) offsetof(MaterialInstanceAddresses, name),
            HGL_MATERIAL_INSTANCE_ADDRESSES_FIELD_LIST(HGL_MIA_OFFSET_FIELD)
    #undef HGL_MIA_OFFSET_FIELD
        };
        for (uint32 i = 0; i < kMaterialInstanceAddressesFieldCount; ++i)
        {
            if (offsets[i] != i * 4u)
                return false;
        }
        return sizeof(MaterialInstanceAddresses) == kMaterialInstanceAddressesFieldCount * 4u;
    }
    static_assert(MaterialInstanceAddressesLayoutValid(),
                  "MaterialInstanceAddresses 布局必须为逐字段 4B 连续（scalar，无 padding）");

    // 4-ID 渲染项（DrawItem4ID，16B）：
    // 终态下每个可渲染图元只传递 4 个 32 位 ID，由 GPU Compute Culling 消费并紧凑化输出：
    // - transform_id: L2W 变换矩阵索引
    // - geometry_id:  MeshDrawParams 全局几何池索引
    // - material_id:  材质参数池行索引
    // - texture_id:   材质纹理引用池行索引
    #define HGL_DRAW_ITEM_4ID_FIELD_LIST(M) \
        M(transform_id, "uint", uint32_t)   \
        M(geometry_id,  "uint", uint32_t)   \
        M(material_id,  "uint", uint32_t)   \
        M(texture_id,   "uint", uint32_t)

    struct DrawItem4ID
    {
    #define HGL_DI4_CPU_FIELD(name, glsl_type, cpu_type) cpu_type name = 0;
        HGL_DRAW_ITEM_4ID_FIELD_LIST(HGL_DI4_CPU_FIELD)
    #undef HGL_DI4_CPU_FIELD
    };

    constexpr const char *const kDrawItem4IDFieldNames[] =
    {
    #define HGL_DI4_NAME_FIELD(name, glsl_type, cpu_type) #name,
        HGL_DRAW_ITEM_4ID_FIELD_LIST(HGL_DI4_NAME_FIELD)
    #undef HGL_DI4_NAME_FIELD
    };

    constexpr const char *const kDrawItem4IDFieldGLSLTypes[] =
    {
    #define HGL_DI4_GLSL_FIELD(name, glsl_type, cpu_type) glsl_type,
        HGL_DRAW_ITEM_4ID_FIELD_LIST(HGL_DI4_GLSL_FIELD)
    #undef HGL_DI4_GLSL_FIELD
    };

    constexpr uint32 kDrawItem4IDFieldCount =
        static_cast<uint32>(sizeof(kDrawItem4IDFieldNames) / sizeof(kDrawItem4IDFieldNames[0]));

    constexpr bool DrawItem4IDLayoutValid() noexcept
    {
        return sizeof(DrawItem4ID) == 16
            && offsetof(DrawItem4ID, transform_id) == 0
            && offsetof(DrawItem4ID, geometry_id)  == 4
            && offsetof(DrawItem4ID, material_id)  == 8
            && offsetof(DrawItem4ID, texture_id)   == 12;
    }
    static_assert(DrawItem4IDLayoutValid(), "DrawItem4ID 布局必须为 4×uint32 (16B)");

    // 几何体包围盒数据（std430 布局，32B）：
    // 供 Compute Shader 进行视锥剔除（Frustum Culling）读取
    struct GeometryAABB
    {
        float center[4]  = {0.0f, 0.0f, 0.0f, 0.0f}; // xyz: 中心点, w: 外接球半径
        float extents[4] = {0.0f, 0.0f, 0.0f, 0.0f}; // xyz: 半长宽高 (half-extents), w: 保留
    };

    static_assert(sizeof(GeometryAABB) == 32);
    static_assert(offsetof(GeometryAABB, center) == 0);
    static_assert(offsetof(GeometryAABB, extents) == 16);

    // ── 根地址表（RootAddresses）——push constant 承载的地址根入口 ──────────────
    // 全部 SSBO 走 BDA 后，shader 每个 buffer_reference 起点都需要一个地址来源：
    //   · addr_global_addresses = **全局地址表**（GlobalAddresses SSBO）的基址：所有全局 /
    //     长期有效的表与池地址都从那张表里取，表内寻址，不再逐个 push；
    //   · 其余 8 个 = **本批 / 本材质 / 本字体**的表地址（同帧内逐批不同，故无法集中于
    //     一张表；它们本来就是每批重推的「本批 buffer 指针」）。
    // 渲染路径每 MaterialBatch 渲染前一次 PushConstants 下发（92B）。
    // 单一真源（X 列表）：CPU struct / GLSL 字段名 / GLSL 字段类型从这一份生成，
    // A3 发射 push_constant block 时遍历名字+类型表——改字段只改这里。
    #define HGL_ROOT_ADDRESSES_FIELD_LIST(M)  \
        M(addr_global_addresses,   "uint64_t", uint64_t)  \
        M(addr_world_addresses,    "uint64_t", uint64_t)  \
        M(addr_batch_mesh_draw_params, "uint64_t", uint64_t)  \
        M(addr_l2w,                "uint64_t", uint64_t)  \
        M(addr_l2w_index,          "uint64_t", uint64_t)  \
        M(addr_mtl_data_addrs,     "uint64_t", uint64_t)  \
        M(addr_texture_references, "uint64_t", uint64_t)  \
        M(addr_text_char_info,     "uint64_t", uint64_t)  \
        M(addr_text_char_style,    "uint64_t", uint64_t)  \
        M(addr_text_char_instance, "uint64_t", uint64_t)  \
        M(camera_row,              "uint",     uint32_t)  \
        M(draw_pass_flags,          "uint",     uint32_t)  \
        M(reference_camera_row,     "uint",     uint32_t)

    // Pack to the scalar-block 4-byte tail alignment: ten uint64 addresses are
    // followed by three uint32 scalars (92 bytes), with no trailing padding.
#pragma pack(push, 4)
    struct RootAddresses
    {
    #define HGL_RA_CPU_FIELD(name, glsl_type, cpu_type) cpu_type name;
        HGL_ROOT_ADDRESSES_FIELD_LIST(HGL_RA_CPU_FIELD)

    #undef HGL_RA_CPU_FIELD
    };
#pragma pack(pop)

    // GLSL 字段名（A3 发射 push_constant block 遍历）
    constexpr const char *const kRootAddressesFieldNames[] =
    {
    #define HGL_RA_NAME_FIELD(name, glsl_type, cpu_type) #name,
        HGL_ROOT_ADDRESSES_FIELD_LIST(HGL_RA_NAME_FIELD)
    #undef HGL_RA_NAME_FIELD
    };

    // GLSL 字段类型（buffer_reference 地址与 uint 标量）
    constexpr const char *const kRootAddressesFieldGLSLTypes[] =
    {
    #define HGL_RA_GLSL_FIELD(name, glsl_type, cpu_type) glsl_type,
        HGL_ROOT_ADDRESSES_FIELD_LIST(HGL_RA_GLSL_FIELD)
    #undef HGL_RA_GLSL_FIELD
    };

    constexpr uint32 kRootAddressesFieldCount =
        static_cast<uint32>(sizeof(kRootAddressesFieldNames) / sizeof(kRootAddressesFieldNames[0]));

    // 布局断言（按 X 列表自动推导，不手列下标）：字段必须与 GLSL push_constant block
    // 逐字段同序、每个字段的 offset == 前面所有字段大小之和、总大小 == 各字段大小之和
    // ⇒ 无隐式 padding、无尾部 padding。增删/调序字段只改 X 列表，本断言自动跟随
    //（手列下标会在加字段时静默过期，正是本断言要消灭的漂移面）。
    constexpr bool RootAddressesLayoutValid() noexcept
    {
        const size_t sizes[] =
        {
    #define HGL_RA_SIZE_FIELD(name, glsl_type, cpu_type) sizeof(cpu_type),
            HGL_ROOT_ADDRESSES_FIELD_LIST(HGL_RA_SIZE_FIELD)
    #undef HGL_RA_SIZE_FIELD
        };
        const size_t offsets[] =
        {
    #define HGL_RA_OFFSET_FIELD(name, glsl_type, cpu_type) offsetof(RootAddresses, name),
            HGL_ROOT_ADDRESSES_FIELD_LIST(HGL_RA_OFFSET_FIELD)
    #undef HGL_RA_OFFSET_FIELD
        };

        size_t expected = 0;
        for (uint32 i = 0; i < kRootAddressesFieldCount; ++i)
        {
            if (offsets[i] != expected)
                return false;
            expected += sizes[i];
        }

        return sizeof(RootAddresses) == expected;
    }
    static_assert(RootAddressesLayoutValid(),
        "RootAddresses 字段必须与 GLSL push_constant block 逐字段同序且无 padding（uint64 地址在前、uint 标量在后）");
}
