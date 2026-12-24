# WorldAssembly tests (moved from src/WorldAssembly/CMakeLists.txt).
if(NOT BUILD_TESTING)
    return()
endif()

if(BUILD_TESTING)
    add_executable(TestSceneVulkanContextConsumer ${CMAKE_CURRENT_SOURCE_DIR}/GraphicsContextConsumer.cpp)
    target_link_libraries(TestSceneVulkanContextConsumer PRIVATE ULRE.Scene.Vulkan)
    add_test(NAME TestSceneVulkanContextConsumer
        COMMAND TestSceneVulkanContextConsumer
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

    add_executable(TestWorldAssemblyOffscreenConsumer ${CMAKE_CURRENT_SOURCE_DIR}/OffscreenConsumer.cpp)
    target_link_libraries(TestWorldAssemblyOffscreenConsumer PRIVATE ULRE.WorldAssembly)
    add_test(NAME TestWorldAssemblyOffscreenConsumer
        COMMAND TestWorldAssemblyOffscreenConsumer
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

    add_executable(TestWorldAssemblyLevelConsumer ${CMAKE_CURRENT_SOURCE_DIR}/LevelConsumer.cpp)
    target_link_libraries(TestWorldAssemblyLevelConsumer PRIVATE ULRE.WorldAssembly)
    add_test(NAME TestWorldAssemblyLevelConsumer
        COMMAND TestWorldAssemblyLevelConsumer
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

    add_executable(TestWorldAssemblyGizmoConsumer ${CMAKE_CURRENT_SOURCE_DIR}/GizmoConsumer.cpp)
    target_link_libraries(TestWorldAssemblyGizmoConsumer PRIVATE ULRE.WorldAssembly)
    add_test(NAME TestWorldAssemblyGizmoConsumer
        COMMAND TestWorldAssemblyGizmoConsumer
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})

    set_tests_properties(
        TestSceneVulkanContextConsumer
        TestWorldAssemblyOffscreenConsumer
        TestWorldAssemblyLevelConsumer
        TestWorldAssemblyGizmoConsumer
        PROPERTIES LABELS "architecture" TIMEOUT 60)
endif()

