#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * GeometryDataLifecycleAccess —— 几何数据销毁入口的**引擎内部**适配层。
 *
 * `GeometryData` 的析构已收为 `protected`：业务层不能 `delete` 一份几何数据，
 * 能销毁它的只有持有它的 `Geometry`、创建它的 `GeometryCreater`，以及
 * `CreateGeometryData` 的失败回滚分支。
 *
 * 失败回滚发生在自由函数里（无类可作 friend），因此由本结构体承接：
 *   · 只服务「创建过程失败、对象尚未对外发布」的这一条路径；
 *   · `example/**` 与 `src/Tools` 运行期宿主禁止包含 —— 由
 *     `scripts/ci/scan-example-lifecycle.ps1` 的
 *     `geometry_data_internal_header_include` 规则强制。
 *
 * 注意：本入口只解决**访问控制**，不替代几何退役仲裁。已发布的几何数据仍由
 * `Geometry` / 资产注册表的退休流程释放。
 */

#include <hgl/scene/geo/VKGeometryData.h>

namespace hgl::scene
{
    struct GeometryDataLifecycleAccess
    {
        template<typename T>
        static void Destroy(T *payload)
        {
            delete payload;
        }
    };
}//namespace hgl::scene
