#pragma once

#include<hgl/object/TickObject.h>
#include<hgl/type/String.h>
#include<hgl/log/Log.h>
#include<hgl/math/VectorTypes.h>
#include<vulkan/vulkan.h>
#include <cstdint>

namespace hgl { class Color4f; }

namespace hgl::scene
{
    class RenderContext;
    class Camera;
    class GraphicsContext;
    class Geometry;
    class GeometryAsset;
    class GeometryAssetRegistry;
    class GeometryVertexFormat;
    struct GlobalSSBOBinding;
    template<typename T> T *GetGraphicsManager(GraphicsContext *gc);
}

namespace hgl::mtl
{
    struct MaterialRecipe;
    class MaterialDataRowBinding;
}

namespace hgl::ecs { class ECSContext; }

namespace hgl::render
{
    struct ViewportInfo;
}

namespace hgl::render::vulkan { class Device; }

namespace hgl::graph
{
struct CameraInfo;
}

namespace hgl::app
{
    /**
    * 工作对象</p>
    *
    * 逻辑更新写在 Tick（每帧、渲染前）；渲染帧内的录制钩子是 OnRenderPass。
    * 两者时序与合同见 OnRenderPass 的注释——不要在 OnRenderPass 里改场景状态。
    */
    class WorkObject:public TickObject
    {
    protected:

        OBJECT_LOGGER

    private:

        ecs::ECSContext *world=nullptr;

        /// 统一退出请求状态。只表达"想退出"这一意图，不在此销毁任何资源；
        /// 帧循环在安全边界结束，宿主关闭仲裁负责收尾。退出码保留首个非零结果。
        bool exit_requested_ = false;
        int  exit_code_      = 0;

    protected:

        // 以下数据在 ECS 模式下来自 ECSContext/GraphicsContext

    public:

        /// ECS 世界（唯一权威）。图形资源一律经它派生，见下方便捷方法。
        ecs::ECSContext *           GetECSContext       ()const{return world;}

        scene::RenderContext *      GetRenderContext    ()const;
        scene::GraphicsContext *    GetGraphicsContext  ()const;

        /// Find a loaded material recipe, loading the default recipe directory on first miss.
        const ::hgl::mtl::MaterialRecipe *GetRecipe(const char *name);

        /**
         * @brief 按 `AssetURI` 取几何句柄（无则建）。
         *
         * `geo:builtin:cube` / `builtin:cube` / `geo:file:res/geo/x.geo.toml` / 裸路径，
         * 语义见 `GeometryAssetRegistry::GetOrLoadURI`。
         *
         * `format_override` 为空时用预设自带的顶点格式（`GetStandardGeometryVertexFormat`）；
         * 需要 Position/TexCoord/Normal 之外的语义（顶点色、gizmo 专用布局等）时传入。
         *
         * 返回的句柄由 `GraphicsContext` 的几何资产注册器持有，**不要**自行 delete，
         * 也不要交给其它容器托管（注册器是唯一销毁权威）。
         */
        const scene::GeometryAsset *GetGeometryAsset(const char *uri,
                                                    const scene::GeometryVertexFormat *format_override=nullptr);

        /**
         * @brief `GetGeometryAsset()` 的裸几何便捷入口。
         *
         * 生命周期跟随注册器：**不要**自己 delete，也不要交给 `GeometryManager`。
         * `format_override` 语义同 `GetGeometryAsset()`。
         * 返回的几何可能是异步流送的载体，`file:` 来源需要渲染门禁判断是否就绪。
         */
        scene::Geometry *GetGeometry(const char *uri,
                                      const scene::GeometryVertexFormat *format_override=nullptr);

        /**
         * @brief 按 `mtldata` URI + 行号取材质数据行的全局绑定。
         *
         * 这是**手工建实体**示例的入口：它们不走 `RenderableBuilder`，但要给
         * Scene 运行行绑定（`GlobalSSBOBinding`）并配套 `MaterialData::SetDataResource()`
         * 各填一个 `GlobalSSBOBinding` —— 一个 URI + 一个行号就够，数据本身在文件里。
         *
         * @code
         * GlobalSSBOBinding binding{};
         * if (!GetMaterialDataBinding("mtldata:@sphere", 0, binding)) return false;
         * material_data->SetDataResource(binding);
         * ...
         * material_data_comp->SetDataResource(binding);
         * @endcode
         *
         * 数据块首次使用时整块上传（同一块重复调用只上传一次）。URI 写法见
         * `MaterialDataBlockRegistry::GetOrLoadURI`。失败时 `out` 保持不动并返回 false。
         */
        bool GetMaterialDataBinding(const char *uri, uint32_t row_index,
                                    scene::GlobalSSBOBinding &out);

        /**
         * @brief 按 `mtldata` URI + 行号取得**受管**材质数据行绑定。
         *
         * 与上一条 `GlobalSSBOBinding` 重载的分工：本入口把数据块身份与消费者份额一并
         * 交给 `MaterialDataRowBinding`，由其析构（或 `Reset()`）在收尾时归还；行校验、
         * 整块幂等上传与失败报告都由注册表统一完成。失败时 `out` 为无效绑定，且
         * `out.GetStatus()` / `out.GetFailureReason()` 给出显式原因。
         */
        bool GetMaterialDataBinding(const char *uri, uint32_t row_index,
                                    ::hgl::mtl::MaterialDataRowBinding &out);

        bool LoadRecipeFile(const OSString &path);
        bool LoadRecipeDirectory(const OSString &path);

        ::hgl::render::vulkan::Device *       GetDevice           ()const;

        /// 几何资产注册器（设备级；`GetGeometry` / `GetGeometryAsset` 的真身）。
        /// 需要挂共享顶点池创建器时用 `scene::SharedCreaterScope`。
        scene::GeometryAssetRegistry * GetGeometryAssetRegistry()const;

        /**
         * 管理器查询转发（`GraphicsContext::GetManager<T>()`）。
         *
         * F-4 复核结论：这是**查询**用途，不得当作销毁入口。`WorkObject` 面上
         * 不暴露任何 `Destroy/Release` 型转调 —— 受管资源只有三条释放路径
         * （句柄退休 / 份额归还 / 关闭仲裁），销毁权在管理器而不在业务对象。
         * `ReleaseOwnedTrees` 是 protected 的宿主关闭钩子，不是消费者 API。
         */
        template<typename T> T *    GetManager          ()const
        {
            return scene::GetGraphicsManager<T>(GetGraphicsContext());
        }

        const VkExtent2D *          GetExtent           ();
        const ::hgl::render::ViewportInfo * GetViewportInfo     ()const;
        const math::Vector2i *      GetMouseCoord       ()const;

        /// 设置清屏色。清屏色唯一权威在渲染目标上（RenderTargetDesc::clear_color），
        /// 本方法转发写入当前世界绑定的 RT——与离屏 RT 的 desc 声明同一存储。
        void SetClearColor(const Color4f &color);

    public:

        /**
         * @brief 请求应用退出（唯一合法退出入口）。
         *
         * 只置位退出意图并合并退出码，**绝不**在渲染/提交回调栈内销毁设备或
         * 工作对象：首个非零码锁存，后续成功码或其他码都不能覆盖；这允许后续清理
         * 请求退出时保留先前的失败结果。`WorkManager::Run` 在下一个安全帧边界看到
         * `IsDestroy()` 为真后结束帧循环，`RunFramework` 再按
         * `PrepareClose → 析构 WorkObject → Close` 的统一关闭顺序收尾，并把
         * `GetExitCode()` 合成进进程返回码。
         */
        void RequestExit(int exit_code = 0)
        {
            if (exit_code_ == 0 && exit_code != 0)
                exit_code_ = exit_code;

            exit_requested_ = true;
        }

        bool IsExitRequested()const{return exit_requested_;}
        int  GetExitCode     ()const{return exit_code_;}

        virtual const bool IsDestroy  ()const{return exit_requested_;}

        /**
         * @brief 宿主关闭前的显式作用域收尾（唯一合法的子世界/外部树拆除入口）。
         *
         * `RunFramework` 在 `PrepareClose()` 证明设备静默之后、`WorkObject` 析构之前
         * 调用它。拥有子世界（如 `scene::OffscreenWorld`）或外部事件循环宿主的
         * 派生类必须在这里完成拆除，而不是依赖析构顺序。
         *
         * @param io_reason 失败时填写仍未拆完的原因
         * @return true = 依赖树已全部拆除（幂等，可重复调用）；
         *         false = 仍有依赖保留，宿主会记录并保持 leak_and_report 策略。
         */
        virtual bool ReleaseOwnedTrees(AnsiString &io_reason)
        {
            io_reason.Clear();
            return true;
        }

    protected:

        // 保护的默认构造函数，用于子类或框架初始化
        WorkObject() = default;

    public:

        virtual ~WorkObject();

        /// 注入 ECS 世界（由 RunFramework / 外部事件循环驱动方在 Init() 之前调用）
        void SetECSContext(ecs::ECSContext *ctx);

        virtual bool Init()=0;

        virtual void Tick(double);

        /// 渲染帧内录制钩子：动态渲染 pass 已开（BeginRenderPass 之后）、
        /// ECS 系统绘制之前、命令缓冲录制中执行。
        ///
        /// 合同：current_render_cmd 有效，只准录制绘制命令（vkCmdDraw 等）；
        /// **不要在此修改场景状态**（transform/材质等）——那属于 Tick
        ///（TransformSystem 在本回调之后才提交变换，Tick 里改与本回调里改
        /// 效果同帧等价；放 Tick 语义正确且不占用录制时间）。
        /// 范本：example/ApiValidation/SimpleMeshTriangle.cpp
        virtual void OnRenderPass(double delta_time) {}

    public:

        // Use RenderContext/GraphicsContext directly for resource creation.
    };//class WorkObject
}//namespace hgl::app
