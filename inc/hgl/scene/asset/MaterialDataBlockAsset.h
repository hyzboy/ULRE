#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

/**
 * 材质数据块**资产句柄**（`hgl::asset::AssetObject` 派生）。
 *
 * 解决的问题：批量材质示例（`PBRSpheres` 那种 10×10 网格）原本在 C++ 里双循环算出
 * 几百行 SSBO 数据再逐行 `SetMaterialDataRow`，数据只活在代码里 —— 没法 diff、没法
 * 交给美术、也没法跨示例复用。数据块资产把这段数据变成**有身份、可加载、可上传**的
 * 一份东西：
 *
 * | 层 | 类型 | 回答的问题 |
 * |----|------|-----------|
 * | 授权层 | `MaterialDataBlockSpec` | 文件里写了什么键（检查器 / diff / 文档） |
 * | 句柄层 | `MaterialDataBlockAsset`（本类） | 这份数据叫什么、从哪来、多少行、上传没上传 |
 * | 物理层 | `MaterialDataBlock` | 与 GPU 行逐字节同构的 payload |
 * | GPU 层 | `GlobalSSBORowRangeLease` | 落在哪个池、首行号、整段行号连续 |
 *
 * ── 两种来源，一条路径 ────────────────────────────────────────────────────
 *
 * · TOML（`.material_data.toml`）：`ParseMaterialDataBlockFile` → 规约 + 摊平 payload，
 *   **有**授权形态（`HasSpec()` 为真），检查器可以回写；
 * · `MDB1` 二进制：只校验 16 字节头 + 拷一份 payload，**没有**授权形态 —— 它就是
 *   「程序生成好的一坨字节」，不需要也不应该假装自己有字段语义。
 *
 * 两者的上传完全同路（`UploadMaterialDataBlock` 收 `MaterialDataBlockView`）。
 *
 * ── 状态只有三态 ──────────────────────────────────────────────────────────
 *
 * ```
 * Parsed ──Upload 成功──> Ready
 *    └──解析失败────────> Failed
 * ```
 *
 * 上传失败（没绑池 / 行宽不符 / 池满）**不是** `Failed`：数据本身没问题，只是还没
 * 上船。这类句柄停在 `Parsed` 并给出 `GetFailureReason()`，工具仍然能读它的行。
 * 这一点与 `MaterialRecipeAsset` 的纹理就地等待同构。
 *
 * 生命周期：句柄由 `MaterialDataBlockRegistry` 的表拥有并销毁；上传成功后本类持有
 * 行区间租约（析构即归还整段）。线程约定：主线程。
 */

#include <hgl/asset/AssetObject.h>
#include <hgl/scene/asset/MaterialDataBlockSpec.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include <hgl/mtl/MaterialDataBlock.h>
#include <hgl/mtl/MaterialDataBlockFile.h>
#include <hgl/type/String.h>

namespace hgl::mtl
{
    /// 数据块资产的装配阶段（见文件头「状态只有三态」）
    ///
    /// 已上移为通用的 `hgl::asset::AssetState`（见 `inc/hgl/asset/AssetObject.h`）：
    /// 本别名只为保持既有调用点与文档表述不变而存在，**不要**再往这里加项。
    using MaterialDataBlockAssetState = hgl::asset::AssetState;

    /// 状态名请直接用 `hgl::serialize::EnumNameOf`（登记块在 `AssetObject.h`）。

    /**
     * 一份材质数据块的资产句柄。
     *
     * 不可拷贝/移动：区间租约的归还责任与句柄身份必须一一对应，复制会让两段代码
     * 以为自己拥有同一千行。
     */
    class MaterialDataBlockAsset final : public hgl::asset::AssetObject
    {
    private:

        scene::MaterialDataBlockSpec       spec;                   ///<授权形态（`MDB1` 来源时为空且 `has_spec == false`）
        bool                        has_spec = false;
        MaterialDataBlock           block;                  ///<物理行 payload（自有）
        MaterialDataBlockParseError parse_error;            ///<解析失败时的定位信息

        OSString                    source_path;            ///<来源文件（可空 = 内存注册）
        U8String                    resource_id;            ///<优先使用持久 AssetID，无 ID 时使用旧名称或路径
        AnsiString                  asset_name;             ///<`AssetObject` 契约要求的稳定名字

        AnsiString                  failure_reason;         ///<`Failed` 或上传失败的原因（诊断文案）
        MaterialDataBlockAssetState state = MaterialDataBlockAssetState::Parsed;

        scene::GlobalSSBORowRangeLease     row_lease;              ///<上传成功后持有的整段行租约

    public:

        /**
         * @param in_data       解析结果（payload 被移入，`parse_error` 保留诊断）
         * @param in_spec       授权形态；`has_spec == false` 时被忽略
         * @param has_spec      是否存在授权形态（`MDB1` 来源为 false）
         */
        MaterialDataBlockAsset(MaterialDataBlockFileData &&in_data,
                               scene::MaterialDataBlockSpec      &&in_spec,
                               const bool                   has_spec);

        ~MaterialDataBlockAsset() override = default;

        NO_COPY(MaterialDataBlockAsset)
        NO_MOVE(MaterialDataBlockAsset)

    public:     // AssetObject 契约

        /// 反射描述取**授权规约**表；`MDB1` 来源没有字段语义，仍返回同一张表
        /// （检查器据此知道「这类资产本该长什么样」），只是 `HasSpec()` 为假。
        const hgl::asset::ClassMetaInfo *GetClassMetaInfo() const override;

        const AnsiString &GetAssetName() const override { return asset_name; }

    public:     // 只读观察

        const scene::MaterialDataBlockSpec &GetSpec() const { return spec; }
        const MaterialDataBlock &GetBlock() const { return block; }

        /// 是否带授权形态（TOML 来源为真，`MDB1` 来源为假）
        bool HasSpec() const { return has_spec; }

        const MaterialDataBlockParseError &GetParseError() const { return parse_error; }

        const OSString &GetSourcePath() const { return source_path; }

        /// 资产身份：有 ID 走 `mtldata:id:<id>`；无 ID 时使用旧名称或路径。
        /// 这是身份标识，并非可直接加载的 URI；按 ID 加载需指定包裹。
        const U8String &GetResourceId() const { return resource_id; }

        MaterialDataBlockAssetState GetState() const { return state; }

        MaterialDataBlockAssetState GetAssetState() const override { return state; }

        bool IsReady() const override { return state == MaterialDataBlockAssetState::Ready; }

        bool IsUploaded() const { return row_lease.IsValid(); }

        const AnsiString &GetFailureReason() const { return failure_reason; }

    public:     // 行信息（不论是否上传都能回答）

        ::hgl::scene::GlobalSSBOType GetGlobalSSBOType() const { return block.type; }

        uint32 GetRowBytes() const { return block.row_bytes; }

        uint32 GetRowCount() const { return block.GetRowCount(); }

        uint32 GetByteSize() const { return block.GetByteSize(); }

    public:     // GPU 侧（仅在 `IsUploaded()` 为真时有意义）

        uint32 GetFirstRow() const { return row_lease.GetFirstRow(); }

        uint32 GetLastRow() const { return row_lease.GetLastRow(); }

        uint32 GetSSBOId() const { return row_lease.GetSSBOId(); }

        /// 块内第 index 行对应的池行号（越界 / 未上传返回 `InvalidRowID`）
        uint32 RowIDAt(uint32 index) const { return row_lease.RowIDAt(index); }

        const scene::GlobalSSBORowRangeLease &GetRowLease() const { return row_lease; }

    public:     // 装配

        /// 记录来源与身份（`label` 为路径或空）
        void SetSource(const os_char *label);

        /// 校验失败 / 解析失败：⇒ `Failed`
        void MarkFailed(const char *reason);

        /**
         * 校验失败 / 解析失败并**有界退休**已占的行：⇒ `Failed`（rh7-material-data-retire）
         *
         * 默认重载把行 pin 到关闭期（`ready_epoch = UINT64_MAX`）。手里有主图形队列成功
         * 提交计数的调用方用本重载，让行在「已证明完成」水位越过后由回收泵放行。
         * `submit_serial == 0` ⇒ 无凭据 ⇒ 与默认重载同行为（fail-closed）。
         */
        void MarkFailed(const char *reason, uint64_t submit_serial);

        /**
         * 落到全局池上：申请整段连续行 → 整段拷贝 → 整段标脏，成功后持有租约。
         *
         * @param registry 全局 SSBO 注册表；**为空即失败**（未绑图形设备时的正常路径），
         *                 句柄停在 `Parsed`，不标 `Failed`
         * @return 已上传（含重复调用）为 `true`
         */
        bool Upload(scene::GlobalSSBOBufferRegistry *registry);

        /**
         * 有界退休本块当前持有的行：交出 GPU 层，授权层与内容层不动（可再次 `Upload()`）。
         *
         * `~MaterialDataBlockAsset` 只能走 `Release()`（永久 pin），因为「资产析构」不等于
         * 「GPU 已静默」。运行期主动放弃一块材质数据（重载、淘汰、世界关闭前收敛）必须
         * 显式给出提交凭据，行才会按有限阈值回收。
         *
         * @param submit_serial 主图形队列成功提交计数（`WorldRenderData::GetGraphicsSubmitSerial`），
         *                      禁止传帧计数。0 ⇒ 无凭据 ⇒ 退化成永久 pin（fail-closed）。
         * @return 未上传视为成功；否则返回整段是否受理排期（拒绝时租约仍在，可重试或 `Release`）。
         *
         * 受理后 `IsUploaded()` 恒为假，`GetFirstRow()` 等行信息失效。
         */
        bool RetireRows(uint64_t submit_serial);
    };//class MaterialDataBlockAsset
}//namespace hgl::mtl

