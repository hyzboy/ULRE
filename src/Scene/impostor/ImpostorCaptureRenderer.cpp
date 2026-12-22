#include<hgl/scene/impostor/ImpostorCapture.h>
#include<hgl/scene/impostor/ImpostorViews.h>

#include<hgl/scene/vulkan/GraphicsContext.h>
#include<hgl/scene/module/RenderTargetManager.h>
#include<hgl/scene/module/TextureManager.h>
#include<hgl/scene/module/GlobalSSBOBufferRegistry.h>
#include<hgl/scene/vulkan/assets/GeometryAssetRegistry.h>
#include<hgl/scene/assets/AssetSourceMount.h>
#include<hgl/scene/mesh/LoadStaticMesh.h>
#include<hgl/scene/mesh/StaticMesh.h>
#include<hgl/scene/ssbo/MaterialDataRows.h>
#include<hgl/scene/render/RenderTargetDesc.h>
#include<hgl/scene/geo/VKGeometry.h>
#include<hgl/render/vulkan/Device.h>
#include<hgl/render/vulkan/VKRenderTarget.h>
#include<hgl/render/vulkan/VKTexture.h>
#include<hgl/render/vulkan/VKTextureCreateInfo.h>
#include<hgl/render/vulkan/VKTextureReadback.h>
#include<hgl/render/vulkan/CommandBuffer.h>
#include<hgl/render/vulkan/PipelineStateVk.h>
#include<hgl/render/vulkan/Queue.h>
#include<hgl/render/vulkan/buffer/Buffer.h>
#include<hgl/render/vulkan/buffer/VertexAttribBuffer.h>
#include<hgl/render/vulkan/buffer/GPUBuffer.h>
#include<hgl/render/vulkan/buffer/detail/BufferLifecycleAccess.h>
#include<hgl/render/vulkan/Format.h>
#include<hgl/mtl/MaterialRecipe.h>
#include<hgl/mtl/PipelineConfig.h>
#include<hgl/ShaderCompilerAPI.h>
#include<hgl/mtl/ShaderCompilerProfileAPI.h>
#include<hgl/log/Log.h>
#include<hgl/utf.h>
#include<hgl/filesystem/FileSystem.h>
#include<hgl/filesystem/Path.h>
#include<hgl/type/Smart.h>
#include<hgl/type/RectScope.h>
#include<hgl/type/MemoryUtil.h>
#include<hgl/math/NumericValidity.h>
#include<glm/glm.hpp>
#include<vulkan/vulkan.h>

DEFINE_LOGGER_MODULE(Impostor)
USE_MODULE_LOGGER(Impostor)

namespace hgl::scene::impostor
{
    namespace
    {
        struct alignas(16) FrameUniforms
        {
            glm::vec4 center;
            glm::vec4 right_half;
            glm::vec4 up_min;
            glm::vec4 dir_max;
            glm::vec4 light_dir;
            glm::vec4 light_color;
            glm::vec4 ambient;
        };

        struct alignas(16) MaterialUniforms
        {
            glm::vec4 base_color_factor;
            glm::vec4 pbr;
            glm::vec4 emissive;
            glm::vec4 flags;
            glm::vec4 extra;
            glm::vec4 extra2;
        };

        struct PushConstants
        {
            float m[16];
            uint32_t first_index = 0u;
            uint32_t vertex_offset = 0u;
            uint32_t index_stride = 4u;
            uint32_t reserved = 0u;
        };

        struct GpuConvertPush
        {
            uint32_t width = 0u;
            uint32_t height = 0u;
            uint32_t color_count = 0u;
            uint32_t flags = 0u;
            uint32_t fmt0123[4] = {};
            uint32_t fmt45[4] = {};
        };

        VkFormat GetOutputVkFormat(const ImpostorOutputFormat format)
        {
            switch (format)
            {
            case ImpostorOutputFormat::RGB5A1: return PF_RGB5A1;
            case ImpostorOutputFormat::R8UN: return PF_R8UN;
            default: return PF_RGBA8UN;
            }
        }

        bool IsValidChannelOutputFormat(const ImpostorChannel channel, const ImpostorOutputFormat format, const uint32_t width)
        {
            if (format == ImpostorOutputFormat::RGBA8UN)
                return true;
            if (format == ImpostorOutputFormat::RGB5A1)
                return (width & 1u) == 0u;
            if (format == ImpostorOutputFormat::R8UN)
                return channel == ImpostorChannel::Depth && (width & 3u) == 0u;
            return false;
        }

        bool ValidateSpecChannelFormats(const ImpostorGenerateSpec &spec)
        {
            if (!IsValidChannelOutputFormat(ImpostorChannel::ShadedColor, spec.GetChannelFormat(ImpostorChannel::ShadedColor), spec.width))
                return false;
            if (spec.mode == ImpostorMaterialMode::PBRSurface)
            {
                const ImpostorChannel pbr[] = {
                    ImpostorChannel::BaseColor,
                    ImpostorChannel::Normal,
                    ImpostorChannel::Material,
                    ImpostorChannel::Emissive,
                };
                for (ImpostorChannel ch : pbr)
                    if (!IsValidChannelOutputFormat(ch, spec.GetChannelFormat(ch), spec.width))
                        return false;
            }
            if (spec.depth == ImpostorDepthEncoding::Unorm8)
            {
                if (!IsValidChannelOutputFormat(ImpostorChannel::Depth, spec.GetChannelFormat(ImpostorChannel::Depth), spec.width))
                    return false;
            }
            return true;
        }

        struct MaterialGpu
        {
            VkDescriptorSet set = VK_NULL_HANDLE;
            VkBuffer ubo = VK_NULL_HANDLE;
            VkDeviceMemory ubo_memory = VK_NULL_HANDLE;
            void *mapped = nullptr;
            uint32_t cull_index = 1u;
        };

        struct GeometryGpu
        {
            scene::Geometry *geometry = nullptr;
            VkDescriptorSet set = VK_NULL_HANDLE;
        };

        struct DrawItem
        {
            scene::Geometry *geometry = nullptr;
            int32_t material_index = 0;
            glm::mat4 world_matrix{ 1.0f };
        };

        bool CompileModule(const VkDevice dev, const VkShaderStageFlagBits stage, const char *src, VkShaderModule &out)
        {
            AnsiString diag;
            ::hgl::render::SPVData *spv = ::hgl::render::CompileShader(static_cast<uint32_t>(stage), src, &diag);
            if (!spv || !spv->result || !spv->spv_data || spv->spv_length == 0u)
            {
                FLogErrorF("[Impostor] GLSL compile failed: {}", diag.c_str());
                if (spv) ::hgl::render::FreeSPVData(spv);
                return false;
            }
            VkShaderModuleCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
            ci.codeSize = static_cast<size_t>(spv->spv_length);
            ci.pCode = spv->spv_data;
            const VkResult r = vkCreateShaderModule(dev, &ci, nullptr, &out);
            ::hgl::render::FreeSPVData(spv);
            if (r != VK_SUCCESS)
            {
                FLogErrorF("[Impostor] vkCreateShaderModule failed: {}", static_cast<int>(r));
                return false;
            }
            return true;
        }

        bool CreateHostBuffer(const VkDevice dev, const VkPhysicalDeviceMemoryProperties &mp, const VkDeviceSize size,
                              const VkBufferUsageFlags usage, VkBuffer &buf, VkDeviceMemory &mem, void **mapped)
        {
            VkBufferCreateInfo bci{};
            bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
            bci.size = size;
            bci.usage = usage;
            bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
            if (vkCreateBuffer(dev, &bci, nullptr, &buf) != VK_SUCCESS)
                return false;
            VkMemoryRequirements req{};
            vkGetBufferMemoryRequirements(dev, buf, &req);
            uint32_t type = UINT32_MAX;
            for (uint32_t i = 0; i < mp.memoryTypeCount; ++i)
            {
                const VkMemoryPropertyFlags need = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
                if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & need) == need)
                {
                    type = i;
                    break;
                }
            }
            if (type == UINT32_MAX)
                return false;
            VkMemoryAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            ai.allocationSize = req.size;
            ai.memoryTypeIndex = type;
            if (vkAllocateMemory(dev, &ai, nullptr, &mem) != VK_SUCCESS)
                return false;
            if (vkBindBufferMemory(dev, buf, mem, 0u) != VK_SUCCESS)
                return false;
            if (mapped && vkMapMemory(dev, mem, 0u, size, 0u, mapped) != VK_SUCCESS)
                return false;
            return true;
        }

        AnsiString OsToAnsi(const OSString &s)
        {
            const U8String u = ToU8String(s);
            return AnsiString(reinterpret_cast<const char *>(u.c_str()), static_cast<uint32_t>(u.Length()));
        }

        const char *kFixedColorVs = R"GLSL(
#version 450
layout(push_constant) uniform PC { mat4 localFromPrimitive; uvec4 draw; } pc;
layout(set=2,binding=0) readonly buffer PosData { float data[]; } pos_buf;
layout(set=2,binding=1) readonly buffer NormData { uint data[]; } norm_buf;
layout(set=2,binding=2) readonly buffer UvData { uint data[]; } uv_buf;
layout(set=2,binding=3) readonly buffer IdxData { uint data[]; } idx_buf;
layout(set=0,binding=0) uniform Frame {
    vec4 center;
    vec4 right_half;
    vec4 up_min;
    vec4 dir_max;
    vec4 light_dir;
    vec4 light_color;
    vec4 ambient;
} frame;
layout(location=0) out vec3 vLocalPos;
layout(location=1) out vec3 vLocalNormal;
layout(location=2) out vec2 vUV;
vec3 DecodeOct(uvec2 bytes)
{
    vec2 p = bytes * (2.0 / 255.0) - 1.0;
    vec3 n = vec3(p.x, p.y, 1.0 - abs(p.x) - abs(p.y));
    if (n.z < -0.02) n.xy = (1.0 - abs(n.yx)) * sign(n.xy);
    return normalize(n);
}
void main()
{
    const uint seq = uint(gl_VertexIndex);
    const uint idxByte = (pc.draw.x + seq) * pc.draw.z;
    const uint idxWord = idx_buf.data[idxByte >> 2u];
    uint rawIndex = idxWord >> ((idxByte & 3u) * 8u);
    rawIndex = pc.draw.z == 4u ? rawIndex : (pc.draw.z == 2u ? (rawIndex & 0xFFFFu) : (rawIndex & 0xFFu));
    const uint v = rawIndex + pc.draw.y;
    const vec3 inPos = vec3(pos_buf.data[v * 3u + 0u], pos_buf.data[v * 3u + 1u], pos_buf.data[v * 3u + 2u]);
    const uint nb = v * 2u;
    const uint nw = norm_buf.data[nb >> 2u];
    const uint ns = (nb & 3u) * 8u;
    const uvec2 inNormalOct = uvec2((nw >> ns) & 0xFFu, (nw >> (ns + 8u)) & 0xFFu);
    const vec2 inUV = unpackHalf2x16(uv_buf.data[v]);
    vLocalPos = (pc.localFromPrimitive * vec4(inPos, 1.0)).xyz;
    mat3 M = mat3(pc.localFromPrimitive);
    vLocalNormal = normalize(transpose(inverse(M)) * DecodeOct(inNormalOct));
    vUV = inUV;
    const float half_extent = frame.right_half.w;
    const float depth = dot(frame.center.xyz - vLocalPos, frame.dir_max.xyz);
    const float z = (depth - frame.up_min.w) / (frame.dir_max.w - frame.up_min.w);
    const vec3 rel = vLocalPos - frame.center.xyz;
    gl_Position = vec4(dot(rel, frame.right_half.xyz) / half_extent,
                      -dot(rel, frame.up_min.xyz) / half_extent, z, 1.0);
}
)GLSL";

        const char *kFixedColorFs = R"GLSL(
#version 450
layout(location=0) in vec3 vLocalPos;
layout(location=1) in vec3 vLocalNormal;
layout(location=2) in vec2 vUV;
layout(set=0,binding=0) uniform Frame {
    vec4 center;
    vec4 right_half;
    vec4 up_min;
    vec4 dir_max;
    vec4 light_dir;
    vec4 light_color;
    vec4 ambient;
} frame;
layout(set=1,binding=0) uniform Material {
    vec4 base_color_factor;
    vec4 pbr;
    vec4 emissive;
    vec4 flags;
    vec4 extra;
    vec4 extra2;
} mat;
layout(set=1,binding=1) uniform sampler2D baseTex;
layout(set=1,binding=2) uniform sampler2D normalTex;
layout(set=1,binding=3) uniform sampler2D ormTex;
layout(set=1,binding=4) uniform sampler2D emissiveTex;
layout(set=1,binding=5) uniform sampler2D opacityMaskTex;
layout(set=1,binding=6) uniform sampler2D roughnessTex;
layout(set=1,binding=7) uniform sampler2D metallicTex;
layout(set=1,binding=8) uniform sampler2D occlusionTex;
layout(location=0) out vec4 outColor;
void main()
{
    const vec4 baseSample = texture(baseTex, vUV);
    const vec3 base = baseSample.rgb * mat.base_color_factor.rgb;
    const float opacity = mat.extra.x > 0.5 ? texture(opacityMaskTex, vUV).r : 1.0;
    if (mat.flags.y > 0.5 && mat.base_color_factor.a * opacity < mat.flags.x)
        discard;
    vec3 N = normalize(vLocalNormal);
    if (mat.flags.z > 0.5)
    {
        const vec3 dp1 = dFdx(vLocalPos);
        const vec3 dp2 = -dFdy(vLocalPos);
        const vec2 duv1 = dFdx(vUV);
        const vec2 duv2 = -dFdy(vUV);
        const vec3 dp2perp = cross(dp2, N);
        const vec3 dp1perp = cross(N, dp1);
        const vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
        const vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
        const float max_len_sq = max(dot(T, T), dot(B, B));
        vec3 nm = texture(normalTex, vUV).rgb * 2.0 - 1.0;
        nm.y = -nm.y;
        if (max_len_sq > 1e-24)
        {
            const float invmax = inversesqrt(max_len_sq);
            vec3 tangentNormal;
            if (mat.extra.z > 0.5)
                tangentNormal = normalize(vec3(nm.xy * mat.pbr.z, sqrt(max(0.0, 1.0 - dot(nm.xy, nm.xy)))));
            else
                tangentNormal = normalize(vec3(nm.xy * mat.pbr.z, nm.z));
            N = normalize((T * invmax) * tangentNormal.x + (B * invmax) * tangentNormal.y + N * tangentNormal.z);
        }
    }
    float ao = 1.0;
    float roughness = clamp(mat.pbr.x, 0.04, 1.0);
    float metallic = clamp(mat.pbr.y, 0.0, 1.0);
    if (mat.flags.w > 0.5)
    {
        const vec3 orm = texture(ormTex, vUV).rgb;
        ao = clamp(orm.r, 0.0, 1.0);
        roughness = clamp(mat.pbr.x * orm.g, 0.04, 1.0);
        metallic = clamp(mat.pbr.y * orm.b, 0.0, 1.0);
    }
    else
    {
        if (mat.extra2.x > 0.5) roughness = clamp(roughness * texture(roughnessTex, vUV).r, 0.04, 1.0);
        if (mat.extra2.y > 0.5) metallic = clamp(metallic * texture(metallicTex, vUV).r, 0.0, 1.0);
        if (mat.extra2.z > 0.5) ao = clamp(texture(occlusionTex, vUV).r, 0.0, 1.0);
    }
    const vec3 L = normalize(frame.light_dir.xyz);
    const vec3 V = normalize(frame.dir_max.xyz);
    const float ndl = max(dot(N, L), 0.0);
    const float ndv = max(dot(N, V), 0.0);
    const vec3 H = normalize(L + V);
    const float ndh = max(dot(N, H), 0.0);
    const float vdh = max(dot(V, H), 0.0);
    const float alpha = roughness * roughness;
    const float a2 = alpha * alpha;
    const float denom = ndh * ndh * (a2 - 1.0) + 1.0;
    const float D = a2 / max(3.14159265 * denom * denom, 1e-6);
    const float k = alpha * 0.5;
    const float G = (ndl / max(ndl * (1.0 - k) + k, 1e-6)) * (ndv / max(ndv * (1.0 - k) + k, 1e-6));
    const vec3 F0 = mix(vec3(mat.pbr.w), base, metallic);
    const vec3 F = F0 + (1.0 - F0) * pow(1.0 - clamp(vdh, 0.0, 1.0), 5.0);
    const vec3 diffuse = base * (1.0 - metallic) / 3.14159265;
    const vec3 specular = (D * G / max(4.0 * ndl * ndv, 1e-4)) * F;
    const vec3 direct = (diffuse + specular) * frame.light_color.rgb * ndl;
    const vec3 ambient = base * (1.0 - metallic) * ao * frame.ambient.rgb;
    const vec3 emissive = mat.extra.y > 0.5 ? texture(emissiveTex, vUV).rgb : vec3(0.0);
    const vec3 color = ambient + direct + emissive;
    outColor = vec4(clamp(color, 0.0, 1.0), 1.0);
}
)GLSL";

        const char *kPbrSurfaceFs = R"GLSL(
#version 450
layout(location=0) in vec3 vLocalPos;
layout(location=1) in vec3 vLocalNormal;
layout(location=2) in vec2 vUV;
layout(set=0,binding=0) uniform Frame {
    vec4 center;
    vec4 right_half;
    vec4 up_min;
    vec4 dir_max;
    vec4 light_dir;
    vec4 light_color;
    vec4 ambient;
} frame;
layout(set=1,binding=0) uniform Material {
    vec4 base_color_factor;
    vec4 pbr;
    vec4 emissive;
    vec4 flags;
    vec4 extra;
    vec4 extra2;
} mat;
layout(set=1,binding=1) uniform sampler2D baseTex;
layout(set=1,binding=2) uniform sampler2D normalTex;
layout(set=1,binding=3) uniform sampler2D ormTex;
layout(set=1,binding=4) uniform sampler2D emissiveTex;
layout(set=1,binding=5) uniform sampler2D opacityMaskTex;
layout(set=1,binding=6) uniform sampler2D roughnessTex;
layout(set=1,binding=7) uniform sampler2D metallicTex;
layout(set=1,binding=8) uniform sampler2D occlusionTex;
layout(location=0) out vec4 outShaded;
layout(location=1) out vec4 outBase;
layout(location=2) out vec4 outNormal;
layout(location=3) out vec4 outMaterial;
layout(location=4) out vec4 outEmissive;
void main()
{
    const vec4 baseSample = texture(baseTex, vUV);
    const vec3 base = baseSample.rgb * mat.base_color_factor.rgb;
    const float opacity = mat.extra.x > 0.5 ? texture(opacityMaskTex, vUV).r : 1.0;
    if (mat.flags.y > 0.5 && mat.base_color_factor.a * opacity < mat.flags.x)
        discard;
    vec3 N = normalize(vLocalNormal);
    if (mat.flags.z > 0.5)
    {
        const vec3 dp1 = dFdx(vLocalPos);
        const vec3 dp2 = -dFdy(vLocalPos);
        const vec2 duv1 = dFdx(vUV);
        const vec2 duv2 = -dFdy(vUV);
        const vec3 dp2perp = cross(dp2, N);
        const vec3 dp1perp = cross(N, dp1);
        const vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
        const vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
        const float max_len_sq = max(dot(T, T), dot(B, B));
        vec3 nm = texture(normalTex, vUV).rgb * 2.0 - 1.0;
        nm.y = -nm.y;
        if (max_len_sq > 1e-24)
        {
            const float invmax = inversesqrt(max_len_sq);
            vec3 tangentNormal;
            if (mat.extra.z > 0.5)
                tangentNormal = normalize(vec3(nm.xy * mat.pbr.z, sqrt(max(0.0, 1.0 - dot(nm.xy, nm.xy)))));
            else
                tangentNormal = normalize(vec3(nm.xy * mat.pbr.z, nm.z));
            N = normalize((T * invmax) * tangentNormal.x + (B * invmax) * tangentNormal.y + N * tangentNormal.z);
        }
    }
    float ao = 1.0;
    float roughness = clamp(mat.pbr.x, 0.04, 1.0);
    float metallic = clamp(mat.pbr.y, 0.0, 1.0);
    if (mat.flags.w > 0.5)
    {
        const vec3 orm = texture(ormTex, vUV).rgb;
        ao = clamp(orm.r, 0.0, 1.0);
        roughness = clamp(mat.pbr.x * orm.g, 0.04, 1.0);
        metallic = clamp(mat.pbr.y * orm.b, 0.0, 1.0);
    }
    else
    {
        if (mat.extra2.x > 0.5) roughness = clamp(roughness * texture(roughnessTex, vUV).r, 0.04, 1.0);
        if (mat.extra2.y > 0.5) metallic = clamp(metallic * texture(metallicTex, vUV).r, 0.0, 1.0);
        if (mat.extra2.z > 0.5) ao = clamp(texture(occlusionTex, vUV).r, 0.0, 1.0);
    }
    const vec3 emissive = mat.extra.y > 0.5 ? texture(emissiveTex, vUV).rgb : vec3(0.0);
    const vec3 L = normalize(frame.light_dir.xyz);
    const vec3 V = normalize(frame.dir_max.xyz);
    const float ndl = max(dot(N, L), 0.0);
    const float ndv = max(dot(N, V), 0.0);
    const vec3 H = normalize(L + V);
    const float ndh = max(dot(N, H), 0.0);
    const float vdh = max(dot(V, H), 0.0);
    const float alpha = roughness * roughness;
    const float a2 = alpha * alpha;
    const float denom = ndh * ndh * (a2 - 1.0) + 1.0;
    const float D = a2 / max(3.14159265 * denom * denom, 1e-6);
    const float k = alpha * 0.5;
    const float G = (ndl / max(ndl * (1.0 - k) + k, 1e-6)) * (ndv / max(ndv * (1.0 - k) + k, 1e-6));
    const vec3 F0 = mix(vec3(mat.pbr.w), base, metallic);
    const vec3 F = F0 + (1.0 - F0) * pow(1.0 - clamp(vdh, 0.0, 1.0), 5.0);
    const vec3 diffuse = base * (1.0 - metallic) / 3.14159265;
    const vec3 specular = (D * G / max(4.0 * ndl * ndv, 1e-4)) * F;
    const vec3 direct = (diffuse + specular) * frame.light_color.rgb * ndl;
    const vec3 ambient = base * (1.0 - metallic) * ao * frame.ambient.rgb;
    const vec3 color = ambient + direct + emissive;
    outShaded = vec4(clamp(color, 0.0, 1.0), 1.0);
    outBase = vec4(clamp(base, 0.0, 1.0), 1.0);
    outNormal = vec4(clamp(N * 0.5 + 0.5, 0.0, 1.0), 1.0);
    outMaterial = vec4(clamp(roughness, 0.0, 1.0), metallic, ao, 1.0 - clamp(mat.extra2.w, 0.0, 1.0));
    outEmissive = vec4(clamp(emissive, 0.0, 1.0), clamp(mat.pbr.w, 0.0, 1.0));
}
)GLSL";

        const char *kGpuConvertCs = R"GLSL(
#version 450
layout(local_size_x=8, local_size_y=8) in;
layout(set=0,binding=0) uniform sampler2D color0;
layout(set=0,binding=1) uniform sampler2D color1;
layout(set=0,binding=2) uniform sampler2D color2;
layout(set=0,binding=3) uniform sampler2D color3;
layout(set=0,binding=4) uniform sampler2D color4;
layout(set=0,binding=5) uniform sampler2D depth_tex;
layout(std430,set=0,binding=6) writeonly buffer Out0 { uint data[]; } out0;
layout(std430,set=0,binding=7) writeonly buffer Out1 { uint data[]; } out1;
layout(std430,set=0,binding=8) writeonly buffer Out2 { uint data[]; } out2;
layout(std430,set=0,binding=9) writeonly buffer Out3 { uint data[]; } out3;
layout(std430,set=0,binding=10) writeonly buffer Out4 { uint data[]; } out4;
layout(std430,set=0,binding=11) writeonly buffer Out5 { uint data[]; } out5;
layout(push_constant) uniform PC {
    uvec4 params;
    uvec4 fmt0123;
    uvec4 fmt45;
} pc;

uint PackRGBA8(vec4 c)
{
    const uint r = uint(clamp(floor(c.r * 255.0 + 0.5), 0.0, 255.0));
    const uint g = uint(clamp(floor(c.g * 255.0 + 0.5), 0.0, 255.0));
    const uint b = uint(clamp(floor(c.b * 255.0 + 0.5), 0.0, 255.0));
    const uint a = uint(clamp(floor(c.a * 255.0 + 0.5), 0.0, 255.0));
    return r | (g << 8u) | (b << 16u) | (a << 24u);
}

uint PackRGB5A1(vec4 c)
{
    const uint r = uint(clamp(floor(c.r * 31.0 + 0.5), 0.0, 31.0));
    const uint g = uint(clamp(floor(c.g * 31.0 + 0.5), 0.0, 31.0));
    const uint b = uint(clamp(floor(c.b * 31.0 + 0.5), 0.0, 31.0));
    const uint a = c.a >= 0.5 ? 1u : 0u;
    return (r << 11u) | (g << 6u) | (b << 1u) | a;
}

uint PackR8(vec4 c)
{
    return uint(clamp(floor(c.r * 255.0 + 0.5), 0.0, 255.0));
}

vec4 FetchDepth(ivec2 p, vec4 shaded)
{
    vec4 result = vec4(0.0, 0.0, 0.0, 1.0);
    if (shaded.a <= 0.0)
        return result;
    float d = texelFetch(depth_tex, p, 0).r;
    if (!(d > 0.0))
        d = 0.0;
    if (d > 1.0)
        d = 1.0;
    result.r = d;
    result.g = 1.0;
    return result;
}

vec4 FetchChannel(uint idx, ivec2 p)
{
    if (idx == 0u) return texelFetch(color0, p, 0);
    if (idx == 1u) return texelFetch(color1, p, 0);
    if (idx == 2u) return texelFetch(color2, p, 0);
    if (idx == 3u) return texelFetch(color3, p, 0);
    if (idx == 4u) return texelFetch(color4, p, 0);
    return FetchDepth(p, texelFetch(color0, p, 0));
}

#define ENCODE_CHANNEL(CH_IDX, OUT_BUF, FMT) \
    do { \
        if ((FMT) == 1u) { \
            const uint row_uints = (width + 1u) >> 1u; \
            for (int pair = 0; pair < 2; ++pair) { \
                const int px = x0 + pair * 2; \
                if (px < int(width)) { \
                    const vec4 c0 = FetchChannel((CH_IDX), ivec2(px, y)); \
                    const vec4 c1 = (px + 1 < int(width)) ? FetchChannel((CH_IDX), ivec2(px + 1, y)) : vec4(0.0); \
                    OUT_BUF.data[uint(y) * row_uints + gid.x * 2u + uint(pair)] = PackRGB5A1(c0) | (PackRGB5A1(c1) << 16u); \
                } \
            } \
        } else if ((FMT) == 2u) { \
            const uint row_uints = (width + 3u) >> 2u; \
            uint packed = 0u; \
            for (int k = 0; k < 4; ++k) { \
                const int px = x0 + k; \
                if (px < int(width)) { \
                    packed |= (PackR8(FetchChannel((CH_IDX), ivec2(px, y))) << (uint(k) * 8u)); \
                } \
            } \
            OUT_BUF.data[uint(y) * row_uints + gid.x] = packed; \
        } else { \
            for (int k = 0; k < 4; ++k) { \
                const int px = x0 + k; \
                if (px < int(width)) { \
                    OUT_BUF.data[uint(y) * width + uint(px)] = PackRGBA8(FetchChannel((CH_IDX), ivec2(px, y))); \
                } \
            } \
        } \
    } while (false)

void main()
{
    const uint width = pc.params.x;
    const uint height = pc.params.y;
    const uint channel_count = pc.params.z;
    const uint flags = pc.params.w;
    const bool has_depth = (flags & 2u) != 0u;
    const uvec2 gid = gl_GlobalInvocationID.xy;
    const int x0 = int(gid.x) * 4;
    const int y = int(gid.y);
    if (x0 >= int(width) || y >= int(height))
        return;

    ENCODE_CHANNEL(0u, out0, pc.fmt0123.x);
    if (channel_count > 1u)
    {
        ENCODE_CHANNEL(1u, out1, pc.fmt0123.y);
        ENCODE_CHANNEL(2u, out2, pc.fmt0123.z);
        ENCODE_CHANNEL(3u, out3, pc.fmt0123.w);
        ENCODE_CHANNEL(4u, out4, pc.fmt45.x);
    }
    if (has_depth)
    {
        ENCODE_CHANNEL(5u, out5, pc.fmt45.y);
    }
}
)GLSL";

        uint32_t g_target_counter = 0u;

        bool IsRelativeTextureResource(const char *rid)
        {
            if (!rid || !rid[0]) return false;
            for (const char *p = rid; *p; ++p)
                if (*p == ':' || *p == '/' || *p == '\\')
                    return false;
            return true;
        }

        bool IsTwoChannelNormalFormat(const VkFormat fmt)
        {
            return fmt == VK_FORMAT_R8G8_UNORM || fmt == VK_FORMAT_R8G8_SNORM ||
                   fmt == VK_FORMAT_BC5_UNORM_BLOCK || fmt == VK_FORMAT_BC5_SNORM_BLOCK;
        }

        void MergeTransformedAabb(ImpostorBounds &bounds, bool &valid,
                                  const math::AABB &box, const glm::mat4 &world)
        {
            if (box.IsEmpty())
                return;
            const glm::vec3 bmin = box.GetMin();
            const glm::vec3 bmax = box.GetMax();
            for (uint32_t x = 0; x < 2u; ++x)
                for (uint32_t y = 0; y < 2u; ++y)
                    for (uint32_t z = 0; z < 2u; ++z)
                    {
                        const glm::vec3 p = glm::vec3(world * glm::vec4(
                            x ? bmax.x : bmin.x, y ? bmax.y : bmin.y, z ? bmax.z : bmin.z, 1.0f));
                        if (!valid)
                        {
                            bounds.min = bounds.max = p;
                            valid = true;
                        }
                        else
                        {
                            bounds.min = glm::min(bounds.min, p);
                            bounds.max = glm::max(bounds.max, p);
                        }
                    }
        }
    }

    struct ImpostorCaptureScratchPool::Impl
    {
        struct TargetSlot
        {
            uint32_t width = 0u;
            uint32_t height = 0u;
            uint32_t color_count = 0u;
            void *lease_owner = nullptr;
            scene::RenderTargetOwnership rt;
        };

        struct PipelineSlot
        {
            ImpostorMaterialMode mode = ImpostorMaterialMode::FixedColor;
            VkPipelineLayout layout = VK_NULL_HANDLE;
            VkShaderModule vs = VK_NULL_HANDLE;
            VkShaderModule fs = VK_NULL_HANDLE;
            VkPipeline pipelines[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
        };

        GraphicsContext *gc = nullptr;
        ::hgl::render::vulkan::Device *device = nullptr;
        scene::RenderTargetManager *rtm = nullptr;
        scene::TextureManager *tm = nullptr;
        VkDevice dev = VK_NULL_HANDLE;

        bool shared_ready = false;
        ::hgl::render::vulkan::Texture2D *dummy_white = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_normal = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_orm = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_emissive = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_opacity = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_roughness = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_metallic = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_occlusion = nullptr;
        VkSampler sampler = VK_NULL_HANDLE;
        VkSampler material_sampler = VK_NULL_HANDLE;
        VkDescriptorSetLayout frame_layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout material_layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout buffer_layout = VK_NULL_HANDLE;

        bool convert_ready = false;
        VkPipeline convert_pipeline = VK_NULL_HANDLE;
        VkPipelineLayout convert_layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout convert_set_layout = VK_NULL_HANDLE;
        VkDescriptorPool convert_pool = VK_NULL_HANDLE;
        VkDescriptorSet convert_set = VK_NULL_HANDLE;
        AutoDelete<::hgl::render::vulkan::ComputeCmdBuffer> convert_cmd;
        AutoDelete<::hgl::render::vulkan::Queue> convert_queue;

        ManagedArray<TargetSlot> targets;
        ValueArray<PipelineSlot> pipelines;
        uint32_t active_leases = 0u;
        bool clear_pending = false;

        void Clear()
        {
            if (active_leases > 0u)
            {
                clear_pending = true;
                return;
            }
            clear_pending = false;
            if (dev != VK_NULL_HANDLE)
            {
                vkDeviceWaitIdle(dev);
                if (convert_queue)
                {
                    convert_queue->WaitLastSubmitFence();
                    convert_queue = nullptr;
                }
                convert_cmd = nullptr;
                if (convert_pipeline) vkDestroyPipeline(dev, convert_pipeline, nullptr);
                if (convert_layout) vkDestroyPipelineLayout(dev, convert_layout, nullptr);
                if (convert_set_layout) vkDestroyDescriptorSetLayout(dev, convert_set_layout, nullptr);
                if (convert_pool) vkDestroyDescriptorPool(dev, convert_pool, nullptr);
                convert_pipeline = VK_NULL_HANDLE;
                convert_layout = VK_NULL_HANDLE;
                convert_set_layout = VK_NULL_HANDLE;
                convert_pool = VK_NULL_HANDLE;
                convert_set = VK_NULL_HANDLE;
                convert_ready = false;

                for (int i = 0; i < pipelines.GetCount(); ++i)
                {
                    PipelineSlot &slot = pipelines[i];
                    for (uint32_t pi = 0u; pi < 4u; ++pi)
                        if (slot.pipelines[pi]) vkDestroyPipeline(dev, slot.pipelines[pi], nullptr);
                    if (slot.layout) vkDestroyPipelineLayout(dev, slot.layout, nullptr);
                    if (slot.vs) vkDestroyShaderModule(dev, slot.vs, nullptr);
                    if (slot.fs) vkDestroyShaderModule(dev, slot.fs, nullptr);
                }
                pipelines.Clear();

                if (frame_layout) vkDestroyDescriptorSetLayout(dev, frame_layout, nullptr);
                if (material_layout) vkDestroyDescriptorSetLayout(dev, material_layout, nullptr);
                if (buffer_layout) vkDestroyDescriptorSetLayout(dev, buffer_layout, nullptr);
                if (sampler) vkDestroySampler(dev, sampler, nullptr);
                if (material_sampler) vkDestroySampler(dev, material_sampler, nullptr);
                frame_layout = material_layout = buffer_layout = VK_NULL_HANDLE;
                sampler = material_sampler = VK_NULL_HANDLE;
                shared_ready = false;
            }
            if (tm)
            {
                ::hgl::render::vulkan::TextureOwner *texture_owner = tm;
                ::hgl::render::vulkan::Texture2D **dummies[8] = {
                    &dummy_white, &dummy_normal, &dummy_orm, &dummy_emissive,
                    &dummy_opacity, &dummy_roughness, &dummy_metallic, &dummy_occlusion
                };
                for (::hgl::render::vulkan::Texture2D **d : dummies)
                {
                    if (*d)
                    {
                        texture_owner->DestroyOwnedTexture(*d);
                        *d = nullptr;
                    }
                }
            }
            targets.ClearAndDeallocate();
        }
    };

    ImpostorCaptureScratchPool::ImpostorCaptureScratchPool(GraphicsContext *gc)
        : impl_(new Impl())
    {
        impl_->gc = gc;
        if (gc)
        {
            impl_->device = gc->GetDevice();
            impl_->rtm = gc->GetRenderTargetManager();
            impl_->tm = gc->GetTextureManager();
        }
        if (impl_->device)
            impl_->dev = impl_->device->GetDevice();
    }

    ImpostorCaptureScratchPool::~ImpostorCaptureScratchPool()
    {
        Clear();
    }

    void ImpostorCaptureScratchPool::Clear()
    {
        if (impl_)
            impl_->Clear();
    }

    uint32_t ImpostorCaptureScratchPool::GetCachedTargetCount() const
    {
        return impl_ ? static_cast<uint32_t>(impl_->targets.GetCount()) : 0u;
    }

    uint32_t ImpostorCaptureScratchPool::GetCachedPipelineCount() const
    {
        return impl_ ? static_cast<uint32_t>(impl_->pipelines.GetCount()) : 0u;
    }

    struct ImpostorCaptureRenderer::Impl
    {
        GraphicsContext *gc = nullptr;
        ImpostorCaptureScratchPool *pool = nullptr;
        ::hgl::render::vulkan::Device *device = nullptr;
        scene::RenderTargetManager *rtm = nullptr;
        scene::TextureManager *tm = nullptr;
        VkDevice dev = VK_NULL_HANDLE;
        VkPhysicalDeviceMemoryProperties memory_properties{};

        ImpostorGenerateSpec spec;
        ImpostorViewLayout layout;
        ImpostorBounds bounds;
        OSString resolved_os;
        OSString model_dir;
        AnsiString resolved_ansi;
        scene::SelfContainedModelMaterials materials;
        ManagedArray<scene::PrimitiveAsset> assets;
        ManagedArray<scene::StaticMeshNode> nodes;
        ValueArray<int32_t> roots;

        ValueArray<MaterialGpu> materials_gpu;
        ValueArray<GeometryGpu> geometry_gpu;
        ValueArray<DrawItem> draw_items;
        ValueArray<scene::Geometry *> geometries_unique;
        ::hgl::render::vulkan::Texture2D *dummy_white = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_normal = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_orm = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_emissive = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_opacity = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_roughness = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_metallic = nullptr;
        ::hgl::render::vulkan::Texture2D *dummy_occlusion = nullptr;
        uint32_t color_attachment_count = 1u;

        VkSampler sampler = VK_NULL_HANDLE;
        VkSampler material_sampler = VK_NULL_HANDLE;
        VkDescriptorSetLayout frame_layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout material_layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout buffer_layout = VK_NULL_HANDLE;
        VkDescriptorPool descriptor_pool = VK_NULL_HANDLE;
        VkDescriptorSet frame_set = VK_NULL_HANDLE;
        VkPipelineLayout pipeline_layout = VK_NULL_HANDLE;
        VkShaderModule vs = VK_NULL_HANDLE;
        VkShaderModule fs = VK_NULL_HANDLE;
        VkPipeline pipelines[4] = { VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE };
        VkBuffer frame_ubo = VK_NULL_HANDLE;
        VkDeviceMemory frame_ubo_memory = VK_NULL_HANDLE;
        FrameUniforms *frame_mapped = nullptr;
        scene::RenderTargetOwnership owned_rt;
        ::hgl::render::vulkan::IRenderTarget *rt = nullptr;
        ImpostorCaptureScratchPool::Impl::TargetSlot *leased_target = nullptr;
        bool pool_context_mismatch = false;

        VkPipeline convert_pipeline = VK_NULL_HANDLE;
        VkPipelineLayout convert_layout = VK_NULL_HANDLE;
        VkDescriptorSetLayout convert_set_layout = VK_NULL_HANDLE;
        VkDescriptorPool convert_pool = VK_NULL_HANDLE;
        VkDescriptorSet convert_set = VK_NULL_HANDLE;
        AutoDelete<::hgl::render::vulkan::ComputeCmdBuffer> owned_convert_cmd;
        AutoDelete<::hgl::render::vulkan::Queue> owned_convert_queue;
        ::hgl::render::vulkan::ComputeCmdBuffer *convert_cmd = nullptr;
        ::hgl::render::vulkan::Queue *convert_queue = nullptr;
        bool initialized = false;
        bool async_render_pending = false;
        uint32_t async_render_layer = 0u;
        ::hgl::render::vulkan::Texture2DArray *async_render_channels[6] = {};

        void DestroyGpu()
        {
            if (dev != VK_NULL_HANDLE)
            {
                vkDeviceWaitIdle(dev);
                if (owned_convert_queue)
                {
                    owned_convert_queue->WaitLastSubmitFence();
                    owned_convert_queue = nullptr;
                }
                owned_convert_cmd = nullptr;
                if (convert_pipeline) vkDestroyPipeline(dev, convert_pipeline, nullptr);
                if (convert_layout) vkDestroyPipelineLayout(dev, convert_layout, nullptr);
                if (convert_set_layout) vkDestroyDescriptorSetLayout(dev, convert_set_layout, nullptr);
                if (convert_pool) vkDestroyDescriptorPool(dev, convert_pool, nullptr);
                convert_cmd = nullptr;
                convert_queue = nullptr;
                convert_pipeline = VK_NULL_HANDLE;
                convert_layout = VK_NULL_HANDLE;
                convert_set_layout = VK_NULL_HANDLE;
                convert_pool = VK_NULL_HANDLE;
                convert_set = VK_NULL_HANDLE;
                for (int i = 0; i < materials_gpu.GetCount(); ++i)
                {
                    MaterialGpu &m = materials_gpu[i];
                    if (m.mapped && m.ubo_memory) vkUnmapMemory(dev, m.ubo_memory);
                    if (m.ubo) vkDestroyBuffer(dev, m.ubo, nullptr);
                    if (m.ubo_memory) vkFreeMemory(dev, m.ubo_memory, nullptr);
                }
                materials_gpu.Clear();
                geometry_gpu.Clear();
                draw_items.Clear();
                geometries_unique.Clear();
                if (frame_mapped && frame_ubo_memory) vkUnmapMemory(dev, frame_ubo_memory);
                if (frame_ubo) vkDestroyBuffer(dev, frame_ubo, nullptr);
                if (frame_ubo_memory) vkFreeMemory(dev, frame_ubo_memory, nullptr);
                frame_ubo = VK_NULL_HANDLE;
                frame_ubo_memory = VK_NULL_HANDLE;
                frame_mapped = nullptr;
                if (descriptor_pool) vkDestroyDescriptorPool(dev, descriptor_pool, nullptr);
                if (!pool)
                {
                    for (uint32_t pi = 0u; pi < 4u; ++pi)
                        if (pipelines[pi]) vkDestroyPipeline(dev, pipelines[pi], nullptr);
                    if (pipeline_layout) vkDestroyPipelineLayout(dev, pipeline_layout, nullptr);
                    if (frame_layout) vkDestroyDescriptorSetLayout(dev, frame_layout, nullptr);
                    if (material_layout) vkDestroyDescriptorSetLayout(dev, material_layout, nullptr);
                    if (buffer_layout) vkDestroyDescriptorSetLayout(dev, buffer_layout, nullptr);
                    if (vs) vkDestroyShaderModule(dev, vs, nullptr);
                    if (fs) vkDestroyShaderModule(dev, fs, nullptr);
                    if (sampler) vkDestroySampler(dev, sampler, nullptr);
                    if (material_sampler) vkDestroySampler(dev, material_sampler, nullptr);
                }
                for (uint32_t pi = 0u; pi < 4u; ++pi)
                    pipelines[pi] = VK_NULL_HANDLE;
                descriptor_pool = VK_NULL_HANDLE;
                frame_layout = material_layout = buffer_layout = VK_NULL_HANDLE;
                frame_set = VK_NULL_HANDLE;
                pipeline_layout = VK_NULL_HANDLE;
                vs = fs = VK_NULL_HANDLE;
                sampler = VK_NULL_HANDLE;
                material_sampler = VK_NULL_HANDLE;
            }
            if (tm && !pool)
            {
                ::hgl::render::vulkan::TextureOwner *texture_owner = tm;
                ::hgl::render::vulkan::Texture2D **dummies[8] = {
                    &dummy_white, &dummy_normal, &dummy_orm, &dummy_emissive,
                    &dummy_opacity, &dummy_roughness, &dummy_metallic, &dummy_occlusion
                };
                for (::hgl::render::vulkan::Texture2D **d : dummies)
                {
                    if (*d)
                    {
                        texture_owner->DestroyOwnedTexture(*d);
                        *d = nullptr;
                    }
                }
            }
            else
            {
                dummy_white = dummy_normal = dummy_orm = dummy_emissive = nullptr;
                dummy_opacity = dummy_roughness = dummy_metallic = dummy_occlusion = nullptr;
            }
            rt = nullptr;
            owned_rt.reset();
            if (leased_target)
            {
                if (leased_target->lease_owner == this)
                    leased_target->lease_owner = nullptr;
                leased_target = nullptr;
                if (pool && pool->impl_ && pool->impl_->active_leases > 0u)
                {
                    --pool->impl_->active_leases;
                    if (pool->impl_->active_leases == 0u && pool->impl_->clear_pending)
                        pool->impl_->Clear();
                }
            }
            initialized = false;
        }

        bool EnsureTextureReady(::hgl::render::vulkan::Texture2D *tex)
        {
            if (!tex || !tm) return false;
            if (tm->CountPendingUploadsForTexture(tex) > 0u)
                return false;
            const VkExtent3D *ext = tex->GetExtent();
            if (!ext || ext->width == 0u || ext->height == 0u)
                return false;
            if (tex->GetImageLayout() == VK_IMAGE_LAYOUT_UNDEFINED)
                tex->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            return tex->GetImageLayout() == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }

        bool CreateDummyTexture(const VkFormat fmt, const uint32_t pixel, const AnsiString &name, ::hgl::render::vulkan::Texture2D *&out)
        {
            if (!tm) return false;
            static uint32_t pixels[2] = { 0u, 0u };
            pixels[0] = pixel;
            ::hgl::render::vulkan::TextureCreateInfo *tci = new ::hgl::render::vulkan::ColorTextureCreateInfo(fmt, VkExtent2D{ 1u, 1u },
                U8String((const u8char *)name.c_str()));
            tci->pixels = pixels;
            tci->total_bytes = sizeof(uint32_t);
            tci->origin_mipmaps = 1u;
            tci->target_mipmaps = 1u;
            out = tm->CreateTexture2D(tci);
            return EnsureTextureReady(out);
        }

        ::hgl::render::vulkan::Texture2D *LoadMaterialTexture(const char *resource_id, bool &failed)
        {
            if (!resource_id || !resource_id[0] || !tm)
                return nullptr;
            OSString file;
            if (IsRelativeTextureResource(resource_id))
                file = model_dir + OS_TEXT("/") + ToOSString(resource_id);
            else
                file = ToOSString(resource_id);
            ::hgl::render::vulkan::Texture2D *tex = tm->LoadTexture2D(file, false);
            if (!tex || !EnsureTextureReady(tex))
            {
                failed = true;
                return nullptr;
            }
            return tex;
        }

        ::hgl::render::vulkan::Texture2D *FindTexture(const mtl::MaterialRecipe &recipe, const char *name, bool &failed, bool &found)
        {
            found = false;
            for (const auto &b : recipe.textures)
            {
                if (b.texture_name != name)
                    continue;
                found = true;
                if (!b.resource_id.empty())
                    return LoadMaterialTexture(b.resource_id.c_str(), failed);
                return nullptr;
            }
            return nullptr;
        }

        bool LoadModelAndMaterials(ImpostorStatusReason *reason)
        {
            resolved_os = ToOSString(spec.model_uri.c_str());
            OSString physical;
            if (scene::ResolveAssetPhysicalPath(resolved_os, physical) && !physical.IsEmpty())
                resolved_os = physical;
            if (!hgl::filesystem::FileExist(resolved_os))
            {
                FLogErrorF("[Impostor] model path not found: {}", spec.model_uri.c_str());
                if (reason) *reason = ImpostorStatusReason::IoFailed;
                return false;
            }
            resolved_ansi = OsToAnsi(resolved_os);
            model_dir = hgl::filesystem::GetParentPath(resolved_os, false);

            if (!scene::BuildSelfContainedModelMaterials(*gc, resolved_os, materials) || materials.HasErrors())
            {
                FLogErrorF("[Impostor] material pack assembly failed: {}", resolved_ansi.c_str());
                if (reason) *reason = ImpostorStatusReason::ResourceNotReady;
                return false;
            }

            scene::GeometryVertexFormat gvf{
                { ::hgl::render::VertexSemantic::Position, VF_V3F },
                { ::hgl::render::VertexSemantic::TexCoord, VF_V2HF },
                { ::hgl::render::VertexSemantic::Normal, VF_V2UN8 },
            };
            scene::GeometryAssetRegistry *geo_registry = gc->GetGeometryAssetRegistry();
            if (!geo_registry || !materials.fallback
             || !scene::LoadModelAsPrimitiveAssets(device, geo_registry, gvf, materials.fallback,
                                                   resolved_os, model_dir, assets, nodes, roots,
                                                   materials.table.data(), static_cast<uint32_t>(materials.table.size())))
            {
                FLogErrorF("[Impostor] model load failed: {}", resolved_ansi.c_str());
                if (reason) *reason = ImpostorStatusReason::IoFailed;
                return false;
            }

            bool any = false;
            bounds = ImpostorBounds();
            for (int ni = 0; ni < nodes.GetCount(); ++ni)
            {
                const scene::StaticMeshNode &node = *nodes[ni];
                if (node.boundsValid && !node.nodeBounds.aabb.IsEmpty())
                    MergeTransformedAabb(bounds, any, node.nodeBounds.aabb, node.worldMatrix);
            }
            if (!any)
            {
                for (int ni = 0; ni < nodes.GetCount(); ++ni)
                {
                    const scene::StaticMeshNode &node = *nodes[ni];
                    for (const int32_t pi : node.primitiveIndices)
                        if (pi >= 0 && pi < assets.GetCount() && assets[pi]->GetGeometry())
                            MergeTransformedAabb(bounds, any, assets[pi]->GetGeometry()->GetBoundingVolumes().aabb, node.worldMatrix);
                }
            }
            if (!any || !ValidateImpostorBounds(bounds))
            {
                FLogErrorF("[Impostor] model bounds invalid: {}", resolved_ansi.c_str());
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            for (int ni = 0; ni < nodes.GetCount(); ++ni)
            {
                const scene::StaticMeshNode &node = *nodes[ni];
                if (!hgl::math::IsFiniteValue(node.worldMatrix) ||
                    glm::abs(glm::determinant(glm::mat3(node.worldMatrix))) <= 1.0e-12f)
                {
                    FLogErrorF("[Impostor] degenerate or non-finite node transform in {}", resolved_ansi.c_str());
                    if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                    return false;
                }
            }
            draw_items.Clear();
            for (int ni = 0; ni < nodes.GetCount(); ++ni)
            {
                const scene::StaticMeshNode &node = *nodes[ni];
                for (const int32_t pi : node.primitiveIndices)
                {
                    if (pi < 0 || pi >= assets.GetCount())
                        continue;
                    const scene::PrimitiveAsset &asset = *assets[pi];
                    scene::Geometry *geo = asset.GetGeometry();
                    if (!geo)
                        continue;
                    DrawItem item;
                    item.geometry = geo;
                    item.material_index = asset.GetMaterialIndex();
                    item.world_matrix = node.worldMatrix;
                    draw_items.Add(item);
                }
            }
            FLogDebugF("[Impostor] loaded {} nodes, {} assets, {} materials, bounds=({},{},{})-({},{},{})",
                       static_cast<uint32_t>(nodes.GetCount()), static_cast<uint32_t>(assets.GetCount()),
                       static_cast<uint32_t>(materials.recipes.size()),
                       bounds.min.x, bounds.min.y, bounds.min.z, bounds.max.x, bounds.max.y, bounds.max.z);
            return true;
        }

        bool SetupFromProxies(const ImpostorCaptureProxy * const *proxies, const uint32_t proxy_count, ImpostorStatusReason *reason)
        {
            if (!proxies || proxy_count == 0u)
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            resolved_os.Clear();
            model_dir.Clear();
            resolved_ansi.Clear();
            materials.recipes.clear();
            materials.bindings.clear();
            draw_items.Clear();
            bounds = ImpostorBounds();
            bool any_bounds = false;

            for (uint32_t i = 0u; i < proxy_count; ++i)
            {
                const ImpostorCaptureProxy *p = proxies[i];
                scene::Geometry *proxy_geometry = p ? p->geometry : nullptr;
                if (p && p->primitive_share.IsValid())
                {
                    auto *registry = gc->GetPrimitiveAssetRegistry();
                    if (!registry)
                    {
                        if (reason) *reason = ImpostorStatusReason::ResourceNotReady;
                        return false;
                    }
                    const auto borrowed = registry->BorrowPrimitiveForShare(p->primitive_handle, p->primitive_share);
                    proxy_geometry = borrowed.Get() ? borrowed.Get()->GetGeometry() : nullptr;
                }
                if (!p || !proxy_geometry || proxy_geometry->GetIndexCount() == 0u || !proxy_geometry->GetIBO())
                {
                    if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                    return false;
                }
                if (!hgl::math::IsFiniteValue(p->world_matrix)
                 || glm::abs(glm::determinant(glm::mat3(p->world_matrix))) <= 1.0e-12f)
                {
                    if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                    return false;
                }
                MergeTransformedAabb(bounds, any_bounds, proxy_geometry->GetBoundingVolumes().aabb, p->world_matrix);
                const int32_t mat_idx = static_cast<int32_t>(materials.recipes.size());
                materials.recipes.push_back(p->recipe);
                materials.bindings.push_back(p->material_binding);
                DrawItem item;
                item.geometry = proxy_geometry;
                item.material_index = mat_idx;
                item.world_matrix = p->world_matrix;
                draw_items.Add(item);
            }
            if (!any_bounds || !ValidateImpostorBounds(bounds))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            return true;
        }

        bool CreateMaterialResources(ImpostorStatusReason *reason)
        {
            if (pool && pool->impl_ && pool->impl_->shared_ready)
            {
                ImpostorCaptureScratchPool::Impl *p = pool->impl_;
                dummy_white = p->dummy_white;
                dummy_normal = p->dummy_normal;
                dummy_orm = p->dummy_orm;
                dummy_emissive = p->dummy_emissive;
                dummy_opacity = p->dummy_opacity;
                dummy_roughness = p->dummy_roughness;
                dummy_metallic = p->dummy_metallic;
                dummy_occlusion = p->dummy_occlusion;
                sampler = p->sampler;
                material_sampler = p->material_sampler;
                frame_layout = p->frame_layout;
                material_layout = p->material_layout;
                buffer_layout = p->buffer_layout;
            }
            else
            {
                if (!CreateDummyTexture(PF_RGBA8UN, 0xFFFFFFFFu, "ImpostorWhite", dummy_white)
                 || !CreateDummyTexture(PF_RGBA8UN, 0xFFFF8080u, "ImpostorNormal", dummy_normal)
                 || !CreateDummyTexture(PF_RGBA8UN, 0xFFFFFFFFu, "ImpostorORM", dummy_orm)
                 || !CreateDummyTexture(PF_RGBA8UN, 0xFF000000u, "ImpostorEmissive", dummy_emissive)
                 || !CreateDummyTexture(PF_RGBA8UN, 0xFFFFFFFFu, "ImpostorOpacity", dummy_opacity)
                 || !CreateDummyTexture(PF_RGBA8UN, 0xFFFFFFFFu, "ImpostorRoughness", dummy_roughness)
                 || !CreateDummyTexture(PF_RGBA8UN, 0xFFFFFFFFu, "ImpostorMetallic", dummy_metallic)
                 || !CreateDummyTexture(PF_RGBA8UN, 0xFFFFFFFFu, "ImpostorOcclusion", dummy_occlusion))
                {
                    if (reason) *reason = ImpostorStatusReason::ResourceNotReady;
                    return false;
                }

                VkSamplerCreateInfo sci{};
                sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
                sci.magFilter = VK_FILTER_LINEAR;
                sci.minFilter = VK_FILTER_LINEAR;
                sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
                sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
                sci.maxLod = 0.0f;
                if (vkCreateSampler(dev, &sci, nullptr, &sampler) != VK_SUCCESS)
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }

                sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
                sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
                sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
                if (vkCreateSampler(dev, &sci, nullptr, &material_sampler) != VK_SUCCESS)
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }

                VkDescriptorSetLayoutBinding fb{};
                fb.binding = 0u;
                fb.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                fb.descriptorCount = 1u;
                fb.stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
                VkDescriptorSetLayoutCreateInfo flci{};
                flci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                flci.bindingCount = 1u;
                flci.pBindings = &fb;
                if (vkCreateDescriptorSetLayout(dev, &flci, nullptr, &frame_layout) != VK_SUCCESS)
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }

                VkDescriptorSetLayoutBinding mb[9]{};
                mb[0].binding = 0u;
                mb[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                mb[0].descriptorCount = 1u;
                mb[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
                for (uint32_t i = 1u; i < 9u; ++i)
                {
                    mb[i].binding = i;
                    mb[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    mb[i].descriptorCount = 1u;
                    mb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
                }
                VkDescriptorSetLayoutCreateInfo mlci{};
                mlci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                mlci.bindingCount = 9u;
                mlci.pBindings = mb;
                if (vkCreateDescriptorSetLayout(dev, &mlci, nullptr, &material_layout) != VK_SUCCESS)
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }

                VkDescriptorSetLayoutBinding bb[4]{};
                for (uint32_t i = 0u; i < 4u; ++i)
                {
                    bb[i].binding = i;
                    bb[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    bb[i].descriptorCount = 1u;
                    bb[i].stageFlags = VK_SHADER_STAGE_VERTEX_BIT;
                }
                VkDescriptorSetLayoutCreateInfo blci{};
                blci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
                blci.bindingCount = 4u;
                blci.pBindings = bb;
                if (vkCreateDescriptorSetLayout(dev, &blci, nullptr, &buffer_layout) != VK_SUCCESS)
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }

                if (pool && pool->impl_)
                {
                    ImpostorCaptureScratchPool::Impl *p = pool->impl_;
                    p->dummy_white = dummy_white;
                    p->dummy_normal = dummy_normal;
                    p->dummy_orm = dummy_orm;
                    p->dummy_emissive = dummy_emissive;
                    p->dummy_opacity = dummy_opacity;
                    p->dummy_roughness = dummy_roughness;
                    p->dummy_metallic = dummy_metallic;
                    p->dummy_occlusion = dummy_occlusion;
                    p->sampler = sampler;
                    p->material_sampler = material_sampler;
                    p->frame_layout = frame_layout;
                    p->material_layout = material_layout;
                    p->buffer_layout = buffer_layout;
                    p->shared_ready = true;
                }
            }

            geometries_unique.Clear();
            for (int di = 0; di < draw_items.GetCount(); ++di)
            {
                scene::Geometry *geo = draw_items[di].geometry;
                if (!geo) continue;
                bool exists = false;
                for (int gi = 0; gi < geometries_unique.GetCount(); ++gi)
                    if (geometries_unique[gi] == geo) { exists = true; break; }
                if (!exists)
                    geometries_unique.Add(geo);
            }

            const uint32_t geom_count = static_cast<uint32_t>(geometries_unique.GetCount());
            const uint32_t max_sets = static_cast<uint32_t>(materials.recipes.size()) + 1u + geom_count;
            VkDescriptorPoolSize sizes[3]{};
            sizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            sizes[0].descriptorCount = static_cast<uint32_t>(materials.recipes.size()) + 1u;
            sizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            sizes[1].descriptorCount = static_cast<uint32_t>(materials.recipes.size()) * 8u;
            sizes[2].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            sizes[2].descriptorCount = geom_count * 4u;
            VkDescriptorPoolCreateInfo pci{};
            pci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            pci.maxSets = max_sets;
            pci.poolSizeCount = 3u;
            pci.pPoolSizes = sizes;
            if (vkCreateDescriptorPool(dev, &pci, nullptr, &descriptor_pool) != VK_SUCCESS)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }

            if (!CreateHostBuffer(dev, memory_properties, sizeof(FrameUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                  frame_ubo, frame_ubo_memory, reinterpret_cast<void **>(&frame_mapped)))
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            VkDescriptorSetAllocateInfo fai{};
            fai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            fai.descriptorPool = descriptor_pool;
            fai.descriptorSetCount = 1u;
            fai.pSetLayouts = &frame_layout;
            if (vkAllocateDescriptorSets(dev, &fai, &frame_set) != VK_SUCCESS)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            VkDescriptorBufferInfo fbi{ frame_ubo, 0u, sizeof(FrameUniforms) };
            VkWriteDescriptorSet fw{};
            fw.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            fw.dstSet = frame_set;
            fw.dstBinding = 0u;
            fw.descriptorCount = 1u;
            fw.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            fw.pBufferInfo = &fbi;
            vkUpdateDescriptorSets(dev, 1u, &fw, 0u, nullptr);

            for (int gi = 0; gi < geometries_unique.GetCount(); ++gi)
            {
                scene::Geometry *geo = geometries_unique[gi];
                const VkBuffer buffers[4] = {
                    geo->GetVkBuffer(::hgl::render::VertexSemantic::Position),
                    geo->GetVkBuffer(::hgl::render::VertexSemantic::Normal),
                    geo->GetVkBuffer(::hgl::render::VertexSemantic::TexCoord),
                    geo->GetIBO() ? geo->GetIBO()->GetVkBuffer() : VK_NULL_HANDLE,
                };
                if (!buffers[0] || !buffers[1] || !buffers[2] || !buffers[3])
                {
                    FLogErrorF("[Impostor] geometry {} lacks required position/normal/uv/index buffers", gi);
                    if (reason) *reason = ImpostorStatusReason::UnsupportedMaterial;
                    return false;
                }
                GeometryGpu gg{};
                gg.geometry = geo;
                VkDescriptorSetAllocateInfo gai{};
                gai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                gai.descriptorPool = descriptor_pool;
                gai.descriptorSetCount = 1u;
                gai.pSetLayouts = &buffer_layout;
                if (vkAllocateDescriptorSets(dev, &gai, &gg.set) != VK_SUCCESS)
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }
                VkDescriptorBufferInfo gbi[4]{};
                VkWriteDescriptorSet gw[4]{};
                for (uint32_t bi = 0u; bi < 4u; ++bi)
                {
                    gbi[bi].buffer = buffers[bi];
                    gbi[bi].offset = 0u;
                    gbi[bi].range = VK_WHOLE_SIZE;
                    gw[bi].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    gw[bi].dstSet = gg.set;
                    gw[bi].dstBinding = bi;
                    gw[bi].descriptorCount = 1u;
                    gw[bi].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                    gw[bi].pBufferInfo = &gbi[bi];
                }
                vkUpdateDescriptorSets(dev, 4u, gw, 0u, nullptr);
                geometry_gpu.Add(gg);
            }

            scene::GlobalSSBOBufferRegistry *ssbo = gc->GetGlobalSSBOBufferRegistry();
            for (size_t mi = 0; mi < materials.recipes.size(); ++mi)
            {
                const mtl::MaterialRecipe &recipe = materials.recipes[mi];
                const bool standard_opaque = recipe.domain == mtl::MaterialDomain::StandardOpaque;
                const bool standard_advanced = recipe.domain == mtl::MaterialDomain::StandardAdvanced;
                if (!standard_opaque && !standard_advanced)
                {
                    FLogErrorF("[Impostor] unsupported material domain: {}", static_cast<uint32_t>(recipe.domain));
                    if (reason) *reason = ImpostorStatusReason::UnsupportedMaterial;
                    return false;
                }
                mtl::ResolvedMaterialRenderState render_state;
                if (!mtl::TryGetNormalizedRecipeRenderState(recipe, render_state))
                {
                    FLogErrorF("[Impostor] unnormalized material recipe {}", mi);
                    if (reason) *reason = ImpostorStatusReason::ResourceNotReady;
                    return false;
                }
                if (render_state.dither || render_state.pipeline_config.alpha_blend)
                {
                    FLogErrorF("[Impostor] unsupported coverage mode for material {}", mi);
                    if (reason) *reason = ImpostorStatusReason::UnsupportedMaterial;
                    return false;
                }

                MaterialUniforms mu{};
                mu.base_color_factor = glm::vec4(1.0f, 1.0f, 1.0f, 1.0f);
                mu.pbr = glm::vec4(1.0f, 0.0f, 1.0f, 0.04f);
                mu.emissive = glm::vec4(0.0f, 0.0f, 0.0f, 1.0f);
                if (mi >= materials.bindings.size()
                 || !materials.bindings[mi].IsValid() || !ssbo)
                {
                    FLogErrorF("[Impostor] material row unavailable for material {}", mi);
                    if (reason) *reason = ImpostorStatusReason::ResourceNotReady;
                    return false;
                }
                const scene::GlobalSSBOBinding &binding = materials.bindings[mi];
                const scene::ssbo::PBRSurfaceRow *row = nullptr;
                float subsurface_strength = 0.0f;
                if (binding.ssbo_type == scene::GlobalSSBOType::PBRSurface)
                    row = ssbo->GetTypedRow<scene::ssbo::PBRSurfaceRow>(binding.ssbo_type, binding.data_index);
                else if (binding.ssbo_type == scene::GlobalSSBOType::PBRAdvancedSurface)
                {
                    const auto *arow = ssbo->GetTypedRow<scene::ssbo::PBRAdvancedSurfaceRow>(binding.ssbo_type, binding.data_index);
                    if (arow)
                    {
                        const bool has_unsupported = arow->clearcoat != 0.0f || arow->clearcoat_roughness != 0.0f
                            || arow->sheen_roughness != 0.0f || arow->sheen_color != 0u
                            || arow->anisotropy != 0.0f
                            || (arow->subsurface_power != arow->thickness);
                        if (has_unsupported
                         && spec.material_policy != ImpostorMaterialPolicy::ExplicitApproximate)
                        {
                            FLogErrorF("[Impostor] advanced PBR approximation requires explicit_approximate policy in material {}", mi);
                            if (reason) *reason = ImpostorStatusReason::UnsupportedMaterial;
                            return false;
                        }
                        if (has_unsupported)
                        {
                            FLogWarningF("[Impostor] explicit approximate material encoding: version={} material={} clearcoat={} clearcoat_roughness={} sheen_roughness={} sheen_color={} anisotropy={} subsurface_power={} thickness={}",
                                         kImpostorMaterialApproximationVersion, mi,
                                         arow->clearcoat, arow->clearcoat_roughness,
                                         arow->sheen_roughness, arow->sheen_color,
                                         arow->anisotropy, arow->subsurface_power, arow->thickness);
                        }
                        const float raw_sub = arow->subsurface_power > arow->thickness ? arow->subsurface_power : arow->thickness;
                        subsurface_strength = glm::clamp(raw_sub, 0.0f, 1.0f);
                        row = reinterpret_cast<const scene::ssbo::PBRSurfaceRow *>(arow);
                    }
                }
                if (!row)
                {
                    FLogErrorF("[Impostor] material row unavailable for material {}", mi);
                    if (reason) *reason = ImpostorStatusReason::ResourceNotReady;
                    return false;
                }
                mu.base_color_factor = glm::vec4(row->base_color.x, row->base_color.y, row->base_color.z, row->base_color.w);
                mu.pbr = glm::vec4(row->roughness, row->metallic, row->normal_scale, row->fresnel);

                bool texture_failed = false;
                bool found = false;
                ::hgl::render::vulkan::Texture2D *base = FindTexture(recipe, "base_color", texture_failed, found);
                ::hgl::render::vulkan::Texture2D *normal = FindTexture(recipe, "normal", texture_failed, found);
                ::hgl::render::vulkan::Texture2D *orm = FindTexture(recipe, "orm", texture_failed, found);
                ::hgl::render::vulkan::Texture2D *emissive = FindTexture(recipe, "emissive", texture_failed, found);
                ::hgl::render::vulkan::Texture2D *opacity = FindTexture(recipe, "opacity_mask", texture_failed, found);
                ::hgl::render::vulkan::Texture2D *roughness = FindTexture(recipe, "roughness", texture_failed, found);
                ::hgl::render::vulkan::Texture2D *metallic = FindTexture(recipe, "metallic", texture_failed, found);
                ::hgl::render::vulkan::Texture2D *occlusion = FindTexture(recipe, "occlusion", texture_failed, found);
                if (texture_failed)
                {
                    FLogErrorF("[Impostor] material texture unavailable or pending in material {}", mi);
                    if (reason) *reason = ImpostorStatusReason::ResourceNotReady;
                    return false;
                }
                const bool has_normal = normal != nullptr;
                const bool has_orm = orm != nullptr;
                const bool has_emissive = emissive != nullptr;
                const bool has_opacity = opacity != nullptr;
                const bool has_roughness = roughness != nullptr;
                const bool has_metallic = metallic != nullptr;
                const bool has_occlusion = occlusion != nullptr;
                if (!base) base = dummy_white;
                if (!normal) normal = dummy_normal;
                if (!orm) orm = dummy_orm;
                if (!emissive) emissive = dummy_emissive;
                if (!opacity) opacity = dummy_opacity;
                if (!roughness) roughness = dummy_roughness;
                if (!metallic) metallic = dummy_metallic;
                if (!occlusion) occlusion = dummy_occlusion;
                const bool alpha_test = render_state.alpha_test;
                const float cutoff = render_state.alpha_cutoff;
                mu.flags = glm::vec4(cutoff, alpha_test ? 1.0f : 0.0f, has_normal ? 1.0f : 0.0f, has_orm ? 1.0f : 0.0f);
                mu.extra = glm::vec4(has_opacity ? 1.0f : 0.0f,
                                     has_emissive ? 1.0f : 0.0f,
                                     has_normal && IsTwoChannelNormalFormat(normal->GetFormat()) ? 1.0f : 0.0f,
                                     0.0f);
                mu.extra2 = glm::vec4(has_roughness ? 1.0f : 0.0f,
                                      has_metallic ? 1.0f : 0.0f,
                                      has_occlusion ? 1.0f : 0.0f,
                                      subsurface_strength);

                MaterialGpu g{};
                const VkCullModeFlags cull_flags = ::hgl::render::vulkan::ToVkCullMode(render_state.pipeline_config.cull_mode.value);
                if (cull_flags == VK_CULL_MODE_NONE) g.cull_index = 0u;
                else if (cull_flags == VK_CULL_MODE_FRONT_BIT) g.cull_index = 2u;
                else if (cull_flags == VK_CULL_MODE_FRONT_AND_BACK) g.cull_index = 3u;
                else g.cull_index = 1u;

                bool use_clamp_sampler = false;
                if (recipe.has_sampler_names && !recipe.sampler_names.empty())
                {
                    use_clamp_sampler = true;
                    for (const std::string &sname : recipe.sampler_names)
                    {
                        if (sname.find("Clamp") == std::string::npos)
                        {
                            use_clamp_sampler = false;
                            break;
                        }
                    }
                }
                const VkSampler chosen_sampler = use_clamp_sampler ? sampler : material_sampler;
                if (!CreateHostBuffer(dev, memory_properties, sizeof(MaterialUniforms), VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                      g.ubo, g.ubo_memory, &g.mapped))
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }
                mem_copy(*reinterpret_cast<MaterialUniforms *>(g.mapped), mu);
                VkDescriptorSetAllocateInfo mai{};
                mai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
                mai.descriptorPool = descriptor_pool;
                mai.descriptorSetCount = 1u;
                mai.pSetLayouts = &material_layout;
                if (vkAllocateDescriptorSets(dev, &mai, &g.set) != VK_SUCCESS)
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }
                VkDescriptorBufferInfo mbi{ g.ubo, 0u, sizeof(MaterialUniforms) };
                VkWriteDescriptorSet writes[9]{};
                writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[0].dstSet = g.set;
                writes[0].dstBinding = 0u;
                writes[0].descriptorCount = 1u;
                writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
                writes[0].pBufferInfo = &mbi;
                ::hgl::render::vulkan::Texture2D *textures[8] = { base, normal, orm, emissive, opacity, roughness, metallic, occlusion };
                VkDescriptorImageInfo image_infos[8]{};
                for (uint32_t ti = 0u; ti < 8u; ++ti)
                {
                    image_infos[ti].sampler = chosen_sampler;
                    image_infos[ti].imageView = textures[ti]->GetVulkanImageView();
                    image_infos[ti].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    writes[ti + 1u].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    writes[ti + 1u].dstSet = g.set;
                    writes[ti + 1u].dstBinding = ti + 1u;
                    writes[ti + 1u].descriptorCount = 1u;
                    writes[ti + 1u].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                    writes[ti + 1u].pImageInfo = &image_infos[ti];
                }
                vkUpdateDescriptorSets(dev, 9u, writes, 0u, nullptr);
                materials_gpu.Add(g);
            }
            return true;
        }

        bool CreatePipeline(ImpostorStatusReason *reason)
        {
            if (pool && pool->impl_)
            {
                ImpostorCaptureScratchPool::Impl *p = pool->impl_;
                for (int i = 0; i < p->pipelines.GetCount(); ++i)
                {
                    if (p->pipelines[i].mode == spec.mode)
                    {
                        pipeline_layout = p->pipelines[i].layout;
                        vs = p->pipelines[i].vs;
                        fs = p->pipelines[i].fs;
                        for (uint32_t pi = 0u; pi < 4u; ++pi)
                            pipelines[pi] = p->pipelines[i].pipelines[pi];
                        return true;
                    }
                }
            }
            const char *fragment_source = spec.mode == ImpostorMaterialMode::PBRSurface ? kPbrSurfaceFs : kFixedColorFs;
            if (!CompileModule(dev, VK_SHADER_STAGE_VERTEX_BIT, kFixedColorVs, vs)
             || !CompileModule(dev, VK_SHADER_STAGE_FRAGMENT_BIT, fragment_source, fs))
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            const VkPushConstantRange range{ VK_SHADER_STAGE_VERTEX_BIT, 0u, sizeof(PushConstants) };
            const VkDescriptorSetLayout set_layouts[3] = { frame_layout, material_layout, buffer_layout };
            VkPipelineLayoutCreateInfo plci{};
            plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            plci.setLayoutCount = 3u;
            plci.pSetLayouts = set_layouts;
            plci.pushConstantRangeCount = 1u;
            plci.pPushConstantRanges = &range;
            if (vkCreatePipelineLayout(dev, &plci, nullptr, &pipeline_layout) != VK_SUCCESS)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }

            VkPipelineShaderStageCreateInfo stages[2]{};
            stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
            stages[0].module = vs;
            stages[0].pName = "main";
            stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
            stages[1].module = fs;
            stages[1].pName = "main";

            VkPipelineVertexInputStateCreateInfo vi{};
            vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

            VkPipelineInputAssemblyStateCreateInfo ia{};
            ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
            ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

            VkPipelineViewportStateCreateInfo viewport{};
            viewport.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
            viewport.viewportCount = 1u;
            viewport.scissorCount = 1u;

            VkPipelineRasterizationStateCreateInfo rs{};
            rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
            rs.polygonMode = VK_POLYGON_MODE_FILL;
            rs.cullMode = VK_CULL_MODE_NONE;
            rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
            rs.lineWidth = 1.0f;

            VkPipelineMultisampleStateCreateInfo ms{};
            ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
            ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

            VkPipelineDepthStencilStateCreateInfo ds{};
            ds.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;
            ds.depthTestEnable = VK_TRUE;
            ds.depthWriteEnable = VK_TRUE;
            ds.depthCompareOp = VK_COMPARE_OP_LESS;

            VkPipelineColorBlendAttachmentState cba[5]{};
            for (uint32_t i = 0u; i < color_attachment_count; ++i)
            {
                cba[i].blendEnable = VK_FALSE;
                cba[i].colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
            }
            VkPipelineColorBlendStateCreateInfo cb{};
            cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
            cb.attachmentCount = color_attachment_count;
            cb.pAttachments = cba;

            const VkDynamicState dyn[] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
            VkPipelineDynamicStateCreateInfo dy{};
            dy.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
            dy.dynamicStateCount = 2u;
            dy.pDynamicStates = dyn;

            const VkFormat color_formats[5] = { PF_RGBA8UN, PF_RGBA8UN, PF_RGBA8UN, PF_RGBA8UN, PF_RGBA8UN };
            VkPipelineRenderingCreateInfo rci{};
            rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
            rci.colorAttachmentCount = color_attachment_count;
            rci.pColorAttachmentFormats = color_formats;
            rci.depthAttachmentFormat = VK_FORMAT_D32_SFLOAT;

            VkGraphicsPipelineCreateInfo pci{};
            pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
            pci.pNext = &rci;
            pci.stageCount = 2u;
            pci.pStages = stages;
            pci.pVertexInputState = &vi;
            pci.pInputAssemblyState = &ia;
            pci.pViewportState = &viewport;
            pci.pRasterizationState = &rs;
            pci.pMultisampleState = &ms;
            pci.pDepthStencilState = &ds;
            pci.pColorBlendState = &cb;
            pci.pDynamicState = &dy;
            pci.layout = pipeline_layout;
            static const VkCullModeFlags kCullModes[4] = {
                VK_CULL_MODE_NONE,
                VK_CULL_MODE_BACK_BIT,
                VK_CULL_MODE_FRONT_BIT,
                VK_CULL_MODE_FRONT_AND_BACK,
            };
            for (uint32_t pi = 0u; pi < 4u; ++pi)
            {
                rs.cullMode = kCullModes[pi];
                if (vkCreateGraphicsPipelines(dev, VK_NULL_HANDLE, 1u, &pci, nullptr, &pipelines[pi]) != VK_SUCCESS)
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }
            }
            if (pool && pool->impl_)
            {
                ImpostorCaptureScratchPool::Impl::PipelineSlot slot{};
                slot.mode = spec.mode;
                slot.layout = pipeline_layout;
                slot.vs = vs;
                slot.fs = fs;
                for (uint32_t pi = 0u; pi < 4u; ++pi)
                    slot.pipelines[pi] = pipelines[pi];
                pool->impl_->pipelines.Add(slot);
            }
            return true;
        }

        bool CreateTarget(ImpostorStatusReason *reason)
        {
            if (pool && pool->impl_)
            {
                ImpostorCaptureScratchPool::Impl *p = pool->impl_;
                for (int i = 0; i < p->targets.GetCount(); ++i)
                {
                    auto *slot = p->targets[i];
                    if (slot->lease_owner == nullptr
                     && slot->width == spec.width && slot->height == spec.height && slot->color_count == color_attachment_count)
                    {
                        slot->lease_owner = this;
                        leased_target = slot;
                        ++p->active_leases;
                        rt = slot->rt.get();
                        return rt != nullptr;
                    }
                }
            }
            scene::RenderTargetDesc desc;
            desc.kind = scene::RenderTargetKind::Offscreen;
            desc.name = AnsiString("ImpostorCapture_") + AnsiString::numberOf(++g_target_counter);
            desc.width = spec.width;
            desc.height = spec.height;
            desc.has_color = true;
            desc.has_depth = true;
            desc.depth_format = VK_FORMAT_D32_SFLOAT;
            desc.color_formats.Reserve(static_cast<int>(color_attachment_count));
            for (uint32_t i = 0u; i < color_attachment_count; ++i)
                desc.color_formats.Add(PF_RGBA8UN);
            desc.slot_count = 1u;
            desc.clear_color = Color4f(0.0f, 0.0f, 0.0f, 0.0f);
            scene::RenderTargetOwnership created = rtm->Create(desc);
            if (!created.get() || created->GetColorCount() != color_attachment_count || !created->hasDepth() || !created->GetDepthTexture())
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            if (pool && pool->impl_)
            {
                auto *slot = pool->impl_->targets.Create();
                slot->width = spec.width;
                slot->height = spec.height;
                slot->color_count = color_attachment_count;
                slot->lease_owner = this;
                slot->rt = static_cast<scene::RenderTargetOwnership &&>(created);
                leased_target = slot;
                ++pool->impl_->active_leases;
                rt = slot->rt.get();
            }
            else
            {
                owned_rt = static_cast<scene::RenderTargetOwnership &&>(created);
                rt = owned_rt.get();
            }
            return true;
        }

        bool CreateGpuConvertResources(ImpostorStatusReason *reason)
        {
            if (!device || !dev || !rt)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            // 转换描述符集与命令缓冲是可变的逐次执行状态，不能由多个活跃捕获器共享。

            VkDescriptorSetLayoutBinding bindings[12]{};
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                bindings[i].binding = i;
                bindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                bindings[i].descriptorCount = 1u;
                bindings[i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                bindings[6u + i].binding = 6u + i;
                bindings[6u + i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                bindings[6u + i].descriptorCount = 1u;
                bindings[6u + i].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
            }
            VkDescriptorSetLayoutCreateInfo slci{};
            slci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
            slci.bindingCount = 12u;
            slci.pBindings = bindings;
            if (vkCreateDescriptorSetLayout(dev, &slci, nullptr, &convert_set_layout) != VK_SUCCESS)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }

            VkDescriptorPoolSize sizes[2]{};
            sizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            sizes[0].descriptorCount = 6u;
            sizes[1].type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
            sizes[1].descriptorCount = 6u;
            VkDescriptorPoolCreateInfo pool_ci{};
            pool_ci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
            pool_ci.maxSets = 1u;
            pool_ci.poolSizeCount = 2u;
            pool_ci.pPoolSizes = sizes;
            if (vkCreateDescriptorPool(dev, &pool_ci, nullptr, &convert_pool) != VK_SUCCESS)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            VkDescriptorSetAllocateInfo set_ai{};
            set_ai.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            set_ai.descriptorPool = convert_pool;
            set_ai.descriptorSetCount = 1u;
            set_ai.pSetLayouts = &convert_set_layout;
            if (vkAllocateDescriptorSets(dev, &set_ai, &convert_set) != VK_SUCCESS)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }

            VkShaderModule convert_cs = VK_NULL_HANDLE;
            if (!CompileModule(dev, VK_SHADER_STAGE_COMPUTE_BIT, kGpuConvertCs, convert_cs))
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            const VkPushConstantRange pc_range{ VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(GpuConvertPush) };
            VkPipelineLayoutCreateInfo plci{};
            plci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
            plci.setLayoutCount = 1u;
            plci.pSetLayouts = &convert_set_layout;
            plci.pushConstantRangeCount = 1u;
            plci.pPushConstantRanges = &pc_range;
            const VkResult layout_result = vkCreatePipelineLayout(dev, &plci, nullptr, &convert_layout);
            if (layout_result != VK_SUCCESS)
            {
                vkDestroyShaderModule(dev, convert_cs, nullptr);
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }

            VkPipelineShaderStageCreateInfo stage{};
            stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
            stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
            stage.module = convert_cs;
            stage.pName = "main";
            VkComputePipelineCreateInfo pipeline_ci{};
            pipeline_ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
            pipeline_ci.stage = stage;
            pipeline_ci.layout = convert_layout;
            const VkResult pipeline_result = vkCreateComputePipelines(
                dev, VK_NULL_HANDLE, 1u, &pipeline_ci, nullptr, &convert_pipeline);
            vkDestroyShaderModule(dev, convert_cs, nullptr);
            if (pipeline_result != VK_SUCCESS)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }

            owned_convert_cmd = device->CreateComputeCommandBuffer(
                ::hgl::render::vulkan::ObjectNameBuilder("ImpostorCaptureConvert"));
            owned_convert_queue = device->CreateQueue(
                ::hgl::render::vulkan::ObjectNameBuilder("ImpostorCaptureConvertQueue"), 1u);
            if (!owned_convert_cmd || !owned_convert_queue)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            convert_cmd = owned_convert_cmd;
            convert_queue = owned_convert_queue;
            return true;
        }

        bool Initialize(const ImpostorGenerateSpec &new_spec, const AnsiString &model_uri, ImpostorStatusReason *reason)
        {
            if (pool_context_mismatch)
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (!gc || !device || !rtm || !tm || !dev)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            spec = new_spec;
            if (spec.schema != kImpostorSpecSchema || spec.width == 0u || spec.height == 0u
             || spec.width > 4096u || spec.height > 4096u
             || !ValidateSpecChannelFormats(spec)
             || !hgl::math::IsFiniteValue(spec.alpha_cutoff))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (spec.mode != ImpostorMaterialMode::FixedColor && spec.mode != ImpostorMaterialMode::PBRSurface)
            {
                if (reason) *reason = ImpostorStatusReason::UnsupportedMaterial;
                return false;
            }
            color_attachment_count = spec.mode == ImpostorMaterialMode::PBRSurface ? 5u : 1u;
            if (!BuildImpostorViewLayout(spec.views, layout))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            spec.model_uri = model_uri;
            if (!LoadModelAndMaterials(reason))
                return false;
            if (!CreateMaterialResources(reason) || !CreatePipeline(reason) || !CreateTarget(reason)
             || !CreateGpuConvertResources(reason))
            {
                DestroyGpu();
                return false;
            }
            initialized = true;
            return true;
        }

        bool InitializeFromProxies(const ImpostorGenerateSpec &new_spec,
                                   const ImpostorCaptureProxy * const *proxies,
                                   const uint32_t proxy_count,
                                   ImpostorStatusReason *reason)
        {
            if (pool_context_mismatch)
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (!gc || !device || !rtm || !tm || !dev)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            spec = new_spec;
            if (spec.schema != kImpostorSpecSchema || spec.width == 0u || spec.height == 0u
             || spec.width > 4096u || spec.height > 4096u
             || !ValidateSpecChannelFormats(spec)
             || !hgl::math::IsFiniteValue(spec.alpha_cutoff))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (spec.mode != ImpostorMaterialMode::FixedColor && spec.mode != ImpostorMaterialMode::PBRSurface)
            {
                if (reason) *reason = ImpostorStatusReason::UnsupportedMaterial;
                return false;
            }
            color_attachment_count = spec.mode == ImpostorMaterialMode::PBRSurface ? 5u : 1u;
            if (!BuildImpostorViewLayout(spec.views, layout))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (!SetupFromProxies(proxies, proxy_count, reason))
                return false;
            if (!CreateMaterialResources(reason) || !CreatePipeline(reason) || !CreateTarget(reason)
             || !CreateGpuConvertResources(reason))
            {
                DestroyGpu();
                return false;
            }
            initialized = true;
            return true;
        }

        bool RenderView(const uint32_t layer, const ImpostorViewFraming &f, ImpostorStatusReason *reason,
                        const bool wait_for_render = true)
        {
            if (!initialized || !rt || layer >= static_cast<uint32_t>(layout.views.GetCount()))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            const ImpostorCaptureView &view = layout.views[layer];
            FrameUniforms fu{};
            fu.center = glm::vec4(f.center, 0.0f);
            fu.right_half = glm::vec4(view.right, f.half_extent);
            fu.up_min = glm::vec4(view.up, f.depth_min);
            fu.dir_max = glm::vec4(view.direction, f.depth_max);
            glm::vec3 ld(spec.light_direction[0], spec.light_direction[1], spec.light_direction[2]);
            if (glm::length(ld) < 1.0e-6f) ld = glm::vec3(0.0f, 0.0f, 1.0f);
            fu.light_dir = glm::vec4(glm::normalize(ld), 0.0f);
            fu.light_color = glm::vec4(spec.light_color[0], spec.light_color[1], spec.light_color[2], 1.0f);
            fu.ambient = glm::vec4(spec.ambient_color[0], spec.ambient_color[1], spec.ambient_color[2], 1.0f);
            mem_copy(*frame_mapped, fu);

            ::hgl::render::vulkan::RenderCmdBuffer *cmd = rt->BeginRender();
            if (!cmd)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            ValueArray<VkBuffer> copied_buffers;
            auto flush_owner = [&](::hgl::render::vulkan::BufferOwner *owner)
            {
                if (!owner) return;
                ::hgl::render::vulkan::GPUBuffer *gpu = owner->GetGPUBuffer();
                if (!gpu || !gpu->IsDirty()) return;
                gpu->CopyToDevice(*cmd);
                copied_buffers.Add(gpu->GetVkDeviceBuffer());
            };
            for (int gi = 0; gi < geometries_unique.GetCount(); ++gi)
            {
                scene::Geometry *geo = geometries_unique[gi];
                flush_owner(geo->GetVertexAttribBuffer(::hgl::render::VertexSemantic::Position));
                flush_owner(geo->GetVertexAttribBuffer(::hgl::render::VertexSemantic::Normal));
                flush_owner(geo->GetVertexAttribBuffer(::hgl::render::VertexSemantic::TexCoord));
                flush_owner(geo->GetIBO());
            }
            if (copied_buffers.GetCount() > 0u)
            {
                ValueArray<VkBufferMemoryBarrier2> barriers;
                barriers.Resize(copied_buffers.GetCount());
                for (int bi = 0; bi < copied_buffers.GetCount(); ++bi)
                {
                    VkBufferMemoryBarrier2 &b = barriers[bi];
                    b = {};
                    b.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
                    b.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
                    b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
                    b.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT;
                    b.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT;
                    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                    b.buffer = copied_buffers[bi];
                    b.offset = 0u;
                    b.size = VK_WHOLE_SIZE;
                }
                VkDependencyInfo dep{};
                dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
                dep.bufferMemoryBarrierCount = static_cast<uint32_t>(barriers.GetCount());
                dep.pBufferMemoryBarriers = barriers.GetData();
                vkCmdPipelineBarrier2(*cmd, &dep);
            }
            for (uint32_t ci = 0u; ci < color_attachment_count; ++ci)
            {
                const bool material_target = spec.mode == ImpostorMaterialMode::PBRSurface && ci == 3u;
                cmd->SetClearColor(ci, Color4f(0.0f, 0.0f, 0.0f, material_target ? 1.0f : 0.0f));
            }
            ::hgl::render::vulkan::RenderPassOptions opts;
            opts.bind_color = true;
            opts.bind_depth = true;
            opts.load_color = false;
            opts.load_depth = false;
            opts.clear_depth_value = 1.0f;
            if (!cmd->BeginRendering(rt, &opts))
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }

            uint32_t bound_cull_index = UINT32_MAX;
            vkCmdBindDescriptorSets(*cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0u, 1u, &frame_set, 0u, nullptr);

            for (int di = 0; di < draw_items.GetCount(); ++di)
            {
                const DrawItem &item = draw_items[di];
                scene::Geometry *geo = item.geometry;
                if (!geo || geo->GetIndexCount() == 0u || !geo->GetIBO())
                    continue;
                int32_t mat_index = item.material_index;
                if (mat_index < 0 || mat_index >= materials_gpu.GetCount())
                    mat_index = 0;
                if (mat_index >= materials_gpu.GetCount())
                    continue;

                const ::hgl::render::vulkan::IndexBuffer *ibo = geo->GetIBO();
                if (!ibo || ibo->GetStride() == 0u)
                    continue;
                VkDescriptorSet gset = VK_NULL_HANDLE;
                for (int gi = 0; gi < geometry_gpu.GetCount(); ++gi)
                    if (geometry_gpu[gi].geometry == geo) { gset = geometry_gpu[gi].set; break; }
                if (!gset)
                    continue;
                const uint32_t cull_idx = materials_gpu[mat_index].cull_index < 4u
                    ? materials_gpu[mat_index].cull_index : 1u;
                if (bound_cull_index != cull_idx)
                {
                    vkCmdBindPipeline(*cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines[cull_idx]);
                    bound_cull_index = cull_idx;
                }
                PushConstants push{};
                const float *matrix_elements = reinterpret_cast<const float *>(&item.world_matrix);
                mem_copy(push.m, matrix_elements, 16u);
                push.first_index = geo->GetFirstIndex();
                push.vertex_offset = static_cast<uint32_t>(geo->GetVertexOffset());
                push.index_stride = ibo->GetStride();
                vkCmdPushConstants(*cmd, pipeline_layout, VK_SHADER_STAGE_VERTEX_BIT, 0u, sizeof(push), &push);
                const VkDescriptorSet mset = materials_gpu[mat_index].set;
                vkCmdBindDescriptorSets(*cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 1u, 1u, &mset, 0u, nullptr);
                vkCmdBindDescriptorSets(*cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 2u, 1u, &gset, 0u, nullptr);
                vkCmdDraw(*cmd, geo->GetIndexCount(), 1u, 0u, 0u);
            }

            cmd->EndRenderingPresent(rt);
            rt->EndRender();
            const ::hgl::render::vulkan::SubmitResult sub = rt->SubmitDetailed();
            if (!sub.IsSubmitted() || (wait_for_render && !rt->WaitQueue()))
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            return true;
        }

        void DestroyOutputBuffers(::hgl::render::vulkan::Buffer *buffers[6])
        {
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                if (buffers[i])
                {
                    ::hgl::render::vulkan::BufferLifecycleAccess::Destroy(buffers[i]);
                    buffers[i] = nullptr;
                }
            }
        }

        bool GpuConvertAndPublish(const uint32_t layer,
                                  ::hgl::render::vulkan::Texture2DArray *const *out_channels,
                                  ImpostorStatusReason *reason)
        {
            if (!initialized || !out_channels || !convert_cmd || !convert_queue
             || !convert_pipeline || !convert_set || !rt || !sampler)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            if (!ValidateSpecChannelFormats(spec))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }

            const ImpostorChannel color_channels[5] = {
                ImpostorChannel::ShadedColor,
                ImpostorChannel::BaseColor,
                ImpostorChannel::Normal,
                ImpostorChannel::Material,
                ImpostorChannel::Emissive,
            };
            const uint32_t required_color_count = color_attachment_count;
            const bool has_depth = spec.depth == ImpostorDepthEncoding::Unorm8;
            const uint32_t view_count = static_cast<uint32_t>(layout.views.GetCount());

            ::hgl::render::vulkan::Texture2DArray *channel_ptrs[6] = {};
            for (uint32_t ci = 0u; ci < required_color_count; ++ci)
            {
                const ImpostorChannel ch = color_channels[ci];
                const uint32_t idx = static_cast<uint32_t>(ch);
                const VkFormat out_format = GetOutputVkFormat(spec.GetChannelFormat(ch));
                ::hgl::render::vulkan::Texture2DArray *tex = out_channels[idx];
                if (!tex || tex->GetWidth() != spec.width || tex->GetHeight() != spec.height
                 || tex->GetLayer() != view_count || tex->GetMipLevel() == 0u
                 || tex->GetFormat() != out_format)
                {
                    if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                    return false;
                }
                channel_ptrs[idx] = tex;
            }
            if (has_depth)
            {
                const uint32_t idx = static_cast<uint32_t>(ImpostorChannel::Depth);
                const VkFormat depth_format = GetOutputVkFormat(spec.GetChannelFormat(ImpostorChannel::Depth));
                ::hgl::render::vulkan::Texture2DArray *tex = out_channels[idx];
                if (!tex || tex->GetWidth() != spec.width || tex->GetHeight() != spec.height
                 || tex->GetLayer() != view_count || tex->GetMipLevel() == 0u
                 || tex->GetFormat() != depth_format)
                {
                    if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                    return false;
                }
                channel_ptrs[idx] = tex;
            }

            ::hgl::render::vulkan::Buffer *buffers[6] = {};
            const VkBufferUsageFlags buffer_usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT
                                                 | VK_BUFFER_USAGE_TRANSFER_SRC_BIT
                                                 | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
            for (uint32_t ci = 0u; ci < 6u; ++ci)
            {
                const ImpostorChannel ch = ci < 5u ? color_channels[ci] : ImpostorChannel::Depth;
                const uint32_t idx = static_cast<uint32_t>(ch);
                const bool enabled = (ci < required_color_count) || (ci == 5u && has_depth);
                if (!enabled)
                    continue;
                const VkDeviceSize channel_bytes = static_cast<VkDeviceSize>(spec.width) * spec.height
                                                 * GetImpostorOutputBytesPerPixel(spec.GetChannelFormat(ch));
                buffers[idx] = device->CreateBuffer(
                    ::hgl::render::vulkan::ObjectNameBuilder("ImpostorConvertOut"), buffer_usage,
                    channel_bytes, channel_bytes, nullptr,
                    ::hgl::render::vulkan::BufferAllocPolicy::GPUOnly);
                if (!buffers[idx])
                {
                    DestroyOutputBuffers(buffers);
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }
            }

            ::hgl::render::vulkan::Texture2D *rt_color0 = rt->GetColorTexture(0);
            ::hgl::render::vulkan::Texture2D *rt_depth = rt->GetDepthTexture();
            if (!rt_color0 || !buffers[0])
            {
                DestroyOutputBuffers(buffers);
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }

            VkDescriptorImageInfo image_infos[6]{};
            for (uint32_t i = 0u; i < 5u; ++i)
            {
                ::hgl::render::vulkan::Texture2D *tex = i < color_attachment_count ? rt->GetColorTexture(static_cast<int>(i)) : rt_color0;
                if (!tex)
                    tex = rt_color0;
                image_infos[i].sampler = sampler;
                image_infos[i].imageView = tex->GetVulkanImageView();
                image_infos[i].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            image_infos[5].sampler = sampler;
            image_infos[5].imageView = rt_depth ? rt_depth->GetVulkanImageView() : rt_color0->GetVulkanImageView();
            image_infos[5].imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;

            VkDescriptorBufferInfo buffer_infos[6]{};
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                ::hgl::render::vulkan::Buffer *buf = buffers[i] ? buffers[i] : buffers[0];
                buffer_infos[i].buffer = buf->GetBuffer();
                buffer_infos[i].offset = 0u;
                buffer_infos[i].range = buf->GetBufferSize();
            }
            VkWriteDescriptorSet writes[12]{};
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[i].dstSet = convert_set;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1u;
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[i].pImageInfo = &image_infos[i];
            }
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                writes[6u + i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[6u + i].dstSet = convert_set;
                writes[6u + i].dstBinding = 6u + i;
                writes[6u + i].descriptorCount = 1u;
                writes[6u + i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
                writes[6u + i].pBufferInfo = &buffer_infos[i];
            }
            vkUpdateDescriptorSets(dev, 12u, writes, 0u, nullptr);

            if (!convert_cmd->Begin())
            {
                DestroyOutputBuffers(buffers);
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            auto barrier_rt_texture = [&](::hgl::render::vulkan::Texture2D *tex)
            {
                if (!tex) return;
                VkImageSubresourceRange range{ tex->GetAspect(), 0u, 1u, 0u, 1u };
                convert_cmd->ImageMemoryBarrier2(
                    tex->GetImage(),
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                    VK_ACCESS_2_SHADER_READ_BIT,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    range);
            };
            for (uint32_t ci = 0u; ci < color_attachment_count; ++ci)
                barrier_rt_texture(rt->GetColorTexture(static_cast<int>(ci)));
            barrier_rt_texture(rt_depth);

            const VkCommandBuffer vk_cmd = static_cast<VkCommandBuffer>(*convert_cmd);
            vkCmdBindPipeline(vk_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, convert_pipeline);
            vkCmdBindDescriptorSets(vk_cmd, VK_PIPELINE_BIND_POINT_COMPUTE, convert_layout,
                                    0u, 1u, &convert_set, 0u, nullptr);
            GpuConvertPush push{};
            push.width = spec.width;
            push.height = spec.height;
            push.color_count = required_color_count;
            push.flags = has_depth ? 2u : 0u;
            push.fmt0123[0] = static_cast<uint32_t>(spec.GetChannelFormat(ImpostorChannel::ShadedColor));
            push.fmt0123[1] = static_cast<uint32_t>(spec.GetChannelFormat(ImpostorChannel::BaseColor));
            push.fmt0123[2] = static_cast<uint32_t>(spec.GetChannelFormat(ImpostorChannel::Normal));
            push.fmt0123[3] = static_cast<uint32_t>(spec.GetChannelFormat(ImpostorChannel::Material));
            push.fmt45[0] = static_cast<uint32_t>(spec.GetChannelFormat(ImpostorChannel::Emissive));
            push.fmt45[1] = static_cast<uint32_t>(spec.GetChannelFormat(ImpostorChannel::Depth));
            vkCmdPushConstants(vk_cmd, convert_layout, VK_SHADER_STAGE_COMPUTE_BIT,
                               0u, sizeof(push), &push);
            const uint32_t quads_x = (spec.width + 3u) / 4u;
            const uint32_t groups_x = (quads_x + 7u) / 8u;
            const uint32_t groups_y = (spec.height + 7u) / 8u;
            convert_cmd->Dispatch(groups_x, groups_y, 1u);
            for (uint32_t i = 0u; i < 6u; ++i)
            {
                if (!buffers[i])
                    continue;
                convert_cmd->BufferMemoryBarrier2(
                    buffers[i]->GetBuffer(),
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                    VK_ACCESS_2_SHADER_WRITE_BIT,
                    VK_ACCESS_2_TRANSFER_READ_BIT);
            }
            if (!convert_cmd->End())
            {
                DestroyOutputBuffers(buffers);
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            ::hgl::render::vulkan::GpuSubmissionToken token{};
            if (!convert_queue->Submit(convert_cmd, nullptr, 0, nullptr, 0, &token)
             || !convert_queue->WaitLastSubmitFence())
            {
                DestroyOutputBuffers(buffers);
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }

            RectScope2ui scope;
            scope.Width = spec.width;
            scope.Height = spec.height;
            bool ok = true;
            for (uint32_t ci = 0u; ci < 6u; ++ci)
            {
                if (!buffers[ci] || !channel_ptrs[ci])
                    continue;
                if (!tm->ChangeTexture2DArray(channel_ptrs[ci], buffers[ci], scope, layer, 1u,
                        VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT))
                {
                    ok = false;
                    break;
                }
                channel_ptrs[ci]->SetImageLayout(VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
            }
            // ChangeTexture2DArray submits asynchronous copies on the texture queue.
            // Source buffers must stay alive until every queued copy has completed.
            const bool queue_ok = tm->WaitTextureQueue();
            DestroyOutputBuffers(buffers);
            if (!ok || !queue_ok)
            {
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return false;
            }
            return true;
        }

        bool StartCaptureViewToTextures(const uint32_t layer,
                                        ::hgl::render::vulkan::Texture2DArray *const *out_channels,
                                        ImpostorStatusReason *reason)
        {
            if (async_render_pending)
            {
                if (reason) *reason = ImpostorStatusReason::ResourceNotReady;
                return false;
            }
            if (!initialized || !out_channels || layer >= static_cast<uint32_t>(layout.views.GetCount()))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            ImpostorViewFraming f;
            if (!ComputeImpostorViewFraming(layout.views[layer], bounds, f))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (!RenderView(layer, f, reason, false))
                return false;
            async_render_layer = layer;
            for (uint32_t i = 0u; i < 6u; ++i)
                async_render_channels[i] = out_channels[i];
            async_render_pending = true;
            return true;
        }

        ImpostorCaptureRenderer::AsyncPollStatus PollCaptureViewToTextures(ImpostorStatusReason *reason)
        {
            if (!async_render_pending)
            {
                if (reason) *reason = ImpostorStatusReason::None;
                return ImpostorCaptureRenderer::AsyncPollStatus::Ready;
            }
            ::hgl::render::vulkan::Queue *render_queue = rt ? rt->GetQueue() : nullptr;
            if (!render_queue || !rt->HasValidQueueSubmission())
            {
                async_render_pending = false;
                if (reason) *reason = ImpostorStatusReason::GpuFailed;
                return ImpostorCaptureRenderer::AsyncPollStatus::Failed;
            }
            if (!render_queue->IsSubmissionComplete(rt->GetLastQueueSubmission()))
                return ImpostorCaptureRenderer::AsyncPollStatus::Pending;

            async_render_pending = false;
            // Texture-array publication still uses TextureManager's synchronously
            // fenced transfer path; report it as the explicit conversion fallback.
            if (!GpuConvertAndPublish(async_render_layer, async_render_channels, reason))
                return ImpostorCaptureRenderer::AsyncPollStatus::Failed;
            return ImpostorCaptureRenderer::AsyncPollStatus::Ready;
        }

        bool CaptureViewToTextures(const uint32_t layer,
                                   ::hgl::render::vulkan::Texture2DArray *const *out_channels,
                                   ImpostorStatusReason *reason)
        {
            if (!initialized || !out_channels || layer >= static_cast<uint32_t>(layout.views.GetCount()))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            ImpostorViewFraming f;
            if (!ComputeImpostorViewFraming(layout.views[layer], bounds, f))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (!RenderView(layer, f, reason))
                return false;
            return GpuConvertAndPublish(layer, out_channels, reason);
        }

        bool CaptureView(const uint32_t layer, ImpostorCaptureData &data, ImpostorStatusReason *reason)
        {
            if (!initialized || layer >= static_cast<uint32_t>(layout.views.GetCount())
             || data.layout.views.GetCount() != layout.views.GetCount()
             || data.spec.mode != spec.mode || data.spec.depth != spec.depth
             || data.spec.width != spec.width || data.spec.height != spec.height)
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            if (data.framings.GetCount() != layout.views.GetCount())
            {
                data.framings.Clear();
                data.framings.Reserve(layout.views.GetCount());
                for (int i = 0; i < layout.views.GetCount(); ++i)
                {
                    ImpostorViewFraming f;
                    if (!ComputeImpostorViewFraming(layout.views[i], bounds, f))
                    {
                        if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                        return false;
                    }
                    data.framings.Add(f);
                }
            }
            ImpostorChannelImage *shaded = data.GetChannel(ImpostorChannel::ShadedColor, layer);
            if (!shaded || !shaded->IsValid() || shaded->width != spec.width || shaded->height != spec.height)
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            ImpostorChannelImage *depth_img = data.GetChannel(ImpostorChannel::Depth, layer);
            if (spec.depth == ImpostorDepthEncoding::Unorm8 &&
                (!depth_img || !depth_img->IsValid() || depth_img->width != spec.width || depth_img->height != spec.height))
            {
                if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            const ImpostorChannel color_channels[5] = {
                ImpostorChannel::ShadedColor,
                ImpostorChannel::BaseColor,
                ImpostorChannel::Normal,
                ImpostorChannel::Material,
                ImpostorChannel::Emissive,
            };
            for (uint32_t ci = 1u; ci < color_attachment_count; ++ci)
            {
                ImpostorChannelImage *img = data.GetChannel(color_channels[ci], layer);
                if (!img || !img->IsValid() || img->width != spec.width || img->height != spec.height)
                {
                    if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                    return false;
                }
            }
            if (!RenderView(layer, data.framings[layer], reason))
                return false;

            ValueArray<uint8_t> shaded_pixels;
            ::hgl::render::vulkan::TextureReadbackInfo shaded_info;
            for (uint32_t ci = 0u; ci < color_attachment_count; ++ci)
            {
                ImpostorChannelImage *target = data.GetChannel(color_channels[ci], layer);
                if (!target)
                {
                    if (reason) *reason = ImpostorStatusReason::InvalidSpec;
                    return false;
                }
                ValueArray<uint8_t> pixels;
                ::hgl::render::vulkan::TextureReadbackInfo info;
                if (!::hgl::render::vulkan::ReadbackColorTarget(rt, pixels, ci, &info) || !info.valid
                 || info.width != spec.width || info.height != spec.height || info.pixel_size != 4u
                 || pixels.GetCount() < static_cast<int>(info.row_pitch * info.height))
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }
                mem_copy<uint8_t>(target->rgba.GetData(), pixels.GetData(), static_cast<size_t>(info.row_pitch) * info.height);
                if (ci == 0u)
                {
                    shaded_pixels = pixels;
                    shaded_info = info;
                }
            }

            if (depth_img)
            {
                ValueArray<uint8_t> depth_pixels;
                ::hgl::render::vulkan::TextureReadbackInfo dinfo;
                if (!::hgl::render::vulkan::ReadbackDepthTarget(rt, depth_pixels, &dinfo) || !dinfo.valid
                 || dinfo.width != spec.width || dinfo.height != spec.height || dinfo.pixel_size != 4u
                 || depth_pixels.GetCount() < static_cast<int>(dinfo.row_pitch * dinfo.height))
                {
                    if (reason) *reason = ImpostorStatusReason::GpuFailed;
                    return false;
                }
                const uint32_t w = spec.width;
                const uint32_t h = spec.height;
                for (uint32_t y = 0u; y < h; ++y)
                {
                    const uint8_t *color_row = shaded_pixels.GetData() + static_cast<size_t>(y) * shaded_info.row_pitch;
                    const uint8_t *depth_row = depth_pixels.GetData() + static_cast<size_t>(y) * dinfo.row_pitch;
                    uint8_t *dst_row = depth_img->rgba.GetData() + static_cast<size_t>(y) * w * 4u;
                    for (uint32_t x = 0u; x < w; ++x)
                    {
                        uint8_t *dst = dst_row + static_cast<size_t>(x) * 4u;
                        dst[0] = 0u;
                        dst[1] = 0u;
                        dst[2] = 0u;
                        dst[3] = 255u;
                        if (color_row[static_cast<size_t>(x) * 4u + 3u] == 0u)
                            continue;
                        float d = 0.0f;
                        mem_copy(d, *reinterpret_cast<const float *>(depth_row + static_cast<size_t>(x) * 4u));
                        if (!hgl::math::IsFiniteValue(d)) d = 0.0f;
                        if (d <= 0.0f) dst[0] = 0u;
                        else if (d >= 1.0f) dst[0] = 255u;
                        else dst[0] = static_cast<uint8_t>(d * 255.0f + 0.5f);
                        dst[1] = 255u;
                    }
                }
            }
            return true;
        }
    };

    ImpostorCaptureRenderer::ImpostorCaptureRenderer(GraphicsContext *gc, ImpostorCaptureScratchPool *pool)
        : impl_(new Impl())
    {
        impl_->gc = gc;
        impl_->pool = nullptr;
        if (pool)
        {
            if (pool->impl_ && pool->impl_->gc == gc)
                impl_->pool = pool;
            else
                impl_->pool_context_mismatch = true;
        }
        if (gc)
        {
            impl_->device = gc->GetDevice();
            impl_->rtm = gc->GetRenderTargetManager();
            impl_->tm = gc->GetTextureManager();
        }
        if (impl_->device)
        {
            impl_->dev = impl_->device->GetDevice();
            vkGetPhysicalDeviceMemoryProperties(impl_->device->GetPhyDevice()->GetVulkanDevice(), &impl_->memory_properties);
        }
    }

    ImpostorCaptureRenderer::~ImpostorCaptureRenderer()
    {
        if (impl_ && impl_->initialized)
            impl_->DestroyGpu();
    }

    bool ImpostorCaptureRenderer::Initialize(const ImpostorGenerateSpec &spec, const AnsiString &model_uri, ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        return impl_ && impl_->Initialize(spec, model_uri, out_reason);
    }

    bool ImpostorCaptureRenderer::InitializeFromProxies(const ImpostorGenerateSpec &spec,
                                                        const ImpostorCaptureProxy *proxies,
                                                        const uint32_t proxy_count,
                                                        ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        if (!impl_ || !proxies || proxy_count == 0u)
        {
            if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }
        ValueArray<const ImpostorCaptureProxy *> ptrs;
        ptrs.Reserve(static_cast<int>(proxy_count));
        for (uint32_t i = 0u; i < proxy_count; ++i)
            ptrs.Add(&proxies[i]);
        return impl_->InitializeFromProxies(spec, ptrs.GetData(), proxy_count, out_reason);
    }

    bool ImpostorCaptureRenderer::InitializeFromProxies(const ImpostorGenerateSpec &spec,
                                                        const ManagedArray<ImpostorCaptureProxy> &proxies,
                                                        ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        if (!impl_ || proxies.GetCount() <= 0)
        {
            if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }
        return impl_->InitializeFromProxies(spec, proxies.GetData(),
                                            static_cast<uint32_t>(proxies.GetCount()), out_reason);
    }

    bool ImpostorCaptureRenderer::IsInitialized() const
    {
        return impl_ && impl_->initialized;
    }

    int ImpostorCaptureRenderer::GetViewCount() const
    {
        return impl_ ? impl_->layout.views.GetCount() : 0;
    }

    bool ImpostorCaptureRenderer::GetView(const uint32_t layer, ImpostorCaptureView &out) const
    {
        if (!impl_ || layer >= static_cast<uint32_t>(impl_->layout.views.GetCount()))
            return false;
        out = impl_->layout.views[layer];
        return true;
    }

    bool ImpostorCaptureRenderer::GetFraming(const uint32_t layer, ImpostorViewFraming &out) const
    {
        if (!impl_ || layer >= static_cast<uint32_t>(impl_->layout.views.GetCount()))
            return false;
        return ComputeImpostorViewFraming(impl_->layout.views[layer], impl_->bounds, out);
    }

    const ImpostorBounds &ImpostorCaptureRenderer::GetBounds() const
    {
        return impl_->bounds;
    }

    const AnsiString &ImpostorCaptureRenderer::GetResolvedModelPath() const
    {
        return impl_->resolved_ansi;
    }

    bool ImpostorCaptureRenderer::CaptureView(const uint32_t layer, ImpostorCaptureData &data, ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        return impl_ && impl_->CaptureView(layer, data, out_reason);
    }

    bool ImpostorCaptureRenderer::CaptureAll(ImpostorCaptureData &out, ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        if (!impl_ || !impl_->initialized)
        {
            if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }
        ImpostorViewLayout layout;
        if (!InitializeImpostorCaptureData(impl_->spec, layout, out))
        {
            if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
            return false;
        }
        out.model_uri = impl_->spec.model_uri;
        out.resolved_model_path = impl_->resolved_ansi;
        out.framings.Reserve(layout.views.GetCount());
        for (int i = 0; i < layout.views.GetCount(); ++i)
        {
            ImpostorViewFraming f;
            if (!ComputeImpostorViewFraming(layout.views[i], impl_->bounds, f))
            {
                if (out_reason) *out_reason = ImpostorStatusReason::InvalidSpec;
                return false;
            }
            out.framings.Add(f);
        }
        for (int i = 0; i < layout.views.GetCount(); ++i)
            if (!impl_->CaptureView(static_cast<uint32_t>(i), out, out_reason))
                return false;
        return true;
    }

    bool ImpostorCaptureRenderer::CaptureViewToTextures(const uint32_t layer,
                                                         ::hgl::render::vulkan::Texture2DArray *const *channels,
                                                         ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        return impl_ && impl_->CaptureViewToTextures(layer, channels, out_reason);
    }

    bool ImpostorCaptureRenderer::StartCaptureViewToTextures(const uint32_t layer,
                                                             ::hgl::render::vulkan::Texture2DArray *const *channels,
                                                             ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        return impl_ && impl_->StartCaptureViewToTextures(layer, channels, out_reason);
    }

    ImpostorCaptureRenderer::AsyncPollStatus ImpostorCaptureRenderer::PollCaptureViewToTextures(
        ImpostorStatusReason *out_reason)
    {
        if (out_reason) *out_reason = ImpostorStatusReason::None;
        return impl_ ? impl_->PollCaptureViewToTextures(out_reason)
                     : AsyncPollStatus::Failed;
    }

    bool ImpostorCaptureRenderer::HasPendingCaptureView() const
    {
        return impl_ && impl_->async_render_pending;
    }
}

