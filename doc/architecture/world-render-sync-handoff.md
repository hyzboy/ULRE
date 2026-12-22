# World render synchronization handoff (C12)

`WorldRenderSyncHandoff` is the narrow read-only handoff from a world to render
consumers. It publishes the existing `WorldSpatialState`, `WorldRenderData` and
`WorldRenderRunner` as separate const facets; it creates no second world state
and copies no component or render table data.

`ECSContext::SynchronizeRenderHandoff()` performs one explicit publication and
returns a monotonic sequence for that handoff. Reading any facet through the
handoff does not publish again. `RenderCollectSystem::Update` acquires one
handoff before doing collection work and returns without collecting or publishing
candidates when the handoff is absent.

Worlds in `Stopping` or `Closed` phases do not publish: the handoff is invalid,
its sequence is zero and the world sequence does not advance. Direct legacy
accessors remain available for the migration period; new read-only consumers
should use the three facets from one handoff instead of mixing direct world
accessors with independent snapshot state.
