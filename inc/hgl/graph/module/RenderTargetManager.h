#pragma once

#include<hgl/graph/module/GraphModule.h>
#include<hgl/graph/module/OffscreenSlotBands.h>
#include<hgl/graph/render/RenderTargetDesc.h>
#include<hgl/graph/asset/RenderTargetAsset.h>
#include<memory>
#include<vector>

namespace hgl::graph{

class RenderTargetObserver;
class TextureManager;
class RenderPassManager;
class GraphicsContext;
class OffscreenRenderTarget;
struct RenderTargetData;

class RenderTargetManager;

/**
 * RenderTarget 的 RAII 句柄
 *
 * 释放时自动向创建它的 RenderTargetManager 注销并销毁 RT，
 * 调用方不再需要（也不应该）手动 delete。
 */
struct RenderTargetDeleter
{
    RenderTargetManager *manager = nullptr;

    void operator()(IRenderTarget *rt) const;   // 定义见 RenderTargetManager.cpp
};

/// 拥有型租约：独占 IRenderTarget，析构即向 RenderTargetManager 注销并销毁。
///
/// 历史命名是 `RenderTargetHandle`，但它**不是**代际句柄，而是独占所有权租约；
/// 该名字同时遮蔽了 `hgl::RenderTargetHandle`（`ResourceHandle<RenderTargetTag>`），
/// 在 `hgl::graph` 作用域里写 `RenderTargetHandle` 会静默拿到这个 unique_ptr。
/// 改名后两者不再冲突：身份用 `hgl::RenderTargetHandle`，所有权用本类型。
using RenderTargetLease = std::unique_ptr<IRenderTarget, RenderTargetDeleter>;

/**
 * 渲染目标管理器
 *
 * 职责：
 * - 唯一的离屏 RenderTarget 创建入口：`Create(const RenderTargetDesc &)`
 * - 持有并追踪所有由此创建的 RenderTarget（registry），提供统一回收与泄漏统计
 *
 * 所有权约定：
 * - 由本 Manager 创建的 RenderTarget 归 Manager 所有
 * - 推荐使用 RenderTargetLease（RAII）；裸指针场景用 Destroy()，不得手动 delete
 */
GRAPH_MODULE_CLASS(RenderTargetManager)
{
    TextureManager *tex_manager;
    RenderPassManager *rp_manager;
    RenderTargetObserver *target_observer=nullptr;

public:

    /// RT 注册表条目。持有 RenderTargetDesc，以支持按 desc 重建（resize）
    struct RenderTargetEntry
    {
        AnsiString       name;
        IRenderTarget    *rt=nullptr;
        RenderTargetDesc desc;
        uint32_t         slot_base  = OffscreenSlotBands::kInvalidBase;  ///<本 RT 占用的数据槽带起点
        uint32_t         slot_count = 0;                                 ///<带内槽数（Destroy 归还用）
    };

private:

    std::vector<RenderTargetEntry> registry;

    /// 离屏 RT 的 per-frame 数据槽带分配器（主帧槽之上整带分配，见 RenderOptions.h）。
    /// first-fit 分配 + `Destroy` 归还 ⇒ 带随 RT 生命周期回收（历史只增游标让 CSM
    /// 一次 Enable 即耗尽 4 带、二次 Enable 必越界——遗留缺陷 C3① 的根因，勿复活游标）。
    OffscreenSlotBands slot_bands;

    /// 把 desc 解析为 FramebufferInfo：补齐设备默认格式。
    /// - has_color 为假 → 零颜色附件（depth-only），不补默认颜色格式
    /// - has_color 为真且 color_formats 为空 → 补一个设备默认 surface format
    /// - depth_format 未指定且 has_depth 为真 → 补设备默认深度格式
    /// Create() 与 RebuildOffscreenRT() 共用，避免解析规则在两处各写一份。
    bool ResolveFramebufferInfo(const RenderTargetDesc &desc,FramebufferInfo &fbi);

    /// 创建/重建纹理与 FBO 并写入 data。
    /// data 的 queue / cmd_buf / render_complete_semaphore 由调用方负责（重建时复用，
    /// 不重复创建，避免设备侧对象累积泄漏）。
    bool CreateAttachments(RenderTargetData *data,const AnsiString &name,const FramebufferInfo *fbi);

    /// 按新尺寸重建指定 RT 的纹理与 FBO
    bool RebuildOffscreenRT(OffscreenRenderTarget *rt,const RenderTargetDesc &desc);

public:

    RenderTargetManager(GraphicsContext *gc,RenderTargetObserver *observer,TextureManager *tm,RenderPassManager *rpm);

    /// 析构时兜底回收（等价于 Release()，防止无人调用 Release 时泄漏）
    virtual ~RenderTargetManager();

public: //FrameBuffer相关

    Framebuffer *CreateFBO(RenderPass *rp,ImageView **color_list,const uint image_count,ImageView *depth);
    Framebuffer *CreateFBO(RenderPass *,ImageView *color,ImageView *depth);
    Framebuffer *CreateFBO(RenderPass *,ImageView *);

public: // 创建

    /// [标准入口] 按描述子创建离屏渲染目标，返回 RAII 句柄
    /// @param desc 描述子；未指定的格式字段由本函数按设备默认值解析
    /// @return 成功返回非空句柄；失败返回空句柄（desc 非法、设备/管理器缺失、附件创建失败）
    RenderTargetLease Create(const RenderTargetDesc &desc);

    /**
     * [声明式入口] 按 RT 资产规约创建离屏渲染目标。
     *
     * 与 `Create(desc)` 的区别只有两点：
     * - 尺寸由 spec 按 `size_mode` 用当前窗口尺寸展开（支持千分比跟随窗口）
     * - 名字已是资产名 ⇒ 附件会自动绑定到 `rt:<name>:<attachment>` 纹理句柄
     *
     * 同名 RT 已存在时拒绝创建（名字是 `rt:` 的寻址键，重名会让寻址有歧义）。
     */
    RenderTargetLease CreateFromSpec(const RenderTargetAssetSpec &spec,
                                      uint32_t window_width,
                                      uint32_t window_height);

    /// 读 TOML 规约再 `CreateFromSpec`（便于外部调参而不改代码）
    RenderTargetLease CreateFromSpecFile(const OSString &filename,
                                          uint32_t window_width,
                                          uint32_t window_height);

    /// 内部实现：按已解析好的 FramebufferInfo 创建并登记
    /// @note 供 Create() 与旧的静态便捷入口使用，新代码请用 Create()
    OffscreenRenderTarget *CreateOffscreenRT(RenderTargetObserver *observer,
                                             const AnsiString &name,
                                             const FramebufferInfo *fbi,
                                             const uint32_t slot_count=1,
                                             const bool register_debug_capture=true);

    /// [Deprecated] 便捷静态入口，保留以兼容旧调用；新代码请用 Create(desc)
    static OffscreenRenderTarget *CreateRTFromGraphicsContext(GraphicsContext *gc, RenderTargetObserver *observer,
                                                              const FramebufferInfo *fbi, const uint32_t slot_count=1);
    static OffscreenRenderTarget *CreateRTFromGraphicsContext(GraphicsContext *gc, RenderTargetObserver *observer,
                                                              const AnsiString &name, const FramebufferInfo *fbi, const uint32_t slot_count=1);

public: // 生命周期

    /// 按新尺寸重建指定 RT（纹理与 FBO 重建；queue/cmd_buf/semaphore 复用）
    ///
    /// @warning 重建后 Texture2D 指针会变化，持有旧指针者必须重新
    ///          GetColorTexture() / GetDepthTexture() 并重新绑定材质
    /// @return 成功返回 true；RT 未登记 / desc.resizable 为假 / 重建失败返回 false
    bool Resize(IRenderTarget *rt,const uint32_t width,const uint32_t height);

    /// 销毁并注销指定的 RenderTarget（幂等；未登记者返回 false）
    bool Destroy(IRenderTarget *rt);

    /// 当前仍存活（未销毁）的 RT 数量，用于泄漏追踪
    uint32_t GetAliveCount()const{return static_cast<uint32_t>(registry.size());}

    /// 按名称查找已登记的 RT
    IRenderTarget *Find(const AnsiString &name)const;

    /// 统一回收所有仍登记的 RT（由 GraphModuleManager 在销毁前调用）
    void Release() override;

    /// 窗口尺寸改变：重建所有声明了 follow_window 的 RT（见 OnResize 实现）
    void OnResize(const VkExtent2D &extent) override;
};//class RenderTargetManager

}//namespace hgl::graph
