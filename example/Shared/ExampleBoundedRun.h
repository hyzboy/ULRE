#pragma once

#include <hgl/type/String.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace ulre_example
{
    /// 环境变量布尔判定：未设置或 "0" 视为关闭，其余非空值视为开启。
    inline bool BoundedRunFlagIsOn(const char *name)
    {
        const char *v = getenv(name);
        return v && v[0] != '\0' && strcmp(v, "0") != 0;
    }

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
     * 语义与 ExampleAppBase 的 clean-exit 一致：只有显式打开 `_CLEAN_EXIT` 才请求帧循环
     * 正常结束，从而让 `RunFramework` 作用域进入 `AppFramework::Close()` 的统一关闭仲裁。
     * 未打开时只计帧，不改变原有行为。
     *
     * 读取顺序：`<PREFIX>_FRAMES` / `<PREFIX>_CLEAN_EXIT`，缺省回退到
     * `ULRE_EXAMPLE_FRAMES` / `ULRE_EXAMPLE_CLEAN_EXIT`。
     */
    class BoundedRun
    {
    private:

        hgl::AnsiString prefix_;
        uint64_t        frame_limit_ = 0;
        uint64_t        frame_seen_  = 0;
        bool            clean_exit_  = false;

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

        bool ReadFlag(const char *suffix, const char *fallback) const
        {
            if (!prefix_.IsEmpty())
            {
                const hgl::AnsiString name = prefix_ + hgl::AnsiString(suffix);
                if (BoundedRunFlagIsOn(name.c_str()))
                    return true;
            }
            return BoundedRunFlagIsOn(fallback);
        }

    public:

        explicit BoundedRun(const char *prefix)
            : prefix_(prefix ? prefix : "")
        {
            frame_limit_ = ReadUInt("_FRAMES", "ULRE_EXAMPLE_FRAMES");
            clean_exit_  = ReadFlag("_CLEAN_EXIT", "ULRE_EXAMPLE_CLEAN_EXIT");
        }

        /// 每帧调用一次（放在示例 Tick 内、`WorkObject::Tick` 前后均可）。
        void TickFrame() { ++frame_seen_; }

        /// 是否请求帧循环正常结束（进而走统一关闭）。
        bool ShouldExit() const
        {
            return clean_exit_ && frame_limit_ != 0 && frame_seen_ >= frame_limit_;
        }
    };//class BoundedRun
}//namespace ulre_example
