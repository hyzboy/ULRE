# AssetBakeTool

`AssetBakeTool` converts author-side TOML assets in the enabled mounts from
`asset_mount.toml` into runtime binary assets. Run it from the repository root
or pass an explicit mount table:

```powershell
build\out\Windows_64_Debug\AssetBakeTool.exe --mount asset_mount.toml
scripts\bake_assets.bat --verify-hash
scripts\reimport_and_bake.ps1
```

`reimport_and_bake.ps1` re-runs the Release GLTFConvert over the canonical
`.gltf` and `.glb` sources under `res/`, then forces a complete bake. Alternate
DamagedHelmet copies are skipped in favor of its `glTF` source. The three
main example models keep their existing top-level `.ModelAsset` directories.
Existing texture sets and the hand-authored DamagedHelmet ORM recipe are
preserved. The main examples and Vulkan logo use LOD/DGF export with strict
boundary checks; chess uses triangle boundary locking. Any conversion failure
prevents the bake. GLTFConvert's output argument is a **parent directory**:
it appends `<source-stem>.ModelAsset` itself.

It updates each mounted pack's `.asset_manifest.toml` before baking, preserving
existing `AssetID`s by logical asset identity. It then bakes:

| Author source | Runtime output |
|---|---|
| `.model.toml` | `.model` (MDL4, GUID references) |
| `.recipe.toml` | `.recipe.fb` (recipe, parent and texture references use pack `AssetID`s) |
| `.material_data.toml` | `.material_data.fb` |
| `.impostor.toml` | `.imp.fb`（Impostor 发布态，AssetType `imp`） |

Unchanged sources are skipped using source size/mtime recorded at the previous
bake. `--verify-hash` additionally computes the manifest-selected content hash
to detect edits that preserve timestamps and file sizes. `--force` rebakes all
recognized author sources; `--dry-run` reports the work without writing output
files or manifests. Mounts with `build_index = false` or `load_manifest = false`
are intentionally skipped.

`--check-texarray` validates array tool fields against the enabled mount indexes
and source content without writing author files or pack manifests.

`--sync-impostor` resolves each Impostor's source model/material/recipe dependencies
and channel `TextureArray` contracts, then writes back the tool-maintained `id`,
dependency GUID/content hashes, deterministic `[[views]]` records, channel array
metadata/layer GUIDs and aggregate `content_hash`. `--check-impostor` performs the
same validation without writing and fails on stale fields; `--only-impostor` bakes
only Impostor assets and refuses to bake stale ones (run `--sync-texarray` before
`--sync-impostor` when array layers changed).

The `[import]` block in `.model.toml` is authoring metadata only. It is not
stored in the runtime package and does not create a runtime dependency on the
original glTF file.
