#pragma once

#include<hgl/scene/SceneIncludes.h>

/**
 * Graph-level forward declarations that are not part of Vulkan-specific headers.
 */
namespace hgl::graph { struct CameraInfo; }   // CMMath 提供，属图形契约层

namespace hgl::scene
{
    class GraphModule;

    class BufferManager;
    class RenderPassManager;
    class GeometryManager;
    class ShaderProgramManager;
    class RenderTargetManager;
    class TextureManager;


    class TileData;

    struct Camera;

    class RenderCollector;
}
