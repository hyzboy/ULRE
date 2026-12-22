SET(WORK_INCLUDE_PATH ${ROOT_INCLUDE_PATH}/hgl/app)

SET(WORK_SOURCE	${WORK_INCLUDE_PATH}/WorkObject.h
                ${WORK_INCLUDE_PATH}/WorkManager.h
                ${WORK_INCLUDE_PATH}/AppFramework.h
                AppFramework.cpp
                WorkObject.cpp
                WorkManager.cpp)

add_cm_library(ULRE.Work "ULRE" ${WORK_SOURCE})
target_include_directories(ULRE.Work PUBLIC ${ROOT_INCLUDE_PATH})

target_link_libraries(ULRE.Work
    PUBLIC
        CMCoreType
        CMMath
        CMCore
        ULRE.Render.Contracts
        ULRE.Render.Vulkan
        ULRE.Scene.Vulkan
        ULRE.World.Core
        ULRE.ECS.Render.Vulkan
    PRIVATE
        ULRE.Debug
        CMAssetsManage
        ULRE.ShaderCompiler)

if(TARGET ULRE.Render.DebugBridge)
    target_link_libraries(ULRE.Work PRIVATE ULRE.Render.DebugBridge)
endif()

if(TARGET ULRE.ShaderProgramBuild)
    target_link_libraries(ULRE.Work PRIVATE ULRE.ShaderProgramBuild)
endif()