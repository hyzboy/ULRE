# Uses CreateProject macro from example/CMakeLists.txt.

ulre_example_project(LoadModel

    SOURCES LoadModel.cpp

    LIBS ULRE.Work ULRE.ECS.Render.Vulkan ULRE.ECS.Render ULRE.ECS.Core ULRE.Render.Vulkan ULRE.Scene.Vulkan ULRE.Asset.Data ULRE.Scene.Core ULRE.ShaderMaterialData CMCore CMCoreType CMHash ${HGL_MATH_LIB}
    CAPABILITIES SHADER_PROGRAM_BUILD)
if(TARGET GLTFConvert AND TARGET AssetBakeTool AND TARGET LoadModel)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_custom_target(LoadModelMeshletPipelineCheck
            COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/VerifyMeshletPipeline.py"
                    --converter "$<TARGET_FILE:GLTFConvert>" --baker "$<TARGET_FILE:AssetBakeTool>" --loader "$<TARGET_FILE:LoadModel>"
            DEPENDS GLTFConvert AssetBakeTool LoadModel
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            VERBATIM)
    endif()
endif()
