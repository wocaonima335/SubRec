#!/usr/bin/env python3
"""Offline evaluator for the P6 OBS shortfall matrix.

The evaluator deliberately uses only the Python standard library.  A matrix
directory contains one manifest.json per run; explicit --log/--srt/... inputs
are also accepted for a single run.  Missing measurements are reported as
insufficient_data and never converted into a pass.
"""

from __future__ import annotations

import argparse
import csv
import difflib
import json
import math
import re
import sys
import unicodedata
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable, Mapping, Sequence


SCENARIOS = tuple(f"T{index}" for index in range(1, 9))
GROUPS = ("G0", "G1", "G2")
PRIMARY_GROUP = "G1"
OBS_TICK_FIELDS = (
    "utcMs",
    "job",
    "state",
    "lagSec",
    "rtfEwma",
    "received16k",
    "fed16k",
    "backlogSamples48k",
    "splices",
    "lagDropEvents",
    "lagDroppedSamples16k",
    "tapEmergencyDrops",
    "tapMaxPushNs",
    "tapDroppedBlocks",
    "tapPushed",
)
_KV_RE = re.compile(
    r"(?<![A-Za-z0-9_])([A-Za-z][A-Za-z0-9_]*)\s*=\s*(?:\"([^\"]*)\"|'([^']*)'|([^\s]+))"
)
_SRT_TIME_RE = re.compile(
    r"(?:(?P<h>\d{1,3}):)?(?P<m>\d{2}):(?P<s>\d{2})[,.](?P<ms>\d{3})\s*-->\s*"
    r"(?:(?P<h2>\d{1,3}):)?(?P<m2>\d{2}):(?P<s2>\d{2})[,.](?P<ms2>\d{3})"
)
_NUMBER_RE = re.compile(r"[-+]?\d+(?:\.\d+)?(?:[eE][-+]?\d+)?")
_AUTOTEST_RESULT_RE = re.compile(
    r"\[AutoTest\][^\r\n]*?\bresult\s*=\s*(PASS|FAIL)\b", re.IGNORECASE
)
_AUTOTEST_BYTES_RE = re.compile(
    r"\[AutoTest\][^\r\n]*?\bresult=\s*\S+\s+file=[^\r\n]*?\s+bytes=\s*(-?\d+)", re.IGNORECASE
)


class InputError(Exception):
    """An invalid command-line input, distinct from missing measurements."""


def _split_values(values: Iterable[str] | None) -> list[str]:
    result: list[str] = []
    for value in values or ():
        result.extend(part.strip() for part in str(value).split(",") if part.strip())
    return result


def _read_text(path: Path | None) -> str:
    if path is None or not path.is_file():
        return ""
    try:
        return path.read_text(encoding="utf-8-sig", errors="replace")
    except OSError:
        return ""


def _as_number(value: Any) -> float | None:
    if value is None or isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        number = float(value)
        return number if math.isfinite(number) else None
    match = _NUMBER_RE.search(str(value).replace(",", ""))
    if not match:
        return None
    try:
        number = float(match.group(0))
    except ValueError:
        return None
    return number if math.isfinite(number) else None


def _as_int(value: Any) -> int | None:
    number = _as_number(value)
    return None if number is None else int(number)


def _as_bool(value: Any) -> bool | None:
    if isinstance(value, bool):
        return value
    if value is None:
        return None
    text = str(value).strip().casefold()
    if text in {"1", "true", "yes", "y", "on", "ok", "pass", "passed"}:
        return True
    if text in {"0", "false", "no", "n", "off", "fail", "failed"}:
        return False
    return None


def _kv_pairs(line: str) -> dict[str, str]:
    result: dict[str, str] = {}
    for match in _KV_RE.finditer(line):
        result[match.group(1)] = next(
            (value for value in match.groups()[1:] if value is not None), ""
        )
    return result


def _has_word(line: str, word: str) -> bool:
    return re.search(rf"\b{re.escape(word)}\b", line, re.IGNORECASE) is not None


def parse_log_text(text: str) -> dict[str, Any]:
    """Parse the real Qt log forms used by the OBS and recorder paths."""

    result: dict[str, Any] = {
        "ticks": [],
        "video_events": [],
        "video_summaries": [],
        "video_frames": [],
        "tap_stats": [],
        "drops": [],
        "failures": [],
        "autotest": [],
        "autotest_verdict": None,
        "autotest_bytes": None,
        "autotest_results": [],
        "pause_events": [],
        "final_events": [],
        "raw_lines": 0,
        "on_failed": False,
        "on_failed_seen": False,
        "terminated": False,
    }
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        result["raw_lines"] += 1
        fields = _kv_pairs(line)

        if "[VideoClock]" in line and _has_word(line, "slot_event"):
            event = dict(fields)
            event["kind"] = fields.get("kind", "").casefold()
            result["video_events"].append(event)
        if "[VideoClock]" in line and _has_word(line, "summary"):
            summary = dict(fields)
            result["video_summaries"].append(summary)
            frames = _as_int(fields.get("frames"))
            if frames is not None:
                result["video_frames"].append(frames)

        if "[SubDiag:obs]" in line:
            if re.search(r"\btick\b", line, re.IGNORECASE):
                result["ticks"].append(dict(fields))
            if _has_word(line, "dropped") or _has_word(line, "gap"):
                event = dict(fields)
                event["kind"] = "gap" if _has_word(line, "gap") else "dropped"
                result["drops"].append(event)
            if "code" in fields:
                failure = dict(fields)
                failure["line"] = line
                result["failures"].append(failure)

        if "[SubtitleTap]" in line or "[AudioTap]" in line:
            if any(key in fields for key in ("dropped", "droppedBlocks", "maxPushNs", "splices")):
                result["tap_stats"].append(dict(fields))

        if "[SubDiag:autotest]" in line:
            result["autotest"].append(dict(fields))
            if "code" in fields:
                failure = dict(fields)
                failure["line"] = line
                result["failures"].append(failure)

        verdict = _AUTOTEST_RESULT_RE.search(line)
        if verdict:
            result["autotest_verdict"] = verdict.group(1).upper()
            result["autotest_results"].append(
                {"verdict": result["autotest_verdict"], "line": line}
            )
            recording = _AUTOTEST_BYTES_RE.search(line)
            result["autotest_bytes"] = int(recording.group(1)) if recording else None

        pause_match = re.search(
            r"\[AutoTest\]\s+(pause|resume)\s+(\d+)\s+at\s+mediaUs/wall\s+(-?\d+)\s+(-?\d+)",
            line,
            re.IGNORECASE,
        )
        if pause_match:
            result["pause_events"].append(
                {
                    "kind": pause_match.group(1).casefold(),
                    "cycle": int(pause_match.group(2)),
                    "mediaUs": int(pause_match.group(3)),
                    "wallUs": int(pause_match.group(4)),
                }
            )

        if "[SubDiag:obs]" in line and (
            _has_word(line, "final") or fields.get("event", "").casefold() == "final"
        ):
            wall_ms = _as_number(fields.get("wallMs", fields.get("utcMs")))
            wall_us = _as_number(fields.get("wallUs"))
            if wall_ms is not None or wall_us is not None:
                result["final_events"].append({"wallMs": wall_ms, "wallUs": wall_us, "fields": dict(fields)})

        lower = line.casefold()
        if "onfailed" in lower or "on_failed" in lower:
            result["on_failed_seen"] = True
            on_failed_value = next(
                (
                    value
                    for key, value in fields.items()
                    if str(key).casefold() in {"onfailed", "on_failed"}
                ),
                None,
            )
            result["on_failed"] = True if on_failed_value is None else bool(_as_bool(on_failed_value))
        if any(token in lower for token in ("process terminated", "process crashed", "qprocess crashed")):
            result["terminated"] = True

    return result


def parse_log(path: Path | None) -> dict[str, Any]:
    return parse_log_text(_read_text(path))


def _timestamp_ms(hours: str | None, minutes: str, seconds: str, millis: str) -> int:
    return (
        int(hours or 0) * 3_600_000
        + int(minutes) * 60_000
        + int(seconds) * 1_000
        + int(millis)
    )


def parse_srt_text(text: str) -> list[dict[str, Any]]:
    """Parse SRT/WebVTT-like cues without depending on an external package."""

    lines = text.replace("\r\n", "\n").replace("\r", "\n").split("\n")
    cues: list[dict[str, Any]] = []
    index = 0
    while index < len(lines):
        match = _SRT_TIME_RE.search(lines[index])
        if not match:
            index += 1
            continue
        body: list[str] = []
        index += 1
        while index < len(lines) and lines[index].strip():
            body.append(lines[index].strip())
            index += 1
        cues.append(
            {
                "begin_ms": _timestamp_ms(match.group("h"), match.group("m"), match.group("s"), match.group("ms")),
                "end_ms": _timestamp_ms(match.group("h2"), match.group("m2"), match.group("s2"), match.group("ms2")),
                "text": " ".join(body),
            }
        )
        index += 1
    return cues


def parse_srt(path: Path | None) -> list[dict[str, Any]]:
    return parse_srt_text(_read_text(path))


def _normalise_text(text: str) -> str:
    text = unicodedata.normalize("NFKC", text).casefold()
    return "".join(character for character in text if character.isalnum())


def _reference_items(path: Path | None, inline: Any = None) -> list[str]:
    if inline is not None:
        if isinstance(inline, list):
            return [str(item) for item in inline if str(item).strip()]
        return [line.strip() for line in str(inline).splitlines() if line.strip()]
    if path is None or not path.is_file():
        return []
    text = _read_text(path)
    return [line.strip() for line in text.splitlines() if line.strip()]


def _edit_distance(left: str, right: str) -> int:
    if left == right:
        return 0
    if not left:
        return len(right)
    if not right:
        return len(left)
    if len(left) < len(right):
        left, right = right, left
    previous = list(range(len(right) + 1))
    for left_index, left_char in enumerate(left, 1):
        current = [left_index]
        for right_index, right_char in enumerate(right, 1):
            current.append(
                min(
                    current[-1] + 1,
                    previous[right_index] + 1,
                    previous[right_index - 1] + (left_char != right_char),
                )
            )
        previous = current
    return previous[-1]


def _distance_ratio(left: str, right: str) -> float:
    if not left and not right:
        return 0.0
    if len(left) * len(right) <= 4_000_000:
        return _edit_distance(left, right) / max(len(left), len(right), 1)
    return 1.0 - difflib.SequenceMatcher(None, left, right, autojunk=False).ratio()


def _percentile(values: Sequence[float], percentile: float) -> float | None:
    if not values:
        return None
    ordered = sorted(float(value) for value in values)
    if len(ordered) == 1:
        return ordered[0]
    position = (len(ordered) - 1) * percentile / 100.0
    lower = math.floor(position)
    upper = math.ceil(position)
    if lower == upper:
        return ordered[lower]
    return ordered[lower] + (ordered[upper] - ordered[lower]) * (position - lower)


def _metric(status: str, value: Any = None, threshold: Any = None, reason: str = "", **details: Any) -> dict[str, Any]:
    result: dict[str, Any] = {"status": status, "value": value, "threshold": threshold}
    if reason:
        result["reason"] = reason
    if details:
        result["details"] = details
    return result


def _combine(metrics: Sequence[dict[str, Any]], reason: str = "") -> dict[str, Any]:
    if not metrics:
        return _metric("insufficient_data", reason=reason or "no applicable measurements")
    statuses = [metric.get("status") for metric in metrics]
    if "fail" in statuses:
        status = "fail"
    elif "insufficient_data" in statuses:
        status = "insufficient_data"
    elif all(item in {"pass", "not_applicable"} for item in statuses):
        status = "pass"
    else:
        status = "insufficient_data"
    values = [item.get("value") for item in metrics]
    thresholds = [item.get("threshold") for item in metrics]
    result = _metric(
        status,
        values[0] if len(values) == 1 else values,
        thresholds[0] if len(thresholds) == 1 else thresholds,
        reason,
    )
    result["details"] = {"cases": list(metrics)}
    return result


def _manifest_value(manifest: Mapping[str, Any], *keys: str) -> Any:
    metadata = manifest.get("metadata")
    containers: list[Mapping[str, Any]] = [manifest]
    if isinstance(metadata, Mapping):
        containers.append(metadata)
    wanted = {key.casefold() for key in keys}
    for container in containers:
        for key, value in container.items():
            if str(key).casefold() in wanted:
                return value
    return None


def _artifact_map(manifest: Mapping[str, Any]) -> dict[str, Any]:
    result: dict[str, Any] = {}
    paths = manifest.get("paths")
    if isinstance(paths, Mapping):
        result.update({str(key).casefold(): value for key, value in paths.items()})
    for key, value in manifest.items():
        if key in {"paths", "metadata", "artifacts", "schema"}:
            continue
        if isinstance(value, (str, Path)):
            result.setdefault(str(key).casefold(), value)
    artifacts = manifest.get("artifacts")
    if isinstance(artifacts, list):
        for artifact in artifacts:
            if not isinstance(artifact, Mapping):
                continue
            kind = artifact.get("kind") or artifact.get("type") or artifact.get("name")
            path = artifact.get("path") or artifact.get("relativePath")
            if kind and path:
                result[str(kind).casefold()] = path
    return result


def _artifact_value(paths: Mapping[str, Any], *keys: str) -> Any:
    aliases = {key.casefold() for key in keys}
    for key, value in paths.items():
        key_text = str(key).casefold()
        if key_text in aliases:
            return value.get("path") if isinstance(value, Mapping) else value
    return None


@dataclass
class RunSpec:
    scenario: str
    group: str
    run: int
    root: Path
    manifest_path: Path | None = None
    manifest: dict[str, Any] = field(default_factory=dict)
    log_path: Path | None = None
    srt_path: Path | None = None
    reference_path: Path | None = None
    offline_srt_path: Path | None = None
    memory_path: Path | None = None
    reference_inline: Any = None

    @property
    def key(self) -> str:
        return f"{self.scenario}/{self.group}/run{self.run:02d}"


@dataclass(frozen=True)
class VideoEventRatio:
    count: int
    frames: int
    source: str
    exact: bool
    slot_collisions: int | None = None
    stale_stamp: int | None = None
    early_slot: int | None = None
    slot_events: int | None = None
    lagged_events: int | None = None
    lagged_ticks: int | None = None


def _resolve_artifact(base: Path, value: Any) -> Path | None:
    if not isinstance(value, (str, Path)):
        return None
    path = Path(str(value))
    return path if path.is_absolute() else base / path


def _run_from_manifest(path: Path, manifest: Mapping[str, Any], inherited: Mapping[str, Any] | None = None) -> RunSpec:
    combined = dict(inherited or {})
    combined.update(manifest)
    base = path.parent
    paths = _artifact_map(combined)
    scenario = str(_manifest_value(combined, "scenario", "testScenario") or "").upper()
    group = str(_manifest_value(combined, "group", "testGroup") or "").upper()
    run_number = _as_int(_manifest_value(combined, "run", "runNumber")) or 1
    if not scenario:
        scenario = next((part.upper() for part in path.parts if part.upper() in SCENARIOS), "T1")
    if not group:
        group = next((part.upper() for part in path.parts if part.upper() in GROUPS), PRIMARY_GROUP)
    return RunSpec(
        scenario=scenario,
        group=group,
        run=run_number,
        root=base,
        manifest_path=path,
        manifest=dict(combined),
        log_path=_resolve_artifact(
            base, _artifact_value(paths, "log", "logFile", "log_file", "subrecLog", "subrec_log", "subrec.log")
        ),
        srt_path=_resolve_artifact(
            base, _artifact_value(paths, "srt", "subtitle", "subtitleSrt", "finalSrt", "final_srt")
        ),
        reference_path=_resolve_artifact(
            base,
            _artifact_value(paths, "reference", "referenceText", "reference_text", "referenceSrt"),
        ),
        offline_srt_path=_resolve_artifact(
            base,
            _artifact_value(paths, "offlineSrt", "offline_srt", "offline", "offlineFullSrt", "fullSrt"),
        ),
        memory_path=_resolve_artifact(
            base,
            _artifact_value(paths, "memoryCsv", "memory_csv", "memory", "privateBytesCsv", "memorySample"),
        ),
        reference_inline=_manifest_value(combined, "referenceTextInline", "reference_text_inline", "referenceLines"),
    )


def _load_manifest(path: Path) -> list[RunSpec]:
    try:
        data = json.loads(_read_text(path))
    except json.JSONDecodeError as error:
        raise InputError(f"invalid manifest JSON: {path}: {error}") from error
    if not isinstance(data, Mapping):
        raise InputError(f"manifest must be an object: {path}")
    runs = data.get("runs")
    if isinstance(runs, list):
        result: list[RunSpec] = []
        inherited = {key: value for key, value in data.items() if key != "runs"}
        for item in runs:
            if isinstance(item, Mapping):
                result.append(_run_from_manifest(path, item, inherited))
        return result
    return [_run_from_manifest(path, data)]


def _discover_manifests(root: Path) -> list[Path]:
    if root.is_file():
        return [root] if root.name.casefold() == "manifest.json" else []
    if not root.is_dir():
        return []
    return sorted(
        path for path in root.rglob("manifest.json")
        if not any(re.match(r"run\d+\.prev-", part, re.IGNORECASE) for part in path.relative_to(root).parts)
    )


def load_run_specs(args: argparse.Namespace) -> list[RunSpec]:
    manifest_inputs = [Path(path) for path in (args.manifest or [])]
    root_value = args.root or args.input
    if root_value:
        root = Path(root_value)
        if root.is_file() and root.name.casefold() == "manifest.json":
            manifest_inputs.append(root)
        elif root.is_dir():
            manifest_inputs.extend(_discover_manifests(root))
        elif not manifest_inputs:
            raise InputError(f"matrix input does not exist: {root}")

    specs: list[RunSpec] = []
    for manifest in dict.fromkeys(manifest_inputs):
        if not manifest.is_file():
            raise InputError(f"manifest does not exist: {manifest}")
        specs.extend(_load_manifest(manifest))

    explicit_logs = [Path(path) for path in (args.log or [])]
    if explicit_logs:
        scenarios = _split_values(args.scenario) or ["T1"]
        groups = _split_values(args.group) or [PRIMARY_GROUP]
        if len(scenarios) not in (1, len(explicit_logs)) or len(groups) not in (1, len(explicit_logs)):
            raise InputError("explicit --log scenario/group lists must have one item or one item per log")
        srt = [Path(path) for path in (args.srt or [])]
        refs = [Path(path) for path in (args.reference or [])]
        offline = [Path(path) for path in (args.offline_srt or [])]
        memory = [Path(path) for path in (args.memory_csv or [])]
        for index, log_path in enumerate(explicit_logs, 1):
            if not log_path.is_file():
                raise InputError(f"log does not exist: {log_path}")
            scenario = scenarios[index - 1 if len(scenarios) > 1 else 0].upper()
            group = groups[index - 1 if len(groups) > 1 else 0].upper()
            specs.append(
                RunSpec(
                    scenario=scenario,
                    group=group,
                    run=index,
                    root=log_path.parent,
                    log_path=log_path,
                    srt_path=srt[index - 1] if index <= len(srt) else None,
                    reference_path=refs[index - 1] if index <= len(refs) else None,
                    offline_srt_path=offline[index - 1] if index <= len(offline) else None,
                    memory_path=memory[index - 1] if index <= len(memory) else None,
                    reference_inline=args.reference_inline,
                    manifest={
                        "scenario": scenario,
                        "group": group,
                        "run": index,
                        "fps": args.fps,
                        "maxLagMs": args.max_lag_ms,
                    },
                )
            )
    elif not specs:
        raise InputError("provide a matrix directory/manifest or at least one --log")

    wanted_scenarios = {value.upper() for value in _split_values(args.scenario)}
    wanted_groups = {value.upper() for value in _split_values(args.group)}
    if wanted_scenarios:
        specs = [spec for spec in specs if spec.scenario.upper() in wanted_scenarios]
    if wanted_groups:
        specs = [spec for spec in specs if spec.group.upper() in wanted_groups]
    if not specs:
        raise InputError("scenario/group filter selected no runs")
    return sorted(specs, key=lambda spec: (spec.scenario, spec.group, spec.run, str(spec.root)))


def _run_metadata(run: RunSpec, *keys: str) -> Any:
    return _manifest_value(run.manifest, *keys)


def _invalid_reason(run: RunSpec) -> str | None:
    for key, reason in (
        ("launchFailed", "launchFailed"),
        ("timedOut", "timedOut"),
        ("killed", "killed"),
    ):
        if _as_bool(_run_metadata(run, key)) is True:
            return reason
    return None


def _is_valid_run(run: RunSpec) -> bool:
    return _invalid_reason(run) is None


def _load_memory_csv(path: Path | None) -> list[dict[str, float]]:
    if path is None or not path.is_file():
        return []
    text = _read_text(path)
    if not text.strip():
        return []
    sample = text[:4096]
    try:
        dialect = csv.Sniffer().sniff(sample, delimiters=",;\t")
    except csv.Error:
        dialect = csv.excel
    rows: list[dict[str, float]] = []
    reader = csv.DictReader(text.splitlines(), dialect=dialect)
    for row in reader:
        parsed: dict[str, float] = {}
        for key, value in row.items():
            if key is None:
                continue
            number = _as_number(value)
            if number is None:
                continue
            key_text = key.strip().casefold().replace(" ", "_")
            multiplier = 1.0
            if key_text.endswith("_kb") or key_text.endswith("_kib"):
                multiplier = 1024.0
            elif key_text.endswith("_mb") or key_text.endswith("_mib"):
                multiplier = 1024.0**2
            elif key_text.endswith("_gb") or key_text.endswith("_gib"):
                multiplier = 1024.0**3
            parsed[key_text] = number * multiplier
        if parsed:
            rows.append(parsed)
    return rows


def _memory_value(row: Mapping[str, float], candidates: Sequence[str]) -> float | None:
    for candidate in candidates:
        if candidate in row:
            return row[candidate]
    for key, value in row.items():
        if any(candidate in key for candidate in candidates):
            return value
    return None


def _memory_metrics(run: RunSpec) -> dict[str, Any] | None:
    rows = _load_memory_csv(run.memory_path)
    if not rows:
        return None
    private = [
        value
        for row in rows
        for value in [_memory_value(row, ("private_bytes", "privatebytes", "private", "working_set"))]
        if value is not None
    ]
    asr_increment = [
        value
        for row in rows
        for value in [
            _memory_value(
                row,
                ("asr_increment_bytes", "asr_delta_bytes", "asr_private_bytes", "asr_bytes", "asr_increment"),
            )
        ]
        if value is not None
    ]
    if not private and not asr_increment:
        return None
    baseline = private[0] if private else 0.0
    growth = (private[-1] - baseline) if private else None
    peak = max(asr_increment) if asr_increment else None
    return {"privateGrowthBytes": growth, "asrPeakBytes": peak, "samples": len(rows)}


def _run_duration_seconds(run: RunSpec) -> float | None:
    duration = _as_number(_run_metadata(run, "durationSec", "duration"))
    if duration is not None:
        return duration
    started = _run_metadata(run, "startedUtc", "started")
    ended = _run_metadata(run, "endedUtc", "ended")
    if not started or not ended:
        return None
    try:
        from datetime import datetime

        start_value = datetime.fromisoformat(str(started).replace("Z", "+00:00"))
        end_value = datetime.fromisoformat(str(ended).replace("Z", "+00:00"))
        return max(0.0, (end_value - start_value).total_seconds())
    except (TypeError, ValueError):
        return None


def _recorded_duration_ms(run: RunSpec) -> float | None:
    recorded = _as_number(_run_metadata(run, "recordedMs", "recorded_ms"))
    if recorded is not None and recorded >= 0:
        return recorded
    duration = _as_number(_run_metadata(run, "durationSec", "duration"))
    if duration is not None and duration >= 0:
        return duration * 1000.0
    return None


def _reference_duration_ms(run: RunSpec) -> float | None:
    duration_ms = _as_number(_run_metadata(run, "referenceDurationMs", "reference_duration_ms"))
    if duration_ms is not None and duration_ms >= 0:
        return duration_ms
    duration_sec = _as_number(_run_metadata(run, "referenceDurationSec", "reference_duration_sec"))
    if duration_sec is not None and duration_sec >= 0:
        return duration_sec * 1000.0
    return None


def _final_tick(log: Mapping[str, Any]) -> Mapping[str, str] | None:
    ticks = log.get("ticks") or []
    if not ticks:
        return None
    return max(ticks, key=lambda tick: _as_int(tick.get("utcMs")) or 0)


def _job_final_ticks(run: RunSpec) -> tuple[list[tuple[str, Mapping[str, str]]], list[str]]:
    ticks = list(run._parsed_log.get("ticks") or [])
    if not ticks:
        return [], []
    grouped: dict[str, list[Mapping[str, str]]] = {}
    for tick in ticks:
        job = str(tick.get("job", "")).strip() or "<missing>"
        grouped.setdefault(job, []).append(tick)
    finals: list[tuple[str, Mapping[str, str]]] = []
    missing: list[str] = []
    for job, job_ticks in grouped.items():
        terminal = [
            tick
            for tick in job_ticks
            if str(tick.get("state", "")).strip().casefold() in {"done", "failed"}
        ]
        if not terminal:
            missing.append(job)
            continue
        finals.append((job, max(terminal, key=lambda tick: _as_int(tick.get("utcMs")) or 0)))
    return finals, missing


def _tick_values(runs: Sequence[RunSpec], field: str) -> list[float]:
    values: list[float] = []
    for run in runs:
        log = run._parsed_log
        for tick in log.get("ticks", []):
            number = _as_number(tick.get(field))
            if number is not None:
                values.append(number)
    return values


def _video_frames(run: RunSpec) -> int | None:
    log = run._parsed_log
    if log.get("video_frames"):
        return max(log["video_frames"])
    value = _as_int(_run_metadata(run, "frames", "videoFrames"))
    if value is not None:
        return value
    duration = _as_number(_run_metadata(run, "durationSec", "duration"))
    fps = _as_number(_run_metadata(run, "fps", "frameRate"))
    if duration is not None and fps is not None:
        return max(0, int(round(duration * fps)))
    return None


def _event_ratio(run: RunSpec) -> VideoEventRatio | None:
    summaries = run._parsed_log.get("video_summaries", [])
    for summary in reversed(summaries):
        frames = _as_int(summary.get("frames"))
        slot_collisions = _as_int(summary.get("slotCollisions"))
        lagged_ticks = _as_int(summary.get("laggedTicks"))
        if (
            frames is not None
            and frames > 0
            and slot_collisions is not None
            and slot_collisions >= 0
            and lagged_ticks is not None
            and lagged_ticks >= 0
        ):
            stale_stamp = _as_int(summary.get("staleStamp"))
            early_slot = _as_int(summary.get("earlySlot"))
            slot_events = _as_int(summary.get("slotEvents"))
            lagged_events = None
            if slot_events is not None and slot_events >= slot_collisions:
                lagged_events = slot_events - slot_collisions
            return VideoEventRatio(
                slot_collisions + lagged_ticks,
                frames,
                "summary.slotCollisions+laggedTicks",
                True,
                slot_collisions=slot_collisions,
                stale_stamp=stale_stamp,
                early_slot=early_slot,
                slot_events=slot_events,
                lagged_events=lagged_events,
                lagged_ticks=lagged_ticks,
            )
        slot_events = _as_int(summary.get("slotEvents"))
        if frames is not None and frames > 0 and slot_events is not None and slot_events >= 0:
            slot_collisions = _as_int(summary.get("slotCollisions"))
            stale_stamp = _as_int(summary.get("staleStamp"))
            early_slot = _as_int(summary.get("earlySlot"))
            lagged_events = None
            if slot_collisions is not None and slot_events >= slot_collisions:
                lagged_events = slot_events - slot_collisions
            return VideoEventRatio(
                slot_events,
                frames,
                "summary.slotEvents (missing slotCollisions/laggedTicks)",
                False,
                slot_collisions=slot_collisions,
                stale_stamp=stale_stamp,
                early_slot=early_slot,
                slot_events=slot_events,
                lagged_events=lagged_events,
                lagged_ticks=None,
            )

    frames = _video_frames(run)
    indexes = [
        _as_int(event.get("index"))
        for event in run._parsed_log.get("video_events", [])
    ]
    indexes = [index for index in indexes if index is not None and index >= 0]
    if frames is None or frames <= 0 or not indexes:
        return None
    return VideoEventRatio(
        max(indexes),
        frames,
        "slot_event.index estimate (summary.slotEvents missing; rate-limited log)",
        False,
    )


def _ratio_totals(pairs: Sequence[VideoEventRatio]) -> tuple[int, int]:
    return sum(pair.count for pair in pairs), sum(pair.frames for pair in pairs)


def _evaluate_m1(runs: Sequence[RunSpec]) -> dict[str, Any]:
    cases: list[dict[str, Any]] = []
    for scenario in sorted({run.scenario for run in runs}):
        g0 = [run for run in runs if run.scenario == scenario and run.group == "G0"]
        g1 = [run for run in runs if run.scenario == scenario and run.group == "G1"]
        g2 = [run for run in runs if run.scenario == scenario and run.group == "G2"]
        if not g0 or not g1:
            continue
        g0_pairs = [pair for run in g0 if (pair := _event_ratio(run)) is not None]
        g1_pairs = [pair for run in g1 if (pair := _event_ratio(run)) is not None]
        if not g0_pairs or not g1_pairs:
            cases.append(_metric("insufficient_data", reason=f"{scenario}: missing slot_event frames"))
            continue
        g0_count, g0_frames = _ratio_totals(g0_pairs)
        g1_count, g1_frames = _ratio_totals(g1_pairs)
        g0_ratio = g0_count / g0_frames
        g1_ratio = g1_count / g1_frames
        delta = g1_ratio - g0_ratio
        details: dict[str, Any] = {
            "scenario": scenario,
            "g0Ratio": g0_ratio,
            "g1Ratio": g1_ratio,
            "delta": delta,
            "g0Count": g0_count,
            "g1Count": g1_count,
            "g0Frames": g0_frames,
            "g1Frames": g1_frames,
            "g0Sources": sorted({pair.source for pair in g0_pairs}),
            "g1Sources": sorted({pair.source for pair in g1_pairs}),
            "eventCounting": (
                "primary=(slotCollisions+laggedTicks)/frames; slotCollisions includes "
                "stale_stamp and early_slot"
            ),
        }
        for label, pairs in (("g0", g0_pairs), ("g1", g1_pairs)):
            details[f"{label}SlotCollisions"] = sum(pair.slot_collisions or 0 for pair in pairs)
            details[f"{label}StaleStamp"] = sum(pair.stale_stamp or 0 for pair in pairs)
            details[f"{label}EarlySlot"] = sum(pair.early_slot or 0 for pair in pairs)
            details[f"{label}SlotEvents"] = sum(pair.slot_events or 0 for pair in pairs)
            details[f"{label}LaggedEvents"] = sum(pair.lagged_events or 0 for pair in pairs)
            details[f"{label}LaggedTicks"] = sum(pair.lagged_ticks or 0 for pair in pairs)
            details[f"{label}LaggedPlusEarly"] = (
                details[f"{label}SlotEvents"] - details[f"{label}StaleStamp"]
            )
            details[f"{label}Breakdown"] = [
                {
                    "slotCollisions": pair.slot_collisions,
                    "staleStamp": pair.stale_stamp,
                    "earlySlot": pair.early_slot,
                    "slotEvents": pair.slot_events,
                    "laggedEvents": pair.lagged_events,
                    "laggedTicks": pair.lagged_ticks,
                    "laggedPlusEarly": (
                        pair.slot_events - pair.stale_stamp
                        if pair.slot_events is not None and pair.stale_stamp is not None
                        else None
                    ),
                    "count": pair.count,
                    "frames": pair.frames,
                    "source": pair.source,
                    "exact": pair.exact,
                }
                for pair in pairs
            ]
        if g2:
            g2_pairs = [pair for run in g2 if (pair := _event_ratio(run)) is not None]
            if g2_pairs:
                g2_count, g2_frames = _ratio_totals(g2_pairs)
                details["g2Ratio"] = g2_count / g2_frames
                details["g2Count"] = g2_count
                details["g2Frames"] = g2_frames
                details["g2Sources"] = sorted({pair.source for pair in g2_pairs})
                details["g2Breakdown"] = [
                    {
                        "slotCollisions": pair.slot_collisions,
                        "staleStamp": pair.stale_stamp,
                        "earlySlot": pair.early_slot,
                        "slotEvents": pair.slot_events,
                        "laggedEvents": pair.lagged_events,
                        "laggedTicks": pair.lagged_ticks,
                        "laggedPlusEarly": (
                            pair.slot_events - pair.stale_stamp
                            if pair.slot_events is not None and pair.stale_stamp is not None
                            else None
                        ),
                        "count": pair.count,
                        "frames": pair.frames,
                        "source": pair.source,
                        "exact": pair.exact,
                    }
                    for pair in g2_pairs
                ]
        exact = all(pair.exact for pair in (*g0_pairs, *g1_pairs))
        if not exact:
            cases.append(
                _metric(
                    "insufficient_data",
                    delta,
                    0.002,
                    "summary.slotEvents missing; slot_event index is only an estimate and is not used as a precise pass",
                    **details,
                )
            )
        else:
            cases.append(_metric("pass" if delta <= 0.002 else "fail", delta, 0.002, **details))
    return _combine(
        cases,
        "G1 minus G0 (slotCollisions+laggedTicks)/frames; exact VideoClock summary required",
    )


def _evaluate_m2(runs: Sequence[RunSpec]) -> dict[str, Any]:
    values: list[float] = []
    dropped: list[float] = []
    for run in runs:
        for stats in run._parsed_log.get("tap_stats", []):
            max_push = _as_number(stats.get("maxPushNs"))
            if max_push is not None:
                values.append(max_push)
            drop = _as_number(stats.get("droppedBlocks", stats.get("dropped")))
            if drop is not None:
                dropped.append(drop)
    if not values or not dropped:
        return _metric("insufficient_data", reason="missing [SubtitleTap]/AudioTap maxPushNs or dropped blocks")
    p99 = _percentile(values, 99)
    max_dropped = max(dropped)
    status = "pass" if p99 is not None and p99 <= 50_000 and max_dropped == 0 else "fail"
    return _metric(
        status,
        {"maxPushNsP99": p99, "maxDroppedBlocks": max_dropped},
        {"maxPushNs": 50_000, "droppedBlocks": 0},
        "maxPushNs is a conservative upper bound when logs only contain cumulative maxima",
        conservativeUpperBound=True,
        samples=len(values),
    )


def _max_lag_ms(run: RunSpec) -> float:
    value = _as_number(_run_metadata(run, "maxLagMs", "max_lag_ms"))
    return value if value is not None else 8_000.0


def _evaluate_m3(runs: Sequence[RunSpec]) -> dict[str, Any]:
    cases: list[dict[str, Any]] = []
    for scenario in ("T1", "T2", "T3"):
        selected = [run for run in runs if run.scenario == scenario]
        if not selected:
            continue
        lags = _tick_values(selected, "lagSec")
        if not lags:
            cases.append(_metric("insufficient_data", reason=f"{scenario}: no [SubDiag:obs] tick lagSec"))
            continue
        p95 = _percentile(lags, 95)
        maximum = max(lags)
        p95_limit = 3.0 if scenario == "T1" else 6.0
        max_lag = max(_max_lag_ms(run) for run in selected) / 1000.0
        status = "pass" if p95 is not None and p95 <= p95_limit and maximum <= max_lag else "fail"
        cases.append(
            _metric(
                status,
                {"p95Sec": p95, "maxSec": maximum, "maxLagSec": max_lag},
                {"p95Sec": p95_limit, "maxLagSec": max_lag},
                scenario=scenario,
            )
        )
    return _combine(cases, "lagSec p95 and maxLagMs")


def _run_drop_ratio(run: RunSpec) -> tuple[float, int, int, str] | None:
    item, _, missing = _run_drop_evidence(run)
    if missing or item is None:
        return None
    return item


def _run_drop_evidence(
    run: RunSpec,
) -> tuple[tuple[float, int, int, str] | None, dict[str, Any], bool]:
    finals, missing_jobs = _job_final_ticks(run)
    details: dict[str, Any] = {"jobs": len(finals) + len(missing_jobs), "jobDetails": []}
    if missing_jobs:
        details["missingTerminalJobs"] = missing_jobs
        return None, details, True
    if not finals:
        return None, details, True
    dropped_total = 0
    received_total = 0
    sources: set[str] = set()
    for job, tick in finals:
        received = _as_number(tick.get("received16k"))
        dropped = _as_number(tick.get("lagDroppedSamples16k"))
        source = "tick"
        if dropped is None:
            archived_ranges = [
                (_as_number(item.get("begin16k")), _as_number(item.get("end16k")))
                for item in run._parsed_log.get("drops", [])
                if item.get("kind") == "dropped"
                and str(item.get("archived", "1")).strip().casefold() in {"1", "true", "yes"}
            ]
            if archived_ranges and all(begin is not None and end is not None for begin, end in archived_ranges):
                dropped = sum(max(0.0, end - begin) for begin, end in archived_ranges)
                source = "dropped_ranges_fallback"
        if received is None or received <= 0 or dropped is None:
            details["missingFieldsJob"] = job
            return None, details, True
        dropped_int = int(dropped)
        received_int = int(received)
        dropped_total += dropped_int
        received_total += received_int
        sources.add(source)
        details["jobDetails"].append(
            {
                "job": job,
                "received16k": received_int,
                "lagDroppedSamples16k": dropped_int,
                "source": source,
            }
        )
    if received_total <= 0:
        return None, details, True
    details["sources"] = sorted(sources)
    return (dropped_total / received_total, dropped_total, received_total, ",".join(sorted(sources))), details, False


def _evaluate_m4(runs: Sequence[RunSpec]) -> dict[str, Any]:
    cases: list[dict[str, Any]] = []
    for scenario in ("T1", "T2", "T3"):
        selected = [run for run in runs if run.scenario == scenario]
        if not selected:
            continue
        dropped = received = 0
        missing = False
        run_details: list[dict[str, Any]] = []
        for run in selected:
            item, detail, run_missing = _run_drop_evidence(run)
            detail["run"] = run.key
            run_details.append(detail)
            if run_missing:
                missing = True
                continue
            if item is None:
                missing = True
                continue
            ratio, run_dropped, run_received, source = item
            dropped += run_dropped
            received += run_received
        if missing or received <= 0:
            cases.append(_metric("insufficient_data", reason=f"{scenario}: missing received16k/lagDroppedSamples16k"))
            cases[-1]["details"] = {"scenario": scenario, "runs": run_details}
            continue
        ratio = dropped / received
        limit = 0.0 if scenario == "T1" else 0.01
        cases.append(
            _metric(
                "pass" if ratio <= limit else "fail",
                {"ratio": ratio, "droppedSamples16k": dropped, "received16k": received},
                limit,
                scenario=scenario,
                jobs=sum(int(item.get("jobs", 0)) for item in run_details),
                runs=run_details,
            )
        )
    return _combine(cases, "lagDroppedSamples16k / received16k")


def _pause_mapping_intervals(run: RunSpec) -> list[tuple[float, float]]:
    """Return (continuous start after offset removal, wall duration), in ms."""

    value = _run_metadata(run, "pauseIntervalsMs", "pauseIntervals")
    if not isinstance(value, list):
        return []
    candidates: list[tuple[float, float]] = []
    for item in value:
        if not isinstance(item, Mapping):
            continue
        start_ms = _as_number(item.get("startMs", item.get("start")))
        if start_ms is None:
            continue
        wall_start = _as_number(item.get("startWallMs"))
        wall_end = _as_number(item.get("endWallMs"))
        if wall_start is not None and wall_end is not None:
            wall_duration = wall_end - wall_start
        else:
            wall_duration = _as_number(item.get("wallDurationMs"))
        if wall_duration is None or wall_duration <= 0:
            continue
        candidates.append((start_ms, wall_duration))

    intervals: list[tuple[float, float]] = []
    accumulated_wall_duration = 0.0
    for start_ms, wall_duration in sorted(candidates, key=lambda item: item[0]):
        intervals.append((start_ms + accumulated_wall_duration, wall_duration))
        accumulated_wall_duration += wall_duration
    return intervals


def _pause_evidence_count(run: RunSpec) -> int:
    counts: list[int] = []

    planned = _run_metadata(run, "plannedPauseMsList")
    if isinstance(planned, (list, tuple)):
        counts.append(len(planned))
    else:
        planned_count = _as_number(planned)
        if planned_count is not None and planned_count > 0:
            counts.append(int(planned_count))

    boundary_events = _run_metadata(run, "pauseBoundaryEvents")
    if isinstance(boundary_events, list) and boundary_events:
        pause_events = [
            item
            for item in boundary_events
            if isinstance(item, Mapping)
            and "pause" in str(item.get("kind", "")).casefold()
            and "resume" not in str(item.get("kind", "")).casefold()
        ]
        counts.append(len(pause_events) if pause_events else (len(boundary_events) + 1) // 2)

    raw_intervals = _run_metadata(run, "pauseIntervalsMs", "pauseIntervals")
    if isinstance(raw_intervals, list):
        counts.append(len(raw_intervals))
    elif isinstance(raw_intervals, Mapping):
        counts.append(1)

    raw_boundaries = _run_metadata(run, "pauseBoundariesMs", "pauseBoundaries")
    if isinstance(raw_boundaries, list) and raw_boundaries:
        if all(isinstance(item, Mapping) for item in raw_boundaries):
            counts.append(len(raw_boundaries))
        else:
            counts.append((len(raw_boundaries) + 1) // 2)

    metadata_count = _as_number(
        _run_metadata(
            run,
            "pauseCount",
            "pause_count",
            "pauseCountObserved",
            "pauseCountExpected",
            "pauseCountTotal",
            "actualPauseCount",
        )
    )
    if metadata_count is not None and metadata_count > 0:
        counts.append(int(metadata_count))

    return max(counts, default=0)


def _continuous_output_ms(output_ms: float, pause_intervals: Sequence[tuple[float, float]]) -> float:
    accumulated_wall_duration = 0.0
    for continuous_start, wall_duration in sorted(pause_intervals, key=lambda item: item[0]):
        media_start = continuous_start - accumulated_wall_duration
        if output_ms < media_start:
            break
        accumulated_wall_duration += wall_duration
    return output_ms + accumulated_wall_duration


def ref_to_media(
    reference_ms: float,
    offset_ms: float,
    pause_intervals: Sequence[tuple[float, float]],
) -> float:
    """Map continuous reference time onto the pause-frozen media clock."""

    continuous_ms = reference_ms - offset_ms
    return continuous_ms - sum(
        min(continuous_ms - start, duration)
        for start, duration in pause_intervals if start <= continuous_ms
    )


def _estimate_reference_offset(
    reference_cues: Sequence[Mapping[str, Any]],
    output_cues: Sequence[Mapping[str, Any]],
    first_pause_ms: float,
    pause_intervals: Sequence[tuple[float, float]] = (),
    details: dict[str, Any] | None = None,
) -> float | None:
    """Estimate the reference-to-output clock offset from ordered text matches."""

    prefix = [cue for cue in output_cues if cue["begin_ms"] < first_pause_ms]
    if not output_cues:
        if details is not None:
            details["offsetSamples"] = 0
        return None

    def exact_offsets(candidate: Sequence[Mapping[str, Any]]) -> list[float]:
        reference_entries = [
            (index, _normalise_text(str(cue.get("text", ""))))
            for index, cue in enumerate(reference_cues)
        ]
        reference_entries = [entry for entry in reference_entries if entry[1]]
        output_entries = [
            (index, _normalise_text(str(cue.get("text", ""))))
            for index, cue in enumerate(candidate)
        ]
        output_entries = [entry for entry in output_entries if entry[1]]
        if not reference_entries or not output_entries:
            return []
        anchors = difflib.SequenceMatcher(
            None,
            [entry[1] for entry in reference_entries],
            [entry[1] for entry in output_entries],
            autojunk=False,
        )
        offsets: list[float] = []
        for reference_index, output_index, size in anchors.get_matching_blocks():
            for index in range(size):
                reference_cue = reference_cues[reference_entries[reference_index + index][0]]
                output_cue = candidate[output_entries[output_index + index][0]]
                offsets.append(
                    float(reference_cue["begin_ms"])
                    - _continuous_output_ms(float(output_cue["begin_ms"]), pause_intervals)
                )
        return offsets

    def fuzzy_offsets(candidate: Sequence[Mapping[str, Any]]) -> list[float]:
        matches, _, _ = _align_cues(reference_cues, candidate)
        offsets: list[float] = []
        for match in matches:
            reference_index = int(match["referenceIndex"])
            reference_count = int(match["referenceCount"])
            output_index = int(match["outputIndex"])
            output_count = int(match["outputCount"])
            if not any(
                _normalise_text(str(reference_cues[index].get("text", "")))
                for index in range(reference_index, reference_index + reference_count)
            ) or not any(
                _normalise_text(str(candidate[index].get("text", "")))
                for index in range(output_index, output_index + output_count)
            ):
                continue
            offsets.append(
                float(match["referenceStartMs"])
                - _continuous_output_ms(float(match["outputStartMs"]), pause_intervals)
            )
        return offsets

    def candidate_offsets(candidate: Sequence[Mapping[str, Any]]) -> list[float]:
        offsets = exact_offsets(candidate)
        if len(offsets) < 3:
            fuzzy = fuzzy_offsets(candidate)
            if len(fuzzy) > len(offsets):
                offsets = fuzzy
        return offsets

    best_offsets: list[float] = []
    best_source: str | None = None

    def try_candidate(candidate: Sequence[Mapping[str, Any]], source: str) -> float | None:
        nonlocal best_offsets, best_source
        offsets = candidate_offsets(candidate)
        if len(offsets) > len(best_offsets):
            best_offsets = offsets
            best_source = source
        if len(offsets) < 3:
            return None
        if details is not None:
            details["offsetSamples"] = len(offsets)
            details["offsetSource"] = source
        if source.startswith("segment-"):
            segment_index = source.removeprefix("segment-")
            if details is not None:
                details["offsetSourceNote"] = (
                    f"offset may include pause-related errors from the first {segment_index} pauses"
                )
        return _percentile(offsets, 50)

    estimated = try_candidate(prefix, "prefix")
    if estimated is not None:
        return estimated

    accumulated_pause_duration = 0.0
    pause_media_starts: list[float] = []
    for continuous_start, pause_duration in pause_intervals:
        pause_media_starts.append(continuous_start - accumulated_pause_duration)
        accumulated_pause_duration += pause_duration
    for index, segment_start in enumerate(pause_media_starts):
        segment_end = pause_media_starts[index + 1] if index + 1 < len(pause_media_starts) else math.inf
        segment = [
            cue
            for cue in output_cues
            if segment_start <= cue["begin_ms"] < segment_end
        ]
        estimated = try_candidate(segment, f"segment-{index + 1}")
        if estimated is not None:
            return estimated

    if prefix and pause_media_starts:
        first_segment = [
            cue
            for cue in output_cues
            if pause_media_starts[0] <= cue["begin_ms"] < (
                pause_media_starts[1] if len(pause_media_starts) > 1 else math.inf
            )
        ]
        estimated = try_candidate(prefix + first_segment, "segment-1")
        if estimated is not None:
            return estimated

    if details is not None:
        details["offsetSamples"] = len(best_offsets)
        if best_source is not None and len(best_offsets) >= 3:
            details["offsetSource"] = best_source
    return None


def _reference_cues_for_run(
    run: RunSpec,
    output_cues: Sequence[Mapping[str, Any]] | None = None,
    details: dict[str, Any] | None = None,
) -> list[dict[str, Any]]:
    if details is None:
        details = {}
    reference_cues = parse_srt(run.reference_path)
    details["timestamped"] = bool(reference_cues)
    if not reference_cues:
        return []
    pause_intervals = _pause_mapping_intervals(run)
    pause_evidence_count = _pause_evidence_count(run)
    details["pauseIntervalsUsed"] = len(pause_intervals)
    details["pauseEvidenceCount"] = pause_evidence_count
    offset_ms = _as_number(_run_metadata(run, "referenceOffsetMs", "reference_offset_ms"))
    if pause_evidence_count > len(pause_intervals):
        details["mappingStatus"] = "insufficient_data"
        details["reason"] = "pause mapping evidence incomplete"
        return []
    if offset_ms is None:
        if output_cues is None:
            output_cues = parse_srt(run.srt_path)
        first_pause_ms = pause_intervals[0][0] if pause_intervals else math.inf
        offset_ms = _estimate_reference_offset(
            reference_cues,
            output_cues,
            first_pause_ms,
            pause_intervals,
            details,
        )
        details["estimatedOffsetMs"] = offset_ms
        if offset_ms is None:
            details["mappingStatus"] = "insufficient_data"
            details["reason"] = "cannot estimate reference offset"
            return []
    else:
        details["referenceOffsetMs"] = offset_ms

    duration_ms = _recorded_duration_ms(run)
    mapped: list[dict[str, Any]] = []
    dropped_during_pause = 0
    for cue in reference_cues:
        begin_ms, end_ms = cue["begin_ms"], cue["end_ms"]
        if any(
            begin_ms - offset_ms < start + duration and end_ms - offset_ms > start
            for start, duration in pause_intervals
        ):
            dropped_during_pause += 1
            continue
        begin = ref_to_media(begin_ms, offset_ms, pause_intervals)
        end = ref_to_media(end_ms, offset_ms, pause_intervals)
        if end <= 0 or (duration_ms is not None and begin >= duration_ms):
            continue
        if duration_ms is not None:
            end = min(end, duration_ms)
        mapped.append(dict(cue, begin_ms=max(0, round(begin)), end_ms=round(end)))
    details["droppedReferenceCuesDuringPause"] = dropped_during_pause
    details["mappingStatus"] = "mapped"
    return mapped


def _reference_analysis_for_run(
    run: RunSpec,
    output_cues: Sequence[Mapping[str, Any]] = (),
) -> tuple[list[dict[str, Any]], dict[str, Any]]:
    details: dict[str, Any] = {
        "referenceExists": bool(run.reference_path and run.reference_path.is_file()),
    }
    mapped = _reference_cues_for_run(run, output_cues, details)
    if not details.get("timestamped"):
        details["reason"] = "reference lacks timestamps"
    details["referenceCueCountAfterDurationCut"] = len(mapped)
    return mapped, details


def _reference_texts_for_run(
    run: RunSpec,
    output_cues: Sequence[Mapping[str, Any]] = (),
) -> list[str]:
    timestamped, _ = _reference_analysis_for_run(run, output_cues)
    if timestamped:
        return [str(cue["text"]) for cue in timestamped if str(cue["text"]).strip()]
    return _reference_items(run.reference_path, run.reference_inline)


def _subtitle_match_rate(reference: Sequence[str], cues: Sequence[Mapping[str, Any]], threshold: float) -> tuple[float, int, int]:
    reference_normalised = [_normalise_text(item) for item in reference]
    reference_normalised = [item for item in reference_normalised if item]
    cue_normalised = [_normalise_text(str(cue.get("text", ""))) for cue in cues]
    cue_normalised = [item for item in cue_normalised if item]
    joined = "".join(cue_normalised)
    matched = 0
    for item in reference_normalised:
        if item in joined or any(_distance_ratio(item, cue) <= threshold for cue in cue_normalised):
            matched += 1
    total = len(reference_normalised)
    return (0.0 if total == 0 else (total - matched) / total, total - matched, total)


def _cer(reference: Sequence[str], cues: Sequence[Mapping[str, Any]]) -> float | None:
    expected = _normalise_text("".join(reference))
    actual = _normalise_text("".join(str(cue.get("text", "")) for cue in cues))
    if not expected:
        return None
    return _distance_ratio(expected, actual)


def _evaluate_m5(runs: Sequence[RunSpec], match_threshold: float) -> dict[str, Any]:
    cases: list[dict[str, Any]] = []
    for scenario in ("T1", "T2", "T3"):
        selected = [run for run in runs if run.scenario == scenario]
        if not selected:
            continue
        missing_sentences = total_sentences = 0
        final_cers: list[float] = []
        offline_cers: list[float] = []
        omission_missing = False
        cer_missing = False
        omission_reason = f"{scenario}: missing reference text or final SRT"
        reference_mappings: list[dict[str, Any]] = []
        for run in selected:
            cues = parse_srt(run.srt_path)
            timestamped_cues, reference_details = _reference_analysis_for_run(run, cues)
            reference_mappings.append({"run": run.key, **reference_details})
            if reference_details.get("mappingStatus") == "insufficient_data":
                reference = []
                omission_missing = True
                cer_missing = True
                omission_reason = str(reference_details.get("reason") or "reference mapping is incomplete")
            elif timestamped_cues:
                reference = [str(cue["text"]) for cue in timestamped_cues if str(cue["text"]).strip()]
            elif reference_details.get("timestamped") is False and (
                run.reference_path is not None or run.reference_inline is not None
            ):
                recorded_ms = _recorded_duration_ms(run)
                reference_duration_ms = _reference_duration_ms(run)
                if (
                    recorded_ms is None
                    or reference_duration_ms is None
                    or recorded_ms < reference_duration_ms
                ):
                    reference = []
                    omission_missing = True
                    cer_missing = True
                    omission_reason = (
                        f"{scenario}: reference lacks timestamps; cannot cut to recorded duration"
                    )
                else:
                    reference = _reference_items(run.reference_path, run.reference_inline)
            else:
                reference = []
            if not reference or not cues:
                omission_missing = True
                cer_missing = True
                if not omission_reason:
                    omission_reason = f"{scenario}: missing reference text or final SRT"
                continue
            rate, missing_count, total = _subtitle_match_rate(reference, cues, match_threshold)
            missing_sentences += missing_count
            total_sentences += total
            final_cer = _cer(reference, cues)
            if final_cer is not None:
                final_cers.append(final_cer)
            offline_cues = parse_srt(run.offline_srt_path)
            offline_cer = _cer(reference, offline_cues) if offline_cues else None
            if offline_cer is not None:
                offline_cers.append(offline_cer)
            else:
                cer_missing = True
        omission_status = "insufficient_data"
        missing_rate = None
        if not omission_missing and total_sentences > 0:
            missing_rate = missing_sentences / total_sentences
            omission_status = "pass" if missing_rate <= (0.01 if scenario == "T1" else 0.02) else "fail"
            omission_reason = ""
        cer_status = "insufficient_data"
        cer_reason = f"{scenario}: missing offline full-recognition SRT for CER comparison"
        cer_delta = None
        if not cer_missing and final_cers and offline_cers:
            final_cer_value = sum(final_cers) / len(final_cers)
            offline_cer_value = sum(offline_cers) / len(offline_cers)
            cer_delta = abs(final_cer_value - offline_cer_value) * 100.0
            cer_status = "pass" if cer_delta <= 3.0 else "fail"
            cer_reason = ""
        elif final_cers and not offline_cers:
            cer_status = "insufficient_data"
        case_status = (
            "fail"
            if "fail" in {omission_status, cer_status}
            else "insufficient_data"
            if "insufficient_data" in {omission_status, cer_status}
            else "pass"
        )
        limit = 0.01 if scenario == "T1" else 0.02
        limit = 0.01 if scenario == "T1" else 0.02
        details: dict[str, Any] = {
            "scenario": scenario,
            "missingSentences": missing_sentences,
            "totalSentences": total_sentences,
            "missingRate": missing_rate,
            "finalCer": (sum(final_cers) / len(final_cers)) if final_cers else None,
            "offlineCer": (sum(offline_cers) / len(offline_cers)) if offline_cers else None,
            "cerDeltaPercentagePoints": cer_delta,
            "matchThreshold": match_threshold,
            "referenceMapping": reference_mappings,
            "omission": {
                "status": omission_status,
                "value": missing_rate,
                "threshold": limit,
                "reason": omission_reason,
            },
            "cerDelta": {
                "status": cer_status,
                "value": cer_delta,
                "threshold": 3.0,
                "reason": cer_reason,
            },
        }
        reason = "; ".join(item for item in (omission_reason, cer_reason) if item)
        cases.append(
            _metric(
                case_status,
                details,
                {"missingRate": limit, "cerDeltaPercentagePoints": 3.0},
                reason,
                **details,
            )
        )
    return _combine(cases, "reference sentence omission and CER delta (separate evidence states)")


def _evaluate_m6(runs: Sequence[RunSpec]) -> dict[str, Any]:
    selected = [run for run in runs if run.scenario == "T1"]
    values = _tick_values(selected, "rtfEwma")
    if not values:
        return _metric("insufficient_data", reason="T1 has no rtfEwma samples")
    maximum = max(values)
    return _metric("pass" if maximum <= 0.5 else "fail", {"max": maximum, "p95": _percentile(values, 95)}, 0.5)


def _evaluate_m7(runs: Sequence[RunSpec]) -> dict[str, Any]:
    selected = [
        run
        for run in runs
        if run.scenario in {"T1", "T5"}
        and (_run_duration_seconds(run) is not None and _run_duration_seconds(run) >= 3600)
    ]
    cases: list[dict[str, Any]] = []
    for run in selected:
        memory = _memory_metrics(run)
        if memory is None:
            cases.append(_metric("insufficient_data", reason=f"{run.key}: missing memory CSV fields", run=run.key))
            continue
        growth = memory.get("privateGrowthBytes")
        peak = memory.get("asrPeakBytes")
        if growth is None or peak is None:
            cases.append(
                _metric(
                    "insufficient_data",
                    reason=f"{run.key}: memory CSV must contain private bytes and ASR increment fields",
                    run=run.key,
                )
            )
            continue
        growth_ok = growth is not None and growth <= 200 * 1024 * 1024
        peak_ok = peak is not None and peak <= 1.5 * 1024**3
        cases.append(
            _metric(
                "pass" if growth_ok and peak_ok else "fail",
                memory,
                {"privateGrowthBytes": 200 * 1024 * 1024, "asrPeakBytes": 1.5 * 1024**3},
                run=run.key,
                durationSec=_run_duration_seconds(run),
            )
        )
    if not selected:
        return _metric("insufficient_data", reason="no T1/T5 run with at least 60 minutes of memory evidence")
    return _combine(cases, "60-minute Private Bytes growth and ASR increment peak")


def _fault_kind(run: RunSpec) -> str:
    value = _run_metadata(run, "faultKind")
    return str(value).casefold().strip() if value else ""


def _exit_code_value(run: RunSpec) -> int | None:
    value = _run_metadata(run, "exitCode", "exit_code")
    if value is None:
        value = _run_metadata(run, "exitCodeHex", "exit_code_hex")
    if value is None:
        return None
    if isinstance(value, str):
        text = value.strip().casefold()
        try:
            parsed = int(text, 0)
            if 0 <= parsed <= 0xFFFFFFFF and parsed >= 0x80000000:
                return parsed - 0x100000000
            return parsed
        except ValueError:
            try:
                parsed = int(text)
                if 0 <= parsed <= 0xFFFFFFFF and parsed >= 0x80000000:
                    return parsed - 0x100000000
                return parsed
            except ValueError:
                return None
    parsed = _as_int(value)
    if parsed is not None and 0 <= parsed <= 0xFFFFFFFF and parsed >= 0x80000000:
        return parsed - 0x100000000
    return parsed


def _has_autotest_result(run: RunSpec) -> bool:
    if run._parsed_log.get("autotest_results"):
        return True
    verdict = _run_metadata(run, "autotestVerdict", "autotestResult")
    return str(verdict).strip().casefold() in {"pass", "fail"}


def _process_terminated_from_evidence(run: RunSpec) -> bool | None:
    explicit = _as_bool(_run_metadata(run, "processTerminated", "terminated", "processCrashed"))
    if explicit is not None:
        return explicit
    exit_code = _exit_code_value(run)
    if exit_code is None:
        return None
    if exit_code < 0 or exit_code == 124:
        return True
    if not _has_autotest_result(run) and exit_code != 0:
        return True
    return False


def _evaluate_m8(runs: Sequence[RunSpec]) -> dict[str, Any]:
    selected = [run for run in runs if run.scenario in {"T1", "T2", "T3", "T4", "T5"}]
    cases: list[dict[str, Any]] = []
    for run in selected:
        process_terminated = _process_terminated_from_evidence(run)
        mp4_finalized = _as_bool(_run_metadata(run, "mp4Finalized", "recordingFinalized", "mp4Closed"))
        if run.scenario == "T4":
            kind = _fault_kind(run)
            on_failed = _as_bool(_run_metadata(run, "onFailed", "failureIntercepted"))
            if on_failed is None:
                if run._parsed_log.get("on_failed_seen"):
                    on_failed = bool(run._parsed_log.get("on_failed"))
            continued = _as_bool(_run_metadata(run, "recordingContinued", "recordingUnaffected"))
            if continued is None:
                continued = mp4_finalized is True and process_terminated is False
            recoverable_kinds = {"cpp_exception", "c++_exception", "exception", "bad_alloc", "std::bad_alloc"}
            nonrecoverable_kinds = {"access_violation", "access-violation", "seh", "abort", "hang"}
            if not kind:
                cases.append(_metric("insufficient_data", reason=f"{run.key}: manifest faultKind missing"))
            elif kind in recoverable_kinds:
                if on_failed is None or continued is None:
                    cases.append(_metric("insufficient_data", reason=f"{run.key}: onFailed/continuation missing"))
                else:
                    cases.append(_metric("pass" if on_failed and continued else "fail", {"faultKind": kind, "onFailed": on_failed, "recordingContinued": continued}, run=run.key))
            elif kind in nonrecoverable_kinds and (mp4_finalized is not None or process_terminated is True):
                cases.append(
                    _metric(
                        "observed",
                        {
                            "faultKind": kind,
                            "onFailed": on_failed,
                            "recordingContinued": continued,
                            "mp4Finalized": mp4_finalized,
                            "mp4Unfinalized": mp4_finalized is False or (mp4_finalized is None and process_terminated is True),
                        },
                        run=run.key,
                        needsUserDecision=True,
                    )
                )
            elif kind in nonrecoverable_kinds:
                cases.append(_metric("insufficient_data", reason=f"{run.key}: mp4Finalized missing for nonrecoverable fault"))
            else:
                cases.append(_metric("insufficient_data", reason=f"{run.key}: unsupported manifest faultKind={kind}"))
        else:
            if mp4_finalized is None and process_terminated is False:
                cases.append(_metric("insufficient_data", reason=f"{run.key}: mp4Finalized is missing"))
            elif process_terminated or mp4_finalized is False:
                cases.append(_metric("fail", {"processTerminated": process_terminated, "mp4Finalized": mp4_finalized}, run=run.key))
            else:
                cases.append(_metric("pass", {"processTerminated": process_terminated, "mp4Finalized": mp4_finalized}, run=run.key))
    return _combine(cases, "natural ASR safety and T4 failure interception")


def _pause_intervals(run: RunSpec) -> list[tuple[float, float]]:
    value = _run_metadata(run, "pauseIntervalsMs", "pauseIntervals", "pauseBoundariesMs", "pauseBoundaries")
    if not isinstance(value, list):
        return []
    if value and all(isinstance(item, Mapping) for item in value):
        result = []
        for item in value:
            start = _as_number(item.get("startMs", item.get("start")))
            end = _as_number(item.get("endMs", item.get("end", start)))
            if start is not None and end is not None:
                result.append((start, end))
        return result
    if value and all(isinstance(item, (list, tuple)) and len(item) >= 2 for item in value):
        return [(float(item[0]), float(item[1])) for item in value if _as_number(item[0]) is not None and _as_number(item[1]) is not None]
    numbers = [_as_number(item) for item in value]
    numbers = [number for number in numbers if number is not None]
    return list(zip(numbers[::2], numbers[1::2]))


def _list_numbers(value: Any) -> list[float]:
    if isinstance(value, (list, tuple)):
        return [number for item in value if (number := _as_number(item)) is not None]
    number = _as_number(value)
    return [] if number is None else [number]


def _align_cues(
    reference_cues: Sequence[Mapping[str, Any]],
    output_cues: Sequence[Mapping[str, Any]],
    threshold: float = 0.2,
) -> tuple[list[dict[str, Any]], int, int]:
    reference = [_normalise_text(str(cue.get("text", ""))) for cue in reference_cues]
    output = [_normalise_text(str(cue.get("text", ""))) for cue in output_cues]
    reference = [value for value in reference]
    output = [value for value in output]
    rows = len(reference)
    columns = len(output)
    costs = [[float("inf")] * (columns + 1) for _ in range(rows + 1)]
    choices: list[list[tuple[str, int, int] | None]] = [[None] * (columns + 1) for _ in range(rows + 1)]
    costs[0][0] = 0.0
    for row in range(rows + 1):
        for column in range(columns + 1):
            current = costs[row][column]
            if not math.isfinite(current):
                continue
            if row < rows:
                candidate = current + 0.9
                if candidate < costs[row + 1][column]:
                    costs[row + 1][column] = candidate
                    choices[row + 1][column] = ("skip_reference", 1, 0)
            if column < columns:
                candidate = current + 0.9
                if candidate < costs[row][column + 1]:
                    costs[row][column + 1] = candidate
                    choices[row][column + 1] = ("skip_output", 0, 1)
            for reference_count, output_count in ((1, 1), (1, 2), (1, 3), (2, 1), (3, 1)):
                if row + reference_count > rows or column + output_count > columns:
                    continue
                reference_text = "".join(reference[row : row + reference_count])
                output_text = "".join(output[column : column + output_count])
                ratio = _distance_ratio(reference_text, output_text)
                candidate = current + ratio + 0.02 * (reference_count + output_count - 2)
                if candidate < costs[row + reference_count][column + output_count]:
                    costs[row + reference_count][column + output_count] = candidate
                    choices[row + reference_count][column + output_count] = (
                        "match",
                        reference_count,
                        output_count,
                    )

    matches: list[dict[str, Any]] = []
    row, column = rows, columns
    unmatched_reference = 0
    unmatched_output = 0
    while row > 0 or column > 0:
        choice = choices[row][column]
        if choice is None:
            if row:
                row -= 1
                unmatched_reference += 1
            elif column:
                column -= 1
                unmatched_output += 1
            continue
        kind, reference_count, output_count = choice
        if kind == "match":
            reference_start = row - reference_count
            output_start = column - output_count
            ratio = _distance_ratio(
                "".join(reference[reference_start:row]),
                "".join(output[output_start:column]),
            )
            if ratio <= threshold:
                matches.append(
                    {
                        "referenceIndex": reference_start,
                        "referenceCount": reference_count,
                        "outputIndex": output_start,
                        "outputCount": output_count,
                        "distanceRatio": ratio,
                        "referenceStartMs": reference_cues[reference_start]["begin_ms"],
                        "outputStartMs": min(
                            output_cues[index]["begin_ms"]
                            for index in range(output_start, column)
                        ),
                    }
                )
            else:
                unmatched_reference += reference_count
                unmatched_output += output_count
            row -= reference_count
            column -= output_count
        elif kind == "skip_reference":
            row -= 1
            unmatched_reference += 1
        else:
            column -= 1
            unmatched_output += 1
    matches.reverse()
    return matches, unmatched_reference, unmatched_output


def _pause_final_latencies(run: RunSpec) -> list[float]:
    explicit = _list_numbers(_run_metadata(run, "pauseFinalLatenciesMs"))
    if explicit:
        return explicit
    pause_events = run._parsed_log.get("pause_events", [])
    final_events = run._parsed_log.get("final_events", [])
    if not pause_events or not final_events:
        return []
    latencies: list[float] = []
    for event in pause_events:
        if event.get("kind") != "resume":
            continue
        resume_us = float(event["wallUs"])
        common_us = [item for item in final_events if item.get("wallUs") is not None]
        if common_us:
            following = [
                float(item["wallUs"]) - resume_us
                for item in common_us
                if float(item["wallUs"]) >= resume_us
            ]
            if following:
                latencies.append(min(following) / 1000.0)
            continue
    return latencies


def _evaluate_m9(runs: Sequence[RunSpec]) -> dict[str, Any]:
    selected = [run for run in runs if run.scenario == "T7"]
    cases: list[dict[str, Any]] = []
    for run in selected:
        errors = _list_numbers(_run_metadata(run, "cueStartErrorsMs", "cue_start_errors_ms"))
        matched_count = 0
        unmatched_reference = 0
        unmatched_output = 0
        mapping_details: dict[str, Any] = {}
        pause_intervals = _pause_mapping_intervals(run)
        pause_evidence_count = _pause_evidence_count(run)
        pause_mapping_reason = ""
        if pause_evidence_count > len(pause_intervals):
            pause_mapping_reason = "pause mapping evidence incomplete"
            mapping_details = {
                "mappingStatus": "insufficient_data",
                "reason": pause_mapping_reason,
                "pauseIntervalsUsed": len(pause_intervals),
                "pauseEvidenceCount": pause_evidence_count,
            }
        if not pause_mapping_reason:
            output_cues = parse_srt(run.srt_path)
            reference_cues = parse_srt(run.reference_path) if run.reference_path else []
            if output_cues and reference_cues:
                mapping_details = {}
                mapped_reference_cues = _reference_cues_for_run(run, output_cues, mapping_details)
                if mapping_details.get("reason"):
                    pause_mapping_reason = str(mapping_details["reason"])
                elif not errors:
                    matches, unmatched_reference, unmatched_output = _align_cues(mapped_reference_cues, output_cues)
                    matched_count = len(matches)
                    errors = [
                        abs(float(match["outputStartMs"]) - float(match["referenceStartMs"]))
                        for match in matches
                    ]
        mapping_reason = str(mapping_details.get("reason", ""))
        intervals = _pause_intervals(run)
        explicit_crossings = _run_metadata(run, "cueCrossesPause", "cue_crosses_pause", "pauseCrossings")
        crossing_count: int | None = None
        if explicit_crossings is not None:
            if isinstance(explicit_crossings, bool):
                crossing_count = int(explicit_crossings)
            else:
                crossing_count = len(explicit_crossings) if isinstance(explicit_crossings, list) else _as_int(explicit_crossings)
        elif intervals and run.srt_path:
            cues = parse_srt(run.srt_path)
            crossing_count = sum(
                1
                for cue in cues
                for start, end in intervals
                if cue["begin_ms"] < end and cue["end_ms"] > start
            )
        latency = _pause_final_latencies(run)
        timing_status = (
            "insufficient_data"
            if mapping_reason
            else "insufficient_data"
            if not errors
            else "pass"
            if max(errors) <= 30
            else "fail"
        )
        crossing_status = "insufficient_data" if crossing_count is None else ("pass" if crossing_count == 0 else "fail")
        latency_status = "insufficient_data" if not latency else ("pass" if max(latency) <= 1000 else "fail")
        run_status = (
            "fail"
            if "fail" in {timing_status, crossing_status, latency_status}
            else "insufficient_data"
            if "insufficient_data" in {timing_status, crossing_status, latency_status}
            else "pass"
        )
        value = {
            "maxCueStartErrorMs": max(errors) if errors else None,
            "cueCrossings": crossing_count,
            "maxFinalAfterPauseMs": max(latency) if latency else None,
            "matchedCues": matched_count,
            "unmatchedReferenceCues": unmatched_reference,
            "unmatchedOutputCues": unmatched_output,
            "cueTiming": {"status": timing_status, "threshold": 30},
            "pauseCrossing": {"status": crossing_status, "threshold": 0},
            "pauseFinalLatency": {"status": latency_status, "threshold": 1000},
            "referenceMapping": mapping_details,
        }
        cases.append(
            _metric(
                run_status,
                value,
                {"cueStartErrorMs": 30, "cueCrossings": 0, "finalAfterPauseMs": 1000},
                mapping_reason
                or (f"{run.key}: cue timing/pause evidence incomplete" if run_status == "insufficient_data" else ""),
                run=run.key,
            )
        )

    long_runs = [run for run in selected if (_recorded_duration_ms(run) or 0) >= 3_600_000]
    if not long_runs:
        cases.append(_metric("insufficient_data", reason="no 60-minute run for drift check"))
    for run in long_runs:
        pause_intervals = _pause_mapping_intervals(run)
        pause_evidence_count = _pause_evidence_count(run)
        if pause_evidence_count > len(pause_intervals):
            cases.append(_metric("insufficient_data", reason="pause mapping evidence incomplete", run=run.key))
            continue
        drift_values = _list_numbers(_run_metadata(run, "driftMs", "timelineDriftMs", "drift"))
        matched_drift: list[float] = []
        if run.srt_path and run.reference_path:
            output = parse_srt(run.srt_path)
            reference = parse_srt(run.reference_path) if run.reference_path else []
            if reference:
                mapping_details: dict[str, Any] = {}
                mapped_reference = _reference_cues_for_run(run, output, mapping_details)
                if mapping_details.get("reason"):
                    cases.append(
                        _metric(
                            "insufficient_data",
                            reason=str(mapping_details["reason"]),
                            run=run.key,
                        )
                    )
                    continue
                if not drift_values and output and mapped_reference:
                    matches, _, _ = _align_cues(mapped_reference, output)
                    for match in matches:
                        reference_start = float(match["referenceStartMs"])
                        if abs(reference_start - 3_600_000.0) <= 120_000.0:
                            matched_drift.append(abs(float(match["outputStartMs"]) - reference_start))
        values = drift_values or matched_drift
        if values:
            median = _percentile(values, 50)
            cases.append(
                _metric(
                    "pass" if median is not None and median <= 50 else "fail",
                    {"medianDriftMs": median, "samples": len(values), "run": run.key},
                    50,
                    run=run.key,
                )
            )
        else:
            cases.append(_metric("insufficient_data", reason=f"{run.key}: 60-minute run has no aligned drift evidence"))
    return _combine(cases, "aligned cue start error, pause boundaries, final latency and 60-minute drift")


def _evaluate_m10(runs: Sequence[RunSpec]) -> dict[str, Any]:
    selected = [run for run in runs if run.scenario == "T8"]
    cases: list[dict[str, Any]] = []
    for run in selected:
        text = _read_text(run.log_path).casefold()
        codes = [_as_int(item.get("code")) for item in run._parsed_log.get("failures", [])]
        codes = [code for code in codes if code is not None]
        available = _as_bool(_run_metadata(run, "available"))
        if available is None:
            for line in text.splitlines():
                if "[subdiag:obs]" not in line:
                    continue
                available = _as_bool(_kv_pairs(line).get("available"))
                if available is not None:
                    break
        unaffected = _as_bool(_run_metadata(run, "recordingUnaffected", "recordingContinued"))
        if unaffected is None:
            finalized = _as_bool(_run_metadata(run, "mp4Finalized", "recordingFinalized"))
            terminated = _as_bool(_run_metadata(run, "processTerminated", "terminated"))
            if finalized is not None and terminated is not None:
                unaffected = finalized and not terminated
        valid_error = bool(available is False and codes and all(code in {301, 302} for code in codes))
        if not valid_error and ("engineruntimemissing" in text or "enginesymbolmissing" in text):
            valid_error = bool(available is False and codes and all(code in {301, 302} for code in codes))
        if available is None or unaffected is None or not codes:
            cases.append(_metric("insufficient_data", reason=f"{run.key}: missing available/code/recording result"))
        else:
            cases.append(
                _metric(
                    "pass" if valid_error and unaffected else "fail",
                    {"available": available, "codes": codes, "recordingUnaffected": unaffected},
                    {"available": False, "codes": [301, 302], "recordingUnaffected": True},
                    run=run.key,
                )
            )
    return _combine(cases, "T8 must report unavailable/301/302 without affecting recording")


def _evaluate_metrics(runs: Sequence[RunSpec], match_threshold: float) -> dict[str, dict[str, Any]]:
    runs = [run for run in runs if _is_valid_run(run)]
    primary = [run for run in runs if run.group == PRIMARY_GROUP]
    return {
        "M1": _evaluate_m1(runs),
        "M2": _evaluate_m2(primary),
        "M3": _evaluate_m3(primary),
        "M4": _evaluate_m4(primary),
        "M5": _evaluate_m5(primary, match_threshold),
        "M6": _evaluate_m6(primary),
        "M7": _evaluate_m7(primary),
        "M8": _evaluate_m8(primary),
        "M9": _evaluate_m9(primary),
        "M10": _evaluate_m10(primary),
    }


def _bool_trigger(metric: Mapping[str, Any]) -> bool:
    return metric.get("status") == "fail"


def _evaluate_activation(runs: Sequence[RunSpec], metrics: Mapping[str, Mapping[str, Any]]) -> dict[str, dict[str, Any]]:
    m1 = metrics["M1"]
    m4 = metrics["M4"]
    m5 = metrics["M5"]
    m3 = metrics["M3"]
    m7 = metrics["M7"]
    m8 = metrics["M8"]
    m9 = metrics["M9"]
    m10 = metrics["M10"]

    child_evidence: list[str] = []
    decision_evidence: list[str] = []
    for case in m8.get("details", {}).get("cases", []):
        value = case.get("value")
        if case.get("status") == "observed" and isinstance(value, Mapping):
            decision_evidence.append(
                f"{case.get('details', {}).get('run', 'T4')}: faultKind={value.get('faultKind')} "
                f"mp4Unfinalized={value.get('mp4Unfinalized')}"
            )
        elif case.get("status") == "fail":
            child_evidence.append("M8 natural/C++ exception safety threshold failed")
    if _bool_trigger(m7):
        child_evidence.append("M7 memory threshold failed")
    if _bool_trigger(m10):
        child_evidence.append("M10 loading failure was not isolated")

    failed_m1_scenarios = {
        str(case.get("details", {}).get("scenario"))
        for case in m1.get("details", {}).get("cases", [])
        if case.get("status") == "fail" and case.get("details", {}).get("scenario")
    }
    for scenario in sorted(failed_m1_scenarios):
        g0 = [run for run in runs if run.scenario == scenario and run.group == "G0"]
        g1 = [run for run in runs if run.scenario == scenario and run.group == "G1"]
        g2 = [run for run in runs if run.scenario == scenario and run.group == "G2"]
        g0_pairs = [pair for run in g0 if (pair := _event_ratio(run)) is not None]
        g1_pairs = [pair for run in g1 if (pair := _event_ratio(run)) is not None]
        g2_pairs = [pair for run in g2 if (pair := _event_ratio(run)) is not None]
        if not g0_pairs or not g1_pairs or not g2_pairs:
            continue
        if not all(pair.exact for pair in (*g0_pairs, *g1_pairs, *g2_pairs)):
            continue
        g0_count, g0_frames = _ratio_totals(g0_pairs)
        g1_count, g1_frames = _ratio_totals(g1_pairs)
        g2_count, g2_frames = _ratio_totals(g2_pairs)
        g0_ratio = g0_count / g0_frames
        g1_ratio = g1_count / g1_frames
        g2_ratio = g2_count / g2_frames
        required = max(0.001, 0.5 * (g1_ratio - g0_ratio))
        if g1_ratio - g2_ratio >= required:
            child_evidence.append(
                f"{scenario}: exact G2 ratio is sufficiently lower than G1 "
                f"({g1_ratio - g2_ratio:.6f} >= {required:.6f})"
            )
    child_status = (
        "needs_user_decision"
        if decision_evidence
        else "yes"
        if child_evidence
        else "insufficient_data"
        if any(metrics[name].get("status") == "insufficient_data" for name in ("M1", "M7", "M8", "M10"))
        else "no"
    )

    def ratio_trigger(metric: Mapping[str, Any], threshold: float) -> list[str]:
        evidence: list[str] = []
        for case in metric.get("details", {}).get("cases", []):
            value = case.get("value")
            if isinstance(value, Mapping) and _as_number(value.get("ratio")) is not None and float(value["ratio"]) > threshold:
                evidence.append(str(case.get("details", {}).get("scenario", case.get("reason", "ratio"))))
        return evidence

    drop_archive_evidence = ratio_trigger(m4, 0.01)
    archive_evidence = list(drop_archive_evidence)
    omission_states: list[str] = []
    for case in m5.get("details", {}).get("cases", []):
        scenario = case.get("details", {}).get("scenario", "")
        if scenario not in {"T2", "T3"}:
            continue
        value = case.get("value")
        omission = value.get("omission") if isinstance(value, Mapping) else None
        omission_status = str(omission.get("status", "insufficient_data")) if isinstance(omission, Mapping) else "insufficient_data"
        omission_states.append(omission_status)
        if omission_status == "fail":
            archive_evidence.append(f"{scenario}: M5 omission rate > 2%")
    if not omission_states and any(run.scenario in {"T2", "T3"} for run in runs):
        omission_states.append("insufficient_data")
    if archive_evidence:
        archive_status = "yes"
    elif m4.get("status") == "insufficient_data" or "insufficient_data" in omission_states:
        archive_status = "insufficient_data"
    else:
        archive_status = "no"

    refine_evidence: list[str] = []
    refine_insufficient = False
    for case in m5.get("details", {}).get("cases", []):
        value = case.get("value")
        cer_delta = value.get("cerDelta") if isinstance(value, Mapping) else None
        if isinstance(cer_delta, Mapping):
            if cer_delta.get("status") == "fail":
                refine_evidence.append("M5 CER delta > 3 percentage points")
            elif cer_delta.get("status") == "insufficient_data":
                refine_insufficient = True
        elif isinstance(value, Mapping) and _as_number(value.get("cerDeltaPercentagePoints")) is not None:
            if float(value["cerDeltaPercentagePoints"]) > 3.0:
                refine_evidence.append("M5 CER delta > 3 percentage points")
    if any(_as_bool(_run_metadata(run, "requireComplete", "userRequiresComplete")) for run in runs):
        if archive_status == "yes":
            refine_evidence.extend(drop_archive_evidence)
        elif archive_status == "insufficient_data":
            refine_insufficient = True
    if refine_evidence:
        refine_evidence.append("depends on WavArchiveSink")
    refine_status = "yes" if refine_evidence else ("insufficient_data" if refine_insufficient else "no")

    timeline_status = (
        "yes"
        if _bool_trigger(m9)
        else "insufficient_data"
        if m9.get("status") == "insufficient_data"
        else "no"
    )
    timeline_evidence = ["M9 timeline threshold failed"] if timeline_status == "yes" else []

    calibration_evidence: list[str] = []
    for case in m3.get("details", {}).get("cases", []):
        value = case.get("value")
        if case.get("status") == "fail" and isinstance(value, Mapping) and _as_number(value.get("p95Sec")) is not None and float(value["p95Sec"]) > 6:
            calibration_evidence.append("M3 p95 > 6 seconds")
    m5_omission_insufficient = "insufficient_data" in omission_states
    m5_omission_fail = "fail" in omission_states
    if m3.get("status") == "fail" and m4.get("status") == "pass" and not m5_omission_fail and not m5_omission_insufficient:
        calibration_status = "yes" if calibration_evidence else "no"
    elif m3.get("status") == "insufficient_data" or m4.get("status") == "insufficient_data" or m5_omission_insufficient:
        calibration_status = "insufficient_data"
    else:
        calibration_status = "no"

    return {
        "ChildProcessBackend": {"status": child_status, "evidence": child_evidence + decision_evidence, "interface": "IAsrBackend"},
        "WavArchiveSink": {"status": archive_status, "evidence": archive_evidence, "interface": "IAudioArchiveSink"},
        "ArchiveRefineFinalizer": {"status": refine_status, "evidence": refine_evidence, "interface": "IOfflineSubtitleFinalizer"},
        "ITimelineMapper extension": {"status": timeline_status, "evidence": timeline_evidence, "interface": "ITimelineMapper"},
        "LagPolicy calibration only": {"status": calibration_status, "evidence": calibration_evidence, "interface": "LagPolicy"},
    }


def _prepare_runs(specs: Sequence[RunSpec]) -> list[RunSpec]:
    for spec in specs:
        spec._parsed_log = parse_log(spec.log_path)  # type: ignore[attr-defined]
    return list(specs)


def evaluate_matrix(specs: Sequence[RunSpec], match_threshold: float = 0.2) -> dict[str, Any]:
    """Evaluate already-loaded run specifications; useful for offline tests."""

    runs = _prepare_runs(specs)
    metrics = _evaluate_metrics(runs, match_threshold)
    valid_runs = [run for run in runs if _is_valid_run(run)]
    activation = _evaluate_activation(valid_runs, metrics)
    statuses = [metric.get("status") for metric in metrics.values()]
    if "fail" in statuses:
        overall = "fail"
    elif "insufficient_data" in statuses:
        overall = "insufficient_data"
    else:
        overall = "pass"
    return {
        "schema": "obs-gap-eval/v1",
        "overall": overall,
        "summary": {
            "status": overall,
            "runCount": len(runs),
            "validRunCount": len(valid_runs),
            "invalidRunCount": len(runs) - len(valid_runs),
            "scenarios": sorted({run.scenario for run in runs}),
            "groups": sorted({run.group for run in runs}),
            "metricsFail": sum(status == "fail" for status in statuses),
            "metricsInsufficient": sum(status == "insufficient_data" for status in statuses),
            "metricsPass": sum(status == "pass" for status in statuses),
        },
        "runs": [
            {
                "key": run.key,
                "scenario": run.scenario,
                "group": run.group,
                "run": run.run,
                "manifest": str(run.manifest_path) if run.manifest_path else None,
                "log": str(run.log_path) if run.log_path else None,
                "srt": str(run.srt_path) if run.srt_path else None,
                "valid": _is_valid_run(run),
                "invalidReason": _invalid_reason(run),
            }
            for run in runs
        ],
        "metrics": metrics,
        "activation": activation,
    }


def _status_text(metric: Mapping[str, Any]) -> str:
    return str(metric.get("status", "insufficient_data")).upper()


def render_markdown(result: Mapping[str, Any]) -> str:
    lines = [
        "# OBS P6 Gap Evaluation",
        "",
        f"- Overall: **{result.get('overall', 'insufficient_data')}**",
        f"- Runs: `{result.get('summary', {}).get('runCount', 0)}`",
        "",
        "## Metrics",
        "",
        "| Metric | Status | Value / threshold |",
        "|---|---|---|",
    ]
    for name in [f"M{index}" for index in range(1, 11)]:
        metric = result.get("metrics", {}).get(name, {})
        value = json.dumps(metric.get("value"), ensure_ascii=False, sort_keys=True)
        threshold = json.dumps(metric.get("threshold"), ensure_ascii=False, sort_keys=True)
        lines.append(f"| {name} | **{_status_text(metric)}** | `{value}` / `{threshold}` |")
        if metric.get("reason"):
            lines.append(f"|  |  | {metric['reason']} |")
    lines.extend(["", "## Activation", "", "| Reserved interface | Conclusion | Evidence |", "|---|---|---|"])
    for name, decision in result.get("activation", {}).items():
        evidence = "; ".join(str(item) for item in decision.get("evidence", [])) or "none"
        lines.append(f"| {name} | **{str(decision.get('status', 'insufficient_data')).upper()}** | {evidence} |")
    lines.extend(["", "## Runs", "", "| Scenario | Group | Run | Log | SRT |", "|---|---|---:|---|---|"])
    for run in result.get("runs", []):
        lines.append(
            f"| {run.get('scenario')} | {run.get('group')} | {run.get('run')} | "
            f"`{run.get('log') or ''}` | `{run.get('srt') or ''}` |"
        )
    return "\n".join(lines) + "\n"


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        description="Parse OBS/legacy comparison logs and evaluate P6 metrics M1-M10. Missing data is insufficient_data, not pass."
    )
    parser.add_argument("input", nargs="?", help="matrix output directory or manifest.json")
    parser.add_argument("--root", "--matrix", dest="root", help="matrix output directory or manifest.json")
    parser.add_argument("--manifest", action="append", help="explicit manifest.json; repeatable")
    parser.add_argument("--log", action="append", help="explicit log file; repeatable")
    parser.add_argument("--srt", action="append", help="explicit finished SRT, aligned with --log")
    parser.add_argument("--reference", "--reference-text", dest="reference", action="append", help="reference text/SRT, aligned with --log")
    parser.add_argument("--offline-srt", action="append", help="offline full-recognition SRT, aligned with --log")
    parser.add_argument("--memory-csv", action="append", help="memory sample CSV, aligned with --log")
    parser.add_argument("--scenario", action="append", help="scenario filter, e.g. T1,T2")
    parser.add_argument("--group", action="append", help="group filter, e.g. G1")
    parser.add_argument("--output", help="write Markdown/JSON to this file instead of stdout")
    parser.add_argument("--json", action="store_true", help="emit JSON instead of Markdown")
    parser.add_argument("--match-threshold", type=float, default=0.2, help="normalized edit-distance threshold for reference sentence matching (default: 0.2)")
    parser.add_argument("--max-lag-ms", type=int, default=8000, help="fallback maxLagMs for explicit inputs (default: 8000)")
    parser.add_argument("--fps", type=float, help="fallback video FPS for explicit inputs")
    parser.add_argument("--reference-inline", help="one or more reference sentences separated by newlines")
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    if args.input and args.root:
        parser.error("use positional input or --root, not both")
    if not 0 <= args.match_threshold <= 1:
        parser.error("--match-threshold must be between 0 and 1")
    try:
        specs = load_run_specs(args)
        result = evaluate_matrix(specs, args.match_threshold)
    except InputError as error:
        print(f"obs_gap_eval: {error}", file=sys.stderr)
        return 2
    content = json.dumps(result, ensure_ascii=False, indent=2, sort_keys=True) + "\n" if args.json else render_markdown(result)
    if args.output:
        output = Path(args.output)
        try:
            output.parent.mkdir(parents=True, exist_ok=True)
            output.write_text(content, encoding="utf-8")
        except OSError as error:
            print(f"obs_gap_eval: cannot write output: {error}", file=sys.stderr)
            return 2
    else:
        print(content, end="")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
