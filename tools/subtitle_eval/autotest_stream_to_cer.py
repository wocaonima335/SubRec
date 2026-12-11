#!/usr/bin/env python3
"""将 AutoTest 日志或 JSONL 转成 CER 输入；诊断摘要写 stderr，数据写 stdout 或 -o。"""

import argparse
import json
import math
from pathlib import Path
import re
import sys


METRICS = ("streamN", "streamLagMax", "streamRevisions", "streamFallbackReason", "streamKills")
UTT_MARKER = "[SubDiag:streamUtt]"
STREAM_MARKER = "[SubDiag:stream]"


def parse_summary(payload):
    """key=value 中的字符串采用 JSON 转义，不能按空格拆分。"""
    result = {}
    decoder = json.JSONDecoder()
    while payload.strip():
        match = re.match(r"\s*(\w+)=", payload)
        if not match:
            raise ValueError("流式摘要不是 key=value 格式")
        key = match[1]
        value, end = decoder.raw_decode(payload[match.end():])
        if key in result:
            raise ValueError("流式摘要字段重复: " + key)
        result[key] = value
        payload = payload[match.end() + end:]
    for key in METRICS:
        value = result[key]
        if key == "streamFallbackReason":
            if not isinstance(value, str):
                raise ValueError(key + " 必须为字符串")
        elif key == "streamLagMax":
            if not valid_number(value) or value < 0:
                raise ValueError(key + " 必须为非负秒数")
        elif type(value) is not int or value < 0:
            raise ValueError(key + " 必须为非负整数")
    return {key: result[key] for key in METRICS}


def valid_number(value):
    return type(value) in (int, float) and math.isfinite(value)


def read_input(path):
    rows, summaries = [], []
    for line_no, line in enumerate(path.read_text(encoding="utf-8-sig").splitlines(), 1):
        try:
            if line.lstrip().startswith("{"):
                rows.append(json.loads(line))
            elif UTT_MARKER in line:
                rows.append(json.loads(line.split(UTT_MARKER, 1)[1].strip()))
            elif STREAM_MARKER in line:
                payload = line.split(STREAM_MARKER, 1)[1].strip()
                # runner 的 fault/fallback 等旧日志不是 AutoTest 摘要。
                if payload.startswith("streamN="):
                    summaries.append(parse_summary(payload))
        except (ValueError, KeyError) as exc:
            raise ValueError(f"{path}:{line_no}: {exc}") from exc
    if not rows:
        raise ValueError("输入中没有显示句")
    return rows, summaries


def read_refs(path):
    refs = {}
    if path is None:
        return refs
    for line_no, line in enumerate(path.read_text(encoding="utf-8-sig").splitlines(), 1):
        if not line.strip():
            continue
        row = json.loads(line)
        if (not isinstance(row, dict) or not isinstance(row.get("clip"), str)
                or type(row.get("utt")) not in (int, str) or not isinstance(row.get("ref"), str)):
            raise ValueError(f"{path}:{line_no}: 参照行需要 clip、utt、ref")
        key = (row["clip"], str(row["utt"]))
        if key in refs:
            raise ValueError(f"{path}:{line_no}: 重复参照 {key}")
        refs[key] = row["ref"]
    return refs


def convert(rows, clip=None, category=None, refs=None):
    output, seen, categories = [], set(), {}
    for index, source in enumerate(rows, 1):
        if not isinstance(source, dict):
            raise ValueError(f"显示句 {index} 必须为对象")
        row = {key: source.get(key) for key in
               ("clip", "category", "utt", "begin_ms", "end_ms", "disp", "final")}
        if clip is not None:
            row["clip"] = clip
        if category is not None:
            row["category"] = category
        if not isinstance(row["clip"], str) or not row["clip"].strip():
            raise ValueError(f"显示句 {index}: clip 必须为非空字符串")
        if row["category"] not in ("zh", "mix", "en"):
            raise ValueError(f"显示句 {index}: category 必须为 zh/mix/en")
        if type(row["utt"]) not in (int, str):
            raise ValueError(f"显示句 {index}: utt 必须为整数或字符串")
        if not isinstance(row["disp"], str):
            raise ValueError(f"显示句 {index}: disp 必须为字符串")
        if (not valid_number(row["begin_ms"]) or not valid_number(row["end_ms"])
                or row["begin_ms"] < 0 or row["end_ms"] < row["begin_ms"]):
            raise ValueError(f"显示句 {index}: 时间区间非法")
        key = (row["clip"], str(row["utt"]))
        if key in seen:
            raise ValueError(f"重复显示句 {key}；请按录制拆分输入")
        seen.add(key)
        if row["clip"] in categories and categories[row["clip"]] != row["category"]:
            raise ValueError("同一 clip 的 category 不一致")
        categories[row["clip"]] = row["category"]
        ref = (refs or {}).get(key, source.get("ref"))
        if ref is not None:
            row["ref"] = ref
        if any(value is not None and not isinstance(value, str) for value in (row["final"], ref)):
            raise ValueError(f"显示句 {key}: final/ref 必须为字符串或 null")
        if row["final"] is None and ref is None:
            raise ValueError(f"显示句 {key}: 无重叠 final；请用 --ref-file 提供参照，不可直接评测")
        output.append(row)
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("input", type=Path, help="AutoTest 日志或逐句 JSONL")
    parser.add_argument("-o", "--output", type=Path, help="输出 JSONL，默认 stdout")
    parser.add_argument("--clip", help="覆盖所有显示句的 clip")
    parser.add_argument("--category", choices=("zh", "mix", "en"))
    parser.add_argument("--ref-file", type=Path, help="JSONL：clip、utt、ref，按覆盖后的 clip/utt 匹配")
    args = parser.parse_args()
    try:
        rows, summaries = read_input(args.input)
        for summary in summaries:
            print(STREAM_MARKER + " " + " ".join(
                key + "=" + json.dumps(summary[key], ensure_ascii=False) for key in METRICS), file=sys.stderr)
        converted = convert(rows, args.clip, args.category, read_refs(args.ref_file))
        payload = "".join(json.dumps(row, ensure_ascii=False, separators=(",", ":")) + "\n" for row in converted)
        if args.output:
            args.output.write_text(payload, encoding="utf-8")
        else:
            sys.stdout.buffer.write(payload.encode("utf-8"))
        return 0
    except (OSError, ValueError, KeyError) as exc:
        print(f"转换失败: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())
