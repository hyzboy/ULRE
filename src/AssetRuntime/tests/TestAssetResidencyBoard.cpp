#include <hgl/scene/vulkan/assets/AssetResidencyBoard.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>

using namespace hgl;
using namespace hgl::scene;

namespace
{
    int failures = 0;

#define CHECK(expr)                                                                   \
    do                                                                                \
    {                                                                                 \
        if (!(expr))                                                                  \
        {                                                                             \
            GLogError(u8"residency check failed: %s (%s:%d)", #expr, __FILE__, __LINE__); \
            ++failures;                                                               \
        }                                                                             \
    } while (0)

    void TestSharingAndIsolation()
    {
        AssetResidencyBoard board;
        AssetResidencySlotId slot_a = 0, slot_b = 0, slot_texture = 0;
        AssetResidencySlotId other_device = 0, other_version = 0, other_variant = 0;

        const AssetResidencySubscriptionId w1 = board.Subscribe(
            1, AssetResidencyKind::Geometry, AnsiString("geo/chess.geometry"),
            AnsiString("high"), 7, &slot_a);
        const AssetResidencySubscriptionId w2 = board.Subscribe(
            1, AssetResidencyKind::Geometry, AnsiString("geo/chess.geometry"),
            AnsiString("high"), 7, &slot_b);
        const AssetResidencySubscriptionId w3 = board.Subscribe(
            1, AssetResidencyKind::Texture, AnsiString("geo/chess.geometry"),
            AnsiString("high"), 7, &slot_texture);
        const AssetResidencySubscriptionId d2 = board.Subscribe(
            2, AssetResidencyKind::Geometry, AnsiString("geo/chess.geometry"),
            AnsiString("high"), 7, &other_device);
        const AssetResidencySubscriptionId v2 = board.Subscribe(
            1, AssetResidencyKind::Geometry, AnsiString("geo/chess.geometry"),
            AnsiString("high"), 8, &other_version);
        const AssetResidencySubscriptionId var2 = board.Subscribe(
            1, AssetResidencyKind::Geometry, AnsiString("geo/chess.geometry"),
            AnsiString("low"), 7, &other_variant);

        CHECK(w1 != 0 && w2 != 0 && slot_a == slot_b);
        CHECK(slot_texture != slot_a && other_device != slot_a);
        CHECK(other_version != slot_a && other_variant != slot_a);
        CHECK(board.GetSlotCount() == 5 && board.GetSubscriptionCount() == 6);

        AssetResidencySnapshot snapshot;
        CHECK(board.GetSlot(slot_a, snapshot));
        CHECK(snapshot.consumers == 2 && snapshot.state == AssetResidencyState::Ready);

        uint64 generation = 0;
        CHECK(board.BeginUpload(slot_a, &generation) && generation == 1);
        CHECK(!board.BeginUpload(slot_a, &generation));
        CHECK(board.CompleteUpload(slot_a, generation, true));
        CHECK(board.GetSlot(slot_a, snapshot));
        CHECK(snapshot.state == AssetResidencyState::Resident && snapshot.upload_generation == 1);
        CHECK(!board.CompleteUpload(slot_a, generation, true));

        ResourceResidencyDesc desc;
        CHECK(board.GetResidency(slot_a, desc));
        CHECK(desc.cpu == CpuResidency::Resident && desc.gpu == GpuResidency::Resident);
        CHECK(desc.gpu_payload_version == 7);

        CHECK(board.Cancel(w1));
        CHECK(board.GetSlot(slot_a, snapshot));
        CHECK(snapshot.consumers == 1 && snapshot.state == AssetResidencyState::Resident);
        CHECK(!board.Cancel(w1));

        CHECK(board.Cancel(w2));
        CHECK(board.GetSlot(slot_a, snapshot) == false);
        CHECK(board.GetSlot(other_device, snapshot) && snapshot.consumers == 1);
        CHECK(board.GetSubscriptionSlot(d2, other_device));
        CHECK(board.GetSlot(other_version, snapshot) && snapshot.content_version == 8);
        CHECK(board.GetSlot(other_variant, snapshot) && snapshot.variant == AnsiString("low"));
        CHECK(board.Cancel(w3) && board.Cancel(d2) && board.Cancel(v2) && board.Cancel(var2));
        CHECK(board.GetSlotCount() == 0 && board.GetSubscriptionCount() == 0);
    }

    void TestCancelBeforeSubmit()
    {
        AssetResidencyBoard board;
        AssetResidencySlotId slot = 0;
        const AssetResidencySubscriptionId sub = board.Subscribe(
            1, AssetResidencyKind::Material, AnsiString("mat/oak.material"),
            AnsiString("default"), 3, &slot);
        CHECK(sub != 0);
        CHECK(board.Cancel(sub));
        CHECK(board.GetSlotCount() == 0 && board.GetSubscriptionCount() == 0);
        CHECK(!board.BeginUpload(slot));
    }

    void TestCancelAfterSubmitRequiresCompletion()
    {
        AssetResidencyBoard board;
        AssetResidencySlotId slot = 0;
        const AssetResidencySubscriptionId sub = board.Subscribe(
            1, AssetResidencyKind::Texture, AnsiString("tex/chess.Tex2D"),
            AnsiString("srgb"), 4, &slot);
        CHECK(sub != 0);

        uint64 generation = 0;
        CHECK(board.BeginUpload(slot, &generation));
        CHECK(board.Cancel(sub));
        AssetResidencySnapshot snapshot;
        CHECK(board.GetSlot(slot, snapshot));
        CHECK(snapshot.state == AssetResidencyState::Uploading && snapshot.cancel_requested);
        CHECK(board.GetSlotCount() == 1 && board.GetRetiringCount() == 0);
        CHECK(!board.CompleteUpload(slot, generation + 1, true));
        CHECK(board.CompleteUpload(slot, generation, true));
        CHECK(board.GetRetiringCount() == 1);

        CHECK(board.GetSlot(slot, snapshot));
        CHECK(snapshot.state == AssetResidencyState::Retiring && snapshot.consumers == 0);
        CHECK(!board.ConfirmRetirement(slot, 0));
        CHECK(board.GetSlotCount() == 1);
        CHECK(board.ConfirmRetirement(slot, 1));
        CHECK(board.GetSlotCount() == 0 && board.GetRetiringCount() == 0);

        AssetResidencySlotId replacement = 0;
        CHECK(board.Subscribe(1, AssetResidencyKind::Texture, AnsiString("tex/chess.Tex2D"),
                              AnsiString("srgb"), 4, &replacement) != 0);
        CHECK(replacement > slot);
    }
}

int main()
{
    hgl::logger::InitLogger(OS_TEXT("TestAssetResidencyBoard"));

    TestSharingAndIsolation();
    TestCancelBeforeSubmit();
    TestCancelAfterSubmitRequiresCompletion();

    if (failures != 0)
        return 1;

    GLogInfo(u8"Asset residency board: PASS");
    return 0;
}
