#!/usr/bin/env python3
"""Synthetic CPU regressions for the GMM log validation helper.

These fixtures exercise parser and gate behavior only; they are never evidence of
real GPU execution.
"""

from __future__ import annotations

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
RUNNER = Path(__file__).resolve().parent / "gmm_validate_runner.cmake"
CMAKES = [shutil.which("cmake")]
if not CMAKES[0]:
    raise RuntimeError("cmake is required for GMM log regression tests")


def build_valid_log(cache: bool) -> str:
    lines = [
        "[#1][ObjectLogger:50] [GMM] MIPMAP variants ready",
        "[#2][ObjectLogger:50] [GMM] TEXTURE kind caches isolated",
        "[#3][ObjectLogger:50] [GMM] LIFETIME cycle=3 templates=4 parts=4 refs=2,1,1",
        "[#4][ObjectLogger:50] [GMM] ROLLBACK live destroy rejected; exhausted part pool preserved published template",
        "[#5][ObjectLogger:40] [TextureAsset.cpp:348] async failed (GMM expected placeholder retry fixture)",
        "[#6][ObjectLogger:40] [TextureAsset.cpp:348] async failed (GMM expected placeholder retry fixture)",
        "[#7][ObjectLogger:40] [DestroyMultiMaterialModelTemplate] Template still has live instances: 1",
        "[#8][ObjectLogger:40] [ActiveRowPool] AcquireRun exceeded capacity: pool=ModelPartPool count=3 capacity=2",
        "[#9][ObjectLogger:40] [BuildMultiMaterialModelTemplate] ModelPartPool exhausted count=3",
    ]
    baseline = "0123456789abcdef"
    updated = "fedcba9876543210"
    for phase in range(17):
        for sample in range(3):
            if phase in (0, 1):
                digest = baseline
            elif phase == 2:
                digest = updated
            else:
                digest = f"{phase:016x}"
            lines.append(
                f"[#100][ObjectLogger:50] [GMM] FRAME phase={phase} sample={sample} hash={digest}"
            )
    for phase in (14, 15, 16):
        for _ in range(3):
            digest = "9b1f5ea5c9ca9f21" if phase != 15 else "3965bf7a845d0383"
            written = 0 if phase == 15 else 151
            lines.append(
                f"[#200][ObjectLogger:50] [GMM] SHADOW phase={phase} hash={digest} written={written}"
            )
    if cache:
        lines.append(
            "[#300][ObjectLogger:50] [GMM] CACHE_STATE steady=1 gpu=1 ready=1 items=7/7 "
            "revision=111/111 hits=5 fallbacks=1"
        )
        lines.append("[#301][ObjectLogger:50] [GMM] CACHE hits=77")
    else:
        lines.append("[#301][ObjectLogger:50] [GMM] CACHE hits=0")
    lines.extend(
        [
            "[#400][ObjectLogger:50] [GMM] RETIRE pre admissions_closed=1 quiesce_proven=1 "
            "device_lost=0 registry_same=1",
            "[#401][ObjectLogger:50] [GMM] RETIRE world status=Closed stage=DestroyDependents lost=0",
            "[#402][ObjectLogger:50] [GMM] RETIRE pools templates_active=1 templates_reserved=1 "
            "parts_active=1 parts_reserved=1",
            "[#403][ObjectLogger:46][AppFramework] 关闭完成 status=0 stage=DestroyDevice "
            "设备已仲裁=1 拒绝新建=0 残留(环=1 域=2 记录=375 租约=0)：status=Closed "
            "stage=DestroyDevice identity=1 lost=0 attempts=1 rings=1 domains=2 records=375 "
            "leases=0 untracked=205 rt_refs=0 rt_discards=0 rt_live=0 blockage=0/0/0/0 "
            "res_blockage=0/0/0/0/0/0 res_domains=0/0 use_index=0/0 vk=0 retired=1 "
            "domains_closed=1 dep_destroyed=1 reason=device already quiesced in the current submission epoch",
            "[#404][ObjectLogger:46][AppFramework] 已关闭，重放缓存报告：status=Closed "
            "stage=DestroyDevice identity=1 lost=0 attempts=1 rings=1 domains=2 records=375 "
            "leases=0 untracked=205 rt_refs=0 rt_discards=0 rt_live=0 blockage=0/0/0/0 "
            "res_blockage=0/0/0/0/0/0 res_domains=0/0 use_index=0/0 vk=0 retired=1 "
            "domains_closed=1 dep_destroyed=1 reason=device already quiesced in the current submission epoch",
            "[#405][ObjectLogger:50] [GMM] CHECKS_COMPLETE stages, pending publication, routes, "
            "cache replay and GPU retirement",
        ]
    )
    return "\n".join(lines) + "\n"


def replace_once(text: str, old: str, new: str) -> str:
    if old not in text:
        raise AssertionError(f"synthetic fixture missing pattern: {old!r}")
    return text.replace(old, new, 1)


class GmmLogValidationTests(unittest.TestCase):
    def setUp(self) -> None:
        self.temp = Path(tempfile.mkdtemp(prefix="ulre-gmm-log-"))

    def tearDown(self) -> None:
        shutil.rmtree(self.temp, ignore_errors=True)

    def validate(self, text: str, cache: bool = False) -> subprocess.CompletedProcess[str]:
        log = self.temp / "gmm.log"
        log.write_text(text, encoding="utf-8")
        return subprocess.run(
            [CMAKES[0], f"-DLOG={log.as_posix()}", f"-DCACHE={1 if cache else 0}",
             "-DMODE=validate", "-P", str(RUNNER)],
            capture_output=True, text=True, encoding="utf-8", errors="replace",
        )

    def assert_rejected(self, text: str, cache: bool = False) -> None:
        result = self.validate(text, cache)
        self.assertNotEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_valid_logs_pass_with_nonzero_audit_snapshot(self) -> None:
        for cache in (False, True):
            result = self.validate(build_valid_log(cache), cache)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_fail_and_legacy_pass_markers_rejected(self) -> None:
        valid = build_valid_log(False)
        self.assert_rejected(valid + "[#9][ObjectLogger:50][GPUModelMultiMaterial.cpp:1] [GMM] FAIL phase=17 frame=1: failed\n")
        self.assert_rejected(valid + "[#9][ObjectLogger:50] [GMM] PASS stages, pending publication\n")

    def test_context_only_gate_prepared_and_lost_terminal_rejected(self) -> None:
        valid = build_valid_log(False)
        lines = valid.splitlines()
        app = [line for line in lines if "[AppFramework]" in line]
        context = "[#403][ObjectLogger:21] [CLOSE] status=Closed stage=DestroyDevice identity=1 lost=0"
        for removed in app:
            valid = valid.replace(removed + "\n", "")
        self.assert_rejected(valid + context + "\n")
        gate = "[#403][ObjectLogger:46][AppFramework] 关闭完成 status=0 stage=Quiesce 设备已仲裁=1 拒绝新建=0\n"
        self.assert_rejected(valid + gate)
        lost = app[0].replace("status=Closed", "status=DeviceLostFinalized").replace("lost=0", "lost=1")
        self.assert_rejected(valid + lost + "\n")

    def test_missing_or_duplicate_completion_and_samples_rejected(self) -> None:
        valid = build_valid_log(False)
        complete = "[#405][ObjectLogger:50] [GMM] CHECKS_COMPLETE stages, pending publication, routes, cache replay and GPU retirement"
        self.assert_rejected(valid.replace(complete + "\n", ""))
        self.assert_rejected(valid + complete + "\n")
        frame = "[#100][ObjectLogger:50] [GMM] FRAME phase=3 sample=0 hash=0000000000000003"
        self.assert_rejected(valid.replace(frame + "\n", ""))
        self.assert_rejected(valid + frame + "\n")
        self.assert_rejected(valid.replace(frame, "[#100][ObjectLogger:50] [GMM] FRAME phase=3 sample=1 hash=0000000000000003"))
        shadow = "[#200][ObjectLogger:50] [GMM] SHADOW phase=15 hash=3965bf7a845d0383 written=0"
        self.assert_rejected(valid.replace(shadow + "\n", ""))
        self.assert_rejected(valid + shadow + "\n")

    def test_nonzero_blockage_and_pool_counts_rejected(self) -> None:
        valid = build_valid_log(False)
        self.assert_rejected(valid.replace("blockage=0/0/0/0", "blockage=1/0/0/0", 1))
        self.assert_rejected(valid.replace("rt_refs=0", "rt_refs=1", 1))
        self.assert_rejected(valid.replace("templates_active=1 templates_reserved=1", "templates_active=2 templates_reserved=1"))
        self.assert_rejected(valid.replace("quiesce_proven=1", "quiesce_proven=0"))

    def test_invalid_depth_and_cache_evidence_rejected(self) -> None:
        valid = build_valid_log(False)
        self.assert_rejected(valid.replace("phase=16 hash=9b1f5ea5c9ca9f21", "phase=16 hash=0000000000000000"))
        self.assert_rejected(valid.replace("phase=15 hash=3965bf7a845d0383 written=0", "phase=15 hash=3965bf7a845d0383 written=1"))
        self.assert_rejected(valid.replace("phase=14 hash=9b1f5ea5c9ca9f21 written=151", "phase=14 hash=9b1f5ea5c9ca9f21 written=0"))
        cache_on = build_valid_log(True)
        self.assert_rejected(cache_on, False)
        self.assert_rejected(build_valid_log(False), True)
        no_fallback = cache_on.replace("fallbacks=1", "fallbacks=0")
        self.assert_rejected(no_fallback, True)
        no_state = cache_on.replace(
            "[#300][ObjectLogger:50] [GMM] CACHE_STATE steady=1 gpu=1 ready=1 items=7/7 revision=111/111 hits=5 fallbacks=1\n", "")
        self.assert_rejected(no_state, True)

    def test_expected_diagnostic_counts_and_unexpected_diagnostics_rejected(self) -> None:
        valid = build_valid_log(False)
        self.assert_rejected(valid.replace("(GMM expected placeholder retry fixture)", "", 1))
        self.assert_rejected(valid + "[#9][ObjectLogger:40] [DestroyMultiMaterialModelTemplate] Template still has live instances: 1\n")
        self.assert_rejected(valid + "[#9][ObjectLogger:44][MaterialProgramAssembler.cpp:1104] error\n")
        self.assert_rejected(valid + "[#9][ObjectLogger:50] VUID-test\n")
        self.assert_rejected(valid.replace("[GMM] RETIRE world", "[GMM] RETIRE world status=Blocked stage=Quiesce lost=0\n[GMM] RETIRE world", 1))

    def test_compare_runs_rejects_changed_color_or_depth(self) -> None:
        def run(mode_args: list[str]) -> subprocess.CompletedProcess[str]:
            return subprocess.run([CMAKES[0], *mode_args, "-DMODE=compare", "-P", str(RUNNER)],
                                  capture_output=True, text=True, encoding="utf-8", errors="replace")

        def write(name: str, value: str) -> str:
            path = self.temp / name
            path.write_text(value, encoding="utf-8")
            return path.as_posix()

        frames = write("frames", "0:0:aaa")
        depth = write("depth", "14:aaa:1")
        frames2 = write("frames2", "0:0:bbb")
        depth2 = write("depth2", "14:bbb:1")
        base_args = [
            f"-DREF_FRAMES_FILE={frames}", f"-DREF_DEPTH_FILE={depth}",
        ]
        self.assertEqual(run(base_args + [f"-DRUN_FRAMES_FILE={frames}", f"-DRUN_DEPTH_FILE={depth}"]).returncode, 0)
        self.assertNotEqual(run(base_args + [f"-DRUN_FRAMES_FILE={frames2}", f"-DRUN_DEPTH_FILE={depth}"]).returncode, 0)
        self.assertNotEqual(run(base_args + [f"-DRUN_FRAMES_FILE={frames}", f"-DRUN_DEPTH_FILE={depth2}"]).returncode, 0)


if __name__ == "__main__":
    unittest.main()
