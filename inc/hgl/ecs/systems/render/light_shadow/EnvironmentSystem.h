#pragma once

#include<hgl/ecs/systems/render/RenderSystem.h>
#include<hgl/ecs/core/entity/EntityHandle.h>
#include<hgl/ecs/systems/render/light_shadow/SkyEnvironmentConfig.h>
#include<hgl/scene/vulkan/assets/PrimitiveAsset.h>
#include<hgl/scene/texture/TextureMipStreaming.h>
#include<hgl/scene/vulkan/assets/EnvironmentAssetRegistry.h>
#include<hgl/core/ResourceHolderRights.h>
#include<hgl/scene/ubo/EnvironmentInfo.h>
#include<hgl/render/vulkan/VK.h>
#include<hgl/type/String.h>
#include<hgl/core/ResourceHandle.h>
#include<memory>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::scene
{
    class RenderContext;
    class EnvironmentManager;
    class GraphicsContext;
}

namespace hgl
{

    namespace ecs
    {
        /**
         * EnvironmentSystem
         *
         * 世界环境（**天空 / IBL**）编辑入口（瘦转发层）。
         * 环境数据与 GPU UBO 统一归 EnvironmentManager（GraphicsContext 模块）所有；
         * 本系统只按所属 world 的 Profile 转发编辑请求，不拥有任何 GPU 资源。
         *
         * 拆域结果（T6a + T6b）：级联阴影托管在 `MainLightShadowSystem`；**光源参数**
         *   （方向 / 颜色 / 强度 / 角径 / 阴影开关）在世界私有**光源行**（`LightSystem` /
         *   `WorldAddresses.addr_lights`）—— 本系统只剩**一个 provider 槽参数块**：
         *   `ambient_env`（环境光 / IBL 句柄）。
         *   ⚠ **2026-10-07：`sky` 段（原 `SkyInfo`）整删**（两个字段全仓无写者，取值搬成
         *   `sky_atmosphere.glsl` 内常量；`addr_sky` 同步退出世界表）⇒ 天空外观的编辑入口不复存在。
         *   见 `doc/future/lighting-shadow-domain-split-plan.md` §3。
         */
        class EnvironmentSystem : public RenderSystem
        {
        private:

            scene::RenderContext *render_context = nullptr;

            // ── 天空实体托管的运行时状态（`SetupSkyEnvironment` 写入）──
            //
            // `GeometryData::SetPrimitiveAsset()` 存的是**指针**（不拷贝），所以
            // `PrimitiveAsset` 必须由本系统持有；而它的 `variants_` 又指向
            // `sky_variant`，两者都得活到实体销毁。
            EntityID  sky_entity_id = EntityID::Invalid();

            scene::PrimitiveVariant sky_variant{};
            scene::PrimitiveAsset   sky_primitive{};

        public:

            /**
             * 一张天空贴图的**引用形态**（rh4-environment-refs）。
             *
             * 环境侧原先跨帧保存 `const Texture*`（非拥有裸指针），违反 T1 契约
             * （「跨帧持有请改持身份并按解析结果 fail-closed」）：纹理被 `TextureManager`
             * 释放/重载后，那两个指针既不能自证有效，也没有任何消费者 —— 它们唯一的用途
             * （读格式判断 LDR）发生在装载的同一次调用里。
             *
             * 现在只记「哪张贴图 + 它在 bindless 表里的槽 + 该图自身的格式与 mip」：
             *   · `unique_id` 是 `Texture::GetUniqueID()`（进程级单调，**永不复用**）；
             *   · `bindless` 是 1-based 槽号，槽号会被回收再分配 ⇒ **槽号不是身份**；
             *   · 需要纹理对象时当场装/解析并只在本调用内借用，指针不外存。
             */
            struct SkyTextureBinding
            {
                uint64_t unique_id = 0;                     ///< 纹理唯一身份；0 = 未绑定
                uint32_t bindless  = 0;                     ///< 1-based bindless 槽；0 = 未注册
                uint32_t mips      = 0;                     ///< mip 级数（仅预滤波图有意义）
                VkFormat format    = VK_FORMAT_UNDEFINED;    ///< 装载期读到的格式（LDR 判据）
                hgl::TextureHandle handle;                   ///< 异步加载中的纹理句柄（跨帧身份）
                hgl::OSString pending_uri;                   ///< 等待就绪的来源 URI

                /**
                 * 消费者份额（c24c-texture-shares）。
                 *
                 * 这张图的 bindless 句柄是**直接塞进 env profile** 的 —— 它既不进材质
                 * 纹理行（c24d 的行可达性查不到），也不进任何命令单元的用途集合。
                 * 没有份额时，纹理退休侧对「天空还在采样它」完全不可查，只能靠
                 * 「谁创建谁持有」。持有份额后，`RetireTextureAsset` 会拒绝退休，
                 * 直到最后一份归还（本对象被重置或环境被销毁）。
                 */
                ResourceHolderShare<TextureAssetTag> share;

                bool IsBound() const { return unique_id != 0 && bindless != 0; }
            };

            /**
             * 记录下来的绑定是否仍指向**同一张**贴图。
             *
             * 只比槽号不够：槽会被退休并重新发给另一张图 ⇒ 同槽号可以是不同的图。
             * 判据是身份相同且槽有效；槽号变了但身份相同 ⇒ 仍视为同图（只需刷新槽）。
             */
            static bool IsBindingCurrent(const SkyTextureBinding &binding, const uint64_t unique_id)
            {
                return unique_id != 0 && binding.unique_id == unique_id && binding.bindless != 0;
            }

        public:
            /// 启用辐照度流送。必须在 SetupSkyEnvironment 之前调用；max_dimension=0 关闭。
            void SetAmbientIrradianceStreamPolicy(const hgl::scene::TextureMipPolicy &policy)
            { ambient_irradiance_stream_policy = policy; }

        private:

            /// 三张天空贴图的绑定记录（无 IBL 数据时为默认值 = 未绑定）。
            SkyTextureBinding sky_irradiance_binding;
            SkyTextureBinding sky_prefilter_binding;
            SkyTextureBinding sky_brdf_lut_binding;

            /// 仅环境辐照度（低频漫反射）可固定上限流送；预滤波携带粗糙度LOD语义保持完整加载。
            hgl::scene::TextureMipPolicy ambient_irradiance_stream_policy;

            /// 本次托管的完整配置（阶段 3 的太阳耦合 / SH 重算要回读）。
            SkyEnvironmentConfig sky_config;

            /// 环境资产的消费者份额（c52-environment）。声明在 `environment_registry`
            /// 之前 ⇒ 逆序析构时比它活得久（注册表只持非拥有指针）。
            ///
            /// 目前只有一个消费者会跨帧持有环境资产：`EnvironmentAssetObject`
            /// （`AssetFactory` 外壳）。它在持有期内取一份份额，因此
            /// `RequestRelease()` 会等它归还；`EnvironmentSystem` 自己在
            /// `SetupSkyEnvironment(uri)` 里只做**同一次调用内**的解析，不需要份额。
            ResourceHolderRegistry<EnvironmentTag> environment_holders;

            /// `env:` URI 的解析缓存（`SetupSkyEnvironment(uri)` 用；`env:@Name` 依赖它）。
            /// 生命周期跟随本系统，因此同一份资产在反复热切之间只解析一次。
            ///
            /// **域边界**：这里只有 CPU 侧参数（`EnvironmentSpec`）；GPU 侧的 env
            /// profile（`ambient_env` 参数块 / 天空贴图句柄）归
            /// `scene::EnvironmentManager`。两者之间没有份额 —— 本表删掉一份资产
            /// 不会让任何 profile 失效。
            scene::EnvironmentAssetRegistry environment_registry;

            ::hgl::render::EnvProfileID ResolveProfileID() const;
            scene::EnvironmentManager *ResolveManager();
            scene::GraphicsContext *ResolveGraphicsContext();

            /// 装载单张贴图并按投影形态注册 bindless。
            /// 成功时把「身份 + 槽 + mip + 格式」写进 `binding_out`（失败置默认值并返回 false）；
            /// **不再回填裸指针**：调用方需要纹理对象时当次解析、当次使用。
            bool LoadSkyTexture(const OSString &uri, SkyTextureBinding *binding_out, bool allow_irradiance_stream=false);
            bool BindSkyTexture(SkyTextureBinding &binding, ::hgl::render::vulkan::Texture *texture, const OSString &uri);
            bool TryCompleteSkyIBL();
            bool sky_ibl_pending = false;

            /// 上一次参与 SH 合成的太阳快照（方向 / 颜色 / 强度）：三者都没变就不重算、不标脏。
            math::Vector4f sky_last_sun_dir = math::Vector4f(0.0f, 0.0f, 0.0f, 0.0f);
            math::Vector4f sky_last_sun_color = math::Vector4f(0.0f, 0.0f, 0.0f, 0.0f);
            float sky_last_sun_intensity = 0.0f;

            /// 是否已经写过一次 SH（首次必须写；之后只在太阳动了才写）。
            bool sky_sh_written = false;

            /// 是否处于托管状态（可能没有视觉天空实体：`SHLightOnly` 只托管天光）。
            bool sky_managed = false;

            /// 读主光源行 0 + `sky_config.sh_params` 重算 9 个 SH 系数并写入 `ambient_env`。
            /// 没有 `ambient_env` 参数块时返回 false（未做任何修改）。
            bool WriteSkySHFromMainLight();

            /// `[sun]` 基准（`sky_config.sun_present` 时）→ `LightSystem` 世界主光源行 0。
            /// LightSystem 未注册 ⇒ 记警告并跳过（行表编辑权归 LightSystem，不绕道直写）。
            void SyncSunToMainLight();

        public:

            EnvironmentSystem(const std::string &name = "EnvironmentSystem");
            ~EnvironmentSystem() override;

            /**
             * @brief 世界关闭：归还三张天空贴图的消费者份额。
             *
             * 份额在本系统随世界销毁时才算归还 —— 世界若晚于 `TextureManager` 的
             * 份额注册表消亡，责任只能进孤儿台账（关闭报告判定不干净）。
             * 因此在 ECS 的系统关闭点显式归还，早于图形上下文封口。
             */
            void Shutdown() override
            {
                ReleaseSkyBindings();
            }

            /// 归还三张天空贴图的份额并清空绑定（幂等）。
            void ReleaseSkyBindings();

            void SetRenderContext(scene::RenderContext *ctx) { render_context = ctx; }

            /// 三张天空贴图的绑定记录（诊断 / 热切核对用；无 IBL 数据时皆为未绑定）。
            const SkyTextureBinding &GetSkyIrradianceBinding() const { return sky_irradiance_binding; }
            const SkyTextureBinding &GetSkyPrefilterBinding()  const { return sky_prefilter_binding; }
            const SkyTextureBinding &GetSkyBRDFLutBinding()    const { return sky_brdf_lut_binding; }

            // 环境光 provider 槽（`ambient_light_provider`）的参数块。
            // 修改后需调用 MarkAmbientEnvDirty()。
            scene::AmbientEnvInfo *EditAmbientEnvInfo();
            // 2026-10-10（审计 §1.1）：`GetAmbientEnvInfo()` / `SetAmbientEnvInfo()` 全仓零调用者 ⇒ 删除
            //（读写都走 `EditAmbientEnvInfo()` + `MarkAmbientEnvDirty()`）。
            void MarkAmbientEnvDirty();

            /**
             * 配置 LDR 环境光曝光与太阳光强度动态调制（仅对 LDR 生效）
             * @param enable 是否启用 LDR 曝光调制
             * @param base_exposure 基准曝光倍率（默认 2.5f）
             * @param sun_scale 太阳高度角与光强调制权重（默认 1.0f）
             * @param min_ambient 夜间 / 太阳落山后的最低环境光保底比例（默认 0.05f）
             */
            void SetLDRExposure(bool enable, float base_exposure = 2.5f, float sun_scale = 1.0f, float min_ambient = 0.05f);

            // ── ambient provider **模块选择**（2026-10-14：从材质 TOML 上移到环境层）──
            //
            // 环境光有两条正交的轴，本系统是它们的**作者侧统一入口**：
            //   · 数据轴 = `EditAmbientEnvInfo()` + `MarkAmbientEnvDirty()`（IBL 句柄）；
            //   · 算法轴 = `SetAmbientProvider()`（用哪个 GLSL 模块，如 `indirect_ibl`）。
            // 材质只声明表面（`material_source_module_name` / `ntb_module_name`），
            // 不再声明 ambient ⇒ 同一套 PBR 材质在任何环境下都能用。
            //
            // `module_name` = GlslModuleRegistry 注册名（`@ulre name`）。
            // 空串 = 回到场景渲染模板默认 provider（`indirect_sky_ambient`）。
            // 返回 false = 环境管理不可用 / profile 无效（未做任何修改）。
            // ⚠ 换模块**必须**同时确认 `ambient_env` 已给有效句柄（IBL 模块采样它）：
            //   选了 IBL 却没给句柄 ⇒ 采样 0 句柄 ⇒ 静默发黑。
            bool SetAmbientProvider(const AnsiString &module_name);
            /// 当前生效的 ambient provider 模块名（空 = 模板默认）。
            const AnsiString &GetAmbientProvider() const;

            // ── 天空 + 天光**统一托管**（数据轴 + 算法轴的组合入口）──
            //
            // 一次调用落成三件事：
            //   1. 视觉天空实体：按 `mode` 选几何体（全天球 / 半球穹顶）、按 `sky_recipe`
            //      选配方（Cube / Octahedral / 2D / 解析大气 —— 配方是投影变体的入口）；
            //   2. 天光数据：按 URI 后缀（`.TexCube` / `.TexOct` / 其余）分别走
            //      `LoadTextureCube` / `LoadTexture2D`，注册 bindless 后写 `AmbientEnvInfo`
            //      （`w` = prefilter 的 mip 级数）；SH 系数直接写 `sh[9]`；
            //   3. 天光算法：`SetAmbientProvider()` 选模块，并把 LDR/HDR 判定落到 `ldr_param`。
            //
            // 「视觉天空」与「天光算法」**解耦**：可以八面体天空配 SH 天光，也可以半球
            //  Lambert 背景配烘焙好的 IBL 天光 —— 两者互不约束。
            //
            // 重复调用等价于「先 `DestroySkyEnvironment()` 再建」，便于运行期热切环境。
            // 失败时不留下半个状态（要么全套就位，要么回到未托管）。
            bool SetupSkyEnvironment(const SkyEnvironmentConfig &config);

            /**
             * 用 `env:` URI 建立天空 + 天光。
             *
             * ```
             * env:file:res/env/sky_34.env.toml   落盘文件
             * env:@Sky34                         表内名字（此前 `RegisterFromToml` 载入过）
             * res/env/sky_34.env.toml            省略类型段，按文件处理
             * ```
             *
             * 内部只做三件事：查表（带缓存）→ `ApplyEnvironmentSpec()` 映射成
             * `SkyEnvironmentConfig` → 调上面的重载。因此语义、日志、失败清理与直接
             * 传配置**完全一致**，URI 只是一个可序列化的入口。
             *
             * 失败（文件不存在 / 解析失败 / 校验不过）时不改变现有环境，返回 false。
             *
             * `technique` = 画质档位在**资产外部**选技术段展开（`SkyTechnique::Default`
             * 沿用资产 `[ambient].mode` 的默认段，行为与单参版本完全一致）：同一份
             * schema-2 资产高配走 `[cubemap]`、低配走 `[octahedral]`、超低配走 SH9。
             */
            bool SetupSkyEnvironment(const OSString &env_uri,
                                     SkyTechnique technique = SkyTechnique::Default);

            /**
             * 预载一个目录里的所有 `.env.toml`（不递归），使 `env:@<name>` 可用。
             *
             * `env:@Name` 只能命中**已注册**条目，而名字写在文件里、无法从 URI 反推路径。
             * 因此「按名字引用」需要先有这一次目录入口（通常开机做一次）：
             *
             * ```cpp
             * env->LoadEnvironmentDirectory(OS_TEXT("ShaderLibrary/asset/environment"));
             * env->SetupSkyEnvironment(OS_TEXT("env:@Sky34.CubeMapIBL"));
             * ```
             *
             * 目录不存在返回 false；单文件失败只计数不影响其它文件。
             */
            bool LoadEnvironmentDirectory(const OSString &directory,
                                          int *out_file_count = nullptr,
                                          int *out_error_count = nullptr);

            /// 本系统持有的 `env:` URI 资产表（诊断 / 外部注册入口）。
            scene::EnvironmentAssetRegistry &GetEnvironmentRegistry()
            {
                return environment_registry;
            }

            /// 反向清理：销毁天空实体、把 `ambient_env` 清零、provider 回到模板默认。
            void DestroySkyEnvironment();

            /// 是否处于天空托管状态（`SHLightOnly` 只有天光、没有视觉天空实体，同样算托管）。
            bool HasSkyEnvironment() const { return sky_managed; }

            /// 天空实体 ID（未托管 = `EntityID::Invalid()`）。
            EntityID GetSkyEntityID() const { return sky_entity_id; }

            /**
             * 写入一组**解析天空梯度** SH9 系数（上冷亮、下暗），仅供没有烘焙数据时兜底。
             *
             * 走 `scene::ComputeSkySH9()`：天空被建模成「天顶→地平线线性渐变 +
             * 下半球地面色 + 太阳方向辐照度」，取闭式 SH 投影。太阳方向 / 颜色 / 强度
             * 取自光源行 0，所以结果与当前光照一致（不是一组写死的常数）。
             */
            void SetDefaultSkyGradientSH();

            /**
             * 按当前主光源重算 SH9 天光（`sh_auto` 且 `sh_track_sun` 时由 `Update()` 调）。
             *
             * 太阳方向变化小于阈值时不重算、不标脏（静态光场景零开销）。
             * @return 是否真的重写了系数
             */
            bool UpdateSkySHFromSun();

            /// 逐帧把天空实体的世界位置钉到主相机（`track_camera` 生效时才动）。
            void Update(float delta_time) override;
        };
    }//namespace ecs
}//namespace hgl
