#include<hgl/scene/render/InstanceBatch.h>
#include<hgl/scene/ssbo/InstanceTransform.h>
#include<hgl/log/Log.h>
#include<hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::scene;

static int g_fail = 0;

#define CHECK(cond)                                                               \
    do {                                                                          \
        if (!(cond)) {                                                            \
            GLogError(u8"判据失败：%s（%s:%d）", #cond, __FILE__, __LINE__);      \
            ++g_fail;                                                             \
        }                                                                         \
    } while (0)

static void TestABI()
{
    using namespace hgl::scene::ssbo;

    CHECK(sizeof(InstanceTransformRow) == 64u);
    CHECK(alignof(InstanceTransformRow) == 16u);
    CHECK(offsetof(InstanceTransformRow, position) == 0u);
    CHECK(offsetof(InstanceTransformRow, rotation) == 16u);
    CHECK(offsetof(InstanceTransformRow, scale) == 32u);
    CHECK(offsetof(InstanceTransformRow, pixel_size) == 48u);
    CHECK(offsetof(InstanceTransformRow, texture_layer) == 56u);
    CHECK(offsetof(InstanceTransformRow, flags) == 60u);

    const InstanceTransformRow row;
    CHECK(row.position[0] == 0.0f && row.position[1] == 0.0f && row.position[2] == 0.0f);
    CHECK(row.rotation[0] == 0.0f && row.rotation[1] == 0.0f &&
          row.rotation[2] == 0.0f && row.rotation[3] == 1.0f);
    CHECK(row.scale[0] == 1.0f && row.scale[1] == 1.0f && row.scale[2] == 1.0f);
    CHECK(row.pixel_size[0] == 32.0f && row.pixel_size[1] == 32.0f);
    CHECK(row.texture_layer == 0u && row.flags == 0u);
}

static void TestBatchModeContract()
{
    using namespace hgl::scene::ssbo;

    InstanceTransformBatchConfig cfg;

    // World + World and the two independent features are all supported.
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);

    cfg.orientation = InstanceOrientationMode::FaceCameraLocalY;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);

    cfg = InstanceTransformBatchConfig{};
    cfg.size = InstanceSizeMode::FixedPixelSize;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::Ok);

    // Combination is explicitly unsupported in the first phase.
    cfg.orientation = InstanceOrientationMode::FaceCameraLocalY;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::UnsupportedCombination);

    // Reference extent validation is independent of orientation.
    cfg.orientation = InstanceOrientationMode::World;
    cfg.reference_extent[0] = 0.0f;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::InvalidReferenceExtent);

    cfg.reference_extent[0] = 1.0f;
    cfg.reference_extent[1] = -1.0f;
    CHECK(ValidateInstanceTransformBatch(cfg) == InstanceTransformModeStatus::InvalidReferenceExtent);
}

static void TestStagingAndCapacity()
{
    using namespace hgl::scene::ssbo;

    InstanceBatch batch;
    InstanceTransformBatchConfig cfg;
    cfg.size = InstanceSizeMode::FixedPixelSize;

    CHECK(!batch.Configure(cfg, 0u));

    CHECK(batch.Configure(cfg, 2u));
    CHECK(batch.GetCapacity() == 2u);
    CHECK(batch.GetInstanceCount() == 0u);
    CHECK(batch.IsEmpty());
    CHECK(batch.NeedsGPUUpload());

    InstanceTransformRow row;
    row.position[0] = 1.0f;
    row.position[1] = 2.0f;
    row.position[2] = 3.0f;
    row.pixel_size[0] = 64.0f;
    row.pixel_size[1] = 32.0f;
    row.texture_layer = 3u;

    const uint32_t i0 = batch.AddInstance(row);
    CHECK(i0 == 0u);
    CHECK(batch.GetInstanceCount() == 1u);
    CHECK(batch.GetInstance(0)->position[0] == 1.0f);
    CHECK(batch.GetInstance(0)->texture_layer == 3u);

    row.pixel_size[0] = 0.0f; // Invalid in FixedPixelSize mode.
    CHECK(batch.AddInstance(row) == InstanceBatch::InvalidInstanceIndex);
    CHECK(batch.GetInstanceCount() == 1u);

    row.pixel_size[0] = 16.0f;
    row.flags = 1u; // Reserved flags must be zero.
    CHECK(batch.AddInstance(row) == InstanceBatch::InvalidInstanceIndex);

    row.flags = 0u;
    const uint32_t i1 = batch.AddInstance(row);
    CHECK(i1 == 1u);
    CHECK(batch.GetInstanceCount() == 2u);

    // Out of capacity.
    CHECK(batch.AddInstance(row) == InstanceBatch::InvalidInstanceIndex);
    CHECK(batch.GetInstanceCount() == 2u);

    const uint64_t rev0 = batch.GetDataRevision();
    CHECK(batch.SetInstance(1u, row));
    CHECK(batch.GetDataRevision() == rev0 + 1u);
    CHECK(!batch.SetInstance(9u, row));
    CHECK(batch.GetDataRevision() == rev0 + 1u);

    batch.Clear();
    CHECK(batch.GetInstanceCount() == 0u);
    CHECK(batch.GetCapacity() == 2u);
    CHECK(batch.NeedsGPUUpload());
}

int main(int argc, char **argv)
{
    (void)argc;
    (void)argv;

    logger::InitLogger(OS_TEXT("TestInstanceTransformContract"));

    TestABI();
    TestBatchModeContract();
    TestStagingAndCapacity();

    if (g_fail > 0)
    {
        GLogError(u8"=== TestInstanceTransformContract: %d 项判据失败 ===", g_fail);
        return 1;
    }

    GLogInfo(u8"=== TestInstanceTransformContract: 全部测试通过 ===");
    return 0;
}
