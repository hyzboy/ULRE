# API / 硬件能力验证型示例：逐个验证引擎底层某条链路能否跑通，
# 多数刻意绕过 ShaderGen / ECS 生产路径（自建管线、裸 vkCmd*、自算 CPU 真值对拍），
# 属于"可用性探针"，不随正式引擎演进，故独立于 example/Basic 等示范目录。
#
# 2026-10-05 退役（外部 GPU-Driven 注入入口系整体删除）：
#   SimpleMeshTriangle   —— 无价值，直接删除
#   ComputeFrustumCull   —— 改用引擎 GPUCullSystem 重写，转正式示例 example/Culling/GPUDrivenCull
#   ComputeAsteroidBelt  —— 2026-12-09 正式弃用并从仓库删除（旧的手动销毁路径不再保留）
#
ulre_example_project(StaticBVHQuery
    SOURCES StaticBVHQuery.cpp
    LIBS CMMath CMCore ${HGL_MATH_LIB})
CreateProject(ComputeDispatch                ComputeDispatch.cpp)
CreateProject(ComputeTransformHierarchy      ComputeTransformHierarchy.cpp)
CreateProject(ComputeIndirectCount           ComputeIndirectCount.cpp)
