#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/render/WorldDomainQuery.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/components/InstanceBatchComponent.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <cstring>

using namespace hgl;
using namespace hgl::ecs;

namespace
{
    int checks = 0;
    int failed = 0;

    void Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"ExampleObservationContract FAIL: %s", what);
        }
    }

    bool ReadSource(const OSString &path, AnsiString &out)
    {
        out.Clear();
        io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        char chunk[4096];
        int64 got = 0;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out.Strcat(chunk, static_cast<int>(got));
        return !out.IsEmpty();
    }

    bool Contains(const AnsiString &text, const char *needle)
    {
        return std::strstr(text.c_str(), needle) != nullptr;
    }

    int CountOccurrences(const AnsiString &text, const char *needle)
    {
        const int needle_len = static_cast<int>(std::strlen(needle));
        if (needle_len <= 0)
            return 0;

        int count = 0;
        const char *cursor = text.c_str();
        while ((cursor = std::strstr(cursor, needle)) != nullptr)
        {
            ++count;
            cursor += needle_len;
        }
        return count;
    }

    bool ExtractFunctionBody(const AnsiString &source, const char *signature, AnsiString &out)
    {
        const char *signature_pos = std::strstr(source.c_str(), signature);
        if (!signature_pos)
            return false;
        const char *open = std::strchr(signature_pos, '{');
        if (!open)
            return false;

        int depth = 0;
        for (const char *cursor = open; *cursor; ++cursor)
        {
            if (*cursor == '{')
                ++depth;
            else if (*cursor == '}')
            {
                --depth;
                if (depth == 0)
                {
                    out.Strcat(open, static_cast<int>(cursor - open + 1));
                    return true;
                }
            }
        }
        return false;
    }

    bool ReadRequired(const OSString &path, AnsiString &source)
    {
        const bool readable = ReadSource(path, source);
        Check(readable, "example source readable");
        return readable;
    }

    void CheckFunctionScopedCalls(const OSString &path,
                                  const char *call_token,
                                  const char *allowed_function_a,
                                  const char *allowed_function_b = nullptr)
    {
        AnsiString source;
        if (!ReadRequired(path, source))
            return;

        const int total = CountOccurrences(source, call_token);
        AnsiString body_a;
        AnsiString body_b;
        int allowed = 0;
        if (ExtractFunctionBody(source, allowed_function_a, body_a))
            allowed += CountOccurrences(body_a, call_token);
        if (allowed_function_b && ExtractFunctionBody(source, allowed_function_b, body_b))
            allowed += CountOccurrences(body_b, call_token);

        Check(total > 0 && total == allowed,
              "concrete pipeline calls are confined to whitelisted read-only functions");
    }

    void CheckExample(const OSString &path,
                      const char *required_a,
                      const char *required_b,
                      const char *forbidden)
    {
        AnsiString source;
        const bool readable = ReadSource(path, source);
        Check(readable, "example source readable");
        if (!readable)
            return;
        Check(Contains(source, required_a)
              && (!required_b || Contains(source, required_b))
              && !Contains(source, forbidden),
              "example uses world observation and no concrete pipeline");
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestExampleObservationContract"));
    GLogInfo(u8"=== sc-read: ordinary example observation contract ===");

    CheckExample(OS_TEXT("example/Billboard/BillboardShowcase.cpp"),
                 "QueryDomainCapabilities(ComponentType::InstanceBatch)",
                 nullptr, "InstanceRenderPipeline");
    CheckExample(OS_TEXT("example/Billboard/BillboardSpiralShowcase.cpp"),
                 "QueryDomainCapabilities(ComponentType::InstanceBatch)",
                 nullptr, "InstanceRenderPipeline");
    CheckExample(OS_TEXT("example/Instancing/GPUInstanceBatch.cpp"),
                 "QueryDomainCapabilities(ComponentType::InstanceBatch)",
                 nullptr, "InstanceRenderPipeline");
    CheckExample(OS_TEXT("example/Instancing/GPUInstanceTextureArray.cpp"),
                 "QueryDomainCapabilities(ComponentType::InstanceBatch)",
                 nullptr, "InstanceRenderPipeline");
    CheckExample(OS_TEXT("example/Particles/GPUInstanceStaticParticles.cpp"),
                 "QueryDomainCapabilities(ComponentType::InstanceBatch)",
                 nullptr, "InstanceRenderPipeline");
    CheckExample(OS_TEXT("example/Offscreen/MultiviewSharedWorld.cpp"),
                 "QueryDomainCapabilities(ComponentType::InstanceBatch)",
                 nullptr, "InstanceRenderPipeline");
    CheckExample(OS_TEXT("example/Particles/GPUInstanceDynamicParticles.cpp"),
                 "QueryDomainCapabilities(ComponentType::ParticleEmitter)",
                 "QueryParticleRenderStats(", "ParticleRenderPipeline");
    CheckExample(OS_TEXT("example/Text/TextLiveEditShowcase.cpp"),
                 "QueryDomainCapabilities(ComponentType::Text)",
                 "QueryTextResourceStats(", "TextRenderPipeline");
    CheckExample(OS_TEXT("example/Geometry/LineRender.cpp"),
                 "LinesComponent", nullptr, "LineRenderPipeline");
    CheckExample(OS_TEXT("example/Geometry/SimpleLineRender.cpp"),
                 "SimpleLinesComponent", nullptr, "SimpleLineRenderPipeline");
    CheckExample(OS_TEXT("example/Geometry/DynamicMeshShowcase.cpp"),
                 "AddComponent<DynamicMeshComponent>", "dynamic_mesh->Set(",
                 "DynamicMeshRenderPipeline");

    {
        AnsiString source;
        if (ReadRequired(OS_TEXT("example/Geometry/SplineMeshShowcase.cpp"), source))
        {
            Check(Contains(source, "AddComponent<SplineMeshComponent>")
                  && !Contains(source, "DynamicMeshRenderPipeline")
                  && !Contains(source, "CreateMesh("),
                  "spline showcase uses formal components without legacy manual writes");
        }
        CheckFunctionScopedCalls(OS_TEXT("example/Geometry/SplineMeshShowcase.cpp"),
                                 "pipeline->", "void UpdateHud(", "void OnTick(");
        CheckFunctionScopedCalls(OS_TEXT("example/Geometry/SplineMeshShowcase.cpp"),
                                 "PipelineRegistry().Get(", "bool OnInit(");
    }

    {
        AnsiString source;
        if (ReadRequired(OS_TEXT("example/Geometry/SplineCurveEditor.cpp"), source))
        {
            Check(Contains(source, "AddComponent<SplineMeshComponent>")
                  && Contains(source, "AddComponent<DynamicMeshComponent>")
                  && !Contains(source, "CreateMesh(")
                  && !Contains(source, "->Publish("),
                  "curve editor uses formal spline/dynamic components without manual writes");
        }
        CheckFunctionScopedCalls(OS_TEXT("example/Geometry/SplineCurveEditor.cpp"),
                                 "spline_pipeline->", "bool GetRoadMeshStats(");
        CheckFunctionScopedCalls(OS_TEXT("example/Geometry/SplineCurveEditor.cpp"),
                                 "PipelineRegistry().Get(", "bool OnInit(");
    }

    {
        AnsiString source;
        if (ReadRequired(OS_TEXT("example/Impostor/ImpostorShowcase.cpp"), source))
        {
            Check(Contains(source, "QueryObservation(")
                  && !Contains(source, "pipeline_->"),
                  "impostor showcase uses value observation without pipeline method calls");
        }
        CheckFunctionScopedCalls(OS_TEXT("example/Impostor/ImpostorShowcase.cpp"),
                                 "dynamic_cast<InstanceRenderPipeline *>", "bool OnInit(");
    }

    {
        AnsiString source;
        if (ReadRequired(OS_TEXT("example/Shadow/InstanceShadowShowcase.cpp"), source))
        {
            Check(Contains(source, "AddComponent<InstanceBatchComponent>")
                  && !Contains(source, "pipeline->"),
                  "instance shadow showcase uses instance batches without pipeline method calls");
        }
        CheckFunctionScopedCalls(OS_TEXT("example/Shadow/InstanceShadowShowcase.cpp"),
                                 "dynamic_cast<InstanceRenderPipeline *>", "bool InitSystems(");
    }

    {
        AnsiString source;
        if (ReadRequired(OS_TEXT("example/Shadow/CardShadowSelfExclusion.cpp"), source))
        {
            Check(Contains(source, "AddComponent<InstanceBatchComponent>")
                  && Contains(source, "SetCardShadowProxy(")
                  && !Contains(source, "pipeline->"),
                  "card shadow showcase uses instance batches without pipeline method calls");
        }
        CheckFunctionScopedCalls(OS_TEXT("example/Shadow/CardShadowSelfExclusion.cpp"),
                                 "dynamic_cast<InstanceRenderPipeline *>", "bool InitScene(");
    }

    ECSContext world("ExampleObservationQuery");
    const DomainCapabilities inst = world.QueryDomainCapabilities(ComponentType::InstanceBatch);
    Check(inst.supported && inst.type_registered && inst.world_scoped
          && inst.group == SystemGroupID::None
          && !inst.pipeline_registered && !inst.systems_present
          && inst.required_system_count == 2u
          && inst.assembly == DomainAssemblyState::NotAssembled,
          "InstanceBatch capability reports supported but unassembled");

    const DomainCapabilities particle = world.QueryDomainCapabilities(ComponentType::ParticleEmitter);
    Check(particle.supported && particle.group == SystemGroupID::Particle
          && particle.required_system_count == 2u
          && particle.assembly == DomainAssemblyState::NotAssembled,
          "ParticleEmitter capability reports supported group and systems");

    const DomainCapabilities text = world.QueryDomainCapabilities(ComponentType::Text);
    Check(text.supported && text.group == SystemGroupID::Text
          && text.required_system_count == 5u
          && text.assembly == DomainAssemblyState::NotAssembled,
          "Text capability reports supported group and systems");

    const DomainCapabilities lines = world.QueryDomainCapabilities(ComponentType::Lines);
    const DomainCapabilities simple = world.QueryDomainCapabilities(ComponentType::SimpleLines);
    Check(lines.supported && lines.group == SystemGroupID::Line
          && lines.required_system_count == 3u
          && simple.supported && simple.group == SystemGroupID::Line
          && simple.required_system_count == 3u
          && lines.assembly == DomainAssemblyState::NotAssembled
          && simple.assembly == DomainAssemblyState::NotAssembled,
          "Lines and SimpleLines capabilities stay in the Line group");

    ParticleRenderStats stats{};
    stats.published_emitters = 99u;
    stats.last_status = ParticleRenderStatus::SimulationFailed;
    Check(!world.QueryParticleRenderStats(stats)
          && stats.published_emitters == 0u
          && stats.last_status == ParticleRenderStatus::NoSource,
          "particle stats query returns false and clears values on empty world");

    TextRenderStats text_stats{};
    text_stats.published_generation = 77u;
    Check(!world.QueryTextResourceStats(FontAggregateHandle{}, ::hgl::mtl::RenderLayer::UI2D, text_stats)
          && text_stats.published_generation == 0u,
          "text stats query returns false and clears values on empty world");

    Entity *entity = world.CreateEntity("ObservationOwner");
    Check(entity != nullptr, "observation entity created");
    if (entity)
    {
        InstanceBatchComponent *batch = entity->AddComponent<InstanceBatchComponent>();
        const DomainMountStatus mount =
            world.QueryDomainMount(entity->GetEntityID(), ComponentType::InstanceBatch);
        Check(batch != nullptr
              && mount.state == DomainMountState::NotAssembled
              && mount.reason == DomainQueryReason::UnsupportedComponentType,
              "non mount-observable domain does not read another component table");
    }

    if (failed == 0)
    {
        GLogInfo(u8"=== sc-read: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== sc-read: %d checks, %d failed ===", checks, failed);
    return 1;
}
