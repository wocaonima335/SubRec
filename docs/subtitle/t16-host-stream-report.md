# T16 C2 宿主流式线程与协议交付记录

基线：`ai-subtitle-stream-int`，`625eb7e`（T14），其父为 `8ca452a`（T15）。日期：2026-12-11。未 commit / push、未改 remote 或用户配置、未安装依赖或下载模型。冻结头与主进程代码未改。

## 改动文件

| 文件 | 改动 |
|---|---|
| `tools/asr_host/src/host_runtime.cpp` | 请求映射、hello 能力、loaded 三态、独立流式线程、控制分流、fault 回退与线程取消 |
| `tools/asr_host/src/stream_channel.h` | 只读句首访问器，供 fault 保留当前句区间 |
| `tools/asr_host/src/stream_channel.cpp` | 定时唤醒也检查已解码但尚未发送的结果，解除节流不再依赖下一次 append |
| `tools/asr_host/src/engine_fake_stream.h` | 增加 streamThrow / streamLoadFail 参数 |
| `tools/asr_host/src/engine_fake_stream.cpp` | 参数解析与进程内异常、加载错误/OOM 注入 |
| `tests/asr_host/test_host_stream.cpp` | 20 个宿主协议层测试，全部合成音频/fake，无真实模型 |
| `tests/asr_host/legacy/host_runtime_625eb7e.cpp` | 625eb7e 宿主运行时逐字节快照，用于独立基线可执行文件 |
| `tests/asr_host/CMakeLists.txt` | 新用例进入 ci，基线目标，隔离 T15 嵌套回放工作目录 |
| `tests/asr_host/test_stream.cpp` | T14/T15 同名 StreamRequest 加命名空间限定；嵌套失败输出诊断，原断言/超时不变 |
| `tests/asr_host/test_sherpa_stream.cpp` | 同名 StreamRequest 加命名空间限定，原断言/阈值不变 |
| `docs/subtitle/interface-contract.md` | §4 宿主回退表与线程/控制语义；§12 第 1 条标明宿主已定稿 |
| `docs/subtitle/ipc-protocol.md` | §4.1 补回退值、fault、测试钩子与完成语义 |
| `docs/subtitle/t16-host-stream-report.md` | 本交付记录 |

## 设计

IO、定稿、流式、hb 各自运行。流式独立打开 spool reader#2；reader#1 的原子 committed 作为共享水位，控制 mutex 保护 streamActive、最近 partial 间隔、pause/finish/stop/cancel 和 splice 队列。两通道的命令消费分离，流式快照每次等待至多 20 ms，命令可立即唤醒。读文件、推理、requestCancel 后的 join 不持有控制锁；所有输出复用 ProtocolIo 内部写锁。

流式请求逐字段映射至 T15 内部类型，线程数固定 1。起点为 `max(resumeFrom16k, committed−32000)`；积压超过 48000 样本跳到 `committed−8000`。StreamChannel 继续负责 200 ms 变化节流、1 s 保活、splice endpoint、累计文本、tokens 与 decodeMs；只产生 stream，不产生 busy，不累入定稿 decodeMsTotal。

open 时，只有请求过 stream、加载成功且 live=true 才设置 streamActive。SSM 配置和后续 setLevel 都在 streamActive 时强制 partial=0；另存 lastPartialIntervalMs，正值开启流式，0 关闭。pause 同样暂停，有字先发 endpoint。故障先发一次 fault，再清 streamActive 并唤醒定稿线程，恢复最近的 partial 间隔；同一次 load 的后续 open 不复活故障通道。

stop、quit、stdin EOF、cancel、替换 open/load 均取消并 join 已启动的流式线程。引擎的取消持续至下次 load，因此正常再次 open 会重载已取消的引擎。尚未启动的流式引擎不会因 live=false 的 cancel 被提前取消。fake streamHang 可被取消解除；独立 hb 与定稿 final 持续工作。streamCrashAt 沿用访问违例退出，主进程既有恢复机制继续负责。

fake 参数走既有 `--fake` / `load.fakeOptions` 通道（后者非空时覆盖前者）。带 stream 的 load 按 `stream*` 前缀拆分，离线参数不交给流式解析器，流式参数不交给冻结的 engine_fake.h。fake 工厂仍必须 hooks=1。`streamThrow=N` 对第 N 句抛异常；`streamLoadFail=CODE` 返回错误，105 抛 bad_alloc。其余 streamRtf/streamHang/streamCrashAt/streamRevise 沿用 T15。

## streamFallbackReason 定稿

先检查 kind，再创建引擎、加载模型；SenseVoice/定稿加载成功后，流式回退不会使整体 load 失败。

| 值 | 触发条件 |
|---|---|
| `kind` | 未知或空 kind |
| `engine` | 未知 engineId、构建无该后端、fake 未开 hooks、运行时或符号不可用 |
| `missing` | ModelNotInstalled / ModelInstalledStale，包括目录、tokens.txt、模型组件缺失 |
| `oom` | 可捕获 bad_alloc 或 OutOfMemory / GpuOutOfMemory |
| `load` | 其余配置、工厂、模型加载错误或异常 |

无 stream：loaded 两个新字段缺省；成功：只有 streamLoadMs（可为 0）；回退：只有非空 streamFallbackReason。运行中 fault 使用 `engine` / `reader` / `oom`，不同于 loaded 的回退值。

## 验证

构建目录明确指定在 `/tmp`。命令如下：

```sh
SUBREC_LINUX_TREES=/tmp/subrec-linux-trees /workspace/subrec-linux/run-test.sh "$PWD" pure
SUBREC_LINUX_TREES=/tmp/subrec-linux-trees /workspace/subrec-linux/run-test.sh "$PWD" ci
python3 tests/subtitle_pipeline/check_off_equivalence.py
cmake -S tools/asr_host -B /tmp/t16-asr-sherpa -G Ninja -DCMAKE_BUILD_TYPE=Release -DSUBREC_ASR_WITH_SHERPA=ON -DSHERPA_ONNX_ROOT=/workspace/projects/pkgC-verify
ninja -C /tmp/t16-asr-sherpa -j6
ctest --test-dir /tmp/t16-asr-sherpa -LE needs_asr_model -j4 --output-on-failure
```

- pure：两个头文件检查目标构建成功，`subtitle_m0_link_check: OK`（不是 ctest 用例计数）。
- 完整 ci：334/356 通过，22 项因沙箱 socket 限制失败；没有 T16 或流式协议回归失败。21 项属于模型管理测试，本地 HTTP 测试服务器 start/setup 失败；另 1 项 single_instance 无法 listen/connect 本地 socket。最小 TCP loopback 与 Unix socket 创建探针均返回 `[Errno 1] Operation not permitted`，未更改这些测试。
- OFF 等价：18 项 PASS。
- sherpa 开启：123/123 通过，真实模型用例全部排除。
- T16 新增宿主测试：20/20；既有 proto_stream 8/8、subtitle_h_stream 2/2、subtitle_w_stream_lag 8/8。
- 冻结文件与 HEAD 逐字节核验通过；基线运行时快照与 625eb7e 逐字节相同；git diff --check 通过。

无 stream 差分测试用两个独立宿主执行 hello/load/open/append/partial/setLevel/pause/resume/splice/final/progress/finish/done/quit。每条原始消息经旧协议编解码器验证，只允许 hello 新增 features；业务序列逐条比较时只归一化 loadMs/decodeMs。hb 与诊断日志的时钟、RSS、调度天然不同，不参与跨进程序列比较，但其原始字段仍过旧编解码器验证。

最终验证日志（均在仓库外构建临时目录）：`/tmp/t16-verified-pure.log`、`/tmp/t16-verified-ci.log`、`/tmp/t16-off-equivalence.log`、`/tmp/t16-verified-sherpa-config.log`、`/tmp/t16-verified-sherpa-build.log`、`/tmp/t16-verified-sherpa-tests.log`。CI 的 22 个失败名称保存在完整日志末尾。

测试过程中发现 T14 与 T15 的同名类型歧义，已仅作类型限定。另观察到一次 sherpa 并行执行中的既有嵌套基线测试失败；定向重跑 3 轮均通过。检查发现嵌套与直接用例共用毫秒时间戳 spool 文件名，已隔离嵌套工作目录，添加失败诊断；随后完整 sherpa 123/123 通过，未改断言或超时。

## 遗留与 T17/T19 衔接

- 未在 MSVC/Windows 或真实模型上实测；保持 C++17、现有 /W4 /utf-8 /NOMINMAX 配置，sherpa ON 无模型编译/测试已通过。
- 真实 ORT 单次 C 调用没有抢占入口；永久卡住不能靠线程内 requestCancel 保证退出，仍由 T19 在 streamLag 判定后终止/重启宿主。fake 的可取消 hang 路径已验证。
- done 仍表示定稿 final 全部完成，不等待流式推理；正常 finishing 会冲刷流式末句，暂停通道不会补追暂停期间音频。T19 finishing 应继续下发间隔 0，并按既有生命周期关闭宿主。
- T17 使用累计 text、绝对 tokens、utt、endpoint，实现与重叠 final 的显示共存；stream 不进入 SegId/SRT。fake streamRevise 可继续用于显示修订容错。
- T19 接 hello features、loaded 三态、fault 后 Job 级 streamDisabled、hostGen 过滤、lag 定义域与 F8 重启；故障后宿主已自行恢复 lastPartialIntervalMs，无需再触发进程重启。模型/语言/许可门控与 RTF 口径仍由 T19/T21 完成。
