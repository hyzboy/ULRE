// @ulre begin
// @ulre name shadow_pcf
// @ulre kind Utility
// @ulre priority 0
// @ulre slot shadow_provider
// @ulre provides_capability shadow_factor
// @ulre uses surface_interface
// @ulre uses bindless_textures
// @ulre uses scene_ubo
// @ulre uses shadow_poisson
// @ulre uses shadow_owner_sampling
// @ulre sampler_reference ShadowPCF
// @ulre end

#ifndef PCF_SHADOW_GLSL
#define PCF_SHADOW_GLSL

#include "module/interface/surface_interface.glsl"
#include "module/descriptor/bindless_textures.glsl"
#include "module/descriptor/ubo/scene_ubo.glsl"
// ── PCF 采样方式（编译期宏，由 ShaderGen 生成 GLSL 时注入）─────────────────
// 值 = Poisson 磁盘采样数：
//   0   → 旧版 3x3 网格盒式采样（保留以便 A/B 对比与回退）
//   > 0 → 单位圆 Poisson 磁盘采样（上限 32），叠加每片元旋转抖动
// 注入点：FragmentTemplateComposer::BuildFragmentDefines（模板带
// shadow_provider 槽时发射）。下面的默认值仅在单独编译本模块时生效。
#ifndef HGL_SHADOW_PCF_POISSON_TAPS
#define HGL_SHADOW_PCF_POISSON_TAPS 16
#endif
#include "module/provider/shadow/shadow_poisson.glsl"
#include "module/provider/shadow/shadow_owner_sampling.glsl"

#if HGL_SHADOW_PCF_POISSON_TAPS > 0
// Poisson 磁盘 PCF：返回受光比例 ∈ [0,1]（未乘 darkness）。
// wrap_uv = true 时对每次采样做 fract() 环形寻址（滚动缓存 Toroidal Clipmap，
// 仅当该级联 cache_offset 非零时由调用方开启）；false 时越界 tap 钳在贴图
// 边缘——fract 环绕会让边缘 tap 跳到贴图对侧取深度，留下一圈杂斑。
float EvalPoissonPCF(uint tex_handle, uint layer, vec2 uv, vec2 texel,
                     float radius, float ref_depth, bool wrap_uv, float phase)
{
    const float cos_phase = cos(phase);
    const float sin_phase = sin(phase);
    const vec2  scale     = texel * radius;

    float lit = 0.0;
    for (int i = 0; i < min(HGL_SHADOW_PCF_POISSON_TAPS, 32); ++i)
    {
        const vec2 p = ShadowPoissonDisk[i];
        const vec2 rotated = vec2(p.x * cos_phase - p.y * sin_phase,
                                  p.x * sin_phase + p.y * cos_phase);
        vec2 tap = uv + rotated * scale;
        tap = wrap_uv ? fract(tap)
                      : clamp(tap, vec2(0.0), vec2(1.0));
        lit += Sample2DArrayShadow(tex_handle, ShadowPCFSampler, tap, layer, ref_depth);
    }

    return lit * (1.0 / float(min(HGL_SHADOW_PCF_POISSON_TAPS, 32)));
}
#endif

// ── Normal-offset shadow mapping（编译期宏，由 ShaderGen 生成 GLSL 时注入）────
//   0 → 关闭：着色点原样送去采样，完全依赖深度 bias 压 acne
//   1 → 开启
// 注入点：FragmentTemplateComposer::BuildFragmentDefines（模板带 shadow_provider
// 槽时发射）。下面的默认值仅在单独编译本模块时生效。
//
// 宏管"有没有这段代码"，运行时强度管"用多大劲"：强度来自
// ShadowCascadeInfo::shadow_params.w（世界单位米，控制器把同一个值写进每一级，
// 故读级联 0 即可；未配置时为结构体默认值 0.0 ⇒ 等价于不偏移）。
// 宏关掉时连一次 normalize/dot 都不会留下。
#ifndef HGL_SHADOW_NORMAL_OFFSET
#define HGL_SHADOW_NORMAL_OFFSET 1
#endif

/// 法线偏移量的硬上限（世界单位米）。夹住 tan(θ) 在掠射角处的发散，
/// 否则 tan→+∞ 会把采样点甩到相邻物体背后，表现为"阴影脱离物体/漏光"。
const float SHADOW_NORMAL_OFFSET_MAX = 1.5;

#if HGL_SHADOW_NORMAL_OFFSET > 0
/// 沿几何法线外推着色点，返回用于**采样**的世界坐标。
///
///   offset = clamp(strength * tan(θ), 0, MAX)，θ = 几何法线与入射光的夹角
///   采样点 = world_pos + N * offset
///
/// 为什么是 tan(θ)：acne 的深度误差 ∝ 表面在一个纹素跨度内沿光轴的高度变化
/// ∝ tan(θ)。正面受光（θ≈0）几乎不需要偏移，掠射面（θ→90°）才需要大偏移。
/// 这恰好补上固定深度 bias 的短板——bias 与角度无关，为掠射面调大就会让所有
/// 正面一起"漏光"（peter-panning）；法线偏移只推斜射面，正面纹丝不动。
///
/// 用**几何**法线（SurfaceInput.worldNormal）而非着色法线：normal map 的扰动
/// 只改变外观、不改变真实轮廓，拿它做偏移会在法线花纹上抖出噪点。
///
/// 光方向取**主方向光行**（`main_light.direction_intensity.xyz`，行 0）—— 与本引擎其余
/// 约定（与已退役的 shadow-map 直采路径同源，2026-10-11 该路径整删）：forward = -direction，
/// 故 direction 指向**光源**，正是这里要的 L。T6b 起光的定义只有这一处真源
///（曾经分居天空数据与 CSM 光两处、靠"约定一致"维系）。
vec3 ShadowNormalOffsetPosition(vec3 world_pos, vec3 world_normal, float strength)
{
    if (strength <= 0.0)
        return world_pos;

    const float n_len = length(world_normal);
    if (n_len <= 1.0e-6)
        return world_pos;

    const vec3  N         = world_normal / n_len;
    const vec3  L         = normalize(main_light.direction_intensity.xyz);
    const float cos_theta = dot(N, L);

    // 背光面本来就在阴影里，偏移没有意义；同时 cos→0 时 tan 发散，必须挡掉
    if (cos_theta <= 1.0e-3)
        return world_pos;

    const float sin_theta = sqrt(max(1.0 - cos_theta * cos_theta, 0.0));
    const float offset    = min(strength * (sin_theta / cos_theta), SHADOW_NORMAL_OFFSET_MAX);

    return world_pos + N * offset;
}
#endif

// ── D3：接收侧阴影参数（逐图元的 per-draw 行）────────────────────────────────
// 接收开关与局部偏差倍率是**逐图元**的着色决策（ShadowComponent 的
// receive_shadow / bias_multiplier），不是材质业务数据、也不是逐批次共享量，
// 故随 MaterialInstanceAddresses 行到达片元——FS 已按 dataIndex（= 该表行号）
// 寻址，纹理引用槽走的也是同一行。
//
// 约定（零初始化行 = 引擎默认行为，D3 之前的所有行都等价于下面这套默认）：
//   shadow_flags bit0 置位 = 不接收阴影；未置位 = 正常接收
//   shadow_bias_multiplier <= 0 = 引擎默认倍率 1.0
//
// 依赖：本模块使用 MaterialInstanceAddressesRef —— 该类型由 ShaderGen 在材质带
// 运行期数据行（emit_data_index_id）时发射；带 shadow_provider 的材质恒属该类，
// 缺类型即编译期 fail-fast（不在此处做编译期开关，避免"静默不生效"）。
// 行表地址为 0（本帧未下发）时按引擎默认处理——绝不按"不接收阴影"处理。
struct ShadowReceiveParams
{
    bool  receive;
    bool  exclude_self;
    float bias_multiplier;
    uvec2 owner;
};

ShadowReceiveParams GetShadowReceiveParams(uint data_index)
{
    ShadowReceiveParams params;
    params.receive         = true;
    params.exclude_self    = false;
    params.bias_multiplier = 1.0;
    params.owner           = uvec2(0u);

    if (pc_root.addr_mtl_data_addrs == uint64_t(0))
        return params;

    const MaterialInstanceAddresses row =
        MaterialInstanceAddressesRef(pc_root.addr_mtl_data_addrs).values[data_index];

    params.receive = (row.shadow_flags & HGL_MATERIAL_SHADOW_FLAG_NO_RECEIVE) == 0u;
    params.exclude_self =
        (row.shadow_flags & HGL_MATERIAL_SHADOW_FLAG_EXCLUDE_SELF) != 0u;

    // 越界/未配置（含未初始化）时回落 1.0，倍率 0 视为"不调节"
    params.bias_multiplier = row.shadow_bias_multiplier > 0.0
                                 ? row.shadow_bias_multiplier
                                 : 1.0;
    params.owner = uvec2(row.shadow_owner_lo, row.shadow_owner_hi);
    return params;
}

float EvalCascadePCF(uint c, vec3 light_ndc, vec2 shadow_uv, float bias_scale, uvec2 receiver)
{
    const vec2  texel      = shadow_info.cascades[c].inv_shadow_map_size;
    const float pcf_radius = shadow_info.cascades[c].shadow_params.y;
    // D3：局部偏差倍率逐级生效（shadow_params.x = 该级深度 bias）
    const float bias       = shadow_info.cascades[c].shadow_params.x * bias_scale;

    // 环形寻址（Toroidal Clipmap / 滚动缓存）：
    // 若 cache_offset 非零，通过 offset 偏移并求余 fract() 映射回物理纹理坐标，
    // taps 越界时环绕。cache_offset 恒为 0（滚动缓存未接线）时环绕只剩副作用：
    // 半径 ~1.5 texel 的 PCF taps 越过贴图边界后跳到对侧取深度，在每个级联
    // 方框边缘留 ~2 texel 宽的杂斑圈。故 wrap 由 cache_offset 驱动，未启用
    // 滚动缓存时越界 tap 钳在贴图边缘（与"边界外无数据=最近纹素"语义一致）。
    const bool toroidal_wrap =
           shadow_info.cascades[c].cache_offset.x != 0.0
        || shadow_info.cascades[c].cache_offset.y != 0.0;

    const vec2 offset_uv = vec2(shadow_info.cascades[c].cache_offset.xy) * texel;
    const vec2 phys_uv   = toroidal_wrap ? fract(shadow_uv + offset_uv)
                                         : shadow_uv + offset_uv;

    const float current_depth = light_ndc.z + bias;
    const float layer         = float(shadow_info.cascades[c].shadow_tex.y);
    const uint  tex_handle    = shadow_info.cascades[c].shadow_tex.x;

    const uvec4 card_depth = shadow_info.cascades[c].card_depth_tex;
    const uvec4 card_owner = shadow_info.cascades[c].card_owner_tex;
    float unshadowed = 0.0f;

    // All-zero card handles select the legacy single-layer path. Any other
    // combination is a partition configuration: it must be complete, and
    // malformed setup/data fails closed (dark) rather than dropping card shadows.
    if (!IsLegacyCardShadowHandles(card_depth.x, card_owner.x,
                                   card_depth.y, card_owner.y))
    {
        const int card_status = EvalCombinedShadowPCF(
            tex_handle, ShadowPCFSampler, uint(layer),
            card_depth.x, card_owner.x, card_depth.z,
            card_depth.y, card_owner.y, card_depth.w,
            phys_uv, texel, pcf_radius, current_depth, toroidal_wrap,
            ShadowPoissonPhase(gl_FragCoord.xy), receiver,
            unshadowed);
        if (card_status < 0)
            return shadow_info.cascades[c].shadow_params.z;
        return mix(shadow_info.cascades[c].shadow_params.z, 1.0, unshadowed);
    }

    {
#if HGL_SHADOW_PCF_POISSON_TAPS > 0
        unshadowed = EvalPoissonPCF(tex_handle, ShadowPCFSampler, phys_uv, texel,
                                    pcf_radius, current_depth, toroidal_wrap,
                                    ShadowPoissonPhase(gl_FragCoord.xy));
#else
        float lit = 0.0;
        for (int dy = -1; dy <= 1; ++dy)
        {
            for (int dx = -1; dx <= 1; ++dx)
            {
                vec2 tap = phys_uv + vec2(float(dx), float(dy)) * (texel * pcf_radius);
                tap = toroidal_wrap ? fract(tap)
                                    : clamp(tap, vec2(0.0), vec2(1.0));
                lit += Sample2DArrayShadow(tex_handle, ShadowPCFSampler, tap, layer, current_depth);
            }
        }

        unshadowed = lit * (1.0 / 9.0);
#endif
    }

    return mix(shadow_info.cascades[c].shadow_params.z, 1.0, unshadowed);
}

// 对单个级联求阴影因子。
//
// out_edge_dist 返回片元在 UV 空间到级联方框边界的距离（可为负，表示已越界）：
//   >= 0 该级联在本片元处有数据，可参与边界混合
//   < 0  该级联在本片元处**没有可用数据**（片元落在该级联的深度窗口之外 / 背向光源）。
//
// out_edge_dist 目前只服务于动态层（级联 0）的方框边界淡出。
// 它**不能**用来决定"换一级联"：级联归属必须按深度区间判定（见 EvalCascadeChain），
// 否则用一个更远的级联去顶替"本级无数据"的片元，会把远景贴图渗进近景范围。
//
// UV 越界时按半纹素 clamp 采样，而不是回退 return 1.0：级联方框是包围球的
// XY 外接方框，方框外的片元仍是可见几何体，直接把最近纹素的深度用上比判成
// 全受光更接近真实，也不会产生整片"阴影消失"。
float EvalCascadeShadowAt(uint c, vec3 worldPos, out float out_edge_dist, float bias_scale, uvec2 receiver)
{
    out_edge_dist = -1.0;

    const vec4 light_clip = shadow_info.cascades[c].shadow_vp * vec4(worldPos, 1.0);
    if (!(light_clip.w > 0.0))          // 同时挡住 w<=0 与 NaN
        return 1.0;

    const vec3 light_ndc = light_clip.xyz / light_clip.w;

    // 片元落在该级联的深度窗口之外 → 本级联在此处无数据
    if (light_ndc.z < 0.0 || light_ndc.z > 1.0)
        return 1.0;

    const vec2 uv_raw     = vec2(0.5) + 0.5 * light_ndc.xy;
    const vec2 texel      = shadow_info.cascades[c].inv_shadow_map_size;
    const vec2 half_texel = texel * 0.5;

    out_edge_dist = min(min(uv_raw.x, 1.0 - uv_raw.x),
                        min(uv_raw.y, 1.0 - uv_raw.y));

    const vec2 uv = clamp(uv_raw, half_texel, vec2(1.0) - half_texel);

    return EvalCascadePCF(c, light_ndc, uv, bias_scale, receiver);
}

// 评估指定级联区间 [first_c, last_c] 内的阴影因子。
//
// 硬规则（改动前请先读 .ai/skills/SKILL_CASCADED_SHADOW_CSM.md 第 2 节）：
//   1. 级联归属**只**由 view_depth 与 cascade_params.y(=split_far) 决定：
//      每级只负责自己的 [split_near, split_far) 区间，同级重叠时由更近的一级负责；
//   2. 被屏蔽的级联（shadow_tex.x == 0）在它自己的区间里就是"没有任何阴影数据"，
//      必须返回受光。**绝不允许下沉到更远的级联去顶替**，否则关闭 CSM 1 后
//      近景（0.1~50m）会被 CSM 2 那张粗粒度贴图接管 —— 现象正是
//      "CSM 2 的内容出现在 CSM 1 的范围"，而且因为两张贴图画的是同一批静态物件，
//      交接处看起来还是无缝的，极易误判为"映射错位"。
//   3. 被屏蔽的级联**不得影响别的级联**：本级区间内的结果与本级之后各级的开关无关。
float EvalCascadeChain(uint first_c, uint last_c, vec3 worldPos, float view_depth, float bias_scale, uvec2 receiver)
{
    uint selected = last_c;                 // 超出所有区间时由最后一级兜底
    for (uint c = first_c; c <= last_c; ++c)
    {
        if (view_depth <= shadow_info.cascades[c].cascade_params.y)
        {
            selected = c;
            break;
        }
    }

    // 该深度区间无阴影数据（本级被屏蔽）→ 受光，禁止下沉到更远的级联
    if (shadow_info.cascades[selected].shadow_tex.x == 0u)
        return 1.0;

    const float split_near = shadow_info.cascades[selected].cascade_params.x;
    const float split_far  = shadow_info.cascades[selected].cascade_params.y;
    // 交界带宽度：世界单位（米），由控制器写入 cascade_params.w；
    // 用世界单位而非比例，是为了让各级交界带的视觉宽度一致
    const float band = shadow_info.cascades[selected].cascade_params.w;

    float edge_dist = -1.0;
    const float shadow_factor = EvalCascadeShadowAt(selected, worldPos, edge_dist, bias_scale, receiver);

    // 交界带：与下一级取暗叠加(min)，本级始终保持整强度、不做淡出。
    // 这样交界处是"叠加"而不是"本级被下一级顶替"；下一级在此处无数据时返回 1.0，
    // 对 min() 天然无副作用。
    // 注意：下一级被屏蔽时直接返回本级结果，屏蔽一级不得波及相邻级。
    if (band > 0.0 && selected + 1u <= last_c
        && shadow_info.cascades[selected + 1u].shadow_tex.x != 0u
        && view_depth > (split_far - band))
    {
        float next_edge = -1.0;
        return min(shadow_factor, EvalCascadeShadowAt(selected + 1u, worldPos, next_edge, bias_scale, receiver));
    }

    // 末级：在 max_distance 附近按比例带平滑淡出到受光，避免阴影范围边缘硬切
    if (selected + 1u > last_c)
    {
        const float outer_band = shadow_info.cascades[selected].cascade_params.z
                               * max(split_far - split_near, 1.0e-3);
        if (outer_band > 0.0 && view_depth > (split_far - outer_band))
            return mix(1.0, shadow_factor, clamp((split_far - view_depth) / outer_band, 0.0, 1.0));
    }

    return shadow_factor;
}

float EvalPCFShadowAt(vec3 worldPos, vec3 selectPos, float bias_scale, uvec2 receiver)
{
    if (shadow_info.shadow_tex.x == 0u)
        return 1.0;

    // 多级级联 CSM 模式 (csm_params.x > 0)
    if (shadow_info.csm_params.x > 0u)
    {
        const uint cascade_count = min(shadow_info.csm_params.x, 4u);

        // ── 选级：按"相机 → 片元"的前向深度与每级 cascade_params.y(=split_far) 匹配 ──
        // 用 selectPos（未做算法线偏移的真实着色点）：法线偏移只是采样技巧，
        // 不该把片元推过 split 边界，否则级联接缝处会闪出错误的一级。
        const vec3  cam_fwd_raw = camera.view_line;
        const float cam_fwd_len = length(cam_fwd_raw);

        const float view_depth = (cam_fwd_len > 1.0e-6)
                               ? dot(selectPos - camera.camera_world_pos, cam_fwd_raw / cam_fwd_len)
                               : length(selectPos - camera.camera_world_pos);

        // csm_params.y == 2u: 动静分层叠加模式（CSM 0 动态层，CSM 1..N-1 静态层）
        if (shadow_info.csm_params.y == 2u && cascade_count > 1u)
        {
            // 1. 静态层覆盖链（从级联 1 到最后一级，全场景静态阴影）
            const float static_shadow = EvalCascadeChain(1u, cascade_count - 1u, worldPos, view_depth, bias_scale, receiver);

            // 2. 动态层（级联 0，仅在动态距离内求值并在远端淡出）
            float dynamic_shadow = 1.0;
            const float dyn_far = shadow_info.cascades[0].cascade_params.y;
            if (shadow_info.cascades[0].shadow_tex.x != 0u && view_depth <= dyn_far)
            {
                float dyn_edge = -1.0;
                dynamic_shadow = EvalCascadeShadowAt(0u, worldPos, dyn_edge, bias_scale, receiver);

                const float dyn_blend_w = shadow_info.cascades[0].cascade_params.z;
                if (dyn_blend_w > 0.0 && dyn_edge >= 0.0)
                {
                    const float dyn_near = shadow_info.cascades[0].cascade_params.x;
                    const float band = dyn_blend_w * max(dyn_far - dyn_near, 1.0e-3);
                    const float fade_depth = clamp((dyn_far - view_depth) / band, 0.0, 1.0);
                    const float fade_uv = smoothstep(0.0, dyn_blend_w, dyn_edge);
                    const float blend = min(fade_depth, fade_uv);
                    dynamic_shadow = mix(1.0, dynamic_shadow, blend);
                }
                else if (dyn_edge < 0.0)
                {
                    dynamic_shadow = 1.0;
                }
            }

            // 动静合并：取更暗的阴影因子
            return min(dynamic_shadow, static_shadow);
        }

        // 常规单链 CSM 模式
        return EvalCascadeChain(0u, cascade_count - 1u, worldPos, view_depth, bias_scale, receiver);
    }

    // 单级阴影回退路径（csm_params.x == 0）
    const vec4 light_clip = shadow_info.shadow_vp * vec4(worldPos, 1.0);
    if (light_clip.w <= 0.0)
        return 1.0;

    const vec3 light_ndc = light_clip.xyz / light_clip.w;

    // 检查是否在 reversed-Z 深度范围内 [0, 1]
    if (light_ndc.z < 0.0 || light_ndc.z > 1.0)
        return 1.0;

    const vec2 shadow_uv = vec2(0.5) + 0.5 * light_ndc.xy;

    // D3：局部偏差倍率同样作用于单级回退路径
    const float bias       = shadow_info.shadow_params.x * bias_scale;
    const float pcf_radius = shadow_info.shadow_params.y;
    const vec2  texel      = shadow_info.inv_shadow_map_size;

    const float margin = texel.x * (pcf_radius + 1.0);
    if (shadow_uv.x < margin || shadow_uv.x > (1.0 - margin) ||
        shadow_uv.y < margin || shadow_uv.y > (1.0 - margin))
    {
        return 1.0;
    }

    // Reversed-Z 下深度比较：closer to light has greater Z
    // current_depth + bias 作为参考深度，硬件比较采样器（GreaterOrEqual）
    // 满足 ref >= depth 返回 1.0（未遮挡，受光），否则返回 0.0（被遮挡）
    const float current_depth = light_ndc.z + bias;
    const float layer         = float(shadow_info.shadow_tex.y);
    const uint  tex_handle    = shadow_info.shadow_tex.x;

#if HGL_SHADOW_PCF_POISSON_TAPS > 0
    const float unshadowed = EvalPoissonPCF(tex_handle, ShadowPCFSampler, shadow_uv, texel,
                                            pcf_radius, current_depth, false,
                                            ShadowPoissonPhase(gl_FragCoord.xy));
#else
    float lit = 0.0;
    for (int dy = -1; dy <= 1; ++dy)
    {
        for (int dx = -1; dx <= 1; ++dx)
        {
            const vec2 tap = shadow_uv + vec2(float(dx), float(dy)) * (texel * pcf_radius);
            lit += Sample2DArrayShadow(tex_handle, ShadowPCFSampler, tap, layer, current_depth);
        }
    }

    const float unshadowed = lit * (1.0 / 9.0);
#endif

    return mix(shadow_info.shadow_params.z, 1.0, unshadowed);
}

/// 兼容入口：采样点与选级点相同；无逐图元覆盖（= 引擎默认倍率）。
float EvalPCFShadow(vec3 worldPos)
{
    return EvalPCFShadowAt(worldPos, worldPos, 1.0, uvec2(0u));
}

/// 逐图元阴影因子（D3）：
///   data_index = 本 FS 的材质数据行号（per-draw 行表行号，由 emit_data_index_id 到达）。
/// 接收开关与局部偏差倍率从该行读取：
///   * 不接收阴影 → 恒 1.0（全受光），不采样也不选级；
///   * bias_multiplier 同时缩放该物体的深度 bias 与法线偏移强度。
float GetShadowFactor(SurfaceInput surface, uint data_index)
{
    const ShadowReceiveParams receive_params = GetShadowReceiveParams(data_index);

    if (!receive_params.receive)
        return 1.0;

    vec3 sample_pos = surface.worldPos;

#if HGL_SHADOW_NORMAL_OFFSET > 0
    // shadow_params.w = 法线偏移强度（世界单位米）。控制器把同一个值写进每一级，
    // 因此读级联 0 即可；未配置时该字段是结构体默认值 0.0，等于不偏移。
    // D3：再乘该图元的局部倍率（薄片/特异物件按需放大或收敛）。
    sample_pos = ShadowNormalOffsetPosition(surface.worldPos, surface.worldNormal,
                                           shadow_info.cascades[0].shadow_params.w
                                               * receive_params.bias_multiplier);
#endif

    const bool valid_owner = (receive_params.owner.x | receive_params.owner.y) != 0u;
    const uvec2 receiver = (receive_params.exclude_self && valid_owner)
        ? receive_params.owner : uvec2(0u);
    return EvalPCFShadowAt(sample_pos, surface.worldPos, receive_params.bias_multiplier, receiver);
}

#endif // PCF_SHADOW_GLSL
