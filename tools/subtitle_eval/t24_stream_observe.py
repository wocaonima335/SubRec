#!/usr/bin/env python3
"""从一个或多个 SubRec 应用日志提取 T24 观测值；默认向 stdout 写 JSON。

按文件、应用启动或 AutoTest 运行、job 分组。无 job 的 AutoTest 摘要归到本次
运行最近的 Job；无上下文时保留 job=null。未测得的量为 null，事件只计可见次数。
CPU 按样本汇总，P95 线性插值；rtf 为 load 的 EWMA 样本均值，streamRtf 按音频
时长合并各次 open，汇总的 RTF 均值按 Job 计算。往返仅计直接的 L0→L1→L0，按
降级原因归类。killStallSec 是 Trail 可见的下界，未闭合超线段的时长为 null。
CPU 的 0 按日志原值统计（可能代表未测）。每次流式 open 只取最后的累计摘要，
尾部明细只补计事件；缺最终摘要时 streamRtfLowerBound 为 true。没有 AutoTest
摘要时仅从日志行补出 streamKills 和首个 streamFallbackReason。
"""

import argparse
from collections import Counter
import csv
import json
import math
from pathlib import Path
import re
from statistics import mean
import sys


MARKER = re.compile(r"\[SubDiag:(\w+)\]\s*(.*)")
APP_START = re.compile(r"\[Logging\] level=(?:info frame_debug=off|debug frame_debug=on)\s*$")
FIELD = re.compile(r'(?<!\S)(\w+)=\s*("(?:[^"\\]|\\.)*"|[^\s="]+)(?=\s|$)')
HOST_EVENT = re.compile(r"^monoMs=\d+\s+job=\d+\s+(start|stream (?:jump|slowStep|summary|capped))\b")
METRICS = ("streamN", "streamLagMax", "streamRevisions", "streamFallbackReason", "streamKills")
CANDIDATES = ("stalled", "progress", "fire", "na")
NA_REASONS = ("genChanged", "noAdvance", "committedFlat", "other")


def fields(payload):
    """兼容 QDebug 的 `key= value`、F8 的空 why= 和 AutoTest 的 JSON 字符串。"""
    result = {}
    for key, token in FIELD.findall(payload):
        if token.startswith('"'):
            try:
                result[key] = json.loads(token)
            except ValueError:
                continue
        else:
            result[key] = token
    return result


def number(values, key):
    token = values.get(key)
    if token is not None:
        try:
            if token.isdecimal():
                return int(token)
            value = float(token)
            if math.isfinite(value):
                return value
        except ValueError:
            pass
    return None


def measured(values, operation=mean):
    samples = [value for value in values if value is not None]
    return operation(samples) if samples else None


def p95(values):
    ordered = sorted(values)
    index = (len(ordered) - 1) * 95 / 100
    low, high = math.floor(index), math.ceil(index)
    return ordered[low] + (ordered[high] - ordered[low]) * (index - low)


def stall_seconds(payload, gen):
    """以末尾连续相同 u 的采样跨度为停滞下界；v 表示 lag 是否有效，不是 u。"""
    try:
        samples = json.loads(payload)
    except ValueError:
        return None
    if not isinstance(samples, list) or not all(isinstance(item, dict) for item in samples):
        return None
    if any("g" in item for item in samples):
        start = len(samples)
        while start and str(samples[start - 1].get("g")) == gen:
            start -= 1
        samples = samples[start:]
    if len(samples) < 2 or any(type(item.get("u")) is not int or type(item.get("dt")) is not int for item in samples):
        return None
    if samples[-1]["dt"] != 0 or any(left["dt"] > right["dt"] for left, right in zip(samples, samples[1:])):
        return None
    earliest = 0
    for item in reversed(samples):
        if item["u"] != samples[-1]["u"]:
            break
        earliest = item["dt"]
    return -earliest / 1000


def na_reason(values):
    if number(values, "dUpto") == -1:
        return "genChanged"
    if number(values, "sinceAdvanceMs") == -1:
        return "noAdvance"
    committed = number(values, "dCommitted")
    return "committedFlat" if committed is not None and committed <= 0 else "other"


def unclassified_kills(stream_kills, f8_kills):
    return None if stream_kills is None or f8_kills is None else stream_kills - f8_kills


class StreamOpen:
    def __init__(self):
        self.lines = 0
        self.seq = None
        self.final = False
        self.summary = None
        self.details = []

    def snapshot(self, values, seq):
        self.lines += 1
        self.seq = seq
        self.final = seq is None or values.get("final") == "1"
        self.summary = {key: number(values, key) for key in
                        ("jumps", "skippedMs", "slowSteps", "maxStepMs", "decodeMsTotal", "audioMs")}
        self.details.clear()


class Job:
    def __init__(self, path, run, job_id):
        self.identity = {"source": str(path), "run": run, "job": job_id}
        self.metrics = {}
        self.line_kills = 0
        self.fallback_reason = None
        self.loads = []
        self.down, self.up, self.returns = Counter(), Counter(), Counter()
        self.pending_reason = None
        self.kills = []
        self.bands = []
        self.band_gen = None
        self.gaps = set()
        self.f8_capped = self.f8_kill_after_cap = self.host_capped = False
        self.opens = []

    def level(self, values):
        before, after = values.get("from"), values.get("to")
        if before == after:
            return
        reason = values.get("reason", "")
        if (before, after) == ("0", "1"):
            self.down[reason] += 1
            self.pending_reason = reason
        else:
            if (before, after) == ("1", "0"):
                self.up[reason] += 1
                if self.pending_reason is not None:
                    self.returns[self.pending_reason] += 1
            self.pending_reason = None

    def f8(self, values, line_no):
        event, gen = values.get("event"), values.get("gen")
        if (number(values, "tickGapMs") or 0) > 2000:
            self.gaps.add((gen, values.get("utcMs", line_no)))
        if event == "capped":
            self.f8_capped = True
            return
        if event not in ("over", "kill", "end"):
            return
        duration = number(values, "bandMs")
        if self.band_gen is None or (event != "end" and (self.band_gen != gen or duration == 0)):
            self.bands.append(None)
        self.band_gen = gen if event == "over" else None
        if event != "over" and duration is not None:
            self.bands[-1] = duration / 1000
        if event == "kill":
            cand = values.get("cand")
            if cand not in CANDIDATES:
                cand = "na"
            self.f8_kill_after_cap |= self.f8_capped
            self.kills.append({"gen": gen, "cand": cand, "stallSec": None,
                               "naReason": na_reason(values) if cand == "na" else None})

    def host_event(self, event, values):
        """按 start、最终行和序号回退划分 open；首条摘要覆盖此前明细。"""
        if event == "stream capped":
            self.host_capped = True
            if "jumps" not in values:
                return
        current = self.opens[-1] if self.opens else None
        seq = number(values, "seq")
        if (event == "start" or current is None or current.final or
                (event == "stream summary" and current.lines and (seq is None or seq == 1 or seq <= current.seq))):
            current = StreamOpen()
            self.opens.append(current)
        if event == "stream jump":
            current.details.append({"jumps": 1, "skippedMs": number(values, "skippedMs"), "slowSteps": 0})
        elif event == "stream slowStep":
            current.details.append({"jumps": 0, "skippedMs": 0, "slowSteps": 1, "maxStepMs": number(values, "ms")})
        elif event == "stream summary":
            current.snapshot(values, seq)

    def row(self):
        final = measured(load["rtf"] for load in self.loads)
        summaries = [opened.summary for opened in self.opens if opened.lines]
        timed = [entry for entry in summaries if (entry["audioMs"] or 0) > 0 and entry["decodeMsTotal"] is not None]
        stream = (sum(entry["decodeMsTotal"] for entry in timed) / sum(entry["audioMs"] for entry in timed)
                  if timed else None)
        metrics = self.metrics or {"streamKills": self.line_kills, "streamFallbackReason": self.fallback_reason}
        active_opens = sum(1 for opened in self.opens if opened.lines > 0 or opened.details)
        final_opens = sum(opened.final for opened in self.opens)
        return {
            **self.identity, **{key: metrics.get(key) for key in METRICS},
            "metricsSource": "summary" if self.metrics else "lines",
            "unclassifiedKills": unclassified_kills(metrics["streamKills"], len(self.kills)),
            "rtf": final, "streamRtf": stream,
            "totalRtf": final + stream if final is not None and stream is not None else None,
            "summaryLines": sum(opened.lines for opened in self.opens),
            "summaryOpens": len(summaries), "summaryFinalOpens": final_opens,
            "summaryFinal": final_opens == len(summaries) if summaries else None,
            "streamRtfLowerBound": final_opens < active_opens if active_opens else None,
            "f8Capped": self.f8_capped, "hostCapped": self.host_capped,
            "f8KillAfterCap": self.f8_kill_after_cap,
            **observations([self]),
        }


def read_jobs(path):
    jobs, current_run = [], {}
    latest = None
    run = 1
    with path.open(encoding="utf-8-sig", errors="replace") as log:
        for line_no, line in enumerate(log, 1):
            match = MARKER.search(line)
            if APP_START.search(line) or (match and match[1] == "autotest" and fields(match[2]).get("event") == "starting"):
                if current_run or latest:
                    run += 1
                current_run.clear()
                latest = None
                continue
            if not match:
                continue
            tag, payload = match.groups()
            if tag not in ("load", "finish", "stream", "streamF8", "streamF8Trail", "host"):
                continue
            host_event = HOST_EVENT.match(payload) if tag == "host" else None
            if tag == "host" and not host_event:
                continue
            if tag == "streamF8Trail":
                payload, _, samples = payload.partition(" samples=")
            values = fields(payload)
            if tag == "stream" and payload.startswith("streamN="):
                if latest is None or latest.metrics:
                    latest = Job(path, run, None)
                    jobs.append(latest)
                latest.metrics = {key: values.get(key) if key == "streamFallbackReason" else number(values, key)
                                  for key in METRICS}
                continue
            job_id = number(values, "job")
            if not isinstance(job_id, int) or job_id <= 0 or (tag == "stream" and payload.startswith("stale-gen ")):
                continue
            if job_id not in current_run:
                current_run[job_id] = Job(path, run, job_id)
                jobs.append(current_run[job_id])
            latest = current_run[job_id]
            if tag == "load":
                latest.loads.append({key: number(values, key) for key in ("hostCpuCores", "sysCpu", "rtf")})
            elif tag == "finish" and payload.startswith("level "):
                latest.level(values)
            elif tag == "stream" and payload.startswith("kill "):
                latest.line_kills += 1
            elif tag == "stream" and payload.startswith("fallback ") and latest.fallback_reason is None:
                latest.fallback_reason = values.get("reason")
            elif tag == "streamF8":
                latest.f8(values, line_no)
            elif tag == "streamF8Trail" and latest.kills:
                kill = latest.kills[-1]
                if kill["gen"] == values.get("gen") and kill["stallSec"] is None:
                    kill["stallSec"] = stall_seconds(samples, kill["gen"])
            elif host_event:
                latest.host_event(host_event[1], values)
    return jobs


def observations(jobs):
    loads = [load for job in jobs for load in job.loads]
    kills = [kill for job in jobs for kill in job.kills]
    candidates = Counter(kill["cand"] for kill in kills)
    reasons = Counter(kill["naReason"] for kill in kills if kill["cand"] == "na")
    bands = [duration for job in jobs for duration in job.bands]
    opens = [opened for job in jobs for opened in job.opens]
    host = [opened.summary for opened in opens if opened.lines]
    host.extend(entry for opened in opens for entry in opened.details)
    skipped = measured((entry["skippedMs"] for entry in host), sum)
    returns = sum((job.returns for job in jobs), Counter())
    result = {
        "l0ToL1": sum((job.down for job in jobs), Counter()),
        "l1ToL0": sum((job.up for job in jobs), Counter()),
        "roundTrips": sum(returns.values()), "roundTripsByReason": returns,
        "f8Kills": len(kills), "cand": {key: candidates[key] for key in CANDIDATES},
        "naReason": {key: reasons[key] for key in NA_REASONS},
        "progressShare": candidates["progress"] / len(kills) if kills else None,
        "killStallSec": [kill["stallSec"] for kill in kills],
        "bandCount": len(bands), "bandDurationsSec": bands,
        "bandMeanSec": measured(bands), "bandP95Sec": measured(bands, p95), "bandMaxSec": measured(bands, max),
        "tickGaps": sum(len(job.gaps) for job in jobs),
        "jumps": measured((entry["jumps"] for entry in host), sum),
        "skippedSec": skipped / 1000 if skipped is not None else None,
        "slowSteps": measured((entry["slowSteps"] for entry in host), sum),
        "maxStepMs": measured((entry.get("maxStepMs") for entry in host), max),
    }
    for key in ("hostCpuCores", "sysCpu"):
        samples = [load[key] for load in loads]
        result[key + "Mean"] = measured(samples)
        result[key + "P95"] = measured(samples, p95)
    return result


def analyze(paths):
    jobs = [job for path in paths for job in read_jobs(path)]
    if not jobs:
        raise ValueError("未找到字幕 Job 或 AutoTest 流式摘要")
    rows = [job.row() for job in jobs]
    summary = {"jobCount": len(rows), **observations(jobs)}
    for key in ("streamN", "streamLagMax", "streamRevisions", "streamKills"):
        summary[key] = measured((row[key] for row in rows), max if key == "streamLagMax" else sum)
    reasons = Counter(row["streamFallbackReason"] for row in rows if row["streamFallbackReason"] is not None)
    summary["streamFallbackReasons"] = reasons or None
    for key in ("rtf", "streamRtf", "totalRtf"):
        summary[key + "Mean"] = measured(row[key] for row in rows)
    for key in ("summaryLines", "summaryOpens", "summaryFinalOpens"):
        summary[key] = sum(row[key] for row in rows)
    for key in ("f8Capped", "hostCapped", "f8KillAfterCap", "summaryFinal", "streamRtfLowerBound"):
        summary[key + "Jobs"] = sum(row[key] is True for row in rows)
    summary["metricsSources"] = Counter(row["metricsSource"] for row in rows)
    summary["unclassifiedKills"] = unclassified_kills(summary["streamKills"], summary["f8Kills"])
    return {"jobs": rows, "summary": summary}


def write_csv(report, path):
    columns = list(dict.fromkeys(["scope", *report["jobs"][0], *report["summary"]]))
    with path.open("w", encoding="utf-8-sig", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=columns)
        writer.writeheader()
        for scope, rows in (("job", report["jobs"]), ("summary", [report["summary"]])):
            for row in rows:
                values = {key: json.dumps(value, ensure_ascii=False) if isinstance(value, (dict, list)) else value
                          for key, value in row.items()}
                writer.writerow({"scope": scope, **values})


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("logs", type=Path, nargs="+", help="SubRec 应用日志（UTF-8）")
    parser.add_argument("-o", "--output", type=Path, help="输出 JSON 文件，默认 stdout")
    parser.add_argument("--csv", type=Path, help="另写 CSV，数组和按原因计数列采用 JSON")
    args = parser.parse_args()
    try:
        report = analyze(args.logs)
        payload = json.dumps(report, ensure_ascii=False, indent=2, allow_nan=False) + "\n"
        if args.csv:
            write_csv(report, args.csv)
        if args.output:
            args.output.write_text(payload, encoding="utf-8")
        else:
            sys.stdout.buffer.write(payload.encode("utf-8"))
        return 0
    except (OSError, ValueError) as exc:
        print(f"分析失败: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
