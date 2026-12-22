# Gizmo and offscreen world assembly (H11)

`GizmoUsage` now reads material data-row identity through the execution
binding view (`MaterialData::GetDataResourceBinding`) instead of the removed
authoring field `data_resource`; Gizmo overlay ordering, hiding, transform
checks and readback diagnostics are unchanged. `RenderToTexture` and
`OffscreenWorld` continue to use the existing target/world ownership path.
Target creation failure and child-before-main close ordering remain owned by
the existing runtime and are covered by the offscreen/multi-window suites.

Evidence: `GizmoUsage` and `RenderToTexture` build; six CTest targets passed:
`TestWorldAssemblyGizmoConsumer`, `TestWorldAssemblyOffscreenConsumer`,
`TestOffscreenUsesGPU`, `TestMultiframeOffscreenGPU`,
`TestMultiWindowOffscreenGPU`, and `TestOffscreenColorOnlyGPU`.
