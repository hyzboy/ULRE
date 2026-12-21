#pragma once

#include<hgl/scene/SceneIncludes.h>

// VKBufferMap.h is transitively included via VKVertexAttribBuffer.h below.
// Direct include removed — new code should use VKTypedArrayView.h directly.
#include<hgl/render/vulkan/buffer/TypedArrayView.h>
#include<hgl/render/vulkan/VKShaderModule.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/buffer/IndexBuffer.h>
#include<hgl/render/vulkan/buffer/DeviceMemory.h>
#include<hgl/scene/geo/GeometryVertexFormat.h>
#include<hgl/scene/geo/MeshletGeometryData.h>

#include<hgl/render/vulkan/VkFwd.h>

namespace hgl::scene{
class BufferManager;

/**
 * float → half 位模式（IEEE 754 半精度）——VB2hf（T=uint16）写入前必须显式转换
 */
inline uint16 FloatToHalf(float f)
{
    uint32_t x;
    memcpy(&x, &f, sizeof(x));
    const uint32_t sign = (x >> 16) & 0x8000u;
    const int32_t exp   = (int32_t)((x >> 23) & 0xFF) - 127 + 15;
    uint32_t mant = x & 0x7FFFFFu;

    if(exp <= 0)
    {
        if(exp < -10)
            return (uint16)sign;
        mant |= 0x800000u;
        return (uint16)(sign | (mant >> (uint32_t)(14 - exp)));
    }
    if(exp >= 31)
        return (uint16)(sign | 0x7C00u);
    return (uint16)(sign | ((uint32_t)exp << 10) | (mant >> 13));
}

/**
 * 两个 float 打包为 packed half2（低 16 位 = x，高 16 位 = y）
 */
inline uint32_t packHalf2x16(float x, float y)
{
    return (uint32_t)FloatToHalf(x) | ((uint32_t)FloatToHalf(y) << 16);
}

/**
 * [-1,1] → [0,255] 量化（RG8 法线压缩用——octahedral 编码后写入 uint8）
 */
inline uint8 QuantizeU8(float v)
{
    const int32_t q = (int32_t)roundf(v * 127.5f + 127.5f);
    return (uint8_t)(q < 0 ? 0 : (q > 255 ? 255 : q));
}

/**
 * float → int16 量化（RG16i/RG16UI 2D 位置压缩用——输入像素坐标转 int16 写入）
 */
inline int16_t FloatToI16(float v)
{
    const int32_t q = (int32_t)roundf(v);
    return (int16_t)(q < -32768 ? -32768 : (q > 32767 ? 32767 : q));
}

/**
 * 法线 octahedral 编码（2 分量保存完整方向——z 符号保留，RG16F/RG8 压缩用）
 * 输出 p,q ∈ [-1,1]；GPU 解码：n = vec3(p, 1-|p|-|q|)；if(n.z<0) n.xy=(1-|n.yx|)*sign(n.xy)；normalize
 */
inline void EncodeOctahedralNormal(float nx, float ny, float nz, float &out_p, float &out_q)
{
    const float len = sqrt(nx * nx + ny * ny + nz * nz);

    if(len < 0.0001f)
    {
        out_p = 0.0f;
        out_q = 0.0f;
        return;
    }

    nx /= len;
    ny /= len;
    nz /= len;

    const float ax = fabsf(nx);
    const float ay = fabsf(ny);
    const float az = fabsf(nz);
    const float l1 = ax + ay + az;

    out_p = nx / l1;
    out_q = ny / l1;

    if(nz < 0.0f)
    {
        // 近纯 -Z 退化：|p'|+|q'|≈0 时折叠公式归零（与 +Z 同编码——解码成 +Z 方向反）
        // 特判编码到折叠角 (1,1)——解码展开后恰好得 (0,0,-1)
        if(out_p * out_p + out_q * out_q < 1e-6f)
        {
            out_p = 1.0f;
            out_q = 1.0f;
        }
        else
        {
            out_p = (1.0f - ay / l1) * (nx >= 0.0f ? 1.0f : -1.0f);
            out_q = (1.0f - ax / l1) * (ny >= 0.0f ? 1.0f : -1.0f);
        }
    }
}

/**
 * 批量：RGB32F 法线数组 → RG8（octahedral 编码 + uint8 量化）——资产导入/预处理用
 * 输入 normals：count 个顶点的 float×3 连续数组（顶点 i 的法线 = normals[i*3..i*3+2]；
 *               无需预先单位化——内部归一化）
 * 输出 out_rg8：每顶点 2B（out_rg8[2i]=p、out_rg8[2i+1]=q）——R8G8_UNORM VertexAttribBuffer 布局，
 *               与 GPU 端 stream_ntb_rg8 解码（低字节 p、高字节 q）逐字节一致
 */
inline void EncodeNormalsToRG8(const float *normals, const int count, uint8_t *out_rg8)
{
    for(int i = 0; i < count; ++i)
    {
        const float *n = normals + i * 3;
        float p, q;

        EncodeOctahedralNormal(n[0], n[1], n[2], p, q);

        out_rg8[i * 2]     = QuantizeU8(p);
        out_rg8[i * 2 + 1] = QuantizeU8(q);
    }
}

/** 批量：Vector3f 法线数组 → RG8（同 EncodeNormalsToRG8——输入形式重载） */
inline void EncodeNormalsToRG8(const Vector3f *normals, const int count, uint8_t *out_rg8)
{
    for(int i = 0; i < count; ++i)
    {
        float p, q;

        EncodeOctahedralNormal(normals[i].x, normals[i].y, normals[i].z, p, q);

        out_rg8[i * 2]     = QuantizeU8(p);
        out_rg8[i * 2 + 1] = QuantizeU8(q);
    }
}

/**
 * 可绘制原始图形创建器
 */
class GeometryCreater
{
protected:

    ::hgl::render::vulkan::Device *      device;
    BufferManager *     buffer_manager;
    GeometryBufferPool * buffer_pool;

    GeometryVertexFormat geometry_vertex_format;

protected:

    AnsiString      geometry_name;
    GeometryData *  geometry_data;

    uint32_t        vertices_number;  ///<顶点数量

    bool            has_index;        ///<是否有索引
    uint32_t        index_number;     ///<索引数量
    ::hgl::render::vulkan::IndexType       index_type;       ///<索引类型
    ::hgl::render::vulkan::IndexBuffer *   ibo;              ///<索引缓冲区
    hgl::ValueArray<float> meshlet_positions;
    hgl::ValueArray<uint32_t> meshlet_indices;
    bool meshlet_build_enabled = true;

    ::hgl::render::vulkan::BufferAllocPolicy buffer_policy=::hgl::render::vulkan::BufferAllocPolicy::GPUOnly;

protected:

    const int InitVertexAttribBuffer(const ::hgl::render::VertexSemantic semantic,const VkFormat format,const void *data);                                  ///<取得顶点属性索引

    ::hgl::render::vulkan::IndexBuffer * GetIBO();                                                                                                 ///<取得索引缓冲区
    int32_t GetFirstIndex()const;                                                                                           ///<取得第一个索引

public:

    GeometryCreater(::hgl::render::vulkan::Device *,const GeometryVertexFormat &,BufferManager *bm=nullptr);
    /// 共享 GeometryBufferPool 的创建器。该池只持有 `GeometryBufferAllocator` 契约，不再回吐
    /// `BufferManager`；本层把它转回具体类型（GeometryBufferPool 由 BufferManager 构造时必然成功），
    /// 以便沿用既有的「有 GraphicsContext 就登记全局 SSBO」行为。
    GeometryCreater(GeometryBufferPool *);
    virtual ~GeometryCreater();

            /**
            * 初始化一个原始图形创建
            * @parama name              原始图形名称
            * @parama vertices_count    顶点数量
            * @parama index_count       索引数量
            * @parama it                索引类型(注：当使用GeometryBufferPool时，此值无效)
            */
            bool            Init(const AnsiString &name,
                                 const uint32_t vertices_count,
                                 const uint32_t index_count=0,::hgl::render::vulkan::IndexType it=::hgl::render::vulkan::IndexType::AUTO);

            void            SetBufferPolicy(const ::hgl::render::vulkan::BufferAllocPolicy policy){buffer_policy=policy;}
            const ::hgl::render::vulkan::BufferAllocPolicy GetBufferPolicy()const{return buffer_policy;}

            /// 创建期确定的顶点布局（共享 GeometryBufferPool 时也有效）
            const GeometryVertexFormat & GetVertexFormat()const{return geometry_vertex_format;}

            /// 是否挂在共享 `GeometryBufferPool` 上（false 表示每几何私有缓冲）
            const bool      UsesGeometryBufferPool()const{return buffer_pool!=nullptr;}

            void            Clear();                                                                                        ///<清除创建器数据

public: //顶点缓冲区

    const   uint32_t        GetVertexCount()const{ return vertices_number; }                                                ///<取得顶点数量
        int32_t         GetVertexOffset()const;                                                                         ///<取得顶点偏移(单位:元素)

        ::hgl::render::vulkan::VertexAttribBuffer * GetVertexAttribBuffer (const ::hgl::render::VertexSemantic semantic,const VkFormat format=VK_FORMAT_UNDEFINED);       ///<获取VertexAttribBuffer用于TypedArrayView

        bool            WriteVertexAttribBuffer    (const ::hgl::render::VertexSemantic semantic,const VkFormat format,const void *data);           ///<直接写入顶点属性数据
        void            RecordMeshletPosition(float x, float y, float z);
        void            SetMeshletBuildEnabled(bool enabled) { meshlet_build_enabled = enabled; }

        /**
         * 创建带偏移的 TypedArrayView（自动使用 GeometryBufferPool 子分配的正确范围）
             * @tparam TypedArrayViewType TypedArrayView类型（如 TypedArrayView3f）
             * @param name 顶点属性名称
             * @return 已绑定到正确偏移/数量的 TypedArrayView
             */
            template<typename TypedArrayViewType>
            TypedArrayViewType GetTypedArrayView(const ::hgl::render::VertexSemantic semantic)
            {
                ::hgl::render::vulkan::VertexAttribBuffer *vab = GetVertexAttribBuffer(semantic);
                return TypedArrayViewType(vab, GetVertexOffset(), GetVertexCount());
            }

public: //索引缓冲区

    const   bool            hasIndex()const{return buffer_pool?has_index:index_number>0;}
    const   ::hgl::render::vulkan::IndexType       GetIndexType()const{return index_type;}
    const   uint32_t        GetIndexCount()const{return index_number;}

            /**
             * 创建 IndexAccessor（自动使用正确的索引类型）
             * @tparam T 索引类型（uint8, uint16, uint32）
             * @return 已绑定的 TypedArrayView
             */
            template<typename T>
            ::hgl::render::vulkan::TypedArrayView<::hgl::render::vulkan::RawDataAccess<T>> GetIndexAccessor()
            {
                ::hgl::render::vulkan::IndexBuffer *ibo = GetIBO();
                if(!ibo)
                    return ::hgl::render::vulkan::TypedArrayView<::hgl::render::vulkan::RawDataAccess<T>>();

                return ::hgl::render::vulkan::TypedArrayView<::hgl::render::vulkan::RawDataAccess<T>>(ibo, GetFirstIndex(), index_number);
            }

            bool            WriteIBO(const void *data,const uint32_t count);

            template<typename T>
            bool            WriteIBO(const T *data){return WriteIBO(data,index_number);}

            /**
             * 写入 U16 索引：扩展为 U32 后写入。
             * 索引 buffer 统一 U32（mesh shader 的 sbo_vertex_index 按 uint[]
             * 4 字节步长读取），U16 索引直接写入会被错读出乱值。
             */
            bool            WriteIBO(const uint16_t *data)
            {
                if(!data)return(false);
                if(index_number==0)return(true);

                uint32_t *expanded=new uint32_t[index_number];

                for(uint32_t i=0;i<index_number;i++)
                    expanded[i]=uint32_t(data[i]);

                const bool result=WriteIBO(expanded,index_number);

                delete[] expanded;
                return(result);
            }

public: //创建可渲染对象

            Geometry *     Create();                                                                                       ///<创建一个可渲染对象，并清除创建器数据

            /**
             * 创建几何体并设置AABB包围体
             * @param min_bounds AABB最小点
             * @param max_bounds AABB最大点
             * @return 创建的几何体指针
             */
            Geometry *     CreateWithAABB(const math::Vector3f& min_bounds, const math::Vector3f& max_bounds);
};//class GeometryCreater

Geometry *CreateGeometry(         ::hgl::render::vulkan::Device *  device,
                            const   GeometryVertexFormat &geometry_vertex_format,
                            const   AnsiString &    name,
                            const   uint32_t        vertex_count,
                            const   uint32_t        index_count = 0,
                                    ::hgl::render::vulkan::IndexType       it          = ::hgl::render::vulkan::IndexType::AUTO,
                                    BufferManager * bm          = nullptr,
                                    ::hgl::render::vulkan::BufferAllocPolicy policy    = ::hgl::render::vulkan::BufferAllocPolicy::GPUOnly);
}//namespace hgl::scene
