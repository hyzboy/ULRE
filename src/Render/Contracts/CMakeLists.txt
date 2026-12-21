# ============================================================================
# ULRE.Render.Contracts
#
# 后端无关的渲染契约层：Render.Vulkan 与 Scene / ECS.Render（上层）
# 都需要、但任何一方都不该独占的最小数据类型与接口。
#
# 判定标准（收进本目标的门槛）：
#   · 只依赖 CMCore / CMMath / Vulkan 类型或纯标量，不 include hgl/render 的业务头；
#   · 不持有资源、不做 IO、不含场景语义；
#   · 至少被两个层共享（否则直接留在使用方所在层）。
#
# 本目标是 header-only INTERFACE：契约只声明数据与接口，不产生实现符号。
# ============================================================================

set(RENDER_CONTRACTS_INCLUDE_PATH ${ROOT_INCLUDE_PATH}/hgl/render/contracts)

file(GLOB RENDER_CONTRACTS_HEADERS CONFIGURE_DEPENDS
    "${RENDER_CONTRACTS_INCLUDE_PATH}/*.h")

source_group("RenderContracts" FILES ${RENDER_CONTRACTS_HEADERS})

add_library(ULRE.Render.Contracts INTERFACE)

target_include_directories(ULRE.Render.Contracts INTERFACE ${ROOT_INCLUDE_PATH})

target_sources(ULRE.Render.Contracts INTERFACE ${RENDER_CONTRACTS_HEADERS})
