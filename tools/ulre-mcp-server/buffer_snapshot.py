"""Pass 边界缓冲快照（ulre.buffer_snapshot_group.v1）原始字节的离线有界解析与比较。

不依赖运行中的引擎：只读取已发布的 manifest 与成员二进制文件。提供 hex/uint32/
float32/mat4 四种通用原始视图（不做语义 schema 推断——无数据 schema 时只呈现 raw），
以及同 schema/同来源/同布局版本/同范围/同字节序的差异比较。所有读取与输出均有上限，
超限或校验失败显式报错，绝不静默截断或伪造相等。
"""

import json
import os
import struct

SCHEMA = "ulre.buffer_snapshot_group.v1"

# 单次解析/比较的字节上限（256 KiB ⇒ 最多 65536 个 uint32/float32 元素）。
# 成员文件可达 4 MiB（每块上限），更大范围须由调用方用 offset/count 分页读取。
MAX_DECODE_BYTES = 256 * 1024
# 比较结果中最多列出的差异元素数（diff_count 仍为真实总数）。
MAX_DIFFS = 256

VIEWS = ("hex", "uint32", "float32", "mat4")
# 各视图的元素字节宽度与对齐要求。
_VIEW_WIDTH = {"hex": 1, "uint32": 4, "float32": 4, "mat4": 64}
_VIEW_ALIGN = {"hex": 1, "uint32": 4, "float32": 4, "mat4": 16}


def _error(code, **extra):
    out = {"valid": False, "error": code}
    out.update(extra)
    return out


def _as_byte_count(value):
    """引擎 manifest 以十进制字符串编码 u64（AppendU64），故 byte_count 可能是字符串。

    兼容非负整数与纯 ASCII 数字字符串（u64 至多 20 位十进制）；布尔/负数/非数字/
    超宽一律视为未发布（返回 None）。不得用 str.isdigit() 单独判定：它对 "²" 等
    Unicode 数字返回 True 而 int() 抛 ValueError；超长数字串亦触发 Python 转换上限。
    """
    if isinstance(value, bool):
        return None
    if isinstance(value, int):
        return value if value >= 0 else None
    if (isinstance(value, str) and value.isascii() and value.isdigit()
            and len(value) <= 20):
        return int(value)
    return None


def _load_manifest(path):
    """读取并解析 manifest；返回 (dict, None) 或 (None, error)。"""
    if not isinstance(path, str) or not path:
        return None, _error("invalid_manifest_path")
    try:
        with open(path, "rb") as handle:
            raw = handle.read()
    except OSError as exc:
        return None, _error("manifest_read_failed", detail=str(exc))
    try:
        manifest = json.loads(raw.decode("utf-8"))
    except (ValueError, UnicodeDecodeError) as exc:
        return None, _error("manifest_parse_failed", detail=str(exc))
    if not isinstance(manifest, dict):
        return None, _error("manifest_parse_failed", detail="not an object")
    return manifest, None


def _find_member(manifest, index):
    if not isinstance(index, int) or index < 0:
        return None, _error("invalid_member_index")
    members = manifest.get("members")
    if not isinstance(members, list):
        return None, _error("manifest_missing_members")
    for member in members:
        if isinstance(member, dict) and member.get("index") == index:
            return member, None
    return None, _error("unknown_member_index", index=index)


def _member_identity(member):
    ident = member.get("identity")
    if not isinstance(ident, dict):
        return {}
    keys = ("resource_id", "resource_generation", "resource_size", "offset", "size",
            "pass", "pass_ordinal", "pass_type", "pass_source", "boundary",
            "boundary_detail", "occurrence_index", "frame_index", "world_id",
            "world_frame_serial", "capture_epoch_id", "chunk_index", "chunk_count")
    return {key: ident.get(key) for key in keys if key in ident}


def _is_safe_member_file_name(file_name):
    """引擎只发布纯文件名（snapshot_<id>_<us>_m<i>.raw）。

    manifest 是不可信输入：拒绝任何路径分量（分隔符/盘符/点目录/NUL），
    防止绝对路径或 .. 穿越读取快照目录之外的任意文件。
    """
    if not isinstance(file_name, str) or not file_name:
        return False
    if any(ch in file_name for ch in ("/", "\\", ":", "\0")):
        return False
    if file_name in (".", ".."):
        return False
    return os.path.basename(file_name) == file_name and not os.path.isabs(file_name)


def _read_member_bytes(manifest_path, member, offset, count):
    """有界读取成员文件的 [offset, offset+count) 字节；返回 (bytes, None) 或 (None, error)。"""
    file_name = member.get("file_name")
    byte_count = _as_byte_count(member.get("byte_count"))
    if not isinstance(file_name, str) or not file_name or byte_count is None:
        return None, _error("member_not_published", index=member.get("index"),
                            state=member.get("state"))
    if not _is_safe_member_file_name(file_name):
        return None, _error("invalid_member_file_name", index=member.get("index"),
                            file_name=file_name)
    if offset < 0 or offset >= byte_count:
        return None, _error("offset_out_of_range", offset=offset, byte_count=byte_count)
    if count <= 0 or offset + count > byte_count:
        return None, _error("count_out_of_range", offset=offset, count=count,
                            byte_count=byte_count)
    if count > MAX_DECODE_BYTES:
        return None, _error("decode_budget_exceeded", count=count,
                            max_bytes=MAX_DECODE_BYTES)
    bin_path = os.path.join(os.path.dirname(os.path.abspath(manifest_path)), file_name)
    try:
        with open(bin_path, "rb") as handle:
            handle.seek(offset)
            data = handle.read(count)
    except OSError as exc:
        return None, _error("member_read_failed", detail=str(exc))
    if len(data) != count:
        return None, _error("member_truncated", expected=count, actual=len(data))
    return data, None


def _decode_view(data, view, endian):
    """把原始字节解成通用视图；调用方已保证对齐与宽度。"""
    fmt_char = "<" if endian == "little" else ">"
    if view == "hex":
        return {"hex": data.hex(), "byte_count": len(data)}
    if view == "uint32":
        values = struct.unpack(fmt_char + "%dI" % (len(data) // 4), data)
        return {"values": list(values), "element_count": len(values)}
    if view == "float32":
        values = struct.unpack(fmt_char + "%df" % (len(data) // 4), data)
        return {"values": list(values), "element_count": len(values)}
    # mat4：每 16 个 float 一个 4x4 矩阵（列主序原始排列，不做转置）。
    floats = struct.unpack(fmt_char + "%df" % (len(data) // 4), data)
    matrices = [list(floats[i:i + 16]) for i in range(0, len(floats), 16)]
    return {"matrices": matrices, "element_count": len(matrices)}


def _validate_view(view, endian, offset, count):
    if view not in VIEWS:
        return _error("invalid_view", view=view, allowed=list(VIEWS))
    if endian not in ("little", "big"):
        return _error("invalid_endian", endian=endian)
    align = _VIEW_ALIGN[view]
    width = _VIEW_WIDTH[view]
    if offset % align != 0:
        return _error("misaligned_offset", view=view, offset=offset, alignment=align)
    if count % width != 0:
        return _error("misaligned_count", view=view, count=count, element_bytes=width)
    return None


def decode_buffer_snapshot(manifest_path, index, view="hex", offset=0, count=None,
                           endian="little"):
    """离线有界解析单个快照成员为 hex/uint32/float32/mat4 原始视图。

    无识别 schema 时只呈现 raw（强制 hex）。count 省略时取剩余字节与预算的较小值，
    并标记 truncated。对齐/字节序/范围/预算校验失败显式报错。
    """
    manifest, err = _load_manifest(manifest_path)
    if err:
        return err
    schema = manifest.get("schema")
    raw_only = schema != SCHEMA
    if raw_only:
        view = "hex"  # 无 schema ⇒ 只呈现 raw，不做结构化解释。
    member, err = _find_member(manifest, index)
    if err:
        return err
    byte_count = _as_byte_count(member.get("byte_count"))
    if byte_count is None:
        return _error("member_not_published", index=index, state=member.get("state"))
    if not isinstance(offset, int):
        return _error("invalid_offset")
    if count is None:
        count = min(byte_count - offset, MAX_DECODE_BYTES)
    if not isinstance(count, int):
        return _error("invalid_count")
    err = _validate_view(view, endian, offset, count)
    if err:
        return err
    data, err = _read_member_bytes(manifest_path, member, offset, count)
    if err:
        return err
    decoded = _decode_view(data, view, endian)
    result = {
        "valid": True,
        "schema": schema,
        "index": index,
        "view": view,
        "endian": endian,
        "byte_count": byte_count,
        "offset": offset,
        "count": count,
        "truncated": offset + count < byte_count,
        "identity": _member_identity(member),
    }
    if raw_only:
        result["note"] = "no_schema_raw_only"
    result.update(decoded)
    return result


def compare_buffer_snapshots(manifest_a, index_a, manifest_b, index_b, view="uint32",
                             offset=0, count=None, endian="little", tolerance=0.0):
    """离线比较两个快照成员的原始字节（同 schema/来源/布局版本/范围/字节序）。

    要求两成员 resource_id（来源）、resource_generation（布局版本）、offset/size（范围）
    与 byte_count（长度）一致；pass/boundary/frame/epoch 可不同（正是比较轴）。
    hex/uint32 逐元素精确比较；float32/mat4 先判精确相等（含同号无穷），再按 tolerance
    绝对差比较。校验失败显式报错，绝不把不可比较的两份数据当作相等。
    """
    if view not in VIEWS:
        return _error("invalid_view", view=view, allowed=list(VIEWS))
    if endian not in ("little", "big"):
        return _error("invalid_endian", endian=endian)
    if not isinstance(tolerance, (int, float)) or tolerance < 0:
        return _error("invalid_tolerance")
    manifest_a_obj, err = _load_manifest(manifest_a)
    if err:
        return err
    manifest_b_obj, err = _load_manifest(manifest_b)
    if err:
        return err
    if manifest_a_obj.get("schema") != SCHEMA or manifest_b_obj.get("schema") != SCHEMA:
        return _error("schema_mismatch", schema_a=manifest_a_obj.get("schema"),
                      schema_b=manifest_b_obj.get("schema"), expected=SCHEMA)
    member_a, err = _find_member(manifest_a_obj, index_a)
    if err:
        return err
    member_b, err = _find_member(manifest_b_obj, index_b)
    if err:
        return err
    ident_a = member_a.get("identity") or {}
    ident_b = member_b.get("identity") or {}
    if ident_a.get("resource_id") != ident_b.get("resource_id"):
        return _error("source_mismatch", resource_a=ident_a.get("resource_id"),
                      resource_b=ident_b.get("resource_id"))
    if ident_a.get("resource_generation") != ident_b.get("resource_generation"):
        return _error("layout_version_mismatch",
                      generation_a=ident_a.get("resource_generation"),
                      generation_b=ident_b.get("resource_generation"))
    if (ident_a.get("offset") != ident_b.get("offset")
            or ident_a.get("size") != ident_b.get("size")):
        return _error("range_mismatch",
                      range_a=[ident_a.get("offset"), ident_a.get("size")],
                      range_b=[ident_b.get("offset"), ident_b.get("size")])
    byte_count_a = _as_byte_count(member_a.get("byte_count"))
    byte_count_b = _as_byte_count(member_b.get("byte_count"))
    if byte_count_a is None or byte_count_b is None:
        return _error("member_not_published")
    if byte_count_a != byte_count_b:
        return _error("length_mismatch", byte_count_a=byte_count_a,
                      byte_count_b=byte_count_b)
    if not isinstance(offset, int):
        return _error("invalid_offset")
    if count is None:
        count = min(byte_count_a - offset, MAX_DECODE_BYTES)
    if not isinstance(count, int):
        return _error("invalid_count")
    err = _validate_view(view, endian, offset, count)
    if err:
        return err
    data_a, err = _read_member_bytes(manifest_a, member_a, offset, count)
    if err:
        return err
    data_b, err = _read_member_bytes(manifest_b, member_b, offset, count)
    if err:
        return err

    if view == "hex":
        diffs = []
        diff_count = 0
        for i in range(count):
            if data_a[i] != data_b[i]:
                diff_count += 1
                if len(diffs) < MAX_DIFFS:
                    diffs.append({"element_index": i, "a": data_a[i], "b": data_b[i]})
        element_count = count
    else:
        decoded_a = _decode_view(data_a, view, endian)
        decoded_b = _decode_view(data_b, view, endian)
        if view == "mat4":
            seq_a = [v for matrix in decoded_a["matrices"] for v in matrix]
            seq_b = [v for matrix in decoded_b["matrices"] for v in matrix]
        else:
            seq_a = decoded_a["values"]
            seq_b = decoded_b["values"]
        element_count = len(seq_a)
        diffs = []
        diff_count = 0
        exact = view == "uint32"
        for i in range(element_count):
            a, b = seq_a[i], seq_b[i]
            # 先判精确相等：inf-inf=nan，仅靠 abs(a-b)<=tolerance 会把相同无穷误判为不等。
            equal = (a == b) or (not exact and abs(a - b) <= tolerance)
            if not equal:
                diff_count += 1
                if len(diffs) < MAX_DIFFS:
                    entry = {"element_index": i, "a": a, "b": b}
                    if not exact:
                        entry["delta"] = abs(a - b)
                    diffs.append(entry)
    return {
        "valid": True,
        "equal": diff_count == 0,
        "view": view,
        "endian": endian,
        "tolerance": tolerance,
        "byte_count": byte_count_a,
        "offset": offset,
        "count": count,
        "truncated": offset + count < byte_count_a,
        "element_count": element_count,
        "diff_count": diff_count,
        "diffs": diffs,
        "identity_a": _member_identity(member_a),
        "identity_b": _member_identity(member_b),
    }