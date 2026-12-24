# Render planning tests (moved from src/Render/Planning/CMakeLists.txt).
if(NOT BUILD_TESTING)
    return()
endif()

if(BUILD_TESTING)
    add_executable(TestRenderPlanningStandalone
        ${CMAKE_CURRENT_SOURCE_DIR}/TestRenderPlanningStandalone.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/HeaderBatchOrdering.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/HeaderBatchPlanning.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/HeaderMaterialSelectionFacts.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/HeaderMaterialSelectionPolicy.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/HeaderRenderPassSlot.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/HeaderRenderStrategyTable.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/HeaderPassPlan.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/HeaderBoundingVolumeCull.cpp)
    target_link_libraries(TestRenderPlanningStandalone PRIVATE ULRE.Render.Planning)
    set_target_properties(TestRenderPlanningStandalone PROPERTIES
        FOLDER "ULRE/Tests/Render")
    add_test(NAME TestRenderPlanningStandalone COMMAND TestRenderPlanningStandalone)
    set_tests_properties(TestRenderPlanningStandalone PROPERTIES
        LABELS "architecture;render;planning" TIMEOUT 30)
endif()

