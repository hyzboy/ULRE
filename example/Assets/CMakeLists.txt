add_subdirectory(LoadGeometry)
add_subdirectory(LoadModel)

CreateProject(VerifyAssetPipeline VerifyAssetPipeline.cpp ../Shared/AssetProbe.h)
CreateProject(LoadedFileManagerTest LoadedFileManagerTest.cpp)

if(BUILD_TESTING)
    add_test(
        NAME LoadedFileManagerTest
        COMMAND LoadedFileManagerTest
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(LoadedFileManagerTest PROPERTIES TIMEOUT 60)
endif()
