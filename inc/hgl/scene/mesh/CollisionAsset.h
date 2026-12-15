#pragma once

#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/type/String.h>
#include <hgl/type/ValueArray.h>

namespace hgl::scene::collision
{
#pragma pack(push, 1)
    // Matches GLTFConvert ExportCollision.cpp CollisionHeader (version 2).
    struct CollisionHeader
    {
        uint32_t magic;        // 'L','C','O','L'
        uint32_t version;      // 2
        uint32_t mode;         // 1=trimesh, 2=convex, 3=vhacd
        uint32_t hull_count;
        uint32_t vertex_count;
        uint32_t triangle_count;
    };

    struct CollisionHullRange
    {
        uint32_t vertex_offset;
        uint32_t vertex_count;
        uint32_t index_offset;
        uint32_t index_count;
        float center[3];
    };
#pragma pack(pop)

    struct CollisionAsset
    {
        uint32_t mode = 0;
        ValueArray<float> vertices;        // xyz per vertex
        ValueArray<uint32_t> indices;      // triangle indices
        ValueArray<CollisionHullRange> hulls;

        void Clear()
        {
            mode = 0;
            vertices.Clear();
            indices.Clear();
            hulls.Clear();
        }
    };

    /// Load a standalone `.collision` MiniPack (complex collision sidecar).
    bool LoadCollisionAsset(const OSString &path, CollisionAsset &out, AnsiString *error = nullptr);

    /// Load simple colliders baked into a `.model` MiniPack (SimpleColliderTable(30)).
    bool LoadModelSimpleColliders(const OSString &modelPath,
                                  ValueArray<modelpack::PackedSimpleCollider> &out,
                                  AnsiString *error = nullptr);

    /// Load external collision content-hash references baked into `.model` (CollisionRefTable(35)).
    bool LoadModelCollisionRefs(const OSString &modelPath,
                                ValueArray<modelpack::PackedCollisionRef> &out,
                                AnsiString *error = nullptr);
}

