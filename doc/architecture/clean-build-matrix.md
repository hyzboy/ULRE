# Clean Debug build matrix and release form (M14)

Four fresh Visual Studio/x64 Debug trees were configured with the vcpkg
toolchain, crossing `ULRE_ENABLE_SHADER_PROGRAM_BUILD` and
`ULRE_ENABLE_JOLT`:

| Tree | Generator | Jolt | Actual target diff |
|---|---|---|---|
| `build-m14-sg-on-jolt-on` | ON | ON | `ULRE.ShaderProgramBuild` and `ULRE.World.Physics` present; physics examples present |
| `build-m14-sg-on-jolt-off` | ON | OFF | `ULRE.ShaderProgramBuild` present; no `ULRE.World.Physics` or physics examples |
| `build-m14-sg-off-jolt-on` | OFF | ON | no `ULRE.ShaderProgramBuild`; `ULRE.World.Physics` present; no generator/physics example combination |
| `build-m14-sg-off-jolt-off` | OFF | OFF | neither target present |

All four trees configured without the old cache, passed
`module_boundary_check`, `example_dependency_check` and
`TestECSCoreBoundary`. Representative builds succeeded: `RuntimeFormProbe`,
`TestECSCoreBoundary`, and (where capabilities allow) `SimpleCube` and
`Physics01BoxStacking`. Generator-OFF trees correctly omit `SimpleCube`
(declared `CAPABILITY SHADER_PROGRAM_BUILD`), and Jolt-OFF trees omit physics
targets/examples.

OFF-generator release-form validation: the gate source was missing the
`VertexNodeConfigResolver` include; adding it restores the gate build. Then
`scripts/ci/verify-release-form.ps1 -DevBuildDir build -ProdBuildDir
build-m14-sg-off-jolt-off -Config Debug -SkipConfigure` passed all five stages:
gate build, fixture bake, probe build in the OFF tree, no
`ULRE.ShaderProgramBuild` artifacts in the prod tree, and `RuntimeFormProbe`
resolving the baked material+compute cache with zero generator symbols.
