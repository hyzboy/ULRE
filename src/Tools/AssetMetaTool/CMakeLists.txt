if(NOT TARGET AssetToolsCommon OR NOT TARGET ULRE.SceneGraph)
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
    ULRE.SceneGraph
    ULRE.ShaderMaterialData
    CMCore
    CMAssetsManage
    CMHash
)

set_target_properties(AssetMetadataExtract PROPERTIES FOLDER "ULRE/Tools")
