# PC3 OBS 对齐版快速冒烟 smoke1c（c33457db autotest 包 + 9d01ba2 脚本）— 脚本两个 bug 真机已修复；G0 通过，G1/G2 录满 60 秒但字幕 0 条，退出码 4

## 1. 结论
- Bug 1（工作组账户）：已修复。原生 SSH 环境 USERDOMAIN=WORKGROUP，未做任何覆写，三轮交互计划任务都注册并启动成功。
- Bug 2（注册表恢复缺项）：已修复。脚本自身恢复后 DIFF_COUNT_AFTER_SCRIPT=0，导出 .reg 的 SHA256 与独立备份完全一致，没有用兜底恢复。
- 但 smoke1c 没有全通：G0 PASS（退出码 0）；G1、G2 都录满 60 秒并正常生成 mp4，但字幕为 0 条，AutoTest 判定 FAIL，退出码 4。
- G1/G2 字幕为 0 的原因是录到的音频全是静音：三轮日志里 WASAPI 的 generated_silence_samples 都等于 samples（约 288 万），G2 的 record.subtitle.wav 平均和最大音量都是 -91.0 dB，host 端 decodeMs 全为 0、finalN=0。PC3 录制期间系统没有播放声音，这是测试条件问题，不是脚本或引擎崩溃。
- PC3 干净：无残留 SubRec 进程，无 ObsP6 计划任务，LogonUI=0，C 盘 Videos 验收文件仍是 12/2 的。

## 2. 部署与 DryRun
- 跑前复查（09:49 Tijuana）：LogonUI=0，无 SubRec 进程，无 ObsP6 任务，注册表 DIFF_COUNT_BEFORE=0，D:\SubRec_test\obs_smoke1c 不存在。
- 旧脚本备份：D:\SubRec_test\obs_c33457d\run_obs_shortfall_matrix.ps1.bak.20261220_095000，SHA256 15d89cb377318c4c97074e0d7354da2f55327e90b0d4439a5212a38a1038ed92（与旧版一致）。
- 新脚本：D:\SubRec_test\obs_c33457d\run_obs_shortfall_matrix.ps1，SHA256 dbb05d83be6e4d4f857a387c193ea9424f621c2b9c949aaa2ed7b86e23561a34，与本地 9d01ba2 一致（scp -O 原样传输）。autotest 包未重装。
- 原生 PS 5.1 -DryRun：解析错误 0，DRYRUN_EXIT=0，没有创建输出目录，注册表差异 0。
- 打印的候选账户：Interactive task account candidates: LAPTOP-<REDACTED>\<PC3_USER>, <PC3_USER>

## 3. 各轮实机结果（09:50:35–09:54:00 Tijuana，DRIVER_EXIT=0）
| 组 | 退出码 | recordedMs | 成片 | ffprobe | AutoTest |
|---|---|---|---|---|---|
| G0 | 0 | 60000 | record.mp4 1,949,622 字节 | h264 1920x1080 30fps 60.07s；aac 48k 双声道 60.03s | result=PASS，mp4Finalized=true |
| G1 | 4 | 60000 | record.mp4 1,320,214 字节；record.srt 3 字节（空）；record.subrec.json segments=[] | h264 1920x1080 30fps 60.10s；aac 60.10s | subtitle check ok=0 cues=0；"Missing, empty or invalid SRT"；FAIL exit 4 |
| G2 | 4 | 60000 | record.mp4 1,320,636 字节；record.srt 3 字节（空）；record.subrec.json segments=[]；record.subtitle.wav 1,923,800 字节 | （mp4 未在本地保留） | 同 G1，FAIL exit 4 |

- 成片 SHA256：G0 049cd1bab8d340935e1ad337a8e2b0e73d941e9ee9858db157081bfb56937a88；G1 855b4f6e9015b532d2f7513d1a54bbe842ca63edfa3fe5e310ae17b07f8ee49f。
- G1：service 进入 live，收到并喂入 961,536 个 16k 样本（received16k=fed16k），lagDropEvents=0。[SubDiag:obs] tick 共 48 条（47 条 live + 1 条 done），相邻间隔稳定在约 1312 ms（最小 440、最大 1323），即约 0.76 Hz，并非严格 1 Hz。日志没有直接打印 subrec_asr_engine.dll 文件名；G1 配置为 asr/pipeline=obs、asr/executor=inproc，代码中 inproc 对应加载 asr/subrec_asr_engine.dll，且 G1 没有子进程日志，据此判断走的是进程内 DLL。
- G2：出现 [SubDiag:client] process started pid=4572、hello/load，以及 [SubDiag:host] start engine=sherpa-onnx model=sensevoice-small。legacy 管线通过 hostPath() 启动 asr/subrec-asr.exe，说明 G2 走的是 subrec-asr.exe 子进程。G2 没有 obs tick（符合 legacy 预期）。

## 4. 注册表恢复
- 脚本结束后 09:54 只读核对：DIFF_COUNT_AFTER_SCRIPT=0。HKCU-SubRec-after-smoke1c-script.reg SHA256 8712660341da00ba038d19e0d35c92f20ea784033f0f0da05eda38680f124072，与 HKCU-SubRec-before-smoke1.reg 相同。asr/modelDir 与 asr/showFloatingLine 都在。未做兜底恢复。
- 控制台在恢复阶段打印了 "The operation completed successfully."（reg import 的成功提示）和一行 "System.Management.Automation.RemoteException"（只有类型名，没有错误文字）。DRIVER_EXIT=0，恢复结果一致，没有看到 reg import 失败。

## 5. obs_gap_eval.py
- 退出码 0，stderr 为空。Overall: insufficient_data。
- M1 PASS（0.000554 / 0.002），M2 PASS（droppedBlocks 0，maxPushNs 35900 / 50000），M3 PASS（lag p95 0.021s，max 0.597s），M4 PASS（丢样 0），M6 PASS（0.027 / 0.5）。
- M5、M7、M8、M9、M10 为 INSUFFICIENT_DATA（缺参考文本、离线 SRT、内存数据等；M5 也因为最终 SRT 为空）。
- 注意：评估结果没有把 G1/G2 的 AutoTest FAIL（退出码 4）算作失败，判断是否通过仍要看 manifest 里的 exitCode。

## 6. 其他
- C 盘写入：AutoTest 临时设置目录在 C:\Users\...\AppData\Local\Temp\appSubRec-*（程序自身行为），另有 appSubRec 的 Qt 缓存更新。运行期间 C 盘剩余空间减少约 18 MB。Videos 没有新文件。
- 屏保仍为 5 分钟安全屏保，本轮没有锁屏。
- 源仓库 /workspace/projects/codex-work/SubRec_t24obs 未改动（HEAD 9d01ba2，工作区干净）。

## 7. 落盘
- PC3：D:\SubRec_test\obs_smoke1c\（T1\G0|G1|G2\run01）；脚本备份 D:\SubRec_test\obs_c33457d\run_obs_shortfall_matrix.ps1.bak.20261220_095000；辅助脚本 D:\SubRec_test\obs_smoke1c_ctl\；注册表记录 D:\SubRec_test\obs_smoke1_settings_backup\*smoke1c*。
- 云电脑：/workspace/subrec-pc3-obs-smoke1c/（pc3/T1/... 日志、manifest、srt、json，含 G2 的 record.subtitle.wav，不含 mp4；pc3/settings_backup/；precheck/deploy/dryrun/run_smoke1c/post_ro/probe 的脚本与输出；obs_gap_eval.md/json；summary.md）。
