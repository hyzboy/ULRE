#include<hgl/render/vulkan/buffer/BufferContentSource.h>

#include <climits>
#include <cstring>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan
{
    bool BufferContentSource::Capture(const void *data, const uint64 byte_size,
                                      const uint64 content_version) noexcept
    {
        if (!data || byte_size == 0 || content_version == 0)
            return false;

        // 版本必须前移：同版本或更低版本都无法证明「这就是最新内容」。
        if (content_version <= version)
            return false;

        // ValueArray 用 int 记数量：超出可表示范围直接拒绝，不做截断。
        if (byte_size > static_cast<uint64>(INT_MAX))
            return false;

        /**
         * 只在容量不足时才可能分配。Reserve 失败（含异常）时保持旧镜像、旧版本不变，
         * 于是调用方可以重试，也不会出现「镜像已清空但版本已推进」的空窗。
         *
         * 容量足够后 Resize + memcpy 只是平凡写入，不会抛异常：本函数声明为 noexcept，
         * 因此不能在这里做任何可能抛出的容器复制/赋值（那会直接 terminate）。
         */
        if (static_cast<uint64>(mirror.GetAllocCount()) < byte_size)
        {
            try
            {
                if (!mirror.Reserve(static_cast<int>(byte_size)))
                    return false;
            }
            catch (...)
            {
                return false;
            }
        }

        if (static_cast<uint64>(mirror.GetAllocCount()) < byte_size)
            return false;

        mirror.Resize(static_cast<int>(byte_size));
        memcpy(mirror.GetData(), data, static_cast<size_t>(byte_size));

        bytes   = byte_size;
        version = content_version;
        ability = BufferContentAbility::CpuMirror;
        return true;
    }

    void BufferContentSource::Invalidate() noexcept
    {
        mirror.Clear();
        bytes   = 0;
        ability = BufferContentAbility::NoSource;
        // version 是「已观测到的最高版本」，作废后必须保留，否则旧版本内容能被重新捕获。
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
}//namespace hgl::render::vulkan
