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

namespace hgl::graph
{
    /// `resource.get_metrics`：资源健康账本全量快照
    AnsiString BuildResourceMetricsJSON();

    /**
     * `resource.audit_dangling`：只报账本**看得见**的事实。
     *
     * 能力边界写进响应体（`limitation`）：本层不持有世界/ECS 上下文，
     * 无法逐实体扫描句柄；这里给出的是代际失配与回绕的归属统计。
     */
    AnsiString BuildResourceDanglingAuditJSON();
}//namespace hgl::graph
