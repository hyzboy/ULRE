add_library(ULRE.Render.Planning INTERFACE)
target_include_directories(ULRE.Render.Planning INTERFACE ${ROOT_INCLUDE_PATH})
target_link_libraries(ULRE.Render.Planning
    INTERFACE
        ULRE.Scene.Core
        ULRE.Render.Contracts
        ULRE.ShaderMaterialData
        CMCore
        CMMath)

if(BUILD_TESTING)
    add_executable(TestRenderPlanningStandalone
        tests/TestRenderPlanningStandalone.cpp
        tests/HeaderBatchOrdering.cpp
        tests/HeaderBatchPlanning.cpp
        tests/HeaderMaterialSelectionFacts.cpp
        tests/HeaderMaterialSelectionPolicy.cpp
        tests/HeaderRenderPassSlot.cpp
        tests/HeaderRenderStrategyTable.cpp
        tests/HeaderPassPlan.cpp
        tests/HeaderBoundingVolumeCull.cpp)
    target_link_libraries(TestRenderPlanningStandalone PRIVATE ULRE.Render.Planning)
    set_target_properties(TestRenderPlanningStandalone PROPERTIES
        FOLDER "ULRE/Tests/Render")
    add_test(NAME TestRenderPlanningStandalone COMMAND TestRenderPlanningStandalone)
    set_tests_properties(TestRenderPlanningStandalone PROPERTIES
        LABELS "architecture;render;planning" TIMEOUT 30)
endif()
