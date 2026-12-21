#pragma once

#include <hgl/type/String.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
using namespace hgl::app;
using namespace hgl::render;
#include <hgl/render/vulkan/VkFwd.h>
using namespace hgl::render::vulkan;
using namespace hgl::mtl;

namespace ulre_example
{
    /// 读取无符号整型环境变量；未设置或非法返回 0。
    inline uint64_t BoundedRunEnvUInt(const char *name)
    {
        const char *v = getenv(name);
        if (!v || v[0] == '\0')
            return 0;
        return strtoull(v, nullptr, 10);
    }

    /**
     * @brief 定帧有界运行控制（给未继承 ExampleAppBase 的示例使用）。
     *
     * 帧数到达即请求帧循环正常结束：`IsDestroy()` 返回 true ⇒ `WorkManager::Run`
     * 退出 ⇒ `RunFramework` 作用域进入 `AppFramework::Close()` 的统一关闭仲裁。
     * 不再有 `_CLEAN_EXIT` 兼容开关——所有退出路径都必须经过关闭协议。
     *
     * 读取顺序：`<PREFIX>_FRAMES`，缺省回退到 `ULRE_EXAMPLE_FRAMES`。
     */
    class BoundedRun
    {
    private:

        hgl::AnsiString prefix_;
        uint64_t        frame_limit_ = 0;
        uint64_t        frame_seen_  = 0;

        uint64_t ReadUInt(const char *suffix, const char *fallback) const
        {
            if (!prefix_.IsEmpty())
            {
                const hgl::AnsiString name = prefix_ + hgl::AnsiString(suffix);
                const uint64_t value = BoundedRunEnvUInt(name.c_str());
                if (value != 0)
                    return value;
            }
            return BoundedRunEnvUInt(fallback);
        }

    public:

        explicit BoundedRun(const char *prefix)
            : prefix_(prefix ? prefix : "")
        {
            frame_limit_ = ReadUInt("_FRAMES", "ULRE_EXAMPLE_FRAMES");
        }

        /// 每帧调用一次（放在示例 Tick 内、`WorkObject::Tick` 前后均可）。
        void TickFrame() { ++frame_seen_; }

        /// 是否请求帧循环正常结束（进而走统一关闭）。未设定帧上限时恒 false。
        bool ShouldExit() const
        {
            return frame_limit_ != 0 && frame_seen_ >= frame_limit_;
        }
    };//class BoundedRun
}//namespace ulre_example
