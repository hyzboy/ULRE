// ModelPackView.h — validated, read-only view of an MDL4 model pack.
//
// This is the single schema validation entry point for model assembly,
// dependency extraction, load planning and material binding. The view keeps
// pointers into the header/payload buffers; callers keep those buffers alive.
#pragma once

#include <hgl/scene/SceneIncludes.h>
#include <hgl/scene/mesh/ModelPackFormat.h>
#include <hgl/type/String.h>

namespace hgl::scene::modelpack
{
    enum class ModelPackError : uint32_t
    {
        Ok = 0,
        InvalidArgument,
        UnsupportedVersion,
        BadMagic,
        BadHeader,
        BadDirectory,
        DuplicateTable,
        MissingTable,
        BadTableRange,
        BadStride,
        BadTableSize,
        BadNameTable,
        BadStringRef,
        BadIndex,
        BadNode,
        BadMaterial,
        BadGeometry,
        BadExtension,
    };

    struct ModelPackDiagnostic
    {
        ModelPackError code = ModelPackError::Ok;
        uint32_t table_type = 0;
        uint32_t row = 0xFFFFFFFFu;
    };

    struct ModelPackView
    {
        ModelPackHeader header{};
        const ModelTableDesc *dir = nullptr;
        uint32_t dir_count = 0;

        const uint8_t *name_table = nullptr;
        uint32_t name_table_size = 0;
        uint32_t name_count = 0;

        const PackedNode *nodes = nullptr;
        uint32_t node_count = 0;
        const int32_t *node_prim_index = nullptr;
        uint32_t node_prim_index_count = 0;
        const int32_t *node_child_index = nullptr;
        uint32_t node_child_index_count = 0;
        const int32_t *roots = nullptr;
        uint32_t root_count = 0;

        const PackedTRS *trs = nullptr;
        uint32_t trs_count = 0;
        const uint8_t *bounds = nullptr;
        uint32_t bounds_count = 0;

        const PackedPrimitive *primitives = nullptr;
        uint32_t primitive_count = 0;
        const PackedMaterial *materials = nullptr;
        uint32_t material_count = 0;
        const PackedGeometry *geometries = nullptr;
        uint32_t geometry_count = 0;

        const uint8_t *string_pool = nullptr;
        uint32_t string_pool_size = 0;

        const PackedModelBoundsSummary *bounds_summary = nullptr;
        const PackedSimpleCollider *simple_colliders = nullptr;
        uint32_t simple_collider_count = 0;
        const PackedCollisionRef *collision_refs = nullptr;
        uint32_t collision_ref_count = 0;
        const PackedSkeletonRef *skeleton_refs = nullptr;
        uint32_t skeleton_ref_count = 0;
        const PackedAnimRef *anim_refs = nullptr;
        uint32_t anim_ref_count = 0;
    };

    const char *GetModelPackErrorName(ModelPackError code);

    /// Validate header, directory, all core tables, cross-table indices and
    /// known optional extension layouts. Does not allocate or touch GPU state.
    bool ParseModelPack(const void *header_raw, uint32_t header_len,
                        const void *payload_raw, uint32_t payload_len,
                        ModelPackView &out, ModelPackDiagnostic *diag = nullptr);

    /// Copy a validated StringPool range (UTF-8 bytes, no terminator).
    bool GetModelPackString(const ModelPackView &view,
                            uint32_t offset, uint32_t length, AnsiString &out);

    /// Copy a NameTable row into out.
    bool GetModelPackName(const ModelPackView &view, int32_t name_index, AnsiString &out);

    bool IsModelPackRelativePath(const char *path, uint32_t length, const char *required_suffix);
}
