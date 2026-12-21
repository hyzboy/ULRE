#include <hgl/app/WorkManager.h>
#include <hgl/app/AppExit.h>
#include "../Shared/ExampleBoundedRun.h"
#include <hgl/render/vulkan/VKRenderTarget.h>
#include <hgl/render/vulkan/VKRenderTargetSwapchain.h>
#include <hgl/render/vulkan/VKTexture.h>
#include <hgl/scene/geo/GeometryBufferPool.h>
#include <hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include <hgl/scene/vulkan/assets/GeometryPreset.h>
#include <hgl/scene/render/RenderTargetDesc.h>
#include <hgl/scene/module/RenderTargetManager.h>
#include <hgl/scene/module/BufferManager.h>
#include <hgl/scene/module/GeometryManager.h>
#include <hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include <hgl/scene/module/EnvironmentManager.h>
#include <hgl/scene/ubo/ShadowInfo.h>
#include <hgl/render/vulkan/VKTextureReadback.h>
#include <hgl/render/vulkan/Format.h>
#include <hgl/scene/geo/InlineGeometry.h>
#include <hgl/scene/geo/GeometryCreater.h>
#include <hgl/scene/vulkan/GraphicsContext.h>
#include <hgl/scene/render/shadow/CascadedShadowController.h>
#include <hgl/type/ValueArray.h>
#include <hgl/color/Color.h>
#include <hgl/log/Log.h>
#include <hgl/mtl/MaterialRecipe.h>
#include <hgl/filesystem/Filename.h>
#include <hgl/filesystem/FileSystem.h>
#include <hgl/2d/BitmapSave.h>

#include <hgl/ecs/render/vulkan/Context.h>
#include <hgl/ecs/core/entity/Entity.h>
#include <hgl/ecs/core/render/ScenePipelineMode.h>
#include <hgl/ecs/support/transform/TransformAccessor.h>
#include <hgl/ecs/components/GeometryData.h>
#include <hgl/ecs/components/ShadowProxy.h>
#include <hgl/ecs/components/CameraControlMode.h>
#include <hgl/ecs/systems/tick/CameraSystem.h>
#include <hgl/ecs/systems/render/light_shadow/LightSystem.h>
#include <hgl/ecs/systems/render/light_shadow/MainLightShadowSystem.h>

#include <glm/glm.hpp>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cmath>

#include "../Shared/FrameDigest.h"   // 帧摘要自检（A6-d 判据重建共用件）
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;


using namespace hgl;
using namespace hgl::scene;
using namespace hgl::ecs;

namespace
{
    // 材质数据行的唯一来源：一个 URI + 一个行号，材质数值全部在块文件里
    constexpr char   MATERIAL_DATA_URI[] =
        "mtldata:pack(ShaderLibrary):asset/material_data/alpha_test_shadow";
    constexpr uint32 MATERIAL_DATA_ROW = 0;

    // 纹理（base_color / opacity_mask）都在配方文件里声明：
    //   AlphaTestShadow.Lit.recipe.toml       ⇒ base_color = texarray:@alpha_checker_baseColor
    //   AlphaTestShadow.LitMasked.recipe.toml ⇒ 继承 Lit，再补 opacity_mask（同一张棋盘）
    //   AlphaTestShadow.Ground.recipe.toml    ⇒ base_color = texarray:@alpha_checker_white
    // 层清单仍来自 texarray 规约（尺寸/格式从第 0 层文件推导）。
}

namespace
{
    // D1 契约自检开关：`ATS_SELFCHECK=1`（或命令行 `--selfcheck`）→ 第 45 帧
    // 深度图判读后按契约退出码结束进程（0=PASS / 1=FAIL）；默认不退出，供人工
    // 看图。注意：自检路径用 std::exit，会跳过框架析构与对象泄漏检查——这是
    // 有意为之（一次性验证工具，退出码优先）。
    bool g_selfcheck = false;
    bool g_d3_noknob = false;

    // 深度图几何像素阈值：reversed-Z 下 clear=0、几何=近处亮；取 0.02 而非 0，
    // 避免把量化/滤波残差算成几何。
    constexpr float kDepthGeometryThreshold = 0.02f;

    constexpr float kMaskedFillMin = 0.35f;
    constexpr float kMaskedFillMax = 0.65f;
    constexpr float kSolidFillMin = 0.90f;

    // ── D3 契约：接收侧旋钮（receive_shadow / bias_multiplier）──────────────
    // 判定方式是**逐像素对比**三帧颜色（相机/场景静止，除旋钮外逐帧一致；
    // ATS_D3_NOKNOB=1 的对照组实测三帧逐像素完全相同 = 噪声底 0）。
    // 地面使用浅灰白材质，关闭 receive_shadow 后原阴影区应整体变亮。
    constexpr int kColorDeltaChan = 16;   // 单通道变化阈值（解码后 0..255）
    constexpr int kBrightnessDelta = 24;  // RGB 通道和的最小亮度增量

    // 接收开关：关掉后原阴影区域应有大面积像素变亮。
    constexpr uint32_t kD3ReceiveMinBrightenedPixels = 3000;
    // 偏差倍率：用极端倍率证明它真的进入偏差计算（地面不自投影、本场景无 acne，
    // 故只能用"外观是否随倍率改变"作判据；死旋钮会是 0 —— 对照组即 0）
    constexpr uint32_t kD3BiasMinChangedPixels = 3000;

    GeometryVertexFormat CreateStandardTextureArrayGeometryVertexFormat()
    {
        GeometryVertexFormat gvf{
            {VertexSemantic::Position, VF_V3F},
            {VertexSemantic::TexCoord, VF_V2F},
            {VertexSemantic::Normal,   VF_V3F},
        };
        return gvf;
    }

    // ── A1-4 专用最小验证用例 ─────────────────────────────────────────────────
    //
    // 只回答一个问题：alpha test 物体的阴影是否按 opacity_mask 镂空。
    //
    // 场景 = 地面 + 两个悬浮 cube（同一 alpha_recipe、同一棋盘纹理）：
    //   CubeA  绑定 opacity_mask        → 影子应为棋盘镂空（白格挡光黑格透光）
    //   CubeB  不绑定 opacity_mask      → SampleOptional fallback 1.0
    //                                   → 影子应为实心方影（对照组）
    // 两个 cube 都是 Movable（进 CSM 0 动态层，每帧全量重绘）——不受静态级联
    // 滚动缓存影响，任何一帧都在验证 masked 链路本身。
    //
    // 本体侧：CubeA 镂空，CubeB 使用 fallback 因而实心。
    // 若 A/B 影子一致（都实心或都镂空）即为回归。

    constexpr uint32_t kShadowMapSize = 1024;

    uint32_t HashU32(uint32_t a, uint32_t b, uint32_t salt)
    {
        uint32_t x = a * 73856093u ^ b * 19349663u ^ salt * 83492791u;
        x ^= x >> 16;
        x *= 0x7feb352du;
        x ^= x >> 15;
        x *= 0x846ca68bu;
        x ^= x >> 16;
        return x;
    }
}

class AlphaTestShadowApp final : public WorkObject
{
private:
    ECSContext *ecs_context = nullptr;
    /// T6b：太阳方向写进**世界私有光源行 0**（sky 已不含光源参数）。
    std::shared_ptr<LightSystem> light_system;
    std::shared_ptr<MainLightShadowSystem> main_light_shadow_system;

    GeometryBufferPool *pool = nullptr;

    ulre_example::BoundedRun bounded_run_{"ATS"};

    /// 材质授权统一走配方：纹理句柄由 `MaterialRecipeRegistry` 按配方文件里的
    /// `[[textures]]` 自动创建，示例不再持有 TextureAsset 指针。

    Geometry *ground_geometry = nullptr;
    PrimitiveAsset ground_primitive{};
    hgl::ecs::TransformAccessor ground_transform;

    Geometry *cube_geometry = nullptr;
    PrimitiveAsset cube_primitive{};

    ::hgl::mtl::MaterialRecipe alpha_recipe{};
    ::hgl::mtl::MaterialRecipe ground_recipe{}; // 无 alpha_test：地面实心，避免镂空干扰影子判读
    scene::GlobalSSBOBinding material_accessor{};

    // ── D1 契约：深度图镂空自动判读 ─────────────────────────────────────────
    // 分别统计两对象在深度图中的包围盒填充率，不能用整体填充率判定归属。
    struct DepthFillStats
    {
        uint32_t bbox_w = 0;
        uint32_t bbox_h = 0;
        uint32_t filled = 0;      // 几何像素总数（= 包围盒内填充数）
        float    ratio = 0.0f;    // filled / (bbox_w * bbox_h)
        bool     empty = true;    // 整图没有任何几何像素
    };

    bool depth_dumped = false;
    bool only_masked = false;
    bool contract_done = false;   // c0 契约已判读
    bool contract_ok = false;     // c0 契约结果（selfcheck 退出码依据）

    // ── D3 契约状态 ──
    // T2-c：组件住世界的类型化对象池（实体只持行号）⇒ 这里持**行内裸指针**（池行地址稳定，
    // 与全仓持 `Entity*` 同纪律；行的生存期 ⊂ 实体生存期）。
    ShadowProxy *ground_shadow = nullptr;             // 地面（接收面）的阴影组件
    hgl::ValueArray<uint8_t> d3_rgb8[3];              // A/B/C 三帧解码后的 RGB8
    int  d3_frame = 0;                                // 深度判读之后的相对帧号
    bool d3_done = false;
    bool d3_noknob = false;                           // ATS_D3_NOKNOB=1 → 对照组（只读回不改旋钮）
    bool d3_receive_ok = false;
    bool d3_bias_ok = false;

    // ── 取证落盘 ───────────────────────────────────────────────────────────
    // 文件名一律自带 **宽x高 + 数据格式**（`<stem>_<W>x<H>_<tag>.<ext>`），不让读的人靠猜：
    //   _f32.raw = 裸 float32（零转换、行紧排、小端）——数值分析用，numpy:
    //              np.fromfile('..._1024x1024_f32.raw', dtype='<f4').reshape(1024,1024)
    //   _r8.tga  = 8bit 灰度可视化副本（人眼看镂空/实心；量化会压平反 Z 的远景层次）——走 CM2D
    AnsiString MakeDumpName(const char *stem, uint32_t w, uint32_t h, const char *tag, const char *ext)
    {
        return AnsiString(stem) + "_" + AnsiString::numberOf(w) + "x" + AnsiString::numberOf(h)
             + "_" + tag + "." + ext;
    }

    /// 裸数据落盘（零转换：读回得到的字节原样写盘）
    bool SaveRaw(const char *path, const void *data, size_t bytes)
    {
        if (!data || !bytes)
            return false;

        return filesystem::SaveMemoryToFile(ToOSString(AnsiString(path)), data, static_cast<int64>(bytes))
            == static_cast<int64>(bytes);
    }

    /// 8bit **单通道**灰度 TGA（CM2D：channels=1 ⇒ image_type=3 / 8bpp）——深度可视化用，
    /// 与文件名里的 `_r8` 严格对应（1 通道 1 字节/像素，无 3 通道复制）。
    bool SaveGrayTga(const char *filename, uint8 *gray, uint32_t w, uint32_t h)
    {
        io::OpenFileOutputStream out(ToOSString(AnsiString(filename)), io::FileOpenMode::CreateTrunc);

        if (!out)
            return false;

        return bitmap::SaveBitmapToTGA(&out, gray, w, h, 1, 8);
    }

    /// 3 通道 8bit TGA（color 附件用）：行序自上而下（与读回顺序一致，无需翻转）。
    bool SaveRgbTga(const char *filename, uint8 *rgb, uint32_t w, uint32_t h)
    {
        io::OpenFileOutputStream out(ToOSString(AnsiString(filename)), io::FileOpenMode::CreateTrunc);

        if (!out)
            return false;

        return bitmap::SaveBitmapToTGA(&out, rgb, w, h, 3, 8);
    }

    // ── 深度图读回取证（用户建议：直接看 shadow map depth）──────────────────
    // 回读走引擎基础功能（scene::ReadbackDepthTarget）：暂存缓冲、布局转换、围栏与释放全在
    // 引擎侧；示例把 float 深度按原精度落裸 .raw，另存一份 8bit 灰度 .tga 供人眼判读
    //（8bit 足够分辨"镂空（clear 值）vs 实心"，但会压平反 Z 的远景层次 ⇒ 数值结论一律用 .raw）。
    // 可同时计算两个投影区域的 D1 填充统计。
    static DepthFillStats MeasureDepthRegion(const float *depth, uint32_t w, uint32_t h,
                                             uint32_t begin_x, uint32_t end_x)
    {
        DepthFillStats stats;
        uint32_t min_x = w, min_y = h, max_x = 0, max_y = 0;
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = begin_x; x < end_x; ++x)
                if (depth[static_cast<size_t>(y) * w + x] > kDepthGeometryThreshold)
                {
                    ++stats.filled;
                    if (x < min_x) min_x = x;
                    if (x > max_x) max_x = x;
                    if (y < min_y) min_y = y;
                    if (y > max_y) max_y = y;
                }
        stats.empty = stats.filled == 0;
        if (!stats.empty)
        {
            stats.bbox_w = max_x - min_x + 1;
            stats.bbox_h = max_y - min_y + 1;
            stats.ratio = float(stats.filled) / float(stats.bbox_w * stats.bbox_h);
        }
        return stats;
    }

    bool DumpCascadeDepth(::hgl::render::vulkan::IRenderTarget *rt, const char *filename,
                          DepthFillStats *out_masked = nullptr,
                          DepthFillStats *out_fallback = nullptr)
    {
        if (!rt)
            return false;

        hgl::ValueArray<uint8_t> pixels;
        ::hgl::render::vulkan::TextureReadbackInfo info;

        if (!::hgl::render::vulkan::ReadbackDepthTarget(rt, pixels, &info))
        {
            GLogWarning("[DepthDump] %s 读回失败", filename);
            return false;
        }

        if (info.pixel_size != sizeof(float))
        {
            GLogWarning("[DepthDump] %s 深度每像素 %u 字节，本示例只处理 32F",
                        filename, info.pixel_size);
            return false;
        }

        const uint32_t w = info.width;
        const uint32_t h = info.height;
        const float *depth = reinterpret_cast<const float *>(pixels.GetData());

        hgl::ValueArray<uint8> gray;
        gray.Resize(static_cast<int>(static_cast<size_t>(w) * h));

        // reversed-Z：clear=0、几何=近处亮。
        uint32_t min_x = w, max_x = 0, filled = 0;

        for (uint32_t y = 0; y < h; ++y)
        {
            for (uint32_t x = 0; x < w; ++x)
            {
                const float d = depth[static_cast<size_t>(y) * w + x];
                const uint8 g = uint8((std::min)(std::max(d, 0.0f), 1.0f) * 255.0f);

                gray[static_cast<size_t>(y) * w + x] = g;

                if (d > kDepthGeometryThreshold)
                {
                    ++filled;
                    if (x < min_x) min_x = x;
                    if (x > max_x) max_x = x;
                }
            }
        }

        if (out_masked && out_fallback)
        {
            // 固定相机与光源下，MaskedCube 位于深度图左侧，FallbackCube 在右侧。
            // 单对象诊断时不拆分同一投影。
            const uint32_t split = !filled || only_masked ? w : min_x + (max_x - min_x + 1) / 2;
            *out_masked = MeasureDepthRegion(depth, w, h, 0, split);
            *out_fallback = MeasureDepthRegion(depth, w, h, split, w);
        }

        // 裸 F32（零转换：直接写读回的 GPU 字节）+ 8bit 灰度可视化副本
        const AnsiString raw_name = MakeDumpName(filename, w, h, "f32", "raw");
        const AnsiString tga_name = MakeDumpName(filename, w, h, "r8", "tga");   // 单通道灰度

        if (!SaveRaw(raw_name.c_str(), depth, static_cast<size_t>(w) * h * sizeof(float)))
            return false;

        if (!SaveGrayTga(tga_name.c_str(), gray.GetData(), w, h))
            return false;

        GLogInfo("[DepthDump] %s saved: %s (F32 全精度) + %s (8bit 灰度可视化)",
                 filename, raw_name.c_str(), tga_name.c_str());
        return true;
    }

    // ── D3 契约：颜色读回（主帧 → 引擎回读 → TGA + 亮度图）────────────────────
    // 与 DumpCascadeDepth 同构，换成颜色附件；交换链颜色图的真实布局（PRESENT_SRC_KHR）
    // 由引擎在渲染结束时同步进纹理跟踪布局，示例不再硬编码布局。
    // 调用点唯一：帧内读回窗口（RequestColorDump 装的钩子）——帧外调会被引擎直接拒绝。
    // 解码 A2B10G10R10 打包通道，再量化为 RGB8 供 D3 逐像素比较与 TGA 可视化。
    bool DumpColorTarget(::hgl::render::vulkan::IRenderTarget *rt, const char *filename,
                         hgl::ValueArray<uint8_t> *out_rgb8)
    {
        if (!rt)
            return false;

        hgl::ValueArray<uint8_t> pixels;
        ::hgl::render::vulkan::TextureReadbackInfo info;

        if (!::hgl::render::vulkan::ReadbackColorTarget(rt, pixels, 0, &info))
        {
            GLogWarning("[ColorDump] %s 读回失败", filename);
            return false;
        }

        const uint32_t w = info.width;
        const uint32_t h = info.height;

        if (w == 0 || h == 0 || info.pixel_size != sizeof(uint32_t))
            return false;

        if (info.format != PF_A2BGR10UN)
        {
            const char *format_name = GetVulkanFormatName(info.format);
            GLogError("[ColorDump] %s unsupported color format for D3 decode: %s",
                      filename, format_name ? format_name : "unknown");
            return false;
        }

        hgl::ValueArray<uint8> rgb;
        rgb.Resize(static_cast<int>(static_cast<size_t>(w) * h * 3));

        if (out_rgb8)
            out_rgb8->Resize(static_cast<int>(static_cast<size_t>(w) * h * 3));

        uint64_t lum_sum = 0;
        const uint32_t *packed_pixels =
            reinterpret_cast<const uint32_t *>(pixels.GetData());

        for (uint32_t y = 0; y < h; ++y)
        {
            for (uint32_t x = 0; x < w; ++x)
            {
                const size_t pixel_index = static_cast<size_t>(y) * w + x;
                const uint32_t packed = packed_pixels[pixel_index];
                const uint32_t r10 = (packed >> 0) & 0x3FFu;
                const uint32_t g10 = (packed >> 10) & 0x3FFu;
                const uint32_t b10 = (packed >> 20) & 0x3FFu;
                const uint8 r = static_cast<uint8>((r10 * 255u + 511u) / 1023u);
                const uint8 g = static_cast<uint8>((g10 * 255u + 511u) / 1023u);
                const uint8 b = static_cast<uint8>((b10 * 255u + 511u) / 1023u);
                const uint8 lum = uint8((uint32(r) + uint32(g) + uint32(b)) / 3u);
                lum_sum += lum;

                if (out_rgb8)
                {
                    const size_t rgb_index = pixel_index * 3;
                    (*out_rgb8)[rgb_index + 0] = r;
                    (*out_rgb8)[rgb_index + 1] = g;
                    (*out_rgb8)[rgb_index + 2] = b;
                }

                const size_t rgb_index = pixel_index * 3;
                rgb[rgb_index + 0] = r;
                rgb[rgb_index + 1] = g;
                rgb[rgb_index + 2] = b;
            }
        }

        // 另存原始 10-bit 打包数据和解码后的 RGB8 可视化副本。
        const Format *vf = GetVulkanFormat(info.format);
        const char *fmt_tag = vf ? vf->name : "unknown";

        const AnsiString raw_name = MakeDumpName(filename, w, h, fmt_tag, "raw");
        const AnsiString decoded_tag = AnsiString(fmt_tag) + "_rgb8";
        const AnsiString tga_name = MakeDumpName(filename, w, h, decoded_tag.c_str(), "tga");

        if (!SaveRaw(raw_name.c_str(), pixels.GetData(), pixels.size()))
            return false;

        if (!SaveRgbTga(tga_name.c_str(), rgb.GetData(), w, h))
            return false;

        GLogInfo("[ColorDump] %s saved: %s (原生 %s 打包) + %s (%ux%u 解码 RGB8) mean_lum=%.1f",
                 filename, raw_name.c_str(), fmt_tag, tga_name.c_str(), w, h,
                 float(double(lum_sum) / double(static_cast<size_t>(w) * h)));

        return true;
    }

    // ── 帧内读回请求：交换链颜色图只能在帧内「提交之后、present 之前」访问 ──────────
    // 帧外（Tick 里直接）读回会触发真 VUID：presentable VkImage has not been acquired。
    // 所以示例不在 Tick 里直接读颜色，而是给主帧 RT 装**一次性**钩子，由引擎在该窗口内回调，
    // 回调里照常走 scene::ReadbackColorTarget（引擎回读会排空图形队列 ⇒ 读到的是本帧画面）。
    // 注意帧号口径：钩子在**本帧**提交窗口内执行，请求发生在 Tick（本帧渲染之前）⇒ 读到的是
    // 本帧渲染结果（旧实现读的是上一帧结果——因为它发生在 Tick，那时本帧还没渲染）。
    bool RequestColorDump(::hgl::render::vulkan::IRenderTarget *rt, const char *filename,
                          hgl::ValueArray<uint8_t> *out_rgb8)
    {
        auto *sc_rt = dynamic_cast<::hgl::render::vulkan::SwapchainRenderTarget *>(rt);
        if (!sc_rt)
        {
            GLogError(u8"[ColorDump] %s 请求失败：主帧渲染目标不是交换链 RT", filename);
            return false;
        }

        sc_rt->SetInFrameReadbackHook([this, sc_rt, filename, out_rgb8]
        {
            if (!DumpColorTarget(sc_rt, filename, out_rgb8))
                GLogError(u8"[ColorDump] %s 帧内回读失败（见上一行引擎日志）", filename);
        });

        return true;
    }

    // 逐像素对比解码后的 RGB8 外观：统计显著变化，以及关闭阴影接收后的变亮/变暗方向。
    // 相机与场景静止，除被改动的旋钮外逐帧一致（对照组实测逐像素相同），
    // 故差值只可能来自该旋钮。
    static void CompareAppearance(const hgl::ValueArray<uint8_t> &a,
                                  const hgl::ValueArray<uint8_t> &b,
                                  uint32_t &out_changed,
                                  uint32_t &out_brightened,
                                  uint32_t &out_darkened)
    {
        out_changed = 0;
        out_brightened = 0;
        out_darkened = 0;

        if (a.size() != b.size() || a.size() % 3 != 0)
            return;

        for (size_t i = 0; i < a.size(); i += 3)
        {
            const int ar = a[i], ag = a[i + 1], ab = a[i + 2];
            const int br = b[i], bg = b[i + 1], bb = b[i + 2];

            if (std::abs(br - ar) >= kColorDeltaChan ||
                std::abs(bg - ag) >= kColorDeltaChan ||
                std::abs(bb - ab) >= kColorDeltaChan)
                ++out_changed;

            const int a_brightness = ar + ag + ab;
            const int b_brightness = br + bg + bb;
            if (b_brightness - a_brightness >= kBrightnessDelta)
                ++out_brightened;
            else if (a_brightness - b_brightness >= kBrightnessDelta)
                ++out_darkened;
        }
    }

public:
    bool InitMaterial()
    {
        const ::hgl::mtl::MaterialRecipe *alpha_loaded = GetRecipe("rcp:pack(res):asset/recipe/Examples/Shadow/AlphaTestShadow.Lit");
        const ::hgl::mtl::MaterialRecipe *ground_loaded = GetRecipe("rcp:pack(res):asset/recipe/Examples/Shadow/AlphaTestShadow.Ground");
        if (!alpha_loaded || !ground_loaded)
            return false;
        alpha_recipe = *alpha_loaded;

        if (!GetMaterialDataBinding(MATERIAL_DATA_URI, MATERIAL_DATA_ROW, material_accessor))
            return false;

        alpha_recipe.material_ssbo_binding = material_accessor;
        if (!alpha_recipe.material_ssbo_binding.IsValid())
            return false;

        // 纹理随配方一起来：base_color 在 Lit / Ground 各自的文件里声明。
        // 采样器由 Bindless 预设统一管理，材质侧不再持有 Sampler。

        // 地面用同一 Lit 定义但不带 alpha_test——实心渲染，影子判读不被
        // 地面自身的镂空干扰。
        ground_recipe = *ground_loaded;

        return true;
    }

    bool InitGeometryBufferPool()
    {
        auto *geometry_manager = GetManager<GeometryManager>();
        if (!geometry_manager)
            return false;

        // 借用设备级共享顶点池：关闭时先清几何资产，再由 GeometryManager 释放池。
        pool = geometry_manager->CreateGeometryBufferPool(
            CreateStandardTextureArrayGeometryVertexFormat());
        if (!pool || !pool->Init(HGL_SIZE_1MB * 2, HGL_SIZE_1MB * 2, IndexType::U32))
            return false;

        return true;
    }

    bool CreateGeometries()
    {
        using namespace inline_geometry;

        // 共享顶点池：两个几何写进同一个 GeometryBufferPool
        GeometryCreater pc(pool);
        SharedCreaterScope scope(GetGeometryAssetRegistry(), &pc);

        cube_geometry = GetGeometry("geo:builtin:cube");
        ground_geometry = GetGeometry("geo:builtin:plane_square");

        if (!cube_geometry || !ground_geometry)
            return false;

        ground_primitive = PrimitiveAsset(ground_geometry, &ground_recipe, PrimitiveType::Triangles);
        cube_primitive = PrimitiveAsset(cube_geometry, &alpha_recipe, PrimitiveType::Triangles);
        return ground_primitive.IsValid() && cube_primitive.IsValid();
    }

    bool CreateScene()
    {
        // 地面：不投射阴影（规范化声明，防自遮挡）
        {
            Entity *e = ecs_context->CreateEntity<Entity>("Ground");
            ground_transform = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(e->GetEntityID(), Mobility::Static));
            ground_transform.SetLocalScale(glm::vec3(40.0f));

            auto shadow = e->AddComponent<ShadowProxy>();
            shadow->SetCastShadow(false);
            ground_shadow = shadow;   // D3 契约：运行期拨 receive_shadow / bias_multiplier

            auto prim = e->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(e);
            hgl::ecs::MaterialData *material_data_comp = e->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(e);
            prim->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(prim->GetOwnerID())->SetPrimitiveAsset(&ground_primitive);
            // 纹理已由配方声明（ground_recipe 的 base_color = 纯白数组），实体端不再重复绑定
            material_data_comp->SetDataResource(material_accessor);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删
        }

        // CubeA：绑 opacity_mask → 影子应镂空
        // CubeB：不绑 opacity_mask → fallback 1.0 → 影子应实心（对照）
        // 悬空 z=2.6 使影子与本体在地面分离；两 cube 沿 x 并排便于同屏对比
        //
        // DIAG: ATS_ONLY_MASKED=1 只留 MaskedCube——区分"单物体链路问题"
        // 与"同 batch 双物体行交互问题"。
        only_masked = []()
        {
            const char *v = getenv("ATS_ONLY_MASKED");
            return v && v[0] == '1';
        }();
        const bool bind_opacity[2] = { true, false };
        const char *names[2] = { "MaskedCube", "FallbackCube" };

        for (uint32_t i = 0; i < (only_masked ? 1u : 2u); ++i)
        {
            Entity *e = ecs_context->CreateEntity<Entity>(names[i]);

            // Movable：进 CSM 0 动态层（每帧全量重绘），验证不受静态缓存影响
            auto tf = ecs_context->Spatial().GetTransform(ecs_context->Spatial().CreateTransform(e->GetEntityID(), Mobility::Movable));
            tf.SetLocalPosition(glm::vec3(i == 0 ? -1.6f : 1.6f, 0.0f, 2.6f));
            tf.SetLocalScale(glm::vec3(2.0f));

            auto prim = e->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(e);
            hgl::ecs::MaterialData *material_data_comp = e->GetContextAs<hgl::ecs::ECSContext>()->RenderData().GetOrCreateMaterialData(e);
            prim->GetOwner()->GetContextAs<hgl::ecs::ECSContext>()->GetOrCreateGeometryData(prim->GetOwnerID())->SetPrimitiveAsset(&cube_primitive);

            // CubeA 额外绑 opacity_mask（影子镂空）；CubeB 不绑 ⇒ fallback 1.0 ⇒ 影子实心。
            // 差别只在配方上，所以挂一份配方覆盖，实体端不再出现纹理授权。
            if (bind_opacity[i])
            {
                const ::hgl::mtl::MaterialRecipe *masked_loaded = GetRecipe("rcp:pack(res):asset/recipe/Examples/Shadow/AlphaTestShadow.LitMasked");
                if (!masked_loaded)
                    return false;

                ::hgl::mtl::MaterialRecipe masked_recipe = *masked_loaded;

                // 配方只带纹理与渲染状态，材质数据行仍要按本块绑一次
                masked_recipe.material_ssbo_binding = material_accessor;

                material_data_comp->SetRecipe(masked_recipe);
            }

            material_data_comp->SetDataResource(material_accessor);
            // [A5a] 可见性真值已收敛到实体级（默认即可见）：原组件级 SetVisible(true) 等义调用已删
        }

        return true;
    }

    bool SetupCameras()
    {
        if (!ecs_context->EnsureCameraSystem())
            return false;

        auto camera_entity = ecs_context->CreateEntity<Entity>("MainCamera");
        // 相机 = **世界级资源**：经世界访问器创建/取回（实体只是宿主），不直取组件
        auto *main_camera = ecs_context->GetOrCreateCamera(camera_entity);
        main_camera->is_main_camera = true;
        main_camera->control_mode = CameraControlMode::LookAt;
        main_camera->position = math::Vector3f(0.0f, -7.5f, 5.5f);
        main_camera->target = math::Vector3f(0.0f, 0.0f, 1.2f);
        main_camera->world_up = math::Vector3f(0.0f, 0.0f, 1.0f);
        main_camera->yaw = 90.0f;    // 朝 +y（与 position/target 一致）
        main_camera->pitch = -22.0f; // 俯视：影子投在视野内地面上
        main_camera->fov = 55.0f;
        main_camera->near_plane = 0.1f;
        main_camera->far_plane = 200.0f;
        return true;
    }

    bool InitCSMTargets()
    {
        scene::CascadedShadowConfig cfg;
        cfg.cascade_count = 2;
        cfg.split_distances[0] = 20.0f;
        cfg.split_distances[1] = 40.0f;
        cfg.max_distance = 40.0f;
        cfg.use_custom_splits = true;
        cfg.c0_dynamic_overlay = true;   // C0 动态层（两 cube 所在），C1 静态层（仅地面）
        cfg.shadow_map_size = static_cast<float>(kShadowMapSize);
        cfg.caster_depth_margin = 30.0f;
        cfg.bias_world = -0.10f;
        cfg.normal_offset_world = 0.0f;  // 关闭法线偏移：排除干扰，镂空纯由 alpha 决定
        cfg.pcf_radius = 1.0f;           // 小半径：镂空图案尽量锐利
        cfg.darkness = 0.15f;

        return main_light_shadow_system->EnableMainLightShadow(cfg, kShadowMapSize);
    }

public:
    const bool IsDestroy() const override
    {
        return bounded_run_.ShouldExit() || WorkObject::IsDestroy();
    }

    void Tick(double delta) override
    {
        bounded_run_.TickFrame();
        WorkObject::Tick(delta);

        // ── 帧摘要自检（A6-d 判据重建；共用件 example/Shared/FrameDigest.h）──────────────
        // ⚠ 判据必须钉在**确定的帧**上：本示例的读回是**契约门控**的（不像六台架每帧都读，
        //   `SetInFrameReadbackHook` 只在契约读回时触发）⇒ 按"第几次触发"计数会随时序漂移，
        //   实测同一份代码两次跑给出不同摘要（0x21AB… vs 0xF4AE…），把偶发差异误报成回归。
        //   故锚到**与它自己的 D1/D3 契约同一帧（第 45 帧）**——`Tick` 一帧一次，故下面的
        //   计数即帧号；该帧的 readback 一定会发生，内容也稳定（契约本身就建立在帧间稳定上）。
        // `ATS_DIGEST=1` ⇒ 第 45 帧读回颜色靶比对常量（PASS 退 0 / FAIL 退 1）；
        // `FRAMEDIGEST_PERFRAME=N` ⇒ 逐帧打摘要、N 帧后按"所有帧一致"收尾。
        // 与 `ATS_SELFCHECK=1`（示例自身的 D1/D3 契约判读）**分开**：两者互不劫持。
        {
            static const bool s_digest   = (getenv("ATS_DIGEST") != nullptr);
            static const bool s_perframe = (getenv("FRAMEDIGEST_PERFRAME") != nullptr);
            static uint32_t   s_frame = 0;

            static constexpr uint32_t kSelfW           = 1280;
            static constexpr uint32_t kSelfH           = 720;
            static constexpr uint32_t kSelfMinDistinct = 2;
            static constexpr uint64_t kSelfFNV         = 0x7E3E43A9365E4A13ull;   // 第 45 帧实测（三次连跑一致）

            // 第 45 帧 = 本示例 D1/D3 契约所在的帧 ⇒ readback 必然发生、内容稳定。
            if ((s_digest || s_perframe) && ++s_frame == 45)
            {
                auto * rt = dynamic_cast<::hgl::render::vulkan::SwapchainRenderTarget *>( ecs_context ? ecs_context->Environment().GetRenderTarget() : nullptr );
                if (!rt)
                {
                    printf("[ATSSELF] no swapchain RT\n");
                    hgl::app::RequestAppExit(2);
                    return;
                }

                ulre_example::FrameDigest expect;
                expect.width                = kSelfW;
                expect.height               = kSelfH;
                expect.distinct_byte_values = kSelfMinDistinct;
                expect.fnv1a64              = kSelfFNV;

                ulre_example::InstallFrameDigestHook(rt, expect, "ATSSELF");
            }
        }

        // 深度图直接读回取证（第 45 帧，一次性）+ D1 契约自判
        if (!depth_dumped)
        {
            static int dump_frame = 0;
            if (++dump_frame >= 45)
            {
                depth_dumped = true;

                for (uint32_t c = 0; c < 2; ++c)
                {
                    auto *rt = main_light_shadow_system->GetCascadeRenderTarget(c);
                    if (!rt)
                        continue;

                    const AnsiString fn = AnsiString("cascade_depth_c") +
                        AnsiString::numberOf(c);

                    DepthFillStats masked, fallback;
                    const bool dumped = DumpCascadeDepth(rt, fn.c_str(), &masked, &fallback);

                    // D1 契约只判 c0：动态层含两个 cube（棋盘镂空 + 无 mask 实心）；
                    // c1 静态层在本场景无 caster（实测全空），判它无意义。
                    if (c != 0)
                        continue;

                    contract_done = true;

                    if (!dumped)
                    {
                        GLogError(u8"[D1-CONTRACT] c0 FAIL: 深度图读回失败");
                    }
                    else
                    {
                        contract_ok = !masked.empty && masked.filled >= 100
                                   && masked.ratio >= kMaskedFillMin && masked.ratio <= kMaskedFillMax
                                   && (only_masked || (!fallback.empty && fallback.filled >= 100
                                                      && fallback.ratio >= kSolidFillMin));
                        GLogInfo(u8"[D1-CONTRACT] c0 %s: MaskedCube %.1f%% (%u px), FallbackCube %.1f%% (%u px)%s",
                                 contract_ok ? "PASS" : "FAIL",
                                 masked.ratio * 100.0f, masked.filled,
                                 fallback.ratio * 100.0f, fallback.filled,
                                 only_masked ? " (single masked)" : "");
                    }
                }

                if (g_selfcheck)
                {
                    // 自检模式不再立即退出：D1 结果记录后转入 D3 相位
                    //（接收侧旋钮端到端验证），最终由 D3 相位统一给出退出码。
                    GLogInfo(u8"[D1-CONTRACT] c0: %s（自检将在 D3 相位结束后退出）",
                             contract_ok ? "PASS" : "FAIL");
                }
            }
        }

        // ── D3 契约：接收侧旋钮（receive_shadow / bias_multiplier）端到端相位 ──
        // 三帧各读回一次颜色，**逐像素**与基准帧比较。相机与场景静止，除被改动的
        // 旋钮外逐帧一致（对照组 ATS_D3_NOKNOB=1 实测逐像素相同）→ 差值只能来自
        // 该旋钮；判据用"是否变红"而非亮度，理由见文件头常量处的注释。
        //   A（基准）  ：地面 ShadowProxy 默认值（接收 + 倍率 1.0）
        //   B（不接收）：SetReceiveShadow(false) → 地面上的影子应整体消失
        //                （影子区域大面积由"灰蓝"变回"红地面"）
        //   C（倍率无关）：SetReceiveShadow(true) + SetBiasMultiplier(1000×) →
        //                偏差被放大 1000 倍，影子必然改变（证明倍率进入了偏差计算）
        //
        // 读回一律走帧内窗口（RequestColorDump → 钩子在「本帧提交后、present 前」执行）：
        // 交换链颜色图只在那个窗口里可访问，帧外读回是真 VUID。因此请求帧 = 读到的渲染帧，
        // 帧号口径比"Tick 里直接读"的旧实现整体前移一帧（旧实现 Tick 帧 N 读到的是渲染帧 N-1）：
        //   A 请求于帧 1（读渲染 1）、B 请求于帧 3（读渲染 3，旋钮在帧 2 拨下）、
        //   C 请求于帧 7（读渲染 7，旋钮在帧 5 拨下）、帧 8 结算。
        if (g_selfcheck && depth_dumped && !d3_done)
        {
            ++d3_frame;

            auto *main_rt = ecs_context ? ecs_context->Environment().GetRenderTarget() : nullptr;
            d3_noknob = g_d3_noknob;

            if (d3_frame == 1)
            {
                RequestColorDump(main_rt, "ats_d3_A_receive_on", &d3_rgb8[0]);
            }
            else if (d3_frame == 2)
            {
                // ATS_D3_NOKNOB=1：对照组——三帧都读回、但**什么都不改**。
                // 用来测"读回+对比"这条链自身的噪声底：若三帧仍逐像素相同，
                // 则后续任何差异都只能来自旋钮；若不同，则读回不可信（换帧缓冲/
                // 与渲染竞争），必须先把工具修好再看结论。
                if (ground_shadow && !d3_noknob)
                {
                    ground_shadow->SetReceiveShadow(false);
                    GLogInfo(u8"[D3-ROW] 地面 receive_shadow -> %d, bias_multiplier = %.6f",
                             ground_shadow->CanReceiveShadow() ? 1 : 0,
                             ground_shadow->GetBiasMultiplier());
                }
            }
            else if (d3_frame == 3)
            {
                RequestColorDump(main_rt, "ats_d3_B_receive_off", &d3_rgb8[1]);
            }
            else if (d3_frame == 5)
            {
                if (ground_shadow && !d3_noknob)
                {
                    // 极端倍率（1000×）：本场景地面**不自投影**（例子里显式
                    // SetCastShadow(false)），静态级联里没有地面自身，因此
                    // "倍率调小 → acne 重现"这条观察在这里不存在。改用极端倍率
                    // 证明倍率确实进入了偏差计算——死旋钮的像素变化恒为 0，
                    // 而对照组(ATS_D3_NOKNOB=1)实测就是 0。
                    ground_shadow->SetReceiveShadow(true);
                    ground_shadow->SetBiasMultiplier(1000.0f);
                    GLogInfo(u8"[D3-ROW] 地面 receive_shadow -> %d, bias_multiplier = %.6f",
                             ground_shadow->CanReceiveShadow() ? 1 : 0,
                             ground_shadow->GetBiasMultiplier());
                }
            }
            else if (d3_frame == 7)
            {
                RequestColorDump(main_rt, "ats_d3_C_bias_x1000", &d3_rgb8[2]);
            }
            else if (d3_frame == 8)
            {
                d3_done = true;

                // 帧内读回是否**真的发生**：钩子只在提交成功的帧执行，任何一侧缺失都必须显式判负
                // ——三个空缓冲逐像素对比会算出 0 差异，把"读回没发生"伪装成 PASS。
                const bool d3_dumped = !d3_rgb8[0].empty()
                                    && !d3_rgb8[1].empty()
                                    && !d3_rgb8[2].empty();

                if (!d3_dumped)
                    GLogError(u8"[D3-CONTRACT] 帧内读回不完整（A/B/C 有效大小 %zu/%zu/%zu）"
                              u8"——交换链颜色读回未发生，本相位结论无效",
                              d3_rgb8[0].size(), d3_rgb8[1].size(), d3_rgb8[2].size());

                // 对照组（ATS_D3_NOKNOB=1）：三帧都读回、但一个旋钮都不拨。
                // 它自己也是断言：外观变化必须为 0——否则"读回+对比"这条链有噪声，
                // 后面任何旋钮差异都不能单独归因给旋钮。此处退出码 0 = 工具可信。
                if (d3_noknob)
                {
                    uint32_t c_ab = 0, bright_ab = 0, dark_ab = 0;
                    uint32_t c_ac = 0, bright_ac = 0, dark_ac = 0;
                    CompareAppearance(d3_rgb8[0], d3_rgb8[1], c_ab, bright_ab, dark_ab);
                    CompareAppearance(d3_rgb8[0], d3_rgb8[2], c_ac, bright_ac, dark_ac);
                    const bool clean = d3_dumped && (c_ab + c_ac) == 0;
                    GLogInfo(u8"[D3-CONTRACT] 对照组(ATS_D3_NOKNOB=1) 噪声底 %s: "
                             u8"逐像素外观变化 %u px（A→B %u / A→C %u，期望 0）",
                             clean ? "PASS" : "FAIL", c_ab + c_ac, c_ab, c_ac);
                    const bool ok = clean && contract_done && contract_ok;
                    GLogInfo(u8"[D3-CONTRACT] selfcheck: %s (control, exit %d)",
                             ok ? "PASS" : "FAIL", ok ? 0 : 1);
                    hgl::app::RequestAppExit(ok ? 0 : 1);
                    return;
                }

                uint32_t changed = 0, brightened = 0, darkened = 0;
                CompareAppearance(d3_rgb8[0], d3_rgb8[1], changed, brightened, darkened);
                d3_receive_ok = (brightened >= kD3ReceiveMinBrightenedPixels)
                             && (darkened <= brightened / 4);

                uint32_t bias_changed = 0, bias_brightened = 0, bias_darkened = 0;
                CompareAppearance(d3_rgb8[0], d3_rgb8[2], bias_changed, bias_brightened, bias_darkened);
                d3_bias_ok = (bias_changed >= kD3BiasMinChangedPixels);

                // 三次读回两两完全一致 ⇒ 更可能是读回本身失败（布局/同步），
                // 而不是"旋钮无效"——单独报出来，避免把工具问题当成引擎结论。
                if (d3_dumped && (changed + bias_changed) == 0)
                    GLogError(u8"[D3-CONTRACT] 三帧读回两两逐像素相同——请先确认颜色读回"
                              u8"（帧内窗口 + PRESENT_SRC→TRANSFER_SRC）是否真的取到了画面，再看旋钮；"
                              u8"若本来就是对照组(ATS_D3_NOKNOB=1)，0 变化正是预期");

                GLogInfo(u8"[D3-CONTRACT] receive_shadow %s: 关掉后变亮 %u px / 变暗 %u px"
                         u8"（同帧外观变化共 %u px；期望变亮 >= %u 且反向 <= 变亮/4）",
                         d3_receive_ok ? "PASS" : "FAIL", brightened, darkened, changed,
                         kD3ReceiveMinBrightenedPixels);
                GLogInfo(u8"[D3-CONTRACT] bias_multiplier %s: 倍率×1000 后外观变化 %u px"
                         u8"（变亮 %u / 变暗 %u；期望 >= %u，方向随 bias 符号而定）",
                         d3_bias_ok ? "PASS" : "FAIL", bias_changed, bias_brightened, bias_darkened,
                         kD3BiasMinChangedPixels);

                // 行池写入契约：任何 CommitRow 被拒都说明「写入没到 GPU」。
                // 这类故障不会让画面崩，只会让数据悄悄不对（相机行错位就是这么来的）。
                auto *ssbo_registry = GetManager<GlobalSSBOBufferRegistry>();
                const uint64_t commit_rejects = ssbo_registry ? ssbo_registry->GetCommitRejectCount() : 0;
                const bool d4_commit_ok = (commit_rejects == 0);

                GLogInfo(u8"[D4-CONTRACT] 行池写入 %s: CommitRow 拒绝 %llu 次（期望 0）",
                         d4_commit_ok ? "PASS" : "FAIL",
                         static_cast<unsigned long long>(commit_rejects));

                const bool ok = contract_done && contract_ok
                             && d3_dumped && d3_receive_ok && d3_bias_ok
                             && d4_commit_ok;
                GLogInfo(u8"[D3-CONTRACT] selfcheck: %s (exit %d)",
                         ok ? "PASS" : "FAIL", ok ? 0 : 1);
                hgl::app::RequestAppExit(ok ? 0 : 1);
                return;
            }
        }
    }

    bool Init() override
    {
        SetClearColor(Color4f(0.12f, 0.12f, 0.14f, 1.0f));

        ecs_context = GetECSContext();
        if (!ecs_context)
            return false;

        ecs_context->Runner().SetScenePipelineMode(ScenePipelineMode::StandardLitCSM);

        light_system = ecs_context->GetSystem<LightSystem>();
        if (!light_system)
            light_system = ecs_context->RegisterSystem<LightSystem>();
        main_light_shadow_system = ecs_context->GetSystem<MainLightShadowSystem>();
        if (!main_light_shadow_system)
            main_light_shadow_system = ecs_context->RegisterSystem<MainLightShadowSystem>();
        if (!light_system)
            return false;

        // 10:00 模型给出方向 + 颜色 + 强度。
        // ⚠ 迁移保真：旧代码在手写方向**之后**调 `sky.SetTime(10,0,0)` ⇒ 手写的
        // (0.4,0.5,0.76) 当场被模型方向覆盖、从未生效（死代码，本批一并删）。
        light_system->SetMainLightTime(10, 0, 0);

        if (!InitGeometryBufferPool())
            return false;
        if (!InitMaterial())
            return false;
        if (!CreateGeometries())
            return false;
        if (!InitCSMTargets())
            return false;
        if (!CreateScene())
            return false;
        if (!SetupCameras())
            return false;

        GLogInfo(u8"=== AlphaTestShadow initialized (2 cubes: masked + fallback-opaque) ===");
        GLogInfo(u8"预期: MaskedCube 本体及影子=棋盘镂空, FallbackCube 本体及影子=实心");
        GLogInfo(u8"D1 契约: 第 45 帧分别判读遮罩及实心阴影的包围盒填充率; "
                 u8"设 ATS_SELFCHECK=1 或加 --selfcheck 则按契约退出码结束(0=PASS/1=FAIL)");
        return true;
    }
};

int os_main(int argc, os_char **argv)
{
    // D1 契约自检：ATS_SELFCHECK=1（或命令行 --selfcheck）→ 第 45 帧深度图判读后
    // 按契约退出码结束进程（0=通过 / 1=失败），便于脚本化回归；不带则保持交互，
    // 供人工看图。
    if (const char *env = std::getenv("ATS_SELFCHECK"))
        g_selfcheck = (env[0] != '\0' && env[0] != '0');

    for (int i = 1; i < argc; ++i)
        if (argv[i] && OSString(argv[i]) == OSString(OS_TEXT("--selfcheck")))
            g_selfcheck = true;

    // D3 对照组：照常读回三帧颜色，但不拨任何旋钮——用于确认"读回+逐像素对比"
    // 这条链的噪声底为 0（三帧逐像素相同），否则任何差异都不能归因于旋钮。
    if (const char *env = std::getenv("ATS_D3_NOKNOB"))
        g_d3_noknob = (env[0] != '\0' && env[0] != '0');

    return RunFramework<AlphaTestShadowApp>(
        OS_TEXT("Alpha Test Shadow (masked vs fallback-opaque cascade shadow)"),
        argc, argv, 1280, 720);
}
