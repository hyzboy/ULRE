#include <hgl/app/WorkManager.h>
#include "../Shared/ExampleBoundedRun.h"
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/vulkan/assets/LevelAssetRegistry.h>
#include <hgl/world/assembly/LevelLoader.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/type/Smart.h>
#include <hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/ecs/render/vulkan/Context.h>
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;

using namespace hgl;
using namespace hgl::scene;
using namespace hgl::world;
using namespace hgl::ecs;

namespace
{
    GeometryVertexFormat CreateStandardGeometryVertexFormat()
    {
        return GeometryVertexFormat{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2HF},
            {VertexSemantic::Normal, VF_V2UN8},
        };
    }
}

class BasicLitMeshesApp : public WorkObject
{
private:
    ECSContext *ecs_context = nullptr;
    GeometryBufferPool *mesh_pool = nullptr;
    LevelInstance level_instance;

    bool InitGeometryBufferPool()
    {
        auto *geometry_manager = GetManager<GeometryManager>();
        if (!geometry_manager)
            return false;

        // 借用设备级共享顶点池：关闭时先清几何资产，再由 GeometryManager 释放池。
        mesh_pool = geometry_manager->CreateGeometryBufferPool(CreateStandardGeometryVertexFormat());
        return mesh_pool && mesh_pool->Init(
            HGL_SIZE_1MB,
            HGL_SIZE_1MB,
            IndexType::U32);
    }

    bool InitLevel()
    {
        ecs_context = GetECSContext();
        if (!ecs_context || !InitGeometryBufferPool())
            return false;

        GraphicsContext *graphics = ecs_context->Environment().GetGraphicsContext();
        LevelAssetRegistry *level_registry =
            graphics ? graphics->GetLevelAssetRegistry() : nullptr;
        if (!level_registry)
            return false;

        const LevelHandle level_handle = level_registry->GetOrLoadHandle(
            OS_TEXT("example/Material/BasicLitMeshes.level.toml"));
        if (!level_handle.IsValid())
            return false;

        GeometryCreater creater(mesh_pool);
        return LevelLoader::Instantiate(level_handle, level_registry, ecs_context,
                                        &creater, level_instance);
    }

public:
    ~BasicLitMeshesApp()
    {
        // 只结束示例自己的关卡作用域；几何与顶点池分别由 GeometryAssetRegistry /
        // GeometryManager 在关闭序列中统一回收，业务层不拆除管理器。
        level_instance.Release();
    }

    void Tick(double delta) override
    {
        bounded_run_.TickFrame();
        WorkObject::Tick(delta);
    }

    const bool IsDestroy() const override
    {
        return bounded_run_.ShouldExit() || WorkObject::IsDestroy();
    }

    ulre_example::BoundedRun bounded_run_{"BLM"};

    bool Init() override
    {
        return InitLevel();
    }
};

int os_main(int argc, os_char **argv)
{
    return RunFramework<BasicLitMeshesApp>(
        OS_TEXT("Standard Meshes"),
        argc,
        argv,
        1280,
        720);
}
