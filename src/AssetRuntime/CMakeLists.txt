add_cm_library(ULRE.Asset.Runtime "ULRE" "${ROOT_INCLUDE_PATH}/hgl/asset/AssetRequestBroker.h"
    AssetRequestBroker.cpp)
target_include_directories(ULRE.Asset.Runtime PUBLIC ${ROOT_INCLUDE_PATH})
target_link_libraries(ULRE.Asset.Runtime PUBLIC ULRE.Asset.Data CMCore)

if(BUILD_TESTING)
    add_executable(TestAssetRequestBroker tests/TestAssetRequestBroker.cpp)
    target_link_libraries(TestAssetRequestBroker PRIVATE ULRE.Asset.Runtime CMCore)
    add_test(NAME TestAssetRequestBroker COMMAND TestAssetRequestBroker)
    set_tests_properties(TestAssetRequestBroker PROPERTIES LABELS "architecture;asset" TIMEOUT 60)
endif()
