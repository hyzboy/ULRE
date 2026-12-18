#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene
{
    enum class TextureArrayLoadState : uint8
    {
        Loading = 0,
        Resident,
        Failed,
        Cancelled,
    };

    enum class TextureArrayLayerState : uint8
    {
        Queued = 0,
        Reading,
        UploadPending,
        GpuPending,
        Ready,
        Failed,
        Cancelled,
    };

    struct TextureArrayLoadBudget
    {
        uint64 max_io_bytes = 0;
        uint64 max_upload_bytes = 0;
    };

    struct TextureArrayLoadSnapshot
    {
        TextureArrayLoadState state = TextureArrayLoadState::Loading;
        uint32 layer_count = 0;
        uint32 ready_count = 0;
        uint32 active_io = 0;
        uint32 active_upload = 0;
        uint64 io_in_flight_bytes = 0;
        uint64 upload_in_flight_bytes = 0;
        const TextureArrayLayerState *layers = nullptr;
        bool HasLayer(const uint32 layer) const
        {
            return layers && layer < layer_count && layers[layer] == TextureArrayLayerState::Ready;
        }
    };

    /// 受管数组加载操作。业务只取得编号和只读快照，不能销毁资源。
    /// IO/GPU 后端提交前必须通过 budget 检查；完成事件只由管理侧接收。
    class TextureArrayLoadManager
    {
        struct Operation;
        ValueArray<Operation *> operations;
        TextureArrayLoadBudget budget;

        Operation *Find(const uint64 id) const;
        bool HasLayerInFlight(const Operation &op) const;

    public:
        TextureArrayLoadManager();
        ~TextureArrayLoadManager();

        void SetBudget(const uint64 max_io_bytes, const uint64 max_upload_bytes)
        {
            budget.max_io_bytes = max_io_bytes;
            budget.max_upload_bytes = max_upload_bytes;
        }
        TextureArrayLoadBudget GetBudget() const { return budget; }

        /// 同 key 的 Loading/Resident 请求合并成同一操作；失败/取消后重试需先 Release 再 Acquire。
        uint64 Acquire(const AnsiString &key, uint32 layer_count);
        bool Snapshot(const uint64 id, TextureArrayLoadSnapshot &out) const;
        bool GetKey(const uint64 id, AnsiString &out_key) const;

        /// IO 提交前准入：受字节预算约束；成功占用额度并进入 Reading。
        bool BeginIo(const uint64 id, const uint32 layer, const uint64 bytes);
        /// 读盘完成：释放 IO 额度，保留上传额度直到 GPU 完成。
        bool EndIo(const uint64 id, const uint32 layer, const uint64 upload_bytes);
        /// GPU 完成且布局/可见性已可采样。只有全部层 Ready 才发布 Resident。
        bool CompleteGpu(const uint64 id, const uint32 layer);

        bool Fail(const uint64 id, const uint32 layer, const char *reason = nullptr);
        bool Cancel(const uint64 id);
        /// 释放调用方引用；无在途 IO/GPU 时退役，否则延迟到最后一个完成回调。
        bool Release(const uint64 id);
        int CollectRetired();

        uint32 GetReadyCount(const uint64 id) const;
        bool IsRetired(const uint64 id) const;
    };
}
