CreateProject(TextureFormat TextureFormat.cpp)

# 诊断台架同时依赖 Bridge 与 DebugView，两者缺一不建。
if(ULRE_ENABLE_DEBUG_BRIDGE AND ULRE_ENABLE_DEBUG_VIEW)
    CreateProject(RenderDiagnosticsFixture RenderDiagnosticsFixture.cpp)
endif()
