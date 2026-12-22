add_subdirectory(LoadGeometry)
add_subdirectory(LoadModel)

ulre_example_project(VerifyAssetPipeline
    SOURCES VerifyAssetPipeline.cpp ../Shared/AssetProbe.h
    LIBS CMCore)
ulre_example_project(LoadedFileManagerTest
    SOURCES LoadedFileManagerTest.cpp
    LIBS CMAssetsManage)

if(BUILD_TESTING)
    add_test(
        NAME LoadedFileManagerTest
        COMMAND LoadedFileManagerTest
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(LoadedFileManagerTest PROPERTIES TIMEOUT 60)
endif()
