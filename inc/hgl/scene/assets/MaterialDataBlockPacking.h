#pragma once

#include <hgl/scene/assets/MaterialDataBlock.h>
#include <hgl/type/String.h>

#include <cstdint>

/**
 * Scene 侧的材质数据块**物理打包 / MDB1 二进制编解码**。
 *
 * 逻辑描述（目标 + 行数据）在 `hgl/mtl/MaterialDataBlockSpec.h`；把授权行摊成
 * GPU 物理结构、决定物理行宽、保存/读取含物理行区的 MDB1 全部归这里。
 */

namespace hgl::scene
{
    /// 二进制块文件头长度（`MDB1` 4 + version 2 + row_type 1 + reserved 1 + 4 + 4）。
    inline constexpr uint32 kMaterialDataBlockBinaryHeaderSize = 16;

    /// 二进制块格式版本。
    inline constexpr uint16 kMaterialDataBlockBinaryVersion = 1;

    /**
     * 授权形态 → 物理行。失败原因：逻辑目标非法、行数为空/超限，
     * 或逻辑目标没有对应的 Scene 物理内容行。
     */
    bool BuildMaterialDataBlock(const ::hgl::mtl::MaterialDataBlockSpec &spec,
                                MaterialDataBlock &out_block) noexcept;

    /// 运行期块 → `MDB1` 字节流（含 16 字节头）。
    bool WriteMaterialDataBlockBinary(const MaterialDataBlock &block,
                                      ValueArray<uint8> &out_bytes) noexcept;

    /**
     * `MDB1` 字节流 → 视图（**零解析、零拷贝**）。
     *
     * 只做头校验：magic/version/row_type 合法、row_bytes 与该类型的物理行宽一致、
     * 行区长度不小于 `row_bytes * row_count`。失败时 `out_error` 给出原因。
     */
    bool ViewMaterialDataBlockBinary(const uint8 *data,
                                     uint64 size,
                                     MaterialDataBlockView &out_view,
                                     AnsiString &out_error) noexcept;

    /// `MDB1` 字节流 → 拥有副本的块（需要保值/改写时用）。
    bool ReadMaterialDataBlockBinary(const uint8 *data,
                                     uint64 size,
                                     MaterialDataBlock &out_block,
                                     AnsiString &out_error) noexcept;

    /// FlatBuffers 缓冲 → 物理行（解码描述 + Scene 打包一步到位）。
    bool BuildMaterialDataBlockFromFlat(const uint8 *data,
                                        uint64 size,
                                        MaterialDataBlock &out_block,
                                        AnsiString *out_error = nullptr) noexcept;
}//namespace hgl::scene
