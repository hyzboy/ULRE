#pragma once

#include<hgl/scene/impostor/ImpostorJob.h>
#include<hgl/scene/impostor/ImpostorViews.h>
#include<hgl/type/String.h>

namespace hgl::scene::impostor
{
    enum class ImpostorSourceInputStatus : uint8_t
    {
        Ok = 0,
        SourceMissing,
        SpecInvalid,
        BoundsUnavailable,
    };

    struct ImpostorAutoSourceInput
    {
        ImpostorSourceInputStatus status = ImpostorSourceInputStatus::SourceMissing;
        AnsiString model_uri;
        ImpostorGenerateSpec spec;
        ImpostorBounds bounds;
        bool source_prepared = false;
        bool spec_valid = false;
        bool bounds_trusted = false;

        bool IsReadyForClassification() const
        {
            return status == ImpostorSourceInputStatus::Ok
                && source_prepared && spec_valid && bounds_trusted;
        }
    };

    bool ValidateImpostorGenerateSpecInput(const ImpostorGenerateSpec &spec);
    bool TryMakeTrustedImpostorBounds(float center_x, float center_y, float center_z,
                                      float radius,
                                      float extent_x, float extent_y, float extent_z,
                                      ImpostorBounds &out_bounds);
    ImpostorAutoSourceInput ResolveImpostorAutoSourceInput(const AnsiString &model_uri,
                                                          const ImpostorGenerateSpec &spec,
                                                          const ImpostorBounds *candidate_bounds);
}
