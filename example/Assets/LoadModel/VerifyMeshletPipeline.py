#!/usr/bin/env python3
"""Compare converted Meshlet entries with the engine's registered global pool rows."""

import argparse
import base64
import importlib.util
import json
import math
import os
import pathlib
import re
import struct
import subprocess
import sys
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[3]
CHECK = ROOT / "src" / "Tools" / "GLTFConvert" / "check" / "verify_meshlets.py"
spec = importlib.util.spec_from_file_location("verify_meshlets", CHECK)
fixture = importlib.util.module_from_spec(spec)
sys.dont_write_bytecode = True
spec.loader.exec_module(fixture)


def run(command, **kwargs):
    result = subprocess.run(command, capture_output=True, text=True, errors="replace",
                            timeout=120, **kwargs)
    if result.returncode:
        raise RuntimeError(f"command failed ({result.returncode}):\n{result.stdout}\n{result.stderr}")
    return result.stdout + result.stderr


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--converter", type=pathlib.Path, required=True)
    parser.add_argument("--baker", type=pathlib.Path, required=True)
    parser.add_argument("--loader", type=pathlib.Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="meshlet-pipeline-") as tmp:
        root = pathlib.Path(tmp)
        source = root / "fixture.gltf"
        output = root / "out"
        indices = list(range(210))
        vertices = [(float(i), float(i % 2), 0.0) for i in indices]
        fixture.write_gltf(source, vertices, indices, 5121, 4)
        document = json.loads(source.read_text(encoding="utf-8"))
        raw = base64.b64decode(document["buffers"][0]["uri"].split(",", 1)[1])
        reversed_indices = list(reversed(indices))
        document["bufferViews"].append({"buffer": 0, "byteOffset": len(raw), "byteLength": len(indices)})
        document["accessors"].append({"bufferView": 4, "componentType": 5121,
                                       "count": len(indices), "type": "SCALAR"})
        second = dict(document["meshes"][0]["primitives"][0], indices=4)
        document["meshes"][0]["primitives"].append(second)
        raw += bytes(reversed_indices)
        document["buffers"][0] = {"byteLength": len(raw), "uri":
                                  "data:application/octet-stream;base64," + base64.b64encode(raw).decode()}
        source.write_text(json.dumps(document), encoding="utf-8")
        env = dict(os.environ, OMP_NUM_THREADS="1")
        run([str(args.converter.resolve()), "--no-images", str(source), str(output)], cwd=ROOT, env=env)
        asset_dir, = output.glob("*.ModelAsset")
        mount = root / "mount.toml"
        mount.write_text(
            '[[mount]]\nname = "fixture"\nroot = "' + asset_dir.as_posix() + '"\nsave_manifest = true\n',
            encoding="utf-8",
        )
        run([str(args.baker.resolve()), "--mount", str(mount)], cwd=ROOT, env=env)
        model, = output.rglob("*.model")
        geometries = sorted(output.rglob("*.geometry"))
        assert len(geometries) == 2
        packs = [fixture.pack_entries(path) for path in geometries]
        for entries, expected in zip(packs, (indices, reversed_indices)):
            fixture.verify_geometry(entries, expected, True, 3)

        env.update(LS_SCENE=str(model), LS_FRAMES="1200", LS_DEBUGNORMAL="1", LS_MESHLET_TRACE="1")
        output_text = run([str(args.loader.resolve())], cwd=ROOT, env=env)
        assert "[LSMESHLET] complete" in output_text, "engine did not publish Meshlet rows"
        assert "[LSASYNC] scene ready" in output_text, "model did not reach ready state"
        assert "[LSMESHLET] invalid" not in output_text
        vertex_rows = {int(i): int(v) for i, v in
                       re.findall(r"\[LSMESHLET\] vertex=(\d+) value=(\d+)", output_text)}
        triangle_rows = {int(i): int(v) for i, v in
                         re.findall(r"\[LSMESHLET\] triangle=(\d+) value=(\d+)", output_text)}
        bounds_rows = {int(i): (float(x), float(y), float(z), float(r),
                                float(ax), float(ay), float(az), int(cone))
                       for i, x, y, z, r, ax, ay, az, cone in re.findall(
                           r"\[LSMESHLET\] bound=(\d+) center=([^,]+),([^,]+),([^ ]+) radius=([^ ]+) apex=([^,]+),([^,]+),([^ ]+) cone=(\d+)",
                           output_text)}
        chunks = re.split(r"\[LSMESHLET\] geometry first=\d+ count=\d+", output_text)[1:]
        assert len(chunks) == len(packs)
        pattern = r"\[LSMESHLET\] descriptor=(\d+) vertex=(\d+) triangle=(\d+) bounds=(\d+) vertices=(\d+) triangles=(\d+)"
        for pack_index, (entries, chunk) in enumerate(zip(packs, chunks)):
            descriptors = [tuple(map(int, row)) for row in re.findall(pattern, chunk)]
            source_desc = entries["meshlets"]
            source_vertices = entries["meshlet_vertices"]
            source_triangles = entries["meshlet_triangles"]
            source_bounds = entries["meshlet_bounds"]
            assert len(descriptors) == len(source_desc) // 16 > 1
            first_vertex, first_triangle, first_bound = descriptors[0][1:4]
            first_desc = descriptors[0][0]
            if pack_index:
                assert min(first_desc, first_vertex, first_triangle, first_bound) > 0
            for i, (row, vo, to, bo, vc, tc) in enumerate(descriptors):
                file_vo, file_to, file_vc, file_tc, _, _ = struct.unpack_from("<IIBBHI", source_desc, i * 16)
                assert (row, vo, to, bo, vc, tc) == (first_desc + i, first_vertex + file_vo,
                                                      first_triangle + file_to, first_bound + i,
                                                      file_vc, file_tc)
                for v in range(vc):
                    expected, = struct.unpack_from("<I", source_vertices, (file_vo + v) * 4)
                    assert vertex_rows[vo + v] == expected
                for t in range(tc):
                    a, b, c = source_triangles[(file_to + t) * 3:(file_to + t + 1) * 3]
                    assert triangle_rows[to + t] == a | b << 8 | c << 16
                file_bound = struct.unpack_from("<11f4b", source_bounds, i * 48)
                got = bounds_rows[bo]
                assert all(math.isclose(a, b, rel_tol=1e-6, abs_tol=1e-6)
                           for a, b in zip(got[:7], file_bound[:7]))
                expected_cone = sum((x & 255) << (j * 8) for j, x in enumerate(file_bound[11:]))
                assert got[7] == expected_cone
        print(f"Meshlet pipeline passed: {len(packs)} geometries")


if __name__ == "__main__":
    main()
