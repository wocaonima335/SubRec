#!/usr/bin/env python3
"""Offline self-test for obs_gap_eval.py."""

from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from obs_gap_eval import evaluate_matrix, load_run_specs, parse_log_text, render_markdown


SRT_HELLO = """1
00:00:00,000 --> 00:00:01,000
Hello world
"""
SRT_PAUSE = """1
00:00:00,000 --> 00:00:01,000
Hello world

2
00:00:06,200 --> 00:00:07,000
After pause
"""


def _tick(utc: int, lag: float = 0.2, rtf: float = 0.3, received: int = 48000, dropped: int = 0) -> str:
    return (
        "[SubDiag:obs] tick utcMs= "
        f"{utc} job= 1 state= live lagSec= {lag} rtfEwma= {rtf} "
        f"received16k= {received} fed16k= {received - dropped} backlogSamples48k= 0 "
        f"splices= 0 lagDropEvents= {1 if dropped else 0} "
        f"lagDroppedSamples16k= {dropped} tapEmergencyDrops= 0 tapMaxPushNs= 10000 "
        "tapDroppedBlocks= 0 tapPushed= 10"
    )


def _normal_log(slot_events: int = 0, lag: float = 0.2, rtf: float = 0.3, dropped: int = 0) -> str:
    lines = [
        "[VideoClock] summary frames= 108000 slotCollisions= 0 staleStamp= 0 "
        f"earlySlot= 0 slotEvents= {slot_events} laggedTicks= 0 "
        "holdoverTicks= 0 missing_capture_stamps= 0"
    ]
    for index in range(slot_events):
        kind = "lagged" if index % 2 == 0 else "early_slot"
        lines.append(
            f"[VideoClock] slot_event index= {index + 1} kind= {kind} us= 1 lastCaptureUs= 1 tick= 1 last= 1 skipped= 1"
        )
    lines.extend([_tick(1000, lag, rtf, dropped=dropped), _tick(2000, lag, rtf, dropped=dropped)])
    lines.append("[SubtitleTap] dropped= 0 maxPushNs= 10000 splices= 0")
    return "\n".join(lines) + "\n"


def _write_run(
    root: Path,
    scenario: str,
    group: str,
    run_number: int = 1,
    log: str = "",
    srt: str | None = None,
    reference: str | None = None,
    offline: str | None = None,
    memory: str | None = None,
    **metadata,
) -> Path:
    run_dir = root / scenario / group / f"run{run_number:02d}"
    run_dir.mkdir(parents=True, exist_ok=True)
    paths = {}
    if log is not None:
        (run_dir / "SubRec.log").write_text(log, encoding="utf-8")
        paths["log"] = "SubRec.log"
    if srt is not None:
        (run_dir / "record.srt").write_text(srt, encoding="utf-8")
        paths["srt"] = "record.srt"
    if reference is not None:
        suffix = ".srt" if "-->" in reference else ".txt"
        (run_dir / f"reference{suffix}").write_text(reference, encoding="utf-8")
        paths["reference"] = f"reference{suffix}"
    if offline is not None:
        (run_dir / "offline.srt").write_text(offline, encoding="utf-8")
        paths["offlineSrt"] = "offline.srt"
    if memory is not None:
        (run_dir / "memory.csv").write_text(memory, encoding="utf-8")
        paths["memoryCsv"] = "memory.csv"
    manifest = {
        "schema": "obs-gap-matrix/v1",
        "scenario": scenario,
        "group": group,
        "run": run_number,
        "durationSec": 3600 if scenario == "T1" else 1200,
        "fps": 30,
        "maxLagMs": 8000,
        "paths": paths,
        "mp4Finalized": True,
        "processTerminated": False,
        **metadata,
    }
    manifest_path = run_dir / "manifest.json"
    manifest_path.write_text(json.dumps(manifest, ensure_ascii=False, indent=2), encoding="utf-8")
    return manifest_path


def _build_passing_matrix(root: Path) -> None:
    _write_run(
        root,
        "T1",
        "G0",
        log="[VideoClock] summary frames= 108000 slotCollisions= 0 staleStamp= 0 "
        "earlySlot= 0 slotEvents= 0 laggedTicks= 0 holdoverTicks= 0 missing_capture_stamps= 0\n",
    )
    for group, events in (("G1", 2), ("G2", 1)):
        _write_run(
            root,
            "T1",
            group,
            log=_normal_log(events),
            srt=SRT_HELLO,
            reference="Hello world\n",
            offline=SRT_HELLO,
            memory="timestamp,private_bytes,asr_increment_bytes\n0,100000000,100000000\n3600,150000000,120000000\n",
            driftMs=[0],
        )
    for scenario in ("T2", "T3"):
        _write_run(
            root,
            scenario,
            "G1",
            log=_normal_log(lag=0.8),
            srt=SRT_HELLO,
            reference="Hello world\n",
            offline=SRT_HELLO,
        )
    _write_run(
        root,
        "T4",
        "G1",
        log=_normal_log() + "[SubDiag:obs] onFailed=true code= 105\n",
        faultKind="cpp_exception",
        onFailed=True,
        recordingContinued=True,
    )
    _write_run(
        root,
        "T5",
        "G1",
        log=_normal_log(lag=0.8),
        memory="timestamp,private_bytes,asr_increment_bytes\n0,100000000,100000000\n3600,160000000,130000000\n",
    )
    _write_run(
        root,
        "T7",
        "G1",
        log=_normal_log(),
        srt=SRT_PAUSE,
        reference=SRT_PAUSE,
        pauseBoundariesMs=[{"startMs": 5000, "endMs": 6000}],
    )
    _write_run(
        root,
        "T8",
        "G1",
        log="[SubDiag:obs] available=false code= 301 job= 1\n",
        available=False,
        recordingUnaffected=True,
    )


class ObsGapEvalTests(unittest.TestCase):
    def test_log_parser_accepts_qt_spacing_and_real_sources(self) -> None:
        parsed = parse_log_text(
            "\n".join(
                [
                    _tick(1000),
                    "[VideoClock] slot_event index= 1 kind= early_slot tick= 3",
                    "[SubtitleTap] dropped= 0 maxPushNs= 12000 splices= 2",
                    "[SubDiag:obs] job= 1 dropped begin16k= 10 end16k= 20 archived= 1 archive= 0",
                ]
            )
        )
        self.assertEqual(parsed["ticks"][0]["lagSec"], "0.2")
        self.assertEqual(parsed["video_events"][0]["kind"], "early_slot")
        self.assertEqual(parsed["tap_stats"][0]["maxPushNs"], "12000")
        self.assertEqual(parsed["drops"][0]["begin16k"], "10")

    def test_m1_uses_unlimited_video_summary_not_rate_limited_rows(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T1",
                "G0",
                log="[VideoClock] summary frames= 108000 slotCollisions= 0 staleStamp= 0 "
                "earlySlot= 0 slotEvents= 0 laggedTicks= 0 holdoverTicks= 0 missing_capture_stamps= 0\n",
            )
            limited_lines = [
                "[VideoClock] summary frames= 108000 slotCollisions= 300 staleStamp= 0 "
                "earlySlot= 0 slotEvents= 300 laggedTicks= 900 holdoverTicks= 0 missing_capture_stamps= 0"
            ]
            for index in list(range(1, 51)) + [100, 200, 300]:
                limited_lines.append(
                    f"[VideoClock] slot_event index= {index} kind= lagged us= 1 lastCaptureUs= 1 "
                    "tick= 1 last= 1 skipped= 1"
                )
            _write_run(root, "T1", "G1", log="\n".join(limited_lines) + "\n")
            result = evaluate_matrix(load_run_specs(_args(root)))
            metric = result["metrics"]["M1"]
            self.assertEqual(metric["status"], "fail")
            case = metric["details"]["cases"][0]
            self.assertEqual(case["details"]["g1Count"], 300)
            self.assertIn("summary.slotEvents", case["details"]["g1Sources"])

    def test_m1_does_not_promote_rate_limited_index_to_precise_pass(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T1",
                "G0",
                log="[VideoClock] summary frames= 108000 slotEvents= 0\n",
            )
            limited = "\n".join(
                f"[VideoClock] slot_event index= {index} kind= lagged"
                for index in range(1, 54)
            )
            _write_run(root, "T1", "G1", log=limited + "\n")
            result = evaluate_matrix(load_run_specs(_args(root)))
            metric = result["metrics"]["M1"]
            self.assertEqual(metric["status"], "insufficient_data")
            case = metric["details"]["cases"][0]
            self.assertIn("estimate", case["reason"])

    def test_m4_gap_line_is_not_a_lag_drop_fallback(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            log = _tick(1000, received=48000, dropped=0)
            log += "\n[SubDiag:obs] job= 1 gap begin16k= 0 end16k= 4800 archived= 1 archive= 0\n"
            _write_run(root, "T1", "G1", log=log)
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M4"]["status"], "pass")

    def test_passing_matrix_and_cli_outputs(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _build_passing_matrix(root)
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["overall"], "pass", render_markdown(result))
            self.assertEqual(result["activation"]["ChildProcessBackend"]["status"], "no")
            self.assertEqual(result["activation"]["ITimelineMapper extension"]["status"], "no")

            output = root / "evaluation.json"
            completed = subprocess.run(
                [sys.executable, str(Path(__file__).with_name("obs_gap_eval.py")), str(root), "--json", "--output", str(output)],
                check=False,
                capture_output=True,
                text=True,
            )
            self.assertEqual(completed.returncode, 0, completed.stderr)
            self.assertEqual(json.loads(output.read_text(encoding="utf-8"))["overall"], "pass")

    def test_child_process_activation_from_video_delta(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(root, "T1", "G0", log="[VideoClock] summary frames= 1000 slotEvents= 0\n")
            _write_run(root, "T1", "G1", log=_normal_log(slot_events=300))
            _write_run(root, "T1", "G2", log="[VideoClock] summary frames= 1000 slotEvents= 0\n")
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["ChildProcessBackend"]["status"], "yes")

    def test_wav_archive_activation_from_drop_ratio(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(root, "T2", "G1", log=_normal_log(lag=1.0, dropped=2000))
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["WavArchiveSink"]["status"], "yes")

    def test_archive_refine_activation_from_cer_delta(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T2",
                "G1",
                log=_normal_log(),
                srt="1\n00:00:00,000 --> 00:00:01,000\nWrong\n",
                reference="A long reference sentence\n",
                offline="1\n00:00:00,000 --> 00:00:01,000\nA long reference sentence\n",
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["ArchiveRefineFinalizer"]["status"], "yes")

    def test_timeline_activation_from_pause_error(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T7",
                "G1",
                log=_normal_log(),
                cueStartErrorsMs=[40],
                cueCrossesPause=0,
                finalAfterPauseMs=[500],
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["ITimelineMapper extension"]["status"], "yes")

    def test_lag_policy_calibration_activation(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T2",
                "G1",
                log=_normal_log(lag=7.0),
                srt=SRT_HELLO,
                reference="Hello world\n",
                offline=SRT_HELLO,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["LagPolicy calibration only"]["status"], "yes")

    def test_t8_qt_spacing_is_parsed_without_manifest_available(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T8",
                "G1",
                log="[SubDiag:obs] available= false code= 302 job= 1\n",
                recordingUnaffected=True,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M10"]["status"], "pass")

    def test_memory_evidence_shorter_than_sixty_minutes_is_insufficient(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T1",
                "G1",
                log=_normal_log(),
                durationSec=1200,
                memory="timestamp,private_bytes,asr_increment_bytes\n0,100000000,100000000\n1200,110000000,120000000\n",
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M7"]["status"], "insufficient_data")

    def test_t4_requires_explicit_on_failed_evidence(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T4",
                "G1",
                log="std::exception from fake DLL\n",
                faultKind="cpp_exception",
                recordingContinued=True,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M8"]["status"], "insufficient_data")

    def test_refine_not_triggered_by_omission_only(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            reference = "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\nnine\nten\n"
            final_srt = "\n\n".join(
                f"{index}\n00:00:{index - 1:02d},000 --> 00:00:{index:02d},000\n{word}"
                for index, word in enumerate(reference.splitlines()[:9], 1)
            ) + "\n"
            _write_run(
                root,
                "T2",
                "G1",
                log=_normal_log(),
                srt=final_srt,
                reference=reference,
                offline=final_srt,
                requireComplete=True,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["WavArchiveSink"]["status"], "yes")
            self.assertEqual(result["activation"]["ArchiveRefineFinalizer"]["status"], "no")

    def test_memory_threshold_activates_child_process_backend(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T1",
                "G1",
                log=_normal_log(),
                memory="timestamp,private_bytes,asr_increment_bytes\n0,100000000,2000000000\n3600,400000000,2000000000\n",
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["ChildProcessBackend"]["status"], "yes")

    def test_t4_failure_activates_child_process_backend(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T4",
                "G1",
                log="[SubDiag:obs] onFailed= false code= 105\n",
                faultKind="cpp_exception",
                onFailed=False,
                recordingContinued=False,
                mp4Finalized=False,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["ChildProcessBackend"]["status"], "yes")

    def test_t8_isolation_failure_activates_child_process_backend(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T8",
                "G1",
                log="[SubDiag:obs] available= false code= 301 job= 1\n",
                available=False,
                recordingUnaffected=False,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["ChildProcessBackend"]["status"], "yes")

    def test_empty_log_is_insufficient_not_pass(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(root, "T1", "G1", log="")
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["overall"], "insufficient_data")
            self.assertNotEqual(result["metrics"]["M3"]["status"], "pass")


def _args(root: Path):
    return type("Args", (), {
        "root": str(root), "input": None, "manifest": None, "log": None, "srt": None,
        "reference": None, "offline_srt": None, "memory_csv": None, "scenario": None,
        "group": None, "reference_inline": None, "fps": None, "max_lag_ms": 8000,
    })()


if __name__ == "__main__":
    unittest.main()
