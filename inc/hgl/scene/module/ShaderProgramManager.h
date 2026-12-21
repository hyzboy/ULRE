#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/mtl/MtlIncludes.h>

#include<hgl/scene/module/GraphModule.h>
#include<hgl/scene/core/CredentialRetireBook.h>
#include<hgl/scene/module/ShaderProgramLinkCache.h>
#include<hgl/scene/module/ShaderStageModuleCache.h>
#include<hgl/render/vulkan/VKShaderProgram.h>
#include<hgl/render/vulkan/VKShaderModule.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceBorrow.h>
#include<hgl/render/vulkan/ResourceRetirementRing.h>
#include<hgl/render/vulkan/ResourceUseIndex.h>
#include<hgl/render/vulkan/DeviceRuntimeState.h>
#include<hgl/type/UnorderedMap.h>
#include <hgl/render/vulkan/VkFwd.h>

namespace hgl::mtl
{
    struct MaterialBuildRequest;
    struct ResolvedMaterial;
    struct PassProfileRequest;
}
namespace hgl::mtl
{
    class ShaderCreateInfo;
    class ShaderCreateInfoMap;
    class ShaderBuildContext;
}

namespace hgl::scene{

class GeometryVertexFormat;

/// compute 管线身份（与图形管线同一资源大类 `Pipeline`，域独立）。
using ComputePipelineHandle = ResourceHandle<PipelineTag>;



// SceneGraph policy for the existing material provider shapes. Callers that
// need a route selected from material data use this before acquiring a program.
bool SelectCurrentScenePassProfileRequest(
    const ::hgl::mtl::ResolvedMaterial &definition,
    const ::hgl::mtl::MaterialBuildRequest &request,
    ::hgl::mtl::PassProfileRequest &out_request);

GRAPH_MODULE_CLASS(ShaderProgramManager)
{
private:

    ShaderStageModuleCache shader_module_cache;
    ShaderProgramLinkCache shader_program_cache;

    /// L1：变体键 → program link 键。
    ///
    /// 变体键（`::hgl::mtl::ComputeMaterialProgramManifestKey`：材质定义 + 已解析构建请求
    /// + 设备 profile 的纯内存哈希）**完整决定** program link —— 发行形态本来就
    /// 靠这条不变量查表取 SPV，这里只是同一不变量在内存里的复用。
    ///
    /// 存键而不是存指针：program 销毁走 `Destroy()`，那样会留下悬垂指针；存键则
    /// 由 `shader_program_cache` 的删除自然失效（查不到即当 miss）。
    UnorderedMap<uint64, ::hgl::mtl::ShaderProgramKey> variant_program_cache;

    /// 材质程序身份表（rh7-program-retire）：管理器是**唯一所有者**。
    ///
    /// 取代旧的「全局自增 id + 引用计数」材质表：旧表归零后条目仍在，按 id 取用会把
    /// 引用计数从 0 加回来（已释放又被复活），而 CMCore 不提供「只注销身份、不销毁
    /// 载荷」的原语（清空表会无条件 delete 全部值），因此无法在其上叠加 GPU 在飞保活。
    /// 槽位表按 (index,generation) 发身份：`ReleaseSlot`/退役即让身份失效，
    /// 同址重建的新程序不会命中旧句柄。消费者引用 = 借用数。
    using ShaderProgramSlotMap = GenerationalSlotMap<ShaderProgramTag, ::hgl::render::vulkan::ShaderProgram>;

    ShaderProgramSlotMap shader_program_slots;

    /// GPU 在飞保活退役队列与环（rh7-program-retire）。环只泵自己入队的载荷
    /// （`PumpEnqueued` 隔离），借用推迟的载荷归 `DrainDeferredShaderPrograms`。
    ::hgl::render::vulkan::DeferredRetirementQueue shader_program_retirement_;
    ::hgl::render::vulkan::ResourceRetirementRing<ShaderProgramTag, ::hgl::render::vulkan::ShaderProgram> shader_program_retire_ring_;

    void TraceProgramEvent(const char *stage,
                           const ShaderProgramHandle handle,
                           const ::hgl::render::vulkan::ShaderProgram *mtl,
                           const char *detail = nullptr) const;
    ::hgl::render::vulkan::ShaderProgram *TraceProgramDelete(const char *stage,
                                      const ShaderProgramHandle handle,
                                      ::hgl::render::vulkan::ShaderProgram *mtl) const;

    /// SP-1：借用已归零、设备未证明静默时把程序身份 park 进凭据簿。
    /// @return true = 已接管（身份与载荷保留，等帧边界凭据派发）；false = 调用方按原路径销毁。
    bool TryParkReleasedProgram(const ShaderProgramHandle handle);

private:

    VkDescriptorSetLayout bindless_layout_ = VK_NULL_HANDLE;   ///< 全局 Bindless Texture Set 布局（Set 1）
    VkPipelineLayout shared_pipeline_layout_ = VK_NULL_HANDLE;  ///<全材质共享 pipeline layout 单例（惰建，由本模块拥有，Release() 时销毁）

    ShaderProgramManager(GraphicsContext *);
    ~ShaderProgramManager()=default;

    friend class GraphModuleManager;

private: // Helper methods with integrated DebugUtils

    ::hgl::render::vulkan::ShaderProgram *AcquireShaderProgram(const ::hgl::mtl::ShaderProgramKey &, const ::hgl::mtl::ShaderBuildContext *);
    /// 缓存命中并**取一次引用**（与 `Release` 成对）。
    ///
    /// 同一 program link 键可能有多个消费者：命中直接返回而不计数时，
    /// 任一消费者 `Destroy` 都会把仍被他人使用的实例删掉。因此命中路径必须
    /// 经注册表把引用加一，只有最后一个归还者才摘缓存并销毁。
    /// 缓存里有、注册表里没有属于脏条目：就地摘除后按 miss 处理。
    ::hgl::render::vulkan::ShaderProgram *AcquireCachedShaderProgram(const ::hgl::mtl::ShaderProgramKey &key)
    {
        ::hgl::render::vulkan::ShaderProgram *program = shader_program_cache.Find(key);

        if (!program)
            return nullptr;

        // 命中必须真的取到一次借用才算数：借用失败说明身份已失效或表里根本没有它，
        // 属脏条目，就地摘除后按 miss 处理（不得把失效身份交给调用方）。
        const ShaderProgramHandle handle = shader_program_slots.FindHandle(program);
        ::hgl::render::vulkan::ShaderProgram *borrowed = nullptr;

        if (!handle.IsValid() ||
            shader_program_slots.TryBorrow(handle, borrowed) != BorrowStatus::Ok ||
            borrowed != program)
        {
            shader_program_cache.Remove(key);   // 脏条目：缓存有、身份表无（或已失效）
            return nullptr;
        }

        TraceProgramEvent("AcquireCached", handle, borrowed);
        return borrowed;
    }
    /// L1 变体键命中：变体键 → program link 键 → 内存缓存里的 ShaderProgram。
    ::hgl::render::vulkan::ShaderProgram *TryGetCachedByVariantKey(const uint64 variant_key);
    /// 登记变体键 → program link 键（幂等；同键重复登记直接覆盖）。
    void RecordVariantProgramKey(const uint64 variant_key,
                                 const ::hgl::mtl::ShaderProgramKey &program_key);
    VkPipelineLayout GetOrCreateGlobalPipelineLayout();
    /// 装配 ShaderProgram：ShaderModule + stage 列表 + 共享 pipeline layout。
    /// **不创建 VkPipeline**（那是渲染侧 RenderPass::CreatePipeline 的职责）。
    bool BuildRuntimeShaderProgram(::hgl::render::vulkan::ShaderProgram *mtl,
                                   const AnsiString &mtl_name,
                                   const ::hgl::mtl::ShaderBuildContext *ctx,
                                   const ::hgl::mtl::ShaderCreateInfoMap &sci_map);

public: //Add

    /**
     * 登记材质程序身份并**发放首次引用**（唯一入表点，rh7-program-retire）。
     *
     * 身份发放是创建的一部分：返回无效句柄时表内不留半登记、也不销毁载荷，
     * 所有权仍在调用方（由调用方的 `AutoDelete` 回收）。
     */
    ShaderProgramHandle RegisterShaderProgram(::hgl::render::vulkan::ShaderProgram *mtl);

    /** 设置全局 Bindless Texture Set 布局（必须在创建任何材质前调用）*/
    void SetBindlessLayout(VkDescriptorSetLayout layout) { bindless_layout_ = layout; }

    /** 设置全局 Scene UBO Set 布局（必须在创建任何材质前调用，P1）*/

public: //Get

    /// 程序 → 身份；不在本管理器内返回无效句柄。
    ShaderProgramHandle HandleOfShaderProgram(const ::hgl::render::vulkan::ShaderProgram *mtl) const
    {
        return shader_program_slots.FindHandle(mtl);
    }

    /// 身份是否仍存活（退役即失效，即使载荷还在环里等完成证明）。
    bool IsShaderProgramAlive(const ShaderProgramHandle handle) const
    {
        return shader_program_slots.IsAlive(handle);
    }

    /**
     * 按身份解析并**再取一次引用**（与一次 `Release`/`Destroy` 成对）。
     *
     * 与旧 `GetShaderProgram(ShaderProgramID)` 的关键区别：旧接口对已归零的条目
     * 照样加计数（复活已释放对象）；这里身份一旦失效就恒返回 nullptr。
     */
    ::hgl::render::vulkan::ShaderProgram *GetShaderProgram(const ShaderProgramHandle handle)
    {
        if (!handle.IsValid())
            return nullptr;

        ::hgl::render::vulkan::ShaderProgram *payload = nullptr;

        if (shader_program_slots.TryBorrow(handle, payload) != BorrowStatus::Ok)
            return nullptr;

        TraceProgramEvent("GetShaderProgram", handle, payload);
        return payload;
    }

public: //Release

    /// 归还一次引用；**最后一个归还者**才让该 program 不再作为缓存命中对象。
    ///
    /// 缓存命中路径会为每个消费者各取一次引用（`AcquireCachedShaderProgram`），
    /// 因此归还必须「先减借用，归零后先摘缓存再关身份」：
    /// - 先摘缓存再减借用会让仍持有引用的消费者在下一次取用时重建出第二个实例，
    ///   同键出现两份 program，管线与变体表会指向不同对象；
    /// - 只在借用归零时才 `ReleaseSlot`，身份一旦关闭就不可能再被 `Get` 复活；
    /// - `ReleaseSlot` 因残余借用推迟时（并发归还的兜底），载荷交给
    ///   `DrainDeferredShaderPrograms` 收割，本函数绝不留下无人负责的实例。
    void Release(::hgl::render::vulkan::ShaderProgram *mtl)
    {
        if (!mtl)
            return;

        const ShaderProgramHandle handle = shader_program_slots.FindHandle(mtl);

        if (!handle.IsValid() || !shader_program_slots.ReturnBorrow(handle))
            return;                         // 未登记或重复归还：不误删他人实例

        // 键必须在载荷可能被销毁前取出：归零会 delete 掉 mtl。
        const ::hgl::mtl::ShaderProgramKey program_key = mtl->GetProgramKey();

        if (0 != shader_program_slots.BorrowCountOf(handle))
            return TraceProgramEvent("Release.Decrement", handle, mtl);

        shader_program_cache.Remove(program_key);

        ::hgl::render::vulkan::ShaderProgram *payload = nullptr;

        // SP-1：设备未证明静默 ⇒ 身份与载荷都保留，把句柄 park 进凭据簿，
        // 由帧边界（真实提交之后）的派发走退役环；此处绝不 delete。
        if (TryParkReleasedProgram(handle))
            return TraceProgramEvent("Release.Parked", handle, mtl);

        if (ShaderProgramSlotMap::ReleaseResult::Released ==
            shader_program_slots.ReleaseSlot(handle, payload))
            delete TraceProgramDelete("Release.Delete", handle, payload);
    }

    /**
     * 带 GPU 提交凭据的退役：语义上等于「归还我这一次引用」，但引用归零时**不**当场
     * 销毁，而是把载荷交给退役环，由提交完成证明到位后恰好销毁一次。
     *
     * 身份在退役被受理的那一刻立即失效（缓存不再命中、句柄解析恒失败），即便载荷
     * 还在环里等待完成证明。无凭据（`token.IsValid()==false`）一律拒绝：
     * 「没有证明」不等于「没有使用」。仍有其他消费者时只归还引用、返回 true，
     * 退役责任交给最后一次调用。
     */
    bool RetireShaderProgram(::hgl::render::vulkan::ShaderProgram *mtl,
                             const ::hgl::render::vulkan::GpuSubmissionToken &token,
                             const char *reason = nullptr);

    /// 泵本环入队的退役（只碰自己登记的载荷，不吞借用推迟的实例）。@return 本次销毁数。
    int PumpShaderProgramRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);

    /// 按身份退役（凭据派发端用，SP-1）。身份在受理时立即失效，载荷由环按完成证明
    /// 恰好销毁一次；句柄无效或仍有借用 ⇒ 拒绝（不改任何状态）。
    bool RetireShaderProgramByHandle(const ShaderProgramHandle handle,
                                     const ::hgl::render::vulkan::GpuSubmissionToken &token,
                                     const char *reason = nullptr);

    /**
     * 关闭收敛：设备级静默已证明时，把 park 在凭据簿里的材质程序按「无凭据但静默
     * 已证明」的常设依据退役（`RetireQuiesced`），并摘除簿内记录。
     *
     * 关闭路径上不会再出现「未来提交」，不结清就只能是永久阻塞；而静默已证明时
     * 免票据是有依据的，不是省略证明。
     *
     * @return 本次结清的条数；未证明静默或未挂簿 ⇒ 0（保持 fail-closed）。
     */
    int SettleParkedShaderProgramsOnClose(const bool quiesce_proven);

    /// 环内等待完成证明的材质程序数（诊断/验收用）。
    int PendingShaderProgramRetirementCount() const;

    /// 收割「身份已失效但因借用推迟销毁」的载荷（与 compute 管线同一口径）。
    void DrainDeferredShaderPrograms();

public: // Override Release from GraphModule - cleanup all resources

    void Release() override;

public: //Shader

    const ::hgl::render::vulkan::ShaderModule *CreateShaderModule(const AnsiString &shader_module_name, const ::hgl::mtl::ShaderCreateInfo *);
    const ::hgl::render::vulkan::ShaderModule *CreateShaderModule(const ::hgl::mtl::ShaderStageKey &, const ::hgl::mtl::ShaderCreateInfo *);
    const ::hgl::render::vulkan::ShaderModule *CreateShaderModuleFromSPV(const AnsiString &shader_module_name,
                                                  const VkShaderStageFlagBits stage,
                                                  const uint32_t *spv_data,
                                                  const size_t spv_size);
    const ::hgl::render::vulkan::ShaderModule *CreateShaderModuleFromSPV(const ::hgl::mtl::ShaderStageKey &,
                                                  const uint32_t *spv_data,
                                                  const size_t spv_size);

public: //Compute

    /** 编译 compute GLSL 源码并创建 ShaderModule（按 name 缓存，与 graphics 模块同一缓存）。
     *  push_constant_size 是 CPU 侧预期布局大小；开发形态从 SPV 反射实际范围并要求二者一致，
     *  再把反射值登记进缓存清单。它不参与 ShaderModule 创建。生成器不在编译
     *  （ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）时硬失败。 */
    const ::hgl::render::vulkan::ShaderModule *CreateComputeShaderModule(const AnsiString &shader_module_name,
                                                  const AnsiString &glsl_source,
                                                  const uint32_t push_constant_size = 0);

    /**
     * 直接源码创建 compute 管线：GLSL 源码 → 编译 → ShaderModule → ComputePipeline
     * 专用 layout：Set0=全局 Scene 集 / Set1=全局 Bindless 集（与图形管线同构，都带 DB 位）
     * 用户数据一律走 BDA：push constant 里下发 buffer 设备地址，shader 侧用
     *   layout(buffer_reference, ...) 解引用——不再有第三集用户描述符集
     *  push constant：COMPUTE stage、offset 0、大小由 push_constant_size 指定（≤128B，spec 保证值）
     *
     * **所有权（rh4-compute-pipeline）**：管线归本管理器所有，创建时即发放代际身份。
     * 调用方**不得** delete；不再使用时用 `DestroyComputePipeline()` 交回（借用中会被拒绝），
     * 或直接丢弃指针由 `Release()` 统一回收。历史上这里写的是「由调用方 delete」，
     * 而 ClusterCutProbe / ClusterWorkItemGen 已按「归管理器所有」只断引用，
     * 两种约定并存 ⇒ 一边泄漏、一边潜在 double free。
     */
    ::hgl::render::vulkan::ComputePipeline *CreateComputePipeline(const AnsiString &name,
                                           const AnsiString &glsl_source,
                                           const uint32_t push_constant_size = 0);

    /**
     * 预烘焙 SPV 创建 compute 管线（发行形态主路径）：
     *   shader-cache/compute_manifest.pmf 按 name 查表 → 读 stage SPV → ShaderModule
     *   → ComputePipeline。
     *
     * 未命中一律返回 nullptr，并在日志里说清是「清单缺项」还是「SPV 缺失/损坏」。
     * 清单记录的 push_constant_size 与本参数不一致时同样拒绝 —— 那代表 layout 与
     * 烘焙侧约定脱节，继续建管线只会得到运行期越界访问。
     */
    ::hgl::render::vulkan::ComputePipeline *CreateComputePipelineFromCache(const AnsiString &name,
                                                    const uint32_t push_constant_size = 0);

public: //Compute 身份与借用（rh4-compute-pipeline）

    /// compute 管线身份表：与图形管线共用 `PipelineTag`（同一资源大类），
    /// 但域独立 —— 图形管线身份在各自的 `RenderPass` 里，compute 管线归本管理器。
    using ComputePipelineSlotMap = GenerationalSlotMap<PipelineTag,::hgl::render::vulkan::ComputePipeline>;
    using ComputePipelineBorrow  = ResourceBorrow<PipelineTag,::hgl::render::vulkan::ComputePipeline>;

    /// 管线 → 身份；不在本管理器内返回无效句柄。
    ComputePipelineHandle HandleOfComputePipeline(const ::hgl::render::vulkan::ComputePipeline *cp) const
    {
        return compute_pipeline_slots.FindHandle(cp);
    }
    bool IsComputePipelineAlive(const ComputePipelineHandle handle) const
    {
        return compute_pipeline_slots.IsAlive(handle);
    }

    /// 诊断用无租约解析（计入 unleased_peek）：不得跨帧持有返回值。
    ::hgl::render::vulkan::ComputePipeline *ResolveComputePipelineForDiagnostics(const ComputePipelineHandle handle)
    {
        return handle.IsValid() ? compute_pipeline_slots.PeekForDiagnostics(handle) : nullptr;
    }

    /// 生产解析入口：借用期内即使被销毁，载荷也推迟到归还后才回收。
    ComputePipelineBorrow BorrowComputePipeline(const ComputePipelineHandle handle)
    {
        return ComputePipelineBorrow::Borrow(compute_pipeline_slots, handle);
    }

    /// 按身份销毁：身份立即失效；有借用则推迟，无借用当场销毁。
    /// @return true = 已受理（含推迟）；false = 身份无效/槽位不可关闭
    bool ReleaseComputePipeline(const ComputePipelineHandle handle);

    /**
     * 按指针交回（消费者关闭路径用，SP-2）。指针先解析成身份，再走与
     * `DestroyComputePipeline` **完全相同**的受理逻辑（设备未证明静默时 park 到
     * 凭据簿，而不是当场 delete 载荷）。
     *
     * @return true = 已受理；false = 不属于本管理器、或仍有借用未归还（此时**不改任何状态**，
     *         调用方应在借用退出后重试，或在模块 `Release()` 时统一回收）
     */
    bool ReleaseComputePipeline(::hgl::render::vulkan::ComputePipeline *cp);

    /// 取走借用已归还的推迟载荷并销毁（帧边界调用）。
    void DrainDeferredComputePipelines();

    uint32 GetComputePipelineLiveCount() const
    {
        return static_cast<uint32>(compute_pipeline_slots.GetStats().live_count);
    }

    /// GPU 在飞保活退役（rh7-compute-retire）：身份立即失效，载荷凭提交完成证明回收。
    /// 借用中整体拒绝（与 DestroyComputePipeline 同口径）；无有效票据拒绝。
    /// CPU 借用的延迟收割仍归 ReleaseComputePipeline/DrainDeferredComputePipelines 独占。
    bool RetireComputePipeline(const ComputePipelineHandle handle, const ::hgl::render::vulkan::GpuSubmissionToken &token,
                               const char *reason = nullptr);
    /// 帧边界泵：仅释放本环入队且 oracle 判 Complete 的载荷（PumpEnqueued 隔离，不吞借用推迟载荷）。
    int PumpComputePipelineRetirement(const ::hgl::render::vulkan::SubmissionCompletionOracle *oracle);
    uint32 PendingComputePipelineRetirementCount() const { return compute_pipeline_retire_ring_.PendingRetirementCount(); }
    ::hgl::render::vulkan::DeferredRetirementQueue::Stats GetComputePipelineRetirementStats() const { return compute_pipeline_retirement_.GetStats(); }

    /// 由 `GraphicsContext` 挂接凭据退休请求簿（非拥有，簿归上下文所有）。
    /// 挂上之后 `DestroyComputePipeline` 在「设备未证明静默」时改走 park + 帧边界凭据退休，
    /// 不再让 `ReleaseComputePipeline` 在 GPU 在飞时直接 delete 载荷。
    void SetCredentialRetireBook(CredentialRetireBook *book) { credential_retire_book = book; }
    CredentialRetireBook *GetCredentialRetireBook() const { return credential_retire_book; }

private:

    /// 凭据退休请求簿（非拥有）。为空 ⇒ 保持接线前行为。
    CredentialRetireBook *credential_retire_book = nullptr;

    /**
     * 按指针销毁（内部实现，SP-2 已收为 private）。
     *
     * 对外只剩 `ReleaseComputePipeline(handle)` 与 `ReleaseComputePipeline(pointer)`
     * 两个入口：消费者不再有「裸指针直接删」的面，park / 借用推迟 / 身份失效的
     * 顺序只在本函数一处维护。
     */
    bool DestroyComputePipeline(::hgl::render::vulkan::ComputePipeline *cp);

    /**
     * 设备属性寿命令牌（C03 compute 管线证据门）。
     *
     * 用途索引归设备控制块；取寿命令牌保证索引在本管理器存活期间不提前销毁。
     * 注意：本模块由 `GraphModuleManager::GetOrCreate` 以**空上下文**构造，之后才
     * `SetGraphicsContext`，所以只能在 `OnGraphicsContextChanged` 里取。
     */
    ::hgl::render::vulkan::DeviceRuntimeLease dev_attr_lifetime;

public:

    /// 退休期用途证据访问；未接线（无设备/无索引）⇒ 空租约。
    ::hgl::render::vulkan::ResourceUseIndexAccess AcquireUseIndexForRetirement() const;

    /// 该 compute 管线是否仍有**已证实的**在飞用途（`Pending`/`Unknown`）。
    bool HasUnprovenComputePipelineUses(const ComputePipelineHandle handle) const;

    /// 声明该管线的全部用途都经过登记（覆盖完整）。在建管线处调用。
    bool DeclareComputePipelineFullUseCoverage(const ComputePipelineHandle handle, const char *reason);

    /// 摘除该身份在用途索引里的登记/覆盖声明（载荷销毁后调用）。
    void ForgetComputePipelineUses(const ComputePipelineHandle handle);

protected:

    void OnGraphicsContextChanged(GraphicsContext *gc) override;

private:

    /// compute 管线身份表（拥有载荷）。构造时绑定独立注册域。
    ComputePipelineSlotMap compute_pipeline_slots;

    /// GPU 在飞保活退役队列与环（rh7-compute-retire）。环只泵自己入队的载荷，
    /// 不触碰 ReleaseComputePipeline 的借用推迟载荷（PumpEnqueued 隔离）。
    ::hgl::render::vulkan::DeferredRetirementQueue compute_pipeline_retirement_;
    ::hgl::render::vulkan::ResourceRetirementRing<PipelineTag, ::hgl::render::vulkan::ComputePipeline> compute_pipeline_retire_ring_;

private:
    /** 拿 ShaderModule 之后的公共尾段：layout → VkPipeline。两条 compute 路径（现编/查表）
     *  只在「怎么拿到 ShaderModule」上不同，其余必须完全一致 —— 否则两条路建出来的
     *  管线布局会分叉。 */
    ::hgl::render::vulkan::ComputePipeline *BuildComputePipeline(const AnsiString &name,
                                          const ::hgl::render::vulkan::ShaderModule *sm,
                                          const uint32_t push_constant_size);

public: //ShaderProgram

    ::hgl::render::vulkan::ShaderProgram *AcquireShaderProgram(
        const ::hgl::mtl::MaterialBuildRequest &request);

};//class ShaderProgramManager

}//namespace hgl::scene
