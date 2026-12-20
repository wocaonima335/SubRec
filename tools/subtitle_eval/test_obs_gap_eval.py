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

from obs_gap_eval import evaluate_matrix, load_run_specs, parse_log_text, ref_to_media, render_markdown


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


def _format_srt_time(milliseconds: int) -> str:
    hours, remainder = divmod(milliseconds, 3_600_000)
    minutes, remainder = divmod(remainder, 60_000)
    seconds, millis = divmod(remainder, 1_000)
    return f"{hours:02d}:{minutes:02d}:{seconds:02d},{millis:03d}"


def _srt_cues(cues: list[tuple[int, int, str]]) -> str:
    return "\n\n".join(
        f"{index}\n{_format_srt_time(begin)} --> {_format_srt_time(end)}\n{text}"
        for index, (begin, end, text) in enumerate(cues, 1)
    ) + "\n"


def _offset_t7_cues(offset_ms: int, pauses: list[dict[str, int]]) -> tuple[str, str]:
    pause_mapping: list[tuple[float, float]] = []
    accumulated_wall = 0
    for pause in pauses:
        wall_duration = pause["wallDurationMs"]
        pause_mapping.append((pause["startMs"] + accumulated_wall, wall_duration))
        accumulated_wall += wall_duration

    reference_cues: list[tuple[int, int, str]] = []
    output_cues: list[tuple[int, int, str]] = []
    for reference_begin in range(0, 1_200_000, 10_000):
        reference_end = reference_begin + 500
        continuous_begin = reference_begin - offset_ms
        continuous_end = reference_end - offset_ms
        if any(
            continuous_begin < start + duration and continuous_end > start
            for start, duration in pause_mapping
        ):
            continue
        output_begin = round(ref_to_media(reference_begin, offset_ms, pause_mapping))
        if output_begin < 0 or output_begin >= 1_200_000:
            continue
        text = f"cue {reference_begin}"
        reference_cues.append((reference_begin, reference_end, text))
        output_cues.append((output_begin, output_begin + 500, text))
    return _srt_cues(output_cues), _srt_cues(reference_cues)


def _remove_process_termination(manifest_path: Path, exit_code: int) -> None:
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    manifest.pop("processTerminated", None)
    manifest.setdefault("metadata", {}).pop("processTerminated", None)
    manifest["exitCode"] = exit_code
    manifest["exitCodeHex"] = f"0x{exit_code & 0xFFFFFFFF:08X}"
    manifest_path.write_text(json.dumps(manifest), encoding="utf-8")


def _tick(utc: int, lag: float = 0.2, rtf: float = 0.3, received: int = 48000, dropped: int = 0, state: str = "live", job: int = 1) -> str:
    return (
        "[SubDiag:obs] tick utcMs= "
        f"{utc} job= {job} state= {state} lagSec= {lag} rtfEwma= {rtf} "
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
    lines.extend([_tick(1000, lag, rtf, dropped=dropped), _tick(2000, lag, rtf, dropped=dropped, state="done")])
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
            reference=SRT_HELLO,
            offline=SRT_HELLO,
            memory="timestamp,private_bytes,asr_increment_bytes\n0,100000000,100000000\n3600,150000000,120000000\n",
            referenceOffsetMs=0,
            driftMs=[0],
        )
    for scenario in ("T2", "T3"):
        _write_run(
            root,
            scenario,
            "G1",
            log=_normal_log(lag=0.8),
            srt=SRT_HELLO,
            reference=SRT_HELLO,
            offline=SRT_HELLO,
            referenceOffsetMs=0,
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
        pauseIntervalsMs=[
            {
                "startMs": 5000,
                "endMs": 5000,
                "startWallMs": 10000,
                "endWallMs": 10500,
                "wallDurationMs": 500,
            }
        ],
        referenceOffsetMs=0,
        cueStartErrorsMs=[0, 0],
        pauseFinalLatenciesMs=[500],
        durationSec=3600,
        driftMs=[0],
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
            self.assertEqual(case["details"]["g1Count"], 1200)
            self.assertIn("summary.slotCollisions+laggedTicks", case["details"]["g1Sources"])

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
            log = _tick(1000, received=48000, dropped=0) + "\n" + _tick(2000, received=48000, dropped=0, state="done")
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
            _write_run(root, "T1", "G0", log="[VideoClock] summary frames= 1000 slotCollisions= 0 staleStamp= 0 earlySlot= 0 slotEvents= 0 laggedTicks= 0\n")
            _write_run(root, "T1", "G1", log="[VideoClock] summary frames= 1000 slotCollisions= 3 staleStamp= 0 earlySlot= 3 slotEvents= 3 laggedTicks= 3\n")
            _write_run(root, "T1", "G2", log="[VideoClock] summary frames= 1000 slotCollisions= 0 staleStamp= 0 earlySlot= 0 slotEvents= 0 laggedTicks= 0\n")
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
                reference="1\n00:00:00,000 --> 00:00:01,000\nA long reference sentence\n",
                offline="1\n00:00:00,000 --> 00:00:01,000\nA long reference sentence\n",
                referenceOffsetMs=0,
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
                reference=SRT_HELLO,
                offline=SRT_HELLO,
                referenceOffsetMs=0,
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
            words = ["one", "two", "three", "four", "five", "six", "seven", "eight", "nine", "ten"]
            reference = "\n\n".join(
                f"{index}\n00:00:{index - 1:02d},000 --> 00:00:{index:02d},000\n{word}"
                for index, word in enumerate(words, 1)
            ) + "\n"
            final_srt = "\n\n".join(
                f"{index}\n00:00:{index - 1:02d},000 --> 00:00:{index:02d},000\n{word}"
                for index, word in enumerate(words[:9], 1)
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

    def test_m1_uses_slot_collisions_plus_lagged_ticks_and_reports_breakdown(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            summary = "frames= 1000 slotCollisions= 2 staleStamp= 1 earlySlot= 1 slotEvents= 3 laggedTicks= 4"
            _write_run(root, "T1", "G0", log=f"[VideoClock] summary {summary.replace('slotCollisions= 2', 'slotCollisions= 0').replace('staleStamp= 1', 'staleStamp= 0').replace('earlySlot= 1', 'earlySlot= 0').replace('slotEvents= 3', 'slotEvents= 0').replace('laggedTicks= 4', 'laggedTicks= 0')}\n")
            _write_run(root, "T1", "G1", log=f"[VideoClock] summary {summary}\n")
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M1"]["details"]["cases"][0]
            self.assertAlmostEqual(case["details"]["g1Ratio"], 0.006)
            breakdown = case["details"]["g1Breakdown"][0]
            self.assertEqual(breakdown["slotCollisions"], 2)
            self.assertEqual(breakdown["staleStamp"], 1)
            self.assertEqual(breakdown["earlySlot"], 1)
            self.assertEqual(breakdown["laggedEvents"], 1)
            self.assertEqual(breakdown["laggedTicks"], 4)
            self.assertEqual(breakdown["laggedPlusEarly"], 2)

    def test_m1_child_backend_requires_same_scenario_and_obvious_exact_delta(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            def write_summary(group: str, collisions: int, lagged: int) -> None:
                _write_run(
                    root,
                    "T1",
                    group,
                    log=f"[VideoClock] summary frames= 1000 slotCollisions= {collisions} staleStamp= 0 earlySlot= {collisions} slotEvents= {collisions} laggedTicks= {lagged}\n",
                )
            write_summary("G0", 0, 0)
            write_summary("G1", 0, 3)
            write_summary("G2", 0, 2)
            _write_run(root, "T2", "G1", log="[VideoClock] summary frames= 1000 slotCollisions= 0 staleStamp= 0 earlySlot= 0 slotEvents= 0 laggedTicks= 0\n")
            _write_run(root, "T2", "G2", log="[VideoClock] summary frames= 1000 slotCollisions= 0 staleStamp= 0 earlySlot= 0 slotEvents= 0 laggedTicks= 0\n")
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["ChildProcessBackend"]["status"], "insufficient_data")
            self.assertNotIn("T2", " ".join(result["activation"]["ChildProcessBackend"]["evidence"]))

    def test_t4_seh_is_observed_and_requires_user_decision(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T4",
                "G1",
                log="requestAbort stateChanged closeHandle\n",
                faultKind="seh",
                processTerminated=True,
                mp4Finalized=False,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M8"]["details"]["cases"][0]["status"], "observed")
            self.assertEqual(result["activation"]["ChildProcessBackend"]["status"], "needs_user_decision")

    def test_t4_log_substrings_do_not_guess_fault_kind(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T4",
                "G1",
                log="requestAbort stateChanged closeHandle abort hang seh\n",
                processTerminated=True,
                mp4Finalized=False,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M8"]["status"], "insufficient_data")
            self.assertNotEqual(result["activation"]["ChildProcessBackend"]["status"], "needs_user_decision")

    def test_m5_omission_can_fail_without_offline_srt_and_archive_is_yes(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            tokens = ["alpha", "bravo", "charlie", "delta", "echo", "foxtrot", "golf", "hotel", "india", "juliet"]
            reference = "\n\n".join(
                f"{index}\n00:00:{index - 1:02d},000 --> 00:00:{index:02d},000\n{token}"
                for index, token in enumerate(tokens, 1)
            ) + "\n"
            final = "1\n00:00:00,000 --> 00:00:01,000\nalpha\n"
            _write_run(
                root,
                "T2",
                "G1",
                log=_normal_log(),
                srt=final,
                reference=reference,
                durationSec=10,
                referenceOffsetMs=0,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M5"]["details"]["cases"][0]
            self.assertEqual(case["details"]["omission"]["status"], "fail")
            self.assertEqual(case["details"]["cerDelta"]["status"], "insufficient_data")
            self.assertEqual(result["activation"]["WavArchiveSink"]["status"], "yes")

    def test_m5_missing_omission_evidence_keeps_archive_insufficient(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(root, "T2", "G1", log=_normal_log())
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["activation"]["WavArchiveSink"]["status"], "insufficient_data")

    def test_m5_timestamped_reference_is_cut_to_recorded_duration(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            reference = (
                "1\n00:00:00,000 --> 00:00:01,000\nfirst\n\n"
                "2\n00:00:02,000 --> 00:00:03,000\nsecond\n"
            )
            final = "1\n00:00:00,000 --> 00:00:01,000\nfirst\n"
            _write_run(
                root,
                "T2",
                "G1",
                log=_normal_log(),
                srt=final,
                reference=reference,
                durationSec=1,
                referenceOffsetMs=0,
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M5"]["details"]["cases"][0]
            self.assertEqual(case["details"]["omission"]["status"], "pass")

    def test_m9_text_alignment_ignores_extra_cue_split(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            reference = "1\n00:00:00,000 --> 00:00:06,000\nhello world\n"
            output = (
                "1\n00:00:00,000 --> 00:00:01,000\nhello\n\n"
                "2\n00:00:05,000 --> 00:00:06,000\nworld\n"
            )
            _write_run(
                root,
                "T7",
                "G1",
                log=_normal_log(),
                srt=output,
                reference=reference,
                durationSec=3600,
                referenceOffsetMs=0,
                driftMs=[0],
                cueCrossesPause=0,
                pauseFinalLatenciesMs=[500],
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M9"]["status"], "pass")
            self.assertEqual(result["activation"]["ITimelineMapper extension"]["status"], "no")

    def test_m9_without_wall_clock_final_latency_is_insufficient(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T7",
                "G1",
                log=_normal_log(),
                cueStartErrorsMs=[0],
                cueCrossesPause=0,
                pauseIntervalsMs=[{"startMs": 5000, "endMs": 6000}],
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M9"]["details"]["cases"][0]
            self.assertEqual(case["value"]["pauseFinalLatency"]["status"], "insufficient_data")
            self.assertEqual(result["metrics"]["M9"]["status"], "insufficient_data")

    def test_m4_sums_terminal_ticks_for_multiple_jobs(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            log = "\n".join(
                [
                    _tick(1000, received=1000, dropped=100, job=1),
                    _tick(2000, received=1000, dropped=100, state="done", job=1),
                    _tick(3000, received=1000, dropped=0, state="done", job=2),
                ]
            )
            _write_run(root, "T2", "G1", log=log)
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M4"]["details"]["cases"][0]
            self.assertAlmostEqual(case["value"]["ratio"], 0.05)
            self.assertEqual(case["details"]["jobs"], 2)
            self.assertEqual(case["value"]["received16k"], 2000)

    def test_m4_truncated_job_is_insufficient(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            log = "\n".join([
                _tick(1000, received=1000, dropped=100, state="done", job=1),
                _tick(2000, received=1000, dropped=100, job=2),
            ])
            _write_run(root, "T2", "G1", log=log)
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M4"]["status"], "insufficient_data")
            detail = result["metrics"]["M4"]["details"]["cases"][0]["details"]
            self.assertIn("2", detail["runs"][0]["missingTerminalJobs"])

    def test_invalid_rounds_are_excluded_from_metrics(self) -> None:
        for flag in ("timedOut", "killed", "launchFailed"):
            with self.subTest(flag=flag), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                _write_run(root, "T1", "G1", log=_normal_log(), **{flag: True})
                result = evaluate_matrix(load_run_specs(_args(root)))
                self.assertEqual(result["summary"]["validRunCount"], 0)
                self.assertFalse(result["runs"][0]["valid"])
                self.assertEqual(result["runs"][0]["invalidReason"], flag)

    def test_timestamped_autotest_logs_distinguish_pass_fail_and_ntstatus(self) -> None:
        prefix = "2026-12-20 01:23:45.678 "
        pass_log = prefix + "[AutoTest] result= PASS file=record.mp4 bytes=123456\n"
        fail_log = prefix + "[AutoTest] result= FAIL file=record.mp4 bytes=0\n"
        parsed_pass = parse_log_text(pass_log)
        parsed_fail = parse_log_text(fail_log)
        self.assertEqual(parsed_pass["autotest_results"][-1]["verdict"], "PASS")
        self.assertEqual(parsed_fail["autotest_results"][-1]["verdict"], "FAIL")

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            fail_manifest = _write_run(root, "T2", "G1", log=fail_log)
            _remove_process_termination(fail_manifest, 4)
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M8"]["status"], "pass")

            crash_root = root / "crash"
            crash_manifest = _write_run(
                crash_root,
                "T2",
                "G1",
                log=prefix + "[SubRec] process crashed\n",
            )
            _remove_process_termination(crash_manifest, -1073741819)
            crash_result = evaluate_matrix(load_run_specs(_args(crash_root)))
            self.assertEqual(crash_result["metrics"]["M8"]["status"], "fail")

    def test_t7_reference_mapping_handles_three_and_ten_pauses_and_offset(self) -> None:
        for pause_count in (3, 10):
            with self.subTest(pause_count=pause_count), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                pauses = []
                reference_cues: list[tuple[int, int, str]] = []
                output_cues: list[tuple[int, int, str]] = []
                accumulated_wall = 0
                for index in range(pause_count):
                    pause_start = 5_000 + index * 6_000
                    wall_duration = 700 + index * 37
                    pauses.append(
                        {
                            "startMs": pause_start,
                            "endMs": pause_start,
                            "startWallMs": 10_000 + accumulated_wall,
                            "endWallMs": 10_000 + accumulated_wall + wall_duration,
                            "wallDurationMs": wall_duration,
                        }
                    )
                    before_media = pause_start - 1_000
                    before_reference = before_media + 300 + accumulated_wall
                    reference_cues.append((before_reference, before_reference + 400, f"before {index}"))
                    output_cues.append((before_media, before_media + 400, f"before {index}"))

                    inside_reference = pause_start + 300 + accumulated_wall
                    reference_cues.append((inside_reference, inside_reference + 200, f"paused {index}"))

                    after_media = pause_start + 2_000
                    after_reference = after_media + 300 + accumulated_wall + wall_duration
                    reference_cues.append((after_reference, after_reference + 400, f"after {index}"))
                    output_cues.append((after_media, after_media + 400, f"after {index}"))
                    accumulated_wall += wall_duration

                output = _srt_cues(output_cues)
                reference = _srt_cues(reference_cues)
                _write_run(
                    root,
                    "T7",
                    "G1",
                    log=_normal_log(),
                    srt=output,
                    reference=reference,
                    durationSec=3600,
                    pauseIntervalsMs=pauses,
                    cueCrossesPause=0,
                    pauseFinalLatenciesMs=[100],
                    driftMs=[0],
                )
                result = evaluate_matrix(load_run_specs(_args(root)))
                case = result["metrics"]["M9"]["details"]["cases"][0]
                mapping = case["value"]["referenceMapping"]
                self.assertEqual(case["value"]["cueTiming"]["status"], "pass")
                self.assertEqual(mapping["estimatedOffsetMs"], 300.0)
                self.assertEqual(mapping["droppedReferenceCuesDuringPause"], pause_count)
                self.assertEqual(result["activation"]["ITimelineMapper extension"]["status"], "no")

    def test_t7_reference_offset_beyond_first_pause_is_estimated_in_both_directions(self) -> None:
        pauses = [
            {
                "startMs": 109_000,
                "endMs": 109_000,
                "startWallMs": 10_000,
                "endWallMs": 11_000,
                "wallDurationMs": 1_000,
            }
        ]
        for offset_ms in (120_000, -120_000):
            with self.subTest(offset_ms=offset_ms), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                output, reference = _offset_t7_cues(offset_ms, pauses)
                _write_run(
                    root,
                    "T7",
                    "G1",
                    log=_normal_log(),
                    srt=output,
                    reference=reference,
                    durationSec=3600,
                    pauseIntervalsMs=pauses,
                    plannedPauseMsList=[1000],
                    cueCrossesPause=0,
                    pauseFinalLatenciesMs=[100],
                    driftMs=[0],
                )
                result = evaluate_matrix(load_run_specs(_args(root)))
                case = result["metrics"]["M9"]["details"]["cases"][0]
                mapping = case["value"]["referenceMapping"]
                self.assertEqual(case["value"]["cueTiming"]["status"], "pass")
                self.assertAlmostEqual(mapping["estimatedOffsetMs"], offset_ms, delta=1)
                self.assertGreaterEqual(mapping["offsetSamples"], 3)
                self.assertNotEqual(result["activation"]["ITimelineMapper extension"]["status"], "yes")

    def test_t7_pause_residuals_are_not_absorbed_into_reference_offset(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            pauses = []
            reference_cues: list[tuple[int, int, str]] = []
            output_cues: list[tuple[int, int, str]] = []
            accumulated_wall = 0
            for index in range(10):
                pause_start = 5_000 + index * 7_000
                wall_duration = 500
                pauses.append(
                    {
                        "startMs": pause_start,
                        "endMs": pause_start,
                        "startWallMs": 10_000 + accumulated_wall,
                        "endWallMs": 10_000 + accumulated_wall + wall_duration,
                        "wallDurationMs": wall_duration,
                    }
                )
                if index == 0:
                    for prefix_index, prefix_begin in enumerate((500, 1_500, 2_500)):
                        text = f"prefix {prefix_index}"
                        reference_cues.append((prefix_begin, prefix_begin + 300, text))
                        output_cues.append((prefix_begin, prefix_begin + 300, text))

                before_media = pause_start - 1_000
                before_residual = index * 5
                before_reference = before_media + accumulated_wall
                text = f"before {index}"
                reference_cues.append((before_reference, before_reference + 300, text))
                output_cues.append((before_media + before_residual, before_media + before_residual + 300, text))

                after_media = pause_start + 2_000
                after_reference = after_media + accumulated_wall + wall_duration
                text = f"after {index}"
                reference_cues.append((after_reference, after_reference + 300, text))
                output_residual = (index + 1) * 5
                output_cues.append((after_media + output_residual, after_media + output_residual + 300, text))
                accumulated_wall += wall_duration

            _write_run(
                root,
                "T7",
                "G1",
                log=_normal_log(),
                srt=_srt_cues(output_cues),
                reference=_srt_cues(reference_cues),
                durationSec=1200,
                pauseIntervalsMs=pauses,
                plannedPauseMsList=[500] * 10,
                cueCrossesPause=0,
                pauseFinalLatenciesMs=[100],
                driftMs=[0],
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M9"]["details"]["cases"][0]
            mapping = case["value"]["referenceMapping"]
            self.assertEqual(mapping["offsetSource"], "prefix")
            self.assertAlmostEqual(mapping["estimatedOffsetMs"], 0.0, delta=1)
            self.assertGreaterEqual(mapping["offsetSamples"], 3)
            self.assertEqual(case["value"]["cueTiming"]["status"], "fail")
            self.assertAlmostEqual(case["value"]["maxCueStartErrorMs"], 50.0, delta=1)
            self.assertEqual(result["metrics"]["M9"]["status"], "fail")
            self.assertEqual(result["activation"]["ITimelineMapper extension"]["status"], "yes")

    def test_m9_mapping_incomplete_does_not_mask_pause_crossing_fail(self) -> None:
        pauses = [
            {
                "startMs": 5_000,
                "endMs": 6_000,
                "startWallMs": 10_000,
                "endWallMs": 11_000,
                "wallDurationMs": 1_000,
            },
            {
                "startMs": 10_000,
                "endMs": 11_000,
                "startWallMs": 11_000,
                "endWallMs": 12_000,
                "wallDurationMs": 1_000,
            },
            {
                "startMs": 15_000,
                "endMs": 16_000,
                "startWallMs": 12_000,
                "endWallMs": 13_000,
                "wallDurationMs": 1_000,
            },
        ]
        crossing_srt = _srt_cues(
            [
                (4_500, 5_500, "cross 1"),
                (9_500, 10_500, "cross 2"),
                (14_500, 15_500, "cross 3"),
            ]
        )
        one_cue = "1\n00:00:00,000 --> 00:00:01,000\nonly cue\n"

        with self.subTest("cross-round"), tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T7",
                "G1",
                run_number=1,
                log=_normal_log(),
                srt=crossing_srt,
                durationSec=1200,
                pauseIntervalsMs=pauses,
                plannedPauseMsList=[1_000] * 3,
                pauseFinalLatenciesMs=[100],
            )
            _write_run(
                root,
                "T7",
                "G1",
                run_number=2,
                log=_normal_log(),
                srt=one_cue,
                reference=one_cue,
                durationSec=1200,
                cueCrossesPause=0,
                pauseFinalLatenciesMs=[100],
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            cases = result["metrics"]["M9"]["details"]["cases"]
            crossing_case = next(case for case in cases if case.get("details", {}).get("run", "").endswith("run01"))
            incomplete_case = next(case for case in cases if case.get("details", {}).get("run", "").endswith("run02"))
            self.assertEqual(crossing_case["status"], "fail")
            self.assertEqual(crossing_case["value"]["pauseCrossing"]["status"], "fail")
            self.assertEqual(incomplete_case["status"], "insufficient_data")
            self.assertEqual(incomplete_case["reason"], "cannot estimate reference offset")
            self.assertEqual(result["metrics"]["M9"]["status"], "fail")
            self.assertEqual(result["activation"]["ITimelineMapper extension"]["status"], "yes")

        with self.subTest("same-round"), tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T7",
                "G1",
                log=_normal_log(),
                srt=crossing_srt,
                reference=one_cue,
                durationSec=1200,
                pauseIntervalsMs=pauses,
                plannedPauseMsList=[1_000] * 3,
                pauseFinalLatenciesMs=[100],
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M9"]["details"]["cases"][0]
            self.assertEqual(case["status"], "fail")
            self.assertEqual(case["reason"], "cannot estimate reference offset")
            self.assertEqual(case["value"]["cueTiming"]["status"], "insufficient_data")
            self.assertEqual(case["value"]["pauseCrossing"]["status"], "fail")
            self.assertEqual(result["metrics"]["M9"]["status"], "fail")
            self.assertEqual(result["activation"]["ITimelineMapper extension"]["status"], "yes")

    def test_t7_pause_mapping_with_missing_wall_clock_is_insufficient(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            _write_run(
                root,
                "T7",
                "G1",
                log=_normal_log(),
                cueStartErrorsMs=[0],
                cueCrossesPause=0,
                pauseFinalLatenciesMs=[100],
                pauseIntervalsMs=[{"startMs": 109_000, "endMs": 109_000}],
                plannedPauseMsList=[1000],
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M9"]["details"]["cases"][0]
            self.assertEqual(result["metrics"]["M9"]["status"], "insufficient_data")
            self.assertEqual(case["reason"], "pause mapping evidence incomplete")
            self.assertNotEqual(result["activation"]["ITimelineMapper extension"]["status"], "yes")

    def test_t7_reference_offset_with_too_few_samples_is_insufficient(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            one_cue = "1\n00:00:00,000 --> 00:00:01,000\nonly cue\n"
            _write_run(
                root,
                "T7",
                "G1",
                log=_normal_log(),
                srt=one_cue,
                reference=one_cue,
                durationSec=3600,
                cueCrossesPause=0,
                pauseFinalLatenciesMs=[100],
                driftMs=[0],
            )
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M9"]["details"]["cases"][0]
            mapping = case["value"]["referenceMapping"]
            self.assertEqual(result["metrics"]["M9"]["status"], "insufficient_data")
            self.assertEqual(case["reason"], "cannot estimate reference offset")
            self.assertNotEqual(mapping["estimatedOffsetMs"], 0.0)
            self.assertLess(mapping["offsetSamples"], 3)
            self.assertNotEqual(result["activation"]["ITimelineMapper extension"]["status"], "yes")

    def test_plain_text_reference_without_safe_duration_is_insufficient(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest_path = _write_run(
                root,
                "T2",
                "G1",
                log=_normal_log(),
                srt=SRT_HELLO,
                reference="one sentence\ntwo sentence\n",
                durationSec=1800,
            )
            self.assertTrue(manifest_path.is_file())
            result = evaluate_matrix(load_run_specs(_args(root)))
            case = result["metrics"]["M5"]["details"]["cases"][0]
            self.assertEqual(case["details"]["omission"]["status"], "insufficient_data")
            self.assertIn("reference lacks timestamps", case["details"]["omission"]["reason"])
            self.assertEqual(result["activation"]["WavArchiveSink"]["status"], "insufficient_data")

    def test_webvtt_reference_timestamps_are_parsed(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            run_dir = root / "T2" / "G1" / "run01"
            run_dir.mkdir(parents=True)
            reference_path = run_dir / "reference.vtt"
            reference_path.write_text(
                "WEBVTT\n\n00:00.000 --> 00:01.000\nhello\n", encoding="utf-8"
            )
            from obs_gap_eval import parse_srt

            self.assertEqual(parse_srt(reference_path)[0]["text"], "hello")

    def test_ntstatus_and_autotest_verdict_exit_codes(self) -> None:
        for exit_code in (2, 4, 5, 7):
            with self.subTest(exit_code=exit_code), tempfile.TemporaryDirectory() as temporary:
                root = Path(temporary)
                manifest_path = _write_run(
                    root,
                    "T2",
                    "G1",
                    log="2026-12-20 01:23:45.678 [AutoTest] result= FAIL file=record.mp4 bytes=0\n",
                )
                _remove_process_termination(manifest_path, exit_code)
                result = evaluate_matrix(load_run_specs(_args(root)))
                self.assertEqual(result["metrics"]["M8"]["status"], "pass")

        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            manifest_path = _write_run(root, "T2", "G1", log="")
            _remove_process_termination(manifest_path, -1073741819)
            result = evaluate_matrix(load_run_specs(_args(root)))
            self.assertEqual(result["metrics"]["M8"]["details"]["cases"][0]["value"]["processTerminated"], True)



def _args(root: Path):
    return type("Args", (), {
        "root": str(root), "input": None, "manifest": None, "log": None, "srt": None,
        "reference": None, "offline_srt": None, "memory_csv": None, "scenario": None,
        "group": None, "reference_inline": None, "fps": None, "max_lag_ms": 8000,
    })()


if __name__ == "__main__":
    unittest.main()
