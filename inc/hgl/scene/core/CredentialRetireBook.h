#pragma once

#include<hgl/scene/SceneIncludes.h>

#include<hgl/core/ResourceHandle.h>
#include<hgl/type/ValueArray.h>

namespace hgl::scene
{
    /**
     * 凭据退休请求簿（rh7-production-retire-wiring）。
     *
     * 解决的问题：`ReleaseXXX` 这类**无凭据**入口在「设备未证明静默」时只能拒绝
     * （fail-closed，句柄保留）。拒绝之后此前没有任何人再管它 —— 带凭据的
     * `RetireXXX(handle, token, reason)` 入口在生产代码里零调用者，于是这些资源
     * 要么永久泄漏，要么被调用方当成「已释放」而提前复用。
     *
     * 本簿是这两端之间唯一的桥：
     * - **生产端**（无凭据、拒绝分支内）把句柄 park 进来，原有返回值与日志一字不改；
     * - **派发端**（`GraphicsContext::DispatchCredentialRetires`）在**真实提交成功之后**
     *   的帧边界，拿着 `IRenderTarget::GetLastQueueSubmission()` 保存下来的不可变
     *   token 逐条调 `RetireXXX`；受理成功才移出簿，否则留到下一帧重试。
     *
     * 硬约束：
     * - 簿里**只存句柄，不存 token**。token 一律由派发端从提交成功瞬间保存的凭据取得，
     *   绝不在此处（或任何事后时刻）重新组装 —— 见 `VKSubmissionToken.h` 的禁止条款。
     * - 句柄是 128 位强类型载荷，故按资源大类分列存放，**不做类型擦除**：
     *   把 IBO 句柄当 compute 句柄派发会撞上另一套代际定义。
     * - 非拥有、非线程安全：与 `BufferRetireRing` 同规格，只在渲染线程的帧边界访问。
     *
     * Geometry 列由 rh7-open-geometry-gate 追加：`BeginRetire` 的单资产门禁拒绝时 park 句柄，
     * 派发端改调 `RetireGeometryAssetByCredential`，凭据随记录走而不是开全局门禁。
     *
     * ShaderProgram 列由 SP-1 追加：`ShaderProgramManager::Release` 在借用归零且设备
     * 未证明静默时 park 句柄（身份与载荷都保留），派发端调 `RetireShaderProgramByHandle`
     * 走材质程序退役环，不再当场 delete。
     */
    class CredentialRetireBook
    {
    public:

        /// 每类待派发上限。满 ⇒ park 失败，调用方保持原 fail-closed 行为（绝不裸销毁）。
        static constexpr int kMaxPendingPerKind = 4096;

    private:

        ValueArray<BufferHandle>    ibo_requests;
        ValueArray<BufferHandle>    vab_requests;
        ValueArray<BufferHandle>    device_buffer_requests;
        ValueArray<PipelineHandle>  compute_pipeline_requests;
        ValueArray<TextureHandle>   texture_asset_requests;
        ValueArray<GeometryHandle>  geometry_requests;
        /// 材质程序列由 SP-1 追加：`Release` 归零时设备未证明静默 ⇒ park 句柄，
        /// 由帧边界凭据派发走退役环，不再当场 delete 载荷。
        ValueArray<ShaderProgramHandle> shader_program_requests;

        /// 幂等 park：同一句柄重复拒绝只记一条；容量满或句柄无效 ⇒ false。
        template<typename T>
        static bool Park(ValueArray<T> &queue,const T &handle)
        {
            if(!handle.IsValid())
                return false;

            for(int i=0;i<queue.GetCount();++i)
                if(queue[i]==handle)
                    return true;

            if(queue.GetCount()>=kMaxPendingPerKind)
                return false;

            return queue.Add(handle)>=0;
        }

    public:

        bool ParkIBO            (const BufferHandle   handle){return Park(ibo_requests,handle);}
        bool ParkVertexAttribBuffer            (const BufferHandle   handle){return Park(vab_requests,handle);}
        bool ParkDeviceBuffer   (const BufferHandle   handle){return Park(device_buffer_requests,handle);}
        bool ParkComputePipeline(const PipelineHandle handle){return Park(compute_pipeline_requests,handle);}
        bool ParkTextureAsset   (const TextureHandle  handle){return Park(texture_asset_requests,handle);}
        bool ParkGeometry       (const GeometryHandle handle){return Park(geometry_requests,handle);}
        bool ParkShaderProgram  (const ShaderProgramHandle handle){return Park(shader_program_requests,handle);}

        const ValueArray<BufferHandle>   &IBORequests()             const{return ibo_requests;}
        const ValueArray<BufferHandle>   &VertexAttribBufferRequests()             const{return vab_requests;}
        const ValueArray<BufferHandle>   &DeviceBufferRequests()    const{return device_buffer_requests;}
        const ValueArray<PipelineHandle> &ComputePipelineRequests() const{return compute_pipeline_requests;}
        const ValueArray<TextureHandle>  &TextureAssetRequests()    const{return texture_asset_requests;}
        const ValueArray<GeometryHandle> &GeometryRequests()        const{return geometry_requests;}
        const ValueArray<ShaderProgramHandle> &ShaderProgramRequests() const{return shader_program_requests;}

        /// 派发端受理成功后按位摘除（保序：派发按倒序遍历，摘除不影响未处理项）。
        void RemoveIBOAt            (const int index){ibo_requests.Delete(index,1);}
        void RemoveVertexAttribBufferAt            (const int index){vab_requests.Delete(index,1);}
        void RemoveDeviceBufferAt   (const int index){device_buffer_requests.Delete(index,1);}
        void RemoveComputePipelineAt(const int index){compute_pipeline_requests.Delete(index,1);}
        void RemoveTextureAssetAt   (const int index){texture_asset_requests.Delete(index,1);}
        void RemoveGeometryAt       (const int index){geometry_requests.Delete(index,1);}
        void RemoveShaderProgramAt  (const int index){shader_program_requests.Delete(index,1);}

        int PendingCount()const
        {
            return ibo_requests.GetCount()
                  +vab_requests.GetCount()
                  +device_buffer_requests.GetCount()
                  +compute_pipeline_requests.GetCount()
                  +texture_asset_requests.GetCount()
                  +geometry_requests.GetCount()
                  +shader_program_requests.GetCount();
        }

        /// 只在「已确认无凭据可用且资源已由其它路径收敛」时调用（关闭期末尾对账用）。
        void Clear()
        {
            ibo_requests.Clear();
            vab_requests.Clear();
            device_buffer_requests.Clear();
            compute_pipeline_requests.Clear();
            texture_asset_requests.Clear();
            geometry_requests.Clear();
            shader_program_requests.Clear();
        }
    };
}//namespace hgl::scene