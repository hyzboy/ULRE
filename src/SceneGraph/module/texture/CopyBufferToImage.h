#pragma once
#include"BufferImageCopy2D.h"

namespace hgl::scene{
struct CopyBufferToImageInfo
{
    VkImage                     image;
    VkBuffer                    buffer;

    VkImageSubresourceRange     isr;

    const VkBufferImageCopy *   bic_list;
    uint32_t                    bic_count;
};
}//namespace hgl::scene
