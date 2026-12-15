#include "AssetProbe.h"
#include <hgl/log/Logger.h>

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(hgl::OSString(OS_TEXT("MorphTargetExample")));
    if (argc < 2) { GLogError(u8"usage: MorphTargetExample <model.geometry> [model.anim]"); return 1; }
    const char *geo_tokens[] = { "morph_meta", "morph_target_0_positions" };
    bool ok = asset_example::FileContainsAll(argv[1], geo_tokens, 2);
    if (argc >= 3 && ok)
    {
        const char *anim_tokens[] = { "AnimationHeader", "channel_0_values" };
        ok = asset_example::FileContainsAll(argv[2], anim_tokens, 2);
    }
    return ok ? 0 : 1;
}
