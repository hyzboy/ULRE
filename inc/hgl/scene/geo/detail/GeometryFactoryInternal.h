#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * GeometryFactoryInternal —— `GeometryFactory` 销毁入口的**引擎内部**适配层。
 *
 * 背景：`GeometryFactory::Destroy` / `DestroyRef` 已收为 `private`，业务层不再能
 * 通过包含公共头直接物理销毁几何对象。引擎内部仍有合法的销毁点：
 *
 *   · 从未发布的失败回滚（创建后未入表/未装配）；
 *   · 已由退休记录完成归还、或关闭期已证明静默的销毁。
 *
 * 这些点统一经本结构体访问，形成**单一可审计入口**：
 *   · 生产代码只允许引擎内部（SceneGraph / ECS 内部模块 / 退休执行器）包含；
 *   · `example/**` 与 `src/Tools` 运行期宿主禁止包含 —— 由
 *     `scripts/ci/scan-example-lifecycle.ps1` 的 `internal_header_include` 规则强制。
 *
 * 本头不引入新状态、不做所有权判断；它只是把「谁能调用」从公共 API 面上收走。
 */

#include <hgl/scene/geo/GeometryFactory.h>

namespace hgl::scene
{
    struct GeometryFactoryInternal
    {
        static void Destroy(Geometry *geometry)
        {
            GeometryFactory::Destroy(geometry);
        }

        static void DestroyRef(Geometry *&geometry)
        {
            GeometryFactory::DestroyRef(geometry);
        }
    };
}//namespace hgl::scene
