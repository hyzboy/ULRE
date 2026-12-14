#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/CoreType.h>

namespace hgl::scene
{
    struct BitmapData
    {
        int         width;
        int         height;
        uint32      vulkan_format;
        uint32      total_bytes;

        char *      data=nullptr;

    public:

        virtual ~BitmapData()
        {
            delete[] data;
        }
    };//struct BitmapData
}//namespace hgl::scene
