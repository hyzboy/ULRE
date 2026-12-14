#include <hgl/mtl/GlslModule.h>

#include <hgl/type/StrChar.h>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl
{
    uint64 GetGlslModuleDefinitionHash(
        const GlslModuleDefinition &definition) noexcept
    {
        hgl::hash::FNV1aHasher64 h;

        h << definition.name
          << definition.glsl_code;
        h << definition.kind
          << definition.priority
          << definition.flags;
        if (definition.slot_role != ShaderModuleSlotRole::Unknown
         || definition.provided_capabilities != 0
         || definition.required_capabilities != 0)
        {
            h << definition.slot_role
              << definition.provided_capabilities
              << definition.required_capabilities;
        }

        h << definition.texture_reference_requirement_count;
        for (uint32 i = 0;
             i < definition.texture_reference_requirement_count;
             ++i)
        {
            h << definition.texture_reference_requirements[i];
        }

        h << definition.sampler_reference_requirement_count;
        for (uint32 i = 0;
             i < definition.sampler_reference_requirement_count;
             ++i)
        {
            h << definition.sampler_reference_requirements[i];
        }

        h << definition.semantic_requirement_count;
        for (uint32 i = 0; i < definition.semantic_requirement_count; ++i)
            h << definition.semantic_requirements[i];

        h << definition.semantic_provide_count;
        for (uint32 i = 0; i < definition.semantic_provide_count; ++i)
            h << definition.semantic_provides[i];

        h << definition.dependency_count;
        for (uint32 i = 0; i < definition.dependency_count; ++i)
        {
            const GlslModuleDependency &dependency =
                definition.dependencies[i];
            h << dependency.module_name;
        }

        return h;
    }
}
