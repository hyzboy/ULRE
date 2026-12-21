// MorphTargetExample —— Morph Target 运行时验证示例（headless，有限帧采样）
// 用法: MorphTargetExample [geometry] [anim]
//   无参默认: res/model/AnimatedMorphCube.ModelAsset/{AnimatedMorphCube.geometry,AnimatedMorphCube.Square.anim}
//   仅传 geometry 时使用默认权重，不驱动动画
// 从 .geometry 读取 morph_meta/morph_target_*，从 .anim 采样 weights 轨道并混合增量，
// 验证不同时刻形变结果不同。
#include "../Shared/AssetProbe.h"

#include <hgl/scene/mesh/SkeletalAsset.h>
#include <hgl/log/Logger.h>
#include <cmath>

using namespace hgl;
using namespace hgl::scene::skeletal;
using namespace asset_example;

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OSString(OS_TEXT("MorphTargetExample")));
    const char *geometryArg = "res/model/AnimatedMorphCube.ModelAsset/AnimatedMorphCube.geometry";
    const char *animArg = "res/model/AnimatedMorphCube.ModelAsset/AnimatedMorphCube.Square.anim";
    bool useAnim = true;
    if (argc == 2)
    {
        geometryArg = argv[1];
        useAnim = false;
    }
    else if (argc >= 3)
    {
        geometryArg = argv[1];
        animArg = argv[2];
    }
    OSString geometryPath;
    ResolveAssetPath(geometryArg, geometryPath);
    AnsiString err;
    MorphAsset morph;
    if (!LoadMorphAsset(geometryPath, morph, &err))
    {
        GLogError(u8"load morph asset failed: %s", err.c_str());
        return 1;
    }
    ValueArray<float> base;
    base.Resize(static_cast<int>(morph.vertex_count * 3u));
    for (int i = 0; i < base.GetCount(); ++i) base[i] = 0.0f;

    ValueArray<float> weights;
    ValueArray<float> outA, outB;
    if (useAnim)
    {
        OSString animPath;
        ResolveAssetPath(animArg, animPath);
        AnimClipAsset clip;
        if (!LoadAnimClipAsset(animPath, clip, &err))
        {
            GLogError(u8"load morph anim failed: %s", err.c_str());
            return 1;
        }
        if (!SampleMorphWeights(clip, 0.0f, weights))
        {
            GLogError(u8"no morph weights channel in animation");
            return 1;
        }
        ApplyMorphDeltas(morph, base, weights, 1.0f, outA);
        SampleMorphWeights(clip, 0.5f, weights);
        ApplyMorphDeltas(morph, base, weights, 1.0f, outB);
        float maxDelta = 0.0f;
        for (int i = 0; i < outA.GetCount() && i < outB.GetCount(); ++i)
        {
            const float d = std::fabs(outA[i] - outB[i]);
            if (d > maxDelta) maxDelta = d;
        }
        GLogInfo(u8"morph: targets=%d verts=%u weights=%d maxDelta=%.6f",
                 morph.metas.GetCount(), morph.vertex_count, weights.GetCount(), maxDelta);
        if (!(maxDelta > 1e-5f))
        {
            GLogError(u8"morph weights did not change blend result");
            return 1;
        }
        return 0;
    }
    weights.Resize(morph.metas.GetCount());
    for (int i = 0; i < weights.GetCount(); ++i)
        weights[i] = morph.metas[i].default_weight;
    ApplyMorphDeltas(morph, base, weights, 1.0f, outA);
    float maxAbs = 0.0f;
    for (int i = 0; i < outA.GetCount(); ++i)
    {
        const float d = std::fabs(outA[i]);
        if (d > maxAbs) maxAbs = d;
    }
    GLogInfo(u8"morph: targets=%d verts=%u defaultWeightMaxDelta=%.6f",
             morph.metas.GetCount(), morph.vertex_count, maxAbs);
    return morph.metas.GetCount() > 0 ? 0 : 1;
}

