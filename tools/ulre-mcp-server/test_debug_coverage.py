import ctypes
from ctypes import wintypes
import os
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

import capture_manifest
import mcp_server
import render_regression


@unittest.skipUnless(os.environ.get("ULRE_COVERAGE_FIXTURE_EXE"),
                     "requires the Vulkan diagnostics fixture")
class DebugCoverageIntegrationTests(unittest.TestCase):
    def test_masked_and_dithered_geometry_matches_main_depth(self):
        executable = Path(os.environ["ULRE_COVERAGE_FIXTURE_EXE"]).resolve(strict=True)
        artifact_dir = Path(os.environ["ULRE_COVERAGE_ARTIFACT_DIR"]).resolve(strict=True)
        probe = mcp_server.call_engine("get_debug_view")
        self.assertEqual(probe.get("error"), "ULRE bridge unavailable", probe)
        masks = {}
        for recipe in ("AlphaModes.LitOpaque", "AlphaModes.LitAlphaTest",
                       "AlphaModes.LitAlphaDither"):
            with self.subTest(recipe=recipe):
                masks[recipe] = self._run_scene(executable, artifact_dir, recipe)
        opaque = masks["AlphaModes.LitOpaque"]
        tested = masks["AlphaModes.LitAlphaTest"]
        self.assertGreater(sum(opaque), sum(tested))
        self.assertTrue(all(not masked or full for full, masked in zip(opaque, tested)))
        self._run_scene(executable, artifact_dir, "AlphaModes.LitOpaque", without_normal_map=True)
        self._run_scene(executable, artifact_dir, "AlphaModes.LitOpaque", missing_normal=True)

    def test_vertex_and_instance_alpha_in_shared_bucket(self):
        executable = Path(os.environ["ULRE_COVERAGE_FIXTURE_EXE"]).resolve(strict=True)
        artifact_dir = Path(os.environ["ULRE_COVERAGE_ARTIFACT_DIR"]).resolve(strict=True)
        recipe = "AlphaModes.LitAlphaTest"
        baseline = self._run_scene(executable, artifact_dir, recipe, shared_cube=True)
        vertex_baseline = self._run_scene(executable, artifact_dir, recipe, shared_cube=True,
                                          vertex_geometry=True)
        vertex = self._run_scene(executable, artifact_dir, recipe, shared_cube=True,
                                 vertex_geometry=True, vertex_alpha=True)
        instance = self._run_scene(executable, artifact_dir, recipe, shared_cube=True, instance_alpha=True)
        for label, full, reduced in (("vertex", vertex_baseline, vertex),
                                     ("instance", baseline, instance)):
            self.assertLess(sum(reduced), sum(full), label)
            self.assertTrue(all(not masked or visible for visible, masked in zip(full, reduced)), label)
        self._run_scene(executable, artifact_dir, "AlphaModes.LitAlphaDither",
                        shared_cube=True, vertex_geometry=True, vertex_alpha=True)
        self._run_scene(executable, artifact_dir, "AlphaModes.LitAlphaDither",
                        shared_cube=True, instance_alpha=True)
        self._run_scene(executable, artifact_dir, recipe, shared_cube=True,
                        vertex_geometry=True, bad_color_stride=True)

    def test_wireframe_reports_capability_or_raster_error(self):
        executable = Path(os.environ["ULRE_COVERAGE_FIXTURE_EXE"]).resolve(strict=True)
        artifact_dir = Path(os.environ["ULRE_COVERAGE_ARTIFACT_DIR"]).resolve(strict=True)
        self._run_scene(executable, artifact_dir, "AlphaModes.LitOpaque", wireframe=True)

    def _verify_wireframe(self, process, log):
        render_regression._bridge("set_debug_view", {"mode": "wireframe"})
        deadline = time.monotonic() + 30
        status = {}
        while time.monotonic() < deadline:
            status = render_regression._bridge("get_debug_view")
            if (status.get("requested_mode") == "wireframe"
                    and (status.get("mode") == "wireframe" or status.get("error"))):
                break
            time.sleep(0.05)
        self.assertEqual(status.get("requested_mode"), "wireframe", status)
        self.assertIsInstance(status.get("wire_raster_available"), bool, status)
        self.assertIsInstance(status.get("wire_raster_reason"), str, status)
        if status["wire_raster_available"]:
            self.assertEqual(status.get("wire_raster_reason"), "", status)
            self.assertEqual(status.get("mode"), "wireframe", status)
            self.assertNotIn("error", status, status)
            self.assertTrue(status.get("target_id"), status)
            self.assertGreaterEqual(status.get("tracked_entities", 0), 4, status)
        else:
            self.assertEqual(status.get("error"), "wireframe_raster_unavailable", status)
            self.assertEqual(status.get("mode"), "off", status)
            self.assertIn(status.get("error_detail"),
                          ("fill_mode_non_solid_unavailable", "polygon_mode_dynamic_unavailable"),
                          status)
        self._disable_view()
        self._close(process)

    def _run_scene(self, executable, artifact_dir, recipe, without_normal_map=False, missing_normal=False,
                   shared_cube=False, vertex_geometry=False, vertex_alpha=False, instance_alpha=False,
                   bad_color_stride=False, wireframe=False):
        with tempfile.TemporaryDirectory(prefix="coverage_", dir=artifact_dir) as temporary:
            directory = Path(temporary)
            render_regression._prepare(directory)
            if shared_cube:
                (directory / "ULRE_DEBUG.toml").write_text(
                    "[channels]\ndebugbridge = true\nbatch = true\n", encoding="utf-8")
            scene = directory / render_regression.SCENE
            text = scene.read_text(encoding="utf-8")
            self.assertEqual(text.count('recipe = "06b.BasicLit.Lit"'), 3)
            text = text.replace('recipe = "06b.BasicLit.Lit"', f'recipe = "{recipe}"')
            text = text.replace("base_color = [1.0, 1.0, 1.0, 1.0]",
                                "base_color = [1.0, 1.0, 1.0, 0.75]")
            if without_normal_map:
                normal = 'normal = "pack(res):image/Brickwall/Normal.Tex2D"\n'
                self.assertEqual(text.count(normal), 1)
                text = text.replace(normal, "")
            text += f"""
[[nodes]]
name = "CubeInstance"
geometry = "presets:cube"
recipe = "{recipe}"
material = "fixture_surface"
mobility = "static"
transform.position = [0.0, -3.0, 1.0]
transform.rotation_axis = [0.0, 0.0, 1.0]
transform.rotation_angle_deg = 0.0
"""
            scene.write_text(text, encoding="utf-8")
            env = os.environ.copy()
            for key in list(env):
                if key.upper().startswith("ULRE_"):
                    del env[key]
            env["ULRE_DIAGNOSTIC_PAIRED_CAPTURE"] = "1"
            if missing_normal:
                env["ULRE_DIAGNOSTIC_MISSING_NORMAL"] = "1"
            if shared_cube:
                env["ULRE_DIAGNOSTIC_SHARED_CUBE"] = "1"
            if vertex_geometry:
                env["ULRE_DIAGNOSTIC_VERTEX_GEOMETRY"] = "1"
            if vertex_alpha:
                env["ULRE_DIAGNOSTIC_VERTEX_ALPHA"] = "1"
            if bad_color_stride:
                env["ULRE_DIAGNOSTIC_BAD_COLOR_STRIDE"] = "1"
            if instance_alpha:
                env["ULRE_DIAGNOSTIC_INSTANCE_ALPHA"] = "1"
            suffix = ("-bad-color-stride" if bad_color_stride else
                      "-vertex-alpha" if vertex_alpha else "-vertex-baseline" if vertex_geometry else
                      "-instance-alpha" if instance_alpha else
                      "-shared-cube" if shared_cube else "-missing-normal" if missing_normal else
                      "-no-normal-map" if without_normal_map else "")
            log = artifact_dir / f"{recipe}{suffix}.log"
            with log.open("wb") as output:
                process = subprocess.Popen([str(executable)], cwd=directory, env=env,
                                           stdout=output, stderr=subprocess.STDOUT)
                try:
                    render_regression._wait_ready(process, log, "off", 120)
                    if wireframe:
                        self._verify_wireframe(process, log)
                        return
                    if shared_cube:
                        self.assertRegex(log.read_text(encoding="utf-8", errors="replace"),
                                         r"\[T5\]\[BUCKETS\][^\n]*\b2x\d+")
                    targets = render_regression._bridge("list_capture_targets")["targets"]
                    main = next(item["target_id"] for item in targets if item["kind"] == "swapchain")
                    before = self._request(main)
                    before_result = self._wait(before)
                    before_color = self._read(before_result["captures"][0]["metadata_path"])[1]
                    normals = {}
                    masks = {}
                    for mode in ("world_normal", "shading_normal", "world_position"):
                        unsupported_case = (recipe == "AlphaModes.LitAlphaDither"
                                             or missing_normal or bad_color_stride)
                        request = {"mode": mode}
                        if unsupported_case:
                            request["policy"] = "strict"
                        render_regression._bridge("set_debug_view", request)
                        if unsupported_case:
                            deadline = time.monotonic() + 30
                            while time.monotonic() < deadline:
                                status = render_regression._bridge("get_debug_view")
                                if status.get("error"):
                                    break
                                time.sleep(0.05)
                            self.assertEqual(status.get("error"), "unsupported_scene_batch", status)
                            self.assertTrue(status.get("error_detail"), status)
                            if recipe == "AlphaModes.LitAlphaDither":
                                self.assertEqual(status.get("error_detail"),
                                                 "domain_not_standard_opaque", status)
                            self.assertEqual(status["mode"], "off", status)
                            self.assertEqual(status.get("policy"), "strict", status)
                            self._disable_view()
                            self._close(process)
                            return
                        render_regression._wait_ready(process, log, mode, 120)
                        status = render_regression._bridge("get_debug_view")
                        self.assertEqual(status["mode"], mode, status)
                        self.assertEqual(status.get("policy"), "partial", status)
                        self.assertIsInstance(status.get("wire_raster_available"), bool, status)
                        self.assertIsInstance(status.get("wire_raster_reason"), str, status)
                        self.assertIs(status.get("complete"), True, status)
                        self.assertEqual(status.get("skipped_batches"), 0, status)
                        self.assertGreaterEqual(status["tracked_entities"], 4)
                        main_request = self._request(main)
                        debug_request = self._request(status["target_id"])
                        main_result = self._wait(main_request)
                        debug_result = self._wait(debug_request)
                        self.assertEqual(main_result["frame_id"], debug_result["frame_id"])
                        main_color_meta, main_color = self._read(main_result["captures"][0]["metadata_path"])
                        main_depth_meta, main_depth = self._read(main_result["captures"][1]["metadata_path"])
                        color_meta, color = self._read(debug_result["captures"][0]["metadata_path"])
                        depth_meta, depth = self._read(debug_result["captures"][1]["metadata_path"])
                        self.assertEqual(main_color, before_color)
                        self.assertEqual(main_depth_meta["encoding"], "r32f")
                        self.assertEqual(depth_meta["encoding"], "r32f")
                        if main_depth != depth:
                            (artifact_dir / f"{recipe}-{mode}-main-depth.raw").write_bytes(main_depth)
                            (artifact_dir / f"{recipe}-{mode}-debug-depth.raw").write_bytes(depth)
                            (artifact_dir / f"{recipe}-{mode}-debug-color.raw").write_bytes(color)
                            different = sum(a != b for a, b in zip(
                                struct.iter_unpack("<f", main_depth), struct.iter_unpack("<f", depth)))
                            self.fail(f"{recipe} {mode}: {different} depth pixels differ")
                        self.assertEqual(color_meta["frame_id"], depth_meta["frame_id"])
                        self.assertEqual(main_color_meta["frame_id"], color_meta["frame_id"])
                        if mode != "world_position":
                            self.assertEqual(color_meta["normal"]["space"], "world")
                            self.assertEqual(color_meta["normal"]["source"],
                                             "interpolated_vertex" if mode == "world_normal"
                                             else "standard_opaque_shading")
                        stride = 16 if mode == "world_position" else 4
                        clear = depth_meta["clear_depth"]
                        valid = 0
                        coverage = bytearray()
                        for index, (value,) in enumerate(struct.iter_unpack("<f", depth)):
                            covered = value != clear
                            coverage.append(covered)
                            alpha = (struct.unpack_from("<f", color, index * stride + 12)[0]
                                     if stride == 16 else color[index * stride + 3] / 255)
                            self.assertEqual(alpha != 0, covered)
                            valid += covered
                        self.assertGreater(valid, 100)
                        self.assertLess(valid, 20000)
                        masks[mode] = coverage
                        if mode != "world_position":
                            normals[mode] = color
                    if without_normal_map:
                        difference = max(abs(a - b) for a, b in zip(
                            normals["world_normal"], normals["shading_normal"]))
                        self.assertLessEqual(difference, 1)
                    else:
                        self.assertNotEqual(normals["world_normal"], normals["shading_normal"])
                    self.assertEqual(masks["world_normal"], masks["shading_normal"])
                    self.assertEqual(masks["world_normal"], masks["world_position"])
                    self._disable_view()
                    self._close(process)
                    return masks["world_normal"]
                finally:
                    if process.poll() is None:
                        process.terminate()
                        try:
                            process.wait(timeout=10)
                        except subprocess.TimeoutExpired:
                            process.kill()
                            process.wait()

    def _disable_view(self):
        render_regression._bridge("set_debug_view", {"mode": "off"})
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            status = render_regression._bridge("get_debug_view")
            if status["mode"] == "off" and not status["target_id"]:
                break
            time.sleep(0.05)
        self.assertEqual(status["mode"], "off", status)
        self.assertFalse(status["target_id"], status)

    def _close(self, process):
        user32 = ctypes.windll.user32
        callback_type = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
        user32.EnumWindows.argtypes = (callback_type, wintypes.LPARAM)
        user32.GetWindowThreadProcessId.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.DWORD))
        user32.PostMessageW.argtypes = (wintypes.HWND, wintypes.UINT, wintypes.WPARAM, wintypes.LPARAM)
        windows = []

        @callback_type
        def find_window(window, _):
            pid = wintypes.DWORD()
            user32.GetWindowThreadProcessId(window, ctypes.byref(pid))
            if pid.value == process.pid:
                windows.append(window)
            return True

        self.assertTrue(user32.EnumWindows(find_window, 0))
        self.assertTrue(windows, "fixture window not found")
        for window in windows:
            user32.PostMessageW(window, 0x0010, 0, 0)
        self.assertEqual(process.wait(timeout=30), 0)

    def _request(self, target):
        return render_regression._bridge("capture_frame", {
            "target_id": target, "attachment": "color_depth",
        })["request_id"]

    def _wait(self, request_id):
        try:
            deadline = time.monotonic() + 30
            while time.monotonic() < deadline:
                result = render_regression._bridge("get_capture_status", {"request_id": request_id})
                if result["state"] not in ("queued", "capturing"):
                    break
                time.sleep(0.05)
            self.assertEqual(result["state"], "succeeded", result)
            return result
        finally:
            status = mcp_server.call_engine("get_capture_status", {"request_id": request_id})
            if status.get("state") == "queued":
                mcp_server.call_engine("cancel_capture", {"request_id": request_id})
            mcp_server.call_engine("release_capture", {"request_id": request_id})

    @staticmethod
    def _read(path):
        metadata, raw = capture_manifest.load_manifest(path)
        return metadata, raw.read_bytes()
