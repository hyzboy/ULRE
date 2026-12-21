#pragma once

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::mtl {}

#include<cstdint>
#include <hgl/render/contracts/ShaderStageDef.h>
#include <hgl/mtl/ShaderCreateInfo.h>
#include <hgl/type/ManagedArray.h>

namespace hgl{namespace mtl{
class ShaderCreateInfoMap
{
    hgl::ManagedArray<ShaderCreateInfo> stages;

public:

    bool IsEmpty()const{return stages.IsEmpty();}
    int GetCount()const{return stages.GetCount();}
    void Clear(){stages.Clear();}
    ShaderCreateInfo *GetAt(const int index){return stages[index];}
    const ShaderCreateInfo *GetAt(const int index)const{return stages[index];}

    bool ContainsKey(const ::hgl::render::ShaderStage flag)const
    {
        return (*this)[flag] != nullptr;
    }

    bool Create(const ::hgl::render::ShaderStage flag)
    {
        if(ContainsKey(flag))
            return false;

        stages.Create(flag);
        return true;
    }

    // operator[] for accessing elements by key
    ShaderCreateInfo* operator[](const ::hgl::render::ShaderStage& key)
    {
        for(int i=0;i<stages.GetCount();++i)
            if(stages[i]->GetShaderStage()==key)
                return stages[i];
        return nullptr;
    }

    const ShaderCreateInfo* operator[](const ::hgl::render::ShaderStage& key) const
    {
        for(int i=0;i<stages.GetCount();++i)
            if(stages[i]->GetShaderStage()==key)
                return stages[i];
        return nullptr;
    }
};
}}//namespace hgl::mtl
