#pragma once

/**
 * ResourceTelemetryJson —— 资源遥测的协议序列化（与传输层无关）。
 *
 * 从 `DebugBridgeServer.cpp` 里抽出来，只为可测：协议字段是**契约**，
 * 必须能在没有命名管道、没有设备的台架上直接验证 JSON 形状与取值。
 *
 * 字段口径见 `hgl/core/ResourceTelemetryLedger.h`（本文件不二次解释计数含义）。
 */

#include <hgl/type/String.h>
#include <hgl/core/ResourceHandleCodec.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /**
     * 协议 schema 标识（rh9-schema）。

     * 为什么要显式声明：这两份文档是 `ulre-render` / 调试前端的**取值契约**。
     * 字段改动过去只能靠读源码发现，前端要么静默读到旧字段，要么在字段改名后
     * 把「取值失败」当成「计数为 0」——两者都表现为错误的健康结论。
     *
     * 版本规则（冻结）：
     *   · **追加**可选字段 ⇒ 升 minor（`schema_version` +1 不改变既有字段语义）；
     *   · **改名 / 删除 / 改语义** ⇒ 升 major（`schema` 的名字换掉，例如
     *     `ulre.resource.metrics/2`），消费方按名字整体切换而不是猜。
     *
     * `schema_hash` 是**字段名清单**的 FNV1a-64 摘要：它不反映字段取值，只反映
     * 「这一版都输出哪些名字」。新增/删除/改名任一发生都会改变它，因此前端可以在
     * 不解析取值的情况下判断自己手上的读取代码是否还匹配。
     */
    constexpr const char *kResourceMetricsSchemaName  = "ulre.resource.metrics";
    // rh8-dangling-audit 改了 `scope` / `limitation` / `healthy` 的语义（从「只报
    // 账本计数」变成「账本计数 + 实体引用快照」）⇒ 按上面的规则升 major 换名字，
    // 而不是让旧消费方拿着同名文档读到不同含义的 healthy。
    // rh9-audit 改了 `suspects` 的收录语义（从「只列身份痕迹」变成「按冻结判据
    // 分四层收录，含正常中间态」），并追加 `suspect_fields` 与每条 4 个上下文字段
    // ⇒ 同样按 major 换名字：旧消费方若把「在 suspects 里」当成「不安全」会读错。
    constexpr const char *kResourceDanglingSchemaName = "ulre.resource.dangling/3";
    constexpr const char *kResourceProfileSchemaName  = "ulre.resource.profile";
    // rh9-metrics 新增的两份文档：快照的规范文本出口与来源账本出口。
    constexpr const char *kResourceSnapshotSchemaName = "ulre.resource.snapshot";
    constexpr const char *kResourceSourcesSchemaName  = "ulre.resource.sources";
    constexpr const char *kResourceBaselineSchemaName = "ulre.resource.baseline";
    constexpr uint32      kResourceProtocolSchemaVersion = 1;

    /// `resource.get_metrics` 的字段名清单摘要（口径见上）
    uint64 GetResourceMetricsSchemaHash();
    /// `resource.audit_dangling` 的字段名清单摘要
    uint64 GetResourceDanglingSchemaHash();
    /// `resource.get_profile` 的字段名清单摘要
    uint64 GetResourceProfileSchemaHash();
    /// `resource.get_snapshot` 的字段名清单摘要
    uint64 GetResourceSnapshotSchemaHash();
    /// `resource.get_sources` 的字段名清单摘要
    uint64 GetResourceSourcesSchemaHash();
    /// `resource.save_baseline` 的字段名清单摘要
    uint64 GetResourceBaselineSchemaHash();

    /**
     * 句柄的对外文本形式（32 字符小写 hex，见 `rh1-codec-hash`）。
     *
     * 协议里凡表达**身份**一律用这个形式：裸指针不能出现在响应里（地址即内部状态，
     * 且跨进程无意义），十进制拼接则无法区分 index / generation / domain。
     * 无效句柄返回全 0 的 32 个 `0`，调用方无需特判。
     */
    template<typename Tag>
    AnsiString FormatResourceHandleText(const ResourceHandle<Tag> &handle)
    {
        char text[kResourceHandleHexBufferSize];

        if (!EncodeResourceHandleHex(handle, text, sizeof(text)))
            return AnsiString("00000000000000000000000000000000");

        return AnsiString(text);
    }

    /// `resource.get_metrics`：资源健康账本全量快照
    AnsiString BuildResourceMetricsJSON();

    /**
     * `resource.audit_dangling`：账本计数 + 实体级引用快照（rh8-dangling-audit）。
     *
     * 两半事实合在一份文档里：
     *   · `suspects` —— 按大类聚合的嫌疑明细（rh9-audit）。收录与排序按冻结判据
     *     分四层：代际失配/回绕 → 释放被借用挡回 → 全被借走 → 推迟表未收割。
     *     每条带 `suspect_fields` 列出的 8 个字段；**只有第一层参与 `healthy`**，
     *     后三层是正常中间态，列出来只为诊断（口径见 metrics-fields 文档 §4/§5）；
     *   · `dangling_sites` —— 逐条持有者，**从未被解析过**的悬挂句柄也在这里。
     *
     * 数据来自 `ResourceReferenceBook`：世界在帧边界发布自己此刻握着的引用，
     * 本层只读判定，不解析载荷、不改变任何遥测计数。
     *
     * 能力边界仍写进响应体（`limitation`）：只覆盖已登记世界的**实体组件**持有者；
     * 系统级与表级持有者（批处理缓冲、管线键、材质副表等）不在扫描面内。
     * 快照被截断时 `reference_truncated` 为真，`healthy` 随之为假 —— 扫不全不得声称干净。
     */
    AnsiString BuildResourceDanglingAuditJSON();

    /**
     * `resource.get_profile`：资源**生命周期画像**（rh8-profile）。
     *
     * 只回答一个问题：「本帧快照里，哪些资源大类的回收链最卡」。排序口径固定为
     * **瞬时**量之和 `pending_releases + borrowed_slots`，只列出分数非 0 的大类。
     *
     * 两条刻意的排除：不按 `live` 排序（用量大不等于有问题，会让真正的回收阻塞被淹没）；
     * 不把 `blocked_release` / `deferred_released` 计入分数（累计量会让分数永不归零，
     * 「已恢复正常」的大类会一直挂在画像顶部）—— 它们仍随行输出，作为诊断上下文。
     *
     * 数据来自 `ResourceTelemetryLedger` 的**帧边界一致快照**（rh8-snapshots），
     * 因此各行的时刻相同，可以直接横向比较。
     */
    AnsiString BuildResourceProfileJSON();

    /**
     * `resource.get_snapshot`：账本快照 + **规范文本**（rh9-metrics）。
     *
     * 与 `resource.get_metrics` 的数值同源同口径，区别只在一个字段：`canonical`
     * 是按 §92.1 冻结形式拼出的逐字节可比对文本（首行总数、行按 kind 升序、
     * 字段固定顺序、十进制无填充）。回归比对要的是「同一状态两次采集必须完全相同」，
     * JSON 的键序与浮点格式都不适合承担这件事，因此把文本一并给出。
     *
     * 只读快照，不触发任何发布；发布时机仍由帧边界的 RefreshAll 决定。
     */
    AnsiString BuildResourceSnapshotJSON();

    /**
     * `resource.get_sources`：来源账本（rh8-source-ledger）的协议出口。
     *
     * 两半事实：`rows` 是逐来源明细（含调用方登记的名字），`kinds` 是按大类聚合
     * （§35.3 deferred 到本任务的口径）。`ledger_rejected` 是账本级拒绝
     * （非法 kind / 空名 / 未登记 id / count 0），与行内 `rejected` 不是同一口径。
     *
     * `healthy` 只看「有没有未归还的持有」与「有没有超额释放」：登记被拒是调用方
     * 参数问题，单独由 `ledger_rejected` 暴露，不混进资源健康结论。
     */
    AnsiString BuildResourceSourcesJSON();

    /**
     * `resource.save_baseline`：把当前基线文本写盘（rh9-metrics，§98.10）。
     *
     * 文本是三段合成：`[snapshot]` / `[profile]` / `[sources]`，口径与
     * `hgl/core/ResourceTelemetryBaseline.h` 一致。落盘目录固定为 `.ulre-captures`，
     * 文件名带微秒时间戳 —— **不接受调用方传入路径**，调试桥不新增任意写盘面。
     *
     * 响应里同时给出 `canonical`（全文）与 `path` / `bytes`，工具侧可以既不读盘
     * 也拿到可比对文本。失败时 `valid` 为假、`error` 给出原因，不抛异常。
     */
    AnsiString SaveResourceTelemetryBaselineJSON();
}//namespace hgl::render::vulkan

#include<hgl/render/vulkan/VkFwd.h>
