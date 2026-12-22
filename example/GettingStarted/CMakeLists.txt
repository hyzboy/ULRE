# 入门：最小可运行的单个图元（三角形 / 立方体 / 球体），ECS 骨架最短路径。

ulre_example_project(DrawTriangle
    SOURCES DrawTriangle.cpp ../Shared/ExampleBoundedRun.h
    LIBS ULRE.Work ULRE.WorldAssembly CMCore)
ulre_example_project(SimpleCube
    SOURCES SimpleCube.cpp ../Shared/ExampleBoundedRun.h
    LIBS ULRE.Work ULRE.WorldAssembly CMCore CMCoreType)
CreateProject(SimpleSphere                   SimpleSphere.cpp)
