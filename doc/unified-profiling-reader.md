# Unified Profiling Read-Only Reader Contract

This document describes the versioned, read-only consumer interface for unified
profiling frames. It does not define a new GUI.

## Query

The debug bridge exposes `get_profile_frame` (alias `profile.get_frame`). The MCP
server exposes the same operation as the `get_profile_frame` tool.

Selectors:

- `session` (required, positive integer)
- `frame` (required, positive integer)
- `revision` (optional, positive integer)

The lookup is keyed strictly by `session` + `frame`. If the key or requested
revision is unavailable, the bridge returns `valid=false` with
`frame_or_revision_not_found`; it never substitutes the latest frame.

## Versioned Response

- `schema`: always `ulre.profile.frame`
- `schema_version`: `1`
- `valid`: `true` on success
- `dictionary`: `{version, metrics:[{id,name,kind,unit,aggregate}]}`
- `key`: `{session,frame}`
- `source`: `{world,world_frame,device_generation}` (attribution only)
- `serial`: monotonic history serial used for gap detection
- `revision`: frame revision at or above the requested revision
- `overall`: `{state,reason}`
- `sources`: array of `{status,data}` where `data` contains `spans`, `values`,
  and `aggregates` for the merged source lane

Metric IDs are valid only within the response dictionary version. `kind`, `unit`,
and `aggregate` are numeric enums from `ProfileContract.h`.

## Consumer Rules

1. Treat responses as immutable snapshots; a later revision or eviction does not
   mutate values already received.
2. Keep consumer-side cursors; do not clear or reset another consumer's window.
3. Compare consecutive `serial` values to record gaps caused by eviction.
4. Validate `schema` and `schema_version` before reading fields.
5. Exit with a non-zero status on transport failure, invalid selector, missing
   key/revision, or unsupported schema.

## Example

`tools/ulre-mcp-server/profile_reader_example.py` is a runnable read-only poller:

```text
python profile_reader_example.py --session 1 --start-frame 100 --count 10
```

It prints each frame's key, serial, revision, overall/source status, dictionary
summary, and observed serial gaps, then exits. `profile_reader.py` contains the
reusable validation and polling helpers.
