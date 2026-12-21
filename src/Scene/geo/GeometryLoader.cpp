#include<hgl/scene/geo/LoadGeometry.h>
#include<hgl/scene/geo/detail/GeometryDataLifecycleAccess.h>
#include <hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/type/String.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<hgl/log/Log.h>
#include<hgl/math/Sum.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/render/contracts/PrimitiveType.h>
#include<hgl/math/geometry/BoundingVolumes.h>
#include<hgl/scene/geo/VKGeometryData.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/io/MiniPack.h>
#include<hgl/io/MemoryInputStream.h>
#include<hgl/scene/module/GpuUploadQueue.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<algorithm>
#include<cfloat>
#include<cmath>
#include<cstdlib>
#include<cstring>



DEFINE_LOGGER_MODULE(LoadGeometry)

namespace hgl::scene{
namespace
{
#pragma pack(push,1)
    struct GeometryHeader
    {
        uint16_t version;        // 1
        uint8_t  primitiveType;  // PrimitiveType as uint8_t
        uint32_t vertexCount;    // Number of vertices
        uint8_t  indexStride;    // 0 if no indices, otherwise 1,2,4
        uint32_t indexCount;     // Number of indices (0 if no indices)
        uint8_t  attributeCount; // Number of attributes
        uint8_t  texCoordCount;  // Number of TEXCOORD sets (attributes with names starting with "TEXCOORD")
        uint8_t  flags;          // R7: bit0 = 带 cluster_* 八段
    };

    // 当前几何格式版本 v5：GPU-Native Cluster 布局（Standard 七段 / DGF 七段+128B 块）。
    constexpr uint16_t kGeometryFormatVersion = 5;
    constexpr uint8_t kGeometryFlagHasCluster = 0x01;
#pragma pack(pop)

    struct FileAttribute
    {
        char name[::hgl::render::VERTEX_ATTRIB_NAME_MAX_LENGTH];
        VkFormat format;
        int32 entry_index;
        uint32 entry_size;
        ::hgl::render::VertexSemantic semantic;

        bool operator==(const FileAttribute &rhs) const
        {
            return entry_index == rhs.entry_index && format == rhs.format && semantic == rhs.semantic;
        }
    };

    static ::hgl::render::VertexSemantic ParseSemanticFromName(const char *name)
    {
        if(!name || !*name)
            return ::hgl::render::VertexSemantic::Unknown;

        if(hgl::stricmp(name, "POSITION") == 0)
            return ::hgl::render::VertexSemantic::Position;
        if(hgl::stricmp(name, "NORMAL") == 0)
            return ::hgl::render::VertexSemantic::Normal;
        if(hgl::stricmp(name, "TANGENT") == 0)
            return ::hgl::render::VertexSemantic::Tangent;
        if(hgl::stricmp(name, "BITANGENT") == 0)
            return ::hgl::render::VertexSemantic::Bitangent;
        if(hgl::stricmp(name, "COLOR", 5) == 0)
            return ::hgl::render::VertexSemantic::Color;
        if(hgl::stricmp(name, "TEXCOORD", 8) == 0)
            return ::hgl::render::VertexSemantic::TexCoord;

        return ::hgl::render::VertexSemantic::Unknown;
    }

    // Read and validate GeometryHeader from MiniPack
    bool ReadGeometryHeader(hgl::io::minipack::MiniPackReader *mpr, GeometryHeader &header, const OSString &filename)
    {
        const int32 header_index = mpr->FindFile(AnsiStringView("GeometryHeader"));
        if(header_index < 0)
        {
            MLogError(LoadGeometry,OS_TEXT("GeometryHeader not found in file ") + filename);
            return false;
        }

        if(mpr->GetFileLength(header_index) != sizeof(GeometryHeader))
        {
            MLogError(LoadGeometry,OS_TEXT("GeometryHeader size mismatch in file ") + filename);
            return false;
        }

        if(mpr->ReadFile(header_index, &header, 0, sizeof(header)) != sizeof(header))
        {
            MLogError(LoadGeometry,OS_TEXT("Cannot read GeometryHeader from file ") + filename);
            return false;
        }

        // 只接受当前格式版本（5）。cluster 段是否存在由 header.flags bit0 声明。
        if(header.version != kGeometryFormatVersion)
        {
            MLogError(LoadGeometry, OS_TEXT("几何格式版本 ") + OSString::numberOf(header.version)
                + OS_TEXT(" 已不再支持（当前为 ") + OSString::numberOf(kGeometryFormatVersion)
                + OS_TEXT("），请用 GLTFConvert 重新转换：") + filename);
            return false;
        }
        if((header.flags & ~kGeometryFlagHasCluster) != 0)
        {
            MLogError(LoadGeometry, OS_TEXT("GeometryHeader.flags 含未定义位：") + filename);
            return false;
        }

        if(header.primitiveType>static_cast<uint8_t>(::hgl::render::PrimitiveType::Fan))
        {
            MLogError(LoadGeometry,OS_TEXT("Unsupported primitive type ")+OSString::numberOf(header.primitiveType)+OS_TEXT(" in file ") + filename);
            return false;
        }

        return true;
    }

    // Read and convert BoundingVolumes from MiniPack
    bool ReadBoundingVolumes(hgl::io::minipack::MiniPackReader *mpr, ::hgl::math::BoundingVolumes &bounds, const OSString &filename)
    {
        const int32 bounds_index = mpr->FindFile(AnsiStringView("BoundingVolumes"));
        if(bounds_index < 0)
        {
            MLogError(LoadGeometry,OS_TEXT("BoundingVolumes not found in file ") + filename);
            return false;
        }

        if(mpr->GetFileLength(bounds_index) != sizeof(::hgl::math::BoundingVolumesData))
        {
            MLogError(LoadGeometry,OS_TEXT("BoundingVolumes size mismatch in file ") + filename);
            return false;
        }

        math::BoundingVolumesData pb{};
        if(mpr->ReadFile(bounds_index, &pb, 0, sizeof(math::BoundingVolumesData)) != sizeof(math::BoundingVolumesData))
        {
            MLogError(LoadGeometry,OS_TEXT("Cannot read BoundingVolumes from file ") + filename);
            return false;
        }

        pb.To(&bounds);
        return true;
    }

    // Parse AttributeMeta block and extract attribute metadata
    bool ParseAttributeMeta(hgl::io::minipack::MiniPackReader *mpr,
                            const GeometryHeader &header,
                            const OSString &filename,
                            ValueArray<FileAttribute> &file_attributes)
    {
        file_attributes.Resize(0);
        if(header.attributeCount == 0)
            return true;

        const int32 attrmeta_index = mpr->FindFile(AnsiStringView("AttributeMeta"));
        if(attrmeta_index < 0)
        {
            MLogError(LoadGeometry,OS_TEXT("AttributeMeta not found in file ") + filename);
            return false;
        }

        const uint32 attrmeta_size = mpr->GetFileLength(attrmeta_index);
        if(attrmeta_size < header.attributeCount*2)
        {
            MLogError(LoadGeometry,OS_TEXT("AttributeMeta too small in file ") + filename);
            return false;
        }

        AutoDeleteArray<uint8_t> attrmeta(attrmeta_size);
        if(mpr->ReadFile(attrmeta_index, attrmeta.data(), 0, attrmeta_size) != attrmeta_size)
        {
            MLogError(LoadGeometry,OS_TEXT("Cannot read AttributeMeta from file ") + filename);
            return false;
        }

        const uint8_t *meta = attrmeta.data();
        const uint8_t *meta_end = meta + attrmeta_size;

        // formats
        if(static_cast<size_t>(meta_end - meta) < header.attributeCount)
        {
            MLogError(LoadGeometry,OS_TEXT("AttributeMeta missing formats in file ") + filename);
            return false;
        }
        const uint8_t *attribute_format = meta;
        meta += header.attributeCount;

        // name lengths
        if(static_cast<size_t>(meta_end - meta) < header.attributeCount)
        {
            MLogError(LoadGeometry,OS_TEXT("AttributeMeta missing name lengths in file ") + filename);
            return false;
        }
        const uint8_t *attribute_name_length = meta;
        meta += header.attributeCount;

        // names block
        uint total_name_length = 0;
        math::sum(&total_name_length, attribute_name_length, header.attributeCount);
        total_name_length += header.attributeCount; // trailing zeros

        if(static_cast<size_t>(meta_end - meta) < total_name_length)
        {
            MLogError(LoadGeometry,OS_TEXT("AttributeMeta names section too small in file ") + filename);
            return false;
        }
        const char *name_ptr = reinterpret_cast<const char *>(meta);

        for(uint8_t i = 0; i < header.attributeCount; ++i)
        {
            FileAttribute attr{};
            attr.format = static_cast<VkFormat>(attribute_format[i]);

            const uint8_t name_len = attribute_name_length[i];
            const uint8_t copy_len = name_len < (::hgl::render::VERTEX_ATTRIB_NAME_MAX_LENGTH - 1) ? name_len : (::hgl::render::VERTEX_ATTRIB_NAME_MAX_LENGTH - 1);
            memcpy(attr.name, name_ptr, copy_len);
            attr.name[copy_len] = '\0';

            attr.semantic = ParseSemanticFromName(attr.name);
            attr.entry_index = mpr->FindFile(AnsiStringView(attr.name, name_len));
            if(attr.entry_index >= 0)
                attr.entry_size = mpr->GetFileLength(attr.entry_index);

            file_attributes.Add(attr);
            name_ptr += name_len + 1;
        }

        return true;
    }

    bool AttachSkinBuffersReader(::hgl::render::vulkan::Device *device,
                                 hgl::io::minipack::MiniPackReader *mpr,
                                 Geometry *geometry,
                                 const uint32_t vertex_count,
                                 const OSString &debug_name)
    {
        if (!device || !mpr || !geometry)
            return true;

        const int meta_idx = mpr->FindFile(AnsiStringView("skin_meta"));
        const int joints_idx = mpr->FindFile(AnsiStringView("skin_joints"));
        const int weights_idx = mpr->FindFile(AnsiStringView("skin_weights"));
        if (joints_idx < 0 || weights_idx < 0)
            return true;

        const uint32 joints_len = mpr->GetFileLength(joints_idx);
        const uint32 weights_len = mpr->GetFileLength(weights_idx);
        if (meta_idx < 0 || joints_len != vertex_count * 4u * 2u || weights_len != vertex_count * 4u * 4u)
        {
            MLogError(LoadGeometry, OS_TEXT("Invalid skin buffers in file ") + debug_name);
            return false;
        }

        AutoDeleteArray<uint8_t> joints_data(joints_len);
        AutoDeleteArray<uint8_t> weights_data(weights_len);
        if (mpr->ReadFile(joints_idx, joints_data.data(), 0, joints_len) != joints_len
            || mpr->ReadFile(weights_idx, weights_data.data(), 0, weights_len) != weights_len)
        {
            MLogError(LoadGeometry, OS_TEXT("Cannot read skin buffers from file ") + debug_name);
            return false;
        }

        ::hgl::render::vulkan::Buffer *joints_buffer = device->CreateSSBO(
            AnsiString("Geometry:skin_joints"), static_cast<VkDeviceSize>(joints_len), joints_data.data());
        ::hgl::render::vulkan::Buffer *weights_buffer = device->CreateSSBO(
            AnsiString("Geometry:skin_weights"), static_cast<VkDeviceSize>(weights_len), weights_data.data());
        if (!joints_buffer || !weights_buffer)
        {
            if (joints_buffer)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(joints_buffer);
            if (weights_buffer)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(weights_buffer);
            MLogError(LoadGeometry, OS_TEXT("Cannot create skin GPU buffers for ") + debug_name);
            return false;
        }
        geometry->SetSkinBuffers(joints_buffer, weights_buffer);
        MLogInfo(LoadGeometry, OS_TEXT("Attached skin buffers: vertices=") + OSString::numberOf(vertex_count)
                 + OS_TEXT(" joints_bytes=") + OSString::numberOf(joints_len)
                 + OS_TEXT(" weights_bytes=") + OSString::numberOf(weights_len)
                 + OS_TEXT(" ") + debug_name);
        return true;
    }

    bool AttachSkinBuffersMemory(::hgl::render::vulkan::Device *device,
                                 hgl::io::minipack::MiniPackMemory *mpm,
                                 Geometry *geometry,
                                 const uint32_t vertex_count,
                                 const OSString &debug_name)
    {
        if (!device || !mpm || !geometry)
            return true;

        const int meta_idx = mpm->FindFile(AnsiStringView("skin_meta"));
        const int joints_idx = mpm->FindFile(AnsiStringView("skin_joints"));
        const int weights_idx = mpm->FindFile(AnsiStringView("skin_weights"));
        if (joints_idx < 0 || weights_idx < 0)
            return true;

        const uint32 joints_len = mpm->GetFileLength(joints_idx);
        const uint32 weights_len = mpm->GetFileLength(weights_idx);
        if (meta_idx < 0 || joints_len != vertex_count * 4u * 2u || weights_len != vertex_count * 4u * 4u)
        {
            MLogError(LoadGeometry, OS_TEXT("Invalid skin buffers in file ") + debug_name);
            return false;
        }

        void *joints_ptr = mpm->Map(joints_idx);
        void *weights_ptr = mpm->Map(weights_idx);
        if (!joints_ptr || !weights_ptr)
        {
            MLogError(LoadGeometry, OS_TEXT("Cannot map skin buffers from file ") + debug_name);
            return false;
        }

        ::hgl::render::vulkan::Buffer *joints_buffer = device->CreateSSBO(
            AnsiString("Geometry:skin_joints"), static_cast<VkDeviceSize>(joints_len), joints_ptr);
        ::hgl::render::vulkan::Buffer *weights_buffer = device->CreateSSBO(
            AnsiString("Geometry:skin_weights"), static_cast<VkDeviceSize>(weights_len), weights_ptr);
        if (!joints_buffer || !weights_buffer)
        {
            if (joints_buffer)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(joints_buffer);
            if (weights_buffer)
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(weights_buffer);
            MLogError(LoadGeometry, OS_TEXT("Cannot create skin GPU buffers for ") + debug_name);
            return false;
        }
        geometry->SetSkinBuffers(joints_buffer, weights_buffer);
        return true;
    }

    // Read attributes/顶点缓冲by semantic mapping, with automatic format fallback conversion
    bool ReadAttributesVBO(hgl::io::minipack::MiniPackReader *mpr,
                           GeometryData *geo_data,
                           const GeometryVertexFormat &geometry_vertex_format,
                           const GeometryHeader &header,
                           const ValueArray<FileAttribute> &file_attributes,
                           const OSString &filename)
    {
        const uint32_t gvf_attr_count = geometry_vertex_format.GetCount();
        if(gvf_attr_count == 0)
        {
            MLogError(LoadGeometry,OS_TEXT("GeometryVertexFormat has no attributes for file ") + filename);
            return false;
        }

        for(uint32_t vab_index = 0; vab_index < gvf_attr_count; ++vab_index)
        {
            const GeometryVertexAttributeFormat *geometry_attribute = geometry_vertex_format.Get(vab_index);
            if(!geometry_attribute)
            {
                MLogError(LoadGeometry,OS_TEXT("Invalid GeometryVertexFormat attribute index ") + OSString::numberOf(vab_index) + OS_TEXT(" in file ") + filename);
                return false;
            }

            // Find matching file attribute by semantic
            const FileAttribute *src_attr = nullptr;
            for(int i = 0; i < file_attributes.GetCount(); ++i)
            {
                if(file_attributes[i].semantic == geometry_attribute->semantic)
                {
                    src_attr = &file_attributes[i];
                    break;
                }
            }

            ::hgl::render::vulkan::VertexAttribBuffer *vab = geo_data->GetVertexAttribBuffer(vab_index);
            if(!vab)
            {
                MLogError(LoadGeometry,OS_TEXT("Cannot get VAB for attribute index ") + OSString::numberOf(vab_index) + OS_TEXT(" in file ") + filename);
                return false;
            }

            if(!src_attr || src_attr->entry_index < 0)
            {
                if(geometry_attribute->semantic == ::hgl::render::VertexSemantic::Position)
                {
                    MLogError(LoadGeometry,OS_TEXT("Required vertex semantic ")
                        + ToOSString(::hgl::render::GetVertexSemanticName(geometry_attribute->semantic))
                        + OS_TEXT(" not found in file ") + filename);
                    return false;
                }

                const size_t target_stride = ::hgl::render::vulkan::GetStrideByFormat(geometry_attribute->format);
                const size_t target_size = size_t(header.vertexCount) * target_stride;

                void *vab_ptr = vab->Map(0, header.vertexCount);
                if(!vab_ptr)
                {
                    MLogError(LoadGeometry,OS_TEXT("Cannot map VAB for missing semantic ")
                        + ToOSString(::hgl::render::GetVertexSemanticName(geometry_attribute->semantic))
                        + OS_TEXT(" in file ") + filename);
                    return false;
                }

                // 缺失的非位置语义使用安全零填充：保证 GPU 侧 BDA 地址非空，
                // 且无贴图/无光照材质（如 RiggedFigure / SimpleMorph）可正常加载。
                memset(vab_ptr, 0, target_size);
                vab->Unmap();

                MLogWarning(LoadGeometry,OS_TEXT("Optional vertex semantic ")
                    + ToOSString(::hgl::render::GetVertexSemanticName(geometry_attribute->semantic))
                    + OS_TEXT(" not found in file, using zero-filled placeholder: ") + filename);
                continue;
            }

            void *vab_ptr = vab->Map(0, header.vertexCount);
            if(!vab_ptr)
            {
                MLogError(LoadGeometry,OS_TEXT("Cannot map VAB for attribute index ") + OSString::numberOf(vab_index) + OS_TEXT(" in file ") + filename);
                return false;
            }

            const size_t target_stride = ::hgl::render::vulkan::GetStrideByFormat(geometry_attribute->format);
            const size_t target_size = size_t(header.vertexCount) * target_stride;

            if(geometry_attribute->format == src_attr->format)
            {
                // Exact format match: read directly into VertexAttribBuffer
                if(mpr->ReadFile(src_attr->entry_index, vab_ptr, 0, static_cast<uint32>(target_size)) != target_size)
                {
                    MLogError(LoadGeometry,OS_TEXT("Cannot read attribute data for ") + ToOSString(src_attr->name) + OS_TEXT(" from file ") + filename);
                    vab->Unmap();
                    return false;
                }
            }
            else if(geometry_attribute->semantic == ::hgl::render::VertexSemantic::Normal)
            {
                // Normal conversion: float3 (VK_FORMAT_R32G32B32_SFLOAT) -> V2UN8 (VK_FORMAT_R8G8_UNORM) or V2HF (VK_FORMAT_R16G16_SFLOAT)
                if(src_attr->format == VK_FORMAT_R32G32B32_SFLOAT)
                {
                    const size_t src_size = size_t(header.vertexCount) * sizeof(float) * 3;
                    AutoDeleteArray<float> src_normals(header.vertexCount * 3);
                    if(mpr->ReadFile(src_attr->entry_index, src_normals.data(), 0, static_cast<uint32>(src_size)) != src_size)
                    {
                        MLogError(LoadGeometry,OS_TEXT("Cannot read source float3 normals from file ") + filename);
                        vab->Unmap();
                        return false;
                    }

                    if(geometry_attribute->format == VK_FORMAT_R8G8_UNORM)
                    {
                        // Octahedral encoding + uint8 quantization (2B/vert)
                        EncodeNormalsToRG8(src_normals.data(), header.vertexCount, reinterpret_cast<uint8_t*>(vab_ptr));
                    }
                    else if(geometry_attribute->format == VK_FORMAT_R16G16_SFLOAT)
                    {
                        // Octahedral encoding + half2 conversion (4B/vert)
                        uint16_t *dst = reinterpret_cast<uint16_t*>(vab_ptr);
                        for(uint32_t vi = 0; vi < header.vertexCount; ++vi)
                        {
                            const float *n = src_normals.data() + vi * 3;
                            float p, q;
                            EncodeOctahedralNormal(n[0], n[1], n[2], p, q);
                            dst[vi * 2 + 0] = FloatToHalf(p);
                            dst[vi * 2 + 1] = FloatToHalf(q);
                        }
                    }
                    else
                    {
                        MLogError(LoadGeometry,OS_TEXT("Unsupported normal target format mismatch at index ") + OSString::numberOf(vab_index) + OS_TEXT(" in file ") + filename);
                        vab->Unmap();
                        return false;
                    }
                }
                else
                {
                    MLogError(LoadGeometry,OS_TEXT("Incompatible normal source format at index ") + OSString::numberOf(vab_index) + OS_TEXT(" in file ") + filename);
                    vab->Unmap();
                    return false;
                }
            }
            else if(geometry_attribute->semantic == ::hgl::render::VertexSemantic::TexCoord)
            {
                // UV conversion: float2 (VK_FORMAT_R32G32_SFLOAT) -> V2HF (VK_FORMAT_R16G16_SFLOAT)
                if(src_attr->format == VK_FORMAT_R32G32_SFLOAT && geometry_attribute->format == VK_FORMAT_R16G16_SFLOAT)
                {
                    const size_t src_size = size_t(header.vertexCount) * sizeof(float) * 2;
                    AutoDeleteArray<float> src_uvs(header.vertexCount * 2);
                    if(mpr->ReadFile(src_attr->entry_index, src_uvs.data(), 0, static_cast<uint32>(src_size)) != src_size)
                    {
                        MLogError(LoadGeometry,OS_TEXT("Cannot read source float2 UVs from file ") + filename);
                        vab->Unmap();
                        return false;
                    }

                    uint16_t *dst = reinterpret_cast<uint16_t*>(vab_ptr);
                    for(uint32_t vi = 0; vi < header.vertexCount; ++vi)
                    {
                        dst[vi * 2 + 0] = FloatToHalf(src_uvs[vi * 2 + 0]);
                        dst[vi * 2 + 1] = FloatToHalf(src_uvs[vi * 2 + 1]);
                    }
                }
                else
                {
                    MLogError(LoadGeometry,OS_TEXT("Incompatible UV source/target format at index ") + OSString::numberOf(vab_index) + OS_TEXT(" in file ") + filename);
                    vab->Unmap();
                    return false;
                }
            }
            else
            {
                MLogError(LoadGeometry,OS_TEXT("Attribute format mismatch at index ") + OSString::numberOf(vab_index) + OS_TEXT(" in file ") + filename);
                vab->Unmap();
                return false;
            }

            vab->Unmap();
        }

        return true;
    }

    // Read indices into index buffer(uniform uint32 indices)
    bool ReadIndicesData(hgl::io::minipack::MiniPackReader *mpr,
                         GeometryData *geo_data,
                         const GeometryHeader &header,
                         const OSString &filename)
    {
        if(header.indexStride!=1 && header.indexStride!=2 && header.indexStride!=4)
        {
            MLogError(LoadGeometry,OS_TEXT("Unsupported index stride ")+OSString::numberOf(header.indexStride)+OS_TEXT(" in file ") + filename);
            return false;
        }

        ::hgl::render::vulkan::IndexBuffer *ibo=geo_data->InitIBO(header.indexCount,::hgl::render::vulkan::IndexType::U32,"LoadGeometry:IBO");
        if(!ibo)
        {
            MLogError(LoadGeometry,OS_TEXT("Cannot create IBO for file ") + filename);
            return false;
        }

        const size_t index_size = static_cast<size_t>(header.indexCount) * header.indexStride;

        const int32 indices_index = mpr->FindFile(AnsiStringView("indices"));
        if(indices_index < 0)
        {
            MLogError(LoadGeometry,OS_TEXT("indices entry not found in file ") + filename);
            return false;
        }

        if(mpr->GetFileLength(indices_index) != index_size)
        {
            MLogError(LoadGeometry,OS_TEXT("Index data size mismatch in file ") + filename);
            return false;
        }

        AutoDeleteArray<uint8_t> raw(index_size);
        if(mpr->ReadFile(indices_index, raw.data(), 0, static_cast<uint32>(index_size)) != index_size)
        {
            MLogError(LoadGeometry,OS_TEXT("Cannot read index data from file ") + filename);
            return false;
        }

        // stride 1/2/4 -> uint32 统一展开（引擎废弃 U8/U16 索引）
        AutoDeleteArray<uint32_t> idx(header.indexCount);
        if(header.indexStride==4)
        {
            memcpy(idx.data(), raw.data(), index_size);
        }
        else if(header.indexStride==2)
        {
            const uint16_t *src16 = reinterpret_cast<const uint16_t*>(raw.data());
            for(uint32_t i=0;i<header.indexCount;++i)
                idx[i] = static_cast<uint32_t>(src16[i]);
        }
        else
        {
            for(uint32_t i=0;i<header.indexCount;++i)
                idx[i] = static_cast<uint32_t>(raw[i]);
        }

        if(!ibo->Write(idx.data(), header.indexCount))
        {
            MLogError(LoadGeometry,OS_TEXT("Cannot write index data for file ") + filename);
            return false;
        }

        // 真实内容来源：写入成功之后才捕获，版本取当前水位+1。此前 `CreateIndexBuffer`
        // 是以 `nullptr` 建的（没有内容可捕获），若不在这里补上，这条真实路径
        // 永远只能报 NoSource —— 也就不能声称「可无损卸载」。
        //
        // 只有整条分配才可捕获：共享池段/偏移非零时，这里的字节只是区段内容。
        if (ibo->IsWholeAllocation() && ibo->GetCount() == header.indexCount)
        {
            const uint64 content_bytes = uint64_t(ibo->GetStride()) * uint64_t(header.indexCount);

            if (content_bytes != 0 &&
                !ibo->CaptureContent(idx.data(), content_bytes,
                                     ibo->GetContentSource().NextVersion()))
                MLogWarning(LoadGeometry,OS_TEXT("IBO content mirror capture failed: ") + filename);
        }

        return true;
    }

    // ── R4 后续（contract §6.15）：叶集与源索引的**内容级**对拍 ────────────────
    //
    // 旧实现只能做计数级（Σ leaf.triangle_count == indexCount/3），因此「删掉一个正向面、
    // 再复制它的反向面」这种数量不变的畸形叶集会通过校验。这里在**发布之前**独立读取
    // `indices` 段（与 ReadIndicesData 同一解码规则），把每个叶 cluster 的三角形从
    // cluster-local 还原成 Geometry 顶点索引，按 R5 的「保留绕序」多重集逐三角形对拍。
    //
    // 比较口径与写出侧（lod/ClusterLodValidate.cpp）一致但独立实现：循环旋转
    // (a,b,c)/(b,c,a)/(c,a,b) 等价并取字典序最小者；反向排列不等价。
#ifdef ULRE_ENABLE_GEOMETRY_DIAGNOSTIC_VERIFY
    struct LoadTriKey
    {
        uint32_t v[3];
    };

    inline int CompareTriKey(const LoadTriKey &lhs, const LoadTriKey &rhs)
    {
        for (int i = 0; i < 3; ++i)
        {
            if (lhs.v[i] != rhs.v[i])
                return (lhs.v[i] < rhs.v[i]) ? -1 : 1;
        }
        return 0;
    }

    inline LoadTriKey MakeLoadTriKey(uint32_t a, uint32_t b, uint32_t c)
    {
        LoadTriKey best{{ a, b, c }};
        const LoadTriKey r1{{ b, c, a }};
        if (CompareTriKey(r1, best) < 0)
            best = r1;
        const LoadTriKey r2{{ c, a, b }};
        if (CompareTriKey(r2, best) < 0)
            best = r2;
        return best;
    }

    bool VerifyLeafContent(hgl::io::minipack::MiniPackReader *mpr,
                           const GeometryHeader &header,
                           const MeshletGeometryData &published,
                           const OSString &filename)
    {
        const uint32_t triangle_count = header.indexCount / 3u;
        if (triangle_count == 0u)
            return true; // 空几何：没有三角形可对拍

        const uint32_t leaf_count = uint32_t(published.clusters.leaf_ids.GetCount());
        if (leaf_count == 0u)
        {
            MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.15] 有三角形却没有叶 cluster：") + filename);
            return false;
        }

        // ── 源索引（stride 1/2/4 → uint32，与 ReadIndicesData 一致）──
        if (header.indexStride != 1 && header.indexStride != 2 && header.indexStride != 4)
        {
            MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.15] 不支持的索引宽度：") + filename);
            return false;
        }

        const size_t index_size = size_t(header.indexCount) * header.indexStride;
        const int32 indices_index = mpr->FindFile(AnsiStringView("indices"));
        if (indices_index < 0 || mpr->GetFileLength(indices_index) != index_size)
        {
            MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.15] indices 段缺失或长度不符：") + filename);
            return false;
        }

        AutoDeleteArray<uint8_t> raw(index_size);
        if (mpr->ReadFile(indices_index, raw.data(), 0, static_cast<uint32>(index_size)) != index_size)
        {
            MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.15] 无法读取 indices 段：") + filename);
            return false;
        }

        AutoDeleteArray<uint32_t> source(header.indexCount);
        if (header.indexStride == 4)
            memcpy(source.data(), raw.data(), index_size);
        else if (header.indexStride == 2)
        {
            const uint16_t *src16 = reinterpret_cast<const uint16_t *>(raw.data());
            for (uint32_t i = 0; i < header.indexCount; ++i)
                source[i] = uint32_t(src16[i]);
        }
        else
        {
            for (uint32_t i = 0; i < header.indexCount; ++i)
                source[i] = uint32_t(raw[i]);
        }

        // ── 叶集三角形（cluster-local → Geometry 顶点索引）──
        uint64_t leaf_triangles = 0;
        for (uint32_t k = 0; k < leaf_count; ++k)
        {
            const uint32_t cid = published.clusters.leaf_ids[int(k)].cluster_index;
            if (cid >= uint32_t(published.clusters.descriptors.GetCount()))
            {
                MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.15] 叶 cluster 下标越界：") + filename);
                return false;
            }
            leaf_triangles += uint64_t((published.clusters.descriptors[int(cid)].packed_counts >> 8) & 0xFFu);
        }
        if (leaf_triangles != uint64_t(triangle_count))
        {
            MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.20] 叶集三角形数与索引数不符：") + filename);
            return false;
        }

        AutoDeleteArray<LoadTriKey> source_keys(triangle_count);
        AutoDeleteArray<LoadTriKey> leaf_keys(static_cast<size_t>(triangle_count));

        for (uint32_t t = 0; t < triangle_count; ++t)
            source_keys[t] = MakeLoadTriKey(source[t * 3u], source[t * 3u + 1u], source[t * 3u + 2u]);

        const int vertex_pool = published.vertices.GetCount();
        const int triangle_pool = published.triangles.GetCount();

        size_t cursor = 0;
        for (uint32_t k = 0; k < leaf_count; ++k)
        {
            const uint32_t cid = published.clusters.leaf_ids[int(k)].cluster_index;
            const ssbo::MeshletDescriptorRow &d = published.clusters.descriptors[int(cid)];
            const uint32_t vertex_offset = d.vertex_offset;
            const uint32_t triangle_offset = d.triangle_offset;
            const uint32_t vcount = d.packed_counts & 0xFFu;
            const uint32_t tcount = (d.packed_counts >> 8) & 0xFFu;

            if (uint64_t(vertex_offset) + vcount > uint64_t(vertex_pool)
                || uint64_t(triangle_offset) + tcount > uint64_t(triangle_pool))
            {
                MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.2] 叶 cluster 区间越界：") + filename);
                return false;
            }

            for (uint32_t t = 0; t < tcount; ++t)
            {
                const uint32_t packed = published.triangles[int(triangle_offset + t)].packed_indices;
                const uint32_t l[3] = { packed & 0xFFu, (packed >> 8) & 0xFFu, (packed >> 16) & 0xFFu };

                uint32_t s[3];
                for (int e = 0; e < 3; ++e)
                {
                    if (l[e] >= vcount)
                    {
                        MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.4] 三角形局部索引越界：") + filename);
                        return false;
                    }
                    s[e] = published.vertices[int(vertex_offset + l[e])].vertex_index;
                    if (s[e] >= header.vertexCount)
                    {
                        MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.3] 顶点映射越界：") + filename);
                        return false;
                    }
                }

                leaf_keys[cursor++] = MakeLoadTriKey(s[0], s[1], s[2]);
            }
        }

        if (cursor != size_t(triangle_count))
        {
            MLogError(LoadGeometry, OS_TEXT("[ClusterLOD 6.20] 叶集三角形展开数不符：") + filename);
            return false;
        }

        std::sort(source_keys.data(), source_keys.data() + triangle_count,
                  [](const LoadTriKey &a, const LoadTriKey &b) { return CompareTriKey(a, b) < 0; });
        std::sort(leaf_keys.data(), leaf_keys.data() + triangle_count,
                  [](const LoadTriKey &a, const LoadTriKey &b) { return CompareTriKey(a, b) < 0; });

        for (uint32_t t = 0; t < triangle_count; ++t)
        {
            if (CompareTriKey(source_keys[t], leaf_keys[t]) == 0)
                continue;

            MLogError(LoadGeometry,
                OS_TEXT("[ClusterLOD 6.15] 叶集与源索引三角不一致：") + filename
                + OS_TEXT("（首个差异 #") + OSString::numberOf(t)
                + OS_TEXT("：源 (") + OSString::numberOf(source_keys[t].v[0])
                + OS_TEXT(",") + OSString::numberOf(source_keys[t].v[1])
                + OS_TEXT(",") + OSString::numberOf(source_keys[t].v[2])
                + OS_TEXT(") 叶 (") + OSString::numberOf(leaf_keys[t].v[0])
                + OS_TEXT(",") + OSString::numberOf(leaf_keys[t].v[1])
                + OS_TEXT(",") + OSString::numberOf(leaf_keys[t].v[2])
                + OS_TEXT(")）"));
            return false;
        }

        return true;
    }

#endif // ULRE_ENABLE_GEOMETRY_DIAGNOSTIC_VERIFY

    // ═══════════════════════════════════════════════════════════════════════════
    // Geometry v4：GPU-Native Cluster DAG 七段的零重排读取与快速安全校验
    //
    // 唯一权威：doc/meshlet-lod-build-contract.md §3（文件 ABI）与 §6（规则 1~21）。
    // 与写出侧（GLTFConvert 的 lod/ClusterLodValidate.cpp）相互独立实现，用于交叉验证。
    //
    // 阶段 B 的发布策略（contract §4 备注）：
    //   descriptors/bounds 只发布**叶 cluster** 子集 ⇒ 现有 Meshlet 通道的绘制结果
    //   与 v1 完全一致（叶集不重不漏覆盖源表面）；vertices/triangles 发布全量池
    //   （叶描述符按绝对偏移引用）。DAG 全量（metas/groups/members/leaf_ids）
    //   只驻留 CPU，阶段 C/D 才上传为 GPU 表并改为发布全量 cluster。
    //
    // §6.15 的「多重集精确等于源三角形」需要索引缓冲，而本函数在索引读取之前执行，
    // 因此加载侧只做计数级覆盖（Σ 叶三角形数 == indexCount/3）；精确等价在写出侧
    // （BuildClusterDag 末尾的 ValidateClusterDag，携带 source_indices）闭合。
    // ═══════════════════════════════════════════════════════════════════════════

#pragma pack(push, 1)
    // ClusterHeader（Geometry v4 / cluster format v2，64 字节）
    struct FileClusterHeader
    {
        uint32_t magic;                 // 'CLOD'
        uint16_t format_version;        // 3 = GPU-Native（Standard / DGF 双模式）
        uint16_t flags;                 // bit0 = DGF 模式；bit1 = 含 BVH 段（当前不支持）
        uint32_t cluster_count;
        uint32_t group_count;
        uint32_t member_total;
        uint32_t leaf_count;
        uint32_t cluster_vertex_total;
        uint32_t cluster_triangle_total;
        uint32_t bvh_node_count;
        uint32_t bvh_root_count;
        uint16_t max_depth;
        uint16_t cluster_record_size;   // 16 = MeshletDescriptorRow
        uint16_t group_record_size;     // 48 = ClusterGroupRow
        uint16_t bounds_record_size;    // 32 = MeshletBoundsRow
        uint16_t max_cluster_vertices;  // 64
        uint16_t max_cluster_triangles; // 124
        uint32_t reserved0[3];
    };
#pragma pack(pop)

    static_assert(sizeof(FileClusterHeader) == 64, "ClusterHeader must be 64 bytes");

    constexpr uint32_t kClusterHeaderBytes = 64u;
    constexpr uint32_t kClusterSectionBytesLimit = 0x7FFFFFFFu;

    inline bool IsFiniteF(const float v) { return std::isfinite(v) != 0; }

    // DGF 块头（仅解析前 20B 位域，字段布局对照 DGFLib/DGF.cpp 与 DGFDecompression.hlsl）。
    struct DgfBlockHeaderInfo
    {
        uint32_t num_tris = 0;
        uint32_t num_verts = 0;
        uint32_t bits_per_index = 0;
        uint32_t bits_per_component[3] = { 0, 0, 0 };
        int32_t  anchor[3] = { 0, 0, 0 };
        float    scale = 0.0f;
        uint32_t bit_size = 0;
        uint32_t geom_id_meta = 0;
        bool     have_geom_palette = false;
        bool     have_user_data = false;
    };

    bool ParseDgfBlockHeader(const ssbo::DgfBlockRow &row, DgfBlockHeaderInfo &out)
    {
        const uint32_t h0 = row.words[0];
        const uint32_t h1 = row.words[1];
        const uint32_t h2 = row.words[2];
        const uint32_t h3 = row.words[3];
        const uint32_t h4 = row.words[4];

        out.num_tris = ((h0 >> 16u) & 0x3Fu) + 1u;
        out.num_verts = ((h0 >> 10u) & 0x3Fu) + 1u;
        out.bits_per_index = ((h0 >> 8u) & 3u) + 3u;
        out.bits_per_component[0] = (h2 & 0xFu) + 1u;
        out.bits_per_component[1] = ((h2 >> 4u) & 0xFu) + 1u;
        out.bits_per_component[2] = (h3 & 0xFu) + 1u;
        out.anchor[0] = static_cast<int32_t>(h1) >> 8;
        out.anchor[1] = static_cast<int32_t>(h2) >> 8;
        out.anchor[2] = static_cast<int32_t>(h3) >> 8;
        const uint32_t scale_bits = (h1 & 0xFFu) << 23u;
        std::memcpy(&out.scale, &scale_bits, sizeof(out.scale));
        out.have_user_data = ((h4 >> 29u) & 1u) != 0u;
        out.bit_size = 32u * (5u + (out.have_user_data ? 1u : 0u));
        out.geom_id_meta = h0 >> 22u;
        out.have_geom_palette = (h3 & 0x80u) != 0u;

        if (out.num_tris == 0u || out.num_tris > 64u
            || out.num_verts == 0u || out.num_verts > 64u)
            return false;
        if (out.bits_per_index < 3u || out.bits_per_index > 6u)
            return false;
        for (uint32_t b : out.bits_per_component)
        {
            if (b == 0u || b > 16u)
                return false;
        }
        if (!IsFiniteF(out.scale) || out.scale <= 0.0f)
            return false;
        if (out.bit_size > 128u * 8u)
            return false;
        return true;
    }

    bool ReadRawInto(hgl::io::minipack::MiniPackReader *mpr,
                     const char *name,
                     const uint64_t expect_bytes,
                     void *dst,
                     const OSString &filename)
    {
        const int32_t index = mpr->FindFile(AnsiStringView(name));
        if (index < 0)
        {
            MLogError(LoadGeometry, OS_TEXT("Geometry v4 缺少数据段 ") + ToOSString(name) + OS_TEXT("：") + filename);
            return false;
        }

        const uint32_t bytes = mpr->GetFileLength(index);
        if (expect_bytes > uint64_t(kClusterSectionBytesLimit) || uint64_t(bytes) != expect_bytes)
        {
            MLogError(LoadGeometry, OS_TEXT("Geometry v4 数据段 ") + ToOSString(name)
                + OS_TEXT(" 尺寸与 ClusterHeader 不符：") + filename
                + OS_TEXT("（实际 ") + OSString::numberOf(bytes)
                + OS_TEXT("，期望 ") + OSString::numberOf(static_cast<unsigned int>(expect_bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : expect_bytes))
                + OS_TEXT("）"));
            return false;
        }

        if (bytes > 0 && (!dst || mpr->ReadFile(index, dst, 0, bytes) != bytes))
        {
            MLogError(LoadGeometry, OS_TEXT("无法读取 Geometry v4 数据段 ") + ToOSString(name) + OS_TEXT("：") + filename);
            return false;
        }

        return true;
    }

    bool ReadClusterData(hgl::io::minipack::MiniPackReader *mpr,
                         const OSString &filename,
                         const uint32_t geometry_vertex_count,
                         const uint32_t geometry_triangle_count,
                         MeshletGeometryData &out)
    {
        auto reject = [&](const char *what, const uint64_t index) -> bool
        {
            MLogError(LoadGeometry, OS_TEXT("Geometry v5 Cluster DAG 校验失败：") + ToOSString(what)
                + OS_TEXT(" #") + OSString::numberOf(static_cast<unsigned int>(index))
                + OS_TEXT("：") + filename);
            out.Clear();
            return false;
        };

        FileClusterHeader header{};
        if (!ReadRawInto(mpr, "cluster_header", kClusterHeaderBytes, &header, filename))
            return false;

        if (header.magic != 0x444F4C43u)
            return reject("cluster_header magic 不是 'CLOD'", header.magic);
        if (header.format_version != 3u)
            return reject("cluster_header format_version 必须为 3", header.format_version);
        if (header.cluster_record_size != 16u
            || header.group_record_size != 48u
            || header.bounds_record_size != 32u)
            return reject("GPU-Native 段行宽必须为 descriptor=16/group=48/bounds=32", header.cluster_record_size);
        if ((header.flags & ~uint16_t(1u)) != 0u)
            return reject("cluster_header flags 含未定义位", header.flags);
        const bool is_dgf = (header.flags & 1u) != 0u;
        if (header.max_cluster_vertices != 64u
            || header.max_cluster_triangles != (is_dgf ? 64u : 124u))
            return reject("max_cluster_vertices/triangles 与读取器不一致", header.max_cluster_vertices);
        if (header.reserved0[0] != 0u || header.reserved0[1] != 0u || header.reserved0[2] != 0u)
            return reject("cluster_header reserved 非 0", 0);
        if (header.bvh_node_count != 0u || header.bvh_root_count != 0u)
            return reject("本读取器尚不支持含 BVH 段的 Cluster DAG", header.bvh_node_count);
        if (header.max_depth > 255u)
            return reject("max_depth 超出 u8 范围", header.max_depth);

        const uint32_t cluster_count = header.cluster_count;
        const uint32_t group_count = header.group_count;
        const uint32_t member_total = header.member_total;
        const uint32_t leaf_count = header.leaf_count;
        const uint32_t vertex_total = header.cluster_vertex_total;
        const uint32_t triangle_total = header.cluster_triangle_total;

        if (cluster_count == 0u || group_count == 0u || leaf_count == 0u
            || vertex_total == 0u || triangle_total == 0u)
            return reject("cluster 段计数为 0", cluster_count);
        if (leaf_count > cluster_count)
            return reject("leaf_count 大于 cluster_count", leaf_count);
        if (member_total != cluster_count)
            return reject("member_total 与 cluster_count 不符", member_total);
        if (cluster_count > 0x7FFFFFFFu || group_count > 0x7FFFFFFFu
            || member_total > 0x7FFFFFFFu || leaf_count > 0x7FFFFFFFu
            || vertex_total > 0x7FFFFFFFu || triangle_total > 0x7FFFFFFFu)
            return reject("cluster 段计数超出可索引上限", cluster_count);

        out.clusters.metas.Resize(int(cluster_count));
        out.clusters.descriptors.Resize(int(cluster_count));
        out.clusters.bounds.Resize(int(cluster_count));
        out.clusters.groups.Resize(int(group_count));
        out.clusters.members.Resize(int(member_total));
        out.clusters.leaf_ids.Resize(int(leaf_count));
        out.vertices.Resize(int(vertex_total));
        if (is_dgf)
            out.dgf_blocks.Resize(int(cluster_count));
        else
            out.triangles.Resize(int(triangle_total));
        out.clusters.max_depth = header.max_depth;

        if (!out.clusters.metas.GetData() || !out.clusters.descriptors.GetData()
            || !out.clusters.bounds.GetData() || !out.clusters.groups.GetData()
            || !out.clusters.members.GetData() || !out.clusters.leaf_ids.GetData()
            || !out.vertices.GetData()
            || (is_dgf ? !out.dgf_blocks.GetData() : !out.triangles.GetData()))
            return reject("cluster 段分配失败", cluster_count);

        // DGF 模式禁止 cluster_triangles；Standard 模式禁止 cluster_dgf_blocks（双向一致）。
        const int32_t forbidden_cluster_section = mpr->FindFile(
            AnsiStringView(is_dgf ? "cluster_triangles" : "cluster_dgf_blocks"));
        if (forbidden_cluster_section >= 0)
            return reject(is_dgf ? "DGF 模式禁止出现 cluster_triangles 段" : "Standard 模式禁止出现 cluster_dgf_blocks 段", 0);

        // GPU-Native 段直接字节读取进 GPU 行镜像（小端、布局与 GPU 行完全一致，零逐字段转换）。
        if (!ReadRawInto(mpr, "cluster_metas", uint64_t(cluster_count) * sizeof(ssbo::ClusterMetaRow),
                         out.clusters.metas.GetData(), filename)
         || !ReadRawInto(mpr, "cluster_descriptors", uint64_t(cluster_count) * sizeof(ssbo::MeshletDescriptorRow),
                         out.clusters.descriptors.GetData(), filename)
         || !ReadRawInto(mpr, "cluster_bounds", uint64_t(cluster_count) * sizeof(ssbo::MeshletBoundsRow),
                         out.clusters.bounds.GetData(), filename)
         || !ReadRawInto(mpr, "cluster_groups", uint64_t(group_count) * sizeof(ssbo::ClusterGroupRow),
                         out.clusters.groups.GetData(), filename)
         || !ReadRawInto(mpr, "cluster_members", uint64_t(member_total) * sizeof(ssbo::ClusterMemberRow),
                         out.clusters.members.GetData(), filename)
         || !ReadRawInto(mpr, "cluster_vertices", uint64_t(vertex_total) * sizeof(ssbo::MeshletVertexRow),
                         out.vertices.GetData(), filename))
        {
            out.Clear();
            return false;
        }
        if (is_dgf)
        {
            if (!ReadRawInto(mpr, "cluster_dgf_blocks",
                    uint64_t(cluster_count) * sizeof(ssbo::DgfBlockRow),
                    out.dgf_blocks.GetData(), filename))
            {
                out.Clear();
                return false;
            }
        }
        else
        {
            if (!ReadRawInto(mpr, "cluster_triangles",
                    uint64_t(triangle_total) * sizeof(ssbo::MeshletTriangleRow),
                    out.triangles.GetData(), filename))
            {
                out.Clear();
                return false;
            }
        }

        // ── 快速安全校验：仅 O(1) + O(cluster/group/vertex/triangle)，不做重排序/语义重证 ──
        const auto *metas = out.clusters.metas.GetData();
        const auto *desc = out.clusters.descriptors.GetData();
        const auto *bounds = out.clusters.bounds.GetData();
        const auto *groups = out.clusters.groups.GetData();
        const auto *members = out.clusters.members.GetData();
        const auto *verts = out.vertices.GetData();
        const auto *tris = is_dgf ? nullptr : out.triangles.GetData();
        const auto *dgf_blocks = is_dgf ? out.dgf_blocks.GetData() : nullptr;

        uint64_t leaf_triangles = 0;
        for (uint32_t i = 0; i < cluster_count; ++i)
        {
            const ssbo::ClusterMetaRow &m = metas[i];
            const ssbo::MeshletDescriptorRow &d = desc[i];

            if (m.owner_group >= group_count)
                return reject("cluster owner_group 越界", i);
            const bool leaf = (m.refined_group == ssbo::kClusterGroupNone);
            if (!leaf && m.refined_group >= group_count)
                return reject("cluster refined_group 越界", i);
            if (leaf != (i < leaf_count))
                return reject("叶 cluster 必须位于 [0, leaf_count) 前缀且非叶在其后", i);
            if (m.reserved != 0u)
                return reject("cluster meta reserved 非 0", i);
            const uint32_t depth = ssbo::GetClusterDepth(m);
            const uint32_t flags = ssbo::GetClusterFlags(m);
            if (depth > header.max_depth || (flags & ~ssbo::kClusterFlagLeaf) != 0u)
                return reject("cluster depth/flags 非法", i);
            if (leaf != ((flags & ssbo::kClusterFlagLeaf) != 0u))
                return reject("cluster leaf 标志与 refined_group 不一致", i);

            const uint32_t vcount = d.packed_counts & 0xFFu;
            const uint32_t tcount = (d.packed_counts >> 8u) & 0xFFu;
            const uint32_t format = (d.packed_counts >> 16u) & 0xFFu;
            const uint32_t dflags = (d.packed_counts >> 24u) & 0xFFu;
            if (vcount == 0u || vcount > 64u || tcount == 0u || tcount > (is_dgf ? 64u : 124u))
                return reject("cluster descriptor 顶点/三角形计数越界", i);
            if (format != (is_dgf ? 1u : 0u) || dflags != 0u)
                return reject("cluster descriptor 格式/标志与 cluster_header 不一致", i);
            if (d.bounds_index != i)
                return reject("cluster descriptor bounds_index 必须为几何内局部下标", i);
            if (uint64_t(d.vertex_offset) + vcount > vertex_total)
                return reject("cluster descriptor 顶点区间越界", i);
            if (is_dgf)
            {
                if (d.triangle_offset != 0u)
                    return reject("DGF cluster descriptor triangle_offset 必须为 0", i);
                DgfBlockHeaderInfo bh{};
                if (!dgf_blocks || !ParseDgfBlockHeader(dgf_blocks[i], bh))
                    return reject("DGF 块头非法", i);
                if (bh.num_verts != vcount || bh.num_tris != tcount)
                    return reject("DGF 块头计数与 descriptor 不一致", i);
                if (uint64_t(tcount) > triangle_total)
                    return reject("DGF 三角形总数越界", i);
            }
            else
            {
                if (uint64_t(d.triangle_offset) + tcount > triangle_total)
                    return reject("cluster descriptor 三角形区间越界", i);
                // 该 cluster 的每个三角形局部顶点索引必须 < vcount。
                for (uint32_t t = 0; t < tcount; ++t)
                {
                    const uint32_t packed = tris[d.triangle_offset + t].packed_indices;
                    const uint32_t l0 = packed & 0xFFu;
                    const uint32_t l1 = (packed >> 8u) & 0xFFu;
                    const uint32_t l2 = (packed >> 16u) & 0xFFu;
                    if (l0 >= vcount || l1 >= vcount || l2 >= vcount)
                        return reject("cluster_triangles 局部索引越界", i);
                }
            }
            if (leaf)
                leaf_triangles += tcount;

            const ssbo::MeshletBoundsRow &b = bounds[i];
            if (!IsFiniteF(b.center_radius.x) || !IsFiniteF(b.center_radius.y)
                || !IsFiniteF(b.center_radius.z) || !IsFiniteF(b.center_radius.w)
                || b.center_radius.w < 0.0f)
                return reject("cluster bounds 非有限或半径为负", i);
        }

        if (is_dgf)
        {
            uint64_t dgf_triangles = 0;
            for (uint32_t i = 0; i < cluster_count; ++i)
                dgf_triangles += (desc[i].packed_counts >> 8u) & 0xFFu;
            if (dgf_triangles != triangle_total)
                return reject("DGF 块三角形总数与 cluster_triangle_total 不符", dgf_triangles);
        }

        if (geometry_triangle_count > 0u && leaf_triangles != uint64_t(geometry_triangle_count))
            return reject("叶集三角形总数与 Geometry 索引数不符", leaf_triangles);

        for (uint32_t v = 0; v < vertex_total; ++v)
        {
            if (verts[v].vertex_index >= geometry_vertex_count)
                return reject("cluster_vertices 索引超出 Geometry 顶点数", v);
        }

        for (uint32_t g = 0; g < group_count; ++g)
        {
            const ssbo::ClusterGroupRow &gr = groups[g];
            if (gr.depth < 0 || uint32_t(gr.depth) > header.max_depth)
                return reject("group depth 越界", g);
            if (gr.member_count == 0u
                || uint64_t(gr.member_first) + gr.member_count > member_total)
                return reject("group member 区间越界或为空", g);
            if ((gr.flags & ~uint32_t(ssbo::kClusterGroupFlagTerminal)) != 0u)
                return reject("group flags 含未定义位", g);
            if (!IsFiniteF(gr.center_radius.x) || !IsFiniteF(gr.center_radius.y)
                || !IsFiniteF(gr.center_radius.z) || !IsFiniteF(gr.center_radius.w)
                || gr.center_radius.w < 0.0f)
                return reject("group center/radius 非法", g);
            const float err = gr.error_ext.x;
            if ((gr.flags & ssbo::kClusterGroupFlagTerminal) != 0u)
            {
                if (err != FLT_MAX)
                    return reject("terminal group error 非 FLT_MAX", g);
            }
            else if (!IsFiniteF(err) || err < 0.0f)
                return reject("非 terminal group error 非法", g);
        }

        for (uint32_t m = 0; m < member_total; ++m)
        {
            if (members[m].cluster_index >= cluster_count)
                return reject("cluster_members 下标越界", m);
        }

        // 叶下标合成：v4 约定叶恒为 [0, leaf_count)，无需再从文件读取叶表。
        for (uint32_t k = 0; k < leaf_count; ++k)
            out.clusters.leaf_ids[int(k)].cluster_index = k;

        if (!out.clusters.IsValid() || !out.IsValid())
        {
            out.Clear();
            return false;
        }

        MLogInfo(LoadGeometry, OS_TEXT("已载入 Cluster DAG：") + filename
            + OS_TEXT("（cluster ") + OSString::numberOf(cluster_count)
            + OS_TEXT(", group ") + OSString::numberOf(group_count)
            + OS_TEXT(", 叶 ") + OSString::numberOf(leaf_count)
            + OS_TEXT(", 深度 ") + OSString::numberOf(header.max_depth)
            + OS_TEXT(", 格式 ") + (is_dgf ? OS_TEXT("DGF") : OS_TEXT("Standard")) + OS_TEXT("）"));
        return true;
    }

    // 当前格式只有一个版本（v5），cluster 段由 header.flags 声明。
    // 声明有 → 必须对应模式的段齐全（ReadClusterData 内的 ReadRawInto 会逐段拒绝缺失/尺寸不符）；
    // 声明无 → 不得出现任何 cluster_* 段。
    bool ReadMeshletData(hgl::io::minipack::MiniPackReader *mpr,
                         const OSString &filename,
                         const uint8_t geometry_flags,
                         const uint32_t geometry_vertex_count,
                         const uint32_t geometry_triangle_count,
                         MeshletGeometryData &out)
    {
        const bool has_cluster = (geometry_flags & kGeometryFlagHasCluster) != 0u;
        if (has_cluster)
            return ReadClusterData(mpr, filename, geometry_vertex_count, geometry_triangle_count, out);

        if (mpr->FindFile(AnsiStringView("cluster_header")) >= 0
            || mpr->FindFile(AnsiStringView("cluster_dgf_blocks")) >= 0)
        {
            MLogError(LoadGeometry, OS_TEXT("GeometryHeader 未声明 cluster 数据，但文件含 cluster 段：") + filename);
            return false;
        }
        return true;
    }

    // Orchestrate reading attributes and indices into GeometryData
    bool ReadGeometryData(hgl::io::minipack::MiniPackReader *mpr,
                          GeometryData *geo_data,
                          const GeometryVertexFormat &geometry_vertex_format,
                          const GeometryHeader &header,
                          const OSString &filename)
    {
        if(!geo_data)
        {
            MLogError(LoadGeometry,OS_TEXT("GeometryData is null for file ") + filename);
            return false;
        }

        if(header.attributeCount>0)
        {
            ValueArray<FileAttribute> file_attributes;
            if(!ParseAttributeMeta(mpr, header, filename, file_attributes))
                return false;

            if(!ReadAttributesVBO(mpr, geo_data, geometry_vertex_format, header, file_attributes, filename))
                return false;
        }

        if(header.indexCount>0)
        {
            if(!ReadIndicesData(mpr, geo_data, header, filename))
                return false;
        }

        return true;
    }
}

static Geometry *LoadGeometryFromReader(::hgl::render::vulkan::Device *device,const GeometryVertexFormat &geometry_vertex_format,hgl::io::minipack::MiniPackReader *mpr,const OSString &debug_name)
{
    // 1) Read GeometryHeader
    GeometryHeader header{};
    if(!ReadGeometryHeader(mpr, header, debug_name))
        return nullptr;

    MeshletGeometryData meshlet_data;
    if (header.primitiveType == static_cast<uint8_t>(::hgl::render::PrimitiveType::Triangles)
        && !ReadMeshletData(mpr, debug_name, header.flags, header.vertexCount,
                            header.indexCount / 3u, meshlet_data))
        return nullptr;

#ifdef ULRE_ENABLE_GEOMETRY_DIAGNOSTIC_VERIFY
    // 显式诊断开关：仅开发/测试对拍使用，正常运行路径不做全量三角形重排。
    if (meshlet_data.IsValid() && header.indexCount > 0u
        && !VerifyLeafContent(mpr, header, meshlet_data, debug_name))
        return nullptr;
#endif

    // 2) Read BoundingVolumes
    math::BoundingVolumes bounding_volumes;

    if(!ReadBoundingVolumes(mpr, bounding_volumes, debug_name))
        return nullptr;

    // 3) Create GeometryData and VertexAttribBuffers
    GeometryData *geo_data=CreateGeometryData(device,geometry_vertex_format,header.vertexCount);

    if(!geo_data)
    {
        MLogError(LoadGeometry,OS_TEXT("Cannot create GeometryData for source ") + debug_name);
        return(nullptr);
    }

    if(!geo_data->CreateAllVertexAttribBuffers())
    {
        MLogError(LoadGeometry,OS_TEXT("Cannot create VAB for source ") + debug_name);
        GeometryDataLifecycleAccess::Destroy(geo_data);
        return(nullptr);
    }

    // 4) Read attributes and indices into GeometryData
    if(!ReadGeometryData(mpr, geo_data, geometry_vertex_format, header, debug_name))
    {
        GeometryDataLifecycleAccess::Destroy(geo_data);
        return nullptr;
    }

    const U8String geo_name=ToU8String(debug_name);

    Geometry *geometry = GeometryFactory::Create((char *)geo_name.c_str(),geo_data);

    if(!geometry)
    {
        MLogError(LoadGeometry,OS_TEXT("Cannot create Geometry object for source ") + debug_name);
        GeometryDataLifecycleAccess::Destroy(geo_data);
        return(nullptr);
    }

    geometry->SetBoundingVolumes(bounding_volumes);
    if (!AttachSkinBuffersReader(device, mpr, geometry, header.vertexCount, debug_name))
    {
        GeometryFactoryInternal::Destroy(geometry);
        return nullptr;
    }
    if (meshlet_data.IsValid() && !geometry->SetMeshletData(meshlet_data))
    {
        MLogError(LoadGeometry, OS_TEXT("无法绑定 Meshlet 数据到几何体：") + debug_name);
        GeometryFactoryInternal::Destroy(geometry);
        return nullptr;
    }

    return geometry;
}

Geometry *LoadGeometry(::hgl::render::vulkan::Device *device,const GeometryVertexFormat &geometry_vertex_format,const OSString &filename)
{
    // 统一取流：`filename` 既可以是历史裸路径，也可以是
    // `pack(res):geo/presets/torus`（无扩展名逻辑路径）或 `pack(res):id:<32 hex>`。
    // 这样从「目录包裹」切到「真实打包文件」时本函数一行都不用改。
    AnsiString open_error;

    hgl::io::InputStream *stream=OpenAssetInputStream(filename,asset::AssetType::Geometry,&open_error);

    if(!stream)
    {
        MLogError(LoadGeometry,OS_TEXT("Cannot open geometry asset ") + filename
                              + OS_TEXT(" : ") + OSString(ToOSString(open_error)));
        return(nullptr);
    }

    return LoadGeometryFromStream(device,geometry_vertex_format,stream,filename);
}

Geometry *LoadGeometryFromStream(::hgl::render::vulkan::Device *device,const GeometryVertexFormat &geometry_vertex_format,hgl::io::InputStream *stream,const OSString &debug_name)
{
    using namespace hgl::io::minipack;

    if(!stream)
    {
        MLogError(LoadGeometry,OS_TEXT("LoadGeometryFromStream: null stream for ") + debug_name);
        return(nullptr);
    }

    // 所有权移交：GetMiniPackReader 成功时由读取器释放，失败时就地释放。
    // 因此这里无论成败都不得再 delete stream。
    MiniPackReader *mpr = GetMiniPackReader(stream);

    if(!mpr)
    {
        MLogError(LoadGeometry,OS_TEXT("LoadGeometryFromStream: cannot parse minipack for ") + debug_name);
        return(nullptr);
    }

    Geometry *geometry = LoadGeometryFromReader(device,geometry_vertex_format,mpr,debug_name);

    delete mpr;
    return geometry;
}

Geometry *LoadGeometryFromMiniPackBytes(::hgl::render::vulkan::Device *device,const GeometryVertexFormat &geometry_vertex_format,const void *bytes,const uint32 size,const OSString &debug_name)
{
    using namespace hgl::io;

    if(!bytes || size == 0)
    {
        MLogError(LoadGeometry,OS_TEXT("LoadGeometryFromMiniPackBytes: empty source for ") + debug_name);
        return nullptr;
    }

    MemoryInputStream *mis = new MemoryInputStream;

    if(!mis->Link(bytes,size))
    {
        delete mis;
        MLogError(LoadGeometry,OS_TEXT("LoadGeometryFromMiniPackBytes: cannot link memory stream for ") + debug_name);
        return nullptr;
    }

    return LoadGeometryFromStream(device,geometry_vertex_format,static_cast<InputStream *>(mis),debug_name);
}
    // ==================== Direct-to-Staging 异步装载（GpuUploadQueue DMA） ====================

    namespace
    {
        using hgl::io::minipack::MiniPackReader;
        using hgl::io::minipack::MiniPackMemory;

        /**
         * MiniPackMemory -> MiniPackReader 适配器。
         *
         * DMA 资格判定要复用经典路径的同一套解析辅助函数（它们经 ReadFile 逐条读取），
         * 而 MiniPackMemory 只有 Map 指针访问。本适配器把 ReadFile 变成 Map + memcpy，
         * 使内存视图拥有与磁盘读取器完全一致的解析语义，不复制任何校验逻辑。
         * 不持有 mpm 的生命周期：它的存活由调用方保证（视图指向已 Map 的 staging）。
         */
        class MemoryAsReader final : public MiniPackReader
        {
            MiniPackMemory *mp;

        public:

            explicit MemoryAsReader(MiniPackMemory *m) : mp(m) {}

            uint GetFileCount() const override { return mp->GetFileCount(); }
            int32 FindFile(const AnsiStringView &name) const override { return mp->FindFile(name); }
            uint32 GetFileLength(int32 index) const override { return mp->GetFileLength(index); }

            uint32 ReadFile(int32 index, void *buf, uint32 start, uint32 size) override
            {
                if (index < 0 || !buf)
                    return 0;

                const uint32 len = mp->GetFileLength(index);

                if (start >= len)
                    return 0;

                if (size > len - start)
                    size = len - start;

                const void *src = mp->Map(index);

                if (!src)
                    return 0;

                memcpy(buf, static_cast<const uint8 *>(src) + start, size);
                return size;
            }
        };

        struct StagedGeometrySubtask
        {
            uint64_t task_id = 0;
            bool     settled = false;
        };

        struct StagedGeometryJob
        {
            Geometry                         *geometry     = nullptr;   // DMA 目标几何（含 GPUDeviceLocal 缓冲）
            ::hgl::render::vulkan::Buffer                     *staging      = nullptr;   // 移交所有权；finalize 时 Unmap+delete
            ValueArray<StagedGeometrySubtask> subtasks;                 // 登记的子任务身份集合（禁止仅靠裸 pending）
            bool                              sealed       = false;     // 封口标志：所有子任务派发完毕后置 true
            bool                              failed       = false;
            GeometryLoadComplete              on_complete  = nullptr;
            void                             *user_data    = nullptr;
        };

        void FinalizeStagedGeometryJob(StagedGeometryJob *job)
        {
            Geometry *geometry = job->geometry;
            const bool success = !job->failed && geometry;

            if (job->staging)
            {
                job->staging->Unmap();
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(job->staging);
            }

            if (!success && geometry)
                GeometryFactoryInternal::Destroy(geometry);    // 失败回滚：连带删除半成品 GeometryData 与显存缓冲

            if (job->on_complete)
                job->on_complete(success ? geometry : nullptr, success, job->user_data);

            delete job;
        }

        void OnStagedGeometryTaskDone(GpuUploadTask *task, void *user_data)
        {
            StagedGeometryJob *job = static_cast<StagedGeometryJob *>(user_data);
            if (!job)
                return;

            if (!task || task->task_id == 0)
            {
                job->failed = true;
                return;
            }

            // 根据 task->task_id 核对已登记子任务
            StagedGeometrySubtask *found = nullptr;
            for (int i = 0; i < job->subtasks.GetCount(); ++i)
            {
                if (job->subtasks[i].task_id == task->task_id)
                {
                    found = &job->subtasks[i];
                    break;
                }
            }

            if (!found)
            {
                MLogErrorF(LoadGeometry,"staged geometry task not recognized: {}",
                          static_cast<unsigned long long>(task->task_id));
                return;
            }

            // 状态去重：重复回调幂等忽略，禁止重复扣减（防止过早 finalize 导致 UAF）
            if (found->settled)
            {
                MLogErrorF(LoadGeometry,"staged geometry task already settled: {}",
                          static_cast<unsigned long long>(task->task_id));
                return;
            }

            found->settled = true;

            if (task->state != UploadTaskState::Completed)
                job->failed = true;

            // 必须在 job 封口后且所有已登记子任务均终态时才允许 Finalize
            if (!job->sealed)
                return;

            for (int i = 0; i < job->subtasks.GetCount(); ++i)
            {
                if (!job->subtasks[i].settled)
                    return;
            }

            FinalizeStagedGeometryJob(job);
        }

        // 判定 minipack 内容能否原样 DMA：每个 gvf 属性都要有语义匹配、格式精确一致、
        // 长度吻合的源条目；索引只接受 U32 直通（U8/U16 需展开，走同步回退）。
        bool CanDirectDMAFromMemory(hgl::io::minipack::MiniPack *mpm,
                                    const GeometryHeader &header,
                                    const GeometryVertexFormat &geometry_vertex_format,
                                    const ValueArray<FileAttribute> &file_attributes)
        {
            if (header.indexCount > 0 && header.indexStride != 4)
                return false;

            const uint32_t gvf_attr_count = geometry_vertex_format.GetCount();
            if (gvf_attr_count == 0 || header.attributeCount == 0)
                return false;

            for (uint32_t vab_index = 0; vab_index < gvf_attr_count; ++vab_index)
            {
                const GeometryVertexAttributeFormat *geometry_attribute = geometry_vertex_format.Get(vab_index);
                if (!geometry_attribute)
                    return false;

                const FileAttribute *src_attr = nullptr;
                for (int i = 0; i < file_attributes.GetCount(); ++i)
                {
                    if (file_attributes[i].semantic == geometry_attribute->semantic)
                    {
                        src_attr = &file_attributes[i];
                        break;
                    }
                }

                if (!src_attr || src_attr->entry_index < 0)
                    return false;

                if (src_attr->format != geometry_attribute->format)
                    return false;

                const size_t stride = ::hgl::render::vulkan::GetStrideByFormat(geometry_attribute->format);
                if (stride == 0 || src_attr->entry_size != static_cast<uint32>(header.vertexCount * stride))
                    return false;
            }

            return true;
        }
    }//anonymous namespace

    void LoadGeometryFromStagingAsync(::hgl::render::vulkan::Device *device,
                                      const GeometryVertexFormat &geometry_vertex_format,
                                      GpuUploadQueue *queue,
                                      ::hgl::render::vulkan::Buffer *staging,
                                      const void *bytes,
                                      uint32 size,
                                      const OSString &debug_name,
                                      GeometryLoadComplete on_complete,
                                      void *user_data,
                                      const uint32_t owner_tag)
    {
        using namespace hgl::io::minipack;

        auto fail_sync = [&](bool release_staging)
        {
            if (release_staging && staging)
            {
                staging->Unmap();
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
            }
            if (on_complete)
                on_complete(nullptr, false, user_data);
        };

        if (!on_complete)
            return;    // 调用方错误；不触碰 staging，交由调用方清理

        if (!device || !bytes || size == 0)
        {
            fail_sync(true);
            return;
        }

        // 解析失败/需要格式转换/无队列 ⇒ 同步回退（经典路径，含转换逻辑），随后释放 staging。
        // v4 Cluster DAG 不再触发回退：准备阶段按同一常驻安全门读取 7 段直达 CPU 行镜像，
        // VertexAttribBuffer/索引缓冲走 Staging DMA；最终发布仍由拥有者线程的 RegisterMeshDrawParams 事务式完成。
        bool classic_fallback = true;

        MiniPackMemory *mpm = nullptr;
        GeometryHeader header{};
        math::BoundingVolumes bounding_volumes;
        ValueArray<FileAttribute> file_attributes;
        MeshletGeometryData staged_meshlet;

        if (queue)
        {
            mpm = GetMiniPackMemoryFromBytes(debug_name, bytes, size);

            MemoryAsReader reader(mpm);
            MiniPackReader *mpr = mpm ? &reader : nullptr;

            if (mpm
             && ReadGeometryHeader(mpr, header, debug_name)
             && ReadBoundingVolumes(mpr, bounding_volumes, debug_name)
             && ParseAttributeMeta(mpr, header, debug_name, file_attributes)
             && CanDirectDMAFromMemory(mpm, header, geometry_vertex_format, file_attributes))
            {
                classic_fallback = false;
            }
        }

        if (classic_fallback)
        {
            if (mpm)
                delete mpm;

            Geometry *geometry = LoadGeometryFromMiniPackBytes(device, geometry_vertex_format, bytes, size, debug_name);

            if (staging)
            {
                staging->Unmap();
                ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(staging);
            }

            on_complete(geometry, geometry != nullptr, user_data);
            return;
        }

        // 与经典路径共用同一 v4 快速安全门：读入 7 段直达行数组，不做转换/重排。
        {
            MemoryAsReader reader(mpm);
            MiniPackReader *mpr = &reader;
            if (header.primitiveType == static_cast<uint8_t>(::hgl::render::PrimitiveType::Triangles)
                && !ReadMeshletData(mpr, debug_name, header.flags, header.vertexCount,
                                    header.indexCount / 3u, staged_meshlet))
            {
                delete mpm;
                fail_sync(true);
                return;
            }
        }

        // ── DMA 路径：纯 device-local 几何 + 每 VertexAttribBuffer/索引缓冲一个 BufferToBuffer 任务 ──
        GeometryData *geo_data = CreateGeometryData(device, geometry_vertex_format, header.vertexCount,
                                                    ::hgl::render::vulkan::BufferAllocPolicy::GPUDeviceLocal);
        if (!geo_data)
        {
            MLogError(LoadGeometry, OS_TEXT("Cannot create device-local GeometryData for ") + debug_name);
            delete mpm;
            fail_sync(true);
            return;
        }

        if (!geo_data->CreateAllVertexAttribBuffers())
        {
            MLogError(LoadGeometry, OS_TEXT("Cannot create VAB for ") + debug_name);
            GeometryDataLifecycleAccess::Destroy(geo_data);
            delete mpm;
            fail_sync(true);
            return;
        }

        const U8String geo_name = ToU8String(debug_name);
        Geometry *geometry = GeometryFactory::Create((char *)geo_name.c_str(), geo_data);
        geometry->SetBoundingVolumes(bounding_volumes);

        if (!AttachSkinBuffersMemory(device, mpm, geometry, header.vertexCount, debug_name))
        {
            GeometryFactoryInternal::Destroy(geometry);
            delete mpm;
            fail_sync(true);
            return;
        }

        if (staged_meshlet.IsValid() && !geometry->SetMeshletData(staged_meshlet))
        {
            MLogError(LoadGeometry, OS_TEXT("Cannot attach Cluster DAG to async geometry: ") + debug_name);
            GeometryFactoryInternal::Destroy(geometry);
            delete mpm;
            fail_sync(true);
            return;
        }

        StagedGeometryJob *job = new StagedGeometryJob;
        job->geometry    = geometry;
        job->staging     = staging;
        job->on_complete = on_complete;
        job->user_data   = user_data;
        job->sealed      = false;    // 派发阶段未封口，禁止过早 finalize

        const uint8_t *base = static_cast<const uint8_t *>(bytes);
        const uint32_t gvf_attr_count = geometry_vertex_format.GetCount();

        for (uint32_t vab_index = 0; vab_index < gvf_attr_count; ++vab_index)
        {
            const GeometryVertexAttributeFormat *geometry_attribute = geometry_vertex_format.Get(vab_index);

            const FileAttribute *src_attr = nullptr;
            for (int i = 0; i < file_attributes.GetCount(); ++i)
            {
                if (file_attributes[i].semantic == geometry_attribute->semantic)
                {
                    src_attr = &file_attributes[i];
                    break;
                }
            }

            ::hgl::render::vulkan::VertexAttribBuffer *vab = geo_data->GetVertexAttribBuffer((int)vab_index);
            const void *src_ptr = src_attr ? mpm->Map(src_attr->entry_index) : nullptr;

            if (!vab || !src_ptr)
            {
                job->failed = true;
                break;
            }

            const VkDeviceSize src_offset = (const uint8_t *)src_ptr - base;
            const VkDeviceSize copy_size  = (VkDeviceSize)src_attr->entry_size;

            const uint64_t id = queue->EnqueueBufferCopy(staging, src_offset, vab, 0, copy_size,
                                                         UploadPriority::Normal,
                                                         OnStagedGeometryTaskDone, job, false,
                                                         owner_tag);
            if (id == 0)
            {
                job->failed = true;
                break;
            }
            job->subtasks.Add({id, false});
        }

        if (!job->failed && header.indexCount > 0)
        {
            const int32 indices_index = mpm->FindFile(AnsiStringView("indices"));
            ::hgl::render::vulkan::IndexBuffer *ibo = (indices_index >= 0)
                ? geo_data->InitIBO((int)header.indexCount, ::hgl::render::vulkan::IndexType::U32, "GeometryAsync:IBO")
                : nullptr;
            const void *src_ptr = ibo ? mpm->Map(indices_index) : nullptr;

            if (!src_ptr)
            {
                job->failed = true;
            }
            else
            {
                const VkDeviceSize src_offset = (const uint8_t *)src_ptr - base;
                const uint64_t id = queue->EnqueueBufferCopy(staging, src_offset, ibo, 0,
                                                             (VkDeviceSize)header.indexCount * 4,
                                                             UploadPriority::Normal,
                                                             OnStagedGeometryTaskDone, job, false,
                                                             owner_tag);
                if (id == 0)
                    job->failed = true;
                else
                    job->subtasks.Add({id, false});
            }
        }

        delete mpm;

        job->sealed = true;

        if (job->subtasks.IsEmpty())
        {
            job->failed = true;    // 一个任务都没挂上：视为失败，统一回滚
            FinalizeStagedGeometryJob(job);
            return;
        }

        // 检查是否在封口前所有已登记子任务都已完成
        bool all_settled = true;
        for (int i = 0; i < job->subtasks.GetCount(); ++i)
        {
            if (!job->subtasks[i].settled)
            {
                all_settled = false;
                break;
            }
        }

        if (all_settled)
        {
            FinalizeStagedGeometryJob(job);
            return;
        }
        // 否则：等待后续在途子任务回调以封口状态触发 Finalize
    }
}//namespace hgl::scene
