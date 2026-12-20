#include<hgl/scene/impostor/ImpostorSourceInput.h>

#include<cmath>

namespace hgl::scene::impostor
{
    namespace
    {
        bool IsValidOutputFormat(const ImpostorChannel channel,
                                 const ImpostorOutputFormat format,
                                 const uint32_t width)
        {
            switch (format)
            {
            case ImpostorOutputFormat::RGBA8UN:
                return true;
            case ImpostorOutputFormat::RGB5A1:
                return (width & 1u) == 0u;
            case ImpostorOutputFormat::R8UN:
                return channel == ImpostorChannel::Depth && (width & 3u) == 0u;
            default:
                return false;
            }
        }
    }

    bool ValidateImpostorGenerateSpecInput(const ImpostorGenerateSpec &spec)
    {
        if (spec.schema != kImpostorSpecSchema || spec.name.IsEmpty())
            return false;
        if (spec.mode != ImpostorMaterialMode::FixedColor
         && spec.mode != ImpostorMaterialMode::PBRSurface)
            return false;
        if (spec.material_policy != ImpostorMaterialPolicy::Strict
         && spec.material_policy != ImpostorMaterialPolicy::ExplicitApproximate)
            return false;
        if (spec.depth != ImpostorDepthEncoding::None
         && spec.depth != ImpostorDepthEncoding::Unorm8)
            return false;
        if (spec.width == 0u || spec.height == 0u || spec.width > 4096u || spec.height > 4096u)
            return false;
        if (!std::isfinite(spec.alpha_cutoff))
            return false;
        for (uint32_t i = 0u; i < kImpostorChannelCount; ++i)
            if (!IsValidOutputFormat(static_cast<ImpostorChannel>(i), spec.channel_formats[i], spec.width))
                return false;
        for (uint32_t i = 0u; i < 3u; ++i)
        {
            if (!std::isfinite(spec.light_direction[i])
             || !std::isfinite(spec.light_color[i])
             || !std::isfinite(spec.ambient_color[i]))
                return false;
        }
        ImpostorViewLayout layout;
        return BuildImpostorViewLayout(spec.views, layout);
    }

    bool TryMakeTrustedImpostorBounds(const float center_x, const float center_y, const float center_z,
                                      const float radius,
                                      const float extent_x, const float extent_y, const float extent_z,
                                      ImpostorBounds &out_bounds)
    {
        if (!std::isfinite(center_x) || !std::isfinite(center_y) || !std::isfinite(center_z)
         || !std::isfinite(radius) || radius < 0.0f
         || !std::isfinite(extent_x) || !std::isfinite(extent_y) || !std::isfinite(extent_z)
         || !(extent_x > 0.0f) || !(extent_y > 0.0f) || !(extent_z > 0.0f))
            return false;
        ImpostorBounds bounds;
        bounds.min = glm::vec3(center_x - extent_x, center_y - extent_y, center_z - extent_z);
        bounds.max = glm::vec3(center_x + extent_x, center_y + extent_y, center_z + extent_z);
        if (!ValidateImpostorBounds(bounds))
            return false;
        out_bounds = bounds;
        return true;
    }

    ImpostorAutoSourceInput ResolveImpostorAutoSourceInput(const AnsiString &model_uri,
                                                          const ImpostorGenerateSpec &spec,
                                                          const ImpostorBounds *candidate_bounds)
    {
        ImpostorAutoSourceInput input;
        input.model_uri = model_uri;
        input.source_prepared = !model_uri.IsEmpty();
        input.spec_valid = ValidateImpostorGenerateSpecInput(spec);
        input.spec = spec;
        if (input.spec_valid)
            input.spec.strategy = ImpostorGenerationStrategy::OnDemand;
        if (candidate_bounds && ValidateImpostorBounds(*candidate_bounds))
        {
            input.bounds = *candidate_bounds;
            input.bounds_trusted = true;
        }

        if (!input.source_prepared)
            input.status = ImpostorSourceInputStatus::SourceMissing;
        else if (!input.spec_valid)
            input.status = ImpostorSourceInputStatus::SpecInvalid;
        else if (!input.bounds_trusted)
            input.status = ImpostorSourceInputStatus::BoundsUnavailable;
        else
            input.status = ImpostorSourceInputStatus::Ok;
        return input;
    }
}
