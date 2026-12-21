#pragma once
#include <hgl/ecs/render/SystemPhases.h>

#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/core/ProfileFrameReader.h>
#include<hgl/type/String.h>
#include<hgl/scene/font/FontSource.h>

#include<vector>

namespace hgl::scene
{
    class FontSource;
    class MonoBitmapFontSource;
}

namespace hgl
{

    namespace ecs
    {
        class Entity;
        class TextComponent;
        class InputSystem;

        /**
         * 屏显 DEBUG PROF 覆盖层（`ULRE_DEBUG.toml` 的 `channels.profui` 开启）。
         *
         * 工作方式：
         * - phase = TickPostCamera，走 `ECSContext::Tick` 的 tick 系统列。
         *   （不能用渲染相位：普通 System 的 Update 只有两个派发口 —— Tick 的
         *   tick 执行列表（SystemRegistry::TickOrder，仅非渲染相位）与 PhaseGraph pass 循环的
         *   RunRenderPhaseUpdates（仅各 pass 的 [startPhase,endPhase] 范围，而
         *   pass 按渲染元素类型分组建）。RenderDebug(13) 不属于任何 pass 的
         *   范围 ⇒ Update 永不执行；PrimitiveOverlayRenderSystem 能跑是因为它是
         *   RenderPipelineDrawSystem，由 draw call 驱动而非相位 Update。）
         *   文本写入发生在 Collect/Batch 之前 ⇒ 面板与所统计的帧同批出图。
         * - 首次启用时强制 `FrameProfiler::SetEnabled(true)` 并加载 8x8 点阵字体
         *   （res/font/FM-T-437.F08），建一个常驻文本行实体池（不销毁、不注销组件）。
         * - 定宽列依赖**空格等宽**：点阵字体的字格推进是 char_width，而
         *   `ParagraphStyle::space_size` 默认 0.5（字高系数）会让空格只有半格，
         *   用空格对齐的列会随名字长度整体左移。因此这里显式把 space_size 设成
         *   `char_width / char_height`（8x8 即 1.0）＝恰好一格。
         * - 每 `kWindowFrames` 次 Update 汇总一次窗口数据（槽耗时/计数 +
         *   `SystemProfiler` 逐系统耗时 + SceneStats），只在文本变化的行上重设内容。
         *
         * 约束（重要）：
         * - **不安装 Text 系统组**：在 Update/Initialize 里注册系统会向
         *   渲染执行列表（SystemRegistry::RenderOrder）追加元素，而该表正被渲染循环迭代 ⇒ 悬垂迭代器。
         *   因此要求宿主应用已装好 Text 组，否则每帧重试并记一次警告。
         * - 窗口帧数按 **Tick 中的 Update 调用次数**计 = 真实帧数
         *   （一次 Tick 对应一次渲染帧）。
         * - 面板显示的是**上一个窗口**的数据（窗口末尾才有汇总值），滞后 ≤ 窗口长度，
         *   对 debug 叠加无碍。
         * - **F1** 运行期切换显示/隐藏（上升沿检测）。F1 在任何配置下都有效：
         *   即使 `channels.profui` 没开（或改了配置没重启进程），按 F1 也会按需
         *   拉起覆盖层；`channels.profui` 只决定"启动即显示"。
         *   隐藏时清屏并照常滚动统计窗口。
         * - 打开/重新显示时**立即**出一版骨架（数值为 0），随后 `kWarmupFrames`
         *   帧就用真实数据替换，避免慢帧率下"按了没反应"的错觉。
         */
        class ProfOverlaySystem : public RenderSystem
        {
        public:
            static constexpr int kMaxLines     = 48;   ///< 文本行池容量
            static constexpr int kWindowFrames = 60;   ///< 汇总窗口（Update 次数）

        private:
            struct Line
            {
                Entity        * entity = nullptr;
                TextComponent * comp   = nullptr;
                AnsiString      text;                  ///< 当前显示的 ASCII 文本（未变化则跳过重排）
            };

        private:
            std::vector<Line> lines;                   ///< 行池（Size = kMaxLines）
            scene::MonoBitmapFontSource * data_source = nullptr;
            scene::FontSourceLease font_source;   ///< 租约：接管非缓存点阵数据源，随系统销毁
            bool   active  = false;                    ///< 已完成懒初始化
            bool   failed  = false;                    ///< 初始化失败 ⇒ 永久停用
            uint64_t window_t0    = 0;                 ///< 窗口起点（GetUptimeUs）
            uint64_t window_calls = 0;                 ///< 窗口内已计 Update 次数

            InputSystem * input_system = nullptr;      ///< 懒查找（F1 边沿检测用）
            bool   f1_prev = false;                    ///< 上一帧 F1 电平
            bool   visible = true;                     ///< F1 切换的显示开关
            bool   disabled = false;                   ///< Disable() 强制停用（自检像素对拍用）
            const profile::ProfileFrameStore * unified_store = nullptr;
            profile::ProfileReadCursor unified_cursor;
            profile::FrameSnapshot unified_latest;
            bool unified_has_frame = false;

        public:
            ProfOverlaySystem();
            ~ProfOverlaySystem() override;

            void Update(float deltaTime) override;

            /// 外部强制停用（像素摘要自检等要求干净回缓存的场景）：
            /// 覆盖层永不建立、永不显示，F1 也不再生效；已激活时再调用会立即清屏。
            void Disable();

            /// 绑定统一帧存储；覆盖层只用自己的只读游标，不消费或清空其他消费者窗口。
            void SetProfileFrameStore(const profile::ProfileFrameStore * store);

        private:
            /// 懒初始化：检查 Text 组、加载字体、建行池。失败返回 false。
            bool Setup();

            /// 汇总一个窗口并刷新全部行（wall_us = 本窗口墙钟微秒）
            void Rebuild(uint64_t wall_us);

            /// 写第 idx 行：文本未变化则跳过；color 为 packUnorm4x8
            void PutLine(int idx, uint32_t color, const char * ascii, int len);

            /// F1 切换：隐藏时立即清空所有行并重置统计窗口
            void SetVisible(bool on);
        };
    }//namespace ecs
}//namespace hgl
