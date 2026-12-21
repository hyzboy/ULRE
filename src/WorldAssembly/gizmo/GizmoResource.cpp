#include<hgl/scene/geo/VKGeometry.h>
#include <hgl/render/vulkan/VkFwd.h>
#include<hgl/scene/geo/GeometryBufferPool.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/mtl/MaterialResolver.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/mtl/ScenePassProfileResolver.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/color/Color.h>
#include<hgl/scene/geo/InlineGeometry.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/ShaderProgramManager.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/module/SSBOBufferRegistry.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include"GizmoResource.h"

#include<hgl/mtl/MtlIncludes.h>



namespace hgl::world
{

namespace
{
    constexpr const COLOR gizmo_color[size_t(GizmoColor::RANGE_SIZE)] =
    {
        COLOR::MozillaCharcoal,
        COLOR::AntiqueWhite,
        COLOR::BlenderAxisRed,
        COLOR::BlenderAxisGreen,
        COLOR::BlenderAxisBlue,
        COLOR::GoldenYellow,
    };
}
    //bool InitGizmoScaleMesh();
    //void ClearGizmoScaleMesh();
    //
    //bool InitGizmoRotateMesh();
    //void ClearGizmoRotateMesh();

    namespace
    {
        scene::GeometryVertexFormat CreateGizmoGeometryVertexFormat()
        {
            scene::GeometryVertexFormat gvf;
            gvf.Add(::hgl::render::VertexSemantic::Position, VK_FORMAT_R32G32B32_SFLOAT, 3, sizeof(float) * 3);
            return gvf;
        }

        static scene::GraphicsContext *graphics_context=nullptr;

        struct GizmoResource
        {
            using ColorDataAccessor =
                scene::GlobalSSBODataAccessor;

            ColorDataAccessor color_row_accessors[size_t(GizmoColor::RANGE_SIZE)]{};
            scene::GlobalSSBOBinding color_bindings[size_t(GizmoColor::RANGE_SIZE)]{};
            scene::GeometryBufferPool * pool = nullptr;
            ::hgl::mtl::MaterialRecipe base_recipe{};

            scene::GeometryCreater *  prim_creater = nullptr;
        };

        static GizmoResource    gizmo_triangle{};

        struct GizmoMesh
        {
            scene::Geometry *geometry;
            scene::PrimitiveAsset asset;

        public:

            void Create(scene::Geometry *p)
            {
                geometry=p;
                asset = scene::PrimitiveAsset(geometry, &gizmo_triangle.base_recipe, ::hgl::render::PrimitiveType::Triangles);
            }

            void Clear()
            {
                asset = scene::PrimitiveAsset();
                geometry=nullptr;
            }
        };//class GizmoMesh

        GizmoMesh         gizmo_mesh[size_t(GizmoShape::RANGE_SIZE)]{};

        void InitGizmoMesh(const GizmoShape &gs,scene::Geometry *geometry)
        {
            if(!geometry)
                return;

            gizmo_mesh[size_t(gs)].Create(geometry);
        }

        // Create the SSBO holding one Color4f per GizmoColor slot.
        // PureColor MI data is exactly one Color4f (16 bytes, std430 vec4).
        bool InitColorSSBO(GizmoResource *gr)
        {
            if (!gr)
                return false;

            if (!graphics_context)
                return false;

            auto *buffer_manager = graphics_context->GetBufferManager();
            auto *domain_manager = graphics_context->GetGlobalSSBOBufferRegistry();
            if (!buffer_manager || !domain_manager)
                return false;

            // 颜色数据直接走 material 专用 registry；地址行表由 BDA
            // 运行时标志统一驱动，不属于 descriptor schema。
            {
                const uint32_t color_count = uint32_t(GizmoColor::RANGE_SIZE);

                for (uint32_t i = 0; i < color_count; ++i)
                {
                    auto &accessor = gr->color_row_accessors[i];
                    accessor =
                        domain_manager->GetAccessor<ssbo::EmissiveSurfaceRow>();
                    if (!accessor)
                        return false;

                    ssbo::EmissiveSurfaceRow row{};
                    row.color = GetColor4f(gizmo_color[i], 1.0f);
                    if (!accessor.Write(row))
                        return false;

                    gr->color_bindings[i] = accessor.GetGlobalSSBOBinding();
                    if (!gr->color_bindings[i].IsValid())
                        return false;
                }

                gr->base_recipe = ::hgl::mtl::MaterialRecipe{};
                gr->base_recipe.recipe_name = "Gizmo3D";
                gr->base_recipe.domain = ::hgl::mtl::MaterialDomain::UnlitSolid;
                gr->base_recipe.render_state_overrides.has_pipeline_config = true;
                gr->base_recipe.render_state_overrides.pipeline_config = ::hgl::mtl::MakeGizmoOverlayConfig();
                gr->base_recipe.textures.clear();
                gr->base_recipe.material_ssbo_binding = gr->color_bindings[0];
                ::hgl::mtl::NormalizeRecipe(gr->base_recipe);

                return true;
            }
        }

        bool InitGizmoResource3D()
        {
            if(!graphics_context)
                return(false);

            ::hgl::render::vulkan::Device *device=graphics_context->GetDevice();

            if(!device)
                return(false);

            auto *gizmo_mtl_manager = graphics_context->GetMaterialManager();
            if(!gizmo_mtl_manager)
                return(false);

            const scene::GeometryVertexFormat gizmo_gvf = CreateGizmoGeometryVertexFormat();

            {
                if(!InitColorSSBO(&gizmo_triangle))
                    return(false);

                // 借用设备级共享顶点池：寿命到图形关闭，由 GeometryManager 统一销毁。
                auto *geometry_manager = graphics_context->GetGeometryManager();
                if(!geometry_manager)
                    return(false);

                gizmo_triangle.pool = geometry_manager->CreateGeometryBufferPool(gizmo_gvf);

                if(!gizmo_triangle.pool)
                    return(false);

                if(!gizmo_triangle.pool->Init(   HGL_SIZE_1MB,       //最大顶点数量
                                                HGL_SIZE_1MB,       //最大索引数量
                                                ::hgl::render::vulkan::IndexType::U32))    //索引类型
                    return(false);
            }

            {
                gizmo_triangle.prim_creater=new scene::GeometryCreater(gizmo_triangle.pool);

                if(!gizmo_triangle.prim_creater)
                    return(false);
            }

            {
                using namespace scene::inline_geometry;

                {
                    InitGizmoMesh(GizmoShape::Square,scene::inline_geometry::CreatePlaneSqaure(gizmo_triangle.prim_creater));
                }

                {
                    scene::inline_geometry::CircleCreateInfo cci;

                    cci.center=math::Vector2f(0,0);
                    cci.radius=math::Vector2f(0.5,0.5);
                    cci.field_count=16;
                    cci.has_center=false;

                    InitGizmoMesh(GizmoShape::Circle,scene::inline_geometry::CreateCircle3DByIndexTriangles(gizmo_triangle.prim_creater,&cci));
                }

                {
                    scene::inline_geometry::CubeCreateInfo cci;

                    cci.ntb = scene::NTBType::Normal;
                    cci.tex_coord=false;

                    InitGizmoMesh(GizmoShape::Cube,scene::inline_geometry::CreateCube(gizmo_triangle.prim_creater,&cci));
                }

                {
                    InitGizmoMesh(GizmoShape::Sphere,scene::inline_geometry::CreateSphere(gizmo_triangle.prim_creater,16));
                }

                {
                    scene::inline_geometry::ConeCreateInfo cci;

                    cci.radius      =GIZMO_CONE_RADIUS;         //圆锥半径
                    cci.halfExtend  =1;                 //圆锤一半高度
                    cci.numberSlices=16;        //圆锥底部分割数
                    cci.numberStacks=3;         //圆锥高度分割数

                    InitGizmoMesh(GizmoShape::Cone,scene::inline_geometry::CreateCone(gizmo_triangle.prim_creater,&cci));
                }

                {
                    struct scene::inline_geometry::CylinderCreateInfo cci;

                    cci.halfExtend  =1;         //圆柱一半高度
                    cci.numberSlices=16;        //圆柱底部分割数
                    cci.radius      =1;         //圆柱半径

                    InitGizmoMesh(GizmoShape::Cylinder,scene::inline_geometry::CreateCylinder(gizmo_triangle.prim_creater,&cci));
                }

                {
                    struct scene::inline_geometry::TorusCreateInfo tci;

                    tci.innerRadius=0.975;
                    tci.outerRadius=1.0;
                    tci.numberSlices=64;
                    tci.numberStacks=8;

                    InitGizmoMesh(GizmoShape::Torus,scene::inline_geometry::CreateTorus(gizmo_triangle.prim_creater,&tci));
                }

                ENUM_CLASS_FOR(GizmoShape,int,i)
                {
                    if(!gizmo_mesh[i].geometry)
                        return(false);
                }
            }

            return(true);
        }
    }//namespace

    bool InitGizmoResource(scene::GraphicsContext *gc)
    {
        if(!gc)
            return(false);

        graphics_context=gc;

        ::hgl::render::vulkan::Device *device=graphics_context->GetDevice();
        if(!device)
            return(false);

        if(!InitGizmoResource3D())
            return(false);

        return(true);
    }

    void FreeGizmoResource()
    {
        for(GizmoMesh &gr:gizmo_mesh)
            gr.Clear();

        SAFE_CLEAR(gizmo_triangle.prim_creater);
        gizmo_triangle.pool = nullptr;   ///< 共享池由 GeometryManager 持有，这里只放弃借用
        for (auto &accessor : gizmo_triangle.color_row_accessors)
            accessor.Release();

        for (auto &binding : gizmo_triangle.color_bindings)
            binding = {};

        gizmo_triangle.base_recipe = ::hgl::mtl::MaterialRecipe{};

        graphics_context = nullptr;
    }

    const ::hgl::mtl::MaterialRecipe *GetGizmoRecipe3D()
    {
        return &gizmo_triangle.base_recipe;
    }

    const ::hgl::mtl::MaterialRecipe *GetGizmoRecipe3D(const GizmoColor &color)
    {
        (void)color;
        return &gizmo_triangle.base_recipe;
    }

    const scene::GlobalSSBOBinding *GetGizmoColorBinding(const GizmoColor &color)
    {
        RANGE_CHECK_RETURN_NULLPTR(color)
        return gizmo_triangle.color_bindings + size_t(color);
    }

    const scene::PrimitiveAsset *GetGizmoMeshAsset(const GizmoShape &shape)
    {
        if(!graphics_context)
            return nullptr;

        RANGE_CHECK_RETURN_NULLPTR(shape)

        return &(gizmo_mesh[size_t(shape)].asset);
    }
}//namespace hgl::world
