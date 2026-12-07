#pragma once

#include<hgl/graph/module/GraphModule.h>
#include<hgl/graph/module/ShaderProgramLinkCache.h>
#include<hgl/graph/module/ShaderStageModuleCache.h>
#include<hgl/vk/VKShaderProgram.h>
#include<hgl/vk/VKShaderModule.h>
#include<hgl/core/GenerationalSlotMap.h>
#include<hgl/core/ResourceBorrow.h>
#include<hgl/vk/ResourceRetirementRing.h>
#include<hgl/type/UnorderedMap.h>
#include<hgl/type/ObjectManager.h>

namespace hgl::graph{

class GeometryVertexFormat;
class ComputePipeline;

/// compute 管线身份（与图形管线同一资源大类 `Pipeline`，域独立）。
using ComputePipelineHandle = ResourceHandle<PipelineTag>;

namespace mtl
{
    struct MaterialBuildRequest;
    struct ResolvedMaterial;
    struct PassProfileRequest;
}//namespace mtl

namespace mtl
{
    class ShaderCreateInfo;
    class ShaderCreateInfoMap;
    class ShaderBuildContext;
}//namespace mtl

using ShaderProgramID = int;

// SceneGraph policy for the existing material provider shapes. Callers that
// need a route selected from material data use this before acquiring a program.
bool SelectCurrentScenePassProfileRequest(
    const mtl::ResolvedMaterial &definition,
    const mtl::MaterialBuildRequest &request,
    mtl::PassProfileRequest &out_request);

GRAPH_MODULE_CLASS(ShaderProgramManager)
{
private:

    ShaderStageModuleCache shader_module_cache;
    ShaderProgramLinkCache shader_program_cache;

    /// L1：变体键 → program link 键。
    ///
    /// 变体键（`mtl::ComputeMaterialProgramManifestKey`：材质定义 + 已解析构建请求
    /// + 设备 profile 的纯内存哈希）**完整决定** program link —— 发行形态本来就
    /// 靠这条不变量查表取 SPV，这里只是同一不变量在内存里的复用。
    ///
    /// 存键而不是存指针：program 销毁走 `Destroy()`，那样会留下悬垂指针；存键则
    /// 由 `shader_program_cache` 的删除自然失效（查不到即当 miss）。
    UnorderedMap<uint64, mtl::ShaderProgramKey> variant_program_cache;

    AutoIdObjectManager<ShaderProgramID, ShaderProgram> rm_material;  ///<材质合集

private:

    VkDescriptorSetLayout bindless_layout_ = VK_NULL_HANDLE;   ///< 全局 Bindless Texture Set 布局（Set 1）
    VkPipelineLayout shared_pipeline_layout_ = VK_NULL_HANDLE;  ///<全材质共享 pipeline layout 单例（惰建，由本模块拥有，Release() 时销毁）

    ShaderProgramManager(GraphicsContext *);
    ~ShaderProgramManager()=default;

    friend class GraphModuleManager;

private: // Helper methods with integrated DebugUtils

    ShaderProgram *AcquireShaderProgram(const mtl::ShaderProgramKey &, const mtl::ShaderBuildContext *);
    /// 缓存命中并**取一次引用**（与 `Release` 成对）。
    ///
    /// 同一 program link 键可能有多个消费者：命中直接返回而不计数时，
    /// 任一消费者 `Destroy` 都会把仍被他人使用的实例删掉。因此命中路径必须
    /// 经注册表把引用加一，只有最后一个归还者才摘缓存并销毁。
    /// 缓存里有、注册表里没有属于脏条目：就地摘除后按 miss 处理。
    ShaderProgram *AcquireCachedShaderProgram(const mtl::ShaderProgramKey &key)
    {
        ShaderProgram *program = shader_program_cache.Find(key);

        if (!program)
            return nullptr;

        if (!rm_material.GetKeyByValue(program, nullptr, nullptr, true))
        {
            shader_program_cache.Remove(key);   // 脏条目：缓存有、注册表无
            return nullptr;
        }

        return program;
    }
    /// L1 变体键命中：变体键 → program link 键 → 内存缓存里的 ShaderProgram。
    ShaderProgram *TryGetCachedByVariantKey(const uint64 variant_key);
    /// 登记变体键 → program link 键（幂等；同键重复登记直接覆盖）。
    void RecordVariantProgramKey(const uint64 variant_key,
                                 const mtl::ShaderProgramKey &program_key);
    VkPipelineLayout GetOrCreateGlobalPipelineLayout();
    /// 装配 ShaderProgram：ShaderModule + stage 列表 + 共享 pipeline layout。
    /// **不创建 VkPipeline**（那是渲染侧 RenderPass::CreatePipeline 的职责）。
    bool BuildRuntimeShaderProgram(ShaderProgram *mtl,
                                   const AnsiString &mtl_name,
                                   const mtl::ShaderBuildContext *ctx,
                                   const mtl::ShaderCreateInfoMap &sci_map);

public: //Add

    ShaderProgramID Add(ShaderProgram *mtl) { return rm_material.Add(mtl); }

    /** 设置全局 Bindless Texture Set 布局（必须在创建任何材质前调用）*/
    void SetBindlessLayout(VkDescriptorSetLayout layout) { bindless_layout_ = layout; }

    /** 设置全局 Scene UBO Set 布局（必须在创建任何材质前调用，P1）*/

public: //Get

    ShaderProgram *GetShaderProgram(const ShaderProgramID &id) { return rm_material.Get(id); }

public: //Release

    /// 归还一次引用；**最后一个归还者**才让该 program 不再作为缓存命中对象。
    ///
    /// 缓存命中路径会为每个消费者各取一次引用（`AcquireCachedShaderProgram`），
    /// 因此归还必须「先减计数，减到 0 再摘缓存并销毁」：
    /// - 先摘缓存再减计数会让仍持有引用的消费者在下一次取用时重建出第二个实例，
    ///   同键出现两份 program，管线与变体表会指向不同对象；
    /// - 只在计数归零时摘除，才不会把「已交出所有权」的实例继续发给调用方——
    ///   归零即销毁并注销，不存在「已释放又被复活」的窗口。
    void Release(ShaderProgram *mtl)
    {
        if (!mtl)
            return;

        ShaderProgramID id = -1;

        if (!rm_material.GetKeyByValue(mtl, &id, nullptr, false))
            return;                         // 未登记：不误删他人实例

        // 键必须在销毁前取出：Release 归零时会 delete 掉 mtl。
        const mtl::ShaderProgramKey program_key = mtl->GetProgramKey();

        if (rm_material.Release(id, true) == 0)
            shader_program_cache.Remove(program_key);
    }

    /// 与 `Release` 同终态，保留名字供「显式销毁」语义的调用方使用。
    void Destroy(ShaderProgram *mtl) { Release(mtl); }

public: // Override Release from GraphModule - cleanup all resources

    void Release() override;

public: //Shader

    const ShaderModule *CreateShaderModule(const AnsiString &shader_module_name, const mtl::ShaderCreateInfo *);
    const ShaderModule *CreateShaderModule(const mtl::ShaderStageKey &, const mtl::ShaderCreateInfo *);
    const ShaderModule *CreateShaderModuleFromSPV(const AnsiString &shader_module_name,
                                                  const VkShaderStageFlagBits stage,
                                                  const uint32_t *spv_data,
                                                  const size_t spv_size);
    const ShaderModule *CreateShaderModuleFromSPV(const mtl::ShaderStageKey &,
                                                  const uint32_t *spv_data,
                                                  const size_t spv_size);

public: //Compute

    /** 编译 compute GLSL 源码并创建 ShaderModule（按 name 缓存，与 graphics 模块同一缓存）。
     *  push_constant_size 是 CPU 侧预期布局大小；开发形态从 SPV 反射实际范围并要求二者一致，
     *  再把反射值登记进缓存清单。它不参与 ShaderModule 创建。生成器不在编译
     *  （ULRE_ENABLE_SHADER_PROGRAM_BUILD=0）时硬失败。 */
    const ShaderModule *CreateComputeShaderModule(const AnsiString &shader_module_name,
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
    ComputePipeline *CreateComputePipeline(const AnsiString &name,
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
    ComputePipeline *CreateComputePipelineFromCache(const AnsiString &name,
                                                    const uint32_t push_constant_size = 0);

public: //Compute 身份与借用（rh4-compute-pipeline）

    /// compute 管线身份表：与图形管线共用 `PipelineTag`（同一资源大类），
    /// 但域独立 —— 图形管线身份在各自的 `RenderPass` 里，compute 管线归本管理器。
    using ComputePipelineSlotMap = GenerationalSlotMap<PipelineTag,ComputePipeline>;
    using ComputePipelineBorrow  = ResourceBorrow<PipelineTag,ComputePipeline>;

    /// 管线 → 身份；不在本管理器内返回无效句柄。
    ComputePipelineHandle HandleOfComputePipeline(const ComputePipeline *cp) const
    {
        return compute_pipeline_slots.FindHandle(cp);
    }
    bool IsComputePipelineAlive(const ComputePipelineHandle handle) const
    {
        return compute_pipeline_slots.IsAlive(handle);
    }

    /// 诊断用无租约解析（计入 unleased_peek）：不得跨帧持有返回值。
    ComputePipeline *ResolveComputePipelineForDiagnostics(const ComputePipelineHandle handle)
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
     * 按指针销毁（消费者关闭路径用）。
     *
     * @return true = 已受理；false = 不属于本管理器、或仍有借用未归还（此时**不改任何状态**，
     *         调用方应在借用退出后重试，或在模块 `Release()` 时统一回收）
     */
    bool DestroyComputePipeline(ComputePipeline *cp);

    /// 取走借用已归还的推迟载荷并销毁（帧边界调用）。
    void DrainDeferredComputePipelines();

    uint32 GetComputePipelineLiveCount() const
    {
        return static_cast<uint32>(compute_pipeline_slots.GetStats().live_count);
    }

    /// GPU 在飞保活退役（rh7-compute-retire）：身份立即失效，载荷凭提交完成证明回收。
    /// 借用中整体拒绝（与 DestroyComputePipeline 同口径）；无有效票据拒绝。
    /// CPU 借用的延迟收割仍归 ReleaseComputePipeline/DrainDeferredComputePipelines 独占。
    bool RetireComputePipeline(const ComputePipelineHandle handle, const GpuSubmissionToken &token,
                               const char *reason = nullptr);
    /// 帧边界泵：仅释放本环入队且 oracle 判 Complete 的载荷（PumpEnqueued 隔离，不吞借用推迟载荷）。
    int PumpComputePipelineRetirement(const SubmissionCompletionOracle *oracle);
    uint32 PendingComputePipelineRetirementCount() const { return compute_pipeline_retire_ring_.PendingRetirementCount(); }
    DeferredRetirementQueue::Stats GetComputePipelineRetirementStats() const { return compute_pipeline_retirement_.GetStats(); }

private:

    /// compute 管线身份表（拥有载荷）。构造时绑定独立注册域。
    ComputePipelineSlotMap compute_pipeline_slots;

    /// GPU 在飞保活退役队列与环（rh7-compute-retire）。环只泵自己入队的载荷，
    /// 不触碰 ReleaseComputePipeline 的借用推迟载荷（PumpEnqueued 隔离）。
    DeferredRetirementQueue compute_pipeline_retirement_;
    ResourceRetirementRing<PipelineTag, ComputePipeline> compute_pipeline_retire_ring_;

private:
    /** 拿 ShaderModule 之后的公共尾段：layout → VkPipeline。两条 compute 路径（现编/查表）
     *  只在「怎么拿到 ShaderModule」上不同，其余必须完全一致 —— 否则两条路建出来的
     *  管线布局会分叉。 */
    ComputePipeline *BuildComputePipeline(const AnsiString &name,
                                          const ShaderModule *sm,
                                          const uint32_t push_constant_size);

public: //ShaderProgram

    ShaderProgram *AcquireShaderProgram(
        const mtl::MaterialBuildRequest &request);

};//class ShaderProgramManager

}//namespace hgl::graph
