add_cm_library(ULRE.Asset.Runtime "ULRE"
    "${ROOT_INCLUDE_PATH}/hgl/asset/AssetPrimitiveReadiness.h"
    "${ROOT_INCLUDE_PATH}/hgl/asset/AssetRequestBroker.h"
    "${ROOT_INCLUDE_PATH}/hgl/asset/AssetReadService.h"
    AssetPrimitiveReadiness.cpp
    AssetRequestBroker.cpp
    AssetReadService.cpp)
target_include_directories(ULRE.Asset.Runtime PUBLIC ${ROOT_INCLUDE_PATH})
target_link_libraries(ULRE.Asset.Runtime PUBLIC ULRE.Asset.Data CMAssetsManage CMCore)

if(BUILD_TESTING)
    add_executable(TestAssetRequestBroker tests/TestAssetRequestBroker.cpp)
    target_link_libraries(TestAssetRequestBroker PRIVATE ULRE.Asset.Runtime CMCore)
    add_test(NAME TestAssetRequestBroker COMMAND TestAssetRequestBroker)
    set_tests_properties(TestAssetRequestBroker PROPERTIES LABELS "architecture;asset" TIMEOUT 60)

    add_executable(TestAssetReadService tests/TestAssetReadService.cpp)
    target_link_libraries(TestAssetReadService PRIVATE ULRE.Asset.Runtime CMAssetsManage CMUtil CMCore)
    add_test(NAME TestAssetReadService COMMAND TestAssetReadService)
    set_tests_properties(TestAssetReadService PROPERTIES LABELS "architecture;asset" TIMEOUT 60)

    add_executable(TestAssetPrimitiveReadiness tests/TestAssetPrimitiveReadiness.cpp)
    target_link_libraries(TestAssetPrimitiveReadiness PRIVATE ULRE.Asset.Runtime CMCore)
    add_test(NAME TestAssetPrimitiveReadiness COMMAND TestAssetPrimitiveReadiness)
    set_tests_properties(TestAssetPrimitiveReadiness PROPERTIES LABELS "architecture;asset" TIMEOUT 60)

    add_executable(TestAssetResidencyBoard tests/TestAssetResidencyBoard.cpp)
    target_link_libraries(TestAssetResidencyBoard PRIVATE ULRE.Scene.Vulkan CMCore)
    add_test(NAME TestAssetResidencyBoard COMMAND TestAssetResidencyBoard)
    set_tests_properties(TestAssetResidencyBoard PROPERTIES LABELS "architecture;asset" TIMEOUT 60)
endif()
