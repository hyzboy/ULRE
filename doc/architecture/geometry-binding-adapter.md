# 几何绑定执行适配

`GeometryData` 只保存实体侧的几何绑定事实：注册表句柄、内联资产借用指针、变体索引与用途。跨帧的注册表消费者份额、瞬时借用和绑定失效通知归世界执行适配 `hgl::ecs::GeometryBindingAdapter`，由 `ECSContext` 按世界拥有。

- **绑定**：`BindRegistry(entity, handle)` 从图元注册表取得一个份额，替换该实体旧条目；旧份额随条目销毁归还一次。
- **借用**：仅当条目句柄与请求句柄一致时，以条目自己的份额调用 `BorrowPrimitiveForShare`；失效或已换代句柄不返回裸载荷。
- **解绑/销毁**：`ReleaseBinding` 与 `Clear` 移除条目并归还份额；重复释放无副作用。组件 `OnDetach` 释放后记录 `TopologyChange::GeometryBinding`。
- **失效通知**：绑定或变体变化统一使该实体运行期管线失效、推进材质授权代数并标记几何拓扑变化。
- **来源选择**：`GeometryData::SetPrimitiveAsset(pointer)` 是单向内联入口，不反查注册表；`GeometryBindingAdapter::ResolveHandle` 只在执行侧把注册表持有资产升级为句柄，`BindInline` 切换到表外调用方自持对象并归还旧份额。`RenderableBuilder::WithPrimitiveAssetHandle` 与关卡 `primitive:` 装载路径显式使用句柄。
- **内联来源**：不进入注册表、不取得份额、不销毁或接管对象；同指针重复设置不触发虚假重建，传 `nullptr` 即解绑。

回归证据：`TestPrimitiveHandleLifecycle`（真实份额注册表、无设备）覆盖绑定、切换、解绑、重复销毁、清除、退休受理与同槽换代拒绝旧句柄，以及内联来源不占份额。
