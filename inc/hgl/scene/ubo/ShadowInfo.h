#pragma once

#include<hgl/scene/SceneIncludes.h>

#include <hgl/render/contracts/BufferAnnotation.h>
#include <hgl/math/Vector.h>
#include <hgl/math/Matrix.h>
#include <cstddef>

namespace hgl::scene
{
    using namespace math;

    constexpr uint32_t kMaxShadowCascades = 4;

    /**
     * 单个 CSM 级联的数据契约。
     *
     * shadow_vp / shadow_params / shadow_map_size / inv_shadow_map_size /
     * shadow_tex 与现有单级阴影字段保持相同含义。
     *
     * shadow_params.w = normal-offset 强度（世界单位米，0 = 关闭）。
     * 该字段原本保留未用，现在承载法线偏移强度，std140 布局不变。
     *
     * cascade_params:
     *   x = split near，y = split far，
     *   z = 静态链末级(max_distance)淡出带宽 / 动态层(级联 0)边界淡出带宽（占本级深度区间的比例），
     *   w = 相邻级联交界带宽度（世界单位米，0 = 硬切换）。
     *       shader 侧选级**只**看 x/y：被屏蔽的级联在它自己的区间里返回受光，
     *       不允许下沉到更远的级联（见 ShaderLibrary/module/provider/shadow/shadow_pcf.glsl::EvalCascadeChain）。
     * cache_origin:
     *   x/y = 光空间中已 snap 的缓存原点，z/w = 每个 texel 对应的光空间尺寸
     *         （z = 每个纹素的世界尺寸，normal-offset 若要做"纹素相对"变体可用）
     * cache_offset:
     *   x/y = 物理贴图中的环形偏移（texel），z/w = 保留
     * cache_valid_rect:
     *   x/y = 当前有效区域左上角（texel），z/w = 有效区域尺寸（texel）
     */
    struct HGL_GPU_STRUCT ShadowCascadeInfo
    {
        Matrix4f shadow_vp              = Matrix4f(1.0f);
        Vector4f shadow_params          = Vector4f(0.002f, 1.5f, 0.12f, 0.0f);
        Vector2f shadow_map_size        = Vector2f(1024.0f, 1024.0f);
        Vector2f inv_shadow_map_size    = Vector2f(1.0f / 1024.0f, 1.0f / 1024.0f);
        Vector4u shadow_tex             = Vector4u(0);

        Vector4f cascade_params         = Vector4f(0.0f);
        Vector4f cache_origin           = Vector4f(0.0f);
        Vector4u cache_offset           = Vector4u(0);
        Vector4u cache_valid_rect       = Vector4u(0);

        /// Card-proxy owner-aware layers (bindless handles; all zero = legacy
        /// single-layer path). \n card_depth_tex: x=layer1 depth, y=layer2 depth,
        /// z=layer1 bindless layer, w=layer2 bindless layer. \n card_owner_tex:
        /// x=layer1 packed owner, y=layer2 packed owner.
        Vector4u card_depth_tex         = Vector4u(0);
        Vector4u card_owner_tex         = Vector4u(0);
    };

    static_assert(sizeof(ShadowCascadeInfo) == 208, "ShadowCascadeInfo size must be 208 bytes for std140 ABI");
    static_assert(offsetof(ShadowCascadeInfo, shadow_vp) == 0
               && offsetof(ShadowCascadeInfo, shadow_params) == 64
               && offsetof(ShadowCascadeInfo, shadow_map_size) == 80
               && offsetof(ShadowCascadeInfo, inv_shadow_map_size) == 88
               && offsetof(ShadowCascadeInfo, shadow_tex) == 96
               && offsetof(ShadowCascadeInfo, cascade_params) == 112
               && offsetof(ShadowCascadeInfo, cache_origin) == 128
               && offsetof(ShadowCascadeInfo, cache_offset) == 144
               && offsetof(ShadowCascadeInfo, cache_valid_rect) == 160
               && offsetof(ShadowCascadeInfo, card_depth_tex) == 176
               && offsetof(ShadowCascadeInfo, card_owner_tex) == 192,
                  "ShadowCascadeInfo offsets must match the std140 shader ABI");

    /**
     * CPU 侧的滚动缓存状态。
     *
     * 该结构不直接上传 GPU，负责保存每级级联的滚动基准和失效信息。
     * valid 为 0 时必须整级联重建；scene_revision 变化可用于静态场景
     * 变更后的缓存失效。
     */
    struct HGL_CPU_ONLY ShadowCascadeCacheState
    {
        Vector2f snapped_origin     = Vector2f(0.0f);
        Vector2f texel_world_size   = Vector2f(0.0f);
        Vector4u scroll_offset      = Vector4u(0);
        Vector4u valid_rect         = Vector4u(0);
        uint32_t scene_revision     = 0;
        uint32_t generation         = 0;
        uint32_t valid              = 0;
    };

    /**
     * 阴影参数结构（BDA：地址经**世界表** `world_addresses.addr_shadow` 按帧槽下发，无绑定无集）
     *
     * 对齐标准 std140 布局：
     *   - shadow_vp: 光照空间 View-Projection 矩阵（world -> light clip）
     *   - shadow_params: x = bias (0.002), y = pcf_radius (1.5), z = darkness (0.12),
     *                    w = normal-offset 强度（世界单位米，0 = 关闭）
     *   - shadow_map_size: 贴图尺寸 (如 1024, 1024)
     *   - inv_shadow_map_size: 贴图像素大小 (如 1/1024, 1/1024)
     *   - shadow_tex: x = bindless 纹理句柄 (1-based, 0=未绑定), y = 贴图 array layer, z/w = 保留
     *   - csm_params: x = 当前级联数量，y = CSM flags，z/w = 保留
     *   - cascades: 固定数量的 CSM 级联数据
     */
    struct HGL_UBO_BDA ShadowInfo
    {
        Matrix4f shadow_vp              = Matrix4f(1.0f);
        Vector4f shadow_params          = Vector4f(0.002f, 1.5f, 0.12f, 0.0f);
        Vector2f shadow_map_size        = Vector2f(1024.0f, 1024.0f);
        Vector2f inv_shadow_map_size    = Vector2f(1.0f / 1024.0f, 1.0f / 1024.0f);
        Vector4u shadow_tex             = Vector4u(0);

        Vector4u csm_params             = Vector4u(0);
        ShadowCascadeInfo cascades[kMaxShadowCascades];
    };

    static_assert(sizeof(ShadowInfo) == 960, "ShadowInfo size must be 960 bytes for std140 ABI");
    static_assert(offsetof(ShadowInfo, shadow_tex) == 96
               && offsetof(ShadowInfo, csm_params) == 112
               && offsetof(ShadowInfo, cascades) == 128
               && sizeof(ShadowInfo::cascades) == kMaxShadowCascades * 208u,
                  "ShadowInfo offsets must match the std140 shader ABI");
}
