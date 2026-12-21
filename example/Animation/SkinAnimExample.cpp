// SkinAnimExample —— 骨骼蒙皮/动画运行时验证示例（headless，有限帧采样）
// 用法: SkinAnimExample [geometry] [skeleton] [anim]（无参默认使用 res/model/CesiumMan.ModelAsset/）
// 加载 .geometry(skin_* + POSITION)、.skeleton、.anim，采样两个时刻并做 CPU 蒙皮，
// 验证骨骼动画确实驱动顶点位置变化。
#include "../Shared/AssetProbe.h"

#include <hgl/scene/mesh/SkeletalAsset.h>
#include <hgl/log/Logger.h>
#include <cmath>

using namespace hgl;
using namespace hgl::scene::skeletal;
using namespace asset_example;

int main(int argc, char **argv)
{
    hgl::logger::InitLogger(OSString(OS_TEXT("SkinAnimExample")));
    const char *geometryArg = "res/model/CesiumMan.ModelAsset/CesiumMan.geometry";
    const char *skeletonArg = "res/model/CesiumMan.ModelAsset/CesiumMan.Armature.skeleton";
    const char *animArg = "res/model/CesiumMan.ModelAsset/CesiumMan.anim0.anim";
    if (argc >= 4)
    {
        geometryArg = argv[1];
        skeletonArg = argv[2];
        animArg = argv[3];
    }
    else if (argc != 1)
    {
        GLogError(u8"usage: SkinAnimExample [geometry skeleton anim]");
        return 1;
    }
    OSString geometryPath, skeletonPath, animPath;
    ResolveAssetPath(geometryArg, geometryPath);
    ResolveAssetPath(skeletonArg, skeletonPath);
    ResolveAssetPath(animArg, animPath);

    AnsiString err;
    SkeletonAsset skeleton;
    if (!LoadSkeletonAsset(skeletonPath, skeleton, &err))
    {
        GLogError(u8"load skeleton failed: %s", err.c_str());
        return 1;
    }
    AnimClipAsset clip;
    if (!LoadAnimClipAsset(animPath, clip, &err))
    {
        GLogError(u8"load anim failed: %s", err.c_str());
        return 1;
    }
    SkinGeometry geometry;
    if (!LoadSkinGeometry(geometryPath, geometry, &err))
    {
        GLogError(u8"load skin geometry failed: %s", err.c_str());
        return 1;
    }

    SkeletalAnimator animator;
    animator.Initialize(skeleton);
    animator.BindClip(&clip);

    ValueArray<float> poseA, poseB;
    ValueArray<float> matsA, matsB;
    animator.Sample(0.0f);
    animator.BuildJointMatrices(matsA);
    animator.SkinPositions(geometry, poseA);

    const float sampleTime = 0.5f;
    animator.Sample(sampleTime);
    animator.BuildJointMatrices(matsB);
    animator.SkinPositions(geometry, poseB);

    float maxVertexDelta = 0.0f;
    for (int i = 0; i < poseA.GetCount() && i < poseB.GetCount(); ++i)
    {
        const float d = std::fabs(poseA[i] - poseB[i]);
        if (d > maxVertexDelta) maxVertexDelta = d;
    }
    float maxMatDelta = 0.0f;
    for (int i = 0; i < matsA.GetCount() && i < matsB.GetCount(); ++i)
    {
        const float d = std::fabs(matsA[i] - matsB[i]);
        if (d > maxMatDelta) maxMatDelta = d;
    }
    GLogInfo(u8"skin anim: joints=%d channels=%d verts=%u maxVertexDelta=%.6f maxMatDelta=%.6f",
             skeleton.JointCount(), clip.ChannelCount(), geometry.vertex_count, maxVertexDelta, maxMatDelta);
    if (!(maxVertexDelta > 1e-4f) && !(maxMatDelta > 1e-4f))
    {
        GLogError(u8"animation did not change skinned pose");
        return 1;
    }
    return 0;
}



