# Example validation gates, moved from example/ CMake test hooks.
option(ULRE_ENABLE_GPU_SYNC_VALIDATION_TEST "Enable the interactive Vulkan synchronization validation test" OFF)
option(ULRE_ENABLE_RENDER_BOUND_BOX_TEST "Run bounding-box line topology regression on a real Vulkan device" OFF)
option(ULRE_ENABLE_GPU_MODEL_MULTI_MATERIAL_TEST "Run multi-material regression on a real Vulkan device" OFF)
option(ULRE_ENABLE_GPU_MODEL_STRESS_TEST "Register GPU model stress test (chessboard + dice, needs real GPU)" OFF)

if(ULRE_ENABLE_GPU_MODEL_STRESS_TEST AND NOT ULRE_ENABLE_PROFILING)
    message(WARNING
        "GPUModelChessboardStress requires ULRE_ENABLE_PROFILING=ON; test will not be registered.")
endif()

if(TARGET LoadedFileManagerTest)
    add_test(NAME LoadedFileManagerTest
        COMMAND LoadedFileManagerTest
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(LoadedFileManagerTest PROPERTIES TIMEOUT 60)
endif()

if(ULRE_ENABLE_GPU_SYNC_VALIDATION_TEST AND TARGET GPUDrivenCull)
    add_test(NAME GPUCullSyncValidation
        COMMAND ${CMAKE_COMMAND}
            "-DEXAMPLE=$<TARGET_FILE:GPUDrivenCull>"
            "-DRUNTIME_DIR=${ULRE_RUNTIME_PATH}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/GPUCullSyncValidation.cmake")
    set_tests_properties(GPUCullSyncValidation PROPERTIES
        LABELS "vulkan;integration" RUN_SERIAL TRUE TIMEOUT 150)
endif()

if(ULRE_ENABLE_RENDER_BOUND_BOX_TEST AND TARGET RenderBoundBox)
    add_test(NAME RenderBoundBoxIntegration
        COMMAND ${CMAKE_COMMAND}
            "-DEXAMPLE=$<TARGET_FILE:RenderBoundBox>"
            "-DRUNTIME_DIR=${ULRE_RUNTIME_PATH}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/RenderBoundBoxValidate.cmake")
    set_tests_properties(RenderBoundBoxIntegration PROPERTIES
        LABELS "vulkan;integration;render" RUN_SERIAL TRUE TIMEOUT 140)
endif()

if(ULRE_ENABLE_GPU_MODEL_MULTI_MATERIAL_TEST AND TARGET GPUModelMultiMaterial)
    add_test(NAME GPUModelMultiMaterialIntegration
        COMMAND ${CMAKE_COMMAND}
            "-DEXAMPLE=$<TARGET_FILE:GPUModelMultiMaterial>"
            "-DRUNTIME_DIR=${ULRE_RUNTIME_PATH}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/GPUModelMultiMaterialValidate.cmake")
    set_tests_properties(GPUModelMultiMaterialIntegration PROPERTIES
        LABELS "vulkan;integration;gpu-model" RUN_SERIAL TRUE TIMEOUT 380)
endif()

if(ULRE_ENABLE_GPU_MODEL_STRESS_TEST AND ULRE_ENABLE_PROFILING AND TARGET ChessboardStress)
    add_test(NAME GPUModelChessboardStress
        COMMAND ${CMAKE_COMMAND}
            "-DEXAMPLE=$<TARGET_FILE:ChessboardStress>"
            "-DRUNTIME_DIR=${ULRE_RUNTIME_PATH}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/ChessboardStressValidate.cmake")
    set_tests_properties(GPUModelChessboardStress PROPERTIES
        LABELS "vulkan;integration;stress" RUN_SERIAL TRUE TIMEOUT 300)
endif()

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
