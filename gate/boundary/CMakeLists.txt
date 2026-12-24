# Python boundary gate regression tests (moved from scripts/tests).
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME boundary_gate_tests
        COMMAND ${Python3_EXECUTABLE} -m unittest discover
                -s "${CMAKE_CURRENT_SOURCE_DIR}/tests"
                -p "test_*.py"
        WORKING_DIRECTORY ${CMAKE_SOURCE_DIR})
    set_tests_properties(boundary_gate_tests PROPERTIES LABELS "architecture;gate" TIMEOUT 120)
endif()
