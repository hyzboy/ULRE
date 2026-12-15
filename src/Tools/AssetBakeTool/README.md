# AssetBakeTool

`AssetBakeTool` converts author-side TOML assets in the enabled mounts from
`asset_mount.toml` into runtime binary assets. Run it from the repository root
or pass an explicit mount table:

```powershell
build\out\Windows_64_Debug\AssetBakeTool.exe --mount asset_mount.toml
scripts\bake_assets.bat --verify-hash
scripts\reimport_and_bake.ps1
```

`reimport_and_bake.ps1` re-runs the Release GLTFConvert over every `.gltf` and
`.glb` under `res/`, then forces a complete bake. It refuses to bake if any
source conversion fails.

It updates each mounted pack's `.asset_manifest.toml` before baking, preserving
existing `AssetID`s by logical asset identity. It then bakes:

| Author source | Runtime output |
|---|---|
| `.model.toml` | `.model` (MDL4, GUID references) |
| `.recipe.toml` | `.recipe.fb` (recipe, parent and texture references use pack `AssetID`s) |
| `.material_data.toml` | `.material_data.fb` |

Unchanged sources are skipped using source size/mtime recorded at the previous
bake. `--verify-hash` additionally computes the manifest-selected content hash
to detect edits that preserve timestamps and file sizes. `--force` rebakes all
recognized author sources; `--dry-run` reports the work without writing output
files or manifests. Mounts with `build_index = false` or `load_manifest = false`
are intentionally skipped.

The `[import]` block in `.model.toml` is authoring metadata only. It is not
stored in the runtime package and does not create a runtime dependency on the
original glTF file.
