#pragma once

#include<hgl/color/Color4f.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/render/vulkan/VKBindlessTextureManager.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include <cstdint>

namespace hgl::scene::render
{
    /// Owns the two independent card-shadow partition targets:
    /// Layer1 and Layer2 each have a D32F depth attachment and an RGBA32F owner
    /// attachment (four exact 16-bit chunks).  Targets and their attachment
    /// textures are owned by RenderTargetManager/TextureManager; this object
    /// only holds creation stewardship plus bindless view handles.
    class CardShadowLayerTargets
    {
        RenderTargetOwnership targets_[2];
        uint32_t depth_handles_[2]{};
        uint32_t owner_handles_[2]{};
        uint32_t width_ = 0u;
        uint32_t height_ = 0u;

    public:
        CardShadowLayerTargets() = default;
        CardShadowLayerTargets(const CardShadowLayerTargets &) = delete;
        CardShadowLayerTargets &operator=(const CardShadowLayerTargets &) = delete;
        ~CardShadowLayerTargets() { Reset(); }

        void Reset()
        {
            for (uint32_t i = 0u; i < 2u; ++i)
            {
                depth_handles_[i] = 0u;
                owner_handles_[i] = 0u;
                targets_[i].reset();
            }
            width_ = height_ = 0u;
        }

        bool Create(GraphicsContext *gc,
                    uint32_t width,
                    uint32_t height,
                    const AnsiString &name_prefix)
        {
            Reset();
            if (!gc || width == 0u || height == 0u)
                return false;

            auto *rtm = gc->GetRenderTargetManager();
            auto *btm = gc->GetBindlessTextureManager();
            if (!rtm || !btm)
                return false;

            for (uint32_t i = 0u; i < 2u; ++i)
            {
                RenderTargetDesc desc = RenderTargetDesc::OffscreenColorDepth(
                    width, height,
                    name_prefix + ":CardLayer" + AnsiString::numberOf(i + 1u),
                    PF_D32F);
                desc.color_formats.Add(PF_RGBA32F);
                desc.clear_color = Color4f(0.0f, 0.0f, 0.0f, 0.0f);
                desc.resizable = false;
                targets_[i] = rtm->Create(desc);
                if (!targets_[i].get())
                {
                    Reset();
                    return false;
                }
            }

            for (uint32_t i = 0u; i < 2u; ++i)
            {
                ::hgl::render::vulkan::IRenderTarget *rt = targets_[i].get();
                auto *owner = rt->GetColorTexture(0);
                auto *depth = rt->GetDepthTexture();
                if (!owner || !depth)
                {
                    Reset();
                    return false;
                }
                owner_handles_[i] = btm->RegisterTexture(owner);
                depth_handles_[i] = btm->RegisterTexture(depth);
                if (owner_handles_[i] == 0u || depth_handles_[i] == 0u)
                {
                    Reset();
                    return false;
                }
            }

            width_ = width;
            height_ = height;
            return true;
        }

        bool IsValid() const
        {
            return targets_[0].get() && targets_[1].get()
                && owner_handles_[0] != 0u && owner_handles_[1] != 0u
                && depth_handles_[0] != 0u && depth_handles_[1] != 0u;
        }

        uint32_t GetWidth() const { return width_; }
        uint32_t GetHeight() const { return height_; }

        ::hgl::render::vulkan::IRenderTarget *GetTarget(uint32_t layer) const
        {
            return (layer == 1u || layer == 2u) ? targets_[layer - 1u].get() : nullptr;
        }

        uint32_t GetOwnerHandle(uint32_t layer) const
        {
            return (layer == 1u || layer == 2u) ? owner_handles_[layer - 1u] : 0u;
        }

        uint32_t GetDepthHandle(uint32_t layer) const
        {
            return (layer == 1u || layer == 2u) ? depth_handles_[layer - 1u] : 0u;
        }

        ::hgl::render::vulkan::Texture2D *GetOwnerTexture(uint32_t layer) const
        {
            ::hgl::render::vulkan::IRenderTarget *rt = GetTarget(layer);
            return rt ? rt->GetColorTexture(0) : nullptr;
        }

        ::hgl::render::vulkan::Texture2D *GetDepthTexture(uint32_t layer) const
        {
            ::hgl::render::vulkan::IRenderTarget *rt = GetTarget(layer);
            return rt ? rt->GetDepthTexture() : nullptr;
        }
    };
}
