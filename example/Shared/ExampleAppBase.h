#pragma once

#include "ExampleRunBase.h"
#include "FrameDigest.h"

namespace ulre_example
{
    /// 兼容入口：保留 ExampleAppBase 的自动帧摘要与落盘能力。
    /// 不需要 GPU 读回的示例可直接使用 ExampleRunBase。
    class ExampleAppBase : public ExampleRunBase
    {
    private:
        static void OnFrameDigestComplete(void * user_data, bool passed)
        {
            static_cast<ExampleAppBase *>(user_data)->NotifyExampleSelfCheckResult(passed);
        }

    protected:
        void InstallExampleSelfCheckHook(hgl::render::vulkan::IRenderTarget * rt,
                                         bool should_install,
                                         const FrameDigest & expected,
                                         const char * tag) override
        {
            CheckAndInstallSelfCheckHook(rt, should_install, expected, tag,
                                         &ExampleAppBase::OnFrameDigestComplete, this);
        }

        void InstallExampleDumpHook(hgl::render::vulkan::IRenderTarget * rt,
                                    const hgl::AnsiString & dump_tag,
                                    uint32_t current_frame,
                                    const char * prefix,
                                    uint32_t target_frame) override
        {
            CheckAndInstallDumpHookAtFrame(rt, dump_tag, current_frame, prefix, target_frame);
        }

    public:
        using ExampleRunBase::ExampleRunBase;
        ~ExampleAppBase() override = default;
    };
}
