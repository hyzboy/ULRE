/**
 * MaterialVariantTable.h —— **材质变体表**（v2 §9.3 A3）
 *
 * 用途：把材质运行期层里**前向/阴影两个硬编码 program 槽**收敛成
 *       「一张按**静态键**去重的表 + 每实体两个变体 ID」（原"材质运行期组件"
 *       已按 v2 §9.3 A4 删除：可共享的绑定状态归 `MaterialRuntimeTable.h` 的共享行，
 *       每实例状态归该表的每实例 slot）：
 *         · 变体记录按**静态键**去重——同键的实体共享同一条记录（program 由
 *           `ShaderProgramManager` 缓存持有并 refcount，记录只持引用）；
 *         · 组件只持 ID，解析/比对/失效/取用全部走表，没有第二份 program 真值。
 *
 * 键的规矩（**不可越界**，A4/A5 扩展时务必遵守）——判据只有一条：
 *   **这一维是否决定 program 身份**。决定 ⇒ 必须入键（否则两个不同 program 撞
 *   同一条记录、被后写覆盖）；不决定 ⇒ 绝不能入键（放进去只会让表无界膨胀）。
 *
 *   · **必须入键**（两维，缺一不可）：
 *       ① `program_build_context` = `::hgl::mtl::HashMaterialProgramBuildContext(
 *          primitive_type, 顶点格式, 设备 profile, purpose, ambient provider 模块名)`
 *          （purpose 已区分 ForwardColor / ShadowDepth / DepthOnly ⇒ 前向与阴影天然
 *          落在不同键上，不会互相驱逐；ambient provider 只在前向 purpose 下折入
 *          —— 它换的是 fragment 源码，属 program 身份，且 depth/shadow 模板无该槽）；
 *       ② `recipe_hash` = **材质侧**决定 program 身份的那一维（当前 = 对本次解析
 *          所用 effective recipe 求 `::hgl::mtl::HashMaterialRecipe`）。**同一
 *          build context 下不同材质必须落不同记录**——只按 ① 去重会让两种材质共用
 *          一条记录，后解析者的 program 覆盖先解析者（先解析者拿到别人的 program）。
 *          A3 之前"是否需要重解析"的判据就是 `(recipe_hash, build_context_hash)`
 *          两量同时比对，这里把该身份固化进键。
 *          更贴切的取值本是已构造好的 `::hgl::mtl::ShaderProgramKey` 摘要（fragment stage
 *          digest 才是 program 真身份），但它只能在 `AcquireShaderProgram` 成功
 *          之后经 `ShaderProgram::GetProgramKey()` 拿到（键在
 *          `src/Scene/module/ShaderProgramManager.cpp` 内部构造，acquire 前
 *          不暴露）；而阴影侧登记变体**必须早于 acquire**（失败也要有可记账的归属：
 *          D9 的重试/降频计数 A4 起在每实例 slot 上，但"该记到哪条变体键"要在
 *          acquire 之前定下来，见下"阴影侧时序"），故本步取 recipe 哈希。
 *          recipe 哈希只会**多分裂**（两条 recipe 恰好生成同一 program ⇒ 两条记录
 *          指向同一个 program 指针），**不会少分裂**；少分裂才是 bug。
 *   · **绝不能入键**（不决定 program 身份，且每帧/每实例变化）：**LOD 档选择**、
 *     **质量档 / 画质切换**、**每实例选择器**、材质实例参数（纹理绑定 / data_index）、
 *     帧号、相机、可见性……放进去会让表随实体数/帧数无界增长、每帧制造新记录
 *     （正是 v2 §9.3 要避免的形态）。每实例选择器属**实例侧**，A4 会在实例侧解决。
 *   · **键必须静态且有界**：只允许放"一帧之内不变"的维度（① 是有限枚举的乘积；
 *     ② 的取值集合受材质数上界约束）。
 *   · 若未来要把 `MaterialRecipe::compile_defines` 入键，**必须先归一化再哈希**
 *     （去序 / 去重 / trim——它当前是 `std::vector<std::string>`，本身无界，
 *     直接入键等于把无界集合塞进键），且仍不得放每帧维度。
 *
 * 阴影侧时序（A3 沿用、A4 遵守）：阴影变体登记（`Intern`）必须发生在
 *   `AcquireShaderProgram` **之前**——模板选择 / 编译失败时也要能在确定的变体键上
 *   记账（D9 的重试/降频计数本体在每实例 slot，但失败发生在哪条键上要当场知道）。
 *   因此键的第二维必须能在 acquire 之前算出 ⇒ 用 recipe 哈希，而不是 acquire 之后
 *   才有的 `ShaderProgramKey`。
 *
 * 归属：表由 `ECSContext` 持有（与 `VisibilityDataStorage` 等世界私有存储同一访问范式，
 *       见 `Context.h::RenderData().Variants()`）。
 *       理由：记录里的 `program` 指针归该世界的 `GraphicsContext` 的
 *       `ShaderProgramManager` 缓存所有——表与程序缓存同生共死，不会出现
 *       "进程级全局表持有已销毁 GraphicsContext 的 program"的悬垂指针，也不会让
 *       两个世界（不同 GraphicsContext）互相污染同一批记录。
 *
 * 预算制：容量上限 `MaterialVariantTable::kMaterialVariantCapacityLimit`，超限
 *       **fail-fast**（返回 `INVALID_MATERIAL_VARIANT_ID`）并**只告警一次**——
 *       不静默扩容。依据：键的每个维度都是有限枚举的乘积（primitive_type ×
 *       顶点格式 × 设备 profile × purpose × 材质配方身份），真实场景里不同变体数
 *       在个位数到几十；
 *       4096 给出两个数量级余量，同时把表内存上限锁在 ~128KB（记录 ~32B/条）。
 */
#pragma once

#include<hgl/mtl/MtlIncludes.h>

#include<cstdint>
#include<cstddef>
#include<vector>
#include<hgl/type/UnorderedMap.h>
#include<hgl/util/hash/FNV1a.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class ShaderProgramManager;
}


namespace hgl::ecs
{
    /// 变体句柄：表内下标；`INVALID_MATERIAL_VARIANT_ID` 表示"未登记/登记失败"。
    using MaterialVariantID = uint32_t;

    inline constexpr MaterialVariantID INVALID_MATERIAL_VARIANT_ID =
        static_cast<MaterialVariantID>(-1);

    /// 变体键：**静态且有界**（见文件头"键的规矩"）。
    /// 两维都"决定 program 身份"，缺任一维都会让不同 program 撞同一条记录：
    ///   · 缺 ① 分不清 purpose / 图元 / 顶点格式 / 设备 profile；
    ///   · 缺 ② 分不清材质（同 build context 下不同材质 ⇒ program 互相覆盖）。
    struct MaterialVariantKey
    {
        /// ① build context hash = primitive_type + 顶点格式 + 设备 profile + purpose。
        /// 不许再塞每帧/每实例维度；可变维度要入键必须先归一化再哈希。
        uint64_t program_build_context = 0;

        /// ② 材质侧 program 身份 = 本次解析所用 effective recipe 的哈希
        /// （`::hgl::mtl::HashMaterialRecipe`）。同 ① 的约束：静态、有界、先归一化。
        uint64_t recipe_hash = 0;

        bool operator==(const MaterialVariantKey &rhs) const noexcept
        {
            return program_build_context == rhs.program_build_context
                && recipe_hash == rhs.recipe_hash;
        }
    };


    // ── program 身份前缀：**唯一**折字段实现（两个键共用；2026-10-13 审计 §2.2 问题 5 选项 (a)）──
    //   `MaterialVariantKey` 与 `MaterialRuntimeKey` 的前两维（`program_build_context` +
    //   `recipe_hash`）逐字相同、且变体键是运行期键的**严格前缀**（后者只多 `data_index_row`）。
    //   这里把该前缀的哈希折字段**只写一次**：变体键哈希 = 本函数结果；运行期键哈希 =
    //   以本结果为种子**继续**折第 3 维（`FNV1aHasher64(seed)` 的续算语义 ⇒ 哈希取值与
    //   抽取本函数之前**逐位相同**，不造成任何缓存失效）。
    //   规矩：要给「配方身份」加维度，**先改 `MaterialRuntimeKey`，再让 `VariantKeyOf()` 跟随**；
    //   若新维度不决定 program 身份，**不得**进前缀（否则变体表无界膨胀）。
    inline uint64_t HashMaterialProgramIdentity(const uint64_t program_build_context,
                                                const uint64_t recipe_hash) noexcept
    {
        hgl::hash::FNV1aHasher64 h;
        h << program_build_context
          << recipe_hash;
        return h.Result();
    }

    /// 键哈希（**仅**用于内部索引）。相等性仍是全维度 `operator==`：哈希碰撞不会让
    /// 两个不同键共用记录（ankerl map 哈希相等时仍逐个比对 key）。
    /// ⚠ 折字段必须走 `HashMaterialProgramIdentity()`（**禁**在此手写 `h << 字段`：
    ///   那正是"前缀两份实现"的形态，见文件头与 `MaterialRuntimeTable.h::VariantKeyOf`）。
    struct MaterialVariantKeyHash
    {
        std::size_t operator()(const MaterialVariantKey &key) const noexcept
        {
            return static_cast<std::size_t>(
                HashMaterialProgramIdentity(key.program_build_context, key.recipe_hash));
        }
    };

    /// 变体记录：同键的实体**共享**同一条记录。
    ///   · `program` 只在解析路径写（解析成功后落表；解析失败只清该键的引用），
    ///     **不得**在渲染热路径每帧无条件写——那会污染同键的其它实体。
    ///   · 记录里**只有 program 身份**这一项可共享状态（连同键本身）。
    ///     D9 的跳过重试/降频计数与生命周期位（原共享记录上的那三项字段）都是
    ///     **每实例**语义，A4 已整体迁到 `MaterialRuntimeTable.h` 的每实例 slot
    ///     （重试/降频计数 + program/runtime 脏标志 + valid 位）：
    ///     同键的健康兄弟每帧复位计数，会持续清零失败者的计数，掩盖 D9 的 masked
    ///     失败告警/降频——共享记录不得承载每实例状态。
    struct MaterialVariantRecord
    {
        MaterialVariantKey key{};
        hgl::render::vulkan::ShaderProgram *program = nullptr;
    };

    class MaterialVariantTable
    {
    public:

        /// 容量上限；超限即 fail-fast（不静默扩容）。依据见文件头"预算制"。
        static constexpr uint32_t kMaterialVariantCapacityLimit = 4096;

    private:

        std::vector<MaterialVariantRecord> records;

        /// 索引键 = **整个 MaterialVariantKey**（不是单维哈希）：碰撞也不误合并。
        hgl::UnorderedMap<MaterialVariantKey, MaterialVariantID,
                          MaterialVariantKeyHash> index_by_key;

        /// 超限告警只打一次（预算制的"不刷屏"要求）。
        uint32_t overflow_warn_count = 0;

    public:

        MaterialVariantTable() = default;
        ~MaterialVariantTable() = default;

        MaterialVariantTable(const MaterialVariantTable &) = delete;
        MaterialVariantTable &operator=(const MaterialVariantTable &) = delete;

        /// 同键去重（键 = build context **且** recipe 两维全同）：已登记 ⇒ 返回原
        /// ID（不新增记录）；新键 ⇒ 登记并返回新 ID。
        /// 超容量上限 ⇒ 返回 `INVALID_MATERIAL_VARIANT_ID` 并（仅首次）报错。
        MaterialVariantID Intern(const MaterialVariantKey &key);

        /// 注意：`Get`/`GetMutable` 返回的指针在下一次 `Intern`/`Clear` 之前有效
        /// （`records` 是连续容器，`Intern` 可能触发扩容搬家）。
        const MaterialVariantRecord *Get(MaterialVariantID id) const;
        MaterialVariantRecord *GetMutable(MaterialVariantID id);

        uint32_t GetCount() const { return static_cast<uint32_t>(records.size()); }

        /// 超限告警次数（诊断 + 测试用：验证"只告警一次"）。
        uint32_t GetOverflowWarnCount() const { return overflow_warn_count; }

        /// 释放所有记录持有的 ShaderProgram 借用并置空
        void ReleaseAllPrograms(hgl::scene::ShaderProgramManager *material_manager);

        void Clear();
    };
}//namespace hgl::ecs
