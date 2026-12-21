#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/render/contracts/ShaderStageDef.h>
#include <hgl/mtl/ShaderStageKey.h>
#include <hgl/type/String.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ValueArray.h>
#include <hgl/vk/VKShaderModule.h>

#include<hgl/vk/VkFwd.h>

namespace hgl::scene
{
    class ShaderStageModuleCache
    {
        UnorderedMap<AnsiString, vk::ShaderModule *> modules;

        static AnsiString MakeNameKey(const render::ShaderStage stage, const AnsiString &name)
        {
            return AnsiString::numberOf(static_cast<uint32>(stage)) + AnsiString(":") + name;
        }

    public:
        vk::ShaderModule *Find(const ::hgl::mtl::ShaderStageKey &key) const
        {
            return FindName(key.stage, key.ToString());
        }

        vk::ShaderModule *FindName(const render::ShaderStage stage, const AnsiString &name) const
        {
            vk::ShaderModule *module = nullptr;
            modules.Get(MakeNameKey(stage, name), module);
            return module;
        }

        bool Add(const ::hgl::mtl::ShaderStageKey &key, vk::ShaderModule *module)
        {
            return AddName(key.stage, key.ToString(), module);
        }

        bool AddName(const render::ShaderStage stage, const AnsiString &name, vk::ShaderModule *module)
        {
            if (!module || name.IsEmpty())
                return false;

            return modules.Add(MakeNameKey(stage, name), module);
        }

        bool RemoveName(const render::ShaderStage stage, const AnsiString &name)
        {
            return modules.DeleteByKey(MakeNameKey(stage, name));
        }

        void GetValues(ValueArray<vk::ShaderModule *> &out_values) const
        {
            modules.GetValueArray(out_values);
        }

        void Clear() { modules.Clear(); }
        int GetCount() const { return modules.GetCount(); }
    };
}
