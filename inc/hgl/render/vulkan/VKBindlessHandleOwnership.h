#pragma once

#include<hgl/type/ValueArray.h>
#include<cstdint>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    /**
     * bindless 句柄归属表（rh5-material-runtime）
     *
     * 钉住「一个句柄同一时刻只有一个主人」的不变量。占位纹理→真实纹理的重注册
     * （example/Texture/AsyncTextureUpload 的上传流）会让同一个 handle 先后被两个
     * unique_id 引用；若不做归属唯一化，旧主人（占位纹理）销毁时仍会经
     * tex_cache_ 正查命中该句柄并 Retire，把正在服务新纹理的在飞句柄退休掉，
     * 回收后同槽号再发给新纹理即形成静默 ABA（采错图）。
     *
     * 语义：
     *   · handle 为 1-based 槽号（与 BindlessSlotAllocator 一致）；0 与越界一律
     *     fail-safe（查询返回 0、设置静默忽略），不越界访问；
     *   · `SetOwner` 顶替语义返回旧主人，供调用方清理自己的正向缓存；
     *   · `unique_id == 0` 恒为「无主」哨兵，任何真实纹理 id 都非 0。
     */
    class BindlessHandleOwnership
    {
    private:
        uint32_t max_slots_=8192;
        hgl::ValueArray<uint64_t> owners_;   ///< owners_[handle-1] = 主人 unique_id，0=无主

    public:
        explicit BindlessHandleOwnership(uint32_t max_slots=8192)
            : max_slots_(max_slots)
        {
            if(max_slots_==0)
                max_slots_=1;
            owners_.Resize(static_cast<int>(max_slots_));
            for(int i=0;i<owners_.GetCount();++i)
                owners_[i]=0;
        }

        uint32_t GetMaxSlots() const { return max_slots_; }

        /**
         * 设为句柄的唯一主人，返回被顶替的旧主人（0 = 原本无主，或重复绑定同一主人）。
         * unique_id 传 0 表示清主（解绑），同样返回被清除的旧主人。
         */
        uint64_t SetOwner(uint32_t handle,uint64_t unique_id)
        {
            if(handle==0 || handle>max_slots_)
                return 0;

            uint64_t &slot=owners_[static_cast<int>(handle-1)];
            if(slot==unique_id)
                return 0;

            const uint64_t previous=slot;
            slot=unique_id;
            return previous;
        }

        uint64_t OwnerOf(uint32_t handle) const
        {
            if(handle==0 || handle>max_slots_)
                return 0;
            return owners_[static_cast<int>(handle-1)];
        }

        /** 仅当 unique_id 是该句柄当前主人时为 true；陈旧 id 一律 false ⇒ 无权退休。 */
        bool IsOwner(uint32_t handle,uint64_t unique_id) const
        {
            if(unique_id==0)
                return false;
            return OwnerOf(handle)==unique_id;
        }

        void Clear()
        {
            for(int i=0;i<owners_.GetCount();++i)
                owners_[i]=0;
        }
    };//BindlessHandleOwnership

}//hgl::render

#include<hgl/render/vulkan/VkFwd.h>
