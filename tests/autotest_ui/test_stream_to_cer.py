"""使用仓库内样例及最小 CER 字段校验，不依赖外部评测工具。"""

import json
import math
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/subtitle_eval/autotest_stream_to_cer.py"
SAMPLE = Path(__file__).parent / "samples/stream_log.txt"


class StreamToCerTests(unittest.TestCase):
    def run_tool(self, path, *args):
        return subprocess.run([sys.executable, str(SCRIPT), str(path), *map(str, args)],
                              capture_output=True, encoding="utf-8")

    def validate_cer(self, rows):
        self.assertTrue(rows)
        for row in rows:
            self.assertIsInstance(row["clip"], str)
            self.assertTrue(row["clip"].strip())
            self.assertIn(row["category"], ("zh", "mix", "en"))
            self.assertIsInstance(row["utt"], (int, str))
            self.assertIsInstance(row["disp"], str)
            self.assertTrue(row.get("final") is not None or row.get("ref") is not None)
            for key in ("final", "ref"):
                self.assertTrue(row.get(key) is None or isinstance(row[key], str))
            for key in ("begin_ms", "end_ms"):
                self.assertTrue(type(row[key]) in (int, float) and math.isfinite(row[key]))
                self.assertGreaterEqual(row[key], 0)
            self.assertGreaterEqual(row["end_ms"], row["begin_ms"])

    def test_log_and_metrics(self):
        result = self.run_tool(SAMPLE)
        self.assertEqual(result.returncode, 0, result.stderr)
        rows = [json.loads(line) for line in result.stdout.splitlines()]
        self.validate_cer(rows)
        self.assertEqual(len(rows), 2)
        self.assertEqual(rows[1]["disp"], '打开"字幕"\n')
        self.assertEqual(result.stderr.strip(), '[SubDiag:stream] streamN=12 streamLagMax=0.25 '
                         'streamRevisions=1 streamFallbackReason="" streamKills=0')

    def test_jsonl_roundtrip_and_overrides(self):
        with tempfile.TemporaryDirectory() as directory:
            raw, output = Path(directory) / "raw.jsonl", Path(directory) / "out.jsonl"
            first = self.run_tool(SAMPLE, "-o", raw)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertEqual(first.stdout, "")
            result = self.run_tool(raw, "--clip", "混说", "--category", "mix", "-o", output)
            self.assertEqual(result.returncode, 0, result.stderr)
            rows = [json.loads(line) for line in output.read_text(encoding="utf-8").splitlines()]
            self.validate_cer(rows)
            self.assertTrue(all(row["clip"] == "混说" and row["category"] == "mix" for row in rows))
            self.assertNotIn("[SubDiag", output.read_text(encoding="utf-8"))

    def test_null_final_needs_ref(self):
        with tempfile.TemporaryDirectory() as directory:
            raw, refs = Path(directory) / "raw.jsonl", Path(directory) / "refs.jsonl"
            row = dict(clip="clip", category="zh", utt=1, begin_ms=0, end_ms=100, disp="字幕", final=None)
            raw.write_text(json.dumps(row), encoding="utf-8")
            result = self.run_tool(raw)
            self.assertEqual(result.returncode, 1)
            self.assertIn("--ref-file", result.stderr)
            self.assertEqual(result.stdout, "")
            refs.write_text(json.dumps(dict(clip="renamed", utt=1, ref="字幕")), encoding="utf-8")
            result = self.run_tool(raw, "--clip", "renamed", "--ref-file", refs)
            self.assertEqual(result.returncode, 0, result.stderr)
            rows = [json.loads(result.stdout)]
            self.validate_cer(rows)
            self.assertIsNone(rows[0]["final"])
            self.assertEqual(rows[0]["ref"], "字幕")

    def test_escaped_summary(self):
        with tempfile.TemporaryDirectory() as directory:
            raw = Path(directory) / "sample.log"
            reason = '回退 "load"\\路径\nstreamKills=99'
            raw.write_text(SAMPLE.read_text(encoding="utf-8").replace('streamFallbackReason=""',
                           "streamFallbackReason=" + json.dumps(reason, ensure_ascii=False)), encoding="utf-8")
            result = self.run_tool(raw)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn(json.dumps(reason, ensure_ascii=False), result.stderr)
            self.assertEqual(len(result.stderr.splitlines()), 1)

    def test_bad_records(self):
        row = dict(clip="clip", category="zh", utt=1, begin_ms=0, end_ms=100, disp="字", final="字")
        with tempfile.TemporaryDirectory() as directory:
            raw = Path(directory) / "bad.jsonl"
            for change in ({"begin_ms": -1}, {"end_ms": -1}, {"category": "bad"}, {"disp": None},
                           {"final": 12}, {"begin_ms": True}, {"end_ms": float("nan")}, {"clip": ""}):
                with self.subTest(change=change):
                    raw.write_text(json.dumps(dict(row, **change)), encoding="utf-8")
                    result = self.run_tool(raw)
                    self.assertEqual(result.returncode, 1)
                    self.assertEqual(result.stdout, "")
            raw.write_text(json.dumps(row) + "\n" + json.dumps(row), encoding="utf-8")
            self.assertEqual(self.run_tool(raw).returncode, 1)

    def test_empty_or_broken_log(self):
        with tempfile.TemporaryDirectory() as directory:
            raw = Path(directory) / "bad.log"
            for text in ("unrelated log", "[SubDiag:streamUtt] {broken}",
                         "[SubDiag:stream] streamN=1 streamLagMax=0"):
                raw.write_text(text, encoding="utf-8")
                self.assertEqual(self.run_tool(raw).returncode, 1)


if __name__ == "__main__":
    unittest.main()
