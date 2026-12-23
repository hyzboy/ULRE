/** SplineMesh 管线/分段变形/物理代理源码契约（纯 CPU，无 GPU 依赖）。 */

#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <cstring>

using namespace hgl;

namespace
{
    int checks = 0;
    int failed = 0;
    bool Check(bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"[FAIL] %s", what);
        }
        return ok;
    }
    bool ReadSource(const OSString &path, AnsiString &out_text)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out_text.Strcat(chunk, static_cast<int>(got));
        return true;
    }
    bool Contains(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }
    bool ContainsInOrder(const AnsiString &src, const char *first, const char *second)
    {
        const char *first_pos = strstr(src.c_str(), first);
        const char *second_pos = first_pos ? strstr(first_pos, second) : nullptr;
        return first_pos && second_pos;
    }

    void TestSourceContracts()
    {
        AnsiString pipeline_cpp, pipeline_h, collision_cpp, collision_h, systems_cpp,
            defaults, vertex_cfg, resolver, glsl_helper, glsl_mesh, glsl_inst, inline_h,
            instanced_component_h, component_h, curve_h, curve_cpp, collect_h, collect_cpp;
        if (!ReadSource(OS_TEXT("src/ecs/support/spline/SplineMeshRenderPipeline.cpp"), pipeline_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/spline/SplineMeshRenderPipeline.h"), pipeline_h)
         || !ReadSource(OS_TEXT("src/ecs/support/spline/SplineCollisionSystem.cpp"), collision_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/support/spline/SplineCollisionSystem.h"), collision_h)
         || !ReadSource(OS_TEXT("src/ecs/support/spline/SplineMeshRenderSystem.cpp"), systems_cpp)
         || !ReadSource(OS_TEXT("src/ecs/core/DefaultSystems.cpp"), defaults)
         || !ReadSource(OS_TEXT("inc/hgl/mtl/VertexShaderNodeConfig.h"), vertex_cfg)
         || !ReadSource(OS_TEXT("inc/hgl/mtl/VertexNodeConfigResolver.h"), resolver)
         || !ReadSource(OS_TEXT("ShaderLibrary/module/vertex/helpers/spline_deform_helpers.glsl"), glsl_helper)
         || !ReadSource(OS_TEXT("ShaderLibrary/module/vertex/transform_spline_mesh.glsl"), glsl_mesh)
         || !ReadSource(OS_TEXT("ShaderLibrary/module/vertex/transform_spline_instanced.glsl"), glsl_inst)
         || !ReadSource(OS_TEXT("inc/hgl/scene/geo/InlineGeometry.h"), inline_h)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/components/SplineMeshComponent.h"), component_h)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/components/InstancedSplineMeshComponent.h"), instanced_component_h)
         || !ReadSource(OS_TEXT("CMMath/inc/hgl/curve/CurvePath.h"), curve_h)
         || !ReadSource(OS_TEXT("CMMath/src/curve/CurvePath.cpp"), curve_cpp)
         || !ReadSource(OS_TEXT("inc/hgl/ecs/systems/render/collect/RenderCollectSystem.h"), collect_h)
         || !ReadSource(OS_TEXT("src/ecs/systems/render/collect/RenderCollect_Program.cpp"), collect_cpp))
        {
            Check(false, "SMC-1 source files readable");
            return;
        }

        Check(Contains(pipeline_cpp, "BufferRangePool") && Contains(pipeline_cpp, "range_pool_.Init")
           && Contains(pipeline_cpp, "lease.Commit(range)"), "SMC-2 immutable BufferRangePool-backed spline ranges");
        Check(Contains(pipeline_cpp, "BindBda(cmd, ::hgl::render::vulkan::ResourceUsage::Read")
           && Contains(pipeline_cpp, "RangeUseIsRetired"), "SMC-2 GPU use evidence gates range retirement");
        Check(Contains(pipeline_h, "CreateSourceMesh(EntityID source_entity_id,")
           && Contains(pipeline_cpp, "source->entity_id = source_entity_id")
           && Contains(pipeline_cpp, "EnsureSourceSnapshot")
           && Contains(pipeline_cpp, "MaterialRuntimePipelineTable")
           && !Contains(pipeline_cpp, "CreateTube")
           && !Contains(pipeline_cpp, "CreateCube")
           && !Contains(pipeline_cpp, "CreateRectangle"),
              "SMC-3 source geometry and material snapshots come from caller-owned entities");
        Check(Contains(pipeline_cpp, "OrientationMode::SplineMesh")
           && Contains(pipeline_cpp, "OrientationMode::SplineInstanced"), "SMC-3 single/instanced shader orientations");
        Check(Contains(pipeline_cpp, "instance_stride_sections")
           && Contains(pipeline_h, "pooled_command_buffers"), "SMC-3 instanced section table stride and buffer pool stats");
        Check(Contains(collect_h, "GeometryData::PrimitiveAssetView primitive_asset")
           && Contains(collect_cpp, "out_snapshot.primitive_asset = std::move(primitive_asset)")
           && Contains(collect_cpp, "snapshot.primitive_asset = {}"),
              "SMC-4 prepared snapshots retain and release the source primitive asset lease");
        Check(Contains(pipeline_cpp, "source->snapshot.primitive_asset.Get()")
           && Contains(pipeline_cpp, "RecordPipelineReadUse")
           && Contains(pipeline_cpp, "RecordGeometryReadUses")
           && Contains(pipeline_cpp, "SplineMesh:mesh_draw_params")
           && Contains(pipeline_cpp, "SplineMesh:draw-command")
           && Contains(pipeline_cpp, "SplineMesh:task-indirect")
           && Contains(pipeline_cpp, "SplineMesh:draw-count")
           && Contains(pipeline_cpp, "SplineMesh:identity-l2w")
           && Contains(pipeline_cpp, "SplineMesh:identity-l2w-index")
           && Contains(pipeline_cpp, "SplineMesh:material-instance-addresses")
           && Contains(pipeline_cpp, "SplineMesh:material-data")
           && ContainsInOrder(pipeline_cpp,
                              "RecordGeometryReadUses",
                              "scene::PushRootAddresses")
           && ContainsInOrder(pipeline_cpp,
                              "scene::PushRootAddresses",
                              "DrawMeshTasksIndirectCount"),
              "SMC-4 spline draws register every GPU read resource before root addresses and submit");

        Check(Contains(vertex_cfg, "SplineMesh,") && Contains(vertex_cfg, "SplineInstanced,")
           && Contains(resolver, "transform_spline_mesh.glsl")
           && Contains(resolver, "transform_spline_instanced.glsl"), "SMC-5 orientation enum and stage3 resolver");
        Check(Contains(glsl_helper, "SplineGPUHeader") && Contains(glsl_helper, "SplineGPUSection")
           && Contains(glsl_helper, "SPLINE_GPU_HEADER_BYTES = 32u")
           && Contains(glsl_helper, "SPLINE_GPU_SECTION_BYTES = 128u")
           && Contains(glsl_helper, "start_width") && Contains(glsl_helper, "end_width")
           && Contains(pipeline_cpp, "out.start_width = s.start_width")
           && Contains(glsl_helper, "SplineDeformPosition") && Contains(glsl_helper, "SplineDeformNormal"),
              "SMC-5 GPU layout matches CPU header 32B/section 128B with width");
        Check(Contains(glsl_mesh, "SplineDeformPosition(local_pos.xyz, 0u)")
           && Contains(glsl_inst, "gl_InstanceIndex"), "SMC-5 single and instanced transform modules bind correct instance");

        Check(Contains(collision_cpp, "ModelCollisionProxyComponent") && Contains(collision_cpp, "AddConvexHull")
           && Contains(collision_cpp, "OnCollisionProxyUpdated")
           && !Contains(collision_cpp, "JoltPhysicsSystem")
           && !Contains(collision_cpp, "GetVkBuffer") && !Contains(collision_cpp, "GetBufferDeviceAddress"),
              "SMC-6 physics proxies consume CPU sections only and never read GPU BDA");
        Check(Contains(collision_h, "SyncAll") && Contains(collision_h, "last_synced_revision"),
              "SMC-6 collision sync is revision-gated");

        Check(Contains(systems_cpp, "ExecutionPhase::RenderBatch")
           && Contains(systems_cpp, "ExecutionPhase::RenderDrawSubmit"), "SMC-7 build/render phases");
        Check(Contains(defaults, "SplineMeshRenderPipeline::kName")
           && Contains(defaults, "SplineMeshBuildSystem")
           && Contains(defaults, "SplineMeshRenderSystem"), "SMC-7 registered in default ECS systems");
        Check(Contains(inline_h, "length_segments"), "SMC-8 InlineGeometry Tube axial segment parameter");
        Check(Contains(pipeline_h, "Ribbon2D") && Contains(pipeline_cpp, "SplineSourceShape::Ribbon2D")
           && Contains(pipeline_cpp, "PublishRibbon2D") && Contains(pipeline_cpp, "BuildSplineRibbon2DSections")
           && Contains(component_h, "enum class SplineBakeMode")
           && Contains(component_h, "Ribbon2D")
           && Contains(component_h, "ComponentRow")
           && !Contains(component_h, "SplineMeshRenderPipeline")
           && !Contains(component_h, "InlineGeometry"),
              "SMC-9 Ribbon2D source, PublishRibbon2D helper and formal component definition");
        Check(Contains(instanced_component_h, "InstancedSplineMeshComponent")
           && Contains(instanced_component_h, "ComponentType::InstancedSplineMesh"),
              "SMC-9 formal instanced spline component registered");
        (void)instanced_component_h;
        Check(Contains(collision_cpp, "GetLocalSideRange")
           && Contains(collision_cpp, "GetSourceBounds")
           && Contains(collision_cpp, "source_bounds_min")
           && Contains(collision_cpp, "source_bounds_max")
           && Contains(collision_cpp, "width_factor")
           && Contains(collision_cpp, "lateral_scale")
           && !Contains(collision_cpp, "case SplineSourceShape::"),
              "SMC-10 collision hulls derive all source extents from GeometryData bounds and section width");
        Check(Contains(curve_h, "BuildSplineRibbon2DSections")
           && Contains(curve_h, "start_width") && Contains(curve_h, "end_width")
           && Contains(curve_cpp, "ValidateCurve") && Contains(curve_cpp, "Cross(start.tangent, up)")
           && Contains(curve_cpp, "section.start_width = a.width"),
              "SMC-11 CMMath builds 2D ribbon sections with lateral/up frame and width propagation");
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestSplineMeshContract"));
    TestSourceContracts();
    if (failed)
    {
        GLogError(u8"[TestSplineMeshContract] FAIL %d/%d", failed, checks);
        return 1;
    }
    GLogInfo(u8"[TestSplineMeshContract] PASS %d checks", checks);
    return 0;
}
