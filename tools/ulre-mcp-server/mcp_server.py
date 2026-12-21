import json
import os
import sys
import queue
import time
import threading
import struct

import analyzer
import capture_manifest
import buffer_snapshot
import resource_telemetry


PIPE_NAME = r"\\.\pipe\ulre_render_debug"
# 引擎侧管道容量为 1 MiB（DebugBridgeServer kMaxRequestBytes），读取上限为
# 容量-1。旧的 4095 客户端守卫远小于真实容量，导致 run_cull_acceptance 这类
# 携带完整 decisions 数组的合法请求被误拒。
MAX_PIPE_REQUEST_BYTES = 1024 * 1024 - 1
MAX_PIPE_RESPONSE_BYTES = 1024 * 1024
PIPE_CALL_TIMEOUT_SECONDS = 3.0


def open_engine_pipe():
    deadline = time.monotonic() + 2.0
    while True:
        try:
            return open(PIPE_NAME, "r+b", buffering=0)
        except OSError as exc:
            code = getattr(exc, "winerror", None)
            if code not in (2, 231) and not (code is None and exc.errno in (2, 22)):
                raise
            if time.monotonic() >= deadline:
                raise
            time.sleep(0.01)


TOOLS = [
    {
        "name": "compare_captures",
        "description": "Compare compatible capture manifests using RGB MAE/RMSE/PSNR, fixed-window SSIM and 4-connected changed regions. Image metrics use the valid-mask intersection; coverage changes are reported separately. Requires explicit opt-in for unverified scene/device context.",
        "inputSchema": {"type": "object", "properties": {
            "metadata_path_a": {"type": "string"},
            "metadata_path_b": {"type": "string"},
            "threshold": {"type": "number", "minimum": 0, "default": 0.01},
            "heatmap_dir": {"type": "string"},
            "color_space_override": {"type": "string", "enum": ["linear", "srgb"]},
            "allow_unverified_context": {"type": "boolean", "default": False},
            "allow_pixel_only_unverified": {"type": "boolean", "default": False},
        }, "required": ["metadata_path_a", "metadata_path_b"]},
    },
    {
        "name": "analyze_capture",
        "description": "Analyze a versioned capture manifest, including depth-based world-position bounds.",
        "inputSchema": {"type": "object", "properties": {
            "metadata_path": {"type": "string"},
            "operation": {"type": "string", "enum": ["luminance", "depth", "world_position",
                                                      "world_position_rt", "position_crosscheck",
                                                      "normals", "surface"]},
            "color_space_override": {"type": "string", "enum": ["linear", "srgb"]},
            "reversed_z_override": {"type": "boolean"},
            "sample_step": {"type": "integer", "minimum": 1, "default": 16},
            "allow_unverified_depth_producers": {"type": "boolean", "default": False},
            "mask_metadata_path": {"type": "string"},
            "depth_metadata_path": {"type": "string"},
        }, "required": ["metadata_path", "operation"]},
    },
    {
        "name": "analyze_shadow_semantics",
        "description": "Distinguish shadow-map caster coverage from screen-space receiver shadowing; the latter needs a same-frame receiver shadow factor or mask.",
        "inputSchema": {"type": "object", "properties": {
            "metadata_path": {"type": "string"},
            "is_shadow_map_depth": {"type": "boolean", "default": False},
        }, "required": ["metadata_path"]},
    },
    {
        "name": "get_render_health",
        "description": "Read the ULRE render health ledger.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "get_pass_metrics",
        "description": "Read the latest GPU pass timestamp and pipeline statistics.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "get_cpu_metrics",
        "description": "Read the latest CPU profiling metrics including collect/batch phases and VRAM readback counts.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "get_logs",
        "description": "Read structured engine logs from the in-process ring buffer (cursor paging and filters by level, category, thread and frame).",
        "inputSchema": {"type": "object", "properties": {
            "after_sequence": {"type": "integer", "minimum": 0, "default": 0},
            "max_count": {"type": "integer", "minimum": 1, "maximum": 1024, "default": 256},
            "min_level": {"type": "string", "enum": ["verbose", "debug", "info", "notice", "warning", "error", "fatal"]},
            "category": {"type": "string"},
            "category_id": {"type": "integer", "minimum": 1},
            "thread_id": {"type": "integer", "minimum": 0},
            "frame_serial": {"type": "integer", "minimum": 0},
            "known_dict_seq": {"type": "integer", "minimum": 0},
        }},
    },
    {
        "name": "set_log_filter",
        "description": "Adjust runtime log filtering for a category and/or outputter without changing DebugChannel or ULRE_DEBUG.toml defaults.",
        "inputSchema": {"type": "object", "properties": {
            "level": {"type": "string", "enum": ["verbose", "debug", "info", "notice", "warning", "error", "fatal"]},
            "category": {"type": "string"},
            "category_id": {"type": "integer", "minimum": 1},
            "outputter": {"type": "string"},
            "outputter_id": {"type": "integer", "minimum": 1},
        }, "required": ["level"]},
    },
    {
        "name": "get_profile_frame",
        "description": "Read one unified profiling frame by session/frame key and optional revision; never falls back to the latest frame.",
        "inputSchema": {"type": "object", "properties": {
            "session": {"type": "integer", "minimum": 1},
            "frame": {"type": "integer", "minimum": 1},
            "revision": {"type": "integer", "minimum": 1},
        }, "required": ["session", "frame"]},
    },
    {
        "name": "get_telemetry_frame",
        "description": "Read CPU FrameProfiler slots/counts, GPU pass metrics, render health and frame-associated logs in one view.",
        "inputSchema": {"type": "object", "properties": {
            "frame_serial": {"type": "integer", "minimum": 0},
            "max_count": {"type": "integer", "minimum": 1, "maximum": 1024, "default": 256},
            "min_level": {"type": "string", "enum": ["verbose", "debug", "info", "notice", "warning", "error", "fatal"]},
            "category": {"type": "string"},
            "category_id": {"type": "integer", "minimum": 1},
            "thread_id": {"type": "integer", "minimum": 0},
        }},
    },
    {
        "name": "get_resource_metrics",
        "description": ("Read the resource lifecycle ledger (ulre.resource.metrics): per-kind live/peak/"
                        "capacity, acquire/release totals, stale-resolve and generation-wrap counts, "
                        "borrow rejections split by stale/closing, blocked and deferred releases, "
                        "pending releases, unleased peeks, reserved slots and registration rejections. "
                        "The read side validates the frozen schema name, version, hash range and the "
                        "self-described field lists against the engine contract; a drifted document "
                        "returns valid=false with the violations instead of silently missing counters. "
                        "Engine-side failures are passed through unchanged, never zero-filled."),
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "get_resource_profile",
        "description": ("Read the resource pressure profile (ulre.resource.profile): kinds ranked by "
                        "instantaneous pressure (pending_releases + borrowed_slots) descending, only "
                        "non-zero pressure kinds are listed. Cumulative counters (blocked/deferred "
                        "releases) are reported but deliberately excluded from the ranking score. "
                        "Same read-side contract validation as get_resource_metrics."),
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "get_resource_snapshot",
        "description": ("Read the resource ledger snapshot (ulre.resource.snapshot): the same rows as "
                        "get_resource_metrics plus the canonical three-section baseline text taken "
                        "from the very same snapshot read, so text and rows cannot disagree. "
                        "Same read-side contract validation as get_resource_metrics."),
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "get_resource_sources",
        "description": ("Read the resource source ledger (ulre.resource.sources): one row per registered "
                        "source (source_id/kind/name/acquired/released/live/over_release/rejected) plus "
                        "per-kind aggregates. has_live_leak marks kinds still holding live resources; "
                        "ledger_rejected counts rejected registrations separately from healthy. "
                        "Validates three frozen field lists (fields/row_fields/kind_fields)."),
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "audit_resource_dangling",
        "description": ("Audit dangling resource references (ulre.resource.dangling/3): tier-ordered "
                        "ledger suspects (identity traces first, then lifecycle context) plus an "
                        "entity-level scan of every recorded holder, reporting "
                        "handle/world/holder/site/status/kind for each dangling site. healthy is "
                        "false only for tier-1 identity traces, dangling sites, or a truncated "
                        "reference snapshot; borrowed slots and deferred releases are normal "
                        "intermediate states. Validates three frozen field lists "
                        "(fields/site_fields/suspect_fields)."),
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "save_resource_baseline",
        "description": ("Write the canonical resource telemetry baseline to the engine-fixed path "
                        ".ulre-captures/resource_baseline_<microseconds>.txt and return "
                        "valid/path/bytes/line_count/canonical/error (ulre.resource.baseline). "
                        "The caller cannot choose the path; a write failure returns "
                        "error=baseline_write_failed with valid=false rather than a partial file."),
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "compare_resource_baseline",
        "description": ("Offline line-by-line regression of two saved resource telemetry baselines. "
                        "Mirrors the engine comparison exactly: empty lines are kept, line numbers "
                        "are 1-based, the section name comes from the expected side, and unequal "
                        "line counts report the first missing line. Returns same, line, section, "
                        "expected/actual lines and per-field changes; a detected regression is a "
                        "finding (valid=true, same=false), not a tool error. Oversized or "
                        "unreadable files return an explicit error, never a false equality."),
        "inputSchema": {"type": "object", "properties": {
            "expected_path": {"type": "string", "minLength": 1},
            "actual_path": {"type": "string", "minLength": 1},
        }, "required": ["expected_path", "actual_path"]},
    },
    {
        "name": "dump_render_target",
        "description": "Deprecated compatibility tool. Use list_capture_targets and capture_frame instead.",
        "inputSchema": {
            "type": "object",
            "properties": {"name": {"type": "string"}},
        },
    },
    {
        "name": "dump_buffer",
        "description": "Deprecated compatibility tool. Use list_capture_buffers and capture_buffer instead.",
        "inputSchema": {
            "type": "object",
            "properties": {"name": {"type": "string"}},
        },
    },
    {
        "name": "inspect_camera_viewport",
        "description": "Read camera and viewport contract violations.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "get_camera_matrices",
        "description": "Read the latest camera VP matrices and depth contract.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "inspect_render_pipeline",
        "description": "Inspect the latest or selected main-scene primitive pipeline snapshot. Stage coverage and GPU metrics are explicit; unavailable stages are not inferred.",
        "inputSchema": {"type": "object", "properties": {
            "world_id": {"type": "integer", "minimum": 1},
            "frame_serial": {"type": "integer", "minimum": 1},
        }},
    },
    {
        "name": "trace_entity_render_state",
        "description": "Trace observable collect/drop facts for an entity in the latest or selected main-scene primitive snapshot. Missing sample coverage returns Unknown, not rendered.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "name": {"type": "string", "description": "Entity name or integer ID"},
                "world_id": {"type": "integer", "minimum": 1},
                "frame_serial": {"type": "integer", "minimum": 1},
            },
            "required": ["name"]
        },
    },
    {
        "name": "audit_cache_invariants",
        "description": "Audit applicable invariants for the latest or selected main-scene primitive pipeline snapshot. Missing evidence is UNKNOWN, not PASS.",
        "inputSchema": {"type": "object", "properties": {
            "world_id": {"type": "integer", "minimum": 1},
            "frame_serial": {"type": "integer", "minimum": 1},
        }},
    },
    {
        "name": "inspect_sync_trace",
        "description": "Read one page of a published resource-synchronization capture (declared uses plus the barriers actually recorded). Values are passed through unchanged; a bare capture_id selects that capture's first page, and paging continues with capture_id plus the previous response's next_cursor (mismatched ids are rejected, never silently switched). Nothing is aggregated here, and gpu_completion is always unknown because no fence or readback is performed.",
        "inputSchema": {"type": "object", "properties": {
            "world_id": {"type": "integer", "minimum": 0},
            "frame_serial": {"type": "integer", "minimum": 0},
            "capture_id": {"type": "integer", "minimum": 1},
            "cursor": {"type": "string"},
            "limit": {"type": "integer", "minimum": 1, "maximum": 256},
        }},
    },
    {
        "name": "audit_sync_trace",
        "description": "Audit one capture's declared uses against its recorded barriers. Each rule reports PASS only when the relevant coverage is complete, FAIL only on a concrete contradiction, and UNKNOWN whenever evidence is missing (manual barrier without a reason, undeclared resource, dropped events, external or raw Vulkan access, single-queue assumption). A recorded-but-not-executed capture cannot prove the GPU ran anything.",
        "inputSchema": {"type": "object", "properties": {
            "capture_id": {"type": "integer", "minimum": 1},
            "world_id": {"type": "integer", "minimum": 0},
            "frame_serial": {"type": "integer", "minimum": 0},
        }},
    },
    {
        "name": "set_debug_view",
        "description": "Request an isolated offscreen attribute view. wireframe is a real VK_POLYGON_MODE_LINE fixed-white x-ray wire view at 1px (no solid depth prepass, so hidden edges are not removed); it requires fillModeNonSolid and reports error=wireframe_raster_unavailable plus error_detail when unavailable. Default policy is partial: unsupported scene batches are skipped and reported with complete=false, skipped_batches/items and skipped_reasons; unsupported output and capture remain scene-only while UI/text/lines stay on the swapchain. policy=strict fails the whole view with error=unsupported_scene_batch and error_detail. Alpha test supports PBRSurface and bound VF_V4F vertex color streams; dither and blending are unsupported. Read target_id, policy, complete, wire_raster_available/wire_raster_reason and errors from get_debug_view.",
        "inputSchema": {
            "type": "object",
            "properties": {
                "mode": {
                    "type": "string",
                    "enum": ["off", "world_normal", "shading_normal", "base_color", "surface", "emissive", "uv0", "cull_identity",
                                 "world_position", "meshlet", "geometry_id", "wireframe"],
                },
                "policy": {
                    "type": "string",
                    "enum": ["partial", "strict"],
                    "description": "partial (default) skips unsupported scene batches and marks complete=false; strict fails the whole view.",
                },
            },
            "required": ["mode"],
        },
    },
    {
        "name": "get_debug_view",
        "description": "Read the submitted offscreen debug view, target_id, policy, complete flag, wire_raster_available/wire_raster_reason capability, skipped reason statistics and any error/error_detail.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "list_capture_targets",
        "description": ("List registered swapchain, ordinary offscreen and debug-view targets. "
                        "Offscreen targets report `generation` and per-attachment "
                        "`attachment_details` (exists / transfer_src / format_supported / width / "
                        "height / image_serial plus a stable `reason` when unavailable), so "
                        "availability is read per attachment instead of inferred from a count."),
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "list_capture_buffers",
        "description": "List explicitly registered storage buffers and their readback capabilities.",
        "inputSchema": {"type": "object", "properties": {}},
    },
    {
        "name": "capture_buffer",
        "description": "Queue a bounded, aligned range from a registered GPU storage buffer.",
        "inputSchema": {"type": "object", "properties": {
            "resource_id": {"type": "integer", "minimum": 1},
            "offset": {"type": "integer", "minimum": 0},
            "size": {"type": "integer", "minimum": 4, "maximum": 4194304},
        }, "required": ["resource_id", "offset", "size"]},
    },
    {
        "name": "capture_frame",
        "description": ("Queue a capture for a registered target. `attachment` is the legacy "
                        "single selector (color / depth / color_depth) and keeps its historical "
                        "behaviour. `attachments` is the MRT group selector: a same-frame list of "
                        "\"color\"/\"color0\"..\"color7\"/\"depth\" selectors that returns ONE "
                        "group request_id published as ulre.capture_group.v1. The two selectors "
                        "are mutually exclusive (ambiguous_attachment_selector). A queued request "
                        "is not a completed capture; read `completed` from get_capture_status."),
        "inputSchema": {"type": "object", "properties": {
            "target_id": {"type": "integer", "minimum": 1},
            "attachment": {"type": "string", "enum": ["color", "depth", "color_depth"]},
            "attachments": {
                "type": "array", "minItems": 1, "maxItems": 9, "uniqueItems": True,
                "items": {"type": "string", "pattern": "^(color[0-7]?|depth)$"},
            },
        }, "required": ["target_id"]},
    },
    {
        "name": "get_capture_status",
        "description": ("Poll one capture request. Reports `state` plus the separate facts "
                        "`submitted` (a GPU submission happened) and `completed` (the request ended, "
                        "success or failure). Group requests also report `schema` "
                        "ulre.capture_group.v1, target_generation, source_world_id, "
                        "source_frame_serial, submission_serial, frame_id and a `group` member list "
                        "whose file names are only present once the group manifest is published."),
        "inputSchema": {"type": "object", "properties": {
            "request_id": {"type": "integer", "minimum": 1},
        }, "required": ["request_id"]},
    },
    {
        "name": "get_capture_group",
        "description": ("Read a capture group request by id: frozen identity (target_id, "
                        "target_generation, source_world_id, source_frame_serial, submission_serial, "
                        "frame_id), `submitted`/`completed` and the member list with per-member "
                        "published state. Unknown or recycled ids report unknown_group."),
        "inputSchema": {"type": "object", "properties": {
            "request_id": {"type": "integer", "minimum": 1},
        }, "required": ["request_id"]},
    },
    {
        "name": "analyze_capture_group",
        "description": ("Verify an on-disk ulre.capture_group.v1 manifest against its member "
                        "manifests: same-frame identity, member completeness and uniqueness, file "
                        "byte lengths and per-attachment interpretability (float / unorm / "
                        "integer-identity / depth are classified by the real format; unknown formats "
                        "are never guessed). Returns PASS, FAIL or UNKNOWN without decoding pixels."),
        "inputSchema": {"type": "object", "properties": {
            "metadata_path": {"type": "string"},
            "color_space_override": {"type": "string", "enum": ["linear", "srgb"]},
        }, "required": ["metadata_path"]},
    },
    {
        "name": "start_cull_diagnostic",
        "description": "Start a bounded GPU cull diagnostic run.",
        "inputSchema": {"type": "object", "properties": {
            "execution": {"type": "string", "enum": ["baseline", "cumulative", "isolated"], "default": "cumulative"},
            "cull_mode": {"type": "string", "enum": ["reference", "two_phase"], "default": "reference"},
            "fault": {"type": "string", "enum": ["none", "wrong_z_comparison", "shrink_bounds", "reverse_cone", "force_hzb_miss", "force_mip0", "wrong_identity", "wrong_world_transform"], "default": "none"},
            "world_id": {"type": "integer", "minimum": 1},
            "frame_serial": {"type": "integer", "minimum": 0},
            "history_frame_serial": {"type": "integer", "minimum": 0},
            "stage_mask": {"type": "integer", "minimum": 0},
            "capture_point_mask": {"type": "integer", "minimum": 0},
            "fault_mask": {"type": "integer", "minimum": 0},
            "frame_limit": {"type": "integer", "minimum": 1, "maximum": 300},
            "max_records": {"type": "integer", "minimum": 1, "maximum": 1048576},
        }, "required": ["world_id"]},
    },
    {
        "name": "get_cull_diagnostic",
        "description": "Get the status and snapshot of a GPU cull diagnostic run.",
        "inputSchema": {"type": "object", "properties": {
            "run_id": {"type": "integer", "minimum": 1},
        }, "required": ["run_id"]},
    },
    {
        "name": "capture_cull_diagnostic",
        "description": "Capture the bounded GPU cull diagnostic record buffer.",
        "inputSchema": {"type": "object", "properties": {
            "run_id": {"type": "integer", "minimum": 1},
        }, "required": ["run_id"]},
    },
    {
        "name": "release_cull_diagnostic",
        "description": "Release a terminal GPU cull diagnostic capture and reset the run.",
        "inputSchema": {"type": "object", "properties": {
            "run_id": {"type": "integer", "minimum": 1},
        }, "required": ["run_id"]},
    },
    {
        "name": "decode_cull_diagnostic",
        "description": "Decode and validate a successful cull-diagnostic raw buffer capture.",
        "inputSchema": {"type": "object", "properties": {
            "path": {"type": "string"},
        }, "required": ["path"]},
    },
    {
        "name": "compare_cull_diagnostic",
        "description": "Compare baseline visible identities against GPU rejection evidence.",
        "inputSchema": {"type": "object", "properties": {
            "run_id": {"type": "integer", "minimum": 1},
            "snapshot_id": {"type": "integer", "minimum": 1},
            "baseline_world_id": {"type": "integer", "minimum": 1},
            "rejected_world_id": {"type": "integer", "minimum": 1},
            "baseline_frame_serial": {"type": "integer", "minimum": 1},
            "rejected_frame_serial": {"type": "integer", "minimum": 1},
            "candidate_count": {"type": "integer", "minimum": 0},
            "passed_count": {"type": "integer", "minimum": 0},
            "rejected_count": {"type": "integer", "minimum": 0},
            "not_evaluated_count": {"type": "integer", "minimum": 0},
            "overflow_count": {"type": "integer", "minimum": 0},
            "identity_coverage_complete": {"type": "boolean"},
            "baseline_visible": {"type": "array", "items": {"type": "object"}},
            "rejected": {"type": "array", "items": {"type": "object"}},
        }, "required": ["run_id", "baseline_world_id", "rejected_world_id", "baseline_frame_serial", "rejected_frame_serial", "candidate_count", "passed_count", "rejected_count", "not_evaluated_count", "overflow_count", "identity_coverage_complete", "baseline_visible", "rejected"]},
    },
    {
        "name": "run_cull_acceptance",
        "description": "D7 zero-miscull gate over two-phase evidence: PASS/FAIL/UNKNOWN (UNKNOWN is never PASS). Synthetic-input comparator over caller-supplied evidence; a PASS here is necessary but NOT sufficient to open the production gate, which additionally requires same-world/same-frame capture correlation credentials.",
        "inputSchema": {"type": "object", "properties": {
            "baseline_world_id": {"type": "integer", "minimum": 1},
            "rejected_world_id": {"type": "integer", "minimum": 1},
            "baseline_frame_serial": {"type": "integer", "minimum": 1},
            "rejected_frame_serial": {"type": "integer", "minimum": 1},
            "candidate_count": {"type": "integer", "minimum": 0},
            "passed_count": {"type": "integer", "minimum": 0},
            "rejected_count": {"type": "integer", "minimum": 0},
            "not_evaluated_count": {"type": "integer", "minimum": 0},
            "overflow_count": {"type": "integer", "minimum": 0},
            "identity_coverage_complete": {"type": "boolean"},
            "baseline_visible": {"type": "array", "items": {"type": "object"}},
            "decisions": {"type": "array", "items": {"type": "object"}},
            "capture_path": {"type": "string"},
        }, "required": ["baseline_world_id", "rejected_world_id", "baseline_frame_serial", "rejected_frame_serial", "candidate_count", "passed_count", "rejected_count", "not_evaluated_count", "overflow_count", "identity_coverage_complete", "baseline_visible"]},
    },
    {
        "name": "cancel_capture",
        "description": "Cancel a queued capture request; in-progress readbacks cannot be cancelled.",
        "inputSchema": {"type": "object", "properties": {
            "request_id": {"type": "integer", "minimum": 1},
        }, "required": ["request_id"]},
    },
    {
        "name": "release_capture",
        "description": "Release a completed capture's in-memory status slot; does not delete its file.",
        "inputSchema": {"type": "object", "properties": {
            "request_id": {"type": "integer", "minimum": 1},
        }, "required": ["request_id"]},
    },
    {
        "name": "list_snapshot_points",
        "description": ("List pass-boundary snapshot capabilities registered for a world: pass "
                        "name, before/after support, pass type (compute/graphics), source "
                        "(scheduler/independent) and budget limits. The list describes wired "
                        "boundaries, not a promise that a pass will execute in future frames. "
                        "world_id is a decimal string (64-bit safe)."),
        "inputSchema": {"type": "object", "properties": {
            "world_id": {"type": "string", "pattern": "^[0-9]+$"},
        }, "required": ["world_id"]},
    },
    {
        "name": "request_buffer_snapshots",
        "description": ("Queue a bounded pass-boundary buffer snapshot plan (schema "
                        "ulre.buffer_snapshot_group.v1). Captures the cartesian product of "
                        "points x buffers over the next `frames.count` main frames "
                        "(selector \"next\" only). 64-bit ids (world_id, resource_id, "
                        "generation) are decimal strings; occurrence is \"all\" or a decimal "
                        "ordinal; offset/size are safe integers, 4-byte aligned, per-chunk "
                        "<= 4 MiB and total staging <= 64 MiB. Use list_capture_buffers for "
                        "real resource ids/generations/sizes and list_snapshot_points for "
                        "wired boundaries. Acceptance is synchronous validation only: a "
                        "returned request_id means queued, not recorded or submitted. Poll "
                        "get_snapshot_status; invalid plans are rejected whole, never "
                        "truncated."),
        "inputSchema": {"type": "object", "properties": {
            "schema": {"type": "string", "enum": ["ulre.buffer_snapshot_group.v1"]},
            "world_id": {"type": "string", "pattern": "^[0-9]+$"},
            "frames": {"type": "object", "properties": {
                "selector": {"type": "string", "enum": ["next"]},
                "count": {"type": "integer", "minimum": 1, "maximum": 4},
            }},
            "points": {"type": "array", "minItems": 1, "maxItems": 16, "items": {
                "type": "object", "properties": {
                    "pass": {"type": "string", "minLength": 1, "maxLength": 63},
                    "boundary": {"type": "string", "enum": ["before", "after"]},
                    "occurrence": {"type": ["string", "integer"]},
                    "cascade": {"type": ["string", "integer"]},
                    "camera_row": {"type": ["string", "integer"]},
                }, "required": ["pass"]}},
            "buffers": {"type": "array", "minItems": 1, "maxItems": 16, "items": {
                "type": "object", "properties": {
                    "resource_id": {"type": "string", "pattern": "^[0-9]+$"},
                    "generation": {"type": "string", "pattern": "^[0-9]+$"},
                    "offset": {"type": "integer", "minimum": 0},
                    "size": {"type": "integer", "minimum": 4},
                }, "required": ["resource_id", "generation", "offset", "size"]}},
            "timeout_ms": {"type": "integer", "minimum": 1, "maximum": 30000},
        }, "required": ["world_id", "points", "buffers"]},
    },
    {
        "name": "get_snapshot_status",
        "description": ("Poll one buffer-snapshot request by its decimal-string request id "
                        "(snapshot_id). Reports state (queued/armed/recorded/submitted/"
                        "gpu_complete/publishing/succeeded/partial/failed/cancelled), frozen "
                        "selections, per-member identity/state/error and, once published, the "
                        "manifest path (ulre.buffer_snapshot_group.v1). Expired ids report "
                        "capture_expired; unknown ids report unknown_request. Member file "
                        "names appear only after that member is published."),
        "inputSchema": {"type": "object", "properties": {
            "snapshot_id": {"type": "string", "pattern": "^[0-9]+$"},
        }, "required": ["snapshot_id"]},
    },
    {
        "name": "release_snapshot",
        "description": ("Release a terminal buffer-snapshot request: deletes only the files "
                        "that request generated and frees its slot. On an in-flight request "
                        "this cancels it (no new success is published; GPU retirement still "
                        "completes internally) and reports cancelled=true. Unknown or "
                        "expired ids report an explicit error, never a fallback result."),
        "inputSchema": {"type": "object", "properties": {
            "snapshot_id": {"type": "string", "pattern": "^[0-9]+$"},
        }, "required": ["snapshot_id"]},
    },
    {
        "name": "decode_buffer_snapshot",
        "description": ("Offline bounded decode of one published buffer-snapshot member "
                        "(ulre.buffer_snapshot_group.v1) into a generic raw view: hex, "
                        "uint32, float32 or mat4 (16 floats per matrix). Reads only the "
                        "manifest and member file on disk; no running engine needed. "
                        "index is the member index from get_snapshot_status/manifest. "
                        "offset/count select a byte range (count defaults to the remainder "
                        "capped at 256 KiB; truncated=true when more remains). Validates "
                        "view alignment, endianness (little/big) and range; an unrecognized "
                        "schema forces raw hex only (no_schema_raw_only). Never fabricates "
                        "semantic meaning or silently truncates."),
        "inputSchema": {"type": "object", "properties": {
            "manifest_path": {"type": "string", "minLength": 1},
            "index": {"type": "integer", "minimum": 0},
            "view": {"type": "string", "enum": ["hex", "uint32", "float32", "mat4"]},
            "offset": {"type": "integer", "minimum": 0},
            "count": {"type": "integer", "minimum": 1},
            "endian": {"type": "string", "enum": ["little", "big"]},
        }, "required": ["manifest_path", "index"]},
    },
    {
        "name": "compare_buffer_snapshots",
        "description": ("Offline bounded diff of two published buffer-snapshot members. "
                        "Requires the same schema, source resource_id, layout version "
                        "(resource_generation), byte range (offset/size) and length; "
                        "pass/boundary/frame/epoch may differ (that is the comparison axis, "
                        "e.g. A-write vs B-overwrite or two passes). hex/uint32 compare "
                        "exactly per element; float32/mat4 compare by absolute tolerance. "
                        "Reports equal, diff_count and up to 256 diffs with both identities. "
                        "Incomparable inputs (source/layout/range/length/schema mismatch) "
                        "return an explicit error, never a false equality."),
        "inputSchema": {"type": "object", "properties": {
            "manifest_a": {"type": "string", "minLength": 1},
            "index_a": {"type": "integer", "minimum": 0},
            "manifest_b": {"type": "string", "minLength": 1},
            "index_b": {"type": "integer", "minimum": 0},
            "view": {"type": "string", "enum": ["hex", "uint32", "float32", "mat4"]},
            "offset": {"type": "integer", "minimum": 0},
            "count": {"type": "integer", "minimum": 1},
            "endian": {"type": "string", "enum": ["little", "big"]},
            "tolerance": {"type": "number", "minimum": 0},
        }, "required": ["manifest_a", "index_a", "manifest_b", "index_b"]},
    },
    {
        "name": "analyze_luminance",
        "description": "Legacy raw-capture interface. Prefer analyze_capture with a capture manifest; raw callers must provide dimensions, pixel format and actual color space.",
        "inputSchema": {"type": "object", "properties": {
            "path": {"type": "string"},
            "width": {"type": "integer", "minimum": 1},
            "height": {"type": "integer", "minimum": 1},
            "pixel_format": {"type": "string", "enum": ["rgba8", "bgra8", "rgb8", "a2bgr10",
                                                          "rgb10a2", "a2r10g10b10",
                                                          "r32f", "rgba32f"]},
            "color_space": {"type": "string", "enum": ["linear", "srgb"]},
            "row_pitch": {"type": "integer", "minimum": 1},
            "mask_alpha": {"type": "boolean", "default": False},
        }, "required": ["path", "width", "height", "color_space"]},
    },
    {
        "name": "analyze_normals",
        "description": "Legacy raw-capture interface. Prefer analyze_capture with a world_normal manifest and its valid-pixel mask.",
        "inputSchema": {"type": "object", "properties": {
            "path": {"type": "string"},
            "width": {"type": "integer", "minimum": 1},
            "height": {"type": "integer", "minimum": 1},
            "pixel_format": {"type": "string", "enum": ["rgba8", "bgra8", "rgb8", "a2bgr10",
                                                          "rgb10a2", "a2r10g10b10", "rgba32f"]},
            "row_pitch": {"type": "integer", "minimum": 1},
            "mask_alpha": {"type": "boolean", "default": False},
        }, "required": ["path", "width", "height"]},
    },
    {
        "name": "analyze_surface",
        "description": "Legacy raw-capture interface. Prefer analyze_capture with a surface manifest and its valid-pixel mask; endpoint ratios are descriptive, not failures.",
        "inputSchema": {"type": "object", "properties": {
            "path": {"type": "string"},
            "width": {"type": "integer", "minimum": 1},
            "height": {"type": "integer", "minimum": 1},
            "pixel_format": {"type": "string", "enum": ["rgba8", "bgra8", "rgb8", "a2bgr10",
                                                          "rgb10a2", "a2r10g10b10", "rgba32f"]},
            "row_pitch": {"type": "integer", "minimum": 1},
            "mask_alpha": {"type": "boolean", "default": False},
        }, "required": ["path", "width", "height"]},
    },
    {
        "name": "analyze_depth",
        "description": "Quantify depth distribution and invalid depth pixels.",
        "inputSchema": {"type": "object", "properties": {
            "path": {"type": "string"},
            "width": {"type": "integer", "minimum": 1},
            "height": {"type": "integer", "minimum": 1},
            "reversed_z": {"type": "boolean", "default": False},
            "clear_depth": {"type": "number", "minimum": 0, "maximum": 1},
            "row_pitch": {"type": "integer", "minimum": 1},
            "pixel_format": {"type": "string", "enum": ["r32f", "d16_unorm", "d24_unorm_32"], "default": "r32f"},
        }, "required": ["path", "width", "height"]},
    },
    {
        "name": "reconstruct_world_pos",
        "description": "Legacy raw-depth interface; prefer analyze_capture with depth metadata and a same-frame mask. Manual callers must provide the matching inverse VP and row pitch when padded; never uses the latest camera implicitly.",
        "inputSchema": {"type": "object", "properties": {
            "path": {"type": "string"},
            "width": {"type": "integer", "minimum": 1},
            "height": {"type": "integer", "minimum": 1},
            "sample_step": {"type": "integer", "minimum": 1, "default": 16},
            "row_pitch": {"type": "integer", "minimum": 1},
            "clear_depth": {"type": "number", "minimum": 0, "maximum": 1},
            "pixel_format": {"type": "string", "enum": ["r32f", "d16_unorm", "d24_unorm_32"], "default": "r32f"},
            "inverse_vp": {"type": "array", "items": {"type": "number"},
                           "minItems": 16, "maxItems": 16},
            "reversed_z": {"type": "boolean", "default": False},
            "viewport": {"type": "object", "properties": {
                "x": {"type": "number"}, "y": {"type": "number"},
                "width": {"type": "number", "exclusiveMinimum": 0},
                "height": {"type": "number", "exclusiveMinimum": 0},
                "min_depth": {"type": "number"}, "max_depth": {"type": "number"},
            }, "required": ["x", "y", "width", "height", "min_depth", "max_depth"]},
        }, "required": ["path", "width", "height", "inverse_vp"]},
    },
    {
        "name": "compare_frames",
        "description": "Legacy raw-frame interface; prefer compare_captures with manifests. Computes per-channel and aggregate RGB MAE/RMSE/PSNR, 8x8 non-overlapping SSIM, 4-connected threshold regions and a separate valid-mask coverage delta. Values use encoded channel units, or float channel units for RGBA32F.",
        "inputSchema": {"type": "object", "properties": {
            "path_a": {"type": "string"},
            "path_b": {"type": "string"},
            "width": {"type": "integer", "minimum": 1},
            "height": {"type": "integer", "minimum": 1},
            "pixel_format": {"type": "string", "enum": ["rgba8", "bgra8", "rgb8", "a2bgr10",
                                                          "rgb10a2", "a2r10g10b10", "rgba32f"]},
            "threshold": {"type": "number", "minimum": 0.0, "default": 0.01},
            "row_pitch_a": {"type": "integer", "minimum": 1},
            "row_pitch_b": {"type": "integer", "minimum": 1},
            "mask_alpha": {"type": "boolean", "default": False},
            "peak_value": {"type": "number", "exclusiveMinimum": 0, "default": 1.0},
        }, "required": ["path_a", "path_b", "width", "height"]},
    },
]


def _call_engine_once(method, params=None):
    if os.name != "nt":
        return {"valid": False, "error": "ULRE named pipe is available on Windows only"}

    payload = {"jsonrpc": "2.0", "id": 1, "method": method}
    if params:
        payload["params"] = params
    request = json.dumps(payload).encode("utf-8")
    if len(request) > MAX_PIPE_REQUEST_BYTES:
        return {"valid": False, "error": "ULRE bridge request exceeds the size limit"}
    try:
        with open_engine_pipe() as pipe:
            if pipe.write(request) != len(request):
                return {"valid": False, "error": "Incomplete ULRE bridge request"}
            chunks = bytearray()
            while len(chunks) < MAX_PIPE_RESPONSE_BYTES:
                data = pipe.read(min(4096, MAX_PIPE_RESPONSE_BYTES - len(chunks)))
                if not data:
                    break
                chunks.extend(data)
                try:
                    envelope = json.loads(chunks)
                except (json.JSONDecodeError, UnicodeDecodeError):
                    continue
                if not isinstance(envelope, dict) or envelope.get("id") != 1:
                    return {"valid": False, "error": "Invalid ULRE bridge response ID"}
                if "error" in envelope:
                    return {"valid": False, "error": "ULRE bridge RPC error",
                            "detail": envelope["error"]}
                result = envelope.get("result")
                if not isinstance(result, dict):
                    return {"valid": False, "error": "Invalid ULRE bridge result"}
                return result
    except OSError as exc:
        return {"valid": False, "error": "ULRE bridge unavailable", "detail": str(exc)}
    return {"valid": False, "error": "Incomplete or oversized ULRE bridge response"}


def call_engine(method, params=None):
    result_queue = queue.Queue(maxsize=1)

    def worker():
        try:
            result_queue.put_nowait(_call_engine_once(method, params))
        except BaseException as exc:
            result_queue.put_nowait({
                "valid": False,
                "error": "ULRE bridge call failed",
                "detail": str(exc),
            })

    thread = threading.Thread(target=worker, name="ulre-engine-pipe-call", daemon=True)
    thread.start()
    thread.join(PIPE_CALL_TIMEOUT_SECONDS)
    if thread.is_alive():
        return {
            "valid": False,
            "error": "ULRE bridge call timeout",
            "detail": f"Exceeded {PIPE_CALL_TIMEOUT_SECONDS:.1f} seconds",
        }
    try:
        return result_queue.get_nowait()
    except queue.Empty:
        return {"valid": False, "error": "ULRE bridge call failed"}


def _sync_trace_bridge_result_error(data):
    """把 bridge 侧失败翻译成 UNKNOWN/FAIL 的口径（§4.3）。

    旧版 Bridge 没有这个方法，或者 schema 不认识时，只能报 UNKNOWN——
    绝不能把"查不到"读成"同步没问题"。
    """
    if not isinstance(data, dict):
        return {"valid": True, "status": "UNKNOWN", "reason": "bridge_response_invalid"}

    detail = data.get("detail")
    if isinstance(detail, dict) and detail.get("code") == -32601:
        return {"valid": True, "status": "UNKNOWN", "reason": "bridge_method_unavailable"}
    if data.get("status") == "disabled":
        return {"valid": True, "status": "UNKNOWN", "reason": "sync_trace_channel_disabled"}
    if data.get("status") == "capture_expired":
        return {"valid": True, "status": "UNKNOWN", "reason": "capture_expired"}
    if data.get("status") == "invalid_argument":
        return {"valid": False, "error": data.get("reason", "invalid_argument")}
    return {"valid": True, "status": "UNKNOWN",
            "reason": data.get("reason") or data.get("error") or "sync_trace_unavailable"}


SYNC_TRACE_SUPPORTED_SCHEMAS = (1, 2, 3)
SYNC_TRACE_MAX_AUDIT_EVENTS = 4096
SYNC_TRACE_MAX_AUDIT_PAGES = 32
SYNC_TRACE_MAX_AUDIT_BYTES = 4 * 1024 * 1024


def _cursor_offset(cursor):
    """从 `<capture_id>:<offset>` 游标里取 offset；解析失败返回 -1。"""
    try:
        return int(str(cursor).split(":", 1)[1])
    except (IndexError, ValueError):
        return -1


def fetch_sync_trace_pages(selectors, max_pages=SYNC_TRACE_MAX_AUDIT_PAGES):
    """把一次 capture 的所有页取完。

    有界：页数上限 + 事件数上限 + 字节上限；任一超限直接返回 UNKNOWN，
    不做无界聚合。返回 (meta, entries, error)。

    协议（R6）：`capture_id` 单独出现即请求该 capture 的第一页，随后用返回
    的 cursor 翻页；所有页必须绑定同一不可变 capture 与同一 schema，服务端
    保证 cursor 内嵌 ID 与请求 ID 一致（不一致是 invalid_argument）。
    旧版 Bridge 拒绝单独 capture_id（`capture_id_requires_cursor`）时退回
    "选择器定位 + 逐页校验"：此时若最新帧不是请求的 capture，报 UNKNOWN
    （旧 Bridge 无法按 ID 精确取页），绝不拿别的帧顶替。
    """
    requested_capture = selectors.get("capture_id")
    selector_params = {key: value for key, value in selectors.items()
                       if key in ("world_id", "frame_serial")}

    if requested_capture is not None and selector_params:
        # 歧义组合本地拒绝：服务端同样报 invalid_argument，不赌它选哪个。
        return None, None, {"valid": False,
                            "error": "capture_id_conflicts_with_selectors"}

    first = None
    legacy_fallback = False
    if requested_capture is not None:
        first = call_engine("get_sync_trace", {"capture_id": requested_capture})
        if (isinstance(first, dict) and not first.get("valid")
                and first.get("reason") == "capture_id_requires_cursor"):
            # 旧 Bridge 不支持按 ID 取首页：退回选择器定位 + 逐页校验。
            first = None
            legacy_fallback = True

    if first is None:
        first = call_engine("get_sync_trace", selector_params)
    if not isinstance(first, dict) or not first.get("valid"):
        return None, None, _sync_trace_bridge_result_error(first)

    schema = first.get("schema_version")
    if schema not in SYNC_TRACE_SUPPORTED_SCHEMAS:
        return None, None, {"valid": True, "status": "UNKNOWN",
                            "reason": "unsupported_schema", "schema_version": schema}

    if requested_capture is not None and str(first.get("capture_id")) != str(requested_capture):
        if legacy_fallback:
            # 旧 Bridge 只能看到最新帧，无法证明请求的 capture 已淘汰：
            # 报能力缺失，不误报 expired，更不拿别的帧顶替。
            reason = "capture_id_first_page_unsupported"
        else:
            # 服务端对按 ID 的首页请求返回了别的 capture：协议违例。
            reason = "capture_id_mismatch"
        return None, None, {"valid": True, "status": "UNKNOWN",
                            "reason": reason,
                            "requested_capture_id": str(requested_capture),
                            "latest_capture_id": str(first.get("capture_id"))}

    entries = list(first.get("events") or [])
    meta = first
    capture_id = first.get("capture_id")
    cursor = first.get("next_cursor")
    total_bytes = len(str(first).encode("utf-8", "ignore"))

    pages = 1
    while cursor is not None:
        if pages >= max_pages:
            return meta, entries, {"valid": True, "status": "UNKNOWN",
                                   "reason": "page_limit_reached"}
        if len(entries) > SYNC_TRACE_MAX_AUDIT_EVENTS:
            return meta, entries, {"valid": True, "status": "UNKNOWN",
                                   "reason": "event_limit_reached"}

        page = call_engine("get_sync_trace", {
            "capture_id": int(capture_id) if str(capture_id).isdigit() else capture_id,
            "cursor": cursor,
            "limit": 256,
        })
        if not isinstance(page, dict) or not page.get("valid"):
            return meta, entries, _sync_trace_bridge_result_error(page)

        # 每页必须仍绑定同一不可变 capture、同一 schema，且 cursor 在推进。
        if str(page.get("capture_id")) != str(capture_id):
            return meta, entries, {"valid": True, "status": "UNKNOWN",
                                   "reason": "capture_id_changed_mid_page",
                                   "capture_id": str(capture_id),
                                   "page_capture_id": str(page.get("capture_id"))}
        if page.get("schema_version") != schema:
            return meta, entries, {"valid": True, "status": "UNKNOWN",
                                   "reason": "schema_changed_mid_page",
                                   "schema_version": page.get("schema_version")}
        next_cursor = page.get("next_cursor")
        if next_cursor is not None and _cursor_offset(next_cursor) <= _cursor_offset(cursor):
            return meta, entries, {"valid": True, "status": "UNKNOWN",
                                   "reason": "cursor_no_progress", "cursor": str(cursor)}

        entries.extend(page.get("events") or [])
        total_bytes += len(str(page).encode("utf-8", "ignore"))
        if total_bytes > SYNC_TRACE_MAX_AUDIT_BYTES:
            return meta, entries, {"valid": True, "status": "UNKNOWN",
                                   "reason": "byte_limit_reached",
                                   "bytes": total_bytes}
        cursor = next_cursor
        pages += 1

    if len(entries) > SYNC_TRACE_MAX_AUDIT_EVENTS:
        return meta, entries, {"valid": True, "status": "UNKNOWN",
                               "reason": "event_limit_reached"}

    return meta, entries, None


def _mask_hex(mask):
    """解码 {"hex": "0x..."}；缺失或非法返回 None（不可静默当作可信 0）。"""
    if not isinstance(mask, dict):
        return None
    raw = mask.get("hex")
    if not isinstance(raw, str):
        return None
    try:
        return int(raw, 16)
    except ValueError:
        return None


_SYNC_K_MEMORY = 0
_SYNC_K_BUFFER = 1
_SYNC_K_IMAGE = 2
_SYNC_MAX_PAIRS = 256           # 关联审计必须有界
_SYNC_REMAINING = 0xFFFFFFFF    # VK_REMAINING_MIP_LEVELS / LAYERS
_SYNC_RW_KNOWN = ("read", "write", "read_write")   # schema3 可信访问意图


def _sync_image_sub(entry):
    """image 子资源区间 (aspect, mip_lo, mip_hi, layer_lo, layer_hi)。

    任一字段缺失、为 0（引擎未解析 REMAINING 哨兵）或范围为空 => None，
    表示该事件不可参与 layout 链。
    """
    aspect = entry.get("aspect_mask")
    base_mip = entry.get("base_mip")
    level_count = entry.get("level_count")
    base_layer = entry.get("base_layer")
    layer_count = entry.get("layer_count")
    values = (aspect, base_mip, level_count, base_layer, layer_count)
    if any(not isinstance(v, int) or v < 0 for v in values):
        return None
    if aspect <= 0 or level_count <= 0 or layer_count <= 0:
        return None
    if level_count == _SYNC_REMAINING or layer_count == _SYNC_REMAINING:
        return None
    return (aspect, base_mip, base_mip + level_count,
            base_layer, base_layer + layer_count)


def _sync_sub_intersects(a, b):
    return (a[0] & b[0]) != 0 and a[1] < b[2] and b[1] < a[2] \
        and a[3] < b[4] and b[3] < a[4]


def _sync_identity_key(entry):
    """R7 起优先稳定身份；schema<=2 的 barrier 退化到 native_handle。"""
    resource_id = entry.get("resource_id")
    if resource_id not in (None, "0", 0):
        return (str(resource_id), str(entry.get("generation")))
    handle = entry.get("native_handle")
    return None if handle is None else ("h" + str(handle),)


def _audit_layout_continuity(add, entries):
    """按稳定身份 + 精确重叠子资源维护 layout 链（R8）。

    - 只有子资源元组完全相同的相邻事件才判定 old/new 接续；
    - 部分重叠无法用单值链证明连续性 => UNKNOWN，不猜冲突；
    - 互不相交的 mip/aspect/layer 天然是不同链，不得互相误判；
    - UNDEFINED(0) 允许作为合法重锚；
    - 身份缺失 / 子资源字段缺失 => UNKNOWN；
    - declared image use 的 layout 也参与链尾比对。
    """
    chains = {}          # identity -> list of [sub, last_new]
    broken = []          # [prev_id, cur_id]
    unknowns = {}
    seen_events = 0

    def bump(reason):
        unknowns[reason] = unknowns.get(reason, 0) + 1

    layout_events = []
    for entry in entries:
        kind = entry.get("entry")
        if kind == "barrier":
            if entry.get("resource_kind") != _SYNC_K_IMAGE:
                continue
            layout_events.append(entry)
        elif kind == "use":
            if entry.get("resource_kind") != _SYNC_K_IMAGE:
                continue
            if entry.get("declaration_source") != "declared" \
                    or entry.get("identity_unknown"):
                continue
            layout_events.append(entry)

    if not layout_events:
        add("layout_continuity", "UNKNOWN", "no image layout events in the capture")
        return

    for entry in sorted(layout_events,
                        key=lambda e: (_sync_event_id(e)
                                       if _sync_event_id(e) is not None else -1)):
        if _sync_event_id(entry) is None:
            bump("missing_event_id")
            continue
        if entry.get("identity_unknown"):
            bump("identity_unknown_event")
            continue
        sub = _sync_image_sub(entry)
        if sub is None:
            bump("subresource_unresolved")
            continue
        identity = _sync_identity_key(entry)
        if identity is None:
            bump("missing_identity")
            continue
        seen_events += 1
        tracked = chains.setdefault(identity, [])
        is_barrier = entry.get("entry") == "barrier"
        new_layout = (entry.get("new_layout") if is_barrier
                      else entry.get("layout"))
        anchor = entry.get("old_layout") if is_barrier else new_layout
        if anchor is None:
            bump("layout_field_missing")
            continue
        if not is_barrier and anchor == 0:
            # use 没有可信 layout（UNDEFINED 对 use 无意义）=> 不可判定
            bump("use_layout_undefined")
            continue
        partial = False
        chained = False
        for item in tracked:
            if not _sync_sub_intersects(sub, item[0]):
                continue
            if item[0] != sub:
                partial = True
                continue
            chained = True
            previous_new = item[1]
            # UNDEFINED 是合法的重新锚定；use 只验证链尾
            if previous_new is not None and previous_new != 0 \
                    and anchor != 0 and anchor != previous_new:
                broken.append([item[2], entry.get("event_id")])
        if partial:
            bump("partial_subresource_overlap")
        if not chained:
            tracked.append([sub, new_layout, entry.get("event_id")])
        else:
            for item in tracked:
                if item[0] == sub:
                    item[1] = new_layout
                    item[2] = entry.get("event_id")

    if broken:
        add("layout_continuity", "FAIL",
            "%d image layout transitions do not chain on identical subresources"
            % len(broken), broken[:8])
    elif unknowns:
        add("layout_continuity", "UNKNOWN",
            "layout chains cover %d events; not analyzable: %s"
            % (seen_events, ", ".join("%s=%d" % kv for kv in sorted(unknowns.items()))))
    else:
        add("layout_continuity", "PASS",
            "%d layout chains (%d events) are continuous on exact subresources"
            % (len(chains), seen_events))


def _sync_event_id(entry):
    try:
        return int(entry.get("event_id"))
    except (TypeError, ValueError):
        return None


def _sync_byte_range(entry):
    """访问字节区间；whole_size / 缺字段 => None（区间不可确定）。"""
    if entry.get("whole_size"):
        return None
    try:
        offset = int(entry.get("offset") or 0)
        size = int(entry.get("size") or 0)
    except (TypeError, ValueError):
        return None
    if size <= 0:
        return None
    return offset, offset + size


def _sync_hazard_kinds(producer, consumer):
    def bits(entry):
        rw = entry.get("read_write")
        if rw not in _SYNC_RW_KNOWN:
            return True, True     # 未知意图：保守地视为可读写，交 UNKNOWN 处理
        return rw in ("write", "read_write"), rw in ("read", "read_write")
    pw, pr = bits(producer)
    cw, cr = bits(consumer)
    kinds = []
    if pw and cr:
        kinds.append("RAW")
    if pw and cw:
        kinds.append("WAW")
    if pr and cw:
        kinds.append("WAR")
    return kinds


_SYNC_NO_PASS = 0xFFFFFFFF      # 清身份后的 pass_index 哨兵


def _sync_pass_id(entry):
    """有效 pass 身份；哨兵 / 缺字段 / 非法 => None（不可参与执行顺序建模）。"""
    pid = entry.get("pass_id")
    if isinstance(pid, int) and 0 <= pid < _SYNC_NO_PASS:
        return pid
    return None


def _sync_scope_cover(need, have):
    """掩码覆盖三态：1=need⊆have；0=完全不相交；None=部分重叠或不可解析。"""
    if need is None or have is None:
        return None
    if need & ~have == 0:
        return 1
    if need & have == 0:
        return 0
    return None


def _sync_side_cover(use, stage_have, access_have, need_access):
    """barrier 某一侧（src/dst）对 use 声明的执行/内存作用域覆盖。"""
    results = [_sync_scope_cover(_mask_hex(use.get("stage")), stage_have)]
    if need_access:
        results.append(_sync_scope_cover(_mask_hex(use.get("access")), access_have))
    if all(r == 1 for r in results):
        return 1
    if any(r == 0 for r in results):
        return 0
    return None


def _sync_barrier_scope(kinds, producer, consumer, barrier):
    """barrier 的 stage/access 是否覆盖该危险对：1=全覆盖，0=全不相关，None=不定。

    RAW/WAW 需两侧内存作用域（access）覆盖；WAR 只需执行依赖（stage）。
    任一危险类型不可判定 => 整体不定（fail-closed，不猜跨 barrier 链）。
    """
    src_stage = _mask_hex(barrier.get("src_stage"))
    dst_stage = _mask_hex(barrier.get("dst_stage"))
    src_access = _mask_hex(barrier.get("src_access"))
    dst_access = _mask_hex(barrier.get("dst_access"))
    results = []
    for kind in kinds:
        need_access = kind != "WAR"
        src = _sync_side_cover(producer, src_stage, src_access, need_access)
        dst = _sync_side_cover(consumer, dst_stage, dst_access, need_access)
        if src == 1 and dst == 1:
            results.append(1)
        elif src == 0 and dst == 0:
            results.append(0)
        else:
            results.append(None)
    if all(r == 1 for r in results):
        return 1
    if all(r == 0 for r in results):
        return 0
    return None


def _sync_barrier_target(barrier, identity, lo, hi):
    """barrier 与依赖的身份/队列/区间相关性：global/match/mismatch/indeterminate。"""
    if barrier.get("resource_kind") == _SYNC_K_MEMORY:
        return "global"
    if (barrier.get("identity_unknown")
            or barrier.get("pnext_unsupported")
            or barrier.get("truncated")):
        return "indeterminate"
    if (str(barrier.get("resource_id")) != identity[0]
            or str(barrier.get("generation")) != identity[1]):
        return "mismatch"
    src_q = barrier.get("src_queue_family")
    dst_q = barrier.get("dst_queue_family")
    if src_q is None or dst_q is None or src_q != dst_q:
        # 队列族缺失或不同（含 IGNORED 端）：所有权移交/跨队列，覆盖证据不足
        return "indeterminate"
    if not barrier.get("whole_size"):
        brange = _sync_byte_range(barrier)
        if brange is None:
            return "indeterminate"
        if lo is not None and (brange[0] > lo or brange[1] < hi):
            return "mismatch"
    return "match"


def _producer_prebarrier_ok(barriers, p_pass, identity, producer, prange):
    """生产者自身前置 barrier 的 dst 作用域必须覆盖其声明访问。

    前置 barrier 先于本 pass 访问执行，不能作为本 pass 写出依赖的覆盖证据；
    若它与声明的作用域错配（零/部分覆盖、跨队列、pnext/截断），说明存在
    未建模的前序依赖，整体降级 UNKNOWN 而非伪 PASS/FAIL。
    """
    p_stage = _mask_hex(producer.get("stage"))
    p_access = _mask_hex(producer.get("access"))
    for barrier in barriers:
        if _sync_pass_id(barrier) != p_pass \
                or barrier.get("origin") != "automatic":
            continue
        if (barrier.get("identity_unknown")
                or str(barrier.get("resource_id")) != identity[0]
                or str(barrier.get("generation")) != identity[1]):
            continue
        if not barrier.get("whole_size"):
            brange = _sync_byte_range(barrier)
            if brange is None:
                return False
            if brange[1] <= prange[0] or brange[0] >= prange[1]:
                continue          # 不相交区域的前置 barrier 与本访问无关
            if brange[0] > prange[0] or brange[1] < prange[1]:
                return False      # 只覆盖生产者区间的一部分
        if barrier.get("pnext_unsupported") or barrier.get("truncated"):
            return False
        src_q = barrier.get("src_queue_family")
        dst_q = barrier.get("dst_queue_family")
        if src_q is None or dst_q is None or src_q != dst_q:
            return False
        if _sync_scope_cover(p_stage, _mask_hex(barrier.get("dst_stage"))) != 1:
            return False
        if _sync_scope_cover(p_access, _mask_hex(barrier.get("dst_access"))) != 1:
            return False
    return True


def _audit_dependency_association(add, uses, barriers, meta):
    """schema 3：按真实 recorder 执行语义把 declared use 与 barrier 关联。

    真实录制顺序（FramePassScheduler::ExecutePass）：
      SetPassIdentity → RecordPassUses → automatic 前置 barrier → pass 执行。
    因此消费者的 use 声明先于其前置 barrier；覆盖 P→C 依赖的 barrier 在
    P 的访问之后、C 的访问之前执行，即落在 (pre_end[P], pre_end[C]] 窗口，
    其中 pre_end 是该 pass 最后一条 use / 前置 barrier 的 event_id。
    覆盖必须由 stage/access 作用域证明，绝不因 origin=automatic 而 PASS。

    三态（fail-closed）：可证覆盖 => PASS；可证缺失 => FAIL；
    模型无法完整解释（跨 barrier 链、全局 memory barrier、manual、跨队列、
    image 子资源、同 pass、丢事件、旧 schema、缺字段等）=> UNKNOWN。
    """
    dropped = (int(meta.get("dropped_event_count") or 0)
               + int(meta.get("dropped_use_count") or 0))

    ordered_barriers = sorted(
        (b for b in barriers if _sync_event_id(b) is not None),
        key=_sync_event_id)

    # 按真实录制顺序建立 pass 的 use 块跨度与前置 barrier 末尾
    pass_spans = {}
    interleaved = False
    last_pid = None
    for use in sorted((u for u in uses
                       if u.get("declaration_source") == "declared"
                       and not u.get("identity_unknown")
                       and _sync_event_id(u) is not None
                       and _sync_pass_id(u) is not None),
                      key=_sync_event_id):
        pid = _sync_pass_id(use)
        eid = _sync_event_id(use)
        if pid != last_pid and pid in pass_spans:
            interleaved = True      # 同一 pass 的 use 块被拆散：录制异常
        span = pass_spans.setdefault(pid, [eid, eid])
        span[0] = min(span[0], eid)
        span[1] = max(span[1], eid)
        last_pid = pid

    pre_end = {pid: span[1] for pid, span in pass_spans.items()}
    for barrier in ordered_barriers:
        pid = _sync_pass_id(barrier)
        if pid is not None and barrier.get("origin") == "automatic":
            eid = _sync_event_id(barrier)
            if pid in pre_end:
                pre_end[pid] = max(pre_end[pid], eid)
            else:
                pre_end[pid] = eid

    groups = {}
    unmodeled_identities = set()
    image_groups = {}
    for use in uses:
        identity = (str(use.get("resource_id")), str(use.get("generation")))
        kind = use.get("resource_kind")
        declared = (use.get("declaration_source") == "declared"
                    and not use.get("identity_unknown")
                    and _sync_event_id(use) is not None)
        if kind == _SYNC_K_IMAGE:
            if declared:
                image_groups.setdefault(identity, []).append(use)
            continue
        if kind != _SYNC_K_BUFFER or use.get("identity_unknown"):
            continue
        if not declared or _sync_pass_id(use) is None:
            unmodeled_identities.add(identity)
            continue
        groups.setdefault(identity, []).append(use)

    pairs = passed = 0
    failing = []
    unknowns = {}
    capped = False

    def bump(reason):
        unknowns[reason] = unknowns.get(reason, 0) + 1

    # 身份上存在未建模 use 且无法形成危险对时也要挡 PASS
    for identity in unmodeled_identities:
        if identity in groups and len(groups[identity]) < 2:
            bump("undeclared_use_on_identity")

    # image 子资源危险对：当前模型不解释 image 内存依赖 => UNKNOWN
    for identity, items in image_groups.items():
        if len(items) < 2:
            continue
        flagged = False
        for i in range(len(items)):
            for j in range(i + 1, len(items)):
                if not _sync_hazard_kinds(items[i], items[j]):
                    continue
                sa = _sync_image_sub(items[i])
                sb = _sync_image_sub(items[j])
                if sa is not None and sb is not None \
                        and not _sync_sub_intersects(sa, sb):
                    continue
                flagged = True
                break
            if flagged:
                break
        if flagged:
            bump("image_subresource_unmodeled")

    for identity in sorted(groups):
        items = sorted(groups[identity], key=_sync_event_id)
        for i in range(len(items) - 1):
            for j in range(i + 1, len(items)):
                producer, consumer = items[i], items[j]
                kinds = _sync_hazard_kinds(producer, consumer)
                if not kinds:
                    continue
                prange = _sync_byte_range(producer)
                crange = _sync_byte_range(consumer)
                if prange is not None and crange is not None:
                    lo = max(prange[0], crange[0])
                    hi = min(prange[1], crange[1])
                    if lo >= hi:
                        continue          # 区间不相交，无数据危险
                else:
                    lo = hi = None
                pairs += 1
                if pairs > _SYNC_MAX_PAIRS:
                    capped = True
                    break
                p_pass = _sync_pass_id(producer)
                c_pass = _sync_pass_id(consumer)
                if identity in unmodeled_identities:
                    bump("undeclared_use_on_identity")
                elif dropped:
                    bump("dropped_events")
                elif interleaved:
                    bump("pass_use_interleaved")
                elif (producer.get("read_write") not in _SYNC_RW_KNOWN
                      or consumer.get("read_write") not in _SYNC_RW_KNOWN):
                    bump("access_intent_unknown")
                elif lo is None:
                    bump("unknown_access_range")
                elif p_pass == c_pass:
                    bump("same_pass_unmodeled")
                elif (_mask_hex(producer.get("stage")) in (None, 0)
                      or _mask_hex(producer.get("access")) in (None, 0)
                      or _mask_hex(consumer.get("stage")) in (None, 0)
                      or _mask_hex(consumer.get("access")) in (None, 0)):
                    bump("use_scope_unresolved")
                elif pre_end.get(p_pass, 0) >= pass_spans[c_pass][0]:
                    bump("pass_block_overlap")
                elif not _producer_prebarrier_ok(
                        ordered_barriers, p_pass, identity, producer, prange):
                    bump("producer_prebarrier_scope_mismatch")
                else:
                    p_id = _sync_event_id(producer)
                    c_id = _sync_event_id(consumer)
                    window_lo = pre_end[p_pass]
                    window_hi = pre_end[c_pass]
                    auto_cover = manual_cover = indeterminate = False
                    for barrier in ordered_barriers:
                        b_id = _sync_event_id(barrier)
                        if b_id <= window_lo:
                            continue
                        if b_id > window_hi:
                            break
                        target = _sync_barrier_target(barrier, identity, lo, hi)
                        if target == "mismatch":
                            continue
                        if barrier.get("origin") != "automatic":
                            # manual/external：位置或意图不可验证，只挡 FAIL
                            manual_cover = True
                            continue
                        if target in ("global", "indeterminate"):
                            indeterminate = True
                            continue
                        b_pid = _sync_pass_id(barrier)
                        definite = b_pid is not None and b_pid != p_pass
                        scope = _sync_barrier_scope(
                            kinds, producer, consumer, barrier)
                        if not definite:
                            if scope != 0:
                                indeterminate = True
                            continue
                        if scope == 1:
                            auto_cover = True
                        elif scope is None:
                            indeterminate = True
                        # scope == 0：可证不相关，忽略
                    if auto_cover:
                        passed += 1
                    elif manual_cover:
                        bump("manual_coverage_only")
                    elif indeterminate:
                        bump("indeterminate_barrier")
                    else:
                        failing.append([p_id, c_id, kinds])
            if capped:
                break

    if failing:
        add("dependency_direction", "FAIL",
            "%d declared buffer access pair(s) have no qualifying barrier "
            "in their execution window: %s" % (len(failing), "; ".join(
                "%s ev%s->ev%s" % ("/".join(k), a, b)
                for a, b, k in failing[:4])),
            [x for pair in failing[:8] for x in pair[:2]])
    elif unknowns or capped:
        bits = ["%s=%d" % (k, v) for k, v in sorted(unknowns.items())]
        if capped:
            bits.append("association_capped=%d" % _SYNC_MAX_PAIRS)
        add("dependency_direction", "UNKNOWN",
            "%d/%d buffer hazard pair(s) verified as covered; unverifiable: %s"
            % (passed, pairs, ", ".join(bits)))
    elif pairs:
        add("dependency_direction", "PASS",
            "%d buffer hazard pair(s) covered by scope-verified automatic "
            "barriers" % passed)
    else:
        add("dependency_direction", "PASS",
            "no buffer hazard pairs among declared uses to associate")


def audit_sync_trace_entries(meta, entries):
    """离线审计：use 声明 vs 实际 barrier。

    规则状态严格三态：
      PASS    —— 相关覆盖完整且证据充分；
      FAIL    —— 存在明确冲突；
      UNKNOWN —— 缺声明、手工屏障原因未知、丢事件、外部访问、非单队列假设。
    """
    findings = []

    def add(rule, status, detail, events=None):
        findings.append({
            "rule": rule,
            "status": status,
            "detail": detail,
            "event_ids": events or [],
        })

    coverage = meta.get("coverage") or {}
    coverage_names = coverage.get("names") or []

    # 1) 声明覆盖
    uses = [e for e in entries if e.get("entry") == "use"]
    barriers = [e for e in entries if e.get("entry") == "barrier"]
    if "declared_use" in coverage_names and uses:
        add("declared_use_present", "PASS", f"{len(uses)} declared use events")
    else:
        add("declared_use_present", "UNKNOWN",
            "capture carries no declared use events, so no barrier can be attributed")

    # 2) 采集完整性：partial / aborted / 截断 / 不支持 pNext 一律如实 UNKNOWN（R9）
    notes = []
    record_status = meta.get("record_status")
    if record_status == "aborted":
        notes.append("recording aborted")
    elif record_status != "recorded":
        notes.append("record_status=%s" % (record_status or "missing"))
    dropped = int(meta.get("dropped_event_count") or 0) + int(meta.get("dropped_use_count") or 0)
    if dropped:
        notes.append("%d events/uses dropped" % dropped)
    pnext = max(int(meta.get("pnext_unsupported_count") or 0),
                sum(1 for b in barriers if b.get("pnext_unsupported")))
    if pnext:
        notes.append("%d barriers with unsupported pNext" % pnext)
    truncated = max(int(meta.get("truncated_barrier_count") or 0),
                    sum(1 for b in barriers if b.get("truncated")))
    if truncated:
        notes.append("%d truncated barrier records" % truncated)
    if notes:
        add("capture_completeness", "UNKNOWN",
            "capture is not complete: " + "; ".join(notes))
    else:
        add("capture_completeness", "PASS",
            "recorded in full: no drops, truncation, or unsupported pNext")

    # 3) 提交状态：录制成功不等于 GPU 执行过
    submit_status = meta.get("submit_status")
    if submit_status == "submitted":
        add("submit_state", "UNKNOWN",
            "submitted only means the command buffer was submitted; "
            "gpu_completion is unknown without a fence")
    elif submit_status == "failed":
        add("submit_state", "FAIL", "the frame was submitted but the submission failed")
    else:
        add("submit_state", "UNKNOWN", f"submit_status={submit_status}")

    # 4) 手工屏障没有因果数据 ⇒ 相关依赖 UNKNOWN
    manual = [b for b in barriers if b.get("origin") == "manual"]
    if manual:
        add("manual_barrier_reasons", "UNKNOWN",
            f"{len(manual)} manual barriers carry no dependency cause",
            [b.get("event_id") for b in manual[:8]])
    else:
        add("manual_barrier_reasons", "PASS", "no manual barriers in the capture")

    # 5) 依赖方向自洽：dst 必须非空；无 src 访问则只能是纯 layout 转换
    bad_direction = []
    layout_only_bad = []
    missing_mask = []
    for barrier in barriers:
        dst_stage = _mask_hex(barrier.get("dst_stage"))
        src_stage = _mask_hex(barrier.get("src_stage"))
        src_access = _mask_hex(barrier.get("src_access"))
        if dst_stage is None or src_stage is None or src_access is None:
            missing_mask.append(barrier.get("event_id"))   # R9：不静默当作 0
            continue
        if dst_stage == 0:
            bad_direction.append(barrier.get("event_id"))
            continue
        if src_stage == 0 and src_access == 0:
            if barrier.get("resource_kind") != 2:  # 非 image
                layout_only_bad.append(barrier.get("event_id"))
                continue
            if barrier.get("old_layout") == barrier.get("new_layout"):
                layout_only_bad.append(barrier.get("event_id"))

    if bad_direction:
        add("dependency_direction", "FAIL",
            f"{len(bad_direction)} barriers have an empty destination stage",
            bad_direction[:8])
    elif layout_only_bad:
        add("dependency_direction", "FAIL",
            f"{len(layout_only_bad)} barriers have no source scope and are not a layout transition",
            layout_only_bad[:8])
    elif missing_mask:
        add("dependency_direction", "UNKNOWN",
            "%d barriers carry missing or undecodable stage/access masks; "
            "they are not silently treated as empty" % len(missing_mask),
            missing_mask[:8])
    elif int(meta.get("schema_version") or 0) < 3:
        # schema 2 的 barrier 事件只有原生句柄、没有稳定身份，
        # 与 use 声明分属两个不可关联的身份域——只能如实降级为 UNKNOWN。
        add("dependency_direction", "UNKNOWN",
            "schema v%s barriers carry no stable resource identity; "
            "declared uses cannot be honestly associated with them"
            % (meta.get("schema_version") or "?"))
    else:
        _audit_dependency_association(add, uses, barriers, meta)

    # 6) layout 连续性：按稳定身份 + 精确子资源链维护（R8）
    _audit_layout_continuity(add, entries)

    # 7) 同一资源只能有一个代际
    generations = {}
    conflict = []
    for entry in entries:
        resource_id = entry.get("resource_id")
        generation = entry.get("generation")
        if resource_id is None or generation is None:
            continue
        if resource_id in generations and generations[resource_id] != generation:
            conflict.append(entry.get("event_id"))
        generations[resource_id] = generation

    if conflict:
        add("generation_consistency", "FAIL",
            "the same resource id appears with more than one generation", conflict[:8])
    elif generations:
        add("generation_consistency", "PASS",
            f"{len(generations)} resources keep a single generation")
    else:
        add("generation_consistency", "UNKNOWN", "no resource identities in the capture")

    # 8) 边界顺序：只有观测到的才判，没观测到一律 UNKNOWN
    order_rank = {"acquire": 0, "submit": 1, "present": 2}
    observed = [(order_rank.get(b.get("kind")), b.get("kind"))
                for b in (meta.get("boundaries") or [])
                if b.get("kind") in order_rank]
    observed = [(rank, kind) for rank, kind in observed if rank is not None]
    if len(observed) >= 2:
        ranks = [rank for rank, _ in observed]
        if ranks != sorted(ranks):
            add("boundary_order", "FAIL",
                "acquire/submit/present are not in order",
                [b.get("sequence") for b in (meta.get("boundaries") or [])])
        else:
            add("boundary_order", "PASS", "acquire -> submit -> present observed in order")
    else:
        add("boundary_order", "UNKNOWN",
            "fewer than two WSI boundaries were observed; queue order is not evidenced")

    statuses = [f["status"] for f in findings]
    if "FAIL" in statuses:
        overall = "FAIL"
    elif "UNKNOWN" in statuses:
        overall = "UNKNOWN"
    else:
        overall = "PASS"

    return {
        "valid": True,
        "status": overall,
        "capture_id": meta.get("capture_id"),
        "world_id": meta.get("world_id"),
        "frame_serial": meta.get("frame_serial"),
        "schema_version": meta.get("schema_version"),
        "coverage": coverage,
        "use_count": len(uses),
        "barrier_count": len(barriers),
        "findings": findings,
    }


def build_acceptance_decisions(decoded):
    """把 `decode_cull_diagnostic()` 的记录转成 `run_cull_acceptance` 的决策数组。

    未知相位一律判为证据无效：引擎侧会拒绝，若在这里静默归到 single，
    两阶段门禁会被单阶段口径悄悄顶替。
    """
    if not isinstance(decoded, dict) or not decoded.get("valid"):
        return {"valid": False, "error": "diagnostic_decode_invalid",
                "detail": None if not isinstance(decoded, dict)
                          else decoded.get("error")}
    records = decoded.get("records")
    if not isinstance(records, list) or not records:
        return {"valid": False, "error": "no_diagnostic_decisions"}

    decisions = []
    for record in records:
        phase = record.get("cull_phase")
        if phase not in ("single", "early", "late"):
            return {"valid": False, "error": "unknown_cull_phase",
                    "detail": phase}
        identity = {
            key: record.get(key)
            for key in ("entity_index", "entity_generation", "template_id",
                        "part_row", "meshlet_row", "geometry_id")
        }
        if any(not isinstance(value, int) for value in identity.values()):
            return {"valid": False, "error": "incomplete_decision_identity"}
        identity["cull_phase"] = phase
        identity["rejected"] = bool(record.get("rejected_stage_mask", 0))
        decisions.append(identity)

    return {"valid": True, "decisions": decisions,
            "rejected_count": sum(1 for item in decisions if item["rejected"]),
            "frame_serial": decoded.get("frame_serial")}


def decode_cull_diagnostic(path):
    try:
        with open(path, "rb") as capture_file:
            data = capture_file.read()
    except OSError as exc:
        return {"valid": False, "error": "capture_read_failed", "detail": str(exc)}

    if len(data) < 16:
        return {"valid": False, "error": "incomplete_header"}

    count, overflow, capacity, frame_serial = struct.unpack_from("<IIII", data, 0)
    if capacity == 0:
        return {"valid": False, "error": "invalid_capacity", "frame_serial": frame_serial}
    if overflow != 0:
        return {"valid": False, "error": "overflow", "count": count,
                "overflow": overflow, "capacity": capacity, "frame_serial": frame_serial}
    if count > capacity:
        return {"valid": False, "error": "count_exceeds_capacity", "count": count,
                "capacity": capacity, "frame_serial": frame_serial}

    record_count = 16 + count * 64
    if len(data) < record_count:
        return {"valid": False, "error": "truncated_records",
                "required_bytes": record_count, "actual_bytes": len(data)}

    records = []
    rejected_count = 0
    passed_count = 0
    for index in range(count):
        offset = 16 + index * 64
        values = struct.unpack_from("<13IffI", data, offset)
        (entity_index, entity_generation, template_id, part_row, geometry_id,
         evaluated_stage_mask, rejected_stage_mask, meshlet_row,
         hzb_mip, screen_texel_min_x, screen_texel_min_y,
         screen_texel_max_x, screen_texel_max_y,
         nearest_depth, hzb_extreme_depth, hzb_sampled_and_phase) = values

        hzb_sampled = hzb_sampled_and_phase & 0xFF
        phase_code = (hzb_sampled_and_phase >> 8) & 0xFF
        cull_phase = {0: "single", 1: "early", 2: "late"}.get(
            phase_code, "unknown")

        first_reject_stage = None
        for stage in range(3, 9):
            if (rejected_stage_mask & (1 << stage)) != 0:
                first_reject_stage = stage
                break
        if rejected_stage_mask:
            rejected_count += 1
        else:
            passed_count += 1

        records.append({
            "entity_index": entity_index,
            "entity_generation": entity_generation,
            "template_id": template_id,
            "part_row": part_row,
            "geometry_id": geometry_id,
            "meshlet_row": meshlet_row,
            "evaluated_stage_mask": evaluated_stage_mask,
            "rejected_stage_mask": rejected_stage_mask,
            "first_reject_stage": first_reject_stage,
            "cull_phase": cull_phase,
            "phase_code": phase_code,
            "hzb": {
                "mip": hzb_mip,
                "screen_texel_min_x": screen_texel_min_x,
                "screen_texel_min_y": screen_texel_min_y,
                "screen_texel_max_x": screen_texel_max_x,
                "screen_texel_max_y": screen_texel_max_y,
                "nearest_depth": nearest_depth,
                "extreme_depth": hzb_extreme_depth,
                "sampled": hzb_sampled,
            },
        })

    return {
        "valid": True,
        "frame_serial": frame_serial,
        "count": count,
        "capacity": capacity,
        "overflow": overflow,
        "passed_count": passed_count,
        "rejected_count": rejected_count,
        "records": records,
    }


CAPTURE_COLOR_LIMIT = 8
CAPTURE_GROUP_MEMBER_LIMIT = 9


def preflight_capture_frame(arguments):
    """校验 capture_frame 选择器，返回 ``(error, forwarded_arguments)``。

    附件语义最终由引擎裁定；这里只做结果确定的本地拦截（互斥选择器、明显
    畸形语法、超出上限），避免把注定失败的请求送进命名管道。
    """
    if not isinstance(arguments, dict):
        return "invalid_arguments", None
    forwarded = {key: arguments[key] for key in ("target_id", "attachment", "attachments")
                 if key in arguments}
    target_id = forwarded.get("target_id")
    if isinstance(target_id, bool) or not isinstance(target_id, int) or target_id < 0:
        # 引擎只对无符号整数认定 target_id 存在，其它一律 missing_target_id
        return "missing_target_id", None
    if "attachment" in forwarded and "attachments" in forwarded:
        return "ambiguous_attachment_selector", None
    selectors = forwarded.get("attachments")
    if selectors is None:
        return None, forwarded  # 兼容路径：单附件请求原样转发
    if not isinstance(selectors, list) or not selectors:
        return "invalid_attachment_list", None
    if len(selectors) > CAPTURE_GROUP_MEMBER_LIMIT:
        return "too_many_attachments", None
    seen = set()
    for selector in selectors:
        if isinstance(selector, str):
            if selector == "color":
                key = ("color", 0)
            elif selector == "depth":
                key = ("depth", 0)
            elif selector.startswith("color") and selector[5:].isdigit():
                key = ("color", int(selector[5:]))
            else:
                return "invalid_attachment_selector", None
        elif isinstance(selector, dict):
            text = selector.get("attachment")
            index = selector.get("index", 0)
            if text not in ("color", "depth") or type(index) is not int or index < 0:
                return "invalid_attachment_selector", None
            if text == "depth" and index != 0:
                return "invalid_attachment_selector", None
            key = (text, index)
        else:
            return "invalid_attachment_selector", None
        if key[0] == "color" and key[1] >= CAPTURE_COLOR_LIMIT:
            return "attachment_out_of_range", None
        if key in seen:
            return "duplicate_attachment", None
        seen.add(key)
    return None, forwarded


def result_response(request_id, result):
    return {"jsonrpc": "2.0", "id": request_id, "result": result}


def handle(request):
    request_id = request.get("id")
    method = request.get("method")

    if method == "initialize":
        return result_response(request_id, {
            "protocolVersion": "2024-11-05",
            "capabilities": {"tools": {}},
            "serverInfo": {"name": "ulre-mcp-server", "version": "1.0.0"},
        })
    if method == "notifications/initialized":
        return None
    if method == "tools/list":
        return result_response(request_id, {"tools": TOOLS})
    if method == "tools/call":
        params = request.get("params", {})
        tool_name = params.get("name")
        tool_names = {tool["name"] for tool in TOOLS}
        if tool_name not in tool_names:
            return result_response(request_id, {
                "isError": True,
                "content": [{"type": "text", "text": "Unknown tool: " + str(tool_name)}],
            })
        arguments = params.get("arguments", {})

        try:
            if tool_name == "capture_frame":
                error, forwarded = preflight_capture_frame(arguments)
                if error:
                    raise ValueError(error)
                value = call_engine("capture_frame", forwarded)
            elif tool_name == "get_capture_group":
                if not isinstance(arguments, dict) or "request_id" not in arguments:
                    raise ValueError("get_capture_group requires request_id")
                value = call_engine(tool_name, {"request_id": arguments["request_id"]})
            elif tool_name == "analyze_capture_group":
                if not isinstance(arguments, dict) or "metadata_path" not in arguments:
                    raise ValueError("analyze_capture_group requires metadata_path")
                value = capture_manifest.analyze_capture_group(
                    arguments["metadata_path"], arguments.get("color_space_override"))
            elif tool_name == "compare_captures":
                value = capture_manifest.compare_captures(
                    arguments["metadata_path_a"], arguments["metadata_path_b"],
                    arguments.get("threshold", 0.01),
                    arguments.get("heatmap_dir", ".ulre-analysis"),
                    arguments.get("color_space_override"),
                    arguments.get("allow_unverified_context", False),
                    False,
                    arguments.get("allow_pixel_only_unverified", False))
            elif tool_name == "analyze_capture":
                value = capture_manifest.analyze_capture(
                    arguments["metadata_path"], arguments["operation"],
                    arguments.get("color_space_override"), arguments.get("reversed_z_override"),
                    arguments.get("sample_step", 16),
                    arguments.get("allow_unverified_depth_producers", False),
                    arguments.get("mask_metadata_path"),
                    arguments.get("depth_metadata_path"))
            elif tool_name == "analyze_shadow_semantics":
                value = capture_manifest.analyze_shadow_semantics(
                    arguments["metadata_path"], arguments.get("is_shadow_map_depth", False))
            elif tool_name == "analyze_luminance":
                value = analyzer.analyze_luminance(
                    arguments["path"], arguments["width"], arguments["height"],
                    arguments.get("pixel_format", "rgba8"), arguments["color_space"],
                    arguments.get("row_pitch"), arguments.get("mask_alpha", False))
            elif tool_name == "analyze_normals":
                value = analyzer.analyze_normals(
                    arguments["path"], arguments["width"], arguments["height"],
                    arguments.get("pixel_format", "rgba8"), arguments.get("row_pitch"),
                    arguments.get("mask_alpha", False))
            elif tool_name == "analyze_surface":
                value = analyzer.analyze_surface(
                    arguments["path"], arguments["width"], arguments["height"],
                    arguments.get("pixel_format", "rgba8"), arguments.get("row_pitch"),
                    arguments.get("mask_alpha", False))
            elif tool_name == "analyze_depth":
                value = analyzer.analyze_depth(
                    arguments["path"], arguments["width"], arguments["height"],
                    arguments.get("reversed_z", False), arguments.get("clear_depth"),
                    arguments.get("row_pitch"), None,
                    arguments.get("pixel_format", "r32f"))
            elif tool_name == "reconstruct_world_pos":
                value = analyzer.reconstruct_world_pos(
                    arguments["path"], arguments["width"], arguments["height"],
                    arguments["inverse_vp"], arguments.get("reversed_z", False),
                    arguments.get("sample_step", 16), arguments.get("clear_depth"),
                    arguments.get("viewport"), arguments.get("row_pitch"), None,
                    arguments.get("pixel_format", "r32f"))
            elif tool_name == "compare_frames":
                value = analyzer.compare_frames(
                    arguments["path_a"], arguments["path_b"],
                    arguments["width"], arguments["height"],
                    arguments.get("pixel_format", "rgba8"),
                    arguments.get("threshold", 0.01),
                    row_pitch_a=arguments.get("row_pitch_a"),
                    row_pitch_b=arguments.get("row_pitch_b"),
                    mask_alpha=arguments.get("mask_alpha", False),
                    peak_value=arguments.get("peak_value", 1.0))
            elif tool_name == "inspect_sync_trace":
                selectors = {key: arguments[key]
                             for key in ("world_id", "frame_serial", "capture_id",
                                         "cursor", "limit")
                             if key in arguments}
                value = call_engine("get_sync_trace", selectors)
                if isinstance(value, dict) and not value.get("valid"):
                    value = _sync_trace_bridge_result_error(value)
            elif tool_name == "audit_sync_trace":
                selectors = {key: arguments[key]
                             for key in ("world_id", "frame_serial", "capture_id")
                             if key in arguments}
                meta, entries, error = fetch_sync_trace_pages(selectors)
                value = error if error is not None else audit_sync_trace_entries(meta, entries)
            elif tool_name == "trace_entity_render_state":
                value = call_engine("trace_entity_pipeline", arguments)
            elif tool_name == "audit_cache_invariants":
                selectors = {key: arguments[key] for key in ("world_id", "frame_serial")
                             if key in arguments}
                pipe_data = call_engine("inspect_render_pipeline", selectors)
                if not isinstance(pipe_data, dict) or not pipe_data.get("valid"):
                    if isinstance(pipe_data, dict) and pipe_data.get("error") == "pipeline_snapshot_not_found":
                        value = {
                            "valid": True,
                            "status": "UNKNOWN",
                            "reason": "pipeline_snapshot_not_found",
                            "selectors": selectors,
                        }
                    else:
                        value = pipe_data
                else:
                    cache_state = pipe_data.get("cache_state", {})
                    funnel = pipe_data.get("funnel", {})
                    drops = pipe_data.get("drops", {})
                    coverage = pipe_data.get("coverage", {})
                    collect_coverage = coverage.get("collect", {}) if isinstance(coverage, dict) else {}
                    required_cache = (
                        "fast_path_engaged", "last_collect_steady",
                        "has_pending_resources", "snapshot_ready",
                        "snapshot_topology_rev", "world_topology_rev")
                    required_funnel = (
                        "passed_can_render", "collect_candidates", "collected_items",
                        "gpu_draw_count_available")
                    required_identity = ("schema_version", "world_id", "frame_serial")
                    missing = (
                        [key for key in required_identity if key not in pipe_data]
                        +
                        [f"cache_state.{key}" for key in required_cache
                         if not isinstance(cache_state, dict) or key not in cache_state]
                        + [f"funnel.{key}" for key in required_funnel
                           if not isinstance(funnel, dict) or key not in funnel]
                        + [f"coverage.collect.{key}" for key in ("available", "complete")
                           if not isinstance(collect_coverage, dict) or key not in collect_coverage])
                    if missing:
                        value = {
                            "valid": True,
                            "status": "UNKNOWN",
                            "error": "missing_cache_audit_fields",
                            "missing_fields": missing,
                        }
                    else:
                        type_errors = []
                        if type(pipe_data["schema_version"]) is not int or pipe_data["schema_version"] != 2:
                            type_errors.append("schema_version")
                        if type(pipe_data["world_id"]) is not int or pipe_data["world_id"] <= 0:
                            type_errors.append("world_id")
                        if type(pipe_data["frame_serial"]) is not int or pipe_data["frame_serial"] < 0:
                            type_errors.append("frame_serial")
                        for key in ("fast_path_engaged", "last_collect_steady",
                                    "has_pending_resources", "snapshot_ready"):
                            if type(cache_state[key]) is not bool:
                                type_errors.append(f"cache_state.{key}")
                        for key in ("snapshot_topology_rev", "world_topology_rev"):
                            if type(cache_state[key]) is not int or cache_state[key] < 0:
                                type_errors.append(f"cache_state.{key}")
                        for key in required_funnel[:-1]:
                            if type(funnel[key]) is not int or funnel[key] < 0:
                                type_errors.append(f"funnel.{key}")
                        for key in ("available", "complete"):
                            if type(collect_coverage[key]) is not bool:
                                type_errors.append(f"coverage.collect.{key}")
                        if type(funnel["gpu_draw_count_available"]) is not bool:
                            type_errors.append("funnel.gpu_draw_count_available")
                        if "vram_readback_count" in cache_state:
                            if type(cache_state["vram_readback_count"]) is not int or cache_state["vram_readback_count"] < 0:
                                type_errors.append("cache_state.vram_readback_count")
                        if "collect_cache_replay_us" in cache_state:
                            if not isinstance(cache_state["collect_cache_replay_us"], (int, float)) or cache_state["collect_cache_replay_us"] < 0:
                                type_errors.append("cache_state.collect_cache_replay_us")

                        if type_errors:
                            value = {
                                "valid": True,
                                "status": "UNKNOWN",
                                "error": "invalid_cache_audit_field_types",
                                "invalid_fields": type_errors,
                            }
                            rules = []
                        else:
                            rules = []

                            def add_rule(rule, status, reason, evidence):
                                rules.append({
                                    "rule": rule,
                                    "status": status,
                                    "reason": reason,
                                    "evidence": evidence,
                                })

                            add_rule(
                                "CollectCachePendingResourceViolation",
                                "FAIL" if cache_state["fast_path_engaged"]
                                and cache_state["has_pending_resources"] else "PASS",
                                "fast_path_with_pending_resources"
                                if cache_state["fast_path_engaged"]
                                and cache_state["has_pending_resources"] else None,
                                {"fast_path_engaged": cache_state["fast_path_engaged"],
                                 "has_pending_resources": cache_state["has_pending_resources"]})

                            if cache_state["snapshot_ready"]:
                                topology_mismatch = (
                                    cache_state["snapshot_topology_rev"]
                                    != cache_state["world_topology_rev"])
                                add_rule(
                                    "SnapshotTopologyMismatch",
                                    "FAIL" if topology_mismatch else "PASS",
                                    "snapshot_world_topology_revision_differs"
                                    if topology_mismatch else None,
                                    {"snapshot_topology_rev": cache_state["snapshot_topology_rev"],
                                     "world_topology_rev": cache_state["world_topology_rev"]})
                            else:
                                add_rule(
                                    "SnapshotTopologyMismatch", "UNKNOWN",
                                    "topology_snapshot_not_ready", {})

                            steady_violation = (
                                cache_state["has_pending_resources"]
                                and cache_state["last_collect_steady"])
                            add_rule(
                                "UnsteadyGatingViolation",
                                "FAIL" if steady_violation else "PASS",
                                "steady_collect_with_pending_resources"
                                if steady_violation else None,
                                {"last_collect_steady": cache_state["last_collect_steady"],
                                 "has_pending_resources": cache_state["has_pending_resources"]})

                            if collect_coverage["available"] and collect_coverage["complete"]:
                                invalid_funnel = (
                                    funnel["collect_candidates"] > funnel["passed_can_render"]
                                    or funnel["collected_items"] > funnel["collect_candidates"])
                                add_rule(
                                    "CollectFunnelMonotonicity",
                                    "FAIL" if invalid_funnel else "PASS",
                                    "collect_stage_counts_are_not_monotonic"
                                    if invalid_funnel else None,
                                    {key: funnel[key] for key in required_funnel[:-1]})
                            else:
                                add_rule(
                                    "CollectFunnelMonotonicity", "UNKNOWN",
                                    collect_coverage.get("reason") or "collect_stage_incomplete",
                                    {key: funnel[key] for key in required_funnel[:-1]})

                            part_history = pipe_data.get("part_history") or {}
                            cull_streams = pipe_data.get("cull_streams") or {}
                            entity_trace = pipe_data.get("entity_trace") or {}
                            trace_samples = (entity_trace.get("samples")
                                             if isinstance(entity_trace, dict) else None) or []
                            trace_zero_gen = [
                                s.get("name") or str(s.get("entity_id"))
                                for s in trace_samples
                                if isinstance(s, dict) and s.get("generation") == 0
                            ]

                            if (part_history.get("available") is True
                                    and type(part_history.get("zero_generation_entities")) is int):
                                zero_gen = part_history["zero_generation_entities"]
                                is_zero_gen_violation = zero_gen > 0 or bool(trace_zero_gen)
                                add_rule(
                                    "ActiveEntityZeroGenerationViolation",
                                    "FAIL" if is_zero_gen_violation else "PASS",
                                    "active_entities_with_zero_generation_sentinel"
                                    if is_zero_gen_violation else None,
                                    {"zero_generation_entities_count": zero_gen,
                                     "violating_samples": trace_zero_gen[:8]})
                            else:
                                add_rule(
                                    "ActiveEntityZeroGenerationViolation", "UNKNOWN",
                                    "part_history_metrics_unavailable", {})

                            hzb_mode = part_history.get("hzb_mode")
                            history_valid = part_history.get("history_valid")
                            if part_history.get("available") is not True:
                                add_rule(
                                    "TwoPhaseHistoryStarvation", "UNKNOWN",
                                    "part_history_metrics_unavailable", {})
                            elif hzb_mode != "TwoPhase":
                                add_rule(
                                    "TwoPhaseHistoryStarvation", "PASS",
                                    "hzb_mode_not_two_phase",
                                    {"hzb_mode": hzb_mode})
                            elif history_valid is not True:
                                add_rule(
                                    "TwoPhaseHistoryStarvation", "PASS",
                                    "cold_start_history_invalid",
                                    {"hzb_mode": hzb_mode,
                                     "history_valid": history_valid})
                            elif (cull_streams.get("available") is not True
                                  or type(cull_streams.get("early_draw_count")) is not int
                                  or type(cull_streams.get("late_draw_count")) is not int):
                                add_rule(
                                    "TwoPhaseHistoryStarvation", "UNKNOWN",
                                    cull_streams.get("reason")
                                    or "cull_stream_counts_unavailable", {})
                            else:
                                early_count = cull_streams["early_draw_count"]
                                late_count = cull_streams["late_draw_count"]
                                starved = (early_count == 0 and late_count > 0)
                                add_rule(
                                    "TwoPhaseHistoryStarvation",
                                    "FAIL" if starved else "PASS",
                                    "early_cull_stream_starved_under_valid_history"
                                    if starved else None,
                                    {"early_draw_count": early_count,
                                     "late_draw_count": late_count,
                                     "history_valid": True})

                            hzb_build = part_history.get("hzb_build") or {}
                            if part_history.get("available") is not True:
                                add_rule(
                                    "TwoPhaseHZBBuildIncomplete", "UNKNOWN",
                                    "part_history_metrics_unavailable", {})
                            elif hzb_mode != "TwoPhase":
                                add_rule(
                                    "TwoPhaseHZBBuildIncomplete", "PASS",
                                    "hzb_mode_not_two_phase",
                                    {"hzb_mode": hzb_mode})
                            elif hzb_build.get("available") is not True:
                                add_rule(
                                    "TwoPhaseHZBBuildIncomplete", "UNKNOWN",
                                    "hzb_build_metrics_unavailable", {})
                            else:
                                early_built = hzb_build.get("early_built") is True
                                final_built = hzb_build.get("final_built") is True
                                reduce_count = hzb_build.get("reduce_count")
                                complete = (
                                    early_built
                                    and final_built
                                    and reduce_count == 2)
                                add_rule(
                                    "TwoPhaseHZBBuildIncomplete",
                                    "PASS" if complete else "FAIL",
                                    None if complete
                                    else "two_phase_hzb_build_incomplete",
                                    {"early_built": early_built,
                                     "final_built": final_built,
                                     "reduce_count": reduce_count,
                                     "width": hzb_build.get("width"),
                                     "height": hzb_build.get("height"),
                                     "mip_count": hzb_build.get("mip_count"),
                                     "reversed_z": hzb_build.get("reversed_z"),
                                     "build_mask": hzb_build.get("build_mask")})

                            if "vram_readback_count" in cache_state:
                                readback_count = cache_state["vram_readback_count"]
                                evidence = {"vram_readback_count": readback_count}
                                if "vram_readback_collect" in cache_state:
                                    evidence["collect"] = cache_state["vram_readback_collect"]
                                if "vram_readback_batch" in cache_state:
                                    evidence["batch"] = cache_state["vram_readback_batch"]
                                if "vram_readback_other" in cache_state:
                                    evidence["other"] = cache_state["vram_readback_other"]
                                add_rule(
                                    "VramReadbackViolation",
                                    "FAIL" if readback_count > 0 else "PASS",
                                    "vram_readback_detected_during_render"
                                    if readback_count > 0 else None,
                                    evidence)
                            else:
                                add_rule(
                                    "VramReadbackViolation", "UNKNOWN",
                                    "vram_readback_data_not_available", {})

                            if "collect_cache_replay_us" in cache_state:
                                replay_us = cache_state["collect_cache_replay_us"]
                                if cache_state["fast_path_engaged"]:
                                    too_slow = replay_us > 5000
                                    add_rule(
                                        "CollectCacheReplayLatency",
                                        "FAIL" if too_slow else "PASS",
                                        "collect_cache_replay_latency_too_high"
                                        if too_slow else None,
                                        {"collect_cache_replay_us": replay_us,
                                         "fast_path_engaged": True,
                                         "threshold_us": 5000})
                                else:
                                    add_rule(
                                        "CollectCacheReplayLatency", "PASS",
                                        "fast_path_not_engaged",
                                        {"collect_cache_replay_us": replay_us,
                                         "fast_path_engaged": False})
                            else:
                                add_rule(
                                    "CollectCacheReplayLatency", "UNKNOWN",
                                    "collect_cache_replay_timing_not_available", {})

                            timings = pipe_data.get("timings", {})
                            if "pre_begin_frame_ms" in timings:
                                pre_ms = timings["pre_begin_frame_ms"]
                                too_slow = pre_ms > 30.0
                                add_rule(
                                    "PreBeginFrameLatency",
                                    "FAIL" if too_slow else "PASS",
                                    "pre_begin_frame_latency_too_high"
                                    if too_slow else None,
                                    {"pre_begin_frame_ms": pre_ms,
                                     "threshold_ms": 30.0})

                            if "batch_phase_ms" in timings:
                                batch_ms = timings["batch_phase_ms"]
                                too_slow = batch_ms > 20.0
                                add_rule(
                                    "BatchPhaseLatency",
                                    "FAIL" if too_slow else "PASS",
                                    "batch_phase_latency_too_high"
                                    if too_slow else None,
                                    {"batch_phase_ms": batch_ms,
                                     "threshold_ms": 20.0})

                            if "frame_sync_ms" in timings:
                                sync_ms = timings["frame_sync_ms"]
                                too_slow = sync_ms > 15.0
                                add_rule(
                                    "FrameSyncLatency",
                                    "FAIL" if too_slow else "PASS",
                                    "frame_sync_latency_too_high"
                                    if too_slow else None,
                                    {"frame_sync_ms": sync_ms,
                                     "threshold_ms": 15.0})

                            statuses = [rule["status"] for rule in rules]
                            overall = ("FAIL" if "FAIL" in statuses else
                                       "PASS" if statuses and all(status == "PASS" for status in statuses)
                                       else "UNKNOWN")
                            value = {
                                "valid": True,
                                "status": overall,
                                "rules": rules,
                                "summary": {
                                    "world_id": pipe_data.get("world_id"),
                                    "frame_serial": pipe_data.get("frame_serial"),
                                    "coverage": coverage,
                                    "funnel": funnel,
                                    "cache_state": cache_state,
                                    "timings": timings,
                                    "drops": drops,
                                    "cull_streams": cull_streams,
                                    "part_history": part_history,
                                },
                            }
            elif tool_name in ("dump_buffer", "dump_render_target"):
                value = {
                    "valid": False,
                    "error": "deprecated_dump_api",
                    "reason": ("Use list_capture_buffers and capture_buffer"
                               if tool_name == "dump_buffer"
                               else "Use list_capture_targets and capture_frame"),
                }
            elif tool_name == "decode_buffer_snapshot":
                value = buffer_snapshot.decode_buffer_snapshot(
                    arguments["manifest_path"], arguments["index"],
                    view=arguments.get("view", "hex"),
                    offset=arguments.get("offset", 0),
                    count=arguments.get("count"),
                    endian=arguments.get("endian", "little"))
            elif tool_name == "compare_buffer_snapshots":
                value = buffer_snapshot.compare_buffer_snapshots(
                    arguments["manifest_a"], arguments["index_a"],
                    arguments["manifest_b"], arguments["index_b"],
                    view=arguments.get("view", "uint32"),
                    offset=arguments.get("offset", 0),
                    count=arguments.get("count"),
                    endian=arguments.get("endian", "little"),
                    tolerance=arguments.get("tolerance", 0.0))
            elif tool_name == "decode_cull_diagnostic":
                value = decode_cull_diagnostic(arguments["path"])
            elif tool_name == "run_cull_acceptance":
                args = dict(arguments)
                if "decisions" in args:
                    value = call_engine("run_cull_acceptance", args)
                elif "capture_path" in args:
                    built = build_acceptance_decisions(
                        decode_cull_diagnostic(args.pop("capture_path")))
                    if not built.get("valid"):
                        value = built
                    else:
                        args["decisions"] = built["decisions"]
                        value = call_engine("run_cull_acceptance", args)
                else:
                    value = {"valid": False,
                             "error": "missing_decisions_or_capture_path"}
            elif tool_name in resource_telemetry.RESOURCE_READ_TOOLS:
                value = resource_telemetry.read_resource(tool_name, arguments, call_engine)
            elif tool_name == "compare_resource_baseline":
                if not isinstance(arguments, dict) \
                        or "expected_path" not in arguments or "actual_path" not in arguments:
                    value = {"valid": False,
                             "error": "compare_resource_baseline requires expected_path and actual_path"}
                else:
                    value = resource_telemetry.compare_resource_baseline(
                        arguments["expected_path"], arguments["actual_path"])
            elif tool_name in (
                "start_cull_diagnostic",
                "get_cull_diagnostic",
                "capture_cull_diagnostic",
                "release_cull_diagnostic",
                "compare_cull_diagnostic",
            ):
                method = tool_name
                value = call_engine(method, arguments)
            else:
                value = call_engine(tool_name, arguments)
        except (KeyError, ValueError, TypeError, OSError, OverflowError) as exc:
            value = {"valid": False, "error": str(exc)}

        return result_response(request_id, {
            "content": [{"type": "text", "text": json.dumps(value, ensure_ascii=False)}],
            "isError": value.get("valid") is False,
        })
    if method == "ping":
        return result_response(request_id, {})

    return {"jsonrpc": "2.0", "id": request_id, "error": {
        "code": -32601,
        "message": "Method not found",
    }}


def main():
    for line in sys.stdin:
        line = line.strip()
        if not line:
            continue
        try:
            request = json.loads(line)
            response = handle(request)
        except Exception as exc:
            response = {
                "jsonrpc": "2.0",
                "id": None,
                "error": {"code": -32603, "message": str(exc)},
            }
        if response is not None:
            sys.stdout.write(json.dumps(response, ensure_ascii=False) + "\n")
            sys.stdout.flush()


if __name__ == "__main__":
    main()
