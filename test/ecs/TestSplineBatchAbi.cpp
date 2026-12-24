#include <hgl/scene/ssbo/SplineBatchRows.h>
#include <hgl/log/Log.h>
#include <hgl/log/Logger.h>
#include <hgl/io/FileInputStream.h>
#include <hgl/type/String.h>
#include <cstring>
#include <limits>

using namespace hgl;
using namespace hgl::scene::ssbo;

namespace
{
    int checks = 0;
    int failed = 0;

    bool Check(const bool ok, const char *what)
    {
        ++checks;
        if (!ok)
        {
            ++failed;
            GLogError(u8"SplineBatchAbi FAIL: %s", what);
        }
        return ok;
    }

    bool ReadSource(const OSString &path, AnsiString &out)
    {
        hgl::io::OpenFileInputStream fis(path);
        if (!fis || fis->GetSize() <= 0)
            return false;
        char chunk[4096];
        int64 got;
        while ((got = fis->Read(chunk, static_cast<int64>(sizeof(chunk)))) > 0)
            out.Strcat(chunk, static_cast<int>(got));
        return true;
    }

    bool Contains(const AnsiString &src, const char *needle)
    {
        return strstr(src.c_str(), needle) != nullptr;
    }

    bool ContainsInOrder(const AnsiString &src, const char *first, const char *second)
    {
        const char *pos = strstr(src.c_str(), first);
        return pos && strstr(pos, second);
    }

    SplineBatchHeader ValidHeader()
    {
        SplineBatchHeader h;
        h.forward_axis = 1u;
        h.instance_count = 4u;
        h.local_axis_min = -0.5f;
        h.local_axis_max = 0.5f;
        h.range_start = 0.25f;
        h.range_end = 0.75f;
        return h;
    }
}

int main()
{
    logger::InitLogger(OS_TEXT("TestSplineBatchAbi"));
    GLogInfo(u8"=== sc-sabi: new Spline batch and dual-pool ABI ===");

    Check(sizeof(SplineBatchHeader) == 32u && alignof(SplineBatchHeader) == 16u,
          "batch header is 32 B / 16 B aligned");
    Check(offsetof(SplineBatchHeader, version) == 0u
          && offsetof(SplineBatchHeader, flags) == 4u
          && offsetof(SplineBatchHeader, forward_axis) == 8u
          && offsetof(SplineBatchHeader, instance_count) == 12u
          && offsetof(SplineBatchHeader, local_axis_min) == 16u
          && offsetof(SplineBatchHeader, range_end) == 28u,
          "header scalar offsets are frozen");
    Check(sizeof(SplineBatchInstanceRow) == 80u && alignof(SplineBatchInstanceRow) == 16u,
          "instance row is 80 B / 16 B aligned");
    Check(offsetof(SplineBatchInstanceRow, curve_row) == 0u
          && offsetof(SplineBatchInstanceRow, flags) == 4u
          && offsetof(SplineBatchInstanceRow, reserved0) == 8u
          && offsetof(SplineBatchInstanceRow, reserved1) == 12u
          && offsetof(SplineBatchInstanceRow, local_to_batch) == 16u,
          "instance row scalar offsets are frozen");
    Check(sizeof(SplineCurveRow) == 16u && sizeof(SplineSectionRow) == 128u,
          "existing curve/section pool rows stay 16 B / 128 B");
    Check(kSplineCurvePoolCapacity == 4097u && kSplineCurveUsableRows == 4096u
          && kSplineSectionPoolCapacity == 262145u && kSplineSectionUsableRows == 262144u
          && kSplineMaxSectionsPerCurve == 100000u,
          "dual-pool physical capacities include the sentinel row");
    Check(kSplineBatchInstanceTableOffset == 32u && kSplineBatchMaxInstances == 65535u,
          "instance table starts after the header and is bounded");

    SplineBatchHeader header = ValidHeader();
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::Ok,
          "valid batch header accepted");
    header.version = 2u;
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::VersionMismatch,
          "unknown batch version rejected");
    header = ValidHeader(); header.flags = 1u;
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::UnsupportedFlags,
          "unsupported flags rejected");
    header = ValidHeader(); header.forward_axis = 3u;
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::InvalidForwardAxis,
          "unknown forward axis rejected");
    header = ValidHeader(); header.instance_count = 0u;
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::InvalidInstanceCount,
          "zero instance count rejected");
    header = ValidHeader(); header.instance_count = kSplineBatchMaxInstances + 1u;
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::InvalidInstanceCount,
          "instance count over 65535 rejected");
    header = ValidHeader(); header.local_axis_max = header.local_axis_min;
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::InvalidAxisRange,
          "degenerate source axis rejected");
    header = ValidHeader(); header.local_axis_max = std::numeric_limits<float>::infinity();
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::InvalidAxisRange,
          "non-finite source axis rejected");
    header = ValidHeader(); header.range_start = 0.8f; header.range_end = 0.2f;
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::InvalidDeformRange,
          "reversed deform range rejected");
    header = ValidHeader(); header.range_end = 1.01f;
    Check(ValidateSplineBatchHeader(header) == SplineBatchLayoutError::InvalidDeformRange,
          "deform range above one rejected");

    SplineBatchInstanceRow row;
    row.curve_row = 1u;
    Check(ValidateSplineBatchInstanceRow(row, 4u) == SplineBatchLayoutError::Ok,
          "valid instance row accepted");
    row.curve_row = 0u;
    Check(ValidateSplineBatchInstanceRow(row, 4u) == SplineBatchLayoutError::InvalidCurveRow,
          "curve row zero sentinel rejected");
    row.curve_row = kSplineCurvePoolCapacity;
    Check(ValidateSplineBatchInstanceRow(row, 4u) == SplineBatchLayoutError::InvalidCurveRow,
          "curve row past curve pool capacity rejected");
    row.curve_row = 4096u;
    Check(ValidateSplineBatchInstanceRow(row, 4u) == SplineBatchLayoutError::Ok,
          "last usable curve row accepted");
    row.flags = 1u;
    Check(ValidateSplineBatchInstanceRow(row, 4u) == SplineBatchLayoutError::InvalidInstanceRow,
          "instance flags must be zero in v1");
    row.flags = 0u; row.reserved0 = 1u;
    Check(ValidateSplineBatchInstanceRow(row, 4u) == SplineBatchLayoutError::InvalidInstanceRow,
          "reserved instance fields must be zero");
    row.reserved0 = 0u; row.local_to_batch[5] = std::numeric_limits<float>::quiet_NaN();
    Check(ValidateSplineBatchInstanceRow(row, 4u) == SplineBatchLayoutError::InvalidInstanceRow,
          "non-finite local transform rejected by ABI");

    uint64_t bytes = 0u;
    Check(GetSplineBatchBytes(1u, bytes) && bytes == 112u, "one-instance table is 32 + 80 bytes");
    Check(GetSplineBatchBytes(kSplineBatchMaxInstances, bytes)
          && bytes == 32ull + 65535ull * 80ull,
          "maximum instance table bytes are exact");
    Check(!GetSplineBatchBytes(0u, bytes) && bytes == 0u, "zero instance table rejected");
    Check(!GetSplineBatchBytes(kSplineBatchMaxInstances + 1u, bytes),
          "over-limit table rejected");

    uint32_t local = 99u;
    Check(ResolveSplineBatchInstanceIndex(2u, 2u, 3u, local) && local == 0u,
          "first global instance maps to local zero");
    Check(ResolveSplineBatchInstanceIndex(4u, 2u, 3u, local) && local == 2u,
          "last global instance maps to count-1");
    Check(!ResolveSplineBatchInstanceIndex(1u, 2u, 3u, local) && local == 0u,
          "instance before first_instance rejected");
    Check(!ResolveSplineBatchInstanceIndex(5u, 2u, 3u, local) && local == 0u,
          "instance past batch count rejected");
    Check(ResolveSplineBatchL2WIndex(4u) == 4u,
          "L2W index table keeps absolute gl_InstanceIndex without double offset");

    AnsiString glsl;
    const bool glsl_read = ReadSource(OS_TEXT("ShaderLibrary/contract/spline_batch_contract.glsl"), glsl);
    Check(glsl_read, "GLSL batch contract readable");
    if (glsl_read)
    {
        Check(Contains(glsl, "#define HGL_SPLINE_BATCH_VERSION 1u")
              && Contains(glsl, "#define HGL_SPLINE_BATCH_HEADER_BYTES 32u")
              && Contains(glsl, "#define HGL_SPLINE_BATCH_INSTANCE_BYTES 80u")
              && Contains(glsl, "#define HGL_SPLINE_BATCH_INSTANCE_TABLE_OFFSET 32u")
              && Contains(glsl, "#define HGL_SPLINE_BATCH_MAX_INSTANCES 65535u")
              && Contains(glsl, "#define HGL_SPLINE_CURVE_POOL_CAPACITY 4097u")
              && Contains(glsl, "#define HGL_SPLINE_SECTION_POOL_CAPACITY 262145u")
              && Contains(glsl, "#define HGL_SPLINE_MAX_SECTIONS_PER_CURVE 100000u"),
              "GLSL macros mirror batch and pool constants");
        Check(Contains(glsl, "buffer_reference_align=16")
              && Contains(glsl, "mat4 local_to_batch;")
              && ContainsInOrder(glsl, "uint curve_row;", "mat4 local_to_batch;")
              && ContainsInOrder(glsl, "float local_axis_min;", "float range_end;"),
              "GLSL structs mirror header scalar order and aligned instance transform");
        Check(Contains(glsl, "uint SplineBatchInstanceIndex(uint global_instance_index, uint first_instance)")
              && Contains(glsl, "return global_instance_index - first_instance;")
              && Contains(glsl, "uint SplineBatchL2WIndex(uint global_instance_index)")
              && Contains(glsl, "return global_instance_index;"),
              "GLSL helper distinguishes batch-local instance lookup from absolute L2W lookup");
    }

    AnsiString pipeline_cpp;
    const bool pipeline_read = ReadSource(OS_TEXT("src/ecs/support/spline/SplineMeshRenderPipeline.cpp"), pipeline_cpp);
    Check(pipeline_read
          && Contains(pipeline_cpp, "candidate_world_")
          && Contains(pipeline_cpp, "SplineCandidateVersion")
          && Contains(pipeline_cpp, "SplineBatchDrawPassBinding")
          && Contains(pipeline_cpp, "DrawMeshTasksIndirectCount")
          && !Contains(pipeline_cpp, "SplineGPUHeaderCPU")
          && !Contains(pipeline_cpp, "instance_stride_sections"),
          "production Spline pipeline consumes the candidate batch ABI");

    if (failed == 0)
    {
        GLogInfo(u8"=== TestSplineBatchAbi: %d checks passed ===", checks);
        return 0;
    }
    GLogError(u8"=== TestSplineBatchAbi: %d checks, %d failed ===", checks, failed);
    return 1;
}
