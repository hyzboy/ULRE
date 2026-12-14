#ifndef HGL_CLUSTER_LOD_SELECTION_GLSL
#define HGL_CLUSTER_LOD_SELECTION_GLSL

#include "contract/engine_constants.glsl"

const uint CLUSTER_LOD_HEADER_WORDS = 16u;

layout(buffer_reference, scalar, buffer_reference_align=16) coherent buffer ClusterLodScratch
{
    uint words[];
};

uint ClusterLodListRow(ClusterLodScratch scratch, uint row)
{
    return scratch.words[CLUSTER_LOD_HEADER_WORDS + row];
}

uint ClusterLodSelectedBase(ClusterLodScratch scratch, uint row)
{
    return scratch.words[CLUSTER_LOD_HEADER_WORDS + scratch.words[11] + row];
}

bool ClusterLodFailed(ClusterLodScratch scratch)
{
    return scratch.words[4] != 0u || scratch.words[5] != 0u;
}

#endif
