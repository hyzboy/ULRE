# AssetRuntime tests (moved from src/AssetRuntime/CMakeLists.txt).
if(NOT BUILD_TESTING)
    return()
endif()

if(BUILD_TESTING)
    add_executable(TestAssetRequestBroker ${CMAKE_CURRENT_SOURCE_DIR}/TestAssetRequestBroker.cpp)
    target_link_libraries(TestAssetRequestBroker PRIVATE ULRE.Asset.Runtime CMCore)
    add_test(NAME TestAssetRequestBroker COMMAND TestAssetRequestBroker)
    set_tests_properties(TestAssetRequestBroker PROPERTIES LABELS "architecture;asset" TIMEOUT 60)

    add_executable(TestAssetReadService ${CMAKE_CURRENT_SOURCE_DIR}/TestAssetReadService.cpp)
    target_link_libraries(TestAssetReadService PRIVATE ULRE.Asset.Runtime CMAssetsManage CMUtil CMCore)
    add_test(NAME TestAssetReadService COMMAND TestAssetReadService)
    set_tests_properties(TestAssetReadService PROPERTIES LABELS "architecture;asset" TIMEOUT 60)

    add_executable(TestAssetPrimitiveReadiness ${CMAKE_CURRENT_SOURCE_DIR}/TestAssetPrimitiveReadiness.cpp)
    target_link_libraries(TestAssetPrimitiveReadiness PRIVATE ULRE.Asset.Runtime CMCore)
    add_test(NAME TestAssetPrimitiveReadiness COMMAND TestAssetPrimitiveReadiness)
    set_tests_properties(TestAssetPrimitiveReadiness PROPERTIES LABELS "architecture;asset" TIMEOUT 60)

    add_executable(TestAssetResidencyBoard ${CMAKE_CURRENT_SOURCE_DIR}/TestAssetResidencyBoard.cpp)
    target_link_libraries(TestAssetResidencyBoard PRIVATE ULRE.Scene.Vulkan CMCore)
    add_test(NAME TestAssetResidencyBoard COMMAND TestAssetResidencyBoard)
    set_tests_properties(TestAssetResidencyBoard PROPERTIES LABELS "architecture;asset" TIMEOUT 60)
endif()

