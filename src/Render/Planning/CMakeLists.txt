add_library(ULRE.Render.Planning INTERFACE)
target_include_directories(ULRE.Render.Planning INTERFACE ${ROOT_INCLUDE_PATH})
target_link_libraries(ULRE.Render.Planning
    INTERFACE
        ULRE.Scene.Core
        ULRE.Render.Contracts
        ULRE.ShaderMaterialData
        CMCore
        CMMath)
