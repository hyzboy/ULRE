#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include <hgl/mtl/ShaderProgramKey.h>
#include <hgl/type/String.h>
#include <hgl/type/UnorderedMap.h>
#include <hgl/type/ValueArray.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{

    class ShaderProgramLinkCache
    {
        UnorderedMap<AnsiString, ::hgl::render::vulkan::ShaderProgram *> programs;

    public:
        ::hgl::render::vulkan::ShaderProgram *Find(const ::hgl::mtl::ShaderProgramKey &key) const
        {
            return FindName(key.ToString());
        }

        ::hgl::render::vulkan::ShaderProgram *FindName(const AnsiString &name) const
        {
            ::hgl::render::vulkan::ShaderProgram *program = nullptr;
            programs.Get(name, program);
            return program;
        }

        bool Add(const ::hgl::mtl::ShaderProgramKey &key, ::hgl::render::vulkan::ShaderProgram *program)
        {
            return AddName(key.ToString(), program);
        }

        bool AddName(const AnsiString &name, ::hgl::render::vulkan::ShaderProgram *program)
        {
            if (!program || name.IsEmpty())
                return false;

            return programs.Add(name, program);
        }

        bool RemoveName(const AnsiString &name)
        {
            return programs.DeleteByKey(name);
        }

        bool Remove(const ::hgl::mtl::ShaderProgramKey &key)
        {
            return RemoveName(key.ToString());
        }

        void GetValues(ValueArray<::hgl::render::vulkan::ShaderProgram *> &out_values) const
        {
            programs.GetValueArray(out_values);
        }

        void Clear() { programs.Clear(); }
        int GetCount() const { return programs.GetCount(); }
    };
}
