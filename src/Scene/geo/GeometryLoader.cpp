#include<hgl/scene/geo/LoadGeometry.h>
#include<hgl/scene/geo/detail/GeometryDataLifecycleAccess.h>
#include <hgl/vk/buffer/detail/BufferLifecycleAccess.h>
#include <hgl/scene/geo/GeometryFactory.h>
#include <hgl/scene/geo/detail/GeometryFactoryInternal.h>
#include<hgl/io/FileInputStream.h>
#include<hgl/type/String.h>
#include<hgl/type/Smart.h>
#include<hgl/type/ValueArray.h>
#include<hgl/log/Log.h>
#include<hgl/math/Sum.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/graph/contracts/PrimitiveType.h>
#include<hgl/math/geometry/BoundingVolumes.h>
#include<hgl/scene/geo/VKGeometryData.h>
#include<hgl/scene/geo/GeometryCreater.h>
#include<hgl/vk/VKDevice.h>
#include<hgl/vk/buffer/DeviceBuffer.h>
#include<hgl/io/MiniPack.h>
#include<hgl/io/MemoryInputStream.h>
#include<hgl/scene/module/GpuUploadQueue.h>
#include<hgl/scene/asset/AssetSourceMount.h>
#include<algorithm>
#include<cfloat>
#include<cmath>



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

    // 当前几何格式版本（R7：只有一个版本；v1/v2 一律拒绝并提示重转）。
    constexpr uint16_t kGeometryFormatVersion = 3;
    constexpr uint8_t kGeometryFlagHasCluster = 0x01;
#pragma pack(pop)

    struct FileAttribute
    {
        char name[graph::VERTEX_ATTRIB_NAME_MAX_LENGTH];
        VkFormat format;
        int32 entry_index;
        uint32 entry_size;
        graph::VertexSemantic semantic;

        bool operator==(const FileAttribute &rhs) const
        {
            return entry_index == rhs.entry_index && format == rhs.format && semantic == rhs.semantic;
        }
    };

    static graph::VertexSemantic ParseSemanticFromName(const char *name)
    {
        if(!name || !*name)
            return graph::VertexSemantic::Unknown;

        if(hgl::stricmp(name, "POSITION") == 0)
            return graph::VertexSemantic::Position;
        if(hgl::stricmp(name, "NORMAL") == 0)
            return graph::VertexSemantic::Normal;
        if(hgl::stricmp(name, "TANGENT") == 0)
            return graph::VertexSemantic::Tangent;
        if(hgl::stricmp(name, "BITANGENT") == 0)
            return graph::VertexSemantic::Bitangent;
        if(hgl::stricmp(name, "COLOR", 5) == 0)
            return graph::VertexSemantic::Color;
        if(hgl::stricmp(name, "TEXCOORD", 8) == 0)
            return graph::VertexSemantic::TexCoord;

        return graph::VertexSemantic::Unknown;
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

        // R7：只接受当前格式版本（3）。cluster 段是否存在由 header.flags bit0 声明。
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

        if(header.primitiveType>static_cast<uint8_t>(graph::PrimitiveType::Fan))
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
            const uint8_t copy_len = name_len < (graph::VERTEX_ATTRIB_NAME_MAX_LENGTH - 1) ? name_len : (graph::VERTEX_ATTRIB_NAME_MAX_LENGTH - 1);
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

    // Read attributes/VBOs by semantic mapping, with automatic format fallback conversion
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

            if(!src_attr || src_attr->entry_index < 0)
            {
                MLogError(LoadGeometry,OS_TEXT("Required vertex semantic ")
                    + ToOSString(graph::GetVertexSemanticName(geometry_attribute->semantic))
                    + OS_TEXT(" not found in file ") + filename);
                return false;
            }

            vk::VAB *vab = geo_data->GetVAB(vab_index);
            if(!vab)
            {
                MLogError(LoadGeometry,OS_TEXT("Cannot get VAB for attribute index ") + OSString::numberOf(vab_index) + OS_TEXT(" in file ") + filename);
                return false;
            }

            void *vab_ptr = vab->Map(0, header.vertexCount);
            if(!vab_ptr)
            {
                MLogError(LoadGeometry,OS_TEXT("Cannot map VAB for attribute index ") + OSString::numberOf(vab_index) + OS_TEXT(" in file ") + filename);
                return false;
            }

            const size_t target_stride = vk::GetStrideByFormat(geometry_attribute->format);
            const size_t target_size = size_t(header.vertexCount) * target_stride;

            if(geometry_attribute->format == src_attr->format)
            {
                // Exact format match: read directly into VAB
                if(mpr->ReadFile(src_attr->entry_index, vab_ptr, 0, static_cast<uint32>(target_size)) != target_size)
                {
                    MLogError(LoadGeometry,OS_TEXT("Cannot read attribute data for ") + ToOSString(src_attr->name) + OS_TEXT(" from file ") + filename);
                    vab->Unmap();
                    return false;
                }
            }
            else if(geometry_attribute->semantic == graph::VertexSemantic::Normal)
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
            else if(geometry_attribute->semantic == graph::VertexSemantic::TexCoord)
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

    // Read indices into IBO (uniform uint32 indices)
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

        vk::IndexBuffer *ibo=geo_data->InitIBO(header.indexCount,vk::IndexType::U32,"LoadGeometry:IBO");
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

        // 真实内容来源：写入成功之后才捕获，版本取当前水位+1。此前 `CreateIBO`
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

    // ═══════════════════════════════════════════════════════════════════════════
    // Geometry v3：Cluster DAG（Meshlet LOD）段的读取与强制校验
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
    struct FileMeshletBounds
    {
        float center[3];
        float radius;
        float cone_apex[3];
        float cone_axis[3];
        float cone_cutoff;
        int8_t cone_axis_s8[3];
        int8_t cone_cutoff_s8;
    };

    // ClusterHeader（contract §3.2，64 字节）
    struct FileClusterHeader
    {
        uint32_t magic;                 // 'CLOD'
        uint16_t format_version;        // 1
        uint16_t flags;                 // bit0 = 含 BVH 段
        uint32_t cluster_count;
        uint32_t group_count;
        uint32_t member_total;
        uint32_t leaf_count;
        uint32_t cluster_vertex_total;
        uint32_t cluster_triangle_total;
        uint32_t bvh_node_count;
        uint32_t bvh_root_count;
        uint16_t max_depth;
        uint16_t cluster_record_size;   // 32
        uint16_t group_record_size;     // 48
        uint16_t bounds_record_size;    // 48
        uint16_t max_cluster_vertices;  // 64
        uint16_t max_cluster_triangles; // 124
        uint32_t reserved0[3];
    };

    // ClusterRecord（§3.3，32 字节）
    struct FileClusterRecord
    {
        uint32_t vertex_offset;
        uint32_t triangle_offset;
        uint32_t bounds_index;
        uint32_t owner_group;
        int32_t refined_group;          // -1 = 叶（原始表面）
        uint8_t vertex_count;
        uint8_t triangle_count;
        uint8_t depth;
        uint8_t reserved8;
        uint16_t flags;                 // bit0 = leaf
        uint16_t reserved16;
        uint32_t reserved32;
    };

    // ClusterGroupRecord（§3.4，48 字节）
    struct FileClusterGroupRecord
    {
        uint32_t depth;
        uint32_t member_offset;
        uint32_t member_count;
        uint32_t flags;                 // bit0 = terminal（error == FLT_MAX）
        float center[3];
        float radius;
        float error;
        uint32_t cluster_first;
        uint32_t cluster_limit;
        uint32_t reserved32;
    };
#pragma pack(pop)

    static_assert(sizeof(FileMeshletBounds) == 48, "FileMeshletBounds must be 48 bytes");
    static_assert(sizeof(FileClusterHeader) == 64, "ClusterHeader must be 64 bytes");
    static_assert(sizeof(FileClusterRecord) == 32, "ClusterRecord must be 32 bytes");
    static_assert(sizeof(FileClusterGroupRecord) == 48, "ClusterGroupRecord must be 48 bytes");

    constexpr uint32_t kClusterHeaderBytes = 64u;
    constexpr uint32_t kClusterRecordBytes = 32u;
    constexpr uint32_t kClusterGroupRecordBytes = 48u;
    constexpr uint32_t kClusterBoundsRecordBytes = 48u;
    constexpr uint32_t kClusterSectionBytesLimit = 0x7FFFFFFFu;

    inline bool IsFiniteF(const float v) { return std::isfinite(v) != 0; }

    void ConvertMeshletBounds(const FileMeshletBounds &src, ssbo::MeshletBoundsRow &dst)
    {
        dst.center_radius = math::Vector4f(src.center[0], src.center[1], src.center[2], src.radius);
        dst.cone_apex[0] = src.cone_apex[0];
        dst.cone_apex[1] = src.cone_apex[1];
        dst.cone_apex[2] = src.cone_apex[2];
        dst.cone_axis_cutoff_packed =
            uint32_t(static_cast<uint8_t>(src.cone_axis_s8[0]))
            | (uint32_t(static_cast<uint8_t>(src.cone_axis_s8[1])) << 8)
            | (uint32_t(static_cast<uint8_t>(src.cone_axis_s8[2])) << 16)
            | (uint32_t(static_cast<uint8_t>(src.cone_cutoff_s8)) << 24);
    }

    // 读取一个段并核对精确字节数（先核对长度再分配，避免恶意计数导致过度分配）。
    bool ReadRawSection(hgl::io::minipack::MiniPackReader *mpr,
                        const char *name,
                        const uint64_t expect_bytes,
                        ValueArray<uint8_t> &data,
                        const OSString &filename)
    {
        const int32_t index = mpr->FindFile(AnsiStringView(name));
        if (index < 0)
        {
            MLogError(LoadGeometry, OS_TEXT("Geometry v3 缺少数据段 ") + ToOSString(name)
                + OS_TEXT("：") + filename);
            return false;
        }

        const uint32_t bytes = mpr->GetFileLength(index);
        if (bytes > kClusterSectionBytesLimit || uint64_t(bytes) != expect_bytes)
        {
            MLogError(LoadGeometry, OS_TEXT("Geometry v3 数据段 ") + ToOSString(name)
                + OS_TEXT(" 尺寸与 ClusterHeader 不符：") + filename
                + OS_TEXT("（实际 ") + OSString::numberOf(bytes)
                + OS_TEXT("，期望 ") + OSString::numberOf(static_cast<unsigned int>(expect_bytes > 0xFFFFFFFFu ? 0xFFFFFFFFu : expect_bytes))
                + OS_TEXT("）"));
            return false;
        }

        data.Resize(int(bytes));
        if (bytes > 0 && mpr->ReadFile(index, data.GetData(), 0, bytes) != bytes)
        {
            MLogError(LoadGeometry, OS_TEXT("无法读取 Geometry v3 数据段 ") + ToOSString(name)
                + OS_TEXT("：") + filename);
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
        auto reject = [&](int rule, const char *what, const uint64_t index) -> bool
        {
            MLogError(LoadGeometry, OS_TEXT("Geometry v3 Cluster DAG 校验失败（contract §6.")
                + OSString::numberOf(static_cast<unsigned int>(rule)) + OS_TEXT("）：") + ToOSString(what)
                + OS_TEXT(" #") + OSString::numberOf(static_cast<unsigned int>(index))
                + OS_TEXT("：") + filename);
            out.Clear();
            return false;
        };

        // ── §3.2 ClusterHeader ──
        ValueArray<uint8_t> header_bytes;
        if (!ReadRawSection(mpr, "cluster_header", kClusterHeaderBytes, header_bytes, filename))
            return false;

        const FileClusterHeader header = *reinterpret_cast<const FileClusterHeader *>(header_bytes.GetData());
        if (header.magic != 0x444F4C43u)
            return reject(1, "cluster_header magic 不是 'CLOD'", header.magic);
        if (header.format_version != 1u)
            return reject(1, "cluster_header format_version 不受支持", header.format_version);
        if (header.cluster_record_size != kClusterRecordBytes
            || header.group_record_size != kClusterGroupRecordBytes
            || header.bounds_record_size != kClusterBoundsRecordBytes)
            return reject(1, "cluster 记录宽度不是 32/48/48", header.cluster_record_size);
        if (header.max_cluster_vertices != 64u || header.max_cluster_triangles != 124u)
            return reject(2, "max_cluster_vertices/triangles 与读取器不一致", header.max_cluster_vertices);
        if (header.reserved0[0] != 0u || header.reserved0[1] != 0u || header.reserved0[2] != 0u)
            return reject(1, "cluster_header reserved 非 0", 0);
        if (header.max_depth > 255u)
            return reject(11, "max_depth 超出 u8 记录范围", header.max_depth);

        const uint32_t cluster_count = header.cluster_count;
        const uint32_t group_count = header.group_count;
        const uint32_t member_total = header.member_total;
        const uint32_t leaf_count = header.leaf_count;
        const uint32_t vertex_total = header.cluster_vertex_total;
        const uint32_t triangle_total = header.cluster_triangle_total;

        // §6.16 空集合法：无 cluster 的几何根本不写 cluster 段，走到这里就必须非空。
        if (cluster_count == 0u || group_count == 0u || leaf_count == 0u
            || vertex_total == 0u || triangle_total == 0u)
            return reject(16, "cluster 段计数为 0", cluster_count);
        if (leaf_count > cluster_count)
            return reject(9, "leaf_count 大于 cluster_count", leaf_count);
        // §6.6 每个 cluster 恰好属于一个 group ⇒ member 表长度就是 cluster 数
        if (member_total != cluster_count)
            return reject(6, "member_total 与 cluster_count 不符", member_total);
        // 每个 cluster 至少 1 顶点 1 三角形，否则计数是伪造的
        if (vertex_total < cluster_count || triangle_total < cluster_count)
            return reject(2, "cluster 池总量小于 cluster 数", vertex_total);
        // §3.2：flags 只有 bit0（有 BVH 段），其余保留位必须为 0。
        // 先拒绝未定义位，避免未来语义与「bit0 对得上」的旧判据相互掩盖。
        if ((header.flags & ~uint16_t(1u)) != 0u)
            return reject(1, "cluster_header flags 含未定义位", header.flags);

        // §6.1 BVH 段（阶段 D 之前不写）必须与 flags 一致且为空
        const bool header_bvh = (header.flags & 1u) != 0u;
        if (header_bvh != (header.bvh_node_count > 0u || header.bvh_root_count > 0u))
            return reject(1, "cluster_header flags 与 bvh_*_count 不一致", header.flags);
        if (header.bvh_node_count != 0u || header.bvh_root_count != 0u)
            return reject(1, "本读取器尚不支持含 BVH 段的 Cluster DAG", header.bvh_node_count);

        // ── §3.1 段清单与长度（先核对长度，再分配）──
        ValueArray<uint8_t> record_bytes, vertex_bytes, triangle_bytes, bounds_bytes;
        ValueArray<uint8_t> group_bytes, member_bytes, leaf_bytes;
        if (!ReadRawSection(mpr, "cluster_meshlets", uint64_t(cluster_count) * kClusterRecordBytes,
                            record_bytes, filename))
            return false;
        if (!ReadRawSection(mpr, "cluster_vertices", uint64_t(vertex_total) * sizeof(uint32_t),
                            vertex_bytes, filename))
            return false;
        if (!ReadRawSection(mpr, "cluster_triangles", uint64_t(triangle_total) * 3u,
                            triangle_bytes, filename))
            return false;
        if (!ReadRawSection(mpr, "cluster_bounds", uint64_t(cluster_count) * kClusterBoundsRecordBytes,
                            bounds_bytes, filename))
            return false;
        if (!ReadRawSection(mpr, "cluster_groups", uint64_t(group_count) * kClusterGroupRecordBytes,
                            group_bytes, filename))
            return false;
        if (!ReadRawSection(mpr, "cluster_members", uint64_t(member_total) * sizeof(uint32_t),
                            member_bytes, filename))
            return false;
        if (!ReadRawSection(mpr, "cluster_leaf_ids", uint64_t(leaf_count) * sizeof(uint32_t),
                            leaf_bytes, filename))
            return false;

        const auto *records = reinterpret_cast<const FileClusterRecord *>(record_bytes.GetData());
        const auto *grecords = reinterpret_cast<const FileClusterGroupRecord *>(group_bytes.GetData());
        const auto *fbounds = reinterpret_cast<const FileMeshletBounds *>(bounds_bytes.GetData());
        const auto *vmap = reinterpret_cast<const uint32_t *>(vertex_bytes.GetData());
        const auto *member_ids = reinterpret_cast<const uint32_t *>(member_bytes.GetData());
        const auto *leaf_ids = reinterpret_cast<const uint32_t *>(leaf_bytes.GetData());
        const uint8_t *tri_data = triangle_bytes.GetData();

        // ── §6.1/6.2/6.4/6.7/6.8 逐 cluster 内联字段 ──
        uint64_t vertex_sum = 0;
        uint64_t triangle_sum = 0;
        uint32_t leaf_seen = 0;
        for (uint32_t i = 0; i < cluster_count; ++i)
        {
            const FileClusterRecord &c = records[i];
            if (c.vertex_count == 0u || c.vertex_count > 64u)
                return reject(2, "cluster vertex_count 越界", i);
            if (c.triangle_count == 0u || c.triangle_count > 124u)
                return reject(2, "cluster triangle_count 越界", i);
            if (c.reserved8 != 0u || c.reserved16 != 0u || c.reserved32 != 0u)
                return reject(1, "cluster reserved 字段非 0", i);
            if ((uint32_t(c.flags) & ~uint32_t(ssbo::kClusterFlagLeaf)) != 0u)
                return reject(1, "cluster flags 含未定义位", i);
            if (c.owner_group >= group_count)
                return reject(7, "cluster owner_group 越界", i);
            if (c.bounds_index >= cluster_count)
                return reject(4, "cluster bounds_index 越界", i);
            if (uint64_t(c.vertex_offset) + c.vertex_count > vertex_total)
                return reject(2, "cluster_vertices 区间越界", i);
            if ((uint64_t(c.triangle_offset) + c.triangle_count) * 3u > uint64_t(triangle_total) * 3u)
                return reject(2, "cluster_triangles 区间越界", i);
            if (uint32_t(c.depth) > header.max_depth)
                return reject(11, "cluster depth 超过 max_depth", i);
            // §6.8 refined_group 只允许 -1（叶）或合法组 id；-2 之类的负值不得当作叶
            if (c.refined_group < -1)
                return reject(8, "refined_group 只允许 -1（叶）或合法组 id", i);
            // §6.7 leaf 标志与 refined_group 一致
            const bool leaf = (c.refined_group == -1);
            if (leaf != ((uint32_t(c.flags) & ssbo::kClusterFlagLeaf) != 0u))
                return reject(7, "cluster leaf 标志与 refined_group 不一致", i);
            if (uint32_t(c.depth) != grecords[c.owner_group].depth)
                return reject(7, "cluster depth 与 owner group 不一致", i);
            if (leaf)
            {
                // §6.8 叶 cluster 当且仅当它是 depth 0 的初始 cluster
                if (c.depth != 0u)
                    return reject(8, "叶 cluster 不在 depth 0", i);
                ++leaf_seen;
            }
            else
            {
                const uint32_t r = uint32_t(c.refined_group);
                if (r >= group_count)
                    return reject(8, "cluster refined_group 越界", i);
                if (r == c.owner_group)
                    return reject(8, "cluster refined_group 等于 owner_group", i);
                // 生产者组深度恰为 owner 深度 - 1：由此自动保证无环与深度单调
                if (grecords[r].depth + 1u != uint32_t(c.depth))
                    return reject(8, "refined_group 深度不是 owner 深度 - 1", i);
            }

            vertex_sum += c.vertex_count;
            triangle_sum += c.triangle_count;
        }

        // §6.2 池必须被 cluster **严格**拼满：既不能重叠，也不能有空洞。
        // 只比较总和会放过「区间重叠 + 末尾补数」的畸形布局（R4），故用覆盖位图逐元素核对。
        {
            hgl::ValueArray<uint8_t> covered;
            covered.Resize(int(vertex_total));
            for (uint32_t v = 0; v < vertex_total; ++v)
                covered[int(v)] = 0;
            for (uint32_t i = 0; i < cluster_count; ++i)
            {
                const FileClusterRecord &c = records[i];
                for (uint32_t k = 0; k < c.vertex_count; ++k)
                {
                    uint8_t &slot = covered[int(c.vertex_offset + k)];
                    if (slot != 0)
                        return reject(2, "cluster_vertices 区间重叠", i);
                    slot = 1;
                }
            }
            for (uint32_t v = 0; v < vertex_total; ++v)
                if (covered[int(v)] == 0)
                    return reject(2, "cluster_vertices 存在未被覆盖的元素", v);
        }
        {
            hgl::ValueArray<uint8_t> covered;
            covered.Resize(int(triangle_total));
            for (uint32_t t = 0; t < triangle_total; ++t)
                covered[int(t)] = 0;
            for (uint32_t i = 0; i < cluster_count; ++i)
            {
                const FileClusterRecord &c = records[i];
                for (uint32_t k = 0; k < c.triangle_count; ++k)
                {
                    uint8_t &slot = covered[int(c.triangle_offset + k)];
                    if (slot != 0)
                        return reject(2, "cluster_triangles 区间重叠", i);
                    slot = 1;
                }
            }
            for (uint32_t t = 0; t < triangle_total; ++t)
                if (covered[int(t)] == 0)
                    return reject(2, "cluster_triangles 存在未被覆盖的元素", t);
        }
        // §6.4/§6.14 全部 cluster 的可见性 bounds 必须有限且半径非负（在派生容差之前先验输入）
        for (uint32_t i = 0; i < cluster_count; ++i)
        {
            const FileMeshletBounds &b = fbounds[i];
            if (!IsFiniteF(b.center[0]) || !IsFiniteF(b.center[1]) || !IsFiniteF(b.center[2])
                || !IsFiniteF(b.radius) || b.radius < 0.0f)
                return reject(4, "cluster bounds 非有限或半径为负", i);
        }
        // §6.9 叶计数与 header.leaf_count 一致
        if (leaf_seen != leaf_count)
            return reject(9, "refined_group==-1 的 cluster 数与 leaf_count 不符", leaf_seen);

        // ── §6.3/6.4 池内容合法性（全部 cluster，含各 LOD 层）──
        for (uint32_t v = 0; v < vertex_total; ++v)
        {
            if (vmap[v] >= geometry_vertex_count)
                return reject(3, "cluster_vertices 索引超出 Geometry 顶点数", v);
        }
        for (uint32_t i = 0; i < cluster_count; ++i)
        {
            const FileClusterRecord &c = records[i];
            const uint32_t base = c.triangle_offset * 3u;
            for (uint32_t t = 0; t < c.triangle_count; ++t)
            {
                for (int k = 0; k < 3; ++k)
                {
                    if (tri_data[int(base + t * 3u + uint32_t(k))] >= c.vertex_count)
                        return reject(4, "cluster_triangles 局部索引越界", i);
                }
            }
        }

        // ── cluster bounds：§6.14 有限性 + §6.13 的自动容差需要整体 extent ──
        float lo[3] = { FLT_MAX, FLT_MAX, FLT_MAX };
        float hi[3] = { -FLT_MAX, -FLT_MAX, -FLT_MAX };
        for (uint32_t i = 0; i < cluster_count; ++i)
        {
            const FileMeshletBounds &b = fbounds[i];
            for (int k = 0; k < 3; ++k)
            {
                if (!IsFiniteF(b.center[k]))
                    return reject(14, "cluster bounds center 非有限", i);
                lo[k] = (std::min)(lo[k], b.center[k] - b.radius);
                hi[k] = (std::max)(hi[k], b.center[k] + b.radius);
            }
            if (!IsFiniteF(b.radius) || b.radius < 0.0f)
                return reject(14, "cluster bounds radius 非法", i);
        }
        double extent2 = 0.0;
        for (int k = 0; k < 3; ++k)
            extent2 += double(hi[k] - lo[k]) * double(hi[k] - lo[k]);
        const float eps = 1e-4f * (static_cast<float>(std::sqrt(extent2)) + 1.0f);

        // ── §6.6/6.11/6.14/6.21 逐 group + 成员划分 ──
        ValueArray<uint32_t> member_owner;
        member_owner.Resize(int(cluster_count));
        for (uint32_t i = 0; i < cluster_count; ++i)
            member_owner[int(i)] = 0xFFFFFFFFu;

        ValueArray<uint8_t> has_child;
        has_child.Resize(int(group_count));
        for (uint32_t g = 0; g < group_count; ++g)
            has_child[int(g)] = 0u;

        uint64_t member_sum = 0;
        uint64_t span_sum = 0;
        uint32_t deepest = 0;
        uint32_t terminal_groups = 0;
        for (uint32_t g = 0; g < group_count; ++g)
        {
            const FileClusterGroupRecord &gr = grecords[g];
            if (gr.depth > 255u || uint32_t(gr.depth) > header.max_depth)
                return reject(11, "group depth 越界", g);
            if (gr.member_count == 0u)
                return reject(11, "group member_count 为 0", g);
            if (gr.cluster_limit == 0u
                || uint64_t(gr.cluster_first) + gr.cluster_limit > cluster_count)
                return reject(6, "group cluster 区间越界或为空", g);
            if (uint64_t(gr.member_offset) + gr.member_count > member_total)
                return reject(6, "group member 区间越界", g);
            if ((gr.flags & ~uint32_t(ssbo::kClusterGroupFlagTerminal)) != 0u)
                return reject(1, "group flags 含未定义位", g);
            if (gr.reserved32 != 0u)
                return reject(1, "group reserved32 非 0", g);
            for (int k = 0; k < 3; ++k)
            {
                if (!IsFiniteF(gr.center[k]))
                    return reject(14, "group center 非有限", g);
            }
            if (!IsFiniteF(gr.radius) || gr.radius < 0.0f)
                return reject(14, "group radius 非法", g);

            const bool terminal = (gr.flags & ssbo::kClusterGroupFlagTerminal) != 0u;
            // §6.14 terminal ⟺ error == FLT_MAX，且原样保留（不得清洗）
            if (terminal)
            {
                if (gr.error != FLT_MAX)
                    return reject(14, "terminal group error 非 FLT_MAX", g);
                ++terminal_groups;
            }
            else
            {
                if (!IsFiniteF(gr.error) || gr.error < 0.0f)
                    return reject(16, "非 terminal group error 为 Inf/NaN/负值", g);
            }

            member_sum += gr.member_count;
            span_sum += gr.cluster_limit;
            if (uint32_t(gr.depth) > deepest)
                deepest = uint32_t(gr.depth);

            for (uint32_t k = 0; k < gr.member_count; ++k)
            {
                const uint32_t cid = member_ids[gr.member_offset + k];
                if (cid >= cluster_count)
                    return reject(6, "cluster_members 下标越界", cid);
                if (member_owner[int(cid)] != 0xFFFFFFFFu)
                    return reject(6, "cluster 出现在多个 group 中", cid);
                member_owner[int(cid)] = g;
                if (records[cid].owner_group != g)
                    return reject(7, "cluster owner_group 与 cluster_members 不一致", cid);
            }
        }
        if (member_sum != member_total)
            return reject(6, "cluster_members 未被 group 恰好覆盖", member_sum);
        if (span_sum != cluster_count)
            return reject(6, "group cluster 区间总数与 cluster 数不符", span_sum);
        // §6.6/§6.6a 严格划分：成员表与 group 的 cluster 区间都必须既无重叠也无空洞
        {
            hgl::ValueArray<uint8_t> covered;
            covered.Resize(int(member_total));
            for (uint32_t m = 0; m < member_total; ++m)
                covered[int(m)] = 0;
            for (uint32_t g = 0; g < group_count; ++g)
            {
                const FileClusterGroupRecord &gr = grecords[g];
                for (uint32_t k = 0; k < gr.member_count; ++k)
                {
                    uint8_t &slot = covered[int(gr.member_offset + k)];
                    if (slot != 0)
                        return reject(6, "cluster_members 区间重叠", g);
                    slot = 1;
                }
            }
            for (uint32_t m = 0; m < member_total; ++m)
                if (covered[int(m)] == 0)
                    return reject(6, "cluster_members 存在未被覆盖的元素", m);
        }
        {
            hgl::ValueArray<uint8_t> covered;
            covered.Resize(int(cluster_count));
            for (uint32_t c = 0; c < cluster_count; ++c)
                covered[int(c)] = 0;
            for (uint32_t g = 0; g < group_count; ++g)
            {
                const FileClusterGroupRecord &gr = grecords[g];
                if (gr.cluster_limit == 0u)
                    return reject(6, "group cluster_limit 为 0", g);
                for (uint32_t k = 0; k < gr.cluster_limit; ++k)
                {
                    uint8_t &slot = covered[int(gr.cluster_first + k)];
                    if (slot != 0)
                        return reject(6, "group cluster 区间重叠", g);
                    slot = 1;
                }
            }
            for (uint32_t c = 0; c < cluster_count; ++c)
                if (covered[int(c)] == 0)
                    return reject(6, "group cluster 区间存在空洞", c);
        }
        for (uint32_t i = 0; i < cluster_count; ++i)
        {
            if (member_owner[int(i)] == 0xFFFFFFFFu)
                return reject(6, "cluster 不属于任何 group", i);
        }
        if (deepest != header.max_depth)
            return reject(11, "没有任何 group 达到 max_depth", deepest);
        if (terminal_groups == 0u)
            return reject(21, "没有任何 terminal group", 0);

        // ── §6.10/6.21 terminal ⟺ 无下游；§6.12 误差链单调；§6.13 保守包含 ──
        for (uint32_t i = 0; i < cluster_count; ++i)
        {
            const FileClusterRecord &c = records[i];
            if (c.refined_group >= 0)
                has_child[int(uint32_t(c.refined_group))] = 1u;
        }
        for (uint32_t g = 0; g < group_count; ++g)
        {
            const bool terminal = (grecords[g].flags & ssbo::kClusterGroupFlagTerminal) != 0u;
            if (terminal == (has_child[int(g)] != 0u))
                return reject(10, "terminal 标志与 DAG 引用关系不一致", g);
        }

        for (uint32_t i = 0; i < cluster_count; ++i)
        {
            const FileClusterRecord &c = records[i];
            if (c.refined_group < 0)
                continue;   // 叶：生产者是自己所在的 depth-0 组之下，无链可比

            const FileClusterGroupRecord &owner = grecords[c.owner_group];
            const FileClusterGroupRecord &producer = grecords[uint32_t(c.refined_group)];
            // §6.12 向粗方向跃变误差单调不减（owner 为 terminal 时左端 FLT_MAX，自然成立）
            if (owner.error < producer.error)
                return reject(12, "误差链非单调（owner < refined）", i);
            // §6.13 存储 bounds 已含自身累计误差；判定放宽 2 * producer.error + eps
            const FileMeshletBounds &b = fbounds[c.bounds_index];
            const double dx = double(producer.center[0]) - b.center[0];
            const double dy = double(producer.center[1]) - b.center[1];
            const double dz = double(producer.center[2]) - b.center[2];
            const double dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            const double slack = double(producer.radius) + 2.0 * double(producer.error)
                + double(eps) - (dist + double(b.radius));
            if (slack < 0.0)
                return reject(13, "cluster bounds 未被生产组误差球覆盖", i);
        }

        // ── §6.9 leaf_ids 与叶集合完全一致（升序、无重复）+ §6.20 计数级覆盖 ──
        uint64_t leaf_triangles = 0;
        uint32_t prev_leaf = 0;
        for (uint32_t k = 0; k < leaf_count; ++k)
        {
            const uint32_t cid = leaf_ids[k];
            if (cid >= cluster_count)
                return reject(9, "cluster_leaf_ids 下标越界", cid);
            if (k > 0 && cid <= prev_leaf)
                return reject(9, "cluster_leaf_ids 非严格升序", k);
            prev_leaf = cid;
            if (records[cid].refined_group >= 0)
                return reject(9, "cluster_leaf_ids 引用了非叶 cluster", cid);
            leaf_triangles += records[cid].triangle_count;
        }
        if (geometry_triangle_count > 0u && leaf_triangles != uint64_t(geometry_triangle_count))
            return reject(20, "叶集三角形总数与 Geometry 索引数不符", leaf_triangles);

        // ── 发布：descriptors/bounds = 叶子集；vertices/triangles = 全量池；DAG 全量入 clusters ──
        out.descriptors.Resize(int(leaf_count));
        out.bounds.Resize(int(leaf_count));
        out.vertices.Resize(int(vertex_total));
        out.triangles.Resize(int(triangle_total));
        out.clusters.metas.Resize(int(cluster_count));
        out.clusters.bounds.Resize(int(cluster_count));
        out.clusters.descriptors.Resize(int(cluster_count));
        out.clusters.groups.Resize(int(group_count));
        out.clusters.members.Resize(int(member_total));
        out.clusters.leaf_ids.Resize(int(leaf_count));
        out.clusters.max_depth = header.max_depth;

        for (uint32_t i = 0; i < cluster_count; ++i)
        {
            const FileClusterRecord &c = records[i];
            ssbo::ClusterMetaRow &meta = out.clusters.metas[int(i)];
            meta.owner_group = c.owner_group;
            meta.refined_group = (c.refined_group < 0) ? ssbo::kClusterGroupNone
                : uint32_t(c.refined_group);
            meta.reserved = 0u;
            ssbo::SetClusterDepthFlags(meta, uint32_t(c.depth), uint32_t(c.flags));
            ConvertMeshletBounds(fbounds[i], out.clusters.bounds[int(i)]);

            // R3：全量可绘制描述符（与 metas/bounds 同序）。阶段 B 不发布它，
            // 但必须保留到阶段 C 能一次上传整张表；发布集合仍是叶子子集。
            ssbo::MeshletDescriptorRow &all = out.clusters.descriptors[int(i)];
            all.vertex_offset = c.vertex_offset;
            all.triangle_offset = c.triangle_offset;
            all.packed_counts =
                uint32_t(c.vertex_count) | (uint32_t(c.triangle_count) << 8);
            all.bounds_index = i;
        }

        for (uint32_t g = 0; g < group_count; ++g)
        {
            const FileClusterGroupRecord &gr = grecords[g];
            ssbo::ClusterGroupRow &row = out.clusters.groups[int(g)];
            row.center_radius = math::Vector4f(gr.center[0], gr.center[1], gr.center[2], gr.radius);
            row.error_ext = math::Vector4f(gr.error, 0.0f, 0.0f, 0.0f);
            row.depth = int32_t(gr.depth);
            row.member_first = gr.member_offset;
            row.member_count = gr.member_count;
            row.flags = gr.flags;
        }

        for (uint32_t k = 0; k < member_total; ++k)
            out.clusters.members[int(k)].cluster_index = member_ids[k];
        for (uint32_t k = 0; k < leaf_count; ++k)
            out.clusters.leaf_ids[int(k)].cluster_index = leaf_ids[k];

        for (uint32_t k = 0; k < leaf_count; ++k)
        {
            const uint32_t cid = leaf_ids[k];
            const FileClusterRecord &c = records[cid];
            ssbo::MeshletDescriptorRow &descriptor = out.descriptors[int(k)];
            descriptor.vertex_offset = c.vertex_offset;
            descriptor.triangle_offset = c.triangle_offset;
            descriptor.bounds_index = k;   // 与 out.bounds 平行
            descriptor.packed_counts =
                uint32_t(c.vertex_count) | (uint32_t(c.triangle_count) << 8);
            ConvertMeshletBounds(fbounds[c.bounds_index], out.bounds[int(k)]);

            // R3 自检：发布行必须能精确映射回全量资产表的同一 cluster，
            // 不允许把「发布行号」当成稳定 cluster ID。
            const ssbo::MeshletDescriptorRow &all = out.clusters.descriptors[int(cid)];
            if (all.vertex_offset != descriptor.vertex_offset
                || all.triangle_offset != descriptor.triangle_offset
                || all.packed_counts != descriptor.packed_counts)
                return reject(21, "叶发布行与全量描述符不一致", k);
        }

        for (uint32_t v = 0; v < vertex_total; ++v)
            out.vertices[int(v)].vertex_index = vmap[v];
        for (uint32_t t = 0; t < triangle_total; ++t)
        {
            const uint32_t byte_index = t * 3u;
            out.triangles[int(t)].packed_indices =
                uint32_t(tri_data[int(byte_index)])
                | (uint32_t(tri_data[int(byte_index + 1u)]) << 8)
                | (uint32_t(tri_data[int(byte_index + 2u)]) << 16);
        }

        if (!out.IsValid() || !out.clusters.IsValid())
        {
            out.Clear();
            return false;
        }

        MLogInfo(LoadGeometry, OS_TEXT("已载入 Cluster DAG：") + filename
            + OS_TEXT("（cluster ") + OSString::numberOf(cluster_count)
            + OS_TEXT(", group ") + OSString::numberOf(group_count)
            + OS_TEXT(", 叶 ") + OSString::numberOf(leaf_count)
            + OS_TEXT(", 深度 ") + OSString::numberOf(header.max_depth) + OS_TEXT("）"));
        return true;
    }

    // R7：当前格式只有一个版本，cluster 段由 header.flags 声明。
    // 声明有 → 必须八段齐全（ReadClusterData 内的 ReadRawSection 会逐段拒绝缺失）；
    // 声明无 → 不得出现任何 cluster_* 段；旧 meshlet* 段不再识别（v1 已被拒绝）。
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

        if (mpr->FindFile(AnsiStringView("cluster_header")) >= 0)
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

static Geometry *LoadGeometryFromReader(vk::VulkanDevice *device,const GeometryVertexFormat &geometry_vertex_format,hgl::io::minipack::MiniPackReader *mpr,const OSString &debug_name)
{
    // 1) Read GeometryHeader
    GeometryHeader header{};
    if(!ReadGeometryHeader(mpr, header, debug_name))
        return nullptr;

    MeshletGeometryData meshlet_data;
    if (header.primitiveType == static_cast<uint8_t>(graph::PrimitiveType::Triangles)
        && !ReadMeshletData(mpr, debug_name, header.flags, header.vertexCount,
                            header.indexCount / 3u, meshlet_data))
        return nullptr;

    // R4 后续（contract §6.15）：cluster 段读完后立刻与 `indices` 段做内容级对拍，
    // 拒绝发生在任何资源发布之前（此时只读到了内存态表）。
    if (meshlet_data.IsValid() && header.indexCount > 0u
        && !VerifyLeafContent(mpr, header, meshlet_data, debug_name))
        return nullptr;

    // 2) Read BoundingVolumes
    math::BoundingVolumes bounding_volumes;

    if(!ReadBoundingVolumes(mpr, bounding_volumes, debug_name))
        return nullptr;

    // 3) Create GeometryData and VABs
    GeometryData *geo_data=CreateGeometryData(device,geometry_vertex_format,header.vertexCount);

    if(!geo_data)
    {
        MLogError(LoadGeometry,OS_TEXT("Cannot create GeometryData for source ") + debug_name);
        return(nullptr);
    }

    if(!geo_data->CreateAllVAB())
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
    if (meshlet_data.IsValid() && !geometry->SetMeshletData(meshlet_data))
    {
        MLogError(LoadGeometry, OS_TEXT("无法绑定 Meshlet 数据到几何体：") + debug_name);
        GeometryFactoryInternal::Destroy(geometry);
        return nullptr;
    }

    return geometry;
}

Geometry *LoadGeometry(vk::VulkanDevice *device,const GeometryVertexFormat &geometry_vertex_format,const OSString &filename)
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

Geometry *LoadGeometryFromStream(vk::VulkanDevice *device,const GeometryVertexFormat &geometry_vertex_format,hgl::io::InputStream *stream,const OSString &debug_name)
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

Geometry *LoadGeometryFromMiniPackBytes(vk::VulkanDevice *device,const GeometryVertexFormat &geometry_vertex_format,const void *bytes,const uint32 size,const OSString &debug_name)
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
            vk::DeviceBuffer                     *staging      = nullptr;   // 移交所有权；finalize 时 Unmap+delete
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
                vk::BufferLifecycleAccess::Destroy(job->staging);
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
                MLogError(LoadGeometry, OS_TEXT("staged geometry task not recognized: %llu"),
                          static_cast<unsigned long long>(task->task_id));
                return;
            }

            // 状态去重：重复回调幂等忽略，禁止重复扣减（防止过早 finalize 导致 UAF）
            if (found->settled)
            {
                MLogError(LoadGeometry, OS_TEXT("staged geometry task already settled: %llu"),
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

                const size_t stride = vk::GetStrideByFormat(geometry_attribute->format);
                if (stride == 0 || src_attr->entry_size != static_cast<uint32>(header.vertexCount * stride))
                    return false;
            }

            return true;
        }
    }//anonymous namespace

    void LoadGeometryFromStagingAsync(vk::VulkanDevice *device,
                                      const GeometryVertexFormat &geometry_vertex_format,
                                      GpuUploadQueue *queue,
                                      vk::DeviceBuffer *staging,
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
                vk::BufferLifecycleAccess::Destroy(staging);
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

        // 解析失败/需要格式转换/无队列/含 Meshlet 或 Cluster DAG 段 ⇒ 同步回退（经典路径，含转换逻辑），随后释放 staging
        bool classic_fallback = true;

        MiniPackMemory *mpm = nullptr;
        GeometryHeader header{};
        math::BoundingVolumes bounding_volumes;
        ValueArray<FileAttribute> file_attributes;

        if (queue)
        {
            mpm = GetMiniPackMemoryFromBytes(debug_name, bytes, size);

            MemoryAsReader reader(mpm);
            MiniPackReader *mpr = mpm ? &reader : nullptr;

            if (mpm
             && !(mpm->FindFile(AnsiStringView("meshlets")) >= 0
               || mpm->FindFile(AnsiStringView("meshlet_vertices")) >= 0
               || mpm->FindFile(AnsiStringView("meshlet_triangles")) >= 0
               || mpm->FindFile(AnsiStringView("cluster_header")) >= 0)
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
                vk::BufferLifecycleAccess::Destroy(staging);
            }

            on_complete(geometry, geometry != nullptr, user_data);
            return;
        }

        // ── DMA 路径：纯 device-local 几何 + 每 VAB/IBO 一个 BufferToBuffer 任务 ──
        GeometryData *geo_data = CreateGeometryData(device, geometry_vertex_format, header.vertexCount,
                                                    vk::BufferAllocPolicy::GPUDeviceLocal);
        if (!geo_data)
        {
            MLogError(LoadGeometry, OS_TEXT("Cannot create device-local GeometryData for ") + debug_name);
            delete mpm;
            fail_sync(true);
            return;
        }

        if (!geo_data->CreateAllVAB())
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

            vk::VAB *vab = geo_data->GetVAB((int)vab_index);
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
            vk::IndexBuffer *ibo = (indices_index >= 0)
                ? geo_data->InitIBO((int)header.indexCount, vk::IndexType::U32, "GeometryAsync:IBO")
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
