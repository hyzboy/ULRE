if(NOT TARGET AssetToolsCommon OR NOT TARGET ULRE.Scene.Vulkan)
    message(STATUS "AssetMetaTool: required asset/model targets are unavailable; skipping")
    return()
endif()

add_library(AssetMetadataExtract STATIC AssetMetadata.cpp)

target_include_directories(AssetMetadataExtract PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/../../../inc"
)

target_link_libraries(AssetMetadataExtract PUBLIC
    AssetToolsCommon
    ULRE.Scene.Vulkan
    ULRE.ShaderMaterialData
    CMCore
    CMAssetsManage
    CMHash
)

set_target_properties(AssetMetadataExtract PROPERTIES FOLDER "ULRE/Tools")

add_executable(AssetMetaTool main.cpp)
target_link_libraries(AssetMetaTool PRIVATE
    AssetMetadataExtract
    AssetToolsCommon
    ULRE.Scene.Vulkan
    ULRE.ShaderMaterialData
    CMCore
    CMAssetsManage
    CMHash
)

set_target_properties(AssetMetaTool PROPERTIES
    FOLDER "ULRE/Tools"
)

if(MSVC)
    set_target_properties(AssetMetaTool PROPERTIES
        VS_DEBUGGER_WORKING_DIRECTORY "${ULRE_RUNTIME_PATH}")
endif()
