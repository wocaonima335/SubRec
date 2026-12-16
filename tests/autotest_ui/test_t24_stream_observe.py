"""只用合成应用日志，逐字段验证 T24 报告及命令行输出。"""

import csv
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest


SCRIPT = Path(__file__).resolve().parents[2] / "tools/subtitle_eval/t24_stream_observe.py"
SAMPLES = Path(__file__).resolve().parent / "samples"
STREAM = SAMPLES / "t24_stream.txt"
KILL = SAMPLES / "t24_kill.txt"
BASELINE = SAMPLES / "t24_baseline.txt"


class T24StreamObserveTests(unittest.TestCase):
    def run_tool(self, *args):
        result = subprocess.run([sys.executable, str(SCRIPT), *map(str, args)],
                                capture_output=True, encoding="utf-8")
        self.assertEqual(result.returncode, 0, result.stderr)
        return result.stdout

    def analyze_text(self, text):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "SubRec.log"
            path.write_text(text, encoding="utf-8-sig")
            return json.loads(self.run_tool(path))

    def test_stream_job(self):
        report = json.loads(self.run_tool(STREAM))
        self.assertEqual(report["jobs"], [{
            "source": str(STREAM), "run": 1, "job": 1,
            "streamN": 12, "streamLagMax": 5, "streamRevisions": 1, "streamFallbackReason": "", "streamKills": 0,
            "hostCpuCoresMean": 1, "hostCpuCoresP95": 1.45, "sysCpuMean": 50, "sysCpuP95": 77,
            "rtf": 0.2, "streamRtf": 0.25, "totalRtf": 0.45,
            "l0ToL1": {"streamLag": 1}, "l1ToL0": {"lag": 1}, "roundTrips": 1,
            "roundTripsByReason": {"streamLag": 1}, "f8Capped": False, "hostCapped": False,
            "f8Kills": 0, "cand": {"stalled": 0, "progress": 0, "fire": 0, "na": 0},
            "progressShare": None, "killStallSec": [], "tickGaps": 0,
            "bandCount": 2, "bandDurationsSec": [3, 11], "bandMeanSec": 7, "bandP95Sec": 10.6, "bandMaxSec": 11,
            "jumps": 1, "skippedSec": 3.5, "slowSteps": 1, "maxStepMs": 1500,
        }])

    def test_multiple_logs_kill_trail_and_baseline(self):
        report = json.loads(self.run_tool(STREAM, KILL, BASELINE))
        self.assertEqual([(row["source"], row["job"]) for row in report["jobs"]],
                         [(str(path), 1) for path in (STREAM, KILL, BASELINE)])
        killed, baseline = report["jobs"][1:]
        self.assertEqual(killed["streamFallbackReason"], "kill")
        self.assertEqual(killed["killStallSec"], [4.5])
        self.assertEqual(killed["tickGaps"], 1)
        self.assertEqual(killed["bandDurationsSec"], [5.5])
        self.assertEqual(killed["slowSteps"], 1)
        self.assertEqual(killed["maxStepMs"], 2400)
        self.assertEqual(baseline["streamN"], 0)
        self.assertEqual(baseline["sysCpuMean"], 0)
        self.assertEqual(baseline["bandCount"], 0)
        for key in ("jumps", "skippedSec", "slowSteps", "maxStepMs", "bandMeanSec", "bandP95Sec", "bandMaxSec"):
            self.assertIsNone(baseline[key])
        for row in (killed, baseline):
            self.assertIsNone(row["streamRtf"])
            self.assertIsNone(row["totalRtf"])
        self.assertEqual(report["summary"], {
            "jobCount": 3, "streamN": 17, "streamLagMax": 11.5, "streamRevisions": 3,
            "streamFallbackReasons": {"": 2, "kill": 1}, "streamKills": 1,
            "hostCpuCoresMean": 1, "hostCpuCoresP95": 1.925, "sysCpuMean": 37.5, "sysCpuP95": 75.5,
            "rtfMean": 0.8 / 3, "streamRtfMean": 0.25, "totalRtfMean": 0.45,
            "l0ToL1": {"streamLag": 1}, "l1ToL0": {"lag": 1}, "roundTrips": 1,
            "roundTripsByReason": {"streamLag": 1}, "f8CappedJobs": 0, "hostCappedJobs": 0,
            "f8Kills": 1, "cand": {"stalled": 1, "progress": 0, "fire": 0, "na": 0},
            "progressShare": 0, "killStallSec": [4.5], "tickGaps": 1,
            "bandCount": 3, "bandDurationsSec": [3, 11, 5.5], "bandMeanSec": 6.5,
            "bandP95Sec": 10.45, "bandMaxSec": 11, "jumps": 1, "skippedSec": 3.5,
            "slowSteps": 2, "maxStepMs": 2400,
        })

    def test_manual_jobs_and_trail_matching(self):
        report = self.analyze_text('''[SubDiag:streamF8] event=kill utcMs=1 job=1 gen=1 bandMs=0 f8=1 cand=progress
[SubDiag:streamF8] event=kill utcMs=2 job=2 gen=2 bandMs=1000 f8=1 cand=na
[SubDiag:streamF8Trail] job=1 gen=1 samples=[{"dt":-1000,"u":16000},{"dt":0,"u":32000}]
[SubDiag:streamF8Trail] job=2 gen=1 samples=[{"dt":-1000,"u":0},{"dt":0,"u":0}]
[SubDiag:streamF8] event=kill utcMs=3 job=3 gen=1 bandMs=1000 f8=1 cand=fire
[SubDiag:streamF8Trail] job=3 gen=1 samples=[{"dt":-1000,"u":0},
[SubDiag:stream] kill utcMs= 3 job= 3 streamLagSec= 11 committed= 176000 streamUpto= 0
''')
        self.assertEqual([row["job"] for row in report["jobs"]], [1, 2, 3])
        for key in ("streamN", "streamLagMax", "streamRevisions", "streamFallbackReason", "streamKills",
                    "rtf", "hostCpuCoresMean", "sysCpuP95"):
            self.assertIsNone(report["jobs"][2][key])
        summary = report["summary"]
        self.assertEqual(summary["f8Kills"], 3)
        self.assertEqual(summary["cand"], {"progress": 1, "fire": 1, "stalled": 0, "na": 1})
        self.assertEqual(summary["progressShare"], 1 / 3)
        self.assertEqual(summary["killStallSec"], [0, None, None])
        self.assertEqual(summary["bandDurationsSec"], [0, 1, 1])
        self.assertIsNone(summary["streamKills"])

    def test_reopen_cap_and_unfinished_band(self):
        report = self.analyze_text('''[SubDiag:host] monoMs=1 job=4 stream jump utt=1 fromPos=0 toPos=56000 committed=64000 skippedMs=3500
[SubDiag:host] monoMs=2 job=4 stream summary jumps=600 skippedMs=2100000 slowSteps=0 maxStepMs=90 decodeMsTotal=500 audioMs=1000
[SubDiag:host] monoMs=2 job=4 stream capped
[SubDiag:host] monoMs=3 job=4 stream summary jumps=0 skippedMs=0 slowSteps=0 maxStepMs=30 decodeMsTotal=300 audioMs=3000
[SubDiag:streamF8] event=over utcMs=10 job=4 gen=1 bandMs=0 tickGapMs=1000
[SubDiag:streamF8] event=end utcMs=3010 job=4 gen=2 bandMs=3000 tickGapMs=3000
[SubDiag:streamF8] event=over utcMs=3010 job=4 gen=2 bandMs=0 tickGapMs=3000
[SubDiag:streamF8] event=capped utcMs=4010 job=4 gen=2 bandMs=1000 tickGapMs=1000
[SubDiag:host] monoMs=5 job=5 stream summary jumps=0 skippedMs=0 slowSteps=0 maxStepMs=0 decodeMsTotal=0 audioMs=0
''')
        first, second = report["jobs"]
        self.assertEqual(first["streamRtf"], 0.2)
        self.assertIsNone(first["totalRtf"])
        self.assertIsNone(second["streamRtf"])
        self.assertEqual(first["jumps"], 600)
        self.assertEqual(first["skippedSec"], 2100)
        self.assertEqual(first["maxStepMs"], 90)
        self.assertEqual(first["tickGaps"], 1)
        self.assertEqual(first["bandDurationsSec"], [3, None])
        self.assertEqual(first["bandMeanSec"], 3)
        self.assertEqual(report["summary"]["f8CappedJobs"], 1)
        self.assertEqual(report["summary"]["hostCappedJobs"], 1)

    def test_direct_round_trips_only(self):
        transitions = [(0, 1, "sysCpu"), (1, 1, "sysCpu"), (1, 0, "lag"), (0, 1, "rtf"),
                       (1, 2, "lag"), (2, 1, "lag"), (1, 0, "lag"), (0, 1, "lag")]
        text = "\n".join(f'[SubDiag:finish] level utcMs= 1 job= 2 from= {before} to= {after} reason= "{reason}"'
                         for before, after, reason in transitions)
        job = self.analyze_text(text)["jobs"][0]
        self.assertEqual(job["l0ToL1"], {"sysCpu": 1, "rtf": 1, "lag": 1})
        self.assertEqual(job["l1ToL0"], {"lag": 2})
        self.assertEqual(job["roundTrips"], 1)
        self.assertEqual(job["roundTripsByReason"], {"sysCpu": 1})

    def test_appended_runs_and_quoted_summary(self):
        reason = '回退 "load"\\目录\n samples=1 streamKills=99'
        summary = ('[SubDiag:stream] streamN=0 streamLagMax=0 streamRevisions=0 streamFallbackReason='
                   + json.dumps(reason, ensure_ascii=False) + ' streamKills=0\n')
        anonymous = self.analyze_text(summary)["jobs"][0]
        self.assertIsNone(anonymous["job"])
        self.assertEqual(anonymous["streamFallbackReason"], reason)
        self.assertEqual(anonymous["streamKills"], 0)
        text = BASELINE.read_text(encoding="utf-8") + STREAM.read_text(encoding="utf-8")
        rows = self.analyze_text(text)["jobs"]
        self.assertEqual([(row["run"], row["job"], row["streamN"]) for row in rows], [(1, 1, 0), (2, 1, 12)])

    def test_manual_restarts_and_missing_summary(self):
        report = self.analyze_text('''2026-12-16 10:20:00.000 [Logging] level=info frame_debug=off
[SubDiag:load] utcMs= 1 job= 1 level= 0 lagSec= 1 rtf= 1.5e-1 sysCpu= 20 hostCpuCores= 0.5
[SubDiag:host] monoMs=5000 job=1 stream jump utt=1 fromPos=0 toPos=56000 committed=64000 skippedMs=3500
2026-12-16 10:25:00.000 [Logging] level=debug frame_debug=on
[SubDiag:load] utcMs= 2 job= 1 level= 0 lagSec= 0 rtf= 0.3 sysCpu= 10 hostCpuCores= 1
''')
        first, second = report["jobs"]
        self.assertEqual((first["job"], first["run"], first["rtf"]), (1, 1, 0.15))
        self.assertEqual((second["job"], second["run"], second["rtf"]), (1, 2, 0.3))
        self.assertEqual(first["jumps"], 1)
        self.assertEqual(first["skippedSec"], 3.5)
        self.assertIsNone(first["maxStepMs"])
        self.assertIsNone(second["jumps"])

    def test_json_and_csv_files(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / "report.json"
            table = Path(directory) / "report.csv"
            self.assertEqual(self.run_tool(STREAM, KILL, "-o", output, "--csv", table), "")
            report = json.loads(output.read_text(encoding="utf-8"))
            with table.open(encoding="utf-8-sig", newline="") as handle:
                rows = list(csv.DictReader(handle))
            self.assertEqual([row["scope"] for row in rows], ["job", "job", "summary"])
            self.assertEqual(json.loads(rows[0]["l0ToL1"]), {"streamLag": 1})
            self.assertEqual(rows[1]["streamRtf"], "")
            self.assertEqual(json.loads(rows[2]["cand"]), report["summary"]["cand"])


if __name__ == "__main__":
    unittest.main()
