add_subdirectory(LoadGeometry)
add_subdirectory(LoadModel)

ulre_example_project(VerifyAssetPipeline
    SOURCES VerifyAssetPipeline.cpp ../Shared/AssetProbe.h
    LIBS CMCore)
ulre_example_project(LoadedFileManagerTest
    SOURCES LoadedFileManagerTest.cpp
    LIBS CMAssetsManage)
