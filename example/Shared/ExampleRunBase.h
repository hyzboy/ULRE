#pragma once

#include <hgl/app/WorkObject.h>
#include <hgl/type/String.h>
#include <hgl/log/Log.h>
#include <hgl/ecs/render/vulkan/Context.h>
#include "FrameDigestData.h"
#include <cstdlib>
#include <cstring>
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using namespace hgl::mtl;

namespace hgl::render::vulkan
{
    class IRenderTarget;
}

namespace ulre_example
{
    /// 环境变量布尔判定：未设置或 "0" 视为关闭，其余非空值视为开启。
    inline bool ExampleEnvFlagIsOn(const char *name)
    {
        const char *v = getenv(name);
        return v && v[0] != '\0' && strcmp(v, "0") != 0;
    }

    struct ExampleConfig
    {
        const char *    env_prefix       = nullptr;
        const char *    dump_prefix      = nullptr;
        const char *    selfcheck_tag    = nullptr;
        uint32_t        selfcheck_frame  = 8;
        uint32_t        dump_frame       = 8;
        FrameDigest     expected_digest{};
    };

    /// 有界退出与应用生命周期基类；不携带 GPU 帧摘要/读回实现。
    class ExampleRunBase : public hgl::app::WorkObject
    {
    protected:
        ExampleConfig   example_config;
        uint32_t        example_frame_seen        = 0;
        bool            example_selfcheck_enabled = false;
        uint32_t        example_selfcheck_required  = 0;
        uint32_t        example_selfcheck_completed = 0;
        bool            example_selfcheck_failed    = false;
        bool            example_selfcheck_incomplete_reported = false;
        uint32_t        example_perf_frames       = 0;
        hgl::AnsiString example_dump_tag;
        uint32_t        example_target_dump_frame = 8;

        hgl::AnsiString resolved_dump_prefix;
        hgl::AnsiString resolved_selfcheck_tag;

        hgl::uint64     example_perf_t0           = 0;
        double          example_perf_total_us     = 0.0;

        void SetupExampleConfig(const ExampleConfig & cfg)
        {
            example_config = cfg;
            example_target_dump_frame = cfg.dump_frame;

            if (cfg.dump_prefix && cfg.dump_prefix[0] != '\0')
            {
                resolved_dump_prefix = cfg.dump_prefix;
            }
            else if (cfg.env_prefix && cfg.env_prefix[0] != '\0')
            {
                hgl::AnsiString p = cfg.env_prefix;
                p.LowerCase();
                resolved_dump_prefix = p + "dump";
            }
            else
            {
                resolved_dump_prefix = "dump";
            }

            if (cfg.selfcheck_tag && cfg.selfcheck_tag[0] != '\0')
            {
                resolved_selfcheck_tag = cfg.selfcheck_tag;
            }
            else if (cfg.env_prefix && cfg.env_prefix[0] != '\0')
            {
                resolved_selfcheck_tag = hgl::AnsiString(cfg.env_prefix) + "SELF";
            }
            else
            {
                resolved_selfcheck_tag = "SELF";
            }

            ParseExampleEnv();

            // 启用自检即至少有一项必需检查；固定帧摘要检查或示例本地检查（如
            // selfcheck_frame 被禁用的 MultiWindowRT）完成后都必须显式报告结果。
            example_selfcheck_required  = example_selfcheck_enabled ? 1u : 0u;
            example_selfcheck_completed = 0u;
            example_selfcheck_failed    = false;
            example_selfcheck_incomplete_reported = false;
        }

        /// 声明一项额外的必需自检（例如与固定帧摘要同帧执行的离屏读回）。
        void RequireExampleSelfCheck()
        {
            ++example_selfcheck_required;
        }

        /// 报告一项必需自检的实际执行结果；只有全部必需检查完成且通过才算自检成功。
        void NotifyExampleSelfCheckResult(bool passed)
        {
            if (example_selfcheck_completed < example_selfcheck_required)
                ++example_selfcheck_completed;

            if (!passed)
                example_selfcheck_failed = true;
        }

        bool AreExampleSelfCheckRequirementsMet() const
        {
            return example_selfcheck_completed >= example_selfcheck_required
                && !example_selfcheck_failed;
        }

        void EnforceExampleSelfCheckGate()
        {
            if (AreExampleSelfCheckRequirementsMet())
                return;

            if (!example_selfcheck_incomplete_reported)
            {
                example_selfcheck_incomplete_reported = true;
                GLogError(u8"[%s] FAIL：自检要求未全部执行并通过（已完成 %u/%u，%s）；"
                          u8"运行帧上限/退出早于必需检查完成时不得判成功",
                          resolved_selfcheck_tag.c_str(),
                          example_selfcheck_completed,
                          example_selfcheck_required,
                          example_selfcheck_failed ? u8"存在失败项" : u8"存在未执行项");
            }

            RequestExit(1);
        }

        virtual void ParseExampleEnv()
        {
            if (!example_config.env_prefix || example_config.env_prefix[0] == '\0')
                return;

            const hgl::AnsiString prefix(example_config.env_prefix);

            const hgl::AnsiString selfcheck_var = prefix + "_SELFCHECK";
            example_selfcheck_enabled = (getenv(selfcheck_var.c_str()) != nullptr);

            const hgl::AnsiString frames_var = prefix + "_FRAMES";
            if (const char * v = getenv(frames_var.c_str()))
                example_perf_frames = static_cast<uint32_t>(atoi(v));

            const hgl::AnsiString dump_var = prefix + "_DUMP";
            if (const char * tag = getenv(dump_var.c_str()))
                example_dump_tag = tag;

            const hgl::AnsiString df_var = prefix + "_DUMP_FRAME";
            if (const char * df = getenv(df_var.c_str()))
                example_target_dump_frame = static_cast<uint32_t>(atoi(df));
        }

        virtual hgl::render::vulkan::IRenderTarget * GetActiveRenderTarget()
        {
            auto * ctx = GetECSContext();
            return ctx ? ctx->Environment().GetRenderTarget() : nullptr;
        }

        virtual void InstallExampleSelfCheckHook(hgl::render::vulkan::IRenderTarget * rt,
                                                 bool should_install,
                                                 const FrameDigest & expected,
                                                 const char * tag)
        {
            (void)rt;
            (void)should_install;
            (void)expected;
            (void)tag;
        }

        virtual void InstallExampleDumpHook(hgl::render::vulkan::IRenderTarget * rt,
                                            const hgl::AnsiString & dump_tag,
                                            uint32_t current_frame,
                                            const char * prefix,
                                            uint32_t target_frame)
        {
            (void)rt;
            (void)dump_tag;
            (void)current_frame;
            (void)prefix;
            (void)target_frame;
        }

        virtual bool OnInit() { return true; }
        virtual void OnPreTick(double delta_time) {}
        virtual void OnTick(double delta_time) {}

    public:
        ExampleRunBase() = default;
        explicit ExampleRunBase(const ExampleConfig & cfg)
        {
            SetupExampleConfig(cfg);
        }

        ~ExampleRunBase() override = default;

        /// 退出前门禁：自检开启时，任何原因请求退出都不得掩盖“必需检查未完成/未通过”。
        const bool IsDestroy() const override
        {
            if (!WorkObject::IsDestroy())
                return false;

            if (!AreExampleSelfCheckRequirementsMet())
                const_cast<ExampleRunBase *>(this)->EnforceExampleSelfCheckGate();

            return true;
        }

        bool Init() override
        {
            return OnInit();
        }

        void Tick(double delta_time) override
        {
            const bool perf_on = (example_perf_frames > 0);
            if (perf_on)
                example_perf_t0 = hgl::GetUptimeUs();

            OnPreTick(delta_time);
            WorkObject::Tick(delta_time);
            ++example_frame_seen;
            OnTick(delta_time);

            auto * rt = GetActiveRenderTarget();
            InstallExampleSelfCheckHook(
                rt,
                example_selfcheck_enabled && (example_frame_seen == example_config.selfcheck_frame),
                example_config.expected_digest,
                resolved_selfcheck_tag.c_str());
            InstallExampleDumpHook(
                rt,
                example_dump_tag,
                example_frame_seen,
                resolved_dump_prefix.c_str(),
                example_target_dump_frame);

            if (perf_on)
            {
                example_perf_total_us += static_cast<double>(hgl::GetUptimeUs() - example_perf_t0);
                if (example_frame_seen >= example_perf_frames)
                {
                    const double avg_ms = (example_frame_seen > 0)
                        ? (example_perf_total_us / double(example_frame_seen) / 1000.0)
                        : 0.0;
                    GLogInfo(u8"[%s] done frames=%u total_ms=%.2f avg_ms=%.3f",
                             example_config.env_prefix ? example_config.env_prefix : "PERF",
                             example_frame_seen,
                             example_perf_total_us / 1000.0,
                             avg_ms);
                    GLogInfo(u8"[CLOSE] 定帧退出请求，交由 AppFramework::Close() 仲裁");
                    RequestExit(0);
                }
            }
        }

        uint32_t GetCurrentFrame() const { return example_frame_seen; }
        bool IsSelfCheckEnabled() const { return example_selfcheck_enabled; }
        bool IsDumpEnabled() const { return !example_dump_tag.IsEmpty(); }
        const hgl::AnsiString & GetDumpTag() const { return example_dump_tag; }
    };
}
