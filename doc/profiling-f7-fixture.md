# F7 Local Fixture Smoke

`TestProfileF7Fixture` reuses the real offscreen world + `DynamicMeshRenderPipeline`
fixture. It runs once in PerItem mode and once in Composite mode (selected via
command-line argument before pipeline initialization), publishes a five-part
merged dynamic mesh, renders a real device frame, and verifies active/drawable/
sync state and 15 drawn indices. Both modes passed on the local Vulkan device.
The fixture is only a bounded correctness smoke; formal 15-block sampling and
raw evidence collection are handled by the F7 load/measure tasks.
