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

namespace hgl::graph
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
    constexpr const char *kResourceDanglingSchemaName = "ulre.resource.dangling";
    constexpr const char *kResourceProfileSchemaName  = "ulre.resource.profile";
    constexpr uint32      kResourceProtocolSchemaVersion = 1;

    /// `resource.get_metrics` 的字段名清单摘要（口径见上）
    uint64 GetResourceMetricsSchemaHash();
    /// `resource.audit_dangling` 的字段名清单摘要
    uint64 GetResourceDanglingSchemaHash();
    /// `resource.get_profile` 的字段名清单摘要
    uint64 GetResourceProfileSchemaHash();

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
     * `resource.audit_dangling`：只报账本**看得见**的事实。
     *
     * 能力边界写进响应体（`limitation`）：本层不持有世界/ECS 上下文，
     * 无法逐实体扫描句柄；这里给出的是代际失配与回绕的归属统计。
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
}//namespace hgl::graph
