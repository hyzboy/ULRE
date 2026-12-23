#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/type/EnumUtil.h>
#include <hgl/type/String.h>
#include <hgl/serialize/EnumMeta.h>
#include <hgl/CoreType.h>
#include <hgl/scene/ssbo/SSBOTypes.h>
#include <hgl/scene/ssbo/SplineRows.h>

namespace hgl::scene
{
    // GlobalSSBOType 枚举定义于 hgl/render/contracts/GlobalSSBOType.h；
    // scene/ 与 mtl/ 仅保留同类型别名，供既有调用方使用。

    // 名字↔值的唯一真源 = 本文件末尾的 `HGL_ENUM_BEGIN(hgl::render::GlobalSSBOType)`
    // 登记块；取名字用 `hgl::serialize::EnumNameOf`，解析用 `hgl::serialize::EnumParse`。
    // 登记块项数与 `GlobalSSBOTypeCount` 的一致性由末尾的 `static_assert` 编译期守住。

    inline constexpr uint32_t GetGlobalSSBOTypeStructVersion(const GlobalSSBOType type) noexcept
    {
        switch (type)
        {
        case GlobalSSBOType::PBRSurface:
        case GlobalSSBOType::EmissiveSurface:
        case GlobalSSBOType::TransmissionSurface:
        case GlobalSSBOType::PBRAdvancedSurface:
            return 1;
        default:
            break;
        }

        return 0;
    }

    inline constexpr uint32_t GetGlobalSSBOTypeStructStride(const GlobalSSBOType type) noexcept
    {
        switch (type)
        {
        case GlobalSSBOType::PBRSurface:            return sizeof(float) * 8;
        case GlobalSSBOType::EmissiveSurface:       return sizeof(float) * 4;
        case GlobalSSBOType::TransmissionSurface:   return sizeof(uint32_t) * 4;
        case GlobalSSBOType::PBRAdvancedSurface:    return sizeof(float) * 16;
        default:
            break;
        }

        return 0;
    }

    /// 材质字段行类型（version != 0）必须给出非零 stride —— 同样遍历全枚举自动判定。
    /// stride 表是**材质字段行**专用的：MeshDrawParams / GeometryAABB 等非材质类型本就不在此表内，
    /// 返回 0 表「无需校验」。
    /// 故判据取「version != 0 ⇒ stride != 0」，而不是「所有类型都必须有 stride」。
    constexpr bool GlobalSSBOTypeStrideTableComplete() noexcept
    {
        for (uint32_t i = 0; i < GlobalSSBOTypeCount; ++i)
        {
            const auto type = static_cast<GlobalSSBOType>(i);

            if (GetGlobalSSBOTypeStructVersion(type) != 0
             && GetGlobalSSBOTypeStructStride(type) == 0)
                return false;
        }

        return true;
    }
    static_assert(GlobalSSBOTypeStrideTableComplete(),
        "材质字段行类型（version != 0）必须补 GetGlobalSSBOTypeStructStride 的 case");

    /**
     * Identifies one live global-data row in a shared global SSBO.
     * The type selects the physical backing buffer; data_index selects its row.
     */
    struct GlobalSSBOBinding
    {
        GlobalSSBOType ssbo_type = GlobalSSBOType::PBRSurface;
        uint32_t ssbo_id = 0;
        uint32_t data_index = uint32_t(-1);

        constexpr bool IsValid() const noexcept
        {
            return IsGlobalSSBOType(ssbo_type)
                && ssbo_id != 0
                && data_index != uint32_t(-1);
        }

        /**
         * @brief 同一数据块内的相邻行：块内第 n 行 = 基行 + n。
         *
         * 一个块文件里的多行常常对应"同一种材质、不同颜色"的一批实体，
         * 它们只差一个行号，靠这个函数从一次 `GetMaterialDataBinding()` 展开即可，
         * 不必逐行再查一次 URI。越界由调用方负责（与 `GetRowBinding` 同一契约）。
         */
        constexpr GlobalSSBOBinding RowOffset(const uint32_t delta) const noexcept
        {
            GlobalSSBOBinding result = *this;
            result.data_index += delta;
            return result;
        }

        /// 有效性判定与 `IsValid()` 同一语义；显式 bool 只为让 `if (!binding)` 这类
        /// 判空写法（迁移前 `if (!accessor)`）不用逐处改成 `!x.IsValid()`。
        explicit constexpr operator bool() const noexcept
        {
            return IsValid();
        }
    };

    struct GlobalSSBOConfig
    {
        GlobalSSBOType type;
        const char *name;
        uint32_t row_bytes;
        uint32_t default_capacity;
        uint32_t reserve_rows;
    };
}
// ── 枚举登记（拼写与 GUI 说明的唯一真源）─────────────────────────────────────

HGL_ENUM_BEGIN(hgl::render::GlobalSSBOType)
    HGL_ENUM_ITEM(MeshDrawParams,        "网格绘制参数行")
    HGL_ENUM_ITEM(PBRSurface,            "PBR 表面材质字段行")
    HGL_ENUM_ITEM(EmissiveSurface,       "自发光表面材质字段行")
    HGL_ENUM_ITEM(TransmissionSurface,   "透射表面材质字段行")
    HGL_ENUM_ITEM(PBRAdvancedSurface,    "PBR 高级材质扩展行（ClearCoat/Sheen/Anisotropy/Subsurface）")
    HGL_ENUM_ITEM(GeometryAABB,          "几何本地 AABB（与 MeshDrawParams 同 ID 索引的平行表）")
    HGL_ENUM_ITEM(ModelTemplatePool,     "模型模板行（GPU 常驻模板池）")
    HGL_ENUM_ITEM(ModelPartPool,         "模型部件行（模板内连续部件段）")
    HGL_ENUM_ITEM(InstanceCustomDataPool,"实例自定义数据行（实例微调色/透明度）")
    HGL_ENUM_ITEM(MeshletVertexPool,     "Meshlet 局部顶点映射行")
    HGL_ENUM_ITEM(MeshletTrianglePool,   "Meshlet 打包三角形行")
    HGL_ENUM_ITEM(ClusterMetaPool,       "Cluster DAG 元信息行（owner/refined/depth+flags）")
    HGL_ENUM_ITEM(ClusterDescriptorPool, "Cluster DAG 全量可绘制描述符行")
    HGL_ENUM_ITEM(ClusterBoundsPool,     "Cluster DAG 全量包围体行")
    HGL_ENUM_ITEM(ClusterGroupPool,      "Cluster DAG 分组行（误差球 + 成员段）")
    HGL_ENUM_ITEM(ClusterMemberPool,     "Cluster DAG 组成员下标行")
    HGL_ENUM_ITEM(ClusterDgfBlockPool,   "AMD DGF 128B 几何块行")
    HGL_ENUM_ITEM(ClusterGeometryBasePool,"Cluster DAG geometry 基址行（一号双表，行号 = geometry_id）")
    HGL_ENUM_ITEM(BoneMatrixPool,        "GPU 蒙皮矩阵池（64 B/行 = 列主序 mat4）")
    HGL_ENUM_ITEM(SplineCurvePool,       "Spline 曲线描述池（16 B/行，行 0 哨兵）")
    HGL_ENUM_ITEM(SplineSectionPool,     "Spline 局部分段池（128 B/行，连续段区间）")
HGL_ENUM_END(hgl::render::GlobalSSBOType)

static_assert(::hgl::serialize::EnumMeta<::hgl::render::GlobalSSBOType>::Count == ::hgl::render::GlobalSSBOTypeCount,
    "GlobalSSBOType 登记块必须覆盖全部枚举项（漏登记会让 EnumNameOf 静默返回 nullptr）");

namespace hgl::mtl
{
    using ::hgl::scene::GlobalSSBOBinding;
}
