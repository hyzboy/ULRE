#pragma once

#include<hgl/type/ValueArray.h>
#include<hgl/render/vulkan/TextureRetireClock.h>
#include<cstdint>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    class BindlessSlotAllocator
    {
    public:
        struct RetiringSlot
        {
            uint32_t handle=0;

            /// 最早可回收的「已成功提交」计数（R3-G，见 TextureRetireClock.h）。
            /// UINT64_MAX = 无凭据，永久 pin。
            uint64_t ready_epoch=UINT64_MAX;
        };

        enum class State:uint8_t
        {
            Empty,
            Reserved,
            Live,
            Retiring
        };

    private:
        uint32_t max_slots_=8192;
        uint32_t high_water_mark_=0;
        hgl::ValueArray<uint32_t> free_slots_;
        hgl::ValueArray<RetiringSlot> retiring_slots_;
        hgl::ValueArray<State> slot_states_;

    public:
        explicit BindlessSlotAllocator(uint32_t max_slots=8192)
            : max_slots_(max_slots)
        {
            if(max_slots_==0)
                max_slots_=1;
            slot_states_.Resize(static_cast<int>(max_slots_));
            for(int i=0;i<slot_states_.GetCount();++i)
                slot_states_[i]=State::Empty;
        }

        uint32_t Allocate()
        {
            if(!free_slots_.IsEmpty())
            {
                const uint32_t handle=*free_slots_.last();
                free_slots_.Delete(free_slots_.GetCount()-1);
                slot_states_[static_cast<int>(handle-1)]=State::Reserved;
                return handle;
            }

            if(high_water_mark_>=max_slots_)
                return 0;

            ++high_water_mark_;
            slot_states_[static_cast<int>(high_water_mark_-1)]=State::Reserved;
            return high_water_mark_;
        }

        bool MarkLive(uint32_t handle)
        {
            if(handle==0||handle>high_water_mark_)
                return false;

            // 只允许 Reserved → Live：重复 MarkLive、或对已退休/已空的槽标记存活，
            // 都说明调用方状态机错乱（继续放行会让 Retire 把同一个槽二次入空闲表）。
            State &state=slot_states_[static_cast<int>(handle-1)];

            if(state!=State::Reserved)
                return false;

            state=State::Live;
            return true;
        }

        /// 当前状态（0/越界返回空槽状态，调用方据此判活）
        State GetState(uint32_t handle) const
        {
            if(handle==0||handle>high_water_mark_)
                return State::Empty;

            return slot_states_[static_cast<int>(handle-1)];
        }

        bool IsLive(uint32_t handle) const {return GetState(handle)==State::Live;}

        /**
         * 退休一个**存活**槽：Live → Retiring。
         *
         * 只接受 Live：对 Reserved（还没上传完）/Retiring（已退休）/Empty 退休，
         * 都会让同一个槽进两次空闲表 —— 之后 `Allocate` 会把同一 handle 发给两个
         * 纹理，shader 静默采到别人的图（bindless 的 ABA，比崩溃更难查）。
         *
         * @param ready_epoch 最早可回收的「已成功提交」计数，由调用方经
         *        `TextureRetireEpochFromSubmit(Queue::GetSubmitCount())` 推出。
         *        本函数**原样记录**，不再自行加宽限：阈值算法只有一份（R3-G）。
         *        默认 `UINT64_MAX` = 无凭据 ⇒ 永久 pin，运行期水位永不放行，
         *        由关闭序列（`BindlessTextureManager::Destroy`）整体清理。
         */
        bool Retire(uint32_t handle,uint64_t ready_epoch=UINT64_MAX)
        {
            if(handle==0||handle>high_water_mark_)
                return false;

            State &state=slot_states_[static_cast<int>(handle-1)];

            if(state!=State::Live)
                return false;

            state=State::Retiring;
            RetiringSlot item;
            item.handle=handle;
            item.ready_epoch=ready_epoch;
            retiring_slots_.Add(item);
            return true;
        }

        /**
         * 按「已证明完成」水位有界回收。
         *
         * @param proven_completed_epoch 同一 `Queue` 的
         *        `GetProvenCompletedSerial()`；0 = 没有水位 ⇒ 一个都不收（fail-closed）。
         *        无凭据（`ready_epoch == UINT64_MAX`）的记录本函数永不放行。
         */
        uint32_t Reclaim(uint64_t proven_completed_epoch)
        {
            uint32_t reclaimed=0;
            uint32_t still_retiring=0;

            for(int i=0;i<retiring_slots_.GetCount();++i)
                if(!TextureRetireEpochProven(retiring_slots_[i].ready_epoch,proven_completed_epoch))
                    ++still_retiring;

            hgl::ValueArray<RetiringSlot> remain;
            remain.Reserve(static_cast<int>(still_retiring));

            for(int i=0;i<retiring_slots_.GetCount();++i)
            {
                RetiringSlot item=retiring_slots_[i];
                if(TextureRetireEpochProven(item.ready_epoch,proven_completed_epoch))
                {
                    if(item.handle!=0&&item.handle<=high_water_mark_)
                    {
                        State &state=slot_states_[static_cast<int>(item.handle-1)];

                        // 防御：只有仍处于 Retiring 的槽才能回空闲表（否则就是二次归还）
                        if(state==State::Retiring)
                        {
                            state=State::Empty;
                            free_slots_.Add(item.handle);
                            ++reclaimed;
                        }
                    }
                }
                else
                {
                    remain.Add(item);
                }
            }
            retiring_slots_=remain;
            return reclaimed;
        }

        uint32_t GetHighWaterMark() const noexcept {return high_water_mark_;}
        uint32_t GetMaxSlots() const noexcept {return max_slots_;}
        uint32_t GetFreeCount() const noexcept {return static_cast<uint32_t>(free_slots_.GetCount());}
        uint32_t GetRetiringCount() const noexcept {return static_cast<uint32_t>(retiring_slots_.GetCount());}
    };
}

#include<hgl/render/vulkan/VkFwd.h>
