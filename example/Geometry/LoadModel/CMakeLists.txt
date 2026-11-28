# Uses CreateProject macro and include_directories from parent (example/Geometry/CMakeLists.txt)

CreateProject(LoadModel   LoadModel.cpp)

if(TARGET GLTFConvert)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_custom_target(LoadModelMeshletPipelineCheck
            COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/VerifyMeshletPipeline.py"
                    --converter "$<TARGET_FILE:GLTFConvert>" --loader "$<TARGET_FILE:LoadModel>"
            DEPENDS GLTFConvert LoadModel
            WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
            VERBATIM)
    endif()
endif()
