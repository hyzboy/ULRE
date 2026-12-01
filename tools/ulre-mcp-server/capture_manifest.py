import json
import math
import struct
from pathlib import Path

import analyzer

MAX_MANIFEST_BYTES = 1024 * 1024
MAX_CAPTURE_BYTES = 256 * 1024 * 1024
PIXEL_SIZES = {"rgba8": 4, "bgra8": 4, "rgba32f": 16, "a2bgr10": 4,
               "a2r10g10b10": 4, "r32f": 4, "d16_unorm": 2,
               "d24_unorm_32": 4}
VK_FORMAT_LAYOUTS = {
    37: ("rgba8", "color", "unknown"),
    43: ("rgba8", "color", "srgb"),
    44: ("bgra8", "color", "unknown"),
    50: ("bgra8", "color", "srgb"),
    58: ("a2r10g10b10", "color", "unknown"),
    64: ("a2bgr10", "color", "unknown"),
    109: ("rgba32f", "color", "linear"),
    126: ("r32f", "depth", "unknown"),
    130: ("r32f", "depth", "unknown"),
    124: ("d16_unorm", "depth", "unknown"),
    125: ("d24_unorm_32", "depth", "unknown"),
    129: ("d24_unorm_32", "depth", "unknown"),
}


def _positive_int(value, name):
    if not isinstance(value, int) or isinstance(value, bool) or value <= 0:
        raise ValueError(f"{name} must be a positive integer")
    return value


def _finite_number(value):
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return False
    try:
        return math.isfinite(value)
    except OverflowError:
        return False


def _capture_id(metadata):
    return metadata.get("capture_id") or metadata["data_file"]


def load_manifest(path, allow_unknown_format=False):
    """校验 ``ulre.capture.v1`` 成员清单，返回 ``(metadata, data_path)``。

    ``allow_unknown_format`` 只为捕获组的整数身份附件放宽格式一致性检查：
    未知 ``vk_format`` 必须声明 ``channel_semantics``，且仅允许出现在 offscreen 的
    color 附件上；结构、长度与路径核对全部保留。放宽后调用方不得按颜色解码。
    """
    metadata_path = Path(path).resolve(strict=True)
    if metadata_path.stat().st_size > MAX_MANIFEST_BYTES:
        raise ValueError("Capture manifest exceeds the size limit")
    with metadata_path.open("rb") as source:
        content = source.read(MAX_MANIFEST_BYTES + 1)
    if len(content) > MAX_MANIFEST_BYTES:
        raise ValueError("Capture manifest exceeds the size limit")
    metadata = json.loads(content.decode("utf-8"))
    if not isinstance(metadata, dict) or metadata.get("schema") != "ulre.capture.v1":
        raise ValueError("Unsupported capture manifest schema")
    if metadata.get("source") not in ("swapchain", "debug_view", "offscreen"):
        raise ValueError("Unsupported capture source")
    if metadata["source"] == "debug_view" and metadata.get("debug_view_mode") not in (
            "world_normal", "shading_normal", "base_color", "surface", "emissive", "uv0", "world_position"):
        raise ValueError("Unknown debug view mode")
    for field in ("request_id", "target_id", "frame_id", "width", "height",
                  "pixel_size", "row_pitch", "byte_count"):
        _positive_int(metadata.get(field), field)
    if type(metadata.get("samples")) is not int or metadata["samples"] != 1 or \
            type(metadata.get("mip")) is not int or metadata["mip"] != 0 or \
            type(metadata.get("layer")) is not int or metadata["layer"] != 0 or \
            metadata.get("byte_order") != "little":
        raise ValueError("Unsupported capture layout")
    encoding = metadata.get("encoding")
    vk_format = metadata.get("vk_format")
    layout = VK_FORMAT_LAYOUTS.get(vk_format) if type(vk_format) is int else None
    allow_unknown = (allow_unknown_format and layout is None
                     and metadata["source"] == "offscreen"
                     and metadata.get("attachment") == "color")
    if allow_unknown:
        semantics = metadata.get("channel_semantics")
        if not isinstance(semantics, list) or not all(
                isinstance(name, str) and name for name in semantics) or not semantics:
            raise ValueError("Unknown VkFormat requires declared channel_semantics")
    elif encoding not in PIXEL_SIZES or metadata["pixel_size"] != PIXEL_SIZES[encoding]:
        raise ValueError("Unsupported or inconsistent pixel encoding")
    if metadata["source"] == "debug_view" and metadata.get("attachment") == "color":
        if metadata.get("mask") != "alpha_nonzero":
            raise ValueError("Debug view requires an alpha mask")
        mode = metadata.get("debug_view_mode")
        normal = metadata.get("normal")
        if mode in ("world_normal", "shading_normal") and (normal is not None or mode == "shading_normal"):
            expected_source = "interpolated_vertex" if mode == "world_normal" else "standard_opaque_shading"
            if not isinstance(normal, dict) or normal.get("space") != "world" or \
                    normal.get("encoding") != "unorm01_to_signed_xyz" or \
                    normal.get("source") != expected_source:
                raise ValueError("Normal metadata is missing or inconsistent")
        if metadata.get("debug_view_mode") == "world_position":
            if vk_format != 109 or encoding != "rgba32f":
                raise ValueError("World-position view requires RGBA32F")
            position = metadata.get("position")
            if not isinstance(position, dict) or position.get("space") != "world_absolute" or \
                    position.get("origin") != [0, 0, 0] or \
                    position.get("coordinate_system") != "right_handed_z_up" or \
                    position.get("representation") != "ieee754_binary32" or \
                    position.get("format") != "rgba32f" or \
                    position.get("mask") != "alpha_nonzero":
                raise ValueError("World-position metadata is missing or inconsistent")
            camera = metadata.get("camera")
            if not isinstance(camera, dict) or \
                    camera.get("position_space") != "world_absolute" or \
                    camera.get("projection_convention") != "vulkan_rh_zo" or \
                    camera.get("world_up") != "z_up" or \
                    camera.get("viewport_y") != "positive_height":
                raise ValueError("World-position capture has an unsupported coordinate contract")
            layout = ("rgba32f", "color", "linear")
        else:
            if vk_format != 37 or encoding != "rgba8":
                raise ValueError("Debug attribute views require RGBA8")
            layout = ("rgba8", "color", "linear")
    elif metadata.get("mask", "unavailable") != "unavailable":
        raise ValueError("Unsupported capture mask")
    if not allow_unknown and \
            layout != (encoding, metadata.get("attachment"), metadata.get("color_space")):
        raise ValueError("VkFormat, encoding, attachment and color space disagree")
    if metadata["row_pitch"] < metadata["width"] * metadata["pixel_size"]:
        raise ValueError("Capture row_pitch is smaller than a pixel row")
    if metadata["byte_count"] != metadata["row_pitch"] * metadata["height"] or \
            metadata["byte_count"] > MAX_CAPTURE_BYTES:
        raise ValueError("Invalid capture byte count")
    filename = metadata.get("data_file")
    if not isinstance(filename, str) or not filename or filename in (".", "..") or \
            "/" in filename or "\\" in filename or ":" in filename:
        raise ValueError("data_file must be a file name in the manifest directory")
    if "capture_id" in metadata and metadata["capture_id"] != filename:
        raise ValueError("capture_id does not match data_file")
    data_path = (metadata_path.parent / filename).resolve(strict=True)
    if data_path.parent != metadata_path.parent or not data_path.is_file():
        raise ValueError("Capture data must be in the manifest directory")
    if data_path.stat().st_size != metadata["byte_count"]:
        raise ValueError("Capture data size does not match the manifest")
    return metadata, data_path


def _paired_depth_mask(depth, depth_path, mask_path):
    mask, image_path = load_manifest(mask_path)
    # 同一「组标识」的两种来源都必须一致：
    #   1) 组事务：color/depth 成员共享 capture_group_id（组清单里的同一个 id）；
    #   2) 旧的 color_depth 双附件：没有组清单，关联标识由颜色文件名派生，
    #      因此深度的 capture_group_id 等于颜色清单的 capture_id。
    # 只接受这两种口径之一，避免把别处的颜色清单当掩码。
    group_id = depth.get("capture_group_id")
    same_group = bool(group_id) and group_id == mask.get("capture_group_id")
    legacy_pair = bool(group_id) and group_id == mask.get("capture_id") and \
        mask.get("capture_id") == mask.get("capture_group_id")
    if depth.get("source") != "debug_view" or mask.get("source") != "debug_view" or \
            mask.get("attachment") != "color" or mask.get("mask") != "alpha_nonzero" or \
            image_path.parent != depth_path.parent or not (same_group or legacy_pair):
        raise ValueError("Mask is not the color attachment of the same capture group")
    for field in ("request_id", "target_id", "frame_id", "width", "height",
                  "viewport", "debug_view_mode", "camera_status", "camera"):
        if depth.get(field) != mask.get(field):
            raise ValueError(f"Depth and mask {field} differ")
    if depth["width"] * depth["height"] > analyzer.MAX_ANALYSIS_PIXELS:
        raise ValueError("Capture exceeds the analysis pixel limit")
    data = analyzer._read_raw(image_path)
    if len(data) != mask["byte_count"]:
        raise ValueError("Mask size changed after validation")
    if mask["encoding"] == "rgba32f":
        result = bytearray(mask["width"] * mask["height"])
        for y in range(mask["height"]):
            for x in range(mask["width"]):
                alpha = struct.unpack_from("<f", data, y * mask["row_pitch"] + x * 16 + 12)[0]
                if alpha not in (0.0, 1.0):
                    raise ValueError("Debug view mask contains non-binary alpha")
                result[y * mask["width"] + x] = int(alpha == 1.0)
    else:
        result = bytearray(data[y * mask["row_pitch"] + x * 4 + 3]
                           for y in range(mask["height"]) for x in range(mask["width"]))
    if mask["encoding"] != "rgba32f" and any(value not in (0, 255) for value in result):
        raise ValueError("Debug view mask contains non-binary alpha")
    return [bool(value) for value in result]


def analyze_capture(path, operation, color_space_override=None, reversed_z_override=None,
                    sample_step=16, allow_unverified_depth_producers=False,
                    mask_metadata_path=None, depth_metadata_path=None):
    metadata, data_path = load_manifest(path)
    width, height = metadata["width"], metadata["height"]
    encoding = metadata["encoding"]
    mask_alpha = metadata.get("mask") == "alpha_nonzero"
    if mask_metadata_path is not None and operation not in ("depth", "world_position"):
        raise ValueError("A separate mask is supported only for depth analysis")
    if operation == "luminance":
        if metadata.get("attachment") != "color":
            raise ValueError("Luminance requires a color capture")
        if metadata.get("debug_view_mode") == "world_position":
            raise ValueError("World-position data is not a color image")
        color_space = metadata.get("color_space")
        if color_space_override is not None:
            if color_space_override not in ("linear", "srgb"):
                raise ValueError("Invalid color space override")
            if color_space != "unknown" and color_space != color_space_override:
                raise ValueError("Color space override conflicts with capture metadata")
            color_space = color_space_override
        if color_space not in ("linear", "srgb"):
            raise ValueError("Capture color space is unknown; supply color_space_override")
        result = analyzer.analyze_luminance(str(data_path), width, height, encoding, color_space,
                                            metadata["row_pitch"], mask_alpha)
        result["color_space_source"] = ("override" if metadata["color_space"] == "unknown"
                                        else "capture_metadata")
    elif operation in ("normals", "surface"):
        expected_modes = ("world_normal", "shading_normal") if operation == "normals" else ("surface",)
        if metadata.get("source") != "debug_view" or metadata.get("attachment") != "color" \
                or metadata.get("debug_view_mode") not in expected_modes or not mask_alpha:
            raise ValueError(f"{operation} requires a matching masked debug view")
        function = analyzer.analyze_normals if operation == "normals" else analyzer.analyze_surface
        result = function(str(data_path), width, height, encoding, metadata["row_pitch"], True)
    elif operation in ("depth", "world_position"):
        if metadata.get("attachment") != "depth" or encoding not in ("r32f", "d16_unorm", "d24_unorm_32") or \
                metadata.get("copy_aspect") != "depth":
            raise ValueError("Depth analysis requires a supported depth-aspect capture")
        clear_depth = metadata.get("clear_depth")
        if isinstance(clear_depth, bool) or not isinstance(clear_depth, (int, float)) or \
                not math.isfinite(clear_depth) or not 0 <= clear_depth <= 1:
            raise ValueError("Capture clear_depth is missing or invalid")
        camera = metadata.get("camera") if metadata.get("camera_status") == "recorded" else None
        camera_reversed = camera.get("reversed_z") if isinstance(camera, dict) else None
        if reversed_z_override is not None and not isinstance(reversed_z_override, bool):
            raise ValueError("reversed_z_override must be boolean")
        if isinstance(camera_reversed, bool):
            if reversed_z_override is not None and reversed_z_override != camera_reversed:
                raise ValueError("Reversed-Z override conflicts with capture metadata")
            reversed_z = camera_reversed
        elif reversed_z_override is not None:
            reversed_z = reversed_z_override
        else:
            raise ValueError("Capture has no camera depth convention; supply reversed_z_override")
        valid_mask = (_paired_depth_mask(metadata, data_path, mask_metadata_path)
                      if mask_metadata_path is not None else None)
        if operation == "depth":
            result = analyzer.analyze_depth(str(data_path), width, height, reversed_z, clear_depth,
                                            metadata["row_pitch"], valid_mask, encoding)
        else:
            if not isinstance(camera, dict) or camera.get("matrix_layout") != "column_major" or \
                    camera.get("position_space") != "world_absolute":
                raise ValueError("A same-frame absolute-world camera matrix is required")
            if valid_mask is None and allow_unverified_depth_producers is not True:
                raise ValueError("Depth producers are not fully verified; explicit opt-in is required")
            inverse_vp = camera.get("inverse_vp")
            if not isinstance(inverse_vp, list):
                raise ValueError("Capture inverse VP is missing")
            viewport = metadata.get("viewport")
            if not isinstance(viewport, dict):
                raise ValueError("Capture viewport is missing")
            result = analyzer.reconstruct_world_pos(
                str(data_path), width, height, inverse_vp, reversed_z, sample_step,
                clear_depth, viewport, metadata["row_pitch"], valid_mask, encoding)
            if valid_mask is not None:
                result["mask_sample_count"] = sum(valid_mask)
            result["position_space"] = "world_absolute"
            result["sampling_step"] = sample_step
            result["limitations"] = ["debug view covers supported primitive scene batches only"] \
                if valid_mask is not None else ["camera snapshot covers primitive collection only",
                                                "clear-depth filtering cannot distinguish geometry at clear depth"]
        result["depth_convention_source"] = ("capture_metadata" if isinstance(camera_reversed, bool)
                                              else "override")
    elif operation == "world_position_rt":
        if metadata.get("source") != "debug_view" or metadata.get("attachment") != "color" or \
                metadata.get("debug_view_mode") != "world_position" or \
                metadata.get("encoding") != "rgba32f" or metadata.get("mask") != "alpha_nonzero":
            raise ValueError("world_position_rt requires a masked RGBA32F world-position view")
        result = analyzer.analyze_position_rt(
            str(data_path), width, height, metadata["row_pitch"])
        result["position_format"] = metadata["vk_format"]
    elif operation == "position_crosscheck":
        if metadata.get("source") != "debug_view" or metadata.get("attachment") != "color" or \
                metadata.get("debug_view_mode") != "world_position" or \
                metadata.get("encoding") != "rgba32f":
            raise ValueError("position_crosscheck requires a world-position RT manifest")
        if not isinstance(depth_metadata_path, str) or not depth_metadata_path:
            raise ValueError("depth_metadata_path is required for position_crosscheck")
        depth, depth_data_path = load_manifest(depth_metadata_path)
        if depth.get("attachment") != "depth" or depth.get("encoding") != "r32f" or \
                depth.get("copy_aspect") != "depth" or \
                depth.get("source") != "debug_view" or \
                depth.get("debug_view_mode") != "world_position":
            raise ValueError("Depth manifest is not from the matching world-position pass")
        valid_mask = _paired_depth_mask(depth, depth_data_path, str(path))
        camera = depth.get("camera")
        if not isinstance(camera, dict) or camera.get("position_space") != "world_absolute" or \
                camera.get("matrix_layout") != "column_major":
            raise ValueError("A same-frame absolute-world camera matrix is required")
        result = analyzer.cross_validate_position_rt(
            str(data_path), str(depth_data_path), width, height,
            camera.get("inverse_vp"), camera.get("reversed_z"),
            sample_step, depth.get("clear_depth"), depth.get("viewport"),
            depth["row_pitch"], metadata["row_pitch"], camera.get("camera_world_pos"),
            depth.get("encoding", "r32f"))
        result["mask_sample_count"] = sum(valid_mask)
        result["mask_source"] = "same_frame_position_alpha"
        result["camera_distance_bands"] = "equal-count quantiles of sampled camera distances"
        if not any(valid_mask):
            raise ValueError("Position RT mask contains no valid pixels")
    else:
        raise ValueError("Unsupported capture analysis operation")
    result["capture"] = {key: metadata[key] for key in ("request_id", "target_id", "frame_id")}
    result["capture"]["capture_id"] = _capture_id(metadata)
    result["capture"]["capture_id_source"] = (
        "manifest" if metadata.get("capture_id") else "data_file_fallback")
    result["pixel_scope"] = ("sampled_same_frame_position_mask"
                             if operation == "position_crosscheck"
                             else "valid_position_mask" if operation == "world_position_rt"
                             else "sampled_valid_geometry_mask" if operation == "world_position"
                             and mask_metadata_path is not None
                             else "sampled_non_clear_depth" if operation == "world_position"
                             else "valid_geometry_mask" if operation == "depth"
                             and mask_metadata_path is not None
                             else "valid_geometry_mask" if mask_alpha
                             else "full_frame_including_clear")
    result["analysis"] = {
        "schema_version": "ulre.analysis.v1",
        "algorithm": "ulre_capture_analysis_v1",
        "operation": operation,
        "parameters": {
            "color_space_override": color_space_override,
            "reversed_z_override": reversed_z_override,
            "sample_step": sample_step if operation in ("world_position", "position_crosscheck") else None,
            "mask_metadata_path_supplied": mask_metadata_path is not None,
            "depth_metadata_path_supplied": depth_metadata_path is not None,
            "allow_unverified_depth_producers": allow_unverified_depth_producers,
        },
        "input_capture_ids": [_capture_id(metadata)],
        "sample_count": result.get("sample_count", result.get("point_count")),
        "mask_sample_count": result.get("mask_sample_count", result.get("input_sample_count")),
        "units": {
            "luminance": "linear_luminance",
            "depth": "normalized_depth_0_to_1",
            "world_position": "world_units",
            "world_position_rt": "world_units",
            "position_crosscheck": "world_units",
            "normals": "normal_components_and_length_ratio",
            "surface": "normalized_material_attributes",
        }[operation],
        "limits": {
            "max_manifest_bytes": MAX_MANIFEST_BYTES,
            "max_capture_bytes": MAX_CAPTURE_BYTES,
            "max_analysis_bytes": analyzer.MAX_ANALYSIS_BYTES,
            "max_analysis_pixels": analyzer.MAX_ANALYSIS_PIXELS,
            "max_position_crosscheck_samples": 262144,
        },
    }
    return result


def analyze_shadow_semantics(path, is_shadow_map_depth=False):
    if not isinstance(is_shadow_map_depth, bool):
        raise ValueError("is_shadow_map_depth must be boolean")
    metadata, data_path = load_manifest(path)
    if is_shadow_map_depth and metadata.get("attachment") != "depth":
        raise ValueError("A shadow-map depth analysis requires a depth attachment")
    shadow = metadata.get("shadow")
    result = {
        "valid": True,
        "shadow_depth_caster_coverage": {
            "status": "unavailable",
            "reason": "capture_not_declared_as_shadow_map",
            "meaning": "non-clear shadow-map texels indicate caster projection coverage only",
        },
        "screen_shadow_ratio": {
            "status": "unavailable",
            "reason": "same_frame_receiver_shadow_factor_not_captured",
        },
        "assumptions": {
            "cascade_index": shadow.get("cascade_index") if isinstance(shadow, dict) else None,
            "cascade_count": shadow.get("cascade_count") if isinstance(shadow, dict) else None,
            "pcf": shadow.get("pcf") if isinstance(shadow, dict) else None,
            "bias": shadow.get("bias") if isinstance(shadow, dict) else None,
            "receiver_mask": shadow.get("receiver_mask") if isinstance(shadow, dict) else None,
        },
    }
    if is_shadow_map_depth:
        clear_depth = metadata.get("clear_depth")
        camera = metadata.get("camera")
        reversed_z = camera.get("reversed_z") if isinstance(camera, dict) else None
        if clear_depth is None or not isinstance(reversed_z, bool) or \
                metadata.get("encoding") != "r32f":
            raise ValueError("Shadow-map depth requires R32F, clear depth, and a recorded depth convention")
        coverage = analyzer.analyze_depth(
            str(data_path), metadata["width"], metadata["height"], reversed_z,
            clear_depth, metadata["row_pitch"], None, metadata["encoding"])
        result["shadow_depth_caster_coverage"] = {
            "status": "available",
            "meaning": "non-clear shadow-map texels indicate caster projection coverage only",
            "non_clear_ratio": coverage["effective_depth_ratio"],
            "valid_depth_count": coverage["valid_depth_count"],
            "clear_depth_count": coverage["clear_depth_count"],
        }
    result["capture"] = {key: metadata[key] for key in ("request_id", "target_id", "frame_id")}
    result["capture"]["capture_id"] = _capture_id(metadata)
    result["capture"]["capture_id_source"] = (
        "manifest" if metadata.get("capture_id") else "data_file_fallback")
    result["analysis"] = {
        "schema_version": "ulre.analysis.v1",
        "algorithm": "ulre_shadow_semantics_v1",
        "parameters": {"is_shadow_map_depth": is_shadow_map_depth},
        "input_capture_ids": [_capture_id(metadata)],
        "ratio_units": "fraction_of_selected_capture_pixels",
        "mask_sample_count": result["shadow_depth_caster_coverage"].get("valid_depth_count"),
        "limits": {
            "max_manifest_bytes": MAX_MANIFEST_BYTES,
            "max_capture_bytes": MAX_CAPTURE_BYTES,
            "max_analysis_pixels": analyzer.MAX_ANALYSIS_PIXELS,
        },
    }
    return result


def compare_captures(path_a, path_b, threshold=0.01, heatmap_dir=".ulre-analysis",
                     color_space_override=None, allow_unverified_context=False,
                     allow_world_position=False, allow_pixel_only_unverified=False):
    a, data_a = load_manifest(path_a)
    b, data_b = load_manifest(path_b)
    if a["attachment"] != "color" or b["attachment"] != "color":
        raise ValueError("Capture comparison currently supports color attachments only")
    position = a.get("debug_view_mode") == "world_position" or \
        b.get("debug_view_mode") == "world_position"
    if position and not allow_world_position:
        raise ValueError("World-position captures require position analysis, not color comparison")
    if position and (a.get("debug_view_mode") != "world_position" or
                     b.get("debug_view_mode") != "world_position" or
                     a.get("position") != b.get("position")):
        raise ValueError("World-position capture coordinates differ")
    for field in ("width", "height", "encoding", "vk_format", "color_space", "source"):
        if a.get(field) != b.get(field):
            raise ValueError(f"Capture {field} differs")
    if a.get("mask", "unavailable") != b.get("mask", "unavailable") or \
            (a["source"] == "debug_view" and a.get("debug_view_mode") != b.get("debug_view_mode")):
        raise ValueError("Capture debug mode or mask differs")
    pixel_only = (
        allow_pixel_only_unverified is True
        and a.get("source") == "offscreen"
        and b.get("source") == "offscreen"
        and a.get("viewport") is None
        and b.get("viewport") is None
        and a.get("camera_status") == "unavailable"
        and b.get("camera_status") == "unavailable")
    if pixel_only:
        if allow_unverified_context is not True:
            raise ValueError("Pixel-only offscreen comparison requires explicit unverified-context opt-in")
    else:
        viewport = a.get("viewport")
        if not isinstance(viewport, dict) or any(
                not _finite_number(viewport.get(key))
                for key in ("x", "y", "width", "height", "min_depth", "max_depth")):
            raise ValueError("Capture viewport is missing or invalid")
        if viewport["x"] < 0 or viewport["y"] < 0 or viewport["width"] <= 0 or \
                viewport["height"] <= 0 or viewport["x"] + viewport["width"] > a["width"] or \
                viewport["y"] + viewport["height"] > a["height"] or \
                not 0 <= viewport["min_depth"] < viewport["max_depth"] <= 1:
            raise ValueError("Capture viewport is outside the image")
    color_space = a["color_space"]
    if color_space_override is not None:
        if color_space_override not in ("linear", "srgb"):
            raise ValueError("Invalid color space override")
        if color_space != "unknown" and color_space != color_space_override:
            raise ValueError("Color space override conflicts with capture metadata")
        color_space = color_space_override
    if color_space not in ("linear", "srgb"):
        raise ValueError("Capture color space is unknown; supply color_space_override")
    if not pixel_only:
        if a.get("camera_status") != "recorded" or b.get("camera_status") != "recorded":
            raise ValueError("Comparison requires recorded cameras")
        camera_a, camera_b = a.get("camera"), b.get("camera")
        if not isinstance(camera_a, dict) or not isinstance(camera_b, dict) or \
                camera_a.get("matrix_layout") != "column_major" or \
                camera_b.get("matrix_layout") != "column_major" or \
                not isinstance(camera_a.get("vp"), list) or len(camera_a["vp"]) != 16 or \
                not all(_finite_number(value) for value in camera_a["vp"]) or \
                camera_a["vp"] != camera_b.get("vp"):
            raise ValueError("Capture cameras differ or are invalid")
        for field in ("reversed_z", "projection_convention", "world_up", "position_space",
                      "viewport_y"):
            if camera_a.get(field) != camera_b.get(field):
                raise ValueError(f"Capture camera {field} differs")
    if allow_unverified_context is not True:
        raise ValueError("Scene and device context are not recorded; explicit opt-in is required")
    result = analyzer.compare_frames(str(data_a), str(data_b), a["width"], a["height"],
                                     a["encoding"], threshold, heatmap_dir,
                                     a["row_pitch"], b["row_pitch"],
                                     a.get("mask") == "alpha_nonzero")
    result["captures"] = [{key: entry[key] for key in ("request_id", "target_id", "frame_id")}
                          for entry in (a, b)]
    for provenance, metadata in zip(result["captures"], (a, b)):
        provenance["capture_id"] = _capture_id(metadata)
        provenance["capture_id_source"] = (
            "manifest" if metadata.get("capture_id") else "data_file_fallback")
    result["color_space"] = color_space
    result["color_space_source"] = ("override" if a["color_space"] == "unknown"
                                    else "capture_metadata")
    result["comparison_space"] = "world_position" if position else "encoded_channels"
    result["pixel_scope"] = ("intersection_of_valid_geometry_masks"
                             if a.get("mask") == "alpha_nonzero"
                             else "full_frame_including_clear")
    result["algorithm"] = "ulre_position_diff_v1" if position else "ulre_frame_diff_v2"
    result["analysis_schema_version"] = "ulre.analysis.v1"
    result["input_capture_ids"] = [_capture_id(entry) for entry in (a, b)]
    result["algorithm_parameters"] = {
        "threshold": threshold,
        "threshold_units": "world units" if position else "normalized encoded channel values",
        "changed_pixel_rule": ("strictly greater than threshold on any XYZ component" if position
                               else "strictly greater than threshold on any RGB channel"),
        "mask_policy": "valid-mask intersection for image metrics; symmetric difference reported separately",
        "ssim_window_size": 8,
        "ssim_window_shape": "non-overlapping square; partial edge windows allowed",
        "ssim_channels": "per-channel SSIM averaged equally",
        "connected_region_connectivity": 4,
        "connected_region_limit": 64,
        "connected_region_pixel_limit": analyzer.MAX_COMPONENT_ANALYSIS_PIXELS,
    }
    if pixel_only:
        result["context"] = {
            "status": "opted_in_pixel_only_unverified",
            "comparison_kind": "pixel_only",
            "scene_identity": "unavailable",
            "device_identity": "unavailable",
            "camera_identity": "unavailable",
            "viewport_identity": "unavailable",
            "opt_in": True,
        }
        result["limitations"] = [
            "offscreen captures are compared as pixels only",
            "scene, device, camera and viewport identity are unverified",
            "this is not a baseline or cross-device acceptability verdict",
        ]
    else:
        result["context"] = {
            "status": "opted_in_unverified",
            "scene_identity": "unavailable",
            "device_identity": "unavailable",
            "opt_in": True,
        }
        result["limitations"] = [
            "scene and device context are unverified",
            "SSIM is computed in encoded channel space and is not a perceptual color metric",
            "connected components include only threshold-exceeding pixels in the mask intersection",
        ]
    if position:
        result["psnr"] = None
        result["psnr_infinite"] = None
        result["ssim"] = None
        for channel, axis in zip(result["channel_metrics"], ("x", "y", "z")):
            channel["channel"] = axis
            channel.pop("psnr")
            channel.pop("psnr_infinite")
        result["heatmap"]["difference_values"] = (
            "1..254 proportional to maximum world-coordinate error, capped at one world unit")
        result["limitations"][1] = "SSIM and PSNR are not defined for world positions"
        result["algorithm_parameters"]["ssim_window_size"] = None
        result["algorithm_parameters"]["ssim_window_shape"] = None
        result["algorithm_parameters"]["ssim_channels"] = None
    if a.get("mask") != "alpha_nonzero":
        result["limitations"].append("valid geometry mask is unavailable")
    return result


# --- 多附件捕获组（ulre.capture_group.v1）-----------------------------
# 组清单是同帧多附件捕获的唯一发布点：成员先落盘、身份冻结后才写组清单。
# 本段只做结构与身份核对（不读像素），未知格式一律记为不可判定，绝不猜测含义。

GROUP_SCHEMA = "ulre.capture_group.v1"
GROUP_ANALYSIS_SCHEMA = "ulre.capture_group_analysis.v1"
GROUP_MEMBER_LIMIT = 9
COLOR_ATTACHMENT_LIMIT = 8


class UnsupportedGroupSchema(ValueError):
    """组清单 schema 版本超出分析器认识范围：判定应为 UNKNOWN，而非 FAIL。"""


def _safe_file_name(name):
    return (isinstance(name, str) and name and name not in (".", "..")
            and not any(char in name for char in "/\\:"))


def load_group_manifest(path):
    """校验组清单及其成员，返回 ``(group, records)``。

    ``records`` 每项为 ``{"member": 组内成员对象, "metadata": 成员清单, "data_path": Path}``。
    结构矛盾抛 ``ValueError``；不认识的 schema 版本抛 ``UnsupportedGroupSchema``。
    """
    manifest_path = Path(path).resolve(strict=True)
    if manifest_path.stat().st_size > MAX_MANIFEST_BYTES:
        raise ValueError("Capture group manifest exceeds the size limit")
    with manifest_path.open("rb") as source:
        content = source.read(MAX_MANIFEST_BYTES + 1)
    if len(content) > MAX_MANIFEST_BYTES:
        raise ValueError("Capture group manifest exceeds the size limit")
    group = json.loads(content.decode("utf-8"))
    if not isinstance(group, dict):
        raise ValueError("Capture group manifest is not an object")
    if group.get("schema") != GROUP_SCHEMA:
        raise UnsupportedGroupSchema(
            f"Unsupported capture group manifest schema: {group.get('schema')!r}")
    if group.get("source") not in ("swapchain", "offscreen", "debug_view"):
        raise ValueError("Unsupported capture group source")
    if group.get("same_frame") is not True:
        raise ValueError("Capture group is not marked same_frame")
    for field in ("request_id", "target_id", "target_generation", "frame_id", "member_count"):
        _positive_int(group.get(field), field)
    for field in ("source_world_id", "source_frame_serial", "submission_serial"):
        if field in group and (type(group[field]) is not int or group[field] < 0):
            raise ValueError(f"{field} must be a non-negative integer")
    group_id = group.get("capture_group_id")
    if not _safe_file_name(group_id):
        raise ValueError("Invalid capture_group_id")
    if group.get("device") is not None and not isinstance(group.get("device"), dict):
        raise ValueError("Capture group device must be an object or null")
    members = group.get("members")
    if not isinstance(members, list) or not members:
        raise ValueError("Capture group has no members")
    if len(members) > GROUP_MEMBER_LIMIT or group["member_count"] != len(members):
        raise ValueError("Capture group member_count does not match its members")

    records = []
    seen = set()
    for position, member in enumerate(members):
        if not isinstance(member, dict):
            raise ValueError(f"Capture group member {position} is not an object")
        attachment = member.get("attachment")
        slot = member.get("index")
        if attachment not in ("color", "depth"):
            raise ValueError(f"Capture group member {position} has an unknown attachment")
        if type(slot) is not int or slot < 0:
            raise ValueError(f"Capture group member {position} has an invalid index")
        if attachment == "color" and slot >= COLOR_ATTACHMENT_LIMIT:
            raise ValueError(f"Capture group color member {position} index is out of range")
        if attachment == "depth" and slot != 0:
            raise ValueError("Capture group depth member index must be 0")
        key = (attachment, slot)
        if key in seen:
            raise ValueError("Capture group contains a duplicate attachment member")
        seen.add(key)
        if member.get("published") is not True:
            raise ValueError(
                f"Capture group member {attachment}{slot} was not published"
                + (f": {member.get('error')}" if member.get("error") else ""))
        if not _safe_file_name(member.get("data_file")) or not _safe_file_name(member.get("metadata_file")):
            raise ValueError(f"Capture group member {position} names must be plain file names")
        if member.get("copy_aspect") not in (None, "depth"):
            raise ValueError(f"Capture group member {position} has an unexpected copy_aspect")
        for field in ("vk_format", "width", "height", "pixel_size", "row_pitch", "byte_count"):
            _positive_int(member.get(field), f"member {position} {field}")
        # 成员清单本身按 ulre.capture.v1 完整校验（含数据文件长度）；未知格式只放宽
        # 格式一致性检查，并在下面记为不可判定，绝不按颜色解码。
        metadata, data_path = load_manifest(manifest_path.parent / member["metadata_file"], True)
        records.append({"member": member, "metadata": metadata, "data_path": data_path,
                        "position": position})

    # 组内身份必须互斥于「同帧」这一事实：任何分歧都说明发布点与成员不同源
    for record in records:
        member, metadata = record["member"], record["metadata"]
        position = record["position"]
        for field in ("request_id", "target_id", "frame_id", "source", "attachment",
                      "width", "height", "vk_format", "pixel_size", "row_pitch", "byte_count"):
            if field in member and metadata.get(field) != member[field]:
                raise ValueError(f"Capture group member {position} {field} disagrees with its manifest")
        if metadata.get("capture_group_id") != group_id:
            raise ValueError(f"Capture group member {position} belongs to another capture group")
        if metadata.get("data_file") != member["data_file"]:
            raise ValueError(f"Capture group member {position} data_file disagrees with its manifest")
        if metadata.get("attachment_index", 0) != member["index"]:
            raise ValueError(f"Capture group member {position} attachment_index disagrees with its manifest")
        if record["data_path"].name != member["data_file"]:
            raise ValueError(f"Capture group member {position} data file is not in the group directory")
    if len({record["metadata"]["capture_id"] for record in records}) != len(records):
        raise ValueError("Capture group members share a capture_id")
    return group, records


def _group_verdict(checks):
    if any(check["status"] == "fail" for check in checks):
        return "fail"
    if any(check["status"] == "unknown" for check in checks):
        return "unknown"
    return "pass"


def _add_group_check(checks, name, status, detail=""):
    checks.append({"name": name, "status": status, "detail": detail})
    return checks


def analyze_capture_group(metadata_path, color_space_override=None):
    """核对同帧多附件捕获组，返回 PASS / FAIL / UNKNOWN 判定（绝不伪造成功）。

    核对项：清单 schema 与结构、唯一发布点身份（group/target_generation/
    source_world_id+source_frame_serial+submission_serial/frame_id）、成员完整性与
    文件长度、附件互不重复、尺寸一致、每个附件的可解释性（float/unorm/整数身份
    或深度按真实格式分类，整数身份附件不按颜色解码）。
    """
    checks = []
    try:
        group, records = load_group_manifest(metadata_path)
    except UnsupportedGroupSchema as exc:
        return {
            "schema_version": GROUP_ANALYSIS_SCHEMA,
            "verdict": "UNKNOWN",
            "error": str(exc),
            "checks": [{"name": "group_schema", "status": "unknown", "detail": str(exc)}],
            "members": [],
            "pixel_data_decoded": False,
        }
    except (ValueError, OSError) as exc:
        return {
            "schema_version": GROUP_ANALYSIS_SCHEMA,
            "verdict": "FAIL",
            "error": str(exc),
            "checks": [{"name": "group_structure", "status": "fail", "detail": str(exc)}],
            "members": [],
            "pixel_data_decoded": False,
        }

    _add_group_check(checks, "group_schema", "pass", GROUP_SCHEMA)
    _add_group_check(checks, "member_count", "pass", f"{group['member_count']} member(s)")
    _add_group_check(checks, "same_frame", "pass", "group declares same_frame")

    identity = {
        "capture_group_id": group["capture_group_id"],
        "request_id": group["request_id"],
        "target_id": group["target_id"],
        "target_generation": group["target_generation"],
        "frame_id": group["frame_id"],
        "source_world_id": group.get("source_world_id"),
        "source_frame_serial": group.get("source_frame_serial"),
        "submission_serial": group.get("submission_serial"),
        "source": group["source"],
    }
    frozen = ("source_world_id", "source_frame_serial", "submission_serial", "target_generation")
    missing = [field for field in frozen if identity.get(field) is None]
    _add_group_check(
        checks, "frame_identity",
        "pass" if not missing else "fail",
        "world/frame/submission/generation 均已冻结" if not missing
        else "missing: " + ", ".join(missing))

    sizes = {(record["metadata"]["width"], record["metadata"]["height"]) for record in records}
    _add_group_check(
        checks, "attachment_extent",
        "pass" if len(sizes) == 1 else "fail",
        f"{sorted(sizes)[0][0]}x{sorted(sizes)[0][1]}" if len(sizes) == 1
        else "attachments disagree on width/height: " + str(sorted(sizes)))

    members = []
    for record in records:
        member, metadata = record["member"], record["metadata"]
        label = ("depth" if member["attachment"] == "depth" else f"color{member['index']}")
        layout = VK_FORMAT_LAYOUTS.get(metadata["vk_format"])
        entry = {
            "attachment": member["attachment"],
            "index": member["index"],
            "label": label,
            "capture_id": metadata["capture_id"],
            "data_file": member["data_file"],
            "metadata_file": member["metadata_file"],
            "vk_format": metadata["vk_format"],
            "encoding": metadata["encoding"],
            "width": metadata["width"],
            "height": metadata["height"],
            "row_pitch": metadata["row_pitch"],
            "byte_count": metadata["byte_count"],
            "pixel_data_decoded": False,
        }
        if layout is None:
            # 未知 vk_format：成员清单必须声明通道语义，但其数值含义未被验证，
            # 因此一律记为不可判定，且绝不按颜色解码。
            semantics = metadata.get("channel_semantics")
            entry["interpretation"] = "integer_identity" if semantics else "unknown_format"
            if semantics:
                entry["channel_semantics"] = semantics
            entry["color_space"] = "not_applicable" if semantics else metadata.get("color_space", "unknown")
            entry["decoded_as_color"] = False
            _add_group_check(
                checks, f"interpret_{label}", "unknown",
                ("整数身份附件（channel_semantics 已声明），未按颜色解码；数值语义未验证"
                 if semantics else
                 f"vk_format {metadata['vk_format']} 不在已验证解释表内"))
        else:
            encoding, kind, color_space = layout
            entry["interpretation"] = kind
            if kind == "depth":
                entry["depth_domain"] = ("reverse_z_unknown"
                                         if metadata.get("clear_depth") is None else "recorded")
                entry["color_space"] = "not_applicable"
                _add_group_check(checks, f"interpret_{label}", "pass", f"depth as {encoding}")
            else:
                resolved = color_space
                if resolved == "unknown":
                    if color_space_override not in ("linear", "srgb"):
                        _add_group_check(
                            checks, f"interpret_{label}", "unknown",
                            "color space unknown; 需显式 color_space_override")
                    else:
                        resolved = color_space_override
                        _add_group_check(checks, f"interpret_{label}", "pass",
                                         f"color as {encoding} ({resolved}, override)")
                else:
                    if color_space_override in ("linear", "srgb") and color_space_override != resolved:
                        raise ValueError("color_space_override conflicts with member metadata")
                    _add_group_check(checks, f"interpret_{label}", "pass",
                                     f"color as {encoding} ({resolved})")
                entry["color_space"] = resolved
        entry["file_length_matches"] = True
        members.append(entry)

    attachments = sorted({record["member"]["attachment"] for record in records})
    _add_group_check(checks, "attachment_diversity", "pass", ", ".join(attachments))
    if len(records) < 2:
        _add_group_check(checks, "multi_attachment", "unknown",
                         "单个附件无法证明 MRT 同帧采集")
    else:
        _add_group_check(checks, "multi_attachment", "pass", f"{len(records)} 个同帧附件")

    verdict = _group_verdict(checks)
    return {
        "schema_version": GROUP_ANALYSIS_SCHEMA,
        "verdict": verdict.upper(),
        "verdict_detail": ("组结构与身份一致" if verdict == "pass" else
                           "组清单与成员矛盾（FAIL）" if verdict == "fail" else
                           "证据不足以判定（UNKNOWN）"),
        "group": identity,
        "member_count": group["member_count"],
        "members": members,
        "checks": checks,
        "pixel_data_decoded": False,
        "limitations": [
            "本分析只核对组清单/成员清单与文件长度，不解码像素",
            "PASS 仅表示结构与身份一致；GPU 同帧执行证据需由捕获端提交序列提供",
        ],
    }


def _add_group_check(checks, name, status, detail=""):
    checks.append({"name": name, "status": status, "detail": detail})
    return checks