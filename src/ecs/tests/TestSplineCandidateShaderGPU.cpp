/**
 * sc-sglsl: isolated fixed-ABI Spline candidate shader execution.
 *
 * The shader source lives in this test only: it is NOT registered in
 * ShaderLibrary/Topology/manifests, does not use sdraw/sres and never feeds the
 * production pipeline. It consumes the frozen sc-sabi tables through BDA:
 *   - header at batch_addr, instance rows at +32, local index = global-first,
 *   - L2W rows indexed by the absolute global instance index,
 *   - curve row -> section_offset/count -> section pool rows.
 * Both a forward-colour program and a shadow program execute on the GPU and
 * are compared against EvaluateSplineMeshVertex plus local and host transforms.
 *
 * Skips with 77 when no Vulkan device is available.
 */
#include <hgl/app/AppFramework.h>
#include <hgl/curve/CurvePath.h>
#include <hgl/render/vulkan/Device.h>
#include <hgl/ShaderCompilerAPI.h>
#include <hgl/scene/ssbo/SplineBatchRows.h>
#include <hgl/scene/ssbo/SplineRows.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <cmath>
#include <vulkan/vulkan.h>
#include <cstring>
#include <cstdint>

using namespace hgl;
using namespace hgl::app;
using namespace hgl::render;
using namespace hgl::render::vulkan;
using hgl::curve::CurveArray;
using hgl::curve::CurveStatus;
using hgl::curve::SplineDeformParams;
using hgl::curve::SplineDeformedVertex;
using hgl::curve::SplineForwardAxis;
using hgl::curve::SplineMeshSection;
using hgl::scene::ssbo::SplineBatchHeader;
using hgl::scene::ssbo::SplineBatchInstanceRow;
using hgl::scene::ssbo::SplineCurveRow;
using hgl::scene::ssbo::SplineSectionRow;
using hgl::scene::ssbo::GetSplineBatchBytes;
using hgl::scene::ssbo::ValidateSplineBatchHeader;
using hgl::scene::ssbo::ValidateSplineBatchInstanceRow;
using hgl::scene::ssbo::SplineBatchLayoutError;

namespace
{
    int g_checks = 0;
    int g_failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++g_checks;
        if (!ok)
        {
            ++g_failed;
            GLogError(u8"[SplineCandidateShaderGPU] FAIL: %s", what);
        }
        return ok;
    }

    struct alignas(16) SourceVertex
    {
        float position[4];
        float normal[4];
    };

    struct alignas(16) GpuResult
    {
        float world_pos[4];
        float world_normal[4];
        float local_pos[4];
        float local_normal[4];
    };

    struct PushConstants
    {
        uint64_t batch_addr;
        uint64_t curve_pool_addr;
        uint64_t section_pool_addr;
        uint64_t l2w_addr;
        uint64_t source_addr;
        uint64_t output_addr;
        uint32_t first_instance;
        uint32_t vertex_count;
    };
    static_assert(sizeof(PushConstants) == 56u, "push constant ABI must stay 56 bytes");

    struct RawBuffer
    {
        VkBuffer buffer = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        void *mapping = nullptr;
        uint8_t *bytes = nullptr;
        uint64_t address = 0u;
        VkDeviceSize bytes_size = 0u;

        void Destroy(const VkDevice dev)
        {
            if (buffer != VK_NULL_HANDLE) { vkDestroyBuffer(dev, buffer, nullptr); buffer = VK_NULL_HANDLE; }
            if (memory != VK_NULL_HANDLE) { vkFreeMemory(dev, memory, nullptr); memory = VK_NULL_HANDLE; }
            mapping = nullptr;
            bytes = nullptr;
            address = 0u;
            bytes_size = 0u;
        }
    };

    bool VkOk(const VkResult result, const char *what)
    {
        if (result != VK_SUCCESS)
        {
            GLogError(u8"[SplineCandidateShaderGPU] %s failed: VkResult=%d",
                      what, static_cast<int>(result));
            return false;
        }
        return true;
    }

    uint32_t FindMemoryType(const VkPhysicalDeviceMemoryProperties &mp,
                            const uint32_t type_bits,
                            const VkMemoryPropertyFlags required)
    {
        for (uint32_t i = 0u; i < mp.memoryTypeCount; ++i)
            if ((type_bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & required) == required)
                return i;
        return UINT32_MAX;
    }

    bool CreateRawBuffer(const VkDevice dev,
                         const VkPhysicalDeviceMemoryProperties &mp,
                         const VkDeviceSize size,
                         const VkBufferUsageFlags usage,
                         RawBuffer &out)
    {
        out.Destroy(dev);
        const VkDeviceSize alloc_size = size + 16u;
        VkBufferCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        ci.size = alloc_size;
        ci.usage = usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
        ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (!VkOk(vkCreateBuffer(dev, &ci, nullptr, &out.buffer), "vkCreateBuffer"))
            return false;

        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements(dev, out.buffer, &req);
        const uint32_t type = FindMemoryType(mp, req.memoryTypeBits,
                                             VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT
                                           | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if (type == UINT32_MAX)
            return false;

        VkMemoryAllocateFlagsInfo flags{};
        flags.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
        flags.flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.pNext = &flags;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (!VkOk(vkAllocateMemory(dev, &ai, nullptr, &out.memory), "vkAllocateMemory"))
            return false;
        if (!VkOk(vkBindBufferMemory(dev, out.buffer, out.memory, 0u), "vkBindBufferMemory"))
            return false;

        void *map = nullptr;
        if (!VkOk(vkMapMemory(dev, out.memory, 0u, VK_WHOLE_SIZE, 0u, &map), "vkMapMemory"))
            return false;

        VkBufferDeviceAddressInfo bda{};
        bda.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO;
        bda.buffer = out.buffer;
        const VkDeviceAddress raw = vkGetBufferDeviceAddress(dev, &bda);
        const uint64_t aligned = (static_cast<uint64_t>(raw) + 15ull) & ~15ull;
        out.mapping = map;
        out.bytes_size = size;
        out.address = aligned;
        out.bytes = static_cast<uint8_t *>(map) + (aligned - static_cast<uint64_t>(raw));
        return true;
    }

    bool CreateShaderModule(const VkDevice dev,
                            const char *source,
                            VkShaderModule &out)
    {
        AnsiString diagnostic;
        SPVData *spv = CompileShader(static_cast<uint32_t>(VK_SHADER_STAGE_COMPUTE_BIT),
                                    source, &diagnostic);
        if (!spv || !spv->result || !spv->spv_data || spv->spv_length == 0u)
        {
            GLogError(u8"[SplineCandidateShaderGPU] GLSL compile failed: %s",
                      diagnostic.c_str());
            if (spv)
                FreeSPVData(spv);
            return false;
        }
        VkShaderModuleCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        ci.codeSize = static_cast<size_t>(spv->spv_length);
        ci.pCode = spv->spv_data;
        const VkResult result = vkCreateShaderModule(dev, &ci, nullptr, &out);
        FreeSPVData(spv);
        return VkOk(result, "vkCreateShaderModule");
    }

    bool CreateComputePipeline(const VkDevice dev,
                               const VkShaderModule module,
                               VkPipelineLayout &layout,
                               VkPipeline &pipeline)
    {
        VkPushConstantRange range{};
        range.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
        range.offset = 0u;
        range.size = sizeof(PushConstants);
        VkPipelineLayoutCreateInfo lci{};
        lci.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        lci.pushConstantRangeCount = 1u;
        lci.pPushConstantRanges = &range;
        if (!VkOk(vkCreatePipelineLayout(dev, &lci, nullptr, &layout), "vkCreatePipelineLayout"))
            return false;

        VkComputePipelineCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        pci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        pci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
        pci.stage.module = module;
        pci.stage.pName = "main";
        pci.layout = layout;
        return VkOk(vkCreateComputePipelines(dev, VK_NULL_HANDLE, 1u, &pci, nullptr, &pipeline),
                    "vkCreateComputePipelines");
    }

    const char *kShaderPrefix =
        "#version 450\n"
        "#extension GL_EXT_scalar_block_layout : require\n"
        "#extension GL_EXT_buffer_reference : require\n"
        "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n";

    const char *kShaderBody = R"GLSL(
#define HGL_SPLINE_CANDIDATE_ABI 1u
struct SplineBatchHeader
{
    uint version;
    uint flags;
    uint forward_axis;
    uint instance_count;
    float local_axis_min;
    float local_axis_max;
    float range_start;
    float range_end;
};
struct SplineBatchInstanceRow
{
    uint curve_row;
    uint flags;
    uint reserved0;
    uint reserved1;
    mat4 local_to_batch;
};
struct SplineCurveRow
{
    uint section_offset;
    uint section_count;
    uint flags;
    uint reserved;
};
struct SplineSectionRow
{
    vec3 start_position;
    vec3 end_position;
    vec3 start_tangent;
    vec3 end_tangent;
    vec3 start_normal;
    vec3 end_normal;
    vec3 start_binormal;
    vec3 end_binormal;
    vec3 start_scale;
    vec3 end_scale;
    float start_width;
    float end_width;
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineBatchHeaderRef { SplineBatchHeader h; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineBatchInstanceTableRef { SplineBatchInstanceRow rows[]; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineCurvePoolRef { SplineCurveRow rows[]; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineSectionPoolRef { SplineSectionRow rows[]; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineL2WRef { mat4 rows[]; };
struct SourceVertex { vec4 position; vec4 normal; };
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SourceVertexRef { SourceVertex rows[]; };
struct GpuResult
{
    vec4 world_pos;
    vec4 world_normal;
    vec4 local_pos;
    vec4 local_normal;
};
layout(buffer_reference, scalar, buffer_reference_align=16) buffer SplineOutputRef { GpuResult rows[]; };

layout(push_constant, scalar) uniform PC
{
    uint64_t batch_addr;
    uint64_t curve_pool_addr;
    uint64_t section_pool_addr;
    uint64_t l2w_addr;
    uint64_t source_addr;
    uint64_t output_addr;
    uint first_instance;
    uint vertex_count;
} pc;

layout(local_size_x=64, local_size_y=1, local_size_z=1) in;

// Frozen batch-local instance index and absolute L2W index, never double-offset.
uint BatchInstanceIndex(uint global_instance_index, uint first_instance)
{
    return global_instance_index - first_instance;
}
uint L2WIndex(uint global_instance_index)
{
    return global_instance_index;
}

float AxisComponent(vec3 v, uint axis)
{
    return axis == 0u ? v.x : (axis == 2u ? v.z : v.y);
}
float NormalScale(vec3 s, uint axis)
{
    return axis == 0u ? s.y : (axis == 2u ? s.x : s.x);
}
float BinormalScale(vec3 s, uint axis)
{
    return axis == 0u ? s.z : (axis == 2u ? s.y : s.z);
}
void SideCoordinates(vec3 v, uint axis, out float n_coord, out float b_coord)
{
    if (axis == 0u) { n_coord = v.y; b_coord = -v.z; }
    else if (axis == 2u) { n_coord = v.x; b_coord = -v.y; }
    else { n_coord = v.x; b_coord = v.z; }
}
void LocalSideNormal(vec3 n, uint axis, out float n_forward, out float n_normal, out float n_binormal)
{
    if (axis == 0u) { n_forward = n.x; n_normal = n.y; n_binormal = -n.z; }
    else if (axis == 2u) { n_forward = n.z; n_normal = n.x; n_binormal = -n.y; }
    else { n_forward = n.y; n_normal = n.x; n_binormal = n.z; }
}

vec3 TryNormalize(vec3 v, out bool ok)
{
    const float len = length(v);
    ok = len > 1e-8;
    return ok ? v / len : vec3(0.0);
}

struct Frame
{
    vec3 position;
    vec3 tangent;
    vec3 normal;
    vec3 binormal;
    vec3 scale;
    float width;
};

Frame EvaluateSection(SplineSectionRow s, float u)
{
    u = clamp(u, 0.0, 1.0);
    Frame f;
    f.position = mix(s.start_position, s.end_position, u);
    f.scale = mix(s.start_scale, s.end_scale, u);
    f.width = mix(s.start_width, s.end_width, u);

    bool ok = false;
    f.tangent = TryNormalize(mix(s.start_tangent, s.end_tangent, u), ok);
    if (!ok)
    {
        f.tangent = TryNormalize(s.start_tangent, ok);
        if (!ok)
        {
            f.tangent = TryNormalize(s.end_tangent, ok);
            if (!ok) f.tangent = vec3(0.0, 0.0, 1.0);
        }
    }

    vec3 raw_normal = mix(s.start_normal, s.end_normal, u);
    raw_normal = raw_normal - f.tangent * dot(raw_normal, f.tangent);
    f.normal = TryNormalize(raw_normal, ok);
    if (!ok)
    {
        vec3 fallback = s.start_normal - f.tangent * dot(s.start_normal, f.tangent);
        f.normal = TryNormalize(fallback, ok);
        if (!ok) f.normal = vec3(1.0, 0.0, 0.0);
    }

    f.binormal = TryNormalize(cross(f.normal, f.tangent), ok);
    if (!ok)
    {
        f.binormal = TryNormalize(mix(s.start_binormal, s.end_binormal, u), ok);
        if (!ok) f.binormal = vec3(0.0, 1.0, 0.0);
    }
    return f;
}

Frame EvaluateFrame(SplineBatchHeader h, SplineCurveRow curve, SplineSectionRow s0, vec3 local_pos)
{
    const float local_axis = AxisComponent(local_pos, h.forward_axis);
    const float span = h.local_axis_max - h.local_axis_min;
    const float t = clamp((local_axis - h.local_axis_min) / span, 0.0, 1.0);
    const float d = h.range_start + (h.range_end - h.range_start) * t;
    const uint count = max(curve.section_count, 1u);
    const float section_f = d * float(count);
    uint index = uint(floor(section_f));
    if (index >= count) index = count - 1u;
    const float u = clamp(section_f - float(index), 0.0, 1.0);
    SplineSectionRow s = SplineSectionPoolRef(pc.section_pool_addr).rows[curve.section_offset + index];
    return EvaluateSection(s, u);
}

void DeformVertex(SplineBatchHeader h,
                  SplineCurveRow curve,
                  SplineSectionRow first_section,
                  vec3 local_pos,
                  vec3 local_normal,
                  out vec3 out_pos,
                  out vec3 out_normal)
{
    Frame f = EvaluateFrame(h, curve, first_section, local_pos);
    float n_coord = 0.0;
    float b_coord = 0.0;
    SideCoordinates(local_pos, h.forward_axis, n_coord, b_coord);
    const float n_scale = NormalScale(f.scale, h.forward_axis);
    const float b_scale = BinormalScale(f.scale, h.forward_axis);
    const float n_scale_width = n_scale * f.width;

    out_pos = f.position
            + f.normal * (n_coord * n_scale_width)
            + f.binormal * (b_coord * b_scale);

    float n_forward = 0.0;
    float n_local = 0.0;
    float b_local = 0.0;
    LocalSideNormal(local_normal, h.forward_axis, n_forward, n_local, b_local);
    const float ns = abs(n_scale_width) > 1e-8 ? n_scale_width : 1.0;
    const float bs = abs(b_scale) > 1e-8 ? b_scale : 1.0;
    vec3 world_normal = f.tangent * n_forward
                      + f.normal * (n_local / ns)
                      + f.binormal * (b_local / bs);
    if (dot(world_normal, world_normal) > 1e-12)
        out_normal = normalize(world_normal);
    else
        out_normal = f.normal;
}

void main()
{
    const uint source_index = gl_GlobalInvocationID.x;
    const uint local_instance = gl_WorkGroupID.y;
    if (source_index >= pc.vertex_count || pc.vertex_count == 0u || local_instance >= 1024u)
        return;

    // A graphics first_instance adds to the instance id; emulate it explicitly
    // for compute dispatch using gl_WorkGroupID.y as the instance ordinal.
    const uint global_instance = pc.first_instance + local_instance;
    const uint local_index = BatchInstanceIndex(global_instance, pc.first_instance);
    const uint l2w_index = L2WIndex(global_instance);

    SplineBatchHeader h = SplineBatchHeaderRef(pc.batch_addr).h;
    if (local_index >= h.instance_count)
        return;
    SplineBatchInstanceRow row =
        SplineBatchInstanceTableRef(pc.batch_addr + 32ul).rows[local_index];
    SplineCurveRow curve = SplineCurvePoolRef(pc.curve_pool_addr).rows[row.curve_row];
    SplineSectionRow first_section =
        SplineSectionPoolRef(pc.section_pool_addr).rows[curve.section_offset];
    SourceVertex vertex = SourceVertexRef(pc.source_addr).rows[source_index];

    vec3 local_pos;
    vec3 local_normal;
    DeformVertex(h, curve, first_section, vertex.position.xyz, vertex.normal.xyz,
                 local_pos, local_normal);

    mat4 combined = SplineL2WRef(pc.l2w_addr).rows[l2w_index] * row.local_to_batch;
    vec3 world_pos = (combined * vec4(local_pos, 1.0)).xyz;

#if defined(HGL_SPLINE_TEST_SHADOW)
    // Shadow pass consumes the same deformed position; normals are irrelevant.
    GpuResult result;
    result.world_pos = vec4(world_pos, 1.0);
    result.world_normal = vec4(0.0);
    result.local_pos = vec4(local_pos, 1.0);
    result.local_normal = vec4(0.0);
#else
    mat3 normal_matrix = transpose(inverse(mat3(combined)));
    vec3 world_normal = normalize(normal_matrix * local_normal);
    GpuResult result;
    result.world_pos = vec4(world_pos, 1.0);
    result.world_normal = vec4(world_normal, 0.0);
    result.local_pos = vec4(local_pos, 1.0);
    result.local_normal = vec4(local_normal, 0.0);
#endif
    SplineOutputRef(pc.output_addr).rows[local_index * pc.vertex_count + source_index] = result;
}
)GLSL";

    void FillSection(SplineSectionRow &row, const uint32_t index, const uint32_t seed)
    {
        const float i = static_cast<float>(index);
        const float s = static_cast<float>(seed);
        row = SplineSectionRow{};
        row.start_position[0] = 0.4f * s + 0.1f * i;
        row.start_position[1] = 1.7f * i + 0.3f * s;
        row.start_position[2] = -0.2f * i + 0.5f * s;
        row.end_position[0] = row.start_position[0] + 0.35f;
        row.end_position[1] = row.start_position[1] + 1.6f;
        row.end_position[2] = row.start_position[2] + 0.45f;

        const float tx = 0.15f * std::sin(i + s);
        const float ty = 1.0f;
        const float tz = 0.25f * std::cos(i * 1.3f + s);
        row.start_tangent[0] = tx;
        row.start_tangent[1] = ty;
        row.start_tangent[2] = tz;
        row.end_tangent[0] = tx + 0.08f;
        row.end_tangent[1] = ty;
        row.end_tangent[2] = tz - 0.06f;

        const float nx = 1.0f + 0.1f * i;
        const float ny = 0.2f * std::sin(i + 0.5f);
        const float nz = 0.15f * std::cos(i);
        row.start_normal[0] = nx;
        row.start_normal[1] = ny;
        row.start_normal[2] = nz;
        row.end_normal[0] = nx - 0.2f * s;
        row.end_normal[1] = ny + 0.15f;
        row.end_normal[2] = nz + 0.1f;

        row.start_binormal[0] = 0.0f;
        row.start_binormal[1] = 0.0f;
        row.start_binormal[2] = 1.0f;
        row.end_binormal[0] = 0.0f;
        row.end_binormal[1] = 0.0f;
        row.end_binormal[2] = 1.0f;

        row.start_scale[0] = 0.9f + 0.05f * i;
        row.start_scale[1] = 1.1f + 0.03f * s;
        row.start_scale[2] = 0.8f + 0.04f * i;
        row.end_scale[0] = row.start_scale[0] + 0.12f;
        row.end_scale[1] = row.start_scale[1] - 0.05f;
        row.end_scale[2] = row.start_scale[2] + 0.09f;

        row.start_width = 0.8f + 0.1f * i;
        row.end_width = row.start_width + 0.35f;
    }

    SplineMeshSection ToCpuSection(const SplineSectionRow &row)
    {
        SplineMeshSection s{};
        s.start_position = math::Vector3f(row.start_position[0], row.start_position[1], row.start_position[2]);
        s.end_position = math::Vector3f(row.end_position[0], row.end_position[1], row.end_position[2]);
        s.start_tangent = math::Vector3f(row.start_tangent[0], row.start_tangent[1], row.start_tangent[2]);
        s.end_tangent = math::Vector3f(row.end_tangent[0], row.end_tangent[1], row.end_tangent[2]);
        s.start_normal = math::Vector3f(row.start_normal[0], row.start_normal[1], row.start_normal[2]);
        s.end_normal = math::Vector3f(row.end_normal[0], row.end_normal[1], row.end_normal[2]);
        s.start_binormal = math::Vector3f(row.start_binormal[0], row.start_binormal[1], row.start_binormal[2]);
        s.end_binormal = math::Vector3f(row.end_binormal[0], row.end_binormal[1], row.end_binormal[2]);
        s.start_scale = math::Vector3f(row.start_scale[0], row.start_scale[1], row.start_scale[2]);
        s.end_scale = math::Vector3f(row.end_scale[0], row.end_scale[1], row.end_scale[2]);
        s.start_width = row.start_width;
        s.end_width = row.end_width;
        return s;
    }

    void PutSection(SplineSectionRow *rows, const uint32_t offset, const uint32_t count, const uint32_t seed)
    {
        for (uint32_t i = 0u; i < count; ++i)
            FillSection(rows[offset + i], i, seed);
    }

    void BuildCurveArray(const SplineSectionRow *rows,
                         const uint32_t offset,
                         const uint32_t count,
                         CurveArray<SplineMeshSection> &out)
    {
        out.Clear();
        for (uint32_t i = 0u; i < count; ++i)
            out.Add(ToCpuSection(rows[offset + i]));
    }

    bool Near(const float a, const float b, const float eps)
    {
        return std::fabs(a - b) <= eps;
    }

    bool NearVec3(const float *actual, const glm::vec3 &expected, const float eps)
    {
        return Near(actual[0], expected.x, eps)
            && Near(actual[1], expected.y, eps)
            && Near(actual[2], expected.z, eps);
    }

    bool NearVec3(const math::Vector3f &actual, const float *expected, const float eps)
    {
        return Near(actual.x, expected[0], eps)
            && Near(actual.y, expected[1], eps)
            && Near(actual.z, expected[2], eps);
    }

    glm::mat4 MakeTransform(const float rx, const float ry, const float rz,
                            const float uniform_scale, const glm::vec3 &translation)
    {
        glm::mat4 m(1.0f);
        m = glm::translate(m, translation);
        m = glm::rotate(m, rz, glm::vec3(0.0f, 0.0f, 1.0f));
        m = glm::rotate(m, ry, glm::vec3(0.0f, 1.0f, 0.0f));
        m = glm::rotate(m, rx, glm::vec3(1.0f, 0.0f, 0.0f));
        m = glm::scale(m, glm::vec3(uniform_scale));
        return m;
    }

    struct Scenario
    {
        const char *label;
        const char *mode;
        SplineForwardAxis axis;
        uint32_t first_instance;
        uint32_t instance_count;
        uint32_t curve_rows[3];
        uint32_t source_count;
        uint32_t active_pipeline; // 0=color, 1=shadow
    };

    bool RunScenario(const VkDevice dev,
                     const VkPhysicalDeviceMemoryProperties &mp,
                     const VkQueue queue,
                     const VkCommandPool pool,
                     const VkFence fence,
                     const VkPipeline color_pipeline,
                     const VkPipelineLayout color_layout,
                     const VkPipeline shadow_pipeline,
                     const VkPipelineLayout shadow_layout,
                     const Scenario &scenario)
    {
        constexpr uint32_t kCurvePoolRows = 8u;
        constexpr uint32_t kSectionPoolRows = 32u;
        constexpr uint32_t kL2WRows = 16u;
        constexpr uint32_t kMaxSource = 16u;

        ValueArray<SourceVertex> source_vertices;
        source_vertices.Resize(static_cast<int>(kMaxSource));
        ValueArray<SplineSectionRow> sections;
        sections.Resize(static_cast<int>(kSectionPoolRows));
        for (int i = 0; i < sections.GetCount(); ++i)
        {
            SplineSectionRow empty{};
            sections[i] = empty;
        }
        SplineSectionRow *section_rows = sections.GetData();

        const uint32_t curve_row_a = 2u;
        const uint32_t curve_row_b = 1u;
        const uint32_t offset_a = 7u;
        const uint32_t offset_b = 15u;
        const uint32_t count_a = 5u;
        const uint32_t count_b = 4u;
        PutSection(section_rows, offset_a, count_a, 3u);
        PutSection(section_rows, offset_b, count_b, 7u);

        ValueArray<SplineCurveRow> curves;
        curves.Resize(static_cast<int>(kCurvePoolRows));
        for (int i = 0; i < curves.GetCount(); ++i)
        {
            SplineCurveRow empty{};
            curves[i] = empty;
        }
        curves[1].section_offset = offset_b;
        curves[1].section_count = count_b;
        curves[2].section_offset = offset_a;
        curves[2].section_count = count_a;

        const SplineDeformParams params = [&]()
        {
            SplineDeformParams p{};
            p.forward_axis = scenario.axis;
            p.local_axis_min = -2.0f;
            p.local_axis_max = 2.0f;
            p.range_start = 0.2f;
            p.range_end = 0.8f;
            return p;
        }();
        const uint32_t axis = static_cast<uint32_t>(scenario.axis);

        // Vertices cover below-min, exact clipped section boundaries, interior
        // samples, exact clipped end and above-max. Below/above clamp to the
        // range endpoints; exact d=0.8 maps to last section u=1 (no overrun).
        float d_values[kMaxSource] = {};
        const float span = params.local_axis_max - params.local_axis_min;
        const float sampled_d[12] = {
            0.0f, 0.2f, 0.25f, 0.3f, 0.4f, 0.5f, 0.6f, 0.75f, 0.8f, 0.81f, 1.0f, 0.0f
        };
        for (uint32_t i = 0u; i < kMaxSource; ++i)
        {
            const float d = sampled_d[i];
            const float t = (d - params.range_start) / (params.range_end - params.range_start);
            const float axis_value = params.local_axis_min + span * t;
            d_values[i] = d;
            SourceVertex v{};
            const float side_n = 0.35f * std::sin(static_cast<float>(i) * 0.7f + 0.2f * static_cast<float>(axis));
            const float side_b = 0.4f * std::cos(static_cast<float>(i) * 0.45f) - 0.15f;
            if (axis == 0u)
            {
                v.position[0] = axis_value; v.position[1] = side_n; v.position[2] = side_b;
            }
            else if (axis == 2u)
            {
                v.position[0] = side_n; v.position[1] = side_b; v.position[2] = axis_value;
            }
            else
            {
                v.position[0] = side_n; v.position[1] = axis_value; v.position[2] = side_b;
            }
            v.position[3] = 1.0f;
            v.normal[0] = 0.5f + 0.07f * static_cast<float>(i);
            v.normal[1] = 0.8f - 0.03f * static_cast<float>(i);
            v.normal[2] = -0.25f + 0.05f * std::sin(static_cast<float>(i));
            v.normal[3] = 0.0f;
            source_vertices[static_cast<int>(i)] = v;
        }
        // First two slots are overridden below to guarantee below/above clamp.
        const float below_axis = params.local_axis_min - 1.0f;
        const float above_axis = params.local_axis_max + 1.0f;
        for (uint32_t slot = 0u; slot < 2u; ++slot)
        {
            SourceVertex v = source_vertices[slot];
            const float axis_value = slot == 0u ? below_axis : above_axis;
            if (axis == 0u) v.position[0] = axis_value;
            else if (axis == 2u) v.position[2] = axis_value;
            else v.position[1] = axis_value;
            source_vertices[static_cast<int>(slot)] = v;
        }
        const uint32_t source_count = 12u;

        ValueArray<SplineBatchInstanceRow> instance_rows;
        instance_rows.Resize(static_cast<int>(scenario.instance_count));
        const glm::mat4 local_matrices[3] = {
            MakeTransform(0.0f, 0.0f, 0.35f, 1.15f, glm::vec3(1.0f, -2.0f, 0.5f)),
            MakeTransform(-0.4f, 0.2f, 0.0f, 0.8f, glm::vec3(-3.0f, 1.5f, 2.0f)),
            MakeTransform(0.2f, 0.6f, -0.25f, 1.05f, glm::vec3(2.0f, 3.0f, -1.0f)),
        };
        for (uint32_t i = 0u; i < scenario.instance_count; ++i)
        {
            SplineBatchInstanceRow row{};
            row.curve_row = scenario.curve_rows[i];
            row.flags = 0u;
            row.reserved0 = 0u;
            row.reserved1 = 0u;
            std::memcpy(row.local_to_batch, &local_matrices[i][0][0], sizeof(row.local_to_batch));
            instance_rows[static_cast<int>(i)] = row;
        }

        SplineBatchHeader header{};
        header.version = hgl::scene::ssbo::kSplineBatchVersion;
        header.flags = 0u;
        header.forward_axis = axis;
        header.instance_count = scenario.instance_count;
        header.local_axis_min = params.local_axis_min;
        header.local_axis_max = params.local_axis_max;
        header.range_start = params.range_start;
        header.range_end = params.range_end;
        if (ValidateSplineBatchHeader(header) != SplineBatchLayoutError::Ok)
            return Check(false, "test header must satisfy frozen batch ABI");
        for (int i = 0; i < instance_rows.GetCount(); ++i)
            if (ValidateSplineBatchInstanceRow(instance_rows[i], header.instance_count) != SplineBatchLayoutError::Ok)
                return Check(false, "test instance rows must satisfy frozen batch ABI");

        uint64_t batch_bytes_count = 0u;
        if (!Check(GetSplineBatchBytes(header.instance_count, batch_bytes_count),
                   "batch byte size must be computable"))
            return false;

        ValueArray<uint8_t> batch_bytes;
        batch_bytes.Resize(static_cast<int>(batch_bytes_count));
        std::memcpy(batch_bytes.GetData(), &header, sizeof(header));
        std::memcpy(batch_bytes.GetData() + hgl::scene::ssbo::kSplineBatchInstanceTableOffset,
                    instance_rows.GetData(),
                    static_cast<size_t>(scenario.instance_count) * sizeof(SplineBatchInstanceRow));

        ValueArray<glm::mat4> l2w;
        l2w.Resize(static_cast<int>(kL2WRows));
        const glm::mat4 poison = MakeTransform(0.7f, 0.9f, 0.3f, 37.0f, glm::vec3(777.0f, -555.0f, 333.0f));
        for (int i = 0; i < l2w.GetCount(); ++i)
            l2w[i] = poison;
        const glm::mat4 host_matrices[3] = {
            MakeTransform(0.15f, 0.35f, 0.45f, 1.35f, glm::vec3(4.0f, -5.0f, 6.0f)),
            MakeTransform(-0.3f, 0.25f, 0.6f, 0.75f, glm::vec3(-7.0f, 2.0f, 1.0f)),
            MakeTransform(0.5f, -0.2f, 0.1f, 1.1f, glm::vec3(3.0f, 8.0f, -4.0f)),
        };
        for (uint32_t i = 0u; i < scenario.instance_count; ++i)
        {
            const uint32_t absolute = scenario.first_instance + i;
            if (!Check(absolute < kL2WRows, "test absolute L2W index in range"))
                return false;
            l2w[static_cast<int>(absolute)] = host_matrices[i];
        }

        RawBuffer batch_buf{};
        RawBuffer curve_buf{};
        RawBuffer section_buf{};
        RawBuffer l2w_buf{};
        RawBuffer source_buf{};
        RawBuffer output_buf{};
        bool ok = true;
        ok = ok && CreateRawBuffer(dev, mp, batch_bytes_count,
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, batch_buf);
        ok = ok && CreateRawBuffer(dev, mp, sizeof(SplineCurveRow) * kCurvePoolRows,
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, curve_buf);
        ok = ok && CreateRawBuffer(dev, mp, sizeof(SplineSectionRow) * kSectionPoolRows,
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, section_buf);
        ok = ok && CreateRawBuffer(dev, mp, sizeof(glm::mat4) * kL2WRows,
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, l2w_buf);
        ok = ok && CreateRawBuffer(dev, mp, sizeof(SourceVertex) * kMaxSource,
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, source_buf);
        const uint32_t result_count = scenario.instance_count * source_count;
        ok = ok && CreateRawBuffer(dev, mp, sizeof(GpuResult) * result_count,
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, output_buf);
        if (!ok || !Check(batch_buf.address && curve_buf.address && section_buf.address
                          && l2w_buf.address && source_buf.address && output_buf.address,
                          "raw BDA buffers must be created and aligned"))
        {
            batch_buf.Destroy(dev); curve_buf.Destroy(dev); section_buf.Destroy(dev);
            l2w_buf.Destroy(dev); source_buf.Destroy(dev); output_buf.Destroy(dev);
            return false;
        }

        std::memcpy(batch_buf.bytes, batch_bytes.GetData(), static_cast<size_t>(batch_bytes_count));
        std::memcpy(curve_buf.bytes, curves.GetData(), sizeof(SplineCurveRow) * kCurvePoolRows);
        std::memcpy(section_buf.bytes, sections.GetData(), sizeof(SplineSectionRow) * kSectionPoolRows);
        std::memcpy(l2w_buf.bytes, l2w.GetData(), sizeof(glm::mat4) * kL2WRows);
        std::memcpy(source_buf.bytes, source_vertices.GetData(), sizeof(SourceVertex) * kMaxSource);
        std::memset(output_buf.bytes, 0, sizeof(GpuResult) * result_count);

        const bool shadow = scenario.active_pipeline == 1u;
        const VkPipeline pipeline = shadow ? shadow_pipeline : color_pipeline;
        const VkPipelineLayout layout = shadow ? shadow_layout : color_layout;

        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkCommandBufferAllocateInfo cai{};
        cai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        cai.commandPool = pool;
        cai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        cai.commandBufferCount = 1u;
        ok = ok && VkOk(vkAllocateCommandBuffers(dev, &cai, &cmd), "vkAllocateCommandBuffers");
        if (ok)
        {
            VkCommandBufferBeginInfo bi{};
            bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
            bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            ok = ok && VkOk(vkBeginCommandBuffer(cmd, &bi), "vkBeginCommandBuffer");

            VkBufferMemoryBarrier input_barriers[5]{};
            const VkBuffer input_buffers[5] = { batch_buf.buffer, curve_buf.buffer, section_buf.buffer,
                                               l2w_buf.buffer, source_buf.buffer };
            for (int i = 0; i < 5; ++i)
            {
                input_barriers[i].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
                input_barriers[i].srcAccessMask = VK_ACCESS_HOST_WRITE_BIT;
                input_barriers[i].dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                input_barriers[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                input_barriers[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                input_barriers[i].buffer = input_buffers[i];
                input_barriers[i].offset = 0u;
                input_barriers[i].size = VK_WHOLE_SIZE;
            }
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0u, 0u, nullptr, 5u, input_barriers, 0u, nullptr);

            PushConstants pc{};
            pc.batch_addr = batch_buf.address;
            pc.curve_pool_addr = curve_buf.address;
            pc.section_pool_addr = section_buf.address;
            pc.l2w_addr = l2w_buf.address;
            pc.source_addr = source_buf.address;
            pc.output_addr = output_buf.address;
            pc.first_instance = scenario.first_instance;
            pc.vertex_count = source_count;

            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
            vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0u, sizeof(pc), &pc);
            vkCmdDispatch(cmd, (source_count + 63u) / 64u, scenario.instance_count, 1u);

            VkBufferMemoryBarrier out_barrier{};
            out_barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
            out_barrier.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
            out_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            out_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            out_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            out_barrier.buffer = output_buf.buffer;
            out_barrier.offset = 0u;
            out_barrier.size = VK_WHOLE_SIZE;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                                 0u, 0u, nullptr, 1u, &out_barrier, 0u, nullptr);
            ok = ok && VkOk(vkEndCommandBuffer(cmd), "vkEndCommandBuffer");
        }

        if (ok)
        {
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.commandBufferCount = 1u;
            si.pCommandBuffers = &cmd;
            ok = ok && VkOk(vkResetFences(dev, 1u, &fence), "vkResetFences");
            ok = ok && VkOk(vkQueueSubmit(queue, 1u, &si, fence), "vkQueueSubmit");
            if (ok)
            {
                const VkResult wait = vkWaitForFences(dev, 1u, &fence, VK_TRUE, 5000000000ull);
                ok = VkOk(wait, "vkWaitForFences");
            }
        }

        if (ok)
        {
            const GpuResult *gpu_results = reinterpret_cast<const GpuResult *>(output_buf.bytes);
            ValueArray<GpuResult> readback;
            readback.Resize(static_cast<int>(result_count));
            std::memcpy(readback.GetData(), gpu_results, sizeof(GpuResult) * result_count);

            for (uint32_t local = 0u; local < scenario.instance_count; ++local)
            {
                const uint32_t curve_row_id = scenario.curve_rows[local];
                const SplineCurveRow &curve_row = curves[static_cast<int>(curve_row_id)];
                CurveArray<SplineMeshSection> cpu_sections;
                BuildCurveArray(section_rows, curve_row.section_offset, curve_row.section_count, cpu_sections);
                const glm::mat4 combined =
                    l2w[static_cast<int>(scenario.first_instance + local)]
                    * local_matrices[local];
                const glm::mat3 normal_matrix = glm::transpose(glm::inverse(glm::mat3(combined)));

                for (uint32_t src = 0u; src < source_count; ++src)
                {
                    const SourceVertex &sv = source_vertices[static_cast<int>(src)];
                    const math::Vector3f local_pos(sv.position[0], sv.position[1], sv.position[2]);
                    const math::Vector3f local_nrm(sv.normal[0], sv.normal[1], sv.normal[2]);
                    SplineDeformedVertex cpu_deformed;
                    bool cpu_ok = Check(hgl::curve::EvaluateSplineMeshVertex(
                                            cpu_sections, params, local_pos, local_nrm, cpu_deformed)
                                        == CurveStatus::Ok,
                                        "CPU reference deformation must succeed");
                    const glm::vec3 cpu_world_pos = glm::vec3(
                        combined * glm::vec4(cpu_deformed.position.x, cpu_deformed.position.y,
                                             cpu_deformed.position.z, 1.0f));
                    const glm::vec3 cpu_world_nrm = glm::normalize(
                        normal_matrix * glm::vec3(cpu_deformed.normal.x, cpu_deformed.normal.y,
                                                  cpu_deformed.normal.z));
                    const GpuResult &g = readback[static_cast<int>(local * source_count + src)];

                    const bool pos_ok = NearVec3(g.local_pos, cpu_deformed.position, 2e-4f)
                        && NearVec3(g.world_pos, cpu_world_pos, 3e-4f);
                    // Nominal comparisons include exact d boundaries, endpoint
                    // clamping, local and host transforms for all three axes.
                    (void)d_values;
                    if (!Check(pos_ok, scenario.mode))
                        cpu_ok = false;
                    if (!shadow)
                    {
                        if (!Check(NearVec3(g.local_normal, cpu_deformed.normal, 3e-4f)
                                   && NearVec3(g.world_normal, cpu_world_nrm, 4e-4f),
                                   scenario.mode))
                            cpu_ok = false;
                    }
                    else
                    {
                        if (!Check(Near(g.world_normal[0], 0.0f, 0.0f)
                                   && Near(g.world_normal[1], 0.0f, 0.0f)
                                   && Near(g.world_normal[2], 0.0f, 0.0f)
                                   && Near(g.local_normal[0], 0.0f, 0.0f)
                                   && Near(g.local_normal[1], 0.0f, 0.0f)
                                   && Near(g.local_normal[2], 0.0f, 0.0f),
                                   "shadow pass normal payload must stay empty"))
                            cpu_ok = false;
                    }
                    (void)cpu_ok;
                }
            }
        }

        if (cmd != VK_NULL_HANDLE)
            vkFreeCommandBuffers(dev, pool, 1u, &cmd);
        batch_buf.Destroy(dev);
        curve_buf.Destroy(dev);
        section_buf.Destroy(dev);
        l2w_buf.Destroy(dev);
        source_buf.Destroy(dev);
        output_buf.Destroy(dev);
        return ok;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestSplineCandidateShaderGPU"));
    GLogInfo(u8"=== sc-sglsl: isolated Spline candidate shader execution ===");

    AppFramework app(OS_TEXT("TestSplineCandidateShaderGPU"));
    if (!app.Init(64, 64))
    {
        GLogWarning(u8"无可用 Vulkan 设备，跳过 sc-sglsl 真机验收");
        (void)app.Close();
        return 77;
    }

    Device *device = app.GetDevice();
    const VkDevice dev = device ? device->GetDevice() : VK_NULL_HANDLE;
    const VkPhysicalDevice phys = device && device->GetPhyDevice()
        ? device->GetPhyDevice()->GetVulkanDevice() : VK_NULL_HANDLE;
    const VkQueue queue = device ? device->GetGraphicsQueue() : VK_NULL_HANDLE;
    const uint32_t family = device ? device->GetGraphicsFamilyIndex() : 0u;
    Check(dev != VK_NULL_HANDLE && phys != VK_NULL_HANDLE && queue != VK_NULL_HANDLE,
          "Vulkan device/queue available");
    if (!dev || !phys || !queue)
    {
        (void)app.Close();
        return 1;
    }

    VkPhysicalDeviceMemoryProperties mp{};
    vkGetPhysicalDeviceMemoryProperties(phys, &mp);

    AnsiString color_source = AnsiString(kShaderPrefix) + AnsiString(kShaderBody);
    AnsiString shadow_source = AnsiString(kShaderPrefix)
        + AnsiString("#define HGL_SPLINE_TEST_SHADOW 1\n")
        + AnsiString(kShaderBody);

    VkShaderModule color_module = VK_NULL_HANDLE;
    VkShaderModule shadow_module = VK_NULL_HANDLE;
    VkPipelineLayout color_layout = VK_NULL_HANDLE;
    VkPipelineLayout shadow_layout = VK_NULL_HANDLE;
    VkPipeline color_pipeline = VK_NULL_HANDLE;
    VkPipeline shadow_pipeline = VK_NULL_HANDLE;
    bool ok = Check(CreateShaderModule(dev, color_source.c_str(), color_module),
                    "compile forward-colour candidate shader");
    ok = ok && Check(CreateShaderModule(dev, shadow_source.c_str(), shadow_module),
                     "compile shadow candidate shader");
    ok = ok && Check(CreateComputePipeline(dev, color_module, color_layout, color_pipeline),
                     "create forward-colour compute pipeline");
    ok = ok && Check(CreateComputePipeline(dev, shadow_module, shadow_layout, shadow_pipeline),
                     "create shadow compute pipeline");

    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    if (ok)
    {
        VkCommandPoolCreateInfo pci{};
        pci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pci.queueFamilyIndex = family;
        ok = VkOk(vkCreateCommandPool(dev, &pci, nullptr, &pool), "vkCreateCommandPool");
        VkFenceCreateInfo fci{};
        fci.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        ok = ok && VkOk(vkCreateFence(dev, &fci, nullptr, &fence), "vkCreateFence");
    }

    if (ok)
    {
        const SplineForwardAxis axes[3] = {
            SplineForwardAxis::X, SplineForwardAxis::Y, SplineForwardAxis::Z
        };
        for (int a = 0; a < 3; ++a)
        {
            const uint32_t color_curves[3] = { 2u, 1u, 2u };
            Scenario single{ "single-colour", "single instance colour matches CPU", axes[a], 0u, 1u,
                             { color_curves[0], 0u, 0u }, 12u, 0u };
            RunScenario(dev, mp, queue, pool, fence,
                        color_pipeline, color_layout, shadow_pipeline, shadow_layout, single);

            Scenario instanced{ "instanced-colour", "instanced colour nonzero first_instance matches CPU",
                                axes[a], 5u, 3u, { color_curves[0], color_curves[1], color_curves[2] }, 12u, 0u };
            RunScenario(dev, mp, queue, pool, fence,
                        color_pipeline, color_layout, shadow_pipeline, shadow_layout, instanced);

            Scenario shadow_single{ "single-shadow", "single instance shadow matches CPU", axes[a], 0u, 1u,
                                    { color_curves[0], 0u, 0u }, 12u, 1u };
            RunScenario(dev, mp, queue, pool, fence,
                        color_pipeline, color_layout, shadow_pipeline, shadow_layout, shadow_single);

            Scenario shadow_inst{ "instanced-shadow", "instanced shadow nonzero first_instance matches CPU",
                                  axes[a], 6u, 3u, { color_curves[0], color_curves[1], color_curves[2] }, 12u, 1u };
            RunScenario(dev, mp, queue, pool, fence,
                        color_pipeline, color_layout, shadow_pipeline, shadow_layout, shadow_inst);
        }
    }

    if (dev != VK_NULL_HANDLE)
        vkDeviceWaitIdle(dev);
    if (fence != VK_NULL_HANDLE) vkDestroyFence(dev, fence, nullptr);
    if (pool != VK_NULL_HANDLE) vkDestroyCommandPool(dev, pool, nullptr);
    if (color_pipeline != VK_NULL_HANDLE) vkDestroyPipeline(dev, color_pipeline, nullptr);
    if (shadow_pipeline != VK_NULL_HANDLE) vkDestroyPipeline(dev, shadow_pipeline, nullptr);
    if (color_layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, color_layout, nullptr);
    if (shadow_layout != VK_NULL_HANDLE) vkDestroyPipelineLayout(dev, shadow_layout, nullptr);
    if (color_module != VK_NULL_HANDLE) vkDestroyShaderModule(dev, color_module, nullptr);
    if (shadow_module != VK_NULL_HANDLE) vkDestroyShaderModule(dev, shadow_module, nullptr);

    (void)app.Close();
    if (g_failed == 0)
    {
        GLogInfo(u8"=== TestSplineCandidateShaderGPU: %d checks passed ===", g_checks);
        return 0;
    }
    GLogError(u8"=== TestSplineCandidateShaderGPU: %d/%d checks failed ===", g_failed, g_checks);
    return 1;
}
