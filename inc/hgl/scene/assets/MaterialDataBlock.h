#pragma once

#include <hgl/CoreType.h>
#include <hgl/mtl/MaterialDataBlockSpec.h>
#include <hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/type/ValueArray.h>

/**
 * 材质数据块的 **Scene 物理形态**：一段与 GPU 行逐字节同构的连续 payload。
 *
 * 逻辑描述在 `hgl/mtl/MaterialDataBlockSpec.h`（目标 + 行数据，不含物理池与
 * 运行期行号）；本头只关心「落到哪个全局池、多少行、每行多少字节」。
 * 目标→池映射、行宽、物理结构打包和 MDB1 二进制编码都在 Scene 侧完成
 * （`inc/hgl/scene/assets/MaterialDataBlockPacking.h`）。
 */

namespace hgl::scene
{
    /// 该全局池类型是否是四类材质内容行之一（物理层唯一判定表）。
    inline constexpr bool IsMaterialContentGlobalSSBOType(const GlobalSSBOType type) noexcept
    {
        switch (type)
        {
        case GlobalSSBOType::PBRSurface:
        case GlobalSSBOType::EmissiveSurface:
        case GlobalSSBOType::TransmissionSurface:
        case GlobalSSBOType::PBRAdvancedSurface:
            return true;
        default:
            return false;
        }
    }

    /// 逻辑内容目标 → 物理全局池类型。
    inline constexpr bool TryGetGlobalSSBOType(const ::hgl::mtl::MaterialDataBlockTarget target,
                                               GlobalSSBOType &out) noexcept
    {
        switch (target)
        {
        case ::hgl::mtl::MaterialDataBlockTarget::PBRSurface:
            out = GlobalSSBOType::PBRSurface;
            return true;
        case ::hgl::mtl::MaterialDataBlockTarget::EmissiveSurface:
            out = GlobalSSBOType::EmissiveSurface;
            return true;
        case ::hgl::mtl::MaterialDataBlockTarget::TransmissionSurface:
            out = GlobalSSBOType::TransmissionSurface;
            return true;
        case ::hgl::mtl::MaterialDataBlockTarget::PBRAdvancedSurface:
            out = GlobalSSBOType::PBRAdvancedSurface;
            return true;
        default:
            return false;
        }
    }

    /// 物理行宽（Scene 侧布局真源）；非内容行返回 0。
    inline constexpr uint32 GetMaterialDataBlockRowBytes(const ::hgl::mtl::MaterialDataBlockTarget target) noexcept
    {
        GlobalSSBOType type = GlobalSSBOType::PBRSurface;
        return TryGetGlobalSSBOType(target, type) ? GetGlobalSSBOTypeStructStride(type) : 0u;
    }

    /// 一个块（拥有物理 payload）。
    struct MaterialDataBlock
    {
        GlobalSSBOType    type      = GlobalSSBOType::PBRSurface;  ///<物理池类型（决定落哪个池）
        uint32            row_bytes = 0;                           ///<物理行宽（= GetGlobalSSBOTypeStructStride）
        ValueArray<uint8> payload;                                 ///<row_bytes * row_count 字节

        uint32 GetRowCount() const noexcept
        {
            return (row_bytes > 0) ? static_cast<uint32>(payload.GetCount()) / row_bytes : 0;
        }

        uint32 GetByteSize() const noexcept
        {
            return static_cast<uint32>(payload.GetCount());
        }

        const void *GetData() const noexcept
        {
            return payload.GetData();
        }

        bool IsValid() const noexcept
        {
            return row_bytes > 0
                && payload.GetCount() > 0
                && (static_cast<uint32>(payload.GetCount()) % row_bytes) == 0;
        }
    };

    /// 一个块（**不拥有** payload，指向调用方缓冲）。零拷贝上传用。
    struct MaterialDataBlockView
    {
        GlobalSSBOType type      = GlobalSSBOType::PBRSurface;
        uint32         row_bytes = 0;
        uint32         row_count = 0;
        const uint8   *rows      = nullptr;

        uint32 GetByteSize() const noexcept
        {
            return row_bytes * row_count;
        }

        bool IsValid() const noexcept
        {
            return row_bytes > 0 && row_count > 0 && rows != nullptr;
        }
    };

    /// 拥有型块 → 零拷贝视图（上传口统一收视图，两种来源走同一条路）。
    inline MaterialDataBlockView MakeBlockView(const MaterialDataBlock &block) noexcept
    {
        MaterialDataBlockView view;
        view.type      = block.type;
        view.row_bytes = block.row_bytes;
        view.row_count = block.GetRowCount();
        view.rows      = block.IsValid() ? block.payload.GetData() : nullptr;
        return view;
    }
}//namespace hgl::scene
