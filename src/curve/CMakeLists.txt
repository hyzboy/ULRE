set(CURVE_INCLUDE_PATH "${ROOT_INCLUDE_PATH}")

set(CURVE_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/CurveEvaluator.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/CurveNurbs.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/CurvePath.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/CurveDocument.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/CurveExchange.cpp"
)

add_cm_library(ULRE.Curve "ULRE" ${CURVE_INCLUDE_PATH} ${CURVE_SOURCES})
target_include_directories(ULRE.Curve PUBLIC ${ROOT_INCLUDE_PATH})
target_link_libraries(ULRE.Curve PUBLIC CMCore CMMath)
