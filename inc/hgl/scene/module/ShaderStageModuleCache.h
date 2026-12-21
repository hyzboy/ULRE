#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/render/contracts/ShaderStageDef.h>
#include <hgl/mtl/ShaderStageKey.h>
#include <hgl/type/String.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/VKShaderModule.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class ShaderStageModuleCache
    {
        UnorderedMap<AnsiString, ::hgl::render::vulkan::ShaderModule *> modules;

        static AnsiString MakeNameKey(const ::hgl::render::ShaderStage stage, const AnsiString &name)
        {
            return AnsiString::numberOf(static_cast<uint32>(stage)) + AnsiString(":") + name;
        }

    public:
        ::hgl::render::vulkan::ShaderModule *Find(const ::hgl::mtl::ShaderStageKey &key) const
        {
            return FindName(key.stage, key.ToString());
        }

        ::hgl::render::vulkan::ShaderModule *FindName(const ::hgl::render::ShaderStage stage, const AnsiString &name) const
        {
            ::hgl::render::vulkan::ShaderModule *module = nullptr;
            modules.Get(MakeNameKey(stage, name), module);
            return module;
        }

        bool Add(const ::hgl::mtl::ShaderStageKey &key, ::hgl::render::vulkan::ShaderModule *module)
        {
            return AddName(key.stage, key.ToString(), module);
        }

        bool AddName(const ::hgl::render::ShaderStage stage, const AnsiString &name, ::hgl::render::vulkan::ShaderModule *module)
        {
            if (!module || name.IsEmpty())
                return false;

            return modules.Add(MakeNameKey(stage, name), module);
        }

        bool RemoveName(const ::hgl::render::ShaderStage stage, const AnsiString &name)
        {
            return modules.DeleteByKey(MakeNameKey(stage, name));
        }

        void GetValues(ValueArray<::hgl::render::vulkan::ShaderModule *> &out_values) const
        {
            modules.GetValueArray(out_values);
        }

        void Clear() { modules.Clear(); }
        int GetCount() const { return modules.GetCount(); }
    };
}
