ulre_example_project(TextureQuad
    SOURCES TextureQuad.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Scene.Vulkan CMCore ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureRect
    SOURCES TextureRect.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.ShaderMaterialData ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureRectArray
    SOURCES TextureRectArray.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMMath ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureArrayStreaming
    SOURCES TextureArrayStreaming.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.ShaderMaterialData CMAssetsManage CMCore ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureMipLevels
    SOURCES TextureMipLevels.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Scene.Vulkan ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMMath ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(AsyncTextureUpload
    SOURCES AsyncTextureUpload.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.ShaderMaterialData CMAssetsManage CMCore ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureAsync2D
    SOURCES TextureAsync2D.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureMipStream2D
    SOURCES TextureMipStream2D.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureMipStreamCube
    SOURCES TextureMipStreamCube.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureMipStreamOcta
    SOURCES TextureMipStreamOcta.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureMipStreamAuto
    SOURCES TextureMipStreamAuto.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureMipStreamArray
    SOURCES TextureMipStreamArray.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureAsyncCube
    SOURCES TextureAsyncCube.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureAsyncOcta
    SOURCES TextureAsyncOcta.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.ShaderMaterialData CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
ulre_example_project(TextureAsyncArray
    SOURCES TextureAsyncArray.cpp
    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Scene.Assets ULRE.ShaderMaterialData CMCore CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)