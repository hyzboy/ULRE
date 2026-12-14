#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/type/String.h>

/**
 * GeometryFactory —— 几何对象的**唯一构造/销毁权威**。
 *
 * 为什么需要它：`Geometry` 的创建点曾经散落在 `GeometryCreater`、`GeometryLoader`
 * 的自由函数里，销毁点散在资产句柄、注册表与退休执行器里。业务代码因此可以
 * `new Geometry(...)` 另造一份、也可以直接 `delete` 注册表持有的对象 ——
 * 后者正是把设备状态赌在析构顺序上的缺陷来源。
 *
 * 现在：`Geometry` 的构造与析构都对业务层不可见（protected + 仅本工厂可访问），
 * 所有创建/销毁都必须经过本工厂，成为**单一可审计入口**：
 *
 * - `Create`       —— 只负责对象构造；所有权交给调用方（内部创建器/加载器），
 *                     随后必须移交给 `GeometryAssetRegistry`；
 * - `Destroy`      —— 物理销毁。只允许两类调用者：
 *                     ① 从未发布的失败回滚（创建后未入表/未装配）；
 *                     ② 已由退休记录完成归还、或关闭期已证明静默的销毁。
 *                     绝不允许业务层用它释放仍在使用的几何。
 *
 * 不引入独立令牌类型：构造/析构的可访问性就是令牌本身（`friend class
 * GeometryFactory`），不会出现「谁都能拿到钥匙」的伪权限。
 */

namespace hgl::scene
{
    class Geometry;
    class GeometryData;

    /// 受限内部接口（定义在 geo/detail/GeometryFactoryInternal.h，业务层禁止包含）。
    struct GeometryFactoryInternal;

    class GeometryFactory
    {
    public:

        /**
         * @brief 构造一个几何对象。
         *
         * @param name 诊断名（进入对象与日志，不参与所有权判断）
         * @param data 几何数据；为空表示「无 GPU 数据」的对象（测试/占位）
         * @return 成功返回新对象；失败返回 nullptr（不会返回半初始化对象）
         */
        static Geometry * Create(const AnsiString &name, GeometryData *data);

    private:

        /**
         * @brief 物理销毁一个几何对象。
         *
         * 调用者必须能证明「GPU/消费者都不再引用它」：
         * 未发布回滚，或退休/静默关闭已走完。业务层没有合法调用理由。
         *
         * **非公开**：引擎内部经 `GeometryFactoryInternal` 访问；业务层只能通过
         * 资产注册表 / 退休流程释放，包含内部头即被 CI 门禁拒绝。
         */
        static void Destroy(Geometry *geometry);

        /// `Destroy` 的引用便利版：销毁后把指针置空（替代 `SAFE_CLEAR(geometry)`）。
        static void DestroyRef(Geometry *&geometry)
        {
            if (geometry)
            {
                Destroy(geometry);
                geometry = nullptr;
            }
        }

        friend struct GeometryFactoryInternal;
    };
}//namespace hgl::scene
