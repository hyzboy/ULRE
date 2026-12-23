/**
 * TestGlobalSSBORowRange —— 全局 SSBO **连续行区间**与**数据块整段上传**。
 *
 * ── 为什么要这么切 ──────────────────────────────────────────────────────────
 *
 * 行池的真机分配（`ActiveRowPool::Create`）需要一张 VkBuffer，而 `src/ecs/tests`
 * 下**没有图形设备**（同 `TestCSMIncrementalPass` 的说明）。所以这里分三层验证：
 *
 * · A 层（纯数据，可完全执行）：授权行 → 物理行 → `MDB1` 字节 → **零拷贝视图**，
 *   证明「文件行区可以直通 GPU」这一前提成立，并钉住行宽口径；
 * · B 层（无设备时真实可执行）：租约的无效状态全程 fail-closed、Release 幂等、
 *   移动后源不再归还；退休闸门关闭时，pin 不得给未成立的行开后门（R4-pre-b）；
 *   行触碰记账在未建池时一律拒绝写入、只回答「未知」（R5-b）；
 * · C 层（源码契约）：真机才能观察的分配策略（Idle 连续性校验 / 全有或全无新建 /
 *   容量预检 / 单次 MarkDirty / 行距 fail-fast）与退休 pin 的落点（归还转 pin、
 *   注册表挂闸、Close 关闸与静默后收泵）用源码契约钉住，防止日后被改回去；
 *   行号易复用，R5-b 记账的失效点（建池/拆池/Acquire/AcquireRun/Release/
 *   ReleaseRun/回收）与「只前进不回退、pin 路径保留记账、记账不动代数」同样走契约。
 */

#include <hgl/core/AssetAdmissionGate.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/scene/module/GraphModuleManager.h>
#include <hgl/ecs/support/storage/InstanceCustomDataRowTable.h>
#include <hgl/scene/ssbo/MaterialDataRows.h>
#include <hgl/scene/assets/MaterialDataBlock.h>
#include <hgl/scene/assets/MaterialDataBlockPacking.h>
#include <hgl/mtl/MaterialDataBlockFile.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

#include <cstring>
#include <cmath>

#include<hgl/mtl/MtlIncludes.h>
using namespace hgl::render;
using namespace hgl::render::vulkan;

namespace
{
    using namespace hgl;
    using namespace hgl::scene;

    int g_failed = 0;

    void Check(const bool ok, const char *what)
    {
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"TestGlobalSSBORowRange 失败: %s", what);
        }
    }

    bool NearColor(const math::Vector4f &a, const math::Vector4f &b, const float eps = 1.0e-4f)
    {
        return std::fabs(a.x - b.x) <= eps && std::fabs(a.y - b.y) <= eps
            && std::fabs(a.z - b.z) <= eps && std::fabs(a.w - b.w) <= eps;
    }

    /// 8 行 PBR 块：行列交叉的有色/金属/粗糙组合，便于按行定位错位。
    const char *kBlock8Rows =
        "schema = 1\n"
        "name = \"pbr_range\"\n"
        "target = \"PBRSurface\"\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.0625, 0.125, 0.25, 1.0]\n"
        "metallic = 0.0\n"
        "roughness = 0.05\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.125, 0.25, 0.5, 1.0]\n"
        "metallic = 0.125\n"
        "roughness = 0.2\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.25, 0.5, 0.75, 1.0]\n"
        "metallic = 0.25\n"
        "roughness = 0.4\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.375, 0.5, 0.625, 1.0]\n"
        "metallic = 0.375\n"
        "roughness = 0.6\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.5, 0.5, 0.5, 1.0]\n"
        "metallic = 0.5\n"
        "roughness = 0.8\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.625, 0.5, 0.375, 1.0]\n"
        "metallic = 0.625\n"
        "roughness = 0.9\n"
        "\n"
        "[[rows]]\n"
        "base_color = [0.75, 0.5, 0.25, 1.0]\n"
        "metallic = 0.75\n"
        "roughness = 0.95\n"
        "\n"
        "[[rows]]\n"
        "base_color = [1.0, 0.75, 0.5, 1.0]\n"
        "metallic = 1.0\n"
        "roughness = 1.0\n";

    bool BuildBlock(::hgl::scene::MaterialDataBlock &out_block,
                    ::hgl::mtl::MaterialDataBlockSpec &out_spec)
    {
        ::hgl::mtl::MaterialDataBlockFileData data;

        if (::hgl::mtl::ParseMaterialDataBlockFile(kBlock8Rows,
                                          static_cast<int>(strlen(kBlock8Rows)),
                                          data, &out_spec)
            != ::hgl::mtl::MaterialDataBlockParseResult::OK)
            return false;

        return ::hgl::scene::BuildMaterialDataBlock(out_spec, out_block)
            && out_block.IsValid();
    }

    // ── A 层：块 → 视图（零解析、零拷贝） ────────────────────────────────────
    bool TestBlockViewFromToml()
    {
        ::hgl::scene::MaterialDataBlock block;
        ::hgl::mtl::MaterialDataBlockSpec spec;

        if (!BuildBlock(block, spec))
            return false;

        // 行宽口径：文件摊平出来的行距必须恰好等于 GPU 物理行宽。
        if (block.GetRowCount() != 8
            || block.row_bytes != sizeof(ssbo::PBRSurfaceRow)
            || block.row_bytes != GetGlobalSSBOTypeStructStride(::hgl::scene::GlobalSSBOType::PBRSurface))
            return false;

        const ::hgl::scene::MaterialDataBlockView view = ::hgl::scene::MakeBlockView(block);

        if (!view.IsValid()
            || view.type != ::hgl::scene::GlobalSSBOType::PBRSurface
            || view.row_bytes != block.row_bytes
            || view.row_count != block.GetRowCount()
            || view.rows != block.GetData()
            || view.GetByteSize() != block.GetByteSize())
            return false;

        // 逐行回读：块内第 i 行的 32 字节就是第 i 规约行摊平的结果。
        const auto *rows = reinterpret_cast<const ssbo::PBRSurfaceRow *>(view.rows);
        for (uint32 i = 0; i < view.row_count; ++i)
        {
            const auto &src = spec.rows[static_cast<int>(i)];

            if (rows[i].base_color.x != src.base_color.x
                || rows[i].base_color.y != src.base_color.y
                || rows[i].base_color.z != src.base_color.z
                || rows[i].base_color.w != src.base_color.w
                || rows[i].metallic != src.metallic
                || rows[i].roughness != src.roughness)
                return false;
        }

        // 空块 ⇒ 非法视图（没有行区就不可上船）。
        const ::hgl::scene::MaterialDataBlockView empty = ::hgl::scene::MakeBlockView(::hgl::scene::MaterialDataBlock{});
        return !empty.IsValid() && empty.rows == nullptr;
    }

    // ── A 层：MDB1 字节 → 视图（零拷贝直通 GPU 的依据） ──────────────────────
    bool TestBinaryViewIsZeroCopy()
    {
        ::hgl::scene::MaterialDataBlock block;
        ::hgl::mtl::MaterialDataBlockSpec spec;

        if (!BuildBlock(block, spec))
            return false;

        ValueArray<uint8> binary;
        if (!::hgl::scene::WriteMaterialDataBlockBinary(block, binary))
            return false;

        if (binary.GetCount() != static_cast<int>(::hgl::scene::kMaterialDataBlockBinaryHeaderSize)
                                     + static_cast<int>(block.GetByteSize()))
            return false;

        ::hgl::scene::MaterialDataBlockView view;
        AnsiString error;

        if (!::hgl::scene::ViewMaterialDataBlockBinary(binary.GetData(),
                                            static_cast<uint64>(binary.GetCount()),
                                            view, error))
            return false;

        // 零解析：视图行区就是缓冲 + 16，且与拥有型 payload 逐字节相同 ——
        // 上传时只需一次 memcpy，没有任何逐字段搬运。
        if (view.rows != binary.GetData() + ::hgl::scene::kMaterialDataBlockBinaryHeaderSize)
            return false;

        if (!view.IsValid()
            || view.type != block.type
            || view.row_bytes != block.row_bytes
            || view.row_count != block.GetRowCount()
            || view.GetByteSize() != block.GetByteSize())
            return false;

        return memcmp(view.rows, block.GetData(), block.GetByteSize()) == 0;
    }

    // ── A 层：坏头必须挡在视图层（不让错行距走到池边上） ────────────────────
    bool TestBinaryViewRejectsBadRowBytes()
    {
        ::hgl::scene::MaterialDataBlock block;
        ::hgl::mtl::MaterialDataBlockSpec spec;

        if (!BuildBlock(block, spec))
            return false;

        ValueArray<uint8> binary;
        if (!::hgl::scene::WriteMaterialDataBlockBinary(block, binary))
            return false;

        // 行距改成 16（Emissive 宽度）但行数不变 —— 铺开就会跨行踩坏相邻数据。
        const uint32 bad_row_bytes = sizeof(ssbo::EmissiveSurfaceRow);
        memcpy(binary.GetData() + 8, &bad_row_bytes, sizeof(bad_row_bytes));

        ::hgl::scene::MaterialDataBlockView view;
        AnsiString error;

        if (::hgl::scene::ViewMaterialDataBlockBinary(binary.GetData(),
                                            static_cast<uint64>(binary.GetCount()),
                                            view, error))
            return false;

        if (error.IsEmpty() || view.IsValid())
            return false;

        // 行区被截断（头声明 8 行但只给 4 行字节）同样必须拒绝。
        ValueArray<uint8> truncated;
        if (!::hgl::scene::WriteMaterialDataBlockBinary(block, truncated))
            return false;

        const uint64 keep = static_cast<uint64>(truncated.GetCount())
                          - static_cast<uint64>(block.row_bytes) * 4;

        return !::hgl::scene::ViewMaterialDataBlockBinary(truncated.GetData(), keep, view, error);
    }

    // ── B 层：无效租约全程 fail-closed、Release 幂等 ─────────────────────────
    //
    // 池的真机分配策略需要一个真实 VkDevice 才能观察（GraphicsContext::Initialize()
    // 在 device 为空时直接失败，注册表构造口也是 private/friend GraphModuleManager），
    // 所以这里钉住的是调用方一定会碰到的「无效租约」语义：任何取用都返回 Invalid 哨兵，
    // 反复 Release 不产生副作用。区间连续/分批/回滚这些只能靠 C 层源码契约钉。
    bool TestInvalidLeaseIsFailClosed()
    {
        GlobalSSBORowRangeLease lease;

        if (lease.IsValid() || static_cast<bool>(lease))
            return false;

        if (lease.GetFirstRow() != ActiveRowPool::InvalidRowID
            || lease.GetLastRow() != ActiveRowPool::InvalidRowID
            || lease.GetRowCount() != 0)
            return false;

        // 越界/无效一律 Invalid 哨兵，绝不返回 0（0 可能是真实行号）。
        for (uint32 i = 0; i < 4; ++i)
        {
            if (lease.RowIDAt(i) != ActiveRowPool::InvalidRowID)
                return false;
        }

        if (lease.GetSSBOId() != 0)
            return false;

        // Release 幂等：默认/已归还的租约反复 Release 都不出事。
        lease.Release();
        lease.Release();

        if (lease.IsValid() || lease.GetFirstRow() != ActiveRowPool::InvalidRowID
            || lease.GetRowCount() != 0)
            return false;

        // 移动语义：源变无效、目标接管；移走后再 Release 源不能二次归还。
        GlobalSSBORowRangeLease moved(std::move(lease));
        if (moved.IsValid() || lease.IsValid())
            return false;

        lease.Release();

        if (lease.GetFirstRow() != ActiveRowPool::InvalidRowID || moved.GetRowCount() != 0)
            return false;

        // 自移动不得自毁（实现里靠 this != &other 挡）。
        GlobalSSBORowRangeLease &self = moved;
        moved = std::move(self);

        return !moved.IsValid() && moved.GetRowCount() == 0;
    }

    // ── C 层：源码契约（真机才可观察的分配策略） ─────────────────────────────
    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;

        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));

        return true;
    }

    /// 在 [begin_needle, end_needle) 这段源码里找 needle（用于「某函数体内不得出现 X」）。
    bool SegmentContains(const AnsiString &src, const char *begin_needle,
                        const char *end_needle, const char *needle)
    {
        const char *begin = strstr(src.c_str(), begin_needle);
        if (!begin)
            return false;

        const char *end = strstr(begin, end_needle);
        if (!end)
            return false;

        const AnsiString segment(begin, static_cast<int>(end - begin));
        return strstr(segment.c_str(), needle) != nullptr;
    }

    bool ContainsToken(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    /** 某函数体内**不得**出现 needle（R5-b：退休点保留记账、记账不动代数）。 */
    bool SegmentExcludes(const AnsiString &src, const char *begin_needle,
                         const char *end_needle, const char *needle)
    {
        return !SegmentContains(src, begin_needle, end_needle, needle);
    }

    /**
     * B 层补充：行触碰记账（R5-b）的**无设备**可执行部分。
     *
     * 真机才能观察的东西（Acquire 是否真的作废旧值）由 C 层源码契约钉住；这里钉的是
     * 不依赖 VkBuffer 的那半条不变量：**未建池时记账一律 fail-closed** —— 既不接受
     * 任何 stamp，也永远回答「未知」，从而让消费端退回 `UINT64_MAX`（pin）而不是
     * 误以为「第 0 帧就已静默」。这是 R5-b 唯一可能致命的方向（假证明 = UAF）。
     */
    bool TestRowTouchFailClosed()
    {
        ActiveRowPool pool;

        // 未建池：任何行都必须报「无记账」，消费端因此走 pin。
        if (pool.HasRowTouch(0u) || pool.GetRowTouchSerial(0u) != ActiveRowPool::UnknownTouchSerial)
            return false;
        if (pool.GetRowTouchSerial(ActiveRowPool::InvalidRowID) != ActiveRowPool::UnknownTouchSerial)
            return false;

        // 未知序号（0）永不接受 —— 写进去就等于谎称「第 0 帧已静默」。
        if (pool.NoteRowTouch(3u, ActiveRowPool::UnknownTouchSerial))
            return false;

        // 越界/未建池：单行与区间两条入口都拒绝，且不留下任何记账。
        if (pool.NoteRowTouch(0u, 12ull))
            return false;
        if (pool.StampRangeTouch(0u, 4u, 12ull) != 0u)
            return false;
        if (pool.StampRangeTouch(0u, 1u, ActiveRowPool::UnknownTouchSerial) != 0u)
            return false;
        if (pool.StampRangeTouch(0u, 0u, 12ull) != 0u)
            return false;
        // 32 位回退型区间（first+count 绕回）必须整段拒绝，不得被当成小额区间放行。
        if (pool.StampRangeTouch(static_cast<ActiveRowPool::RowID>(0xFFFFFFF0u), 0x20u, 12ull) != 0u)
            return false;
        if (pool.StampRangeTouch(static_cast<ActiveRowPool::RowID>(0x7FFFFFFF), 4u, 12ull) != 0u)
            return false;

        if (pool.GetTouchStampCount() != 0ull || pool.GetTouchedRowCount() != 0u)
            return false;
        if (pool.GetTouchRejectCount() < 1ull)
            return false;

        // 拒绝次数只作诊断，不得被用来放行回收：判据仍只有「有没有记账」。
        if (pool.HasRowTouch(0u))
            return false;

        return true;
    }

    /** src 中 first 必须出现在 second 之前（钉住「先开闸再收泵」这类顺序契约）。 */
    bool OrderedBefore(const AnsiString &src, const char *first, const char *second)
    {
        const char *a = strstr(src.c_str(), first);
        if (!a)
            return false;
        const char *b = strstr(a, second);
        return b != nullptr;
    }

    /**
     * B 层补充：退休 pin 的**无设备**可执行部分。
     *
     * 真机才能观察的东西（行号是否被抢走）交给 C 层源码契约；这里钉的是不依赖
     * VkBuffer 的那半条不变量：闸门关闭时，pin 只对**已成立**的行生效，
     * 未建池 / 未占用的行依旧 fail-closed 返回 false，绝不凭空产生回收账或脏行。
     */
    bool TestRetirePinFailClosed()
    {
        ::hgl::AssetAdmissionGate gate;
        ActiveRowPool pool;

        // 没挂闸门 = 行为与引入本特性之前完全一致（材质/纹理池不受影响）。
        if (pool.IsRetirePinning() || pool.GetRetireGate() != nullptr)
            return false;

        gate.CloseAdmissions(false);
        pool.SetRetireGate(&gate);

        if (!pool.IsRetirePinning() || pool.GetRetireGate() != &gate)
            return false;

        // 未建池：分配与归还都必须拒绝，且不留下任何 pin/记账。
        if (pool.Acquire() != ActiveRowPool::InvalidRowID)
            return false;
        if (pool.AcquireRun(2u) != ActiveRowPool::InvalidRowID)
            return false;
        if (pool.Release(1u))
            return false;
        if (pool.ReleaseRun(0u, 4u))
            return false;
        if (pool.GetPendingReleaseCount() != 0u)
            return false;
        if (gate.GetRefusedRetirementCount() != 0u)
            return false;
        if (pool.CollectRecyclable(UINT64_MAX, nullptr, &gate) != 0u)
            return false;

        // 开闸后 pin 关闭，但池未建仍然归还失败（闸门不是万能钥匙）。
        gate.SetGPURetireOpen(true);
        if (pool.IsRetirePinning() || pool.Release(1u))
            return false;

        return true;
    }


    /**
     * 有界退休的无设备可执行部分（rh7-material-data-retire）。
     *
     * 真机才能观察的「有限阈值行确实被回收」由池层既有测试与本文件的源码契约覆盖；
     * 这里钉的是最容易做错的两件事：阈值换算必须 fail-closed、被拒时租约不得清空
     * （清空 = 行永久泄漏，比长期 pin 更难发现）。
     */
    bool TestBoundedRetireFailClosed()
    {
        // 阈值换算：无凭据（0）退化成永久 pin；有凭据时是「序号 + 余量」且单调。
        if (MaterialDataRowRetireEpoch(0ull) != UINT64_MAX)
            return false;
        if (MaterialDataRowRetireEpochDelay < 2ull)
            return false;
        if (MaterialDataRowRetireEpoch(1ull) != 1ull + MaterialDataRowRetireEpochDelay)
            return false;
        if (MaterialDataRowRetireEpoch(8ull) <= MaterialDataRowRetireEpoch(7ull))
            return false;

        // 无效租约：有界退休必须报失败，且幂等（不得把「没有租约」当成退休成功）。
        GlobalSSBORowRangeLease lease;
        if (lease.RetireBounded(MaterialDataRowRetireEpoch(5ull)))
            return false;
        if (lease.RetireBounded(UINT64_MAX) || lease.IsValid())
            return false;
        lease.Release();
        if (lease.RetireBounded(12ull))
            return false;

        // 未建池：有限阈值同样整段拒绝（先做原子校验），且不留下 pin/拒绝账。
        ::hgl::AssetAdmissionGate gate;
        ActiveRowPool pool;

        gate.CloseAdmissions(false);
        pool.SetRetireGate(&gate);

        if (!pool.ReleaseRun(0u, 4u, MaterialDataRowRetireEpoch(3ull)))
        {
            // 预期路径：池未建 ⇒ 拒绝。拒绝不得伪造在途记录。
            if (pool.GetPendingReleaseCount() != 0u)
                return false;
            if (gate.GetRefusedRetirementCount() != 0u)
                return false;
        }
        else
        {
            return false;
        }

        if (pool.CollectRecyclable(MaterialDataRowRetireEpoch(3ull), nullptr, &gate) != 0u)
            return false;
        if (pool.IsActive(0u) || pool.GetPendingReleaseCount() != 0u)
            return false;

        return true;
    }

    // ── 逐实例自定义数据行（rh5-custom-data）──────────────────────────────
    bool TestCustomDataRowContract()
    {
        // 行 0 是哨兵：任何「0 也算可用」的实现都会让 GPU 侧读到缺省行当真实行用。
        if (ssbo::kInstanceCustomDataNone != 0u)
        {
            GLogError(u8"rh5-custom-data: 行 0 必须是缺省哨兵");
            return false;
        }

        AnsiString hdr;
        AnsiString publish;

        if (!ReadSource(OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"), hdr)
            || !ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollect_FactPublish.cpp"), publish))
            return false;

        const bool acquire_uses_pool =
            SegmentContains(hdr, "inline GlobalSSBORowRangeLease GlobalSSBOBufferRegistry::AcquireCustomDataRow()",
                            "\n}", "AcquireRowRangeLease(::hgl::scene::GlobalSSBOType::InstanceCustomDataPool, 1)");
        const bool usable_rejects_zero =
            SegmentContains(hdr, "bool IsCustomDataRowUsable(uint32_t row) const", "\n    }",
                            "row == ssbo::kInstanceCustomDataNone");
        const bool usable_checks_capacity =
            SegmentContains(hdr, "bool IsCustomDataRowUsable(uint32_t row) const", "\n    }",
                            "row >= pool->GetRowCapacity()");
        const bool usable_checks_active =
            SegmentContains(hdr, "bool IsCustomDataRowUsable(uint32_t row) const", "\n    }",
                            "pool->IsActive(row)");
        const bool usable_checks_ready =
            SegmentContains(hdr, "bool IsCustomDataRowUsable(uint32_t row) const", "\n    }",
                            "!pool->IsReady()");

        // 发布点必须把不可用行号挡成 0，且不得把原始行号直接写进 GPU 行。
        const bool publish_guards =
            SegmentContains(publish, "custom_data_row != 0u", "custom_data_row = 0u;",
                            "IsCustomDataRowUsable(custom_data_row)");
        const bool publish_falls_back =
            ContainsToken(publish, "custom_data_row = 0u;");
        const bool publish_uses_sanitized =
            ContainsToken(publish, "custom_data_row,");
        const bool publish_no_raw_index =
            !ContainsToken(publish, "model_ref->custom_data_index,");

        return acquire_uses_pool && usable_rejects_zero && usable_checks_capacity
            && usable_checks_active && usable_checks_ready
            && publish_guards && publish_falls_back && publish_uses_sanitized && publish_no_raw_index;
    }

    /**
     * D 层：逐实例自定义数据行的**有界退休**全链路（rh7-custom-retire）。
     *
     * host-backed 注册表现在也建 `InstanceCustomDataPool`（仍无 VkDevice），于是最容易
     * 做错的两端都能离屏真实执行：漏回收 = 容量单调泄漏（池上限 16384 行，写满即画不出
     * 新实体）；提前回收 = 仍在飞的绘制读到别人的行。真机侧的逐帧驱动由
     * `rh7-material-data-retire` 已建好的泵承担，本用例只证明「阈值/挂起/放行/复用」语义。
     */
    bool TestCustomDataRowRetire()
    {
        const int before = g_failed;

        // 阈值换算：与材质行刻意共用同一调参点，避免两处魔法数各自漂移。
        Check(CustomDataRowRetireEpochDelay >= 2ull, "自定义行退休余量不得小于 2 次提交");
        Check(CustomDataRowRetireEpoch(0ull) == UINT64_MAX, "无提交凭据必须换算成永久 pin");
        Check(CustomDataRowRetireEpoch(1ull) == 1ull + CustomDataRowRetireEpochDelay, "阈值 = 序号 + 余量");
        Check(CustomDataRowRetireEpoch(9ull) > CustomDataRowRetireEpoch(8ull), "阈值必须随提交序号单调递增");
        Check(CustomDataRowRetireEpoch(9ull) == MaterialDataRowRetireEpoch(9ull), "自定义行与材质行必须共用同一调参点");

        // 无注册表：一律 fail-closed，既不发号也不谎报退休成功。
        {
            ecs::InstanceCustomDataRowTable orphan;
            const ecs::EntityID unknown{ 7u, 1u };

            Check(ssbo::kInstanceCustomDataNone == orphan.Acquire(nullptr, unknown), "无注册表不得发号");
            Check(ssbo::kInstanceCustomDataNone == orphan.RowOf(unknown), "无主实体的行号必须答哨兵值");
            Check(!orphan.IsOwned(unknown) && 0 == orphan.GetOwnedCount(), "无注册表时台账必须为空");
            Check(!orphan.Retire(nullptr, unknown, 9ull), "无注册表时退休不得报成功");
            Check(0 == orphan.ClearAll(nullptr, 9ull), "无注册表时清空不得报条数");
        }

        scene::GraphModuleManager mgr;
        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();

        if (!registry || !registry->InitializeHostBackedForTest())
        {
            Check(false, "host-backed 注册表必须能无设备建出自定义数据池");
            return before == g_failed;
        }

        auto *pool = registry->GetPool(scene::GlobalSSBOType::InstanceCustomDataPool);

        if (!pool || !pool->IsReady())
        {
            Check(false, "host-backed 模式下自定义数据池必须就绪");
            return before == g_failed;
        }

        // host-backed 夹具默认「GPU 退休已开闸」，那时无凭据归还会立即生效、看不出泄漏风险。
        // 生产期在退休未开闸阶段才是危险状态，这里显式关闭，让 pin 路径与有界路径都受控执行。
        registry->SetGPURetireOpen(false);
        Check(pool->IsRetirePinning(), "夹具必须处于退休 pin 模式");

        ecs::InstanceCustomDataRowTable table;
        const ecs::EntityID pinned{ 11u, 1u };
        const uint32_t pinned_row = table.Acquire(registry, pinned);

        Check(ssbo::kInstanceCustomDataNone != pinned_row, "申请必须拿到行");
        Check(registry->IsCustomDataRowUsable(pinned_row), "发出的行必须可用（0 号只作哨兵）");
        Check(table.RowOf(pinned) == pinned_row && table.IsOwned(pinned) && 1 == table.GetOwnedCount(),
            "台账必须按实体记账");
        Check(pinned_row == table.Acquire(registry, pinned) && 1 == table.GetOwnedCount(),
            "同一实体重复申请必须幂等（否则一次泄漏一行）");

        // 无提交凭据：所有权照样摘除，但行只能转永久 pin，有限水位绝不放行。
        const uint32_t pending0 = pool->GetPendingReleaseCount();

        Check(!table.Retire(registry, pinned, 0ull), "无提交凭据时退休不得报成功");
        Check(!table.IsOwned(pinned) && 0 == table.GetOwnedCount(), "被拒也必须摘除所有权（不留悬账）");
        Check(pending0 + 1u == pool->GetPendingReleaseCount(), "无凭据退休必须转为 pin 挂起");
        Check(0u == registry->CollectRetiredRowPools(1000ull), "永久 pin 不得被有限水位回收");

        // 带凭据：受理即摘除所有权，阈值前一帧不放行，到阈值即回收，行号随后可复用。
        const ecs::EntityID live{ 12u, 1u };
        const uint32_t live_row = table.Acquire(registry, live);
        const uint32_t pending1 = pool->GetPendingReleaseCount();
        const uint64_t serial = 20ull;
        const uint64_t epoch = CustomDataRowRetireEpoch(serial);

        Check(ssbo::kInstanceCustomDataNone != live_row && live_row != pinned_row, "不同实体必须各自占行");
        Check(table.Retire(registry, live, serial), "带凭据的退休必须受理");
        Check(!table.IsOwned(live) && 0 == table.GetOwnedCount(), "受理后所有权必须立即摘除");
        Check(pending1 + 1u == pool->GetPendingReleaseCount(), "受理的行必须进入挂起队列");
        Check(0u == registry->CollectRetiredRowPools(epoch - 1ull), "阈值未到不得回收（提前 = 读到别人的行）");
        Check(1u == registry->CollectRetiredRowPools(epoch), "阈值到达必须由泵回收");
        Check(pending1 == pool->GetPendingReleaseCount(), "回收后挂起队列必须缩短");

        const ecs::EntityID reused_by{ 13u, 1u };

        Check(live_row == table.Acquire(registry, reused_by), "回收的行必须能被后续实体复用（证明真归还）");

        // 注册表直连入口：组件侧只拿得到裸行号（custom_data_index 是可被任意写的裸字段），
        // 所以那条路径必须能凭行号 + 凭据退休；哨兵行与陈旧/越界行号一律拒绝且不改动状态。
        {
            const uint32_t direct_row = registry->Acquire(scene::GlobalSSBOType::InstanceCustomDataPool);
            const uint32_t pending2 = pool->GetPendingReleaseCount();

            Check(ssbo::kInstanceCustomDataNone != direct_row && registry->IsCustomDataRowUsable(direct_row),
                "直连申请必须拿到可用行");
            Check(!registry->RetireCustomDataRow(ssbo::kInstanceCustomDataNone, serial),
                "哨兵行不得被退休受理");
            Check(!registry->RetireCustomDataRow(direct_row + 4096u, serial),
                "非活跃/越界行号不得被退休受理");
            Check(registry->RetireCustomDataRow(direct_row, serial), "直连退休必须按凭据受理");
            Check(pending2 + 1u == pool->GetPendingReleaseCount(), "直连退休同样进入挂起队列");
            Check(0u == registry->CollectRetiredRowPools(epoch - 1ull), "直连退休阈值未到不得回收");
            Check(1u == registry->CollectRetiredRowPools(epoch), "直连退休到阈值必须回收");
            Check(!registry->IsCustomDataRowUsable(direct_row), "回收后该行不再是活跃行");
        }

        // 关闭兜底：ClearAll 逐条走同一条有界退休路径，不留残余所有权。
        const int cleared = table.ClearAll(registry, serial + 10ull);

        Check(1 == cleared, "ClearAll 必须退休台账内全部持有者");
        Check(0 == table.GetOwnedCount() && ssbo::kInstanceCustomDataNone == table.RowOf(reused_by),
            "清空后台账必须无残留");
        Check(0 == table.ClearAll(registry, serial + 11ull), "空台账的 ClearAll 必须返回 0");
        Check(1u == registry->CollectRetiredRowPools(CustomDataRowRetireEpoch(serial + 10ull)),
            "ClearAll 排出的阈值同样由泵回收");

        // 已退休行不得再被当成可用行；未退休行仍可判定为活。
        Check(!registry->IsCustomDataRowUsable(ssbo::kInstanceCustomDataNone), "哨兵行永远不可用");
        registry->SetGPURetireOpen(true);

        return before == g_failed;
    }

    /**
     * 受管共享基础色 + 私有 LOD 组合行（sc-color）：
     * 共享行不被淡化改写；私有行保留 RGB、合成 alpha；替换/结束/实体销毁/世界清空
     * 都以提交凭据归还，陈旧行号立即 fail-closed。
     */
    bool TestCustomDataManagedColors()
    {
        const int before = g_failed;
        const ecs::EntityID entity{ 21u, 1u };
        const math::Vector4f base_color(0.25f, 0.5f, 0.75f, 0.8f);
        const uint64_t serial = 30ull;
        const uint64_t epoch = CustomDataRowRetireEpoch(serial);

        ecs::InstanceCustomDataRowTable table;

        // 无注册表一律 fail-closed，不发号也不写行。
        Check(!table.SetSharedColor(nullptr, entity, base_color, serial), "无注册表不得写共享色");
        Check(!table.SetPrivateCrossfade(nullptr, entity, base_color, 0.5f, serial), "无注册表不得建私有淡化行");
        Check(ssbo::kInstanceCustomDataNone == table.AcquireSharedColor(nullptr, base_color, serial),
            "无注册表不得发放共享色行");

        scene::GraphModuleManager mgr;
        auto *registry = mgr.GetOrCreate<scene::GlobalSSBOBufferRegistry>();

        if (!registry || !registry->InitializeHostBackedForTest())
        {
            Check(false, "host-backed 注册表必须能无设备建出自定义数据池");
            return before == g_failed;
        }

        auto *pool = registry->GetPool(scene::GlobalSSBOType::InstanceCustomDataPool);
        if (!pool || !pool->IsReady())
        {
            Check(false, "host-backed 模式下自定义数据池必须就绪");
            return before == g_failed;
        }

        registry->SetGPURetireOpen(false);

        // 非法输入直接拒绝，不留下半份所有权。
        Check(!table.SetSharedColor(registry, entity, math::Vector4f(NAN, 0.0f, 0.0f, 1.0f), serial),
            "非有限共享色必须拒绝");
        Check(0 == table.GetOwnedCount() && ssbo::kInstanceCustomDataNone == table.SharedRowOf(entity),
            "拒绝输入不得取得行");

        // 共享基础色：行可用，内容为规范化后的基础色。
        Check(table.SetSharedColor(registry, entity, base_color, serial), "写入实体共享基础色");
        const uint32_t shared_row = table.SharedRowOf(entity);
        ssbo::InstanceCustomData row_data{};
        Check(shared_row != ssbo::kInstanceCustomDataNone
                && table.RowOf(entity) == shared_row
                && table.PublishedRowOf(registry, entity) == shared_row
                && registry->IsCustomDataRowUsable(shared_row),
            "共享行必须被分配并可发布");
        Check(registry->ReadCustomDataRow(shared_row, row_data)
                && NearColor(row_data.custom_color, base_color),
            "共享行内容必须等于基础色");

        // 私有淡化：保留 RGB、合成 alpha；共享行完全不动。
        Check(table.SetPrivateCrossfade(registry, entity, base_color, 0.25f, serial),
            "开始私有淡化组合行");
        const uint32_t private_row = table.PrivateRowOf(entity);
        Check(private_row != ssbo::kInstanceCustomDataNone && private_row != shared_row,
            "私有淡化行必须独立于共享行");
        Check(table.RowOf(entity) == private_row
                && table.PublishedRowOf(registry, entity) == private_row,
            "淡化期间发布的必须是私有组合行");
        Check(registry->ReadCustomDataRow(private_row, row_data)
                && NearColor(row_data.custom_color, math::Vector4f(0.25f, 0.5f, 0.75f, 0.2f)),
            "私有组合行必须保留共享 RGB 并合成 alpha");
        Check(registry->ReadCustomDataRow(shared_row, row_data)
                && NearColor(row_data.custom_color, base_color),
            "淡化不得改写共享基础色行");

        // 连续更新复用同一私有行，仅更新合成 alpha。
        Check(table.SetPrivateCrossfade(registry, entity, base_color, 0.5f, serial),
            "更新私有淡化覆盖度");
        Check(table.PrivateRowOf(entity) == private_row && 1 == table.GetOwnedCount(),
            "重复淡化必须复用私有行而不是逐次占行");
        Check(registry->ReadCustomDataRow(private_row, row_data)
                && NearColor(row_data.custom_color, math::Vector4f(0.25f, 0.5f, 0.75f, 0.4f)),
            "私有组合 alpha 必须随覆盖度更新");
        Check(registry->ReadCustomDataRow(shared_row, row_data)
                && NearColor(row_data.custom_color, base_color),
            "重复淡化仍不得改写共享基础色行");

        // 替换共享色：共享行更新，私有行同步重算，租约不被替换掉。
        const math::Vector4f replacement(0.1f, 0.2f, 0.3f, 0.5f);
        Check(table.SetSharedColor(registry, entity, replacement, serial),
            "淡化期间替换共享基础色");
        Check(registry->ReadCustomDataRow(shared_row, row_data)
                && NearColor(row_data.custom_color, replacement),
            "共享行必须更新为替换色");
        Check(table.PrivateRowOf(entity) == private_row,
            "替换共享色不得丢掉私有行租约");
        Check(registry->ReadCustomDataRow(private_row, row_data)
                && NearColor(row_data.custom_color, math::Vector4f(0.1f, 0.2f, 0.3f, 0.25f)),
            "替换后私有行必须保持新 RGB 与合成 alpha");

        // 结束淡化：私有行挂起退休并立即对发布/读取失效；共享行继续保持可发布。
        Check(table.SetPrivateCrossfade(registry, entity, replacement, 1.0f, serial),
            "结束私有淡化");
        Check(table.PrivateRowOf(entity) == ssbo::kInstanceCustomDataNone
                && table.RowOf(entity) == shared_row
                && table.PublishedRowOf(registry, entity) == shared_row,
            "淡化结束后发布必须回到共享行");
        Check(registry->IsCustomDataRowUsable(shared_row), "淡化结束不得影响共享行");
        Check(!registry->IsCustomDataRowUsable(private_row), "已释放的私有行必须立即成为陈旧引用");
        ssbo::InstanceCustomData stale_data{};
        Check(!registry->ReadCustomDataRow(private_row, stale_data),
            "陈旧私有行读取必须 fail-closed");
        const uint32_t pending_after_end = pool->GetPendingReleaseCount();
        Check(pending_after_end >= 1u, "结束淡化必须把私有行排入退休队列");
        Check(0u == registry->CollectRetiredRowPools(epoch - 1ull),
            "阈值未到不得回收结束淡化的私有行");
        Check(1u == registry->CollectRetiredRowPools(epoch),
            "阈值到达必须回收结束淡化的私有行");
        Check(registry->ReadCustomDataRow(shared_row, row_data)
                && NearColor(row_data.custom_color, replacement),
            "回收私有行后共享基础色仍完好");

        // 实体销毁同时归还有私有/共享两行；陈旧引用立即失效。
        const ecs::EntityID teardown{ 22u, 1u };
        Check(table.SetSharedColor(registry, teardown, base_color, serial)
                && table.SetPrivateCrossfade(registry, teardown, base_color, 0.5f, serial),
            "建立待销毁实体的共享与私有行");
        const uint32_t td_shared = table.SharedRowOf(teardown);
        const uint32_t td_private = table.PrivateRowOf(teardown);
        Check(table.Retire(registry, teardown, serial), "实体销毁必须按凭据退休自定义行");
        Check(!table.IsOwned(teardown)
                && table.RowOf(teardown) == ssbo::kInstanceCustomDataNone
                && !registry->IsCustomDataRowUsable(td_shared)
                && !registry->IsCustomDataRowUsable(td_private),
            "实体销毁必须归还共享与私有两行并使引用失效");

        // 世界级共享色（多实体共用）与建立在它上面的私有淡化互不污染。
        const math::Vector4f palette_base(0.9f, 0.8f, 0.7f, 1.0f);
        const uint32_t palette = table.AcquireSharedColor(registry, palette_base, serial);
        Check(palette != ssbo::kInstanceCustomDataNone
                && registry->IsCustomDataRowUsable(palette)
                && table.GetSharedColorCount() == 1,
            "世界共享基础色行必须可取得");
        Check(registry->ReadCustomDataRow(palette, row_data)
                && NearColor(row_data.custom_color, palette_base),
            "世界共享基础色内容必须正确");

        const math::Vector4f palette_updated(0.2f, 0.4f, 0.6f, 1.0f);
        Check(table.UpdateSharedColor(registry, palette, palette_updated),
            "更新世界共享基础色");
        Check(registry->ReadCustomDataRow(palette, row_data)
                && NearColor(row_data.custom_color, palette_updated),
            "世界共享基础色更新必须落行");

        const ecs::EntityID fade_entity{ 23u, 1u };
        Check(table.SetPrivateCrossfade(registry, fade_entity, palette_updated, 0.5f, serial),
            "基于共享基础色建立私有淡化行");
        const uint32_t fade_private = table.PrivateRowOf(fade_entity);
        Check(registry->ReadCustomDataRow(fade_private, row_data)
                && NearColor(row_data.custom_color, math::Vector4f(0.2f, 0.4f, 0.6f, 0.5f)),
            "私有淡化必须保留共享基础色 RGB 并合成 alpha");
        Check(registry->ReadCustomDataRow(palette, row_data)
                && NearColor(row_data.custom_color, palette_updated),
            "私有淡化不得改写世界共享基础色");

        Check(table.ReleaseSharedColor(registry, palette, serial), "释放世界共享基础色行");
        Check(!table.ReleaseSharedColor(registry, palette, serial),
            "重复释放陈旧共享色行必须失败");
        Check(!table.IsSharedColorOwned(palette)
                && !registry->IsCustomDataRowUsable(palette),
            "已释放的世界共享色行必须成为陈旧引用");

        const int cleared = table.ClearAll(registry, serial + 7ull);
        Check(cleared >= 1 && 0 == table.GetOwnedCount() && 0 == table.GetSharedColorCount(),
            "世界清空必须归还全部受管共享/私有行");
        Check(0 == table.ClearAll(registry, serial + 8ull), "空表清空必须返回 0");

        registry->SetGPURetireOpen(true);
        (void)registry->CollectRetiredRowPools(UINT64_MAX);
        return before == g_failed;
    }

    /**
     * 自定义行退休的源码契约（rh7-custom-retire）。
     *
     * 台账是 header-only 且只在 `WorldRenderData` 内使用，无法从 build-bridge 侧链接，
     * 因此这里钉住「必须走有界退休、被拒时必须退回 Release、任何路径都必须摘账、
     * 不得自建第二个泵」这些一旦被改写就会静默重新引入泄漏/UAF 的结构。
     */
    bool TestCustomDataRowRetireContracts()
    {
        AnsiString table_src;
        AnsiString world_src;
        AnsiString world_hdr;
        AnsiString reg_hdr;
        AnsiString lod_src;
        AnsiString publish_src;

        if (!ReadSource(OS_TEXT("inc/hgl/ecs/support/storage/InstanceCustomDataRowTable.h"), table_src)
            || !ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderData.cpp"), world_src)
            || !ReadSource(OS_TEXT("inc/hgl/ecs/support/render/WorldRenderData.h"), world_hdr)
            || !ReadSource(OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"), reg_hdr)
            || !ReadSource(OS_TEXT("src/ecs/support/impostor/ImpostorLod.cpp"), lod_src)
            || !ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollect_FactPublish.cpp"), publish_src))
        {
            Check(false, "自定义行退休契约源码可读");
            return false;
        }

        const int before = g_failed;

        // 注册表：必须提供带凭据的单行退休口，且与无凭据归还口分开。
        Check(ContainsToken(reg_hdr, "bool RetireCustomDataRow(const uint32_t row, const uint64_t submit_serial)"),
            "注册表必须有带提交凭据的单行退休入口");
        Check(ContainsToken(reg_hdr, "inline uint64_t CustomDataRowRetireEpoch(const uint64_t submit_serial)"),
            "注册表必须有公开的凭据→阈值换算");
        Check(SegmentContains(reg_hdr, "bool RetireCustomDataRow", "行号此刻是否仍属于该类型的活跃分配",
            "CustomDataRowRetireEpoch(submit_serial)"),
            "退休入口必须用换算后的阈值走有界归还");
        Check(SegmentContains(reg_hdr, "bool RetireRowRangeBounded", "StampRowRangeTouch",
            "ready_epoch != UINT64_MAX"),
            "有界归还口必须把 UINT64_MAX 当成永久 pin（fail-closed）");

        // 台账：只经由带凭据的有界退休交回；被拒时必须退回 Release（宁可 pin 不可 UAF）；
        // 无论受理与否都必须摘账（悬账 = 同一行被两个实体同时宣称拥有）。
        Check(SegmentContains(table_src, "bool Retire(scene::GlobalSSBOBufferRegistry *registry",
            "int ClearAll", "RetireBounded(scene::CustomDataRowRetireEpoch(submit_serial))"),
            "台账：退休阈值只由提交序号换算");
        Check(SegmentContains(table_src, "bool Retire(scene::GlobalSSBOBufferRegistry *registry",
            "int ClearAll", "lease->Release()"),
            "台账：退休被拒必须退回 Release，不留无主行");
        Check(SegmentContains(table_src, "bool Retire(scene::GlobalSSBOBufferRegistry *registry",
            "int ClearAll", "rows.DeleteByKey(id)"),
            "台账：无论受理与否都必须摘账");
        Check(SegmentContains(table_src, "int ClearAll", "hgl::UnorderedMap<EntityID",
            "rows.Clear()"),
            "台账：ClearAll 必须清空整表");
        Check(!ContainsToken(table_src, "GlobalSSBOBufferRegistry *registry;"),
            "台账：不缓存注册表裸指针（生命周期归图模块）");
        // 凭据口径：禁止用渲染期序号（可能在提交前取值）当回收凭据。
        Check(!ContainsToken(table_src, "GetRenderSubmissionSerial"),
            "台账：不得用渲染期序号当回收凭据");
        Check(!ContainsToken(table_src, "AcquireRowRange("),
            "台账：单行只走 AcquireCustomDataRow，不用批量区间口");

        // 世界侧：实体死亡即退休、Clear() 兜底排空，凭据只取提交序号；泵沿用材质行的那条。
        Check(ContainsToken(world_src, "instance_custom_data_row_table->Acquire(EditGlobalSSBORegistry()"),
            "WorldRenderData：获取口必须经注册表");
        Check(ContainsToken(world_src, "instance_custom_data_row_table->Retire(EditGlobalSSBORegistry()"),
            "WorldRenderData：实体死亡必须退休自定义行");
        Check(ContainsToken(world_src, "instance_custom_data_row_table->ClearAll(EditGlobalSSBORegistry()"),
            "WorldRenderData：世界清理必须排空自定义行");
        Check(ContainsToken(world_src, "GetGraphicsSubmitSerial()"),
            "WorldRenderData：凭据取自主图形提交序号");
        Check(SegmentExcludes(world_src, "void WorldRenderData::DestroyEntityData",
            "WorldRenderData::EditGlobalSSBORegistry", "GetRenderSubmissionSerial"),
            "WorldRenderData：实体死亡退休不用渲染期序号当凭据");
        Check(SegmentExcludes(world_src, "void WorldRenderData::Clear()", "DestroyEntityData",
            "GetRenderSubmissionSerial"),
            "WorldRenderData：关闭排空不用渲染期序号当凭据");
        Check(!ContainsToken(world_src, "CollectCustom"),
            "自定义行不建第二条泵（复用 CollectRetiredSSBORowPools）");
        Check(!ContainsToken(world_src, "SetRetireGate"),
            "世界侧不得自行开退休闸门（闸门归注册表/真机路径）");
        Check(ContainsToken(world_hdr, "InstanceCustomDataRowTable"),
            "WorldRenderData.h：必须持有单一定点台账");

        // sc-color：共享基础色由世界受管行持有，LOD 淡化只走私有组合行，不得直接写裸池行。
        Check(ContainsToken(world_src, "SetEntityCrossfadeAlpha"),
            "WorldRenderData：必须提供受管私有淡化组合行入口");
        Check(ContainsToken(world_src, "PublishedRowOf"),
            "WorldRenderData：发布行必须经台账解析并校验活跃");
        Check(ContainsToken(lod_src, "SetEntityCrossfadeAlpha"),
            "ImpostorLod：模型侧淡化必须走受管私有组合行");
        Check(!ContainsToken(lod_src, "WriteRowRange"),
            "ImpostorLod：不得直接写裸自定义数据池行");
        Check(!ContainsToken(lod_src, "AcquireEntityCustomDataRow"),
            "ImpostorLod：不得自行申请/复用共享基础色行");
        Check(ContainsToken(publish_src, "RenderData().EntityCustomDataRow(entity_id)"),
            "RenderCollect：发布前必须优先读取世界受管自定义行");

        return before == g_failed;
    }

    bool TestSourceContracts()
    {
        AnsiString pool_src;
        AnsiString registry_src;
        AnsiString ctx_src;

        if (!ReadSource(OS_TEXT("src/Render/Vulkan/buffer/ActiveRowPool.cpp"), pool_src)
            || !ReadSource(OS_TEXT("src/Scene/module/GlobalSSBOBufferRegistry.cpp"), registry_src)
            || !ReadSource(OS_TEXT("src/Scene/vulkan/GraphicsContext.cpp"), ctx_src))
        {
            GLogError(u8"TestGlobalSSBORowRange: 无法读取源文件（需在仓库根目录运行）");
            return false;
        }

        // 连续性来自经过验证的 Idle 区间，或水位之后的新编号。
        const bool has_watermark = ContainsToken(pool_src, "ids.GetHistoryMaxId()");
        const bool checks_idle_run = SegmentContains(pool_src,
            "ActiveRowPool::AcquireRun", "ActiveRowPool::ReleaseRun", "idle[i] == idle[i - 1] + 1");

        // 下面三条原本是「整段回滚 / 编号漂移回滚 / 逐批校验连续」的字面量。
        // AcquireRun 重写后（qsort + 连续段扫描 + 水位预检）那些语句已不存在，
        // 但**意图未变**，故改钉新实现里等价保证的锚点，而不是删掉契约：
        // · CreateActive 由 ActiveIDManager 保证全有或全无（失败不改状态）⇒ 无半截区间；
        // · 水位预检保证越界时根本不申请 ⇒ 不存在「拿到一半再回滚」；
        // · 连续段扫描 + 未用尾部立即归还 ⇒ 块内第 i 行恒为 first + i。
        const bool has_all_or_nothing_create = ContainsToken(pool_src,
            "ids.CreateActive(static_cast<int>(count)) != static_cast<int>(count)");
        const bool has_capacity_precheck = ContainsToken(pool_src,
            "watermark + static_cast<int64_t>(count) > static_cast<int64_t>(row_capacity)");
        const bool has_unused_tail_returned = ContainsToken(pool_src,
            "ids.Release(idle.GetData() + after, idle_count - after)");

        const bool has_single_markdirty = ContainsToken(pool_src,
            "MarkDirty(VkDeviceSize(first) * row_bytes, VkDeviceSize(count) * row_bytes)");

        const bool registry_row_check = ContainsToken(registry_src,
            "view.row_bytes != pool->GetRowBytes()");
        const bool registry_release_on_fail = ContainsToken(registry_src, "lease.Release();");

        // ── 退休 pin（R4-pre-b）：闸门关闭期间，归还点一律不得把行号还给可分配空间 ──
        const bool pool_pins_single = SegmentContains(pool_src,
            "bool ActiveRowPool::Release(const RowID id, const uint64_t ready_epoch)",
            "ActiveRowPool::AcquireRun",
            "ReleaseDeferred(id, UINT64_MAX, retire_gate)");
        const bool pool_pins_run = SegmentContains(pool_src,
            "bool ActiveRowPool::ReleaseRun(const RowID first, const uint32_t count, const uint64_t ready_epoch)",
            "ActiveRowPool::CommitRun",
            "ReleaseDeferred(id, UINT64_MAX, retire_gate)");
        const bool pool_counts_refusal = ContainsToken(pool_src, "retire_gate->NoteRetireRefusal(");
        const bool registry_attaches_gate = ContainsToken(registry_src, "pool->SetRetireGate(&retire_gate);");
        const bool registry_requires_ready_base = ContainsToken(registry_src, "if (!pool->IsReady())");
        const bool pump_needs_open_gate = ContainsToken(registry_src,
            "if (!retire_gate.RetireAllowed(\"GlobalSSBOBufferRegistry::CollectRetiredRowPools\"))");
        const bool pump_uses_gate_owner = ContainsToken(registry_src,
            "CollectRecyclable(completed_epoch, nullptr, &retire_gate, budget)");
        const bool ctx_closes_pool_admissions = ContainsToken(ctx_src,
            "global_ssbo_registry->CloseAdmissions(false);");
        const bool ctx_opens_before_pump = OrderedBefore(ctx_src,
            "global_ssbo_registry->SetGPURetireOpen(true);",
            "global_ssbo_registry->CollectRetiredRowPools(UINT64_MAX)");

        // ── 行触碰记账（R5-b）：行归属变化处必须作废旧值，退休点必须保留记账 ──
        AnsiString pool_hdr;
        if (!ReadSource(OS_TEXT("inc/hgl/render/vulkan/buffer/ActiveRowPool.h"), pool_hdr))
        {
            GLogError(u8"TestGlobalSSBORowRange: 无法读取 ActiveRowPool.h（需在仓库根目录运行）");
            return false;
        }

        const bool touch_sized_at_create = SegmentContains(pool_src,
            "ActiveRowPool::Create", "void ActiveRowPool::Reset()", "last_touch_serials.Resize(");
        const bool touch_cleared_at_reset = SegmentContains(pool_src,
            "void ActiveRowPool::Reset()", "ActiveRowPool::ActivateAllRows",
            "last_touch_serials.Clear()");
        const bool touch_cleared_on_acquire = SegmentContains(pool_src,
            "ActiveRowPool::Acquire()", "bool ActiveRowPool::Release(const RowID id, const uint64_t ready_epoch)",
            "ClearRowTouch(static_cast<RowID>(id))");
        const bool touch_cleared_on_idle_run = SegmentContains(pool_src,
            "ActiveRowPool::AcquireRun", "bool ActiveRowPool::ReleaseRun",
            "ClearRowTouch(run + i)");
        const bool touch_cleared_on_watermark_run = SegmentContains(pool_src,
            "ActiveRowPool::AcquireRun", "bool ActiveRowPool::ReleaseRun",
            "ClearRowTouch(first + i)");
        const bool touch_cleared_on_release = SegmentContains(pool_src,
            "bool ActiveRowPool::Release(const RowID id, const uint64_t ready_epoch)", "ActiveRowPool::AcquireRun",
            "ClearRowTouch(id)");
        const bool touch_cleared_on_release_run = SegmentContains(pool_src,
            "bool ActiveRowPool::ReleaseRun(const RowID first, const uint32_t count, const uint64_t ready_epoch)",
            "ActiveRowPool::CommitRun", "ClearRowTouch(id)");
        const bool touch_cleared_on_collect = SegmentContains(pool_src,
            "uint32_t ActiveRowPool::CollectRecyclable", "ActiveRowPool::GetGPUBuffer",
            "ClearRowTouch(pending.row_id)");
        // 只前进不回退：回退 = 提前判定 GPU 静默 = UAF 方向。
        const bool touch_monotonic_only = ContainsToken(pool_src, "else if (serial > slot)");
        const bool touch_unknown_serial_refused = ContainsToken(pool_src,
            "if (serial == UnknownTouchSerial)");
        // 区间上界必须同时受容量与可索引上界约束，否则尾部区间会「半段记账」。
        const bool touch_range_all_or_nothing = SegmentContains(pool_src,
            "uint32_t ActiveRowPool::StampRangeTouch", "bool ActiveRowPool::ReleaseDeferred",
            "end > static_cast<uint64_t>(INT_MAX) + 1ull)");
        // pin 路径（ReleaseDeferred）不得清记账，否则 R5-c 到退休点已取不到值。
        const bool deferred_keeps_record = SegmentExcludes(pool_src,
            "bool ActiveRowPool::ReleaseDeferred", "uint32_t ActiveRowPool::CollectRecyclable",
            "ClearRowTouch");
        // 记账是旁路账，不得改动布局/内容代数（否则会把未上传的行判成已上传）。
        const bool stamping_keeps_versions = SegmentExcludes(pool_src,
            "void ActiveRowPool::ClearRowTouch", "bool ActiveRowPool::ReleaseDeferred",
            "_version");
        const bool hdr_declares_unknown = ContainsToken(pool_hdr,
            "static constexpr uint64_t UnknownTouchSerial = 0ull");
        const bool hdr_pins_clock = ContainsToken(pool_hdr, "GetGraphicsSubmitSerial");

        // ── 有界退休（R5-c）：有限 ready_epoch 走延迟队列，且必须早于 pin 分支 ──
        AnsiString registry_hdr;
        AnsiString retirement_src;
        AnsiString retirement_hdr;

        if (!ReadSource(OS_TEXT("inc/hgl/scene/module/GlobalSSBOBufferRegistry.h"), registry_hdr)
            || !ReadSource(OS_TEXT("src/Scene/vulkan/assets/GeometryRetirement.cpp"), retirement_src)
            || !ReadSource(OS_TEXT("inc/hgl/scene/vulkan/assets/GeometryRetirement.h"), retirement_hdr))
        {
            GLogError(u8"TestGlobalSSBORowRange: 无法读取 R5-c 相关源文件（需在仓库根目录运行）");
            return false;
        }

        // 顺序即语义：先判有限阈值，再判 pin —— 反过来则有界退休永远被 pin 吞掉，
        // 运行期一行都收不回来（R5-c 失效但不报错的典型静默形态）。
        const bool bounded_precedes_pin = OrderedBefore(pool_src,
            "if (UINT64_MAX != ready_epoch)",
            "if (IsRetirePinning())");
        const bool bounded_rejects_no_gate = SegmentContains(pool_src,
            "bool ActiveRowPool::Release(const RowID id, const uint64_t ready_epoch)",
            "if (IsRetirePinning())",
            "Release rejected bounded epoch without retire gate");
        const bool bounded_lease_owner = SegmentContains(pool_src,
            "bool ActiveRowPool::Release(const RowID id, const uint64_t ready_epoch)",
            "if (IsRetirePinning())",
            "ReleaseDeferred(id, ready_epoch, retire_gate)");
        const bool bounded_run_owner = SegmentContains(pool_src,
            "bool ActiveRowPool::ReleaseRun(const RowID first, const uint32_t count, const uint64_t ready_epoch)",
            "if (IsRetirePinning())",
            "ReleaseDeferred(id, ready_epoch, retire_gate)");
        // 有界排期是**合法排期**，不是退休拒绝 —— 污染拒绝账会让关闭报告失去含义。
        const bool bounded_not_refusal = SegmentExcludes(pool_src,
            "if (UINT64_MAX != ready_epoch)",
            "if (IsRetirePinning())",
            "NoteRetireRefusal");
        // 注册表与退休记录都必须把同一个阈值原样下传，否则泵放行与池回收各走一套标准。
        const bool registry_forwards_id_epoch = ContainsToken(registry_hdr,
            "pool->Release(id, ready_epoch)");
        const bool registry_forwards_run_epoch = ContainsToken(registry_hdr,
            "pool->ReleaseRun(first, count, ready_epoch)");        const bool record_carries_epoch = ContainsToken(retirement_hdr,
            "uint64_t                   ready_epoch     = UINT64_MAX")
            && ContainsToken(retirement_src, "count, record.ready_epoch")
            && ContainsToken(retirement_src, "ReleaseID(::hgl::scene::GlobalSSBOType::MeshDrawParams, record.payload.geometry_id,");

            // ── R5-d：帧末泵与成本护栏 ──
            AnsiString runner_src;

            if (!ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderRunner.cpp"), runner_src))
            {
                GLogError(u8"TestGlobalSSBORowRange: 无法读取 WorldRenderRunner.cpp（需在仓库根目录运行）");
                return false;
            }

            // 关闭期的白名单必须只覆盖 UINT64_MAX：那是首版运行期唯一可用的回收凭据
            // （S1 起帧末泵不再按提交水印做有界回收，见 runner_defers_row_collect）。
            const bool pump_uint64_only_needs_gate = SegmentContains(registry_src,
                "uint32_t GlobalSSBOBufferRegistry::CollectRetiredRowPools",
                "::hgl::scene::GlobalSSBOTypeCount",
                "UINT64_MAX == completed_epoch");
            // 行预算：到上限即停，不得把整帧成本堆在一次回收里。
            const bool pump_row_budget = SegmentContains(registry_src,
                "uint32_t budget = max_rows;",
                "return total;",
                "if (budget == 0u)");
            // 帧末泵必须排在提交之后（提交前推进 = 用未完成的帧当凭据）。
            const bool runner_pumps_after_submit = OrderedBefore(runner_src,
                "submitted = SubmitFrameToRenderTarget(deltaTime, &queue_submit);",
                "PumpRetirementAfterSubmit();");
            const bool runner_binds_clock = ContainsToken(runner_src,
                "geometry_registry->SetRetireClockQueue(queue);");
            // S3（rh7-open-geometry-gate）：帧末泵在预算之后追加完成证明 oracle 参数，
            // 预算仍是第一个实参 ⇒ 这里只钉「预算打头」，不钉整条实参表。
            const bool runner_has_record_budget = ContainsToken(runner_src,
                "geometry_registry->PumpGeometryRetirement(kRecordBudgetPerFrame,");
            // S1 fail-closed：提交水印证明不了 GPU 静默（已录制未提交的命令不进计数，
            // 每个 Queue wrapper 还各自一套序号域），而回收会清零行内容并放回行号。
            // ⇒ 帧末泵不得再按水印收行，也不得因为「拿到队列」就解除卸载门禁。
            const bool runner_defers_row_collect =
                !ContainsToken(runner_src, "row_registry->CollectRetiredRowPools")
                && !ContainsToken(runner_src, "GetProvenCompletedEpoch")
                && !ContainsToken(runner_src, "geometry_registry->OpenGeometryUnloadGate()");

            // ── R7-buffer：按触碰记账退休（白盒证据路径）──
            // 无记账 ⇒ 退回 UINT64_MAX（维持 pin）。这是本路径唯一安全的默认值：
            // 猜一个阈值等于宣布 GPU 已静默，而「没有记账」恰恰意味着无法证明静默。
            const bool evidence_single_falls_back = SegmentContains(pool_src,
                "bool ActiveRowPool::ReleaseByEvidence",
                "bool ActiveRowPool::ReleaseRunByEvidence",
                "touch == UnknownTouchSerial ? UINT64_MAX : touch");
            const bool evidence_run_falls_back = SegmentContains(pool_src,
                "bool ActiveRowPool::ReleaseRunByEvidence",
                "bool ActiveRowPool::CommitRun",
                "if (touch == UnknownTouchSerial)")
                && SegmentContains(pool_src,
                    "bool ActiveRowPool::ReleaseRunByEvidence",
                    "bool ActiveRowPool::CommitRun",
                    "return ReleaseRun(first, count, UINT64_MAX);");
            // 区间取**最大**触碰序号：取最小/平均会让最晚被 GPU 读到的那行提前回收。
            const bool evidence_run_takes_max = SegmentContains(pool_src,
                "bool ActiveRowPool::ReleaseRunByEvidence",
                "bool ActiveRowPool::CommitRun",
                "if (touch > ready_epoch)");
            // 校验与原子性只许有一套口径：整段委托 ReleaseRun，不得在此重写可用性检查。
            const bool evidence_run_reuses_release_run = SegmentContains(pool_src,
                "bool ActiveRowPool::ReleaseRunByEvidence",
                "bool ActiveRowPool::CommitRun",
                "return ReleaseRun(first, count, ready_epoch);")
                && SegmentExcludes(pool_src,
                    "bool ActiveRowPool::ReleaseRunByEvidence",
                    "bool ActiveRowPool::CommitRun",
                    "IsPendingRelease");
            const bool registry_forwards_evidence = ContainsToken(registry_hdr,
                "pool->ReleaseRunByEvidence(first, count)")
                && ContainsToken(registry_hdr, "pool->StampRangeTouch(first, count, serial)");
            // 租约析构必须仍走 Release()：按证据退休是调用方的显式选择，不能变成默认行为。
            const bool lease_dtor_stays_plain_release = ContainsToken(registry_hdr,
                "~GlobalSSBORowRangeLease() { Release(); }")
                && SegmentContains(registry_hdr,
                    "bool RetireByEvidence()",
                    "};",
                    "registry->RetireRowRangeByEvidence(type, first, count)");

        // ── rh7-material-data-retire：内容行（材质数据块行）有界退休 ──
        AnsiString mdb_src;
        AnsiString wrd_src;
        AnsiString collect_src;

        if (!ReadSource(OS_TEXT("src/Scene/vulkan/assets/MaterialDataBlockAsset.cpp"), mdb_src)
            || !ReadSource(OS_TEXT("src/ecs/support/render/WorldRenderData.cpp"), wrd_src)
            || !ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollectSystem.cpp"), collect_src))
        {
            GLogError(u8"TestGlobalSSBORowRange: 无法读取有界退休实现（需在仓库根目录运行）");
            return false;
        }

        // 阈值换算：没有凭据（提交序号 0）必须退化成永久 pin，不得排出有限阈值。
        const bool epoch_fails_closed = SegmentContains(registry_hdr,
            "inline uint64_t MaterialDataRowRetireEpoch(const uint64_t submit_serial)",
            "\n}",
            "(submit_serial > 0ull) ? (submit_serial + MaterialDataRowRetireEpochDelay) : UINT64_MAX");
        // 有界入口必须把 0 / UINT64_MAX 归一成 UINT64_MAX：epoch 0 在池里是「立刻可收」= UAF。
        const bool bounded_entry_clamps_epoch = SegmentContains(registry_hdr,
            "bool RetireRowRangeBounded(::hgl::scene::GlobalSSBOType type", "\n    }",
            "ready_epoch != UINT64_MAX")
            && SegmentContains(registry_hdr,
            "bool RetireRowRangeBounded(::hgl::scene::GlobalSSBOType type", "\n    }",
            "ReleaseRowRange(type, first, count, epoch)");
        // 租约有界退休：只有整段受理才清空；被拒时保留租约（丢了它 = 行永久泄漏，比 pin 更糟）。
        const bool bounded_lease_clears_only_on_accept = SegmentContains(registry_hdr,
            "bool RetireBounded(const uint64_t ready_epoch)", "\n    }",
            "registry->RetireRowRangeBounded(type, first, count, ready_epoch)")
            && SegmentContains(registry_hdr,
            "bool RetireBounded(const uint64_t ready_epoch)", "\n    }",
            "return true;")
            && SegmentExcludes(registry_hdr,
            "bool RetireBounded(const uint64_t ready_epoch)", "\n    }",
            "ReleaseRowRange(");
        // 行活性判定必须过 IsReady / 容量 / IsActive 三关（无代际 ⇒ 只回答「当前在册」）。
        const bool row_live_validates_pool = SegmentContains(registry_hdr,
            "bool IsRowLive(::hgl::scene::GlobalSSBOType type, uint32_t row) const", "\n    }",
            "!pool->IsReady()")
            && SegmentContains(registry_hdr,
            "bool IsRowLive(::hgl::scene::GlobalSSBOType type, uint32_t row) const", "\n    }",
            "row >= pool->GetRowCapacity()")
            && SegmentContains(registry_hdr,
            "bool IsRowLive(::hgl::scene::GlobalSSBOType type, uint32_t row) const", "\n    }",
            "pool->IsActive(row)");
        // 无 serial 的 MarkFailed 必须仍然 pin（与引入本特性之前逐字节等价）。
        const bool failed_without_credential_still_pins = ContainsToken(mdb_src,
            "MarkFailed(reason, 0ull);");
        // 带 serial 的失败：先试有界退休，被拒才退回 Release()（不得反过来丢掉保活）。
        const bool failed_with_credential_retires_bounded = SegmentContains(mdb_src,
            "void MaterialDataBlockAsset::MarkFailed(const char *reason, uint64_t submit_serial)",
            "\n    }",
            "row_lease.RetireBounded(scene::MaterialDataRowRetireEpoch(submit_serial))")
            && SegmentContains(mdb_src,
            "void MaterialDataBlockAsset::MarkFailed(const char *reason, uint64_t submit_serial)",
            "\n    }",
            "row_lease.Release();");
        // 未上传（无租约）时退休是「已完成」，不是错误。
        const bool retire_rows_without_lease_is_success = SegmentContains(mdb_src,
            "bool MaterialDataBlockAsset::RetireRows(const uint64_t submit_serial)",
            "\n    }",
            "return true;");
        // 运行期泵只认已证明完成水位；用提交序号 = 拿未完成的帧当凭据。
        const bool pump_uses_proven_watermark = SegmentContains(wrd_src,
            "uint32_t WorldRenderData::CollectRetiredSSBORowPools(const uint32_t max_rows)",
            "\n    }",
            "GetProvenCompletedSerial()")
            && SegmentExcludes(wrd_src,
            "uint32_t WorldRenderData::CollectRetiredSSBORowPools(const uint32_t max_rows)",
            "\n    }",
            "GetGraphicsSubmitSerial()")
            && SegmentContains(wrd_src,
            "uint32_t WorldRenderData::CollectRetiredSSBORowPools(const uint32_t max_rows)",
            "\n    }",
            "CollectRetiredRowPools(watermark, max_rows)");
        // 水位为 0 时必须一列都不收；取的是 GlobalSSBO 注册表（不是纹理配置行池）。
        const bool pump_zero_watermark_collects_nothing = SegmentContains(wrd_src,
            "uint32_t WorldRenderData::CollectRetiredSSBORowPools(const uint32_t max_rows)",
            "\n    }",
            "if (0ull == watermark)")
            && SegmentContains(wrd_src,
            "uint32_t WorldRenderData::CollectRetiredSSBORowPools(const uint32_t max_rows)",
            "\n    }",
            "GetGlobalSSBOBufferRegistry()");
        // 泵由采集系统每帧驱动，且不进 WorldRenderRunner（该处另有禁止收割行池的源码钉）。
        const bool pump_driven_by_collect_system = SegmentContains(collect_src,
            "void RenderCollectSystem::Update(float", "\n    }",
            "CollectRetiredSSBORowPools()");
        const bool runner_never_pumps_row_pools = !ContainsToken(runner_src,
            "CollectRetiredSSBORowPools");

        const struct
        {
            bool        ok;
            const char *why;
        } kChecks[] =
        {
            { has_watermark, "AcquireRun 缺少连续 Idle 段时必须保留水位分配路径" },
            { checks_idle_run, "复用 Idle 时必须逐行验证连续，不能拼接零散编号" },
            { has_all_or_nothing_create, "新建段必须走全有或全无的 CreateActive，不留半截区间" },
            { has_capacity_precheck, "越界必须在申请前拦下（容量不足不得先拿后回滚）" },
            { has_unused_tail_returned, "连续段里未用到的尾部编号必须立即还给 Idle" },
            { has_single_markdirty, "CommitRun 必须一次标脏整段（而不是逐行提交）" },
            { registry_row_check, "数据块上传必须在入口校验行距（错步长会静默写坏相邻内容行）" },
            { registry_release_on_fail, "写失败必须归还区间，不留半截数据" },
            { pool_pins_single, "退休未开闸时 Release 必须转 pin，不得归还行号" },
            { pool_pins_run, "退休未开闸时 ReleaseRun 必须逐行转 pin" },
            { pool_counts_refusal, "pin 必须计入退休拒绝账（关闭报告可审计）" },
            { registry_attaches_gate, "GlobalSSBO 行池必须挂上注册表的退休闸门" },
            { registry_requires_ready_base, "池建好后必须校验基行可用（映射/地址齐备）才对外发号" },
            { pump_needs_open_gate, "回收泵必须在未开闸时直接返回 0" },
            { pump_uses_gate_owner, "回收泵必须用闸门 owner 域，避免收走别处的延迟行" },
            { ctx_closes_pool_admissions, "Close 的 StopAdmissions 段必须对行池关闸" },
            { ctx_opens_before_pump, "Close 必须在开闸之后收一次 pin 行（顺序颠倒则永远收不到）" },
            { touch_sized_at_create, "行触碰记账必须随建池一起分配并清零" },
            { touch_cleared_at_reset, "拆池必须整表作废记账，否则新池继承旧静默证据" },
            { touch_cleared_on_acquire, "单行占用必须作废旧行主的触碰史" },
            { touch_cleared_on_idle_run, "复用 Idle 段必须逐行作废旧记账" },
            { touch_cleared_on_watermark_run, "水位新建段同样必须作废旧记账" },
            { touch_cleared_on_release, "立即归还（未 pin）必须清掉该行记账" },
            { touch_cleared_on_release_run, "整段立即归还必须逐行清掉记账" },
            { touch_cleared_on_collect, "回收生效时必须清掉记账（证据已消费完）" },
            { touch_monotonic_only, "触碰序号只允许前进，回退等于提前判定 GPU 静默" },
            { touch_unknown_serial_refused, "未知序号（0）必须拒绝写入记账" },
            { touch_range_all_or_nothing, "区间记账必须先验容量与可索引上界，不得半段生效" },
            { deferred_keeps_record, "pin 路径必须保留记账，退休点才取得到凭证" },
            { stamping_keeps_versions, "记账不得改动 layout/content 代数" },
            { hdr_declares_unknown, "头文件必须把「无记账」钉成 0，消费端据此退回 pin" },
            { hdr_pins_clock, "头文件必须钉住记账口径 = 图形提交序号（禁止帧计数）" },
            { bounded_precedes_pin, "有限 ready_epoch 分支必须早于 pin 分支，否则有界退休被 pin 静默吞掉" },
            { bounded_rejects_no_gate, "有限阈值没有退休闸门时必须明确拒绝，不能登记成无人认领的 pin" },
            { bounded_lease_owner, "有界单行归还必须进同一闸门 owner 域，否则回收泵永远收不到" },
            { bounded_run_owner, "有界区间归还必须逐行进同一闸门 owner 域" },
            { bounded_not_refusal, "有界排期不得计入退休拒绝（拒绝账只统计真正的阻断）" },
            { registry_forwards_id_epoch, "注册表单行归还必须原样下传 ready_epoch" },
            { registry_forwards_run_epoch, "注册表区间归还必须原样下传 ready_epoch" },
            { record_carries_epoch, "退休记录必须持有 ready_epoch 并把同一阈值交给池" },
            { pump_uint64_only_needs_gate, "只有 UINT64_MAX（关闭静默）才由闸门背书；有限水印不得被锁死" },
            { pump_row_budget, "回收泵必须受行预算约束，到上限即停并留给下一帧" },
            { runner_pumps_after_submit, "帧末退休泵必须排在提交之后（提交前推进 = 拿未完成的帧当凭据）" },
            { runner_binds_clock, "帧末泵必须把主图形队列绑给几何注册器，阈值与水位线同源" },
            { runner_has_record_budget, "帧末泵必须给记录数预算，避免突发退休卡住一帧" },
            { runner_defers_row_collect, "S1：帧末泵不得按提交水印收行，也不得自动解除卸载门禁" },
            { evidence_single_falls_back, "单行按证据退休：无记账必须退回 UINT64_MAX，不得猜阈值" },
            { evidence_run_falls_back, "区间按证据退休：任一行无记账则整段退回 pin（不得半段有界）" },
            { evidence_run_takes_max, "区间阈值必须取最大触碰序号，否则最晚被读的行提前回收" },
            { evidence_run_reuses_release_run, "区间按证据退休必须复用 ReleaseRun 的校验与原子性" },
            { registry_forwards_evidence, "注册表必须把记账与按证据退休原样转发给行池" },
            { lease_dtor_stays_plain_release, "租约析构仍走 Release()，按证据退休只能是显式选择" },
            { epoch_fails_closed, "内容行退休阈值：无提交凭据必须换算成永久 pin" },
            { bounded_entry_clamps_epoch, "有界退休入口必须把 0/UINT64_MAX 归一成永久 pin" },
            { bounded_lease_clears_only_on_accept, "租约有界退休：被拒不得清空租约（清空=行永久泄漏）" },
            { row_live_validates_pool, "IsRowLive 必须过 IsReady/容量/IsActive 三关" },
            { failed_without_credential_still_pins, "无 serial 的 MarkFailed 必须保持 pin（行为不变）" },
            { failed_with_credential_retires_bounded, "带 serial 的 MarkFailed：有界退休失败才退回 Release()" },
            { retire_rows_without_lease_is_success, "无租约时 RetireRows 必须视为已完成" },
            { pump_uses_proven_watermark, "行池泵只能用已证明完成水位，不得用提交序号" },
            { pump_zero_watermark_collects_nothing, "水位为 0 不得回收任何行，且必须取 GlobalSSBO 注册表" },
            { pump_driven_by_collect_system, "行池泵必须由采集系统每帧驱动" },
            { runner_never_pumps_row_pools, "WorldRenderRunner 不得驱动行池泵（收割入口保持单点）" },
        };

        constexpr uint32 kCount = sizeof(kChecks) / sizeof(kChecks[0]);

        bool ok = true;
        for (uint32 i = 0; i < kCount; ++i)
        {
            if (!kChecks[i].ok)
            {
                ok = false;
                GLogError(u8"TestGlobalSSBORowRange 失败: %s", kChecks[i].why);
            }
        }

        return ok;
    }
}//namespace

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestGlobalSSBORowRange"));

    Check(TestBlockViewFromToml(), "块→视图：行宽口径与逐行摊平");
    Check(TestBinaryViewIsZeroCopy(), "MDB1→视图：零拷贝直通");
    Check(TestBinaryViewRejectsBadRowBytes(), "坏行距/截断行区必须拒绝");
    Check(TestInvalidLeaseIsFailClosed(), "无效租约 fail-closed 且 Release 幂等");
    Check(TestRetirePinFailClosed(), "退休 pin：无池时 fail-closed，不开回收后门");
    Check(TestBoundedRetireFailClosed(), "有界退休：阈值 fail-closed 且被拒时租约不丢");
    Check(TestRowTouchFailClosed(), "行触碰记账：无池/未知序号一律拒绝，只答「未知」");
    Check(TestSourceContracts(), "分配策略源码契约");
    Check(TestCustomDataRowContract(), "自定义数据行：哨兵/可用性/发布校验契约");
    Check(TestCustomDataRowRetire(), "自定义行退休：无凭据转 pin，带凭据阈值→回收→行号复用");
    Check(TestCustomDataManagedColors(), "受管共享色与私有淡化组合行：互不污染/替换/归还/陈旧失效");
    Check(TestCustomDataRowRetireContracts(), "自定义行退休源码契约：台账语义 + 单一泵");

    if (g_failed > 0)
    {
        GLogError(u8"=== TestGlobalSSBORowRange: %d 项失败 ===", g_failed);
        return 1;
    }

    GLogInfo(u8"=== TestGlobalSSBORowRange: 全部测试通过 ===");
    return 0;
}
