#include <hgl/ecs/support/impostor/ImpostorComponentSystem.h>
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

    bool Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"ImpostorObservationContract FAIL: %s", what);
        }
        return ok;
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
}

int main()
{
    logger::InitLogger(OS_TEXT("TestImpostorObservationContract"));
    GLogInfo(u8"=== sc-idiag: value-only Impostor observation contract ===");

    AnsiString system_h, showcase_cpp, load_test_cpp;
    Check(ReadSource(OS_TEXT("inc/hgl/ecs/support/impostor/ImpostorComponentSystem.h"), system_h),
          "ImpostorComponentSystem header readable");
    Check(ReadSource(OS_TEXT("example/Impostor/ImpostorShowcase.cpp"), showcase_cpp),
          "ImpostorShowcase source readable");
    Check(ReadSource(OS_TEXT("src/ecs/tests/TestImpostorAssetLoadGPU.cpp"), load_test_cpp),
          "Impostor asset-load test source readable");

    Check(Contains(system_h, "struct ImpostorObservation")
          && Contains(system_h, "QueryObservation(EntityID entity) const")
          && Contains(system_h, "asset_group_id")
          && Contains(system_h, "batch_group_id")
          && Contains(system_h, "selected_layer")
          && Contains(system_h, "blend_layers")
          && Contains(system_h, "ready_view_count")
          && !Contains(system_h, "GetBatch(const EntityID")
          && !Contains(system_h, "GetSnapshot(const EntityID")
          && !Contains(system_h, "GetComponentInstanceState"),
          "system exposes value observation without mutable batch/snapshot getters");

    ImpostorObservation unbound{};
    Check(!unbound.mounted && !unbound.bound && !unbound.ready
          && unbound.asset_group_id == 0u && unbound.batch_group_id == 0u
          && unbound.blend_count == 0u && unbound.snapshot_id == 0u,
          "default observation is value-only, unbound and opaque");

    Check(Contains(showcase_cpp, "QueryObservation(")
          && !Contains(showcase_cpp, "->GetBatch(")
          && !Contains(showcase_cpp, "->GetSnapshot(")
          && !Contains(showcase_cpp, "->GetComponentInstanceState(")
          && Contains(showcase_cpp, "ExportImpostorCapture(capture, options, result)")
          && Contains(showcase_cpp, "selected_view_ready")
          && Contains(showcase_cpp, "blend_views_ready"),
          "showcase selfcheck/export consume value observations and capture-only export");

    Check(Contains(load_test_cpp, "QueryObservation(")
          && !Contains(load_test_cpp, "->GetBatch(")
          && !Contains(load_test_cpp, "->GetComponentInstanceState(")
          && Contains(load_test_cpp, "asset_group_id")
          && Contains(load_test_cpp, "batch_group_id"),
          "asset-load GPU acceptance validates shared/split groups via values");

    if (failed == 0)
    {
        GLogInfo(u8"=== TestImpostorObservationContract: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestImpostorObservationContract: %d checks, %d failed ===", checks, failed);
    return 1;
}
