# OBS P6 Gap Evaluation

- Overall: **insufficient_data**
- Runs: `3`

## Metrics

| Metric | Status | Value / threshold |
|---|---|---|
| M1 | **PASS** | `0.0005540132025417979` / `0.002` |
|  |  | G1 minus G0 (slotCollisions+laggedTicks)/frames; exact VideoClock summary required |
| M2 | **PASS** | `{"maxDroppedBlocks": 0.0, "maxPushNsP99": 35900.0}` / `{"droppedBlocks": 0, "maxPushNs": 50000}` |
|  |  | maxPushNs is a conservative upper bound when logs only contain cumulative maxima |
| M3 | **PASS** | `{"maxLagSec": 8.0, "maxSec": 0.597313, "p95Sec": 0.0213125}` / `{"maxLagSec": 8.0, "p95Sec": 3.0}` |
|  |  | lagSec p95 and maxLagMs |
| M4 | **PASS** | `{"droppedSamples16k": 0, "ratio": 0.0, "received16k": 961536}` / `0.0` |
|  |  | lagDroppedSamples16k / received16k |
| M5 | **INSUFFICIENT_DATA** | `{"cerDelta": {"reason": "T1: missing offline full-recognition SRT for CER comparison", "status": "insufficient_data", "threshold": 3.0, "value": null}, "cerDeltaPercentagePoints": null, "finalCer": null, "matchThreshold": 0.2, "missingRate": null, "missingSentences": 0, "offlineCer": null, "omission": {"reason": "T1: missing reference text or final SRT", "status": "insufficient_data", "threshold": 0.01, "value": null}, "referenceMapping": [{"reason": "reference lacks timestamps", "referenceCueCountAfterDurationCut": 0, "referenceExists": false, "run": "T1/G1/run01", "timestamped": false}], "scenario": "T1", "totalSentences": 0}` / `{"cerDeltaPercentagePoints": 3.0, "missingRate": 0.01}` |
|  |  | reference sentence omission and CER delta (separate evidence states) |
| M6 | **PASS** | `{"max": 0.0270643, "p95": 0.025092184999999996}` / `0.5` |
| M7 | **INSUFFICIENT_DATA** | `null` / `null` |
|  |  | no T1/T5 run with at least 60 minutes of memory evidence |
| M8 | **INSUFFICIENT_DATA** | `null` / `null` |
|  |  | natural ASR safety and T4 failure interception |
| M9 | **INSUFFICIENT_DATA** | `null` / `null` |
|  |  | aligned cue start error, pause boundaries, final latency and 60-minute drift |
| M10 | **INSUFFICIENT_DATA** | `null` / `null` |
|  |  | T8 must report unavailable/301/302 without affecting recording |

## Activation

| Reserved interface | Conclusion | Evidence |
|---|---|---|
| ChildProcessBackend | **INSUFFICIENT_DATA** | none |
| WavArchiveSink | **NO** | none |
| ArchiveRefineFinalizer | **INSUFFICIENT_DATA** | none |
| ITimelineMapper extension | **INSUFFICIENT_DATA** | none |
| LagPolicy calibration only | **NO** | none |

## Runs

| Scenario | Group | Run | Log | SRT |
|---|---|---:|---|---|
| T1 | G0 | 1 | `pc3/T1/G0/run01/SubRec.log` | `` |
| T1 | G1 | 1 | `pc3/T1/G1/run01/SubRec.log` | `pc3/T1/G1/run01/artifacts\record.srt` |
| T1 | G2 | 1 | `pc3/T1/G2/run01/SubRec.log` | `pc3/T1/G2/run01/artifacts\record.srt` |
