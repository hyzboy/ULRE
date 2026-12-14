#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/CoreType.h>
#include <hgl/core/ResourceHandle.h>
#include <hgl/scene/ssbo/ModelTemplateRows.h>
#include <cstdint>

namespace hgl::scene
{
    class GlobalSSBOBufferRegistry;
    struct ModelAssetContent;

    /**
     * ModelTemplateManager —— GPU 常驻「模型模板池」的打包与登记（plan T1.3）。
     *
     * 分工：本类只做**打包**（`ModelAssetContent` 的节点树 → 模板行 + 连续部件行）与
     * **池生命周期**（发号 / 还号）；模板池本体由 `GlobalSSBOBufferRegistry` 托管
     * （`::hgl::scene::GlobalSSBOType::ModelTemplatePool / ModelPartPool`，BDA 地址经
     * `GlobalAddresses.addr_model_template_pool / addr_model_part_pool` 下发给着色器）。
     *
     * 语义约定（详见 `ModelTemplateRows.h` 头注释）：
     * - 返回值 0（`ssbo::kInvalidModelTemplateID`）= 注册失败 / 无可用部件；
     * - 同一份 content 重复注册会得到**多个** template_id（每份独立部件段）；
     *   去重缓存是调用方（模型就绪回调 / 场景层）的职责，本类不持有任何 CPU 侧表；
     * - 注册后的行数据驻留 VRAM，直到显式 `RetireModelTemplate` 退休；退休只是**受理**
     *   延迟回收，行号要等回收泵用「已证明完成」水位线追平 `ready_epoch` 才真正归还
     *   （见 `GetProvenCompletedSerial` 契约），且必须在同一 owner 域内被收割。
     *
     * 线程约定：与 registry 其余写口一致 —— 仅主线程（模型流送提交路径）调用。
     */
    class ModelTemplateManager
    {
    public:

        /**
         * @brief 模板代理配置（LOD 级 1..3 + 阴影代理）—— **T4.1 / T4.2 的唯一写入口径**。
         *
         * 全 0 / 全 0.0f 的默认值 = 「无代理」⇒ 写回后模板行为与改造前完全一致。
         * 数组下标 `i` 对应**级号 i+1**（级 0 是本体，不占槽）。
         */
        struct ProxyConfig
        {
            uint32_t lod_proxy_template_ids[ssbo::kModelLodProxyCount] = { 0u, 0u, 0u };
            float    lod_screen_ratios[ssbo::kModelLodProxyCount]      = { 0.0f, 0.0f, 0.0f };
            uint32_t shadow_proxy_template_id = 0u;
        };

        /**
         * @brief 把一个已解析的模型内容打包注册进模板池。
         *
         * 部件 = (节点 × primitive) 的每个可绘制叶子；行序 = 节点下标升序、
         * 节点内 primitiveIndices 升序（展开侧按同一口径消费）。
         * 部件 `local_matrix` 直接取 `StaticMeshNode::worldMatrix`
         * （加载器已用 `ComposeNodeMatrices` 沿父链复合到模型根空间）。
         * 几何未就绪的图元仍会占一行，`geometry_id = 0` ⇒ GPU 展开跳过
         * （降级为「少画一个部件」，与哨兵哲学一致，不让物体整体消失）。
         *
         * @return 模板池行号（≠0）；失败返回 0
         */
        static uint32_t RegisterModelTemplate(GlobalSSBOBufferRegistry *registry,
                                              const ModelAssetContent &content);

        /**
         * @brief 延迟注销一个模板：模板行与部件行按 `ready_epoch` 进延迟回收队列。
         *
         * **模板与其部件行的唯一退休入口。**曾经的 `UnregisterModelTemplate` 走
         * `ReleaseRowRange` + `ReleaseID`（默认 `UINT64_MAX` = 永久 pin，直到关闭闸门
         * 打开），既不经水位线收割也不按正确顺序失效身份，且全仓零调用者，已删除 ——
         * 留着它等于留下第二条退休轨道。
         *
         * **与几何退休的顺序不变式（R5-c3）**：部件行把 `geometry_id` 烘进了 VRAM，而
         * 模板构建过程不持有几何的任何强引用（`PrimitiveAsset` 里是裸指针）。因此
         * 「模板先注销成功、几何后退休」是硬约束：
         * - 调用方必须先用本函数注销模板（成功），再放手几何资产；
         * - 两边阈值同源同宽限（成功提交数 + 3）且几何退休发生在其后
         *   ⇒ `T_geo >= T_part` ⇒ 部件行永远不晚于几何行被回收。
         *
         * 反例（先放几何再做本调用）会让部件行在几何行被回收后指向别的
         * `MeshDrawParams` —— 那是别名破坏，不是泄漏，且无法在关闭报告里看出。
         *
         * @param ready_epoch 最早可回收的「已成功提交」计数（口径见 ReleaseDeferred 的 R3-G 契约）
         * @param owner       回收域（world 身份），**必须**与 `CollectRetiredTemplates` 收割时用的
         *                    owner 同一个表达式。`ActiveRowPool::CollectRecyclable` 按 owner 指针
         *                    精确相等过滤，域不一致 ⇒ 这批行永远不会被收割（永久 pin），
         *                    因此这里不给默认值：漏传必须编译失败，而不是静默退化成 nullptr 域。
         */
        static bool RetireModelTemplate(GlobalSSBOBufferRegistry *registry,
                                        uint32_t template_id, uint64_t ready_epoch,
                                        const void *owner);

        /**
         * @brief 退休预检（**不提交任何状态**）。
         *
         * 校验模板行与**全部**部件行是否都能被 `ReleaseDeferred`，用于
         * 「交出自身份额之前」先回答「这段退休到底走不走得通」：
         * 份额一交出去，绑定就失去保护，不能等到提交阶段才发现部件行不通。
         *
         * @return true = 随后的 `RetireModelTemplate` 只可能被份额判据拒绝
         *         （份额由调用方负责先降到 0）。
         */
        static bool CanRetireModelTemplate(GlobalSSBOBufferRegistry *registry,
                                           uint32_t template_id);

        /**
         * @brief 所有者消失时的**责任移交**（c45b）：把无法当场完成的模板退休交给管理侧。
         *
         * 与 `RetireModelTemplate` 的区别：不要求调用方还能重试，也不再区分
         * 「预检/份额/行状态」哪一步失败 —— 只做**安全的**接管：
         *   · 身份必须仍解析到 `template_id`（防行号复用误杀）；
         *   · 不得还有别的消费者份额（不能替别的世界决定退休）；
         *   · 登记到注册表的待续退休簿，由帧边界泵继续推进。
         *
         * 失败（身份已变 / 行不可读 / 仍有份额 / 登记失败）⇒ 返回 false，责任仍在调用方。
         */
        static bool HandoffRetireOnOwnerLoss(GlobalSSBOBufferRegistry *registry,
                                             uint32_t template_id,
                                             hgl::ModelTemplateHandle expected_handle,
                                             uint64_t ready_epoch,
                                             const void *owner);

        /**
         * @brief 回填一个模板的 LOD / 阴影代理（T4.1 + T4.2）。
         *
         * **全有或全无**：任一校验失败 ⇒ 返回 false 且模板行**一个字节都不改**。
         *
         * 校验口径（与 `ModelTemplateRows.h` 的命名/阈值标准一一对应）：
         * - `template_id` 必须指向有效模板（`part_count/part_offset` 非 0）；
         * - 每个非 0 的 LOD 代理 id 必须指向有效模板，且 **≠ 本体、≠ 其它代理**（禁自引）；
         * - 非 0 代理必须配 **> 0** 的阈值，且阈值序列**单调不增**；`id == 0` ⇒ 阈值强制 0；
         * - 阴影代理 id 必须指向有效模板且 ≠ 本体（阴影代理可以等于某个 LOD 代理）；
         * - **禁套娃**：代理模板自己若已声明代理，不影响本次写入，但展开侧只跟随一跳
         *   （代理行的 `lod_*` / `shadow_proxy_template_id` 不被消费）⇒ 这里不做递归校验。
         *
         * 成功时同步维护 `flags`：有任一 LOD 代理 ⇒ 置 `kModelTemplateFlagLodEnabled`；
         * 有阴影代理 ⇒ 置 `kModelTemplateFlagShadowProxy`；两者皆无 ⇒ 两位清零（幂等）。
         *
         * @return true = 已写入（行级 dirty 已标），false = 校验失败（未写入）
         */
        static bool SetModelTemplateProxies(GlobalSSBOBufferRegistry *registry,
                                            uint32_t template_id,
                                            const ProxyConfig &cfg);
    };
}
