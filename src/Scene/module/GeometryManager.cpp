#include<hgl/scene/module/GeometryManager.h>
#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/BufferManager.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/log/Log.h>
#include<hgl/log/LogModules.h>
#include<hgl/render/vulkan/Queue.h>



namespace hgl::scene{

GRAPH_MODULE_CONSTRUCT(GeometryManager){}

namespace
{
    hgl::atom<uint32_t> g_deferred_destroyed{0};
}

uint32_t GeometryManager::GetDeferredDestroyedCount()
{
    return g_deferred_destroyed.load();
}

GeometryManager::~GeometryManager()
{
    // 走到这里还被标记为「推迟等重试」⇒ 没有任何人在可证明的静默点上兑现过它。
    // 池已随本析构拆掉，其中的 IBO/VertexAttribBuffer 借用会交还给同一次模块销毁里更早删除的
    // BufferManager：寿命链已断。如实记账，供关闭审计与测试判定。
    if(release_deferred_)
    {
        ++g_deferred_destroyed;

        MLogErrorF(SceneModule,"[GeometryManager] destroyed while release was still deferred (pools={}): the retry point was never reached",
                  retained_pools_);
    }
}

GeometryBufferPool *GeometryManager::CreateGeometryBufferPool(const GeometryVertexFormat &format)
{
    GraphicsContext *context=GetGraphicsContext();
    if(!context)
    {
        MLogErrorF(SceneModule,"[GeometryManager] shared vertex pool requires GraphicsContext");
        return nullptr;
    }
    if(!context->AdmissionsAllowed("GeometryManager::CreateGeometryBufferPool"))
        return nullptr;

    BufferManager *buffers=context->GetBufferManager();
    if(!buffers)
    {
        MLogErrorF(SceneModule,"[GeometryManager] shared vertex pool requires BufferManager");
        return nullptr;
    }

    GeometryBufferPool *pool=geometry_buffer_pools.Create(buffers,format);

    // L3-3b：时钟先于池创建时也必须对新池生效 —— 模块级时钟是唯一权威来源，
    // 否则「帧泵之前新建的池」会在未绑定状态下把子范围立刻交回复用池。
    if(pool && retire_clock_queue_)
        pool->SetRetireClockQueue(retire_clock_queue_);

    return pool;
}

void GeometryManager::SetRetireClockQueue(::hgl::render::vulkan::Queue *queue)
{
    retire_clock_queue_=queue;

    for(int i=0;i<geometry_buffer_pools.GetCount();++i)
    {
        GeometryBufferPool *pool=geometry_buffer_pools[i];

        if(pool)
            pool->SetRetireClockQueue(queue);
    }
}

void GeometryManager::Release()
{
    if(!geometry_buffer_pools.IsEmpty())
    {
        ::hgl::render::vulkan::Device *device=GetDevice();

        // 可证明设备已不再访问这些子范围：正常关闭在设备静默点调用。
        // 设备丢失路径不依赖本分支 —— 实测该路径下池已在关闭流程内被销毁，
        // 推迟状态不会被留到模块析构（见 TestGeometryPoolCloseGPU 的 G3）。
        const bool device_silent = device && (device->IsQuiesceProven());

        if(device && !device_silent)
        {
            // L3-3c：静默未证明 ⇒ 一个都不拆：几何（持有 GeometryBufferPool 子范围）与共享池
            // 都保留，并留下可查询的推迟状态，让关闭流程能在可重试阶段再来。
            release_deferred_ = true;
            retained_pools_   = static_cast<uint32_t>(geometry_buffer_pools.GetCount());

            MLogErrorF(SceneModule,"[GeometryManager] shared vertex pools retained: device quiesce not proven (pools={}); geometry and pools are both kept for retry",
                      retained_pools_);
            return;
        }

        // 证据已足 ⇒ 待回收子范围可以全部交回；否则只按已证明水位线回收。
        if (device_silent)
            CollectRetiredRanges(UINT64_MAX);
        else
            PumpRetiredRanges();
    }

    // 几何已由 `GeometryAssetRegistry` 在池之前退休；这里只销毁共享池本身（L3-3c）。
    geometry_buffer_pools.Clear();

    release_deferred_ = false;
    retained_pools_   = 0;
}

uint32_t GeometryManager::CollectRetiredRanges(const uint64_t proven_epoch)
{
    uint32_t released=0;

    for(int i=0;i<geometry_buffer_pools.GetCount();++i)
    {
        GeometryBufferPool *pool=geometry_buffer_pools[i];

        if(pool)
            released+=pool->CollectRetiredRanges(proven_epoch);
    }

    return released;
}

void GeometryManager::PumpRetiredRanges()
{
    // L3-3b：用已证明水位线收一次挂起子范围；未绑定时钟时什么都不做
    //（没有证据就不能声称任何区间可以复用）。
    if(!retire_clock_queue_ || geometry_buffer_pools.IsEmpty())
        return;

    CollectRetiredRanges(retire_clock_queue_->GetProvenCompletedSerial());
}

}//namespace hgl::scene
