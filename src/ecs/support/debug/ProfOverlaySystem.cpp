#include <hgl/ecs/render/SystemPhases.h>
#include <hgl/ecs/render/SystemGroupPolicy.h>
#include<hgl/ecs/support/debug/ProfOverlaySystem.h>

#include<hgl/color/Color4ub.h>
#include<hgl/ecs/components/TextComponent.h>
#include<hgl/ecs/render/vulkan/Context.h>
#include<hgl/ecs/core/render/PhaseGraph.h>
#include<hgl/ecs/support/storage/ComponentTypeTable.h>
#include<hgl/ecs/support/storage/FrameProfiler.h>
#include<hgl/ecs/systems/tick/InputSystem.h>
#include<hgl/scene/font/FontSource.h>
#include<hgl/scene/font/MonoBitmapFontSource.h>
#include<hgl/scene/font/FontSourceRegistry.h>
#include<hgl/scene/font/TextCharSSBO.h>
#include<hgl/time/Time.h>

#include<cstdio>

#include<hgl/mtl/MtlIncludes.h>

namespace hgl::ecs
{
    namespace
    {
        /// ExecutionPhase 0..17 的短名（面板 11 列宽）
        const char * const kPhaseNames[18] =
        {
            "TickInput",  "TickPhysics", "TickTransform", "TickCamera", "TickPostCamera",
            "SwapNextImg","PreBegin",    "Collect",       "Batch",      "BufCommit",
            "BufUpload",  "FrameSync",   "DrawSubmit",    "Debug",      "UI2D",
            "Overlay",    "Stat",        "Submit",
        };

        constexpr int kTopModules = 12;   ///< MODULES 段显示前 N 个系统
        constexpr int kWarmupFrames = 10; ///< 刚打开覆盖层时先攒这么少帧就刷新一次，尽快有真实数据
        constexpr int kMaxTextLen = 240;  ///< 单行字符上限（ASCII）

        U16String MakeU16(const char * ascii, int len)
        {
            if (len < 0)   len = 0;
            if (len > kMaxTextLen) len = kMaxTextLen;

            u16char buf[kMaxTextLen + 1];

            for (int i = 0; i < len; ++i)
                buf[i] = static_cast<u16char>(static_cast<uint8_t>(ascii[i]));

            return U16String(buf, len);
        }

        /// snprintf 返回值夹到安全偏移（防超缓冲）
        inline int ClampOff(int off)
        {
            if (off < 0) return 0;
            return off > 200 ? 200 : off;
        }

        const char *SampleStateName(profile::SampleState state)
        {
            switch (state)
            {
                case profile::SampleState::Pending: return "PENDING";
                case profile::SampleState::Complete: return "COMPLETE";
                case profile::SampleState::Partial: return "PARTIAL";
                case profile::SampleState::Unsupported: return "UNSUPPORTED";
                case profile::SampleState::Dropped: return "DROPPED";
                case profile::SampleState::Error: return "ERROR";
                case profile::SampleState::NotExecuted: return "NOT_RUN";
                default: return "UNKNOWN";
            }
        }
    }//anonymous

    ProfOverlaySystem::ProfOverlaySystem()
        : RenderSystem("ProfOverlay")
    {
        // 必须用 tick 相位：普通 System 的 Update 只由 Tick(tick 执行列表) 或
        // PhaseGraph pass 范围派发；渲染相位 RenderDebug 不在任何 pass 范围内 ⇒ 永不执行。
        SetExecutionPhase(ExecutionPhase::TickPostCamera);
    }

    ProfOverlaySystem::~ProfOverlaySystem()
    {
        // 不销毁实体/字体：实体生命周期归世界，FontSource 按世界存活惯例随进程释放
        // （与 TextDrawMonoBitmap 示例一致；析构期上下文已不可用，无法安全回收）。
    }

    bool ProfOverlaySystem::Setup()
    {
        if (!context)
        {
            failed = true;
            return false;
        }

        // 绝不在此注册系统（会动正被迭代的渲染执行列表）⇒ 只依赖宿主已装好的 Text 组。
        if (!context->GetSystemRegistry().IsSystemGroupInstalled(ToSystemGroupKey(SystemGroupID::Text)))
        {
            static bool s_warned = false;
            if (!s_warned)
            {
                s_warned = true;
                LogWarningF("profui: Text system group not installed, overlay waits for it");
            }
            return false;   // 不置 failed ⇒ 下个 Update 再试（只是一次 bool 检查）
        }

        // 点阵字体：创建 + 加载 + 接管一步完成（数据源与聚合体都归注册表）。
        // `data_source` 由工厂回填为**非拥有**观察指针（有效期 = 租约有效期）。
        data_source = nullptr;
        font_source = scene::AdoptMonoBitmapFont(OS_TEXT("res/font/FM-T-437.F08"), 8, 8, "ProfOverlay", &data_source);

        if (!font_source || !data_source)
        {
            data_source = nullptr;
            failed = true;
            LogErrorF("profui: bitmap font load failed: res/font/FM-T-437.F08");
            return false;
        }

        // 点阵字体的字格是 char_width × char_height 的固定格子（metrics.adv_x = char_width）。
        // 但 ParagraphStyle::space_size 默认 0.5（字高系数）⇒ 空格只推进半格，
        // 用空格对齐的定宽列会随 name 长度整体左移。这里把空格设成恰好一格宽。
        scene::layout::ParagraphStyle para;

        if (data_source->GetCharHeight() > 0)
            para.space_size = static_cast<float>(data_source->GetCharWidth())
                            / static_cast<float>(data_source->GetCharHeight());

        para.full_space_size = para.space_size * 2.0f;

        lines.resize(kMaxLines);

        for (int i = 0; i < kMaxLines; ++i)
        {
            Line & l = lines[i];

            l.entity = context->CreateEntity();
            if (!l.entity)
            {
                failed = true;
                LogErrorF("profui: entity pool creation failed at line {}", i);
                return false;
            }

            l.comp = l.entity->AddComponent<TextComponent>();
            if (!l.comp)
            {
                failed = true;
                LogErrorF("profui: TextComponent attach failed at line {}", i);
                return false;
            }

            l.comp->SetFontSource(font_source.Get());
            l.comp->SetParagraphStyle(para);
            l.comp->SetStartPosition(scene::layout::TEXT_COORD_VEC{ 6, 6 + i * 10 });
            l.comp->SetRenderLayer(::hgl::mtl::RenderLayer::Overlay);
        }

        return true;
    }

    void ProfOverlaySystem::Update(float /*deltaTime*/)
    {
        if (disabled)
            return;   // Disable() 强制停用（自检像素对拍等场景）

        // 通道运行期不可变（ULRE_DEBUG.toml 只在启动读取一次）⇒ 函数本地 static 缓存。
        // 通道只决定"启动时是否自动显示"；F1 在任何情况下都能按需拉出覆盖层，
        // 免得改完配置忘了重启进程就以为功能坏了。
        static const bool s_channel = ULRE_DEBUG_ON(ProfUI);
        static bool       s_logged  = false;

        if (!s_logged)
        {
            s_logged = true;

            if (s_channel)
            {
                LogInfoF("profui: 通道已开启，启动即显示覆盖层（F1 切换）");
            }
            else
            {
                LogInfoF("profui: 通道未开启（ULRE_DEBUG.toml 的 channels.profui = true），可随时按 F1 显示");
            }
        }

        // F1 电平 ⇒ 自行做上升沿，避免按住连切。通道关闭时也查（每帧一次电平读，代价可忽略）。
        if (!input_system)
            input_system = context->GetSystem<InputSystem>().get();

        bool f1_pressed = false;

        if (input_system)
        {
            const bool f1 = input_system->IsKeyDown(io::KeyboardButton::F1);

            f1_pressed = (f1 && !f1_prev);
            f1_prev    = f1;
        }

        if (unified_store)
        {
            profile::FrameSnapshot snapshot;
            while (unified_cursor.Poll(snapshot))
            {
                unified_latest = snapshot;
                unified_has_frame = true;
            }
        }

        if (!active)
        {
            if (!s_channel && !f1_pressed)
                return;   // 通道关闭且未按 F1 ⇒ 不做任何事

            if (failed || !Setup())
                return;

            FrameProfiler::SetEnabled(true);   // 覆盖层存在即强制计时

            active  = true;
            visible = true;

            Rebuild(0);                        // 立即出一版骨架，按 F1 即时可见
            window_t0    = GetUptimeUs();
            window_calls = kWindowFrames - kWarmupFrames;   // 首个窗口短一些，尽快换成真实数据

            return;                            // 这次的 F1 用于开启，不再翻转
        }

        if (f1_pressed)
            SetVisible(!visible);

        // Tick 中每真实帧调用一次 Update ⇒ window_calls 即真实帧数。
        if (++window_calls < kWindowFrames)
            return;

        const uint64_t wall = GetUptimeUs() - window_t0;

        if (visible)
            Rebuild(wall);

        FrameProfiler::Reset();   // 连同 SystemProfiler / 计数槽一起清零

        window_t0    = GetUptimeUs();
        window_calls = 0;
    }

    void ProfOverlaySystem::SetVisible(bool on)
    {
        if (visible == on)
            return;

        visible = on;

        if (on)
        {
            // 立即出骨架：否则要等满一个窗口（60 帧）才有文字，慢帧率下像"没反应"
            Rebuild(0);
            window_calls = kWindowFrames - kWarmupFrames;
        }
        else
        {
            // 立即清屏；统计窗口照常滚动，重新显示时第一帧就有新数据
            for (int i = 0; i < static_cast<int>(lines.size()); ++i)
                PutLine(i, 0u, "", 0);

            window_calls = 0;
        }

        FrameProfiler::Reset();
        window_t0 = GetUptimeUs();
    }

    void ProfOverlaySystem::SetProfileFrameStore(const profile::ProfileFrameStore * store)
    {
        if (unified_store == store)
            return;
        unified_store = store;
        unified_cursor.SetSource(store);
        unified_has_frame = false;
        if (visible && active)
            Rebuild(0);
    }

    void ProfOverlaySystem::Disable()
    {
        if (disabled)
            return;

        disabled = true;

        // 已激活过 ⇒ 立即清屏；未激活 ⇒ Update 首帧就返回，行池根本不会建立。
        if (active && visible)
            SetVisible(false);
        else
            visible = false;
    }

    void ProfOverlaySystem::PutLine(int idx, uint32_t color, const char * ascii, int len)
    {
        if (idx < 0 || idx >= kMaxLines || idx >= static_cast<int>(lines.size()))
            return;

        Line & l = lines[idx];
        if (!l.comp)
            return;

        if (len < 0) len = 0;

        AnsiString cur(ascii, len);
        if (cur == l.text)
            return;   // 未变化 ⇒ 不 Touch Content，避免每帧无谓重排

        l.comp->SetText(MakeU16(ascii, len));

        scene::layout::CharStyle cs;
        cs.text_color = color;
        cs.scale      = 1.0f;   // 原生 8x8，不放大；行距 10px
        l.comp->SetCharStyle(cs);

        l.text = cur;
    }

    void ProfOverlaySystem::Rebuild(uint64_t wall_us)
    {
        // wall_us = 0 ⇒ 刚打开、还没攒够一个窗口：只出骨架，所有数值按 0 显示
        const bool   have_wall = wall_us > 0;
        const double pct_den   = have_wall ? static_cast<double>(wall_us) : 1.0;
        const double inv       = 1.0 / static_cast<double>(kWindowFrames);
        const double fps       = have_wall ? static_cast<double>(kWindowFrames) * 1e6 / pct_den : 0.0;
        const double frame_ms  = have_wall ? static_cast<double>(wall_us) * 1e-3 * inv : 0.0;
        const double attr_ms  = static_cast<double>(FrameProfiler::SumUs()) * 1e-3 * inv;
        const double unattr_ms = frame_ms > attr_ms ? frame_ms - attr_ms : 0.0;

        const Color4ub c_header(255, 220,  60, 255);   // 黄：总览行
        const Color4ub c_title (255, 180, 100, 255);   // 橙：段标题
        const Color4ub c_white (255, 255, 255, 255);
        const Color4ub c_gray  (160, 160, 160, 255);
        const Color4ub c_cyan  ( 80, 220, 255, 255);
        const Color4ub c_green (120, 255, 120, 255);
        const Color4ub c_red   (255,  80,  80, 255);

        char buf[256];
        int  n   = 0;
        int  len = snprintf(buf, sizeof(buf),
                            "ULRE PROF   FPS %7.1f   FRAME %7.2f   ATTR %7.2f   UNATTR %7.2f  ms",
                            fps, frame_ms, attr_ms, unattr_ms);
        PutLine(n++, c_header.packUnorm4x8(), buf, len);

        // ── STAGES：16 个互不重叠的顶层槽（17..23 属 SUB 明细），每行 2 对定宽列 ──
        len = snprintf(buf, sizeof(buf), "== STAGES ms/frame | %%wall ==");
        PutLine(n++, c_title.packUnorm4x8(), buf, len);

        int tops[32];
        int ntop = 0;
        for (int i = 0; i < static_cast<int>(FrameProfileSlot::Count); ++i)
        {
            if (i >= static_cast<int>(FrameProfileSlot::CollectPreScan) &&
                i <= static_cast<int>(FrameProfileSlot::BatchFinalize))
                continue;   // SUB 段单独显示，避免与父槽混排
            tops[ntop++] = i;
        }

        for (int i = 0; i < ntop; i += 2)
        {
            const FrameProfileSlot a = static_cast<FrameProfileSlot>(tops[i]);

            const uint64_t ua   = FrameProfiler::GetUs(a);
            const double   a_ms = static_cast<double>(ua) * 1e-3 * inv;
            const double   a_pct= static_cast<double>(ua) * 100.0 / pct_den;

            if (i + 1 < ntop)
            {
                const FrameProfileSlot b = static_cast<FrameProfileSlot>(tops[i + 1]);

                const uint64_t ub   = FrameProfiler::GetUs(b);
                const double   b_ms = static_cast<double>(ub) * 1e-3 * inv;
                const double   b_pct= static_cast<double>(ub) * 100.0 / pct_den;

                len = snprintf(buf, sizeof(buf), "%-18.18s %7.2f %6.1f   %-18.18s %7.2f %6.1f",
                               GetFrameProfileSlotName(a), a_ms, a_pct,
                               GetFrameProfileSlotName(b), b_ms, b_pct);

                PutLine(n++, (a_pct > 30.0 || b_pct > 30.0) ? c_red.packUnorm4x8()
                                                            : c_white.packUnorm4x8(),
                        buf, len);
            }
            else
            {
                len = snprintf(buf, sizeof(buf), "%-18.18s %7.2f %6.1f",
                               GetFrameProfileSlotName(a), a_ms, a_pct);

                PutLine(n++, (a_pct > 30.0) ? c_red.packUnorm4x8() : c_white.packUnorm4x8(),
                        buf, len);
            }
        }

        // ── SUB：Collect/Batch 的内部拆分明细（与父槽重叠，仅供定位）──────────
        len = snprintf(buf, sizeof(buf), "== SUB (of Collect/Batch, overlap parents) ==");
        PutLine(n++, c_title.packUnorm4x8(), buf, len);

        for (int i = static_cast<int>(FrameProfileSlot::CollectPreScan);
                i <= static_cast<int>(FrameProfileSlot::BatchFinalize); i += 3)
        {
            int off = 0;
            buf[0] = 0;

            for (int k = i; k < i + 3 && k <= static_cast<int>(FrameProfileSlot::BatchFinalize); ++k)
                off += snprintf(buf + off, sizeof(buf) - off, "%-20.20s%7.2f  ",
                                GetFrameProfileSlotName(static_cast<FrameProfileSlot>(k)),
                                static_cast<double>(FrameProfiler::GetUs(static_cast<FrameProfileSlot>(k))) * 1e-3 * inv);

            off = ClampOff(off);
            PutLine(n++, c_gray.packUnorm4x8(), buf, off);
        }

        // ── MODULES：按窗口耗时降序的前 N 个系统 ──────────────────────────────
        std::vector<SystemProfileEntry> entries;
        SystemProfiler::Snapshot(entries);

        len = snprintf(buf, sizeof(buf), "== MODULES top%d ==", kTopModules);
        PutLine(n++, c_title.packUnorm4x8(), buf, len);

        len = snprintf(buf, sizeof(buf), "%-24.24s %-11.11s %8s %6s %8s",
                       "NAME", "PHASE", "ms", "%wall", "calls");
        PutLine(n++, c_title.packUnorm4x8(), buf, len);

        const int total = static_cast<int>(entries.size());
        std::vector<char> taken(total, 0);

        for (int rank = 0; rank < kTopModules && rank < total; ++rank)
        {
            int      best = -1;
            uint64_t best_us = 0;

            for (int i = 0; i < total; ++i)
            {
                if (!taken[i] && entries[i].us > best_us)
                {
                    best_us = entries[i].us;
                    best = i;
                }
            }

            if (best < 0)
                break;

            taken[best] = 1;

            const SystemProfileEntry & e = entries[best];
            const uint32_t phase = e.phase < 18 ? e.phase : 17;

            len = snprintf(buf, sizeof(buf), "%-24.24s %-11.11s %8.2f %6.1f %8u",
                           e.name.c_str(), kPhaseNames[phase],
                           static_cast<double>(e.us) * 1e-3,
                           static_cast<double>(e.us) * 100.0 / pct_den,
                           static_cast<unsigned>(e.calls));
            PutLine(n++, c_cyan.packUnorm4x8(), buf, len);
        }

        // ── COUNTS：每帧平均工作量 ────────────────────────────────────────────
        len = snprintf(buf, sizeof(buf), "== COUNTS avg/frame ==");
        PutLine(n++, c_title.packUnorm4x8(), buf, len);

        {
            int off = 0;
            buf[0] = 0;

            for (int i = 0; i <= static_cast<int>(FrameProfileCount::CollectCalls); ++i)
            {
                const FrameProfileCount c = static_cast<FrameProfileCount>(i);

                off += snprintf(buf + off, sizeof(buf) - off, "%-18.18s %8.0f ",
                                GetFrameProfileCountName(c),
                                static_cast<double>(FrameProfiler::GetCount(c)) * inv);
            }

            off = ClampOff(off);
            PutLine(n++, c_white.packUnorm4x8(), buf, off);
        }

        // ── UNIFIED：统一帧存储独立游标视图（不消费/清空他人窗口）────────────
        if (unified_store)
        {
            len = snprintf(buf, sizeof(buf), "== UNIFIED cursor (independent) ==");
            PutLine(n++, c_title.packUnorm4x8(), buf, len);

            if (!unified_has_frame)
            {
                len = snprintf(buf, sizeof(buf), "waiting for sealed frame; delivered=%llu gaps=%llu",
                               static_cast<unsigned long long>(unified_cursor.Delivered()),
                               static_cast<unsigned long long>(unified_cursor.Gaps()));
                PutLine(n++, c_gray.packUnorm4x8(), buf, len);
            }
            else
            {
                const profile::FrameSnapshot &snap = unified_latest;
                uint32 present = 0;
                for (uint32 i = 0; i < profile::kProfileSourceCount; ++i)
                {
                    if (snap.source_status[i].state != profile::SampleState::NotExecuted)
                        ++present;
                }
                const double coverage = static_cast<double>(present) * 100.0
                                      / static_cast<double>(profile::kProfileSourceCount);
                len = snprintf(buf, sizeof(buf),
                               "serial %llu rev %llu overall %s cov %.0f%% CPU %s GPU %s",
                               static_cast<unsigned long long>(snap.serial),
                               static_cast<unsigned long long>(snap.revision),
                               SampleStateName(snap.overall.state), coverage,
                               SampleStateName(snap.source_status[static_cast<uint32>(profile::ProfileSource::Cpu)].state),
                               SampleStateName(snap.source_status[static_cast<uint32>(profile::ProfileSource::Gpu)].state));
                PutLine(n++, c_cyan.packUnorm4x8(), buf, len);

                uint64 inclusive_ns = 0;
                uint64 exclusive_ns = 0;
                uint64 cpu_spans = 0;
                uint64 gpu_spans = 0;
                const profile::ProfileMergedFrame *cpu =
                    &snap.source_data[static_cast<uint32>(profile::ProfileSource::Cpu)];
                for (int s = 0; s < cpu->spans.GetCount(); ++s)
                {
                    const profile::ProfileSpan &span = cpu->spans[s];
                    if (span.open || span.end_ns < span.begin_ns)
                        continue;
                    const uint64 duration = span.end_ns - span.begin_ns;
                    inclusive_ns += duration;
                    if (span.context.domain == profile::SpanDomain::GPU)
                        ++gpu_spans;
                    else
                        ++cpu_spans;
                    uint64 child_sum = 0;
                    for (int c = 0; c < cpu->spans.GetCount(); ++c)
                    {
                        const profile::ProfileSpan &child = cpu->spans[c];
                        if (child.context.parent == span.context.span && !child.open
                         && child.end_ns >= child.begin_ns)
                            child_sum += child.end_ns - child.begin_ns;
                    }
                    exclusive_ns += duration > child_sum ? duration - child_sum : 0;
                }
                for (uint32 i = 0; i < profile::kProfileSourceCount; ++i)
                {
                    const profile::ProfileMergedFrame &frame = snap.source_data[i];
                    for (int s = 0; s < frame.spans.GetCount(); ++s)
                    {
                        const profile::ProfileSpan &span = frame.spans[s];
                        if (i == static_cast<uint32>(profile::ProfileSource::Cpu))
                            continue;
                        if (!span.open && span.end_ns >= span.begin_ns)
                        {
                            inclusive_ns += span.end_ns - span.begin_ns;
                            ++gpu_spans;
                        }
                    }
                }
                len = snprintf(buf, sizeof(buf),
                               "spans cpu %llu gpu %llu | incl %8.3f excl %8.3f ms",
                               static_cast<unsigned long long>(cpu_spans),
                               static_cast<unsigned long long>(gpu_spans),
                               static_cast<double>(inclusive_ns) * 1e-6,
                               static_cast<double>(exclusive_ns) * 1e-6);
                PutLine(n++, c_white.packUnorm4x8(), buf, len);

                len = snprintf(buf, sizeof(buf), "values %d aggregates %d | delivered %llu gaps %llu",
                               cpu->values.GetCount(), cpu->aggregates.GetCount(),
                               static_cast<unsigned long long>(unified_cursor.Delivered()),
                               static_cast<unsigned long long>(unified_cursor.Gaps()));
                PutLine(n++, c_gray.packUnorm4x8(), buf, len);
            }
        }

        // ── SCENE：参与自适应图构建的渲染组 ───────────────────────────────────
        const SceneStats stats = GatherSceneStats(context);

        len = snprintf(buf, sizeof(buf), "== SCENE ==");
        PutLine(n++, c_title.packUnorm4x8(), buf, len);

        len = snprintf(buf, sizeof(buf), "groups %3u   hash %016llx",
                       static_cast<unsigned>(stats.active_render_groups.size()),
                       static_cast<unsigned long long>(stats.GetHash()));
        PutLine(n++, c_green.packUnorm4x8(), buf, len);

        {
            int off = snprintf(buf, sizeof(buf), "  ");
            for (const std::string & g : stats.active_render_groups)
                off += snprintf(buf + off, sizeof(buf) - off, "%-18.18s", g.c_str());

            off = ClampOff(off);
            PutLine(n++, c_green.packUnorm4x8(), buf, off);
        }

        // 其余行池清空（隐藏）
        for (; n < kMaxLines; ++n)
            PutLine(n, 0, "", 0);
    }
}//namespace hgl::ecs
