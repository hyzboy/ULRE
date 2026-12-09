#include<hgl/vk/buffer/BufferContentSource.h>

#include <climits>
#include <cstring>

namespace hgl::graph
{
    bool BufferContentSource::Capture(const void *data, const uint64 byte_size,
                                      const uint64 content_version) noexcept
    {
        if (!data || byte_size == 0 || content_version == 0)
            return false;

        // ValueArray 用 int 记数量：超出可表示范围直接拒绝，不做截断。
        if (byte_size > static_cast<uint64>(INT_MAX))
            return false;

        ValueArray<uint8> fresh;

        try
        {
            if (fresh.Add(static_cast<const uint8 *>(data),
                          static_cast<int>(byte_size)) < 0)
                return false;
        }
        catch (...)
        {
            return false;
        }

        if (fresh.GetCount() != static_cast<int>(byte_size))
            return false;

        // 只有拷贝完全成功后才替换现有镜像：失败不改变任何状态。
        mirror  = fresh;
        bytes   = byte_size;
        version = content_version;
        ability = BufferContentAbility::CpuMirror;
        return true;
    }

    void BufferContentSource::Invalidate() noexcept
    {
        mirror.Clear();
        bytes   = 0;
        version = 0;
        ability = BufferContentAbility::NoSource;
    }

    bool BufferContentSource::CopyLatest(void *out, const uint64 capacity,
                                        const uint64 wanted_version,
                                        uint64 &out_version) const noexcept
    {
        out_version = 0;

        if (!out || !HasLatestContent() || bytes == 0 || capacity < bytes)
            return false;

        if (wanted_version != 0 && wanted_version != version)
            return false;

        if (mirror.GetCount() != static_cast<int>(bytes))
            return false;

        memcpy(out, mirror.GetData(), static_cast<size_t>(bytes));
        out_version = version;
        return true;
    }
}//namespace hgl::graph
