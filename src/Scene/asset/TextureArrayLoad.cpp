#include <hgl/scene/asset/TextureArrayLoad.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene
{
    struct TextureArrayLoadManager::Operation
    {
        uint64 id = 0;
        AnsiString key;
        TextureArrayLoadState state = TextureArrayLoadState::Loading;
        ValueArray<TextureArrayLayerState> layers;
        ValueArray<uint64> layer_bytes;
        uint32 refs = 0;
        uint32 active_io = 0;
        uint32 active_upload = 0;
        uint64 io_bytes = 0;
        uint64 upload_bytes = 0;
        bool retired = false;
        bool key_released = false;
    };

    TextureArrayLoadManager::TextureArrayLoadManager() = default;
    TextureArrayLoadManager::~TextureArrayLoadManager()
    {
        for (int i = 0; i < operations.GetCount(); ++i)
            delete operations[i];
    }

    TextureArrayLoadManager::Operation *TextureArrayLoadManager::Find(const uint64 id) const
    {
        for (int i = 0; i < operations.GetCount(); ++i)
            if (operations[i] && operations[i]->id == id)
                return operations[i];
        return nullptr;
    }

    bool TextureArrayLoadManager::HasLayerInFlight(const Operation &op) const
    {
        for (int i = 0; i < op.layers.GetCount(); ++i)
        {
            const TextureArrayLayerState s = op.layers[i];
            if (s == TextureArrayLayerState::Reading
                || s == TextureArrayLayerState::UploadPending
                || s == TextureArrayLayerState::GpuPending)
                return true;
        }
        return false;
    }

    uint64 TextureArrayLoadManager::Acquire(const AnsiString &key, const uint32 layer_count)
    {
        if (key.IsEmpty() || layer_count == 0)
            return 0;

        for (int i = 0; i < operations.GetCount(); ++i)
        {
            Operation *op = operations[i];
            if (!op || op->retired || op->key != key)
                continue;
            if (op->state == TextureArrayLoadState::Loading
                || op->state == TextureArrayLoadState::Resident)
            {
                // 同一 key 合并必须同契约；层数不一致属于调用方错误，不能静默复用。
                if (static_cast<uint32>(op->layers.GetCount()) != layer_count)
                    return 0;
                ++op->refs;
                return op->id;
            }
        }

        Operation *op = new Operation;
        op->id = static_cast<uint64>(operations.GetCount() + 1);
        op->key = key;
        for (uint32 i = 0; i < layer_count; ++i)
        {
            op->layers.Add(TextureArrayLayerState::Queued);
            op->layer_bytes.Add(0);
        }
        op->refs = 1;
        operations.Add(op);
        return op->id;
    }

    bool TextureArrayLoadManager::Snapshot(const uint64 id, TextureArrayLoadSnapshot &out) const
    {
        out = TextureArrayLoadSnapshot{};
        const Operation *op = Find(id);
        if (!op || op->retired)
            return false;
        out.state = op->state;
        out.layer_count = static_cast<uint32>(op->layers.GetCount());
        out.active_io = op->active_io;
        out.active_upload = op->active_upload;
        out.io_in_flight_bytes = op->io_bytes;
        out.upload_in_flight_bytes = op->upload_bytes;
        out.layers = op->layers.GetData();
        for (int i = 0; i < op->layers.GetCount(); ++i)
            if (op->layers[i] == TextureArrayLayerState::Ready)
                ++out.ready_count;
        return true;
    }

    bool TextureArrayLoadManager::GetKey(const uint64 id, AnsiString &out_key) const
    {
        const Operation *op = Find(id);
        if (!op || op->retired)
            return false;
        out_key = op->key;
        return true;
    }

    bool TextureArrayLoadManager::BeginIo(const uint64 id, const uint32 layer, const uint64 bytes)
    {
        Operation *op = Find(id);
        if (!op || op->state != TextureArrayLoadState::Loading
            || layer >= static_cast<uint32>(op->layers.GetCount())
            || op->layers[layer] != TextureArrayLayerState::Queued)
            return false;
        if (budget.max_io_bytes > 0 && bytes > budget.max_io_bytes - op->io_bytes)
            return false;
        op->layers[layer] = TextureArrayLayerState::Reading;
        op->layer_bytes[layer] = bytes;
        op->io_bytes += bytes;
        ++op->active_io;
        return true;
    }

    bool TextureArrayLoadManager::EndIo(const uint64 id, const uint32 layer, const uint64 upload_bytes)
    {
        Operation *op = Find(id);
        if (!op || layer >= static_cast<uint32>(op->layers.GetCount()))
            return false;
        if (op->state == TextureArrayLoadState::Cancelled
            || op->state == TextureArrayLoadState::Failed)
        {
            // 取消/失败后仍要等已提交的读取收尾，只做记账，不得进入上传或恢复成功。
            if (op->layers[layer] == TextureArrayLayerState::Reading)
            {
                op->io_bytes -= op->layer_bytes[layer];
                --op->active_io;
                op->layers[layer] = op->state == TextureArrayLoadState::Cancelled
                    ? TextureArrayLayerState::Cancelled : TextureArrayLayerState::Failed;
                CollectRetired();
            }
            return true;
        }
        if (op->state != TextureArrayLoadState::Loading
            || op->layers[layer] != TextureArrayLayerState::Reading)
            return false;
        if (budget.max_upload_bytes > 0 && upload_bytes > budget.max_upload_bytes - op->upload_bytes)
            return false;

        op->io_bytes -= op->layer_bytes[layer];
        --op->active_io;
        op->layers[layer] = TextureArrayLayerState::UploadPending;
        op->layer_bytes[layer] = upload_bytes;
        op->upload_bytes += upload_bytes;
        ++op->active_upload;
        return true;
    }

    bool TextureArrayLoadManager::CompleteGpu(const uint64 id, const uint32 layer)
    {
        Operation *op = Find(id);
        if (!op || layer >= static_cast<uint32>(op->layers.GetCount()))
            return false;

        if (op->state == TextureArrayLoadState::Cancelled
            || op->state == TextureArrayLoadState::Failed)
        {
            if (op->layers[layer] == TextureArrayLayerState::UploadPending
                || op->layers[layer] == TextureArrayLayerState::GpuPending)
            {
                op->upload_bytes -= op->layer_bytes[layer];
                --op->active_upload;
                op->layers[layer] = op->state == TextureArrayLoadState::Cancelled
                    ? TextureArrayLayerState::Cancelled : TextureArrayLayerState::Failed;
                CollectRetired();
            }
            return true;
        }

        if (op->state != TextureArrayLoadState::Loading)
            return false;
        if (op->layers[layer] != TextureArrayLayerState::UploadPending
            && op->layers[layer] != TextureArrayLayerState::GpuPending)
            return false;

        op->upload_bytes -= op->layer_bytes[layer];
        --op->active_upload;
        op->layers[layer] = TextureArrayLayerState::Ready;

        bool all_ready = true;
        for (int i = 0; i < op->layers.GetCount(); ++i)
            if (op->layers[i] != TextureArrayLayerState::Ready)
            {
                all_ready = false;
                break;
            }
        if (all_ready)
            op->state = TextureArrayLoadState::Resident;
        CollectRetired();
        return true;
    }

    bool TextureArrayLoadManager::Fail(const uint64 id, const uint32 layer, const char *)
    {
        Operation *op = Find(id);
        if (!op || op->state == TextureArrayLoadState::Resident
            || op->state == TextureArrayLoadState::Cancelled || op->retired)
            return false;
        if (op->state == TextureArrayLoadState::Failed)
            return true;

        op->state = TextureArrayLoadState::Failed;
        for (int i = 0; i < op->layers.GetCount(); ++i)
        {
            const TextureArrayLayerState s = op->layers[i];
            if (s == TextureArrayLayerState::Queued)
                op->layers[i] = TextureArrayLayerState::Failed;
            else if (i == static_cast<int>(layer)
                     && (s == TextureArrayLayerState::UploadPending
                         || s == TextureArrayLayerState::GpuPending))
            {
                // 已判定失败的上传不再提交，立即归还未占用的上传额度。
                op->upload_bytes -= op->layer_bytes[i];
                --op->active_upload;
                op->layers[i] = TextureArrayLayerState::Failed;
            }
        }
        CollectRetired();
        return true;
    }

    bool TextureArrayLoadManager::Cancel(const uint64 id)
    {
        Operation *op = Find(id);
        if (!op || op->retired || op->state == TextureArrayLoadState::Resident
            || op->state == TextureArrayLoadState::Failed)
            return false;
        if (op->state == TextureArrayLoadState::Cancelled)
            return true;

        op->state = TextureArrayLoadState::Cancelled;
        for (int i = 0; i < op->layers.GetCount(); ++i)
        {
            const TextureArrayLayerState s = op->layers[i];
            if (s == TextureArrayLayerState::Queued || s == TextureArrayLayerState::Ready)
                op->layers[i] = TextureArrayLayerState::Cancelled;
            // Reading/UploadPending/GpuPending 保持原状态，等待后端终态回调归还额度。
        }
        CollectRetired();
        return true;
    }

    bool TextureArrayLoadManager::Release(const uint64 id)
    {
        Operation *op = Find(id);
        if (!op || op->retired || op->refs == 0)
            return false;
        --op->refs;
        if (op->refs == 0)
            op->key_released = true;
        CollectRetired();
        return true;
    }

    int TextureArrayLoadManager::CollectRetired()
    {
        int count = 0;
        for (int i = 0; i < operations.GetCount(); ++i)
        {
            Operation *op = operations[i];
            if (!op || op->retired || !op->key_released || op->refs != 0)
                continue;
            // 释放调用方引用后：无在途 IO/GPU 即退役（包括仍在 Loading）；
            // 有在途层则延迟到最后一次完成/取消回调归还额度后再退役。
            if (HasLayerInFlight(*op))
                continue;
            op->retired = true;
            ++count;
        }
        return count;
    }

    uint32 TextureArrayLoadManager::GetReadyCount(const uint64 id) const
    {
        const Operation *op = Find(id);
        if (!op || op->retired)
            return 0;
        uint32 count = 0;
        for (int i = 0; i < op->layers.GetCount(); ++i)
            if (op->layers[i] == TextureArrayLayerState::Ready)
                ++count;
        return count;
    }

    bool TextureArrayLoadManager::IsRetired(const uint64 id) const
    {
        const Operation *op = Find(id);
        return !op || op->retired;
    }
}
