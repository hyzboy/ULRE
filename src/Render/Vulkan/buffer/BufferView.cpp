#include<hgl/render/vulkan/buffer/BufferView.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/VkContractAliases.h>

namespace hgl::render::vulkan{

BufferView::~BufferView()
{
    UnmapWindow();
}

bool BufferView::AccessAllowed() const
{
    if(!buffer)
        return false;

    // 令牌还锁得住 ⇒ 载荷还活着，直接放行（唯一常见路径）。
    if(IsOwnerAlive())
        return true;

    ReportDeadOnce();
    return false;
}

void BufferView::ReportDeadOnce() const
{
    if(dead_reported_)
        return;

    // 一个视图一生只吼一次：判死后调用方往往还会逐元素地问一遍，
    // 不去重会把日志刷满，反而盖掉真正的首次现场。
    dead_reported_ = true;
    MLogErrorF(Vulkan,"BufferView 拒绝访问：数据源 BufferOwner 已判死（退役进行中 / 域已关闭 / 所有权已移交）");
}

void BufferView::SetBuffer(BufferOwner *buf)
{
    // 只有"窗口来自旧 buffer 的 Map"时才需要随换源解除（Unmap 会把已写范围标脏）。
    // 外部窗口（Arena/池行段）与 buffer 没有绑定关系——例如材质数据行池的顺序就是
    // 先挂外部窗口（cpu_base）再 SetBuffer(buf)（登记行缓冲），
    // 此时绝不能因为 SetBuffer 把窗口清掉。
    if(buffer != buf && !window_external)
        UnmapWindow();

    buffer  = buf;
    gpu_buf = buf ? buf->GetGPUBuffer() : nullptr;

    // 快照绑定身份：handle_/owner_id/version 三者一起记，
    // 未登记的数据源（临时/暂存缓冲）handle 无效、version 为 0，
    // 消费者据此判定"该视图没有可依赖的版本身份"，不得发布 BDA 或登记依赖。
    handle_        = buf ? buf->GetHandle() : BufferHandle();
    bound_owner_id = buf ? buf->GetUniqueID() : 0;
    bound_version  = buf ? buf->GetBufferVersion() : 0;
    bound_liveness_= buf ? buf->GetLiveness() : hgl::WeakPtr<BufferLiveness>();
}

bool BufferView::MapWindow(VkDeviceSize offset_bytes, VkDeviceSize size_bytes)
{
    // 门在幂等判断之前：数据源判死后，旧窗口记录也不能再被当成「已映射成功」。
    if(!AccessAllowed())
        return false;

    if(window_ptr && !window_external
       && window_offset == offset_bytes && window_size == size_bytes)
        return true;            // 同一窗口已映射（幂等）

    UnmapWindow();

    if(!gpu_buf || size_bytes == 0)
        return false;

    void *ptr = gpu_buf->Map(offset_bytes, size_bytes);
    if(!ptr)
        return false;

    window_ptr      = ptr;
    window_offset   = offset_bytes;
    window_size     = size_bytes;
    window_external = false;

    return true;
}

void BufferView::AttachWindow(void *ptr, VkDeviceSize size_bytes, BufferOwner *host_owner)
{
    if(!ptr || size_bytes == 0)
    {
        UnmapWindow();
        return;
    }

    if(!host_owner)
    {
        // 没有宿主就铸不出存活令牌 ⇒ 这条窗口永远判不死。宁可拒绝挂接，
        // 也不留一个「看起来像窗口、实则无人能对它的生死负责」的状态。
        MLogErrorF(Vulkan,"BufferView::AttachWindow 拒绝：外部窗口必须交出宿主载荷，否则无从判定生死");
        UnmapWindow();
        return;
    }

    if(buffer && buffer != host_owner)
    {
        MLogErrorF(Vulkan,"BufferView::AttachWindow 拒绝：宿主载荷与视图已绑定的数据源不是同一个");
        UnmapWindow();
        return;
    }

    UnmapWindow();
    SetBuffer(host_owner);      // 借宿主的身份与存活令牌（窗口本身仍按外部内存对待）

    window_ptr      = ptr;
    window_offset   = 0;
    window_size     = size_bytes;
    window_external = true;
}

void BufferView::UnmapWindow()
{
    if(!window_ptr)
        return;

    // 归还得成只有在数据源还活着时才做：载荷已死时那块 GPUBuffer 早已随
    // ~BufferOwner 一起释放，Unmap() 本身就是 use-after-free。
    GPUBuffer *release = (!window_external && AccessAllowed()) ? gpu_buf : nullptr;

    // 记录无条件清除：跳过 Unmap 不等于那块基址还能用。
    window_ptr      = nullptr;
    window_offset   = 0;
    window_size     = 0;
    window_external = false;

    if(release)
        release->Unmap();       // StagedBuffer::Unmap 会把 mapped 范围标脏
}

void BufferView::MarkWindowDirty()
{
    if(!HasWindowRecord() || window_external || window_size == 0)
        return;

    if(!AccessAllowed() || !gpu_buf)
        return;

    gpu_buf->MarkDirty(window_offset, window_size);
}

MappedWindow BufferView::GetWindowToken() const
{
    if(!HasWindowRecord() || !AccessAllowed())
        return MappedWindow();

    // 门已确认载荷存活，此处解引用是安全的；令牌此后每次 Resolve 自行复核。
    return MappedWindow(window_ptr, window_size, buffer);
}

BufferViewAccess BufferView::BeginAccess()
{
    BufferViewAccess access;

    if(!AccessAllowed() || !HasWindowRecord())
        return access;

    access.usable_ = true;

    // 未登记的数据源（临时/暂存缓冲）没有可借的身份，也没进过注册表：
    // 凭证退化为「窗口此刻可用」，租约为空 ⇒ GetPayload() 拿不到载荷。
    if(!handle_.IsValid() || bound_version == 0)
        return access;

    // 控制存储只能经存活令牌取得：门本身不能是 use-after-free 现场。
    hgl::SharedPtr<BufferLiveness> alive = bound_liveness_.lock();
    if(!alive)
    {
        access.usable_ = false;
        return access;
    }

    hgl::SharedPtr<hgl::ResourceControlStore<hgl::BufferTag, BufferOwner>> store
        = alive->control_store.lock();
    if(!store)
        return access;          // 从未登记过（或登记未带控制存储）⇒ 只能按未登记处理

    access.lease_      = BufferViewAccess::Lease(store, handle_);
    access.registered_ = true;

    // 借不到 = 注册表已经不认这个身份（退役中 / 域关闭 / 身份过期）。
    // 载荷此刻可能还没死，但访问权已经不属于这条绑定了 ⇒ 整张凭证作废，
    // 并把真实失败原因留在 GetStatus() 里供调用方区分。
    if(!access.lease_.IsValid())
    {
        access.usable_     = false;
        access.registered_ = false;
    }

    return access;
}

}//namespace hgl::render::vulkan
