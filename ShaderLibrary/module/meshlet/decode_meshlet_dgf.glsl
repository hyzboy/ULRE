// ShaderLibrary/module/meshlet/decode_meshlet_dgf.glsl
//
// AMD DGF (Dense Geometry Format) 128B block software decoder (GLSL port of
// DGF-SDK samples/SampleFramework/shaders/DGFDecompression.hlsl).
// This is the cross-vendor rasterization path: it works on every Mesh Shader
// capable GPU regardless of VK_AMDX_dense_geometry_format support.

#ifndef ULRE_DECODE_MESHLET_DGF_GLSL
#define ULRE_DECODE_MESHLET_DGF_GLSL

#include "module/descriptor/ssbo/dgf_block_row.glsl"

#define DGF_CTRL_RESTART   0u
#define DGF_CTRL_EDGE1     1u
#define DGF_CTRL_EDGE2     2u
#define DGF_CTRL_BACKTRACK 3u
#define DGF_MAX_TRIS       64u
#define DGF_HEADER_SIZE    20u

struct DGFHeader
{
    uvec3 bitsPerComponent;
    uint  numTriangles;
    uint  numVerts;
    uint  bitsPerIndex;
    ivec3 anchor;
    float scale;
    uint  primIDBase;
    uint  userData;
    uint  bitSize;
    uint  geomIDMeta;
    bool  haveGeomIDPalette;
};

struct DGFBlockInfo
{
    DGFHeader header;
    uint block_row;
    uint bitsPerVertex;
    uint vertexBitStart;
    uint geomIDBitStart;
    uint indexBitStart;
};

uint DgfLoadWord(ClusterDgfBlockBufferRef dgfBuffer, uint block_row, uint word_index)
{
    if (word_index >= 32u)
        return 0u;
    return dgfBuffer.rows[block_row].words[word_index];
}

uint DgfAlign(uint dw0, uint dw1, uint misalign)
{
    uint64_t pack = (uint64_t(dw1) << 32u) | uint64_t(dw0);
    return uint(pack >> (misalign & 31u));
}

uint DgfByteAlign(uint numBits)
{
    return (numBits + 7u) & ~7u;
}

int DgfFirstBitHigh64(uint64_t v)
{
    int high = findMSB(uint(v >> 32u));
    if (high != -1)
        return high + 32;
    return findMSB(uint(v));
}

DGFHeader DgfLoadHeader(ClusterDgfBlockBufferRef dgfBuffer, uint block_row)
{
    DGFHeader result;
    const uint h0 = DgfLoadWord(dgfBuffer, block_row, 0u);
    const uint h1 = DgfLoadWord(dgfBuffer, block_row, 1u);
    const uint h2 = DgfLoadWord(dgfBuffer, block_row, 2u);
    const uint h3 = DgfLoadWord(dgfBuffer, block_row, 3u);
    const uint h4 = DgfLoadWord(dgfBuffer, block_row, 4u);
    const uint h5 = DgfLoadWord(dgfBuffer, block_row, 5u);

    result.numTriangles = ((h0 >> 16u) & 0x3Fu) + 1u;
    result.numVerts = ((h0 >> 10u) & 0x3Fu) + 1u;
    result.bitsPerIndex = ((h0 >> 8u) & 3u) + 3u;
    result.bitsPerComponent.x = (h2 & 0xFu) + 1u;
    result.bitsPerComponent.y = ((h2 >> 4u) & 0xFu) + 1u;
    result.bitsPerComponent.z = (h3 & 0xFu) + 1u;
    result.anchor.x = int(h1) >> 8;
    result.anchor.y = int(h2) >> 8;
    result.anchor.z = int(h3) >> 8;
    const uint scale_bits = (h1 & 0xFFu) << 23u;
    result.scale = uintBitsToFloat(scale_bits);
    result.primIDBase = h4 & ((1u << 29u) - 1u);
    const uint haveUserData = (h4 >> 29u) & 1u;
    result.userData = haveUserData * h5;
    result.bitSize = 32u * (5u + haveUserData);
    result.haveGeomIDPalette = (h3 & 0x80u) != 0u;
    result.geomIDMeta = h0 >> 22u;
    return result;
}

uint DgfComputeGeomIDPaletteSize(DGFHeader header)
{
    const uint numGeomIDs = (header.geomIDMeta >> 5u) + 1u;
    const uint prefixBitSize = header.geomIDMeta & 0x1Fu;
    const uint payloadBitSize = 25u - prefixBitSize;
    const int high = findMSB(numGeomIDs - 1u);
    const uint indexBitSize = (high >= 0) ? uint(high + 1) : 0u;
    const uint paletteSize = DgfByteAlign(
        numGeomIDs * payloadBitSize + header.numTriangles * indexBitSize + prefixBitSize);
    return header.haveGeomIDPalette ? paletteSize : 0u;
}

DGFBlockInfo DgfLoadBlockInfo(ClusterDgfBlockBufferRef dgfBuffer, uint block_row)
{
    DGFBlockInfo result;
    result.block_row = block_row;
    result.header = DgfLoadHeader(dgfBuffer, block_row);
    result.bitsPerVertex = result.header.bitsPerComponent.x
                         + result.header.bitsPerComponent.y
                         + result.header.bitsPerComponent.z;

    const uint vertexBitSize = DgfByteAlign(result.header.numVerts * result.bitsPerVertex);
    const uint geomIDPaletteSize = DgfComputeGeomIDPaletteSize(result.header);
    result.vertexBitStart = result.header.bitSize;
    result.geomIDBitStart = result.vertexBitStart + vertexBitSize;
    result.indexBitStart = result.geomIDBitStart + geomIDPaletteSize;
    return result;
}

uint DgfLoadIndex(ClusterDgfBlockBufferRef dgfBuffer, DGFBlockInfo s, uint bitPos, uint bitsPerIndex)
{
    const uint dwordPos = bitPos / 32u;
    const uint dw0 = DgfLoadWord(dgfBuffer, s.block_row, dwordPos);
    const uint dw1 = DgfLoadWord(dgfBuffer, s.block_row, dwordPos + 1u);
    const uint M = (1u << bitsPerIndex) - 1u;
    return DgfAlign(dw0, dw1, bitPos) & M;
}

uint DgfScanIsFirstLane(uint ibAddress, uint if0, uint if1, uint if2, uint if3, uint if4, out bool isFirst)
{
    uint prefix = min(ibAddress, 3u);
    isFirst = ibAddress < 3u;
    uint bits = if0;
    uint start = 3u;
    for (uint chunk = 0u; chunk < 5u; ++chunk)
    {
        if (chunk == 1u) { bits = if1; start = 35u; }
        else if (chunk == 2u) { bits = if2; start = 67u; }
        else if (chunk == 3u) { bits = if3; start = 99u; }
        else if (chunk == 4u) { bits = if4; start = 131u; }

        const uint maskedBits = (ibAddress < start) ? 0u : bits;
        const uint offset = ibAddress - start;
        const uint mask = (offset < 32u) ? (1u << offset) : 0u;
        prefix += bitCount(maskedBits & (mask - 1u));
        isFirst = isFirst || ((maskedBits & mask) != 0u);
    }
    return prefix;
}

uint DgfDemuxLane(ClusterDgfBlockBufferRef dgfBuffer, DGFBlockInfo s, uint ibAddress,
                  uint if0, uint if1, uint if2, uint if3, uint if4)
{
    bool isFirst;
    const uint prefixCount = DgfScanIsFirstLane(ibAddress, if0, if1, if2, if3, if4, isFirst);
    if (isFirst)
        return prefixCount;
    const uint bitPos = s.indexBitStart + (ibAddress - prefixCount) * s.header.bitsPerIndex;
    return DgfLoadIndex(dgfBuffer, s, bitPos, s.header.bitsPerIndex);
}

uvec3 DgfDemuxIndices(ClusterDgfBlockBufferRef dgfBuffer, uvec3 indices, DGFBlockInfo s)
{
    const uint numControlBits = 2u * (s.header.numTriangles - 1u);
    const uint isFirstStart = numControlBits / 32u;
    const uint ifWord = 26u - isFirstStart;
    const uint w0 = DgfLoadWord(dgfBuffer, s.block_row, ifWord + 0u);
    const uint w1 = DgfLoadWord(dgfBuffer, s.block_row, ifWord + 1u);
    const uint w2 = DgfLoadWord(dgfBuffer, s.block_row, ifWord + 2u);
    const uint w3 = DgfLoadWord(dgfBuffer, s.block_row, ifWord + 3u);
    const uint w4 = DgfLoadWord(dgfBuffer, s.block_row, ifWord + 4u);
    const uint w5 = DgfLoadWord(dgfBuffer, s.block_row, ifWord + 5u);

    const uint f0 = bitfieldReverse(w5);
    const uint f1 = bitfieldReverse(w4);
    const uint f2 = bitfieldReverse(w3);
    const uint f3 = bitfieldReverse(w2);
    const uint f4 = bitfieldReverse(w1);
    const uint f5 = bitfieldReverse(w0);

    const uint if0 = DgfAlign(f0, f1, numControlBits);
    const uint if1 = DgfAlign(f1, f2, numControlBits);
    const uint if2 = DgfAlign(f2, f3, numControlBits);
    const uint if3 = DgfAlign(f3, f4, numControlBits);
    const uint if4 = DgfAlign(f4, f5, numControlBits);

    return uvec3(
        DgfDemuxLane(dgfBuffer, s, indices.x, if0, if1, if2, if3, if4),
        DgfDemuxLane(dgfBuffer, s, indices.y, if0, if1, if2, if3, if4),
        DgfDemuxLane(dgfBuffer, s, indices.z, if0, if1, if2, if3, if4));
}

uint DgfCompact(uint x)
{
    x &= 0x55555555u;
    x = (x ^ (x >> 1u)) & 0x33333333u;
    x = (x ^ (x >> 2u)) & 0x0F0F0F0Fu;
    x = (x ^ (x >> 4u)) & 0x00FF00FFu;
    x = (x ^ (x >> 8u)) & 0x0000FFFFu;
    return x;
}

uint64_t DgfPack64(uint a, uint b, uint c, uint d)
{
    const uint64_t q0 = uint64_t(a | (b << 16u));
    const uint64_t q1 = uint64_t(c | (d << 16u));
    return (q1 << 32u) | q0;
}

void DgfExtractBits(ClusterDgfBlockBufferRef dgfBuffer, DGFBlockInfo s, out uint64_t evenBits, out uint64_t oddBits)
{
    const uint ctrl0 = bitfieldReverse(DgfLoadWord(dgfBuffer, s.block_row, 31u));
    const uint ctrl1 = bitfieldReverse(DgfLoadWord(dgfBuffer, s.block_row, 30u));
    const uint ctrl2 = bitfieldReverse(DgfLoadWord(dgfBuffer, s.block_row, 29u));
    const uint ctrl3 = bitfieldReverse(DgfLoadWord(dgfBuffer, s.block_row, 28u));
    evenBits = DgfPack64(DgfCompact(ctrl0), DgfCompact(ctrl1), DgfCompact(ctrl2), DgfCompact(ctrl3));
    oddBits = DgfPack64(DgfCompact(ctrl0 >> 1u), DgfCompact(ctrl1 >> 1u), DgfCompact(ctrl2 >> 1u), DgfCompact(ctrl3 >> 1u));
    evenBits <<= 1u;
    oddBits <<= 1u;
}

uint DgfLoadTriangleControlValues(ClusterDgfBlockBufferRef dgfBuffer, DGFBlockInfo s, uint triangleId)
{
    if (triangleId == 0u)
        return DGF_CTRL_RESTART;
    const uint storedTriangleId = triangleId - 1u;
    const uint ctrlDWord = DgfLoadWord(dgfBuffer, s.block_row, 28u + (3u - storedTriangleId / 16u));
    const uint bitIdx = 2u * (15u - (storedTriangleId & 15u));
    return (ctrlDWord >> bitIdx) & 3u;
}

uint64_t DgfSelectMask(uint i)
{
    return (~uint64_t(0)) >> ((~i) & 63u);
}

uint64_t DgfComputeVirtualCodeChanges(uint64_t isRestart, uint64_t isEdge2, uint64_t isBacktrack)
{
    const uint64_t previousIsRestart = isRestart << 1u;
    const uint64_t thisIsCopy = isBacktrack >> 1u;
    const uint64_t nextIsEdge2 = isEdge2 >> 1u;
    const uint64_t c = (thisIsCopy & nextIsEdge2) | ((~thisIsCopy) & isEdge2);
    const uint64_t p = c << 1u;
    return previousIsRestart | (p ^ c);
}

ivec3 DgfInitAccu(bool prevIsCopy, bool currentIsRestart)
{
    return ivec3(-1 + int(currentIsRestart), -1 + 2 * int(currentIsRestart),
                 2 * int(currentIsRestart) + int(prevIsCopy));
}

uint DgfComputeNRestarts(uint triIdx, uint64_t isRestart)
{
    const uint64_t m = (isRestart << 1u) & DgfSelectMask(triIdx);
    return bitCount(uint(m)) + bitCount(uint(m >> 32u));
}

ivec3 DgfComputeDSum(uint triIdx, bool prevIsCopy, uint64_t isRestart)
{
    const int nRestarts = int(DgfComputeNRestarts(triIdx, isRestart));
    return ivec3(nRestarts, 2 * nRestarts, 2 * nRestarts + int(triIdx) - int(prevIsCopy));
}

int DgfFindFirstCodeChange(uint64_t isCodeChange, uint triIdx)
{
    const uint64_t x = isCodeChange & DgfSelectMask(triIdx);
    return DgfFirstBitHigh64(x);
}

ivec2 DgfComputeRSum(int triIdx, uint64_t isBacktrack, uint64_t isRestart)
{
    triIdx--;
    const int nRestarts = int(DgfComputeNRestarts(uint(triIdx), isRestart));
    const bool prevIsCopy = ((isBacktrack >> uint(triIdx)) & 1u) != 0u;
    return ivec2(nRestarts + triIdx - int(prevIsCopy), triIdx - int(prevIsCopy));
}

uvec3 DgfControlScan(uint triIdx, uint64_t isRestart, uint64_t isEdge2, uint64_t isBacktrack)
{
    const uint64_t isEdge2Ear = (isBacktrack & (~(isEdge2 << 1u))) | ((~isBacktrack) & isEdge2);
    const uint64_t isCodeChange = DgfComputeVirtualCodeChanges(isRestart, isEdge2Ear, isBacktrack);

    const bool copy = ((isBacktrack >> (triIdx + 1u)) & 1u) != 0u;
    const uint i = triIdx - (copy ? 1u : 0u);

    const bool restart = ((isRestart >> i) & 1u) != 0u;
    const bool edge2 = ((isEdge2Ear >> i) & 1u) != 0u;
    const bool prevIsCopy = ((isBacktrack >> i) & 1u) != 0u;
    const bool nextIsEdge2 = ((isEdge2Ear >> (triIdx + 1u)) & 1u) != 0u;

    ivec3 result = DgfInitAccu(prevIsCopy, restart);
    const ivec3 dSum = DgfComputeDSum(i, prevIsCopy, isRestart);
    const ivec2 rSum = DgfComputeRSum(DgfFindFirstCodeChange(isCodeChange, i), isBacktrack, isRestart);

    result.x += (restart || !edge2) ? dSum.z : (rSum.x + dSum.x);
    result.y += (restart || edge2) ? dSum.z : (rSum.y + dSum.y);
    result.z += dSum.z;

    result.x = (copy && nextIsEdge2) ? result.z : result.x;
    result.y = (copy && !nextIsEdge2) ? result.z : result.y;
    result.z += int(copy);

    return uvec3(result);
}

struct TriangleBits
{
    uint64_t isRestart;
    uint64_t isBacktrack;
    uint64_t isEdge2;
};

TriangleBits DgfGetTriangleBitsSingleLane(ClusterDgfBlockBufferRef dgfBuffer, DGFBlockInfo s)
{
    TriangleBits result;
    uint64_t evenBits;
    uint64_t oddBits;
    DgfExtractBits(dgfBuffer, s, evenBits, oddBits);
    const uint64_t mask = (s.header.numTriangles >= 64u)
        ? ~uint64_t(0)
        : ((uint64_t(1) << s.header.numTriangles) - uint64_t(1));
    result.isRestart = (~evenBits) & (~oddBits);
    result.isBacktrack = (evenBits & oddBits) & mask;
    result.isEdge2 = evenBits & (~oddBits);
    return result;
}

uvec3 DgfGetTriangle_BitScan_Lane(ClusterDgfBlockBufferRef dgfBuffer, DGFBlockInfo s, uint triangleIndexInBlock)
{
    const TriangleBits triangleBits = DgfGetTriangleBitsSingleLane(dgfBuffer, s);
    const uvec3 indices = DgfControlScan(triangleIndexInBlock, triangleBits.isRestart,
                                         triangleBits.isEdge2, triangleBits.isBacktrack);
    return DgfDemuxIndices(dgfBuffer, indices, s);
}

vec3 DgfGetVertex(ClusterDgfBlockBufferRef dgfBuffer, DGFBlockInfo s, uint vertexIndex)
{
    const uint bitPos = s.vertexBitStart + vertexIndex * s.bitsPerVertex;
    const uint dwordPos = bitPos / 32u;
    const uint fx = DgfLoadWord(dgfBuffer, s.block_row, dwordPos + 0u);
    const uint fy = DgfLoadWord(dgfBuffer, s.block_row, dwordPos + 1u);
    const uint fz = DgfLoadWord(dgfBuffer, s.block_row, dwordPos + 2u);

    const uint dw0 = DgfAlign(fx, fy, bitPos);
    const uint dw1 = DgfAlign(fy, fz, bitPos);

    const uint64_t vert = (uint64_t(dw1) << 32u) | uint64_t(dw0);
    ivec3 v = ivec3(int(dw0), int(dw0 >> s.header.bitsPerComponent.x),
                    int(uint(vert >> (s.header.bitsPerComponent.x + s.header.bitsPerComponent.y))));
    const uint maskX = (1u << s.header.bitsPerComponent.x) - 1u;
    const uint maskY = (1u << s.header.bitsPerComponent.y) - 1u;
    const uint maskZ = (1u << s.header.bitsPerComponent.z) - 1u;
    v.x &= int(maskX);
    v.y &= int(maskY);
    v.z &= int(maskZ);
    v += s.header.anchor;
    return vec3(v) * s.header.scale;
}

#endif // ULRE_DECODE_MESHLET_DGF_GLSL
