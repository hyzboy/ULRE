add_cm_library(ULRE.Render.DebugBridge "ULRE"
    ${ROOT_INCLUDE_PATH}/hgl/render/diagnostics
    ${ROOT_INCLUDE_PATH}/hgl/render/diagnostics/DebugBridgeServer.h
    DebugBridgeServer.cpp)

target_link_libraries(ULRE.Render.DebugBridge
    PRIVATE
        ULRE.Render.Vulkan
        ULRE.ECS.Core
        ULRE.Debug
        ULRE.ShaderMaterialData
        CMUtil
        nlohmann_json::nlohmann_json)
