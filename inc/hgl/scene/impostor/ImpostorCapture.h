#pragma once

#include<hgl/scene/impostor/ImpostorTypes.h>
#include<hgl/scene/impostor/ImpostorViews.h>
#include<hgl/scene/ssbo/GlobalSSBOTypes.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/type/String.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ManagedArray.h>
#include<hgl/type/ValueArray.h>
#include<hgl/core/ResourceHandle.h>
#include<hgl/core/ResourceHolderRights.h>
#include<glm/glm.hpp>

namespace hgl::scene
{
    class Geometry;
    class GraphicsContext;
}

namespace hgl::render::vulkan
{
    class Texture2DArray;
}

namespace hgl::scene::impostor
{
    struct ImpostorChannelImage
    {
        uint32_t width = 0u;
        uint32_t height = 0u;
        ValueArray<uint8_t> rgba;

        bool IsValid() const { return width > 0u && height > 0u && rgba.GetCount() == static_cast<int>(width * height * 4u); }
    };

    struct ImpostorCaptureData
    {
        ImpostorGenerateSpec spec;
        ImpostorViewLayout layout;
        ValueArray<ImpostorViewFraming> framings;
        ManagedArray<ImpostorChannelImage> channels;
        AnsiString model_uri;
        AnsiString resolved_model_path;

        int GetViewCount() const { return layout.views.GetCount(); }
        bool HasChannel(const ImpostorChannel channel) const
        {
            const int idx = static_cast<int>(channel);
            const int n = layout.views.GetCount();
            if (n <= 0 || idx < 0 || idx >= static_cast<int>(kImpostorChannelCount) || channels.GetCount() < (idx + 1) * n)
                return false;
            for (int i = 0; i < n; ++i)
                if (!channels[idx * n + i] || !channels[idx * n + i]->IsValid())
                    return false;
            return true;
        }
        ImpostorChannelImage *GetChannel(const ImpostorChannel channel, const uint32_t layer)
        {
            const int n = layout.views.GetCount();
            const int idx = static_cast<int>(channel) * n + static_cast<int>(layer);
            if (n <= 0 || layer >= static_cast<uint32_t>(n) || idx < 0 || idx >= channels.GetCount())
                return nullptr;
            ImpostorChannelImage *img = channels[idx];
            return img && img->IsValid() ? img : nullptr;
        }
        const ImpostorChannelImage *GetChannel(const ImpostorChannel channel, const uint32_t layer) const
        {
            const int n = layout.views.GetCount();
            const int idx = static_cast<int>(channel) * n + static_cast<int>(layer);
            if (n <= 0 || layer >= static_cast<uint32_t>(n) || idx < 0 || idx >= channels.GetCount())
                return nullptr;
            const ImpostorChannelImage *img = channels[idx];
            return img && img->IsValid() ? img : nullptr;
        }
    };

    inline bool InitializeImpostorCaptureData(const ImpostorGenerateSpec &spec,
                                              ImpostorViewLayout &layout,
                                              ImpostorCaptureData &out)
    {
        out = ImpostorCaptureData();
        out.spec = spec;
        if (!BuildImpostorViewLayout(spec.views, layout))
            return false;
        out.layout = layout;
        out.framings.Reserve(layout.views.GetCount());
        const int n = layout.views.GetCount();
        out.channels.Reserve(static_cast<int>(kImpostorChannelCount) * n);
        for (int c = 0; c < static_cast<int>(kImpostorChannelCount); ++c)
            for (int i = 0; i < n; ++i)
            {
                const ImpostorChannel channel = static_cast<ImpostorChannel>(c);
                bool enabled = channel == ImpostorChannel::ShadedColor || channel == ImpostorChannel::Depth;
                if (spec.mode == ImpostorMaterialMode::PBRSurface && channel != ImpostorChannel::Depth)
                    enabled = true;
                if (channel == ImpostorChannel::Depth)
                    enabled = spec.depth == ImpostorDepthEncoding::Unorm8;
                ImpostorChannelImage *img = out.channels.Create();
                if (enabled)
                {
                    img->width = spec.width;
                    img->height = spec.height;
                    img->rgba.Resize(static_cast<int>(spec.width * spec.height * 4u));
                }
            }
        return true;
    }

    struct ImpostorCaptureProxy
    {
        /// 可选受管来源。非空时几何经注册表份额解析，可安全跨越捕获作业的多帧生命周期。
        PrimitiveHandle primitive_handle;
        ResourceHolderShare<PrimitiveAssetTag> primitive_share;
        /// 显式来源版本（材质/姿态/内容变化须更新）；相同版本才允许跨作业共享。
        AnsiString source_identity;
        /// 同步调用方的非拥有指针；仅适用于在捕获期间保证存活的自主构建测试或场景。
        /// ECS 路径使用受管句柄和份额，禁止把临时 BorrowPrimitiveAsset 结果存进这里。
        scene::Geometry *geometry = nullptr;
        mtl::MaterialRecipe recipe;
        scene::GlobalSSBOBinding material_binding;
        glm::mat4 world_matrix{ 1.0f };
    };

    class ImpostorCaptureScratchPool final
    {
    public:
        explicit ImpostorCaptureScratchPool(GraphicsContext *gc);
        ~ImpostorCaptureScratchPool();

        ImpostorCaptureScratchPool(const ImpostorCaptureScratchPool &) = delete;
        ImpostorCaptureScratchPool &operator=(const ImpostorCaptureScratchPool &) = delete;

        void Clear();
        uint32_t GetCachedTargetCount() const;
        uint32_t GetCachedPipelineCount() const;

    private:
        friend class ImpostorCaptureRenderer;
        struct Impl;
        mutable AutoDelete<Impl> impl_;
    };

    class ImpostorCaptureRenderer
    {
    public:
        explicit ImpostorCaptureRenderer(GraphicsContext *gc,
                                         ImpostorCaptureScratchPool *pool = nullptr);
        ~ImpostorCaptureRenderer();

        ImpostorCaptureRenderer(const ImpostorCaptureRenderer &) = delete;
        ImpostorCaptureRenderer &operator=(const ImpostorCaptureRenderer &) = delete;

        bool Initialize(const ImpostorGenerateSpec &spec,
                        const AnsiString &model_uri,
                        ImpostorStatusReason *out_reason = nullptr);

        /// 直接从调用方提供的静态渲染代理列表初始化捕获（支持 ECS 实体子树 / Prefab
        /// 组合体及指定静态姿态网格，不强制要求外部 `.model` 文件）。
        bool InitializeFromProxies(const ImpostorGenerateSpec &spec,
                                   const ImpostorCaptureProxy *proxies,
                                   uint32_t proxy_count,
                                   ImpostorStatusReason *out_reason = nullptr);
        bool InitializeFromProxies(const ImpostorGenerateSpec &spec,
                                   const ManagedArray<ImpostorCaptureProxy> &proxies,
                                   ImpostorStatusReason *out_reason = nullptr);

        bool IsInitialized() const;
        int GetViewCount() const;
        bool GetView(const uint32_t layer, ImpostorCaptureView &out) const;
        bool GetFraming(const uint32_t layer, ImpostorViewFraming &out) const;
        const ImpostorBounds &GetBounds() const;
        const AnsiString &GetResolvedModelPath() const;

        /// Capture/refresh one view's channels into `data`. The caller owns `data` and
        /// may call this incrementally from a frame-driven job. Only a complete
        /// allocation over all views is publishable by the job layer.
        bool CaptureView(const uint32_t layer,
                         ImpostorCaptureData &data,
                         ImpostorStatusReason *out_reason = nullptr);

        bool CaptureAll(ImpostorCaptureData &out,
                        ImpostorStatusReason *out_reason = nullptr);

        /// 实时快照用的纯 GPU/VRAM 路径：渲染一个视角后，由 compute shader
        /// 一次性把该视角全部所需通道按 spec.channel_formats 转换，并直接写入
        /// `channels[ImpostorChannel]` 的 `layer` 层。全程不回读或上传像素，
        /// 不产生 .Tex2D 文件；`channels` 由调用方预先创建。
        bool CaptureViewToTextures(const uint32_t layer,
                                   ::hgl::render::vulkan::Texture2DArray *const *channels,
                                   ImpostorStatusReason *out_reason = nullptr);

        enum class AsyncPollStatus : uint8_t
        {
            Pending = 0,
            Ready = 1,
            Failed = 2,
        };

        /// Submit one view's render without waiting for its queue fence.
        /// Completion is polled via PollCaptureViewToTextures; the GPU convert and
        /// texture-queue publish remain a synchronous fallback at completion time.
        bool StartCaptureViewToTextures(const uint32_t layer,
                                        ::hgl::render::vulkan::Texture2DArray *const *channels,
                                        ImpostorStatusReason *out_reason = nullptr);
        AsyncPollStatus PollCaptureViewToTextures(ImpostorStatusReason *out_reason = nullptr);
        bool HasPendingCaptureView() const;

    private:
        struct Impl;
        mutable AutoDelete<Impl> impl_;
    };
}
