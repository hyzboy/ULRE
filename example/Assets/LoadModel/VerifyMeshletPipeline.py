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

        (root / "asset_mount.toml").write_text(
            '[[mount]]\nname = "res"\nroot = "' + (ROOT / "res").as_posix() + '"\n'
            '[[mount]]\nname = "ShaderLibrary"\nroot = "' + (ROOT / "ShaderLibrary").as_posix() + '"\nload_manifest = false\n'
            '[[mount]]\nname = "fixture"\nroot = "' + asset_dir.as_posix() + '"\n',
            encoding="utf-8",
        )
        env.update(LS_SCENE="pack(fixture):" + model.relative_to(asset_dir).as_posix(),
                   LS_FRAMES="1200", LS_DEBUGNORMAL="1", LS_MESHLET_TRACE="1")
        output_text = run([str(args.loader.resolve())], cwd=root, env=env)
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
            header = fixture.parse_cluster_header(entries["cluster_header"])
            assert not (header["flags"] & 1), "fixture must use Standard cluster encoding"
            source_desc = entries["cluster_descriptors"]
            source_vertices = entries["cluster_vertices"]
            source_triangles = entries["cluster_triangles"]
            source_bounds = entries["cluster_bounds"]
            leaf_count = header["leaf_count"]
            assert len(descriptors) == leaf_count > 1
            first_vo, first_to, first_file_bounds, _ = struct.unpack_from("<IIII", source_desc, 0)
            vertex_base = descriptors[0][1] - first_vo
            triangle_base = descriptors[0][2] - first_to
            bounds_base = descriptors[0][3] - first_file_bounds
            first_desc = descriptors[0][0]
            if pack_index:
                assert first_desc > 0
            for i, (row, vo, to, bo, vc, tc) in enumerate(descriptors):
                file_vo, file_to, file_bounds, packed = struct.unpack_from("<IIII", source_desc, i * 16)
                file_vc, file_tc = packed & 255, (packed >> 8) & 255
                assert (row, vo, to, bo, vc, tc) == (first_desc + i, vertex_base + file_vo,
                                                      triangle_base + file_to, bounds_base + file_bounds,
                                                      file_vc, file_tc)
                for v in range(vc):
                    expected, = struct.unpack_from("<I", source_vertices, (file_vo + v) * 4)
                    assert vertex_rows[vo + v] == expected
                for t in range(tc):
                    expected, = struct.unpack_from("<I", source_triangles, (file_to + t) * 4)
                    assert triangle_rows[to + t] == expected
                file_bound = struct.unpack_from("<4f3fI", source_bounds, file_bounds * 32)
                got = bounds_rows[bo]
                assert all(math.isclose(a, b, rel_tol=1e-6, abs_tol=1e-6)
                           for a, b in zip(got[:7], file_bound[:7]))
                assert got[7] == file_bound[7]
        print(f"Meshlet pipeline passed: {len(packs)} geometries")


if __name__ == "__main__":
    main()
