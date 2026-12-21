if(NOT TARGET AssetToolsCommon OR NOT TARGET ULRE.Scene.Vulkan OR NOT TARGET ULRE.ShaderMaterialData)
    message(STATUS "AssetBakeTool: required asset/model targets are unavailable; skipping")
    return()
endif()

add_executable(AssetBakeTool AssetBakeTool.cpp)

target_include_directories(AssetBakeTool PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../inc"
)

target_link_libraries(AssetBakeTool PRIVATE
    AssetToolsCommon
    ULRE.Scene.Vulkan
    ULRE.ShaderMaterialData
    CMCore
    CMAssetsManage
    CMHash
)

set_target_properties(AssetBakeTool PROPERTIES FOLDER "ULRE/Tools")

if(MSVC)
    set_target_properties(AssetBakeTool PROPERTIES
        VS_DEBUGGER_WORKING_DIRECTORY "${ULRE_RUNTIME_PATH}")
endif()
