add_cm_library(ULRE.Asset.Runtime "ULRE"
    "${ROOT_INCLUDE_PATH}/hgl/asset/AssetPrimitiveReadiness.h"
    "${ROOT_INCLUDE_PATH}/hgl/asset/AssetRequestBroker.h"
    "${ROOT_INCLUDE_PATH}/hgl/asset/AssetReadService.h"
    AssetPrimitiveReadiness.cpp
    AssetRequestBroker.cpp
    AssetReadService.cpp)
target_include_directories(ULRE.Asset.Runtime PUBLIC ${ROOT_INCLUDE_PATH})
target_link_libraries(ULRE.Asset.Runtime PUBLIC ULRE.Asset.Data CMAssetsManage CMCore)
