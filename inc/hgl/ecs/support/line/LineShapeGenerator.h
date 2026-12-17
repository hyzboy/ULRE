#pragma once

#include <hgl/ecs/support/line/LineShapeTypes.h>

namespace hgl::ecs
{
    /**
     * 纯 CPU 线段形状生成器：把线框形状参数生成为本地空间线段序列。
     *
     * 无 GPU / ECS 依赖，确定性输出；失败时清空 out 并返回 false。
     * 颜色只输出 LineColorRole，由管理器映射到调色板索引。
     */
    bool BuildLineShape(const LineShapeDesc &desc, LineShapeGeometry &out);

    /// 仅用于 Compound 子部件（type 不可为 Compound）。
    bool BuildLineShapePart(const LineShapePart &part,
                            const math::Matrix4f &parent_matrix,
                            ValueArray<LineSegmentData> &out_segments);
}//namespace hgl::ecs
