#pragma once

/**
 * 材质数据块注册表 —— 「`mtldata:` 的 URI 进，句柄出」的门面。
 *
 * 与 `MaterialRecipeRegistry` 同构：表拥有句柄（`ManagedArray`，对外一律裸观察
 * 指针），加载入口按扩展名分派，查询覆盖 名字 / 路径 / URI 三种定位方式。
 *
 * ── 三种文件形态都是一个东西 ────────────────────────────────────────────────
 *
 * | 扩展名 | 读法 | 是否带授权形态 | 典型产出者 |
 * |--------|------|----------------|------------|
 * | `.material_data.toml` | `ParseMaterialDataBlockFile` | 有 | 手写 / 示例数据 |
 * | `.material_data.mdb`  | `ReadMaterialDataBlockBinary`（`MDB1`） | 无 | 烘焙器、离线工具 |
 * | `.material_data.fb`   | `DecodeMaterialDataBlockFlat` | 有 | 程序生成（可回读改行） |
 *
 * 三者读完都变成同一份句柄 + 同一份物理行，**上传路径完全共用**；差别只在
 * 「检查器能不能看到字段语义」。`MDB1` 之所以存在，是因为它比 FlatBuffers 更贴近
 * 显存布局 —— 16 字节定长头之后就是纯行区，理论上可以 memcpy 直通。
 *
 * ── 没有图形设备也能用 ──────────────────────────────────────────────────────
 *
 * `LoadFile` / `LoadDirectory` 只做解析与建句柄，不碰 GPU。`UploadAll` 才需要
 * `GlobalSSBOBufferRegistry`，而它传 nullptr 时是**软失败**（句柄停在 `Parsed`）。
 * 于是同一套注册表既能给离线工具做数据校验，也能在设备起来后一键上船。
 *
 * 线程约定：主线程；与所有注册表一致，不做并发保护。
 */

#include <hgl/asset/AssetURI.h>
#include <hgl/graph/asset/MaterialDataBlockAsset.h>
#include <hgl/graph/core/AssetAdmissionGate.h>
#include <hgl/type/ManagedArray.h>

namespace hgl::graph::mtl
{
    class MaterialDataBlockRegistry : public AssetAdmissionGate
    {
        ManagedArray<MaterialDataBlockAsset> blocks;

        /// 退休被拒时从表里摘下的句柄数（对象按 O1=leak_and_report 泄漏并计入关闭报告）
        int retained_block_count = 0;

        /// 最近一次「已成功提交」序号（R3-G 口径，由帧边界凭据派发写入）。
        /// 0 表示至今没有成功提交 ⇒ 阈值换算给 UINT64_MAX（永久 pin，与未接线时同行为）。
        uint64_t retire_submit_serial = 0;

        /// 把刚解析好的数据挂进表（唯一建句柄的地方，避免 `new` 散落各处）
        MaterialDataBlockAsset *Attach(MaterialDataBlockFileData &&data,
                                       MaterialDataBlockSpec      &&spec,
                                       bool                         has_spec,
                                       const os_char               *label);

    public:

        ~MaterialDataBlockRegistry() = default;

        /**
         * TOML 文本 → 句柄。
         *
         * 解析失败也**会**建出句柄并留在表里（`Failed` 态 + `GetParseError()`），
         * 这与「坏配方从表里摘掉」不同：数据块的诊断信息（行号 / 键 / 值）本身
         * 就是工具要显示的内容，摘掉就没东西可显示了。
         */
        MaterialDataBlockAsset *RegisterFromToml(const os_char *label,
                                                 const char *content,
                                                 int content_size);

        /// `MDB1` 字节 → 句柄（坏 magic / 版本 / 行宽 ⇒ `Failed`）
        MaterialDataBlockAsset *RegisterFromBinary(const os_char *label,
                                                   const uint8 *data,
                                                   uint64 size);

        /// FlatBuffers 缓冲 → 句柄（先校验后解码；`Failed` 时 `GetFailureReason()` 有原因）
        MaterialDataBlockAsset *RegisterFromFlat(const os_char *label,
                                                 const uint8 *data,
                                                 uint64 size);

        /// 按扩展名分派读一个文件
        bool LoadFile(const OSString &path);

        /**
         * 异步链路的落地点：提交一份**已解析**的数据块。
         *
         * `failure_reason` 非空表示解析已失败 —— 与同步路径一样建出 `Failed` 句柄
         * 留在表里（诊断信息是工具要显示的内容），`data.parse_error` 里带上行号与键值。
         */
        MaterialDataBlockAsset *CommitParsed(MaterialDataBlockFileData &&data,
                                             MaterialDataBlockSpec      &&spec,
                                             bool                         has_spec,
                                             const os_char               *label,
                                             const char                  *failure_reason = nullptr);

        /// 扫目录（递归），只收三种合法扩展名
        bool LoadDirectory(const OSString &directory,
                           int *out_file_count = nullptr,
                           int *out_error_count = nullptr);

        /**
         * 把所有尚未上船的句柄整块上传。
         *
         * @param registry 全局池；`nullptr` ⇒ 全部跳过并返回 0（不标 `Failed`）
         * @return 本次新上传成功的块数
         */
        int UploadAll(GlobalSSBOBufferRegistry *registry);

        /**
         * URI 门面：`mtldata:@<name>` 查表，`mtldata:file:<path>` / 裸路径按需加载。
         *
         * 类型段写了别的类型（`geo:...`）⇒ 明确报错返回 nullptr，不当路径去读盘。
         * 包裹 ID 请求若与文件内 ID 不一致则失败；无内嵌 ID 的旧文件只能依赖索引。
         */
        MaterialDataBlockAsset *GetOrLoadURI(const OSString &uri);

        /**
         * URI + 行号 ⇒ 全局绑定（`GetOrLoadURI` + 整块上传 + 取该行号）。
         *
         * 这是给**手工建实体**的示例准备的：它们不走 `RenderableBuilder`，但要设
         * `MaterialRecipe::material_ssbo_binding` 和 `MaterialData::SetDataResource()`，
         * 需要的恰好就是一个 `GlobalSSBOBinding`。
         *
         * @param pool        全局池；块首次在此上传（同一块重复调用只上传一次）
         * @param uri         数据块 URI（写法同 `GetOrLoadURI`）
         * @param row_index   块内行号（从 0 起；越界即失败）
         * @param out         成功时写入；**失败时保持不动**
         * @return 拿到有效绑定为 `true`
         */
        bool GetRowBinding(GlobalSSBOBufferRegistry *pool,
                           const OSString            &uri,
                           uint32                     row_index,
                           GlobalSSBOBinding         &out);

        /// 按块名查（`spec.name`；无名块查不到）
        MaterialDataBlockAsset *FindByName(const char *name);

        /// 按来源路径查（内存注册的块没有路径，恒不命中）
        MaterialDataBlockAsset *FindAssetByPath(const OSString &path);

        /// 按下标取（越界返回 nullptr）
        MaterialDataBlockAsset *GetAssetAt(int index) { return blocks.At(index); }

        int GetCount() const { return blocks.GetCount(); }

        /// 清空表（先按凭据阈值有界退休各自的区间租约，再销毁句柄，
        /// 见 `GlobalSSBORowRangeLease` 与 `MaterialDataBlockAsset::RetireRows`）
        ///
        /// R2-C：退休位关闭时**不销毁**任何句柄 —— 先 `DetachAll()` 把关联断开（否则
        /// 本类作为值成员随宿主析构时，`ManagedArray` 仍会逐个 delete，正是 D2 的形态），
        /// 再把句柄数计入 `GetRetainedCount()`，由关闭报告上报为残留（O1=leak_and_report）。
        void Clear()
        {
            if(!RetireAllowed("MaterialDataBlockRegistry::Clear"))
            {
                retained_block_count += blocks.GetCount();
                blocks.DetachAll();
                return;
            }

            // 闸门放行后不再直接 blocks.Clear()：那会让句柄析构走租约 Release()，
            // ready_epoch 恒为 UINT64_MAX ⇒ 行永久 pin（行池只增不减）。改为逐块按凭据
            // 阈值有界退休；收不掉的句柄仍按 O1=leak_and_report 摘出并计入残留。
            //
            // 倒序遍历：每轮 i 恒为末元素，DeleteAt/DetachAt 不会把未处理的元素换进来。
            for(int i = blocks.GetCount() - 1; i >= 0; --i)
            {
                MaterialDataBlockAsset *asset = blocks.At(i);

                if(asset && asset->RetireRows(retire_submit_serial))
                {
                    blocks.DeleteAt(i);
                    continue;
                }

                blocks.DetachAt(i);
                ++retained_block_count;
            }
        }

        /// 退休被拒而保留下来的句柄数（关闭报告用）
        int GetRetainedCount() const { return retained_block_count; }

        /// 帧边界写入本帧成功提交的凭据序号（`GpuSubmissionToken::submit_serial`）。
        /// 只接受前进的值：0（无凭据）与回退值都忽略，不得把已有凭据抹掉。
        void NoteSubmitSerial(const uint64_t submit_serial)
        {
            if(submit_serial > retire_submit_serial)
                retire_submit_serial = submit_serial;
        }

        uint64_t GetRetireSubmitSerial() const { return retire_submit_serial; }

    private:

        /// `@name` 形式的名字查询：`OSString` 与句柄里的 `AnsiString` 用宽窄转换比较，
        /// 不假设两边编码相同。
        MaterialDataBlockAsset *FindByNameOS(const OSString &name);
    };//class MaterialDataBlockRegistry
}//namespace hgl::graph::mtl
