// ---- SubtitleJobRunner ----
// Package D orchestration; public interfaces remain frozen.
#include "subtitle/legacy/subtitle_job_runner.h"
#include "subtitle/service/subtitle_diagnostics.h"
#include "subtitle/core/diagnostic_log.h"
#include "subtitle/legacy/asr_host_client_factory.h"
#include "subtitle/legacy/asr_protocol.h"
#include "subtitle/legacy/host_watchdog.h"
#include "subtitle/legacy/degrade_controller.h"
#include "subtitle/legacy/recording_health.h"
#include "subtitle/live/subtitle_merger.h"
#include "subtitle/live/local_agreement.h"
#include "subtitle/live/sentence_fixer.h"
#include "capture/test_hook_gate.h"

#include <QCoreApplication>
#include <QDateTime>
#include <QDebug>
#include <QElapsedTimer>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QProcess>
#include <QThread>
#include <QTimer>
#include <algorithm>
#include <array>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>
#include <string_view>
#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace {
using namespace subtitle;
inline QDebug finishLog(quint64 job, const char *event)
{
    return qInfo() << "[SubDiag:finish] utcMs=" << QDateTime::currentMSecsSinceEpoch()
                   << "job=" << job << event;
}
struct FinishTrace {
    quint64 job;
    const char *event;
    QElapsedTimer elapsed;
    FinishTrace(quint64 id, const char *name) : job(id), event(name) {
        elapsed.start(); finishLog(job, event) << "enter";
    }
    ~FinishTrace() { finishLog(job, event) << "exit elapsedMs=" << elapsed.elapsed(); }
};
std::filesystem::path pathOf(const QString &s) { return std::filesystem::u8path(s.toUtf8().toStdString()); }
QString stringOf(const std::filesystem::path &p) { return QString::fromStdString(p.u8string()); }
// Private wire between Runner and Service: 0 queued, 1 live, 2 finishing,
// 3 done, 4 failed, 5 unavailable. No public enum is added to M0.
int normalizedExit(int code) {
    if (uint32_t(code) == proto::kStatusIllegalInstruction) return proto::kExitCpuUnsupported;
#ifndef Q_OS_WIN
    for (int full : {301, 303, 305, 700, 701, 703, 704, 711}) if (code == (full & 255)) return full;
#endif
    return code;
}
bool unavailableCode(int c) {
    return c == 300 || c == 301 || c == 303 || c == 305 || c == 700 || c == 701 || c == 704 || c == 710 || c == 711;
}
int testDuration(int ms) {
    const char *value = capture::test::hookEnvironment("SUBREC_TEST_ASR_TIME_SCALE");
    if (!value) return ms;
    bool ok = false; const double scale = QString::fromLatin1(value).toDouble(&ok);
    return ok && std::isfinite(scale) ? std::max(10, int(ms * std::clamp(scale, 0.001, 1.0))) : ms;
}
WatchdogConfig watchdogConfig() {
    WatchdogConfig c;
    c.minDecodeTimeoutMs = testDuration(c.minDecodeTimeoutMs);
    // Keep sample-derived RTF limit intact: slow legitimate decode must not be killed.
    c.backoffBaseMs = testDuration(c.backoffBaseMs); c.backoffMaxMs = testDuration(c.backoffMaxMs);
    return c;
}
DegradeThresholds thresholds() {
    DegradeThresholds c;
    c.l0l1LagHoldMs = testDuration(c.l0l1LagHoldMs); c.l0l1RtfHoldMs = testDuration(c.l0l1RtfHoldMs);
    c.l0l1SysCpuHoldMs = testDuration(c.l0l1SysCpuHoldMs); c.l1l2LagHoldMs = testDuration(c.l1l2LagHoldMs);
    c.l1l2RtfHoldMs = testDuration(c.l1l2RtfHoldMs); c.l1l0HoldMs = testDuration(c.l1l0HoldMs);
    c.l2l1HoldMs = testDuration(c.l2l1HoldMs); c.minTransitionIntervalMs = testDuration(c.minTransitionIntervalMs);
    c.recWindowMs = testDuration(c.recWindowMs); return c;
}
struct F8Sample {
    qint64 nowMs;
    uint64_t gen;
    bool valid;
    const char *why;
    double lagSec;
    qint64 upto, committed;
    bool verdictOk;
    int level;
};
const char *f8Verdict(bool checked, HostWatchdog::Verdict verdict) {
    if (!checked) return "unchecked";
    switch (verdict) {
    case HostWatchdog::Verdict::Ok: return "ok";
    case HostWatchdog::Verdict::KillHung: return "hung";
    case HostWatchdog::Verdict::KillDecodeTimeout: return "decodeTimeout";
    case HostWatchdog::Verdict::KillLoadTimeout: return "loadTimeout";
    }
    Q_UNREACHABLE();
}
struct Job {
    Job(JobId id, QString video, QString spool, EngineRequest request, CueConfig cues, bool live, LiveConfig config, IClock &clock)
        : id(id), video(std::move(video)), spool(std::move(spool)), request(std::move(request)), live(live),
          agreement(config.agreementN, config.confirmGuardMs, 2, 1), fixer(FixerRules{}),
          merger(doc, cues, fixer, agreement, clock), degrade(thresholds()), watchdog(watchdogConfig(), clock) {
        srt = srtPathForMp4(pathOf(this->video)); merger.setLiveConfig(config);
        if (!live) degrade.forceLevel(DegradeLevel::L3Deferred, "after");
    }
    JobId id; QString video, spool; EngineRequest request; bool live;
    bool paused = false;
    qint64 pauseAt16k = -1;
    bool finishing = false, writeSrt = true, terminal = false, unavailable = false, restored = false, deferredRetry = false, afterRetry = false;
    bool streamDisabled = false;
    std::string streamFallbackReason;
    bool streamKilled = false;
    std::array<F8Sample, 16> f8Ring{};
    size_t f8Next = 0, f8Count = 0;
    int f8OverStreak = 0, f8Lines = 0;
    bool f8InBand = false, f8Capped = false;
    qint64 f8BandStartMs = 0;
    qint64 committed = 0, total = 0, resume = 0, busyBegin = 0, busyEnd = 0, done = 0;
    qint64 failedBusyEnd = 0;              // WP-B2：上一次退出时在途区间的终点（毒段跳过终点取两次较远者）
    bool inFlight = false; qint64 busySamples = 0;   // B2b：最近一次 busy 尚无 partial/final 回应，及其样本数
    int attempts = 0, ooms = 0;
    LoadSample lastSample;                 // 诊断：最近一次送入 degrade.tick 的样本
    LoadSample windowStartSample;          // 诊断：约 10 s 前的样本（rec 窗口起点的近似）
    std::optional<RecorderHealth> recBase; // O2：rec 计数基线（host 已打开且录制已连续出帧后建立）
    uint64_t recPrevFrames = 0;            // O2：上一 tick 看到的原始 videoFrames
    qint64 recWindowLogAt = 0;
    bool recProbe = false;
    qint64 recProbeEffMs = 0, recProbeLastMs = 0;
    bool recProbeLossy = false, recSuppressed = false;
    double rtf = 0, decodeTotal = 0, partialDecodeMs = 0;
    qint64 busyAt = 0, loadLogAt = 0;      // O8：loadLogAt = 上次 [SubDiag:load] 的时刻
    quint64 lineChanges = 0;               // O8：两次 [SubDiag:load] 之间当前句显示变化次数
    qint64 decodedEnd = 0, rtfAt = 0, diagnosticPartialUpto = -1;
    SegId nextId = 0;
    std::map<int64_t, SegId> segmentIds;
    std::filesystem::path srt;
    SubtitleDocument doc; LocalAgreement agreement; SentenceFixer fixer; SubtitleMerger merger;
    DegradeController degrade; HostWatchdog watchdog;
    RecordingHealthWindow recordingWindow{thresholds()};
    SegId segmentId(int64_t begin) {
        auto [it, inserted] = segmentIds.emplace(begin, nextId);
        if (inserted) ++nextId;
        return it->second;
    }
    void logF8Trail(const F8Sample &latest) const {
        QJsonArray samples;
        for (size_t offset = f8Count; offset > 0; --offset) {
            const auto &sample = f8Ring[(f8Next + f8Ring.size() - offset) % f8Ring.size()];
            samples.append(QJsonObject{{"dt", sample.nowMs - latest.nowMs}, {"v", int(sample.valid)},
                                       {"why", QLatin1String(sample.why)}, {"lag", sample.valid ? QJsonValue(sample.lagSec) : QJsonValue::Null},
                                       {"u", sample.upto}, {"c", sample.committed}, {"ok", int(sample.verdictOk)}, {"lv", sample.level},
                                       {"g", qint64(sample.gen)}});
        }
        qInfo().nospace().noquote() << "[SubDiag:streamF8Trail] job=" << id << " gen=" << latest.gen
                                    << " samples=" << QJsonDocument(samples).toJson(QJsonDocument::Compact);
    }
};
struct RunnerState : QObject {
    explicit RunnerState(SubtitleJobRunner *q, AsrHostClientFactory *factory)
        : QObject(q), q(q), factory(factory), poll(this), retry(this) {
        diagnostic::sink.store(+[](const char *line) { qInfo().noquote() << line; }, std::memory_order_release);
        if (!factory) { ownedFactory = std::make_unique<DefaultAsrHostClientFactory>(QString{}); this->factory = ownedFactory.get(); }
        poll.setInterval(std::min(1000, testDuration(1000))); poll.start(); retry.setSingleShot(true);
        connect(&poll, &QTimer::timeout, this, [this] { tick(); });
        connect(&retry, &QTimer::timeout, this, [this] { launch(); });
    }
    SubtitleJobRunner *q;
    AsrHostClientFactory *factory;
    std::unique_ptr<AsrHostClientFactory> ownedFactory;
    std::unique_ptr<AsrHostClient> host;
    SteadyClock clock;
    LiveConfig config;
    RecorderHealth health;
    std::optional<RecordingEvidence> evidence;
    QTimer poll, retry;
    std::map<JobId, std::unique_ptr<Job>> jobs;
    std::deque<JobId> queued;
    Job *active = nullptr;
    bool opened = false, closing = false, expectedExit = false;
    int exitOverride = 0;
    uint64_t hostGen = 0;
    bool streamRequested = false, streamActive = false;
    qint64 streamUpto = 0, streamGraceUntilMs = 0;
    qint64 streamUptoAdvanceMs = 0, streamMessageUpto = 0;
    mutable std::mutex streamReasonMutex;
    std::map<uint64_t, std::string> streamReasons;
    QString confirmed, tentative;
    QElapsedTimer hostLogWindow;
    quint64 suppressedHostLogs = 0;
    std::shared_ptr<RunnerProgressDiagnostics> diagnostic = std::make_shared<RunnerProgressDiagnostics>();
    void recordProgress(JobId id) {
        diagnostic->lastProgressUtcMs.store(QDateTime::currentMSecsSinceEpoch(), std::memory_order_relaxed);
        diagnostic->job.store(id, std::memory_order_release);
    }
    void resetStreamDiagnostics() {   // T14 (A9): stream metrics are per active job
        streamUptoAdvanceMs = 0; streamMessageUpto = 0;
        diagnostic->streamN.store(0, std::memory_order_relaxed);
        diagnostic->streamLagMaxSec.store(0, std::memory_order_relaxed);
        diagnostic->streamRevisions.store(0, std::memory_order_relaxed);
        diagnostic->streamKills.store(0, std::memory_order_relaxed);
    }
    void setReason(Job &j, const std::string &r) {
        if (r.empty() || !j.streamFallbackReason.empty()) return;
        j.streamFallbackReason = r;
        qInfo() << "[SubDiag:stream] fallback utcMs=" << QDateTime::currentMSecsSinceEpoch()
                << "job=" << j.id << "reason=" << QString::fromStdString(r);
        std::lock_guard<std::mutex> lock(streamReasonMutex);
        streamReasons[j.id] = r;
    }
    void resetStreamOrigin(const Job &j) {
        streamUpto = std::max<qint64>(streamUpto, j.committed - 32000);
        streamGraceUntilMs = clock.nowMs() + testDuration(3000);
    }
#ifdef Q_OS_WIN
    uint64_t cpuIdle = 0, cpuKernel = 0, cpuUser = 0, procCpu = 0;
    qint64 cpuAt = 0;
#endif
    Job *find(JobId id) { auto i = jobs.find(id); return i == jobs.end() ? nullptr : i->second.get(); }
    qint64 resume(Job &j) { return std::max<qint64>(j.resume, j.doc.resumePoint16k()); }
    // B2b: the host has nothing to decode beyond the in-flight busy: not finishing, and either paused
    // by L3 or given no audio past the busy end. A splice at the busy end closes the segment there,
    // so that busy is a final still owed and keeps its deadline.
    bool waitsForInput(const Job &j) const {
        if (j.finishing) return false;
        if (j.degrade.level() == DegradeLevel::L3Deferred) return true;
        const auto &hard = j.doc.hardBoundaries16k();
        return j.committed <= j.busyEnd && !std::binary_search(hard.begin(), hard.end(), j.busyEnd);
    }
    void report(Job &j) {
        const int state = j.terminal ? (j.unavailable ? 5 : 4) : (j.finishing ? 2 : 1);
        emit q->stateChanged(j.id, state, j.committed ? std::clamp(double(j.done) / j.committed, 0.0, 1.0) : 0.0,
                             std::max<qint64>(0, j.committed - j.done) / 16000.0);
    }
    void display(Job &j, bool clear = false) {
        auto p = (clear || j.paused) ? std::optional<ConfirmedPrefix>{} : j.merger.current();
        QString c = p ? QString::fromStdString(p->confirmedText) : QString{};
        QString t = p ? QString::fromStdString(p->tentativeText) : QString{};
        if (c == confirmed && t == tentative) return;
        confirmed = c; tentative = t; ++j.lineChanges;
        emit q->currentSplitChanged(j.id, c, t); emit q->currentLineChanged(j.id, c + t);
    }
    void detachHost() {
        retry.stop(); opened = false; streamRequested = false; streamActive = false;
        if (!host) return;
        host->disconnect(this); host->kill();
        // Defer deletion when called from a host signal. Its QProcess is reaped in its destructor.
        host.release()->deleteLater();
    }
    void fail(Job &j, int code, QString message) {
        if (j.terminal) return;
        j.recProbe = false;
        j.terminal = true; j.unavailable = unavailableCode(code);
        j.degrade.forceLevel(DegradeLevel::L4Failed, "failure"); j.merger.onLevelChanged(DegradeLevel::L4Failed);
        j.merger.flushPart(srtPartPath(j.srt), {});
        emit q->levelChanged(j.id, 4, "failure"); display(j, true); report(j);
        emit q->jobFailed(j.id, code, message);
        if (&j == active) { detachHost(); active = nullptr; next(); }
    }
    void level(Job &j, DegradeLevel l, const std::string &reason, std::optional<DegradeLevel> from = {}) {
        const auto prev = from.value_or(j.degrade.level());
        if (l == DegradeLevel::L4Failed) j.recProbe = false;
        const auto &s = j.lastSample, &w = j.windowStartSample;
        qInfo() << "[SubDiag:finish] level utcMs=" << QDateTime::currentMSecsSinceEpoch()
                << "job=" << j.id << "from=" << int(prev) << "to=" << int(l)
                << "reason=" << QString::fromStdString(reason) << "committed=" << j.committed << "done=" << j.done
                << "lagSec=" << s.lagSec << "rtf=" << s.rtfEwma << "sysCpu=" << s.sysCpu
                << "hostCpuCores=" << s.hostCpuCores
                << "drops10s~=" << qint64(s.health.videoTickDrops - w.health.videoTickDrops)
                << "frames10s~=" << qint64(s.health.videoFrames - w.health.videoFrames);
        j.degrade.forceLevel(l, reason); j.merger.onLevelChanged(l);
        if (&j == active && prev == DegradeLevel::L1FinalOnly && l == DegradeLevel::L0Live) {
            resetStreamOrigin(j);
        }
        if (&j == active && host && opened) {
            if (l == DegradeLevel::L3Deferred && !j.finishing) host->pauseJob(j.id);
            else {
                host->resumeJob(j.id);
                host->setLevel(j.id, l, j.finishing ? std::clamp(j.request.threads, 1, 4) : (l >= DegradeLevel::L2CatchUp ? 1 : std::clamp(config.threadsWhileRecording, 1, 2)),
                               l == DegradeLevel::L0Live ? config.partialIntervalMs : 0);
            }
        }
        emit q->levelChanged(j.id, int(l), QString::fromStdString(reason)); display(j); report(j);
    }
    void advanceRecProbe(Job &j, const std::optional<RecordingHealthDecision> &decision) {
        if (!j.recProbe || j.degrade.level() != DegradeLevel::L3Deferred) return;
        if (j.paused || !decision || std::string_view(decision->reason) == "ineligible") {
            j.recProbeLastMs = 0;
            return;
        }
        const auto nowMs = j.lastSample.nowMs;
        if (j.recProbeLastMs) j.recProbeEffMs += nowMs - j.recProbeLastMs;
        j.recProbeLastMs = nowMs;
        if (j.recProbeEffMs < testDuration(20000)) {
            if (j.recProbeEffMs >= testDuration(10000) && decision->mature && std::string_view(decision->reason) == "cpu")
                j.recProbeLossy = true;
            return;
        }
        j.recProbe = false;
        if (j.recProbeLossy) {
            j.recSuppressed = true;
            level(j, DegradeLevel::L2CatchUp, "recClear", DegradeLevel::L3Deferred);
        }
        qInfo() << (j.recProbeLossy ? "[SubDiag:rec] probe result=clear utcMs=" : "[SubDiag:rec] probe result=confirmed utcMs=")
                << QDateTime::currentMSecsSinceEpoch() << "job=" << j.id << "effectiveMs=" << j.recProbeEffMs;
    }
    void finishCommand(Job &j) {
        FinishTrace trace(j.id, "finishCommand");
        if (!host || !opened) { finishLog(j.id, "finishCommand deferred") << "host=" << bool(host) << "opened=" << opened; return; }
        host->setPriority(false); host->resumeJob(j.id);
        host->setLevel(j.id, j.degrade.level(), std::clamp(j.request.threads, 1, 4), 0);
        host->append(j.id, j.total);
        // C1 may apply finish before feeding the final append. A terminal splice
        // ensures the final input is closed even in that ordering (C issue in notes).
        host->splice(j.id, j.total);
        host->finish(j.id, j.total);
        finishLog(j.id, "finish command submitted") << "total16k=" << j.total;
    }
    void launch() {
        if (!active || active->terminal || (closing && !active->finishing)) return;
        auto &j = *active;
        detachHost(); expectedExit = false; exitOverride = 0;
        ++hostGen; streamRequested = false; streamActive = false;
        streamUptoAdvanceMs = 0; streamMessageUpto = 0;
        const auto gen = hostGen;
        host = factory->create("live");
        if (!host) { fail(j, int(ErrorCode::HostStartFailed), "Factory returned no host"); return; }
        j.watchdog.onProcessStarted(); j.inFlight = false; j.merger.onHostRestarted(); display(j, true);
        connect(host.get(), &AsrHostClient::hostLog, this, [this](const QString &level, QString text) {
            // Our host already aggregates hot events. Preserve its transitions; bound other
            // engine/stderr chatter to one sample per five seconds, with a dropped count.
            if (!text.startsWith("[SubDiag:host]")) {
                if (hostLogWindow.isValid() && hostLogWindow.elapsed() < 5000) { ++suppressedHostLogs; return; }
                hostLogWindow.start();
                qInfo() << "[SubDiag:client] hostLog level=" << level << "suppressed=" << suppressedHostLogs
                        << "text=" << text.left(1024).replace('\n', ' ').replace('\r', ' ');
                suppressedHostLogs = 0;
            } else qInfo().noquote() << text.left(4096).replace('\n', ' ').replace('\r', ' ');
        });
        connect(host.get(), &AsrHostClient::ready, this, [this](const QStringList &) {
            if (!active) return;
            auto &j = *active;
            j.watchdog.onLoadStarted(); auto req = j.request;
            if (!j.finishing && j.live) { req.backend = Backend::Cpu; req.threads = std::clamp(config.threadsWhileRecording, 1, QThread::idealThreadCount() > 4 ? 2 : 1); }
            if (req.stream) {
                const bool hasFeature = host->hostFeatures().contains(QStringLiteral("stream"));
                const bool isZh = req.language == "zh";
                if (!hasFeature || j.streamDisabled || !j.live || j.finishing || !isZh) {
                    if (!j.streamDisabled && j.live && !j.finishing) {
                        if (!hasFeature) setReason(j, "features");
                        else if (!isZh) setReason(j, "language");
                    }
                    req.stream.reset();
                }
            }
            streamRequested = req.stream.has_value();
            host->load(req, config);
        });
        connect(host.get(), &AsrHostClient::loaded, this, [this](const QString &backend, const QString &) {
            if (!active) return; auto &j = *active;
            j.watchdog.onLoaded(); j.watchdog.setBackend(proto::parseBackend(backend.toStdString()).value_or(Backend::Cpu));
            if (streamRequested) {
                const auto reason = host->property("subrecStreamFallbackReason").toString().toStdString();
                if (!reason.empty()) {
                    j.streamDisabled = true;
                    setReason(j, reason);
                    streamActive = false;
                } else {
                    streamActive = true;
                }
            } else {
                streamActive = false;
            }
            j.decodeTotal = 0; j.decodedEnd = resume(j);
            host->open(j.id, j.spool, resume(j), j.committed, j.live && !j.finishing); opened = true;
            resetStreamOrigin(j);
            for (auto at : j.doc.hardBoundaries16k()) if (at > resume(j)) host->splice(j.id, at);
            level(j, j.degrade.level(), j.degrade.reason());
            if (j.finishing) finishCommand(j);
        });
        connect(host.get(), &AsrHostClient::heartbeat, this, [this](qint64 seq, int) { if (active) active->watchdog.onHeartbeat(seq); });
        connect(host.get(), &AsrHostClient::busy, this, [this](qint64 b, qint64 e, qint64 n) {
            if (!active) return; active->busyAt = clock.nowMs(); active->busyBegin = b; active->busyEnd = e;
            active->inFlight = true; active->busySamples = n;
            // WP-B2: the poison key is the segment start. A partial busy ends at the committed
            // watermark, which differs on every restart, so [b, e) never repeats while the segment
            // is open. samples stays real, so the decode timeout is unchanged.
            active->watchdog.onBusy(b, b, n);
        });
        connect(host.get(), &AsrHostClient::partialReady, this, [this](PartialSegment p) {
            if (!active || p.job != active->id) return;
            if (p.upto16k > active->diagnosticPartialUpto) {
                active->diagnosticPartialUpto = p.upto16k; recordProgress(p.job);
            }
            active->partialDecodeMs += std::max<qint64>(0, clock.nowMs() - active->busyAt);
            active->watchdog.onIdle(); active->inFlight = false; p.id = active->segmentId(p.begin16k); active->merger.onPartial(p); display(*active);
        });
        connect(host.get(), &AsrHostClient::finalReady, this, [this](FinalSegment f) {
            if (!active || f.job != active->id) return; auto &j = *active;
            j.watchdog.onIdle(); j.inFlight = false;
            if (f.end16k > f.begin16k) {
                const auto now = clock.nowMs();
                const double r = (streamActive ? double(f.decodeMs) : (f.decodeMs + j.partialDecodeMs)) / ((f.end16k - f.begin16k) / 16.0);
                const double weight = j.rtfAt ? 1 - std::exp(-double(now - j.rtfAt) / 30000.0) : 1;
                j.rtf += weight * (r - j.rtf); j.rtfAt = now; j.partialDecodeMs = 0;
            }
            f.id = j.segmentId(f.begin16k); j.merger.onFinal(f);
            if (f.end16k > j.done) recordProgress(j.id);
            j.done = std::max<qint64>(j.done, f.end16k); display(j);
            auto st = j.merger.flushPart(srtPartPath(j.srt), {});
            if (!st.ok()) fail(j, int(st.code), QString::fromStdString(st.message));
        });
        connect(host.get(), &AsrHostClient::streamReady, this, [this, gen, staleLogged = false](const StreamUpdate &u) mutable {
            if (gen != hostGen) {
                if (!staleLogged) {
                    staleLogged = true;
                    qInfo() << "[SubDiag:stream] stale-gen utcMs=" << QDateTime::currentMSecsSinceEpoch()
                            << "job=" << u.job << "gen=" << gen << "currentGen=" << hostGen;
                }
                return;
            }
            if (!active || u.job != active->id) return;
            auto &j = *active;
            if (j.streamDisabled || !streamActive) return;
            if (!u.fault.empty()) {
                j.streamDisabled = true;
                streamActive = false;
                setReason(j, "fault");
                j.partialDecodeMs = 0;
                qInfo() << "[SubDiag:stream] fault utcMs=" << QDateTime::currentMSecsSinceEpoch() << "job=" << j.id
                        << "utt=" << u.utt << "fault=" << QString::fromStdString(u.fault).left(256);
                return;
            }
            diagnostic->streamN.fetch_add(1, std::memory_order_relaxed);
            if (u.upto16k > streamUpto) {
                streamUptoAdvanceMs = clock.nowMs();
                streamMessageUpto = u.upto16k;
            }
            streamUpto = std::max<qint64>(streamUpto, u.upto16k);
            j.merger.onStream(u);
            diagnostic->streamRevisions.store(j.merger.streamRevisions(), std::memory_order_relaxed);
            display(j);
        });
        connect(host.get(), &AsrHostClient::progress, this, [this](JobId id, qint64 done, double decode) {
            if (!active || id != active->id) return; auto &j = *active;
            if (done > j.done) recordProgress(id);
            j.decodedEnd = done; j.decodeTotal = decode; j.done = std::max(j.done, done); report(j);
        });
        connect(host.get(), &AsrHostClient::jobDone, this, [this](JobId id) {
            const char *reason = !active ? "no-active-job" : active->id != id ? "job-mismatch"
                : !active->finishing ? "not-finishing" : "accepted";
            finishLog(id, "done received") << "decision=" << reason << "activeJob=" << (active ? active->id : 0);
            if (!active || active->id != id || !active->finishing) return;
            complete(*active);
        });
        connect(host.get(), &AsrHostClient::failed, this, [this](JobId id, int code, const QString &message) {
            if (!active || (id && id != active->id)) return;
            if (code == int(ErrorCode::HostProtocolError)) { exitOverride = code; host->kill(); }
            else fail(*active, code, message);
        });
        connect(host.get(), &AsrHostClient::exited, this, [this](int raw, bool crashed) {
            opened = false;
            const bool wasActive = streamActive;
            streamActive = false; streamRequested = false;
            if (!active || expectedExit || active->terminal) return;
            auto &j = *active; int code = exitOverride ? exitOverride : normalizedExit(raw); exitOverride = 0;
            if (unavailableCode(code)) { fail(j, code == proto::kExitCpuUnsupported ? int(ErrorCode::HostCpuUnsupported) : code, "ASR component unavailable"); return; }
            if (code == proto::kExitOutOfMemory && wasActive) {
                j.streamDisabled = true;
                setReason(j, "oom");
            } else if (wasActive) {
                j.streamDisabled = true;
                setReason(j, "crash");
            }
            const auto plan = j.watchdog.onExit(code, crashed, resume(j));
            // poison implies the previous exit also failed in flight on the same segment start;
            // skip to the farther of the two in-flight ends (plan.skipTo16k is that start here).
            const qint64 skipTo = std::max(j.failedBusyEnd, j.busyEnd); j.failedBusyEnd = j.busyEnd;
            j.merger.onHostRestarted(); display(j, true);
            if (code == proto::kExitOutOfMemory) {
                ++j.ooms; level(j, j.ooms == 1 ? DegradeLevel::L1FinalOnly : DegradeLevel::L3Deferred, "oom");
                if (j.ooms >= 2 && !j.finishing) { j.deferredRetry = true; return; }
            }
            if (plan.poison) {
                j.doc.markPoison(j.busyBegin, skipTo); j.resume = skipTo;
                emit q->jobFailed(j.id, int(ErrorCode::JobPoisonSegment), "Skipped repeatedly failing audio interval");
            }
            if (plan.forceCpu) j.request.backend = Backend::Cpu;
            if (!plan.allowed || j.afterRetry) {
                if (j.finishing) { fail(j, int(ErrorCode::HostRestartExhausted), "ASR recovery exhausted"); return; }
                j.deferredRetry = true; level(j, DegradeLevel::L3Deferred, "restartExhausted"); return;
            }
            emit q->hostRestarting(++j.attempts, plan.delayMs); retry.start(plan.delayMs);
        });
        host->start(j.live && !j.finishing);
    }
    Status sidecar(Job &j, bool incomplete) {
        FinishTrace trace(j.id, "sidecar write");
        QJsonObject object;
        object["incomplete"] = incomplete;
        object["segments"] = QJsonDocument::fromJson(QByteArray::fromStdString(toJson(j.doc.segmentsForSidecar()))).array();
        auto p = j.srt; p.replace_extension(".subrec.json");
        const auto bytes = QJsonDocument(object).toJson();
        const auto st = writeFileAtomic(p, std::string_view(bytes.constData(), size_t(bytes.size())));
        finishLog(j.id, "sidecar result") << "code=" << int(st.code);
        return st;
    }
    void complete(Job &j) {
        FinishTrace trace(j.id, "complete");
        QElapsedTimer writeTime; writeTime.start();
        finishLog(j.id, "finalize start") << "writeSrt=" << j.writeSrt;
        Status st = j.writeSrt ? j.merger.finalize(j.srt, {}) : j.merger.flushPart(srtPartPath(j.srt), {});
        finishLog(j.id, "finalize end") << "elapsedMs=" << writeTime.elapsed() << "code=" << int(st.code);
        if (!st.ok()) { fail(j, int(st.code), QString::fromStdString(st.message)); return; }
        st = sidecar(j, false);
        if (!st.ok()) { fail(j, int(st.code), QString::fromStdString(st.message)); return; }
        j.terminal = true;
        if (j.writeSrt) {
            finishLog(j.id, "part removal start"); writeTime.restart();
            const bool removed = QFile::remove(stringOf(srtPartPath(j.srt)));
            finishLog(j.id, "part removal end") << "removed=" << removed << "elapsedMs=" << writeTime.elapsed();
            emit q->stateChanged(j.id, 3, 1, 0); emit q->jobFinished(j.id, stringOf(j.srt));
        }
        else emit q->jobFailed(j.id, int(ErrorCode::JobCancelled), "Recording was not finalized");
        display(j, true); detachHost(); active = nullptr; next();
    }
    void next() {
        if (active || closing) return;
        while (!queued.empty()) {
            auto j = find(queued.front()); queued.pop_front();
            if (!j || j->terminal) continue;
            resetStreamDiagnostics(); streamUpto = 0; streamGraceUntilMs = 0;
            active = j; launch(); return;
        }
    }
    const char *f8MissingReason(const Job &job) const {
        if (!streamActive) return "inactive";
        if (job.streamDisabled) return "disabled";
        if (job.degrade.level() != DegradeLevel::L0Live) return "level";
        if (job.paused) return "paused";
        if (!opened) return "notOpened";
        return "grace";
    }
    void observeF8(Job &job, const LoadSample &load, bool checked, HostWatchdog::Verdict verdict) const {
        const auto &lag = load.streamLagSec;
        const auto &previous = job.f8Ring[(job.f8Next + job.f8Ring.size() - 1) % job.f8Ring.size()];
        const bool sameGen = job.f8Count && previous.gen == hostGen;
        const qint64 tickGapMs = job.f8Count ? load.nowMs - previous.nowMs : -1;
        auto &sample = job.f8Ring[job.f8Next];
        sample = {load.nowMs, hostGen, lag.has_value(), lag ? "" : f8MissingReason(job), lag.value_or(0),
                  streamUpto, job.committed, checked && verdict == HostWatchdog::Verdict::Ok, int(job.degrade.level())};
        job.f8Next = (job.f8Next + 1) % job.f8Ring.size();
        job.f8Count = std::min(job.f8Count + 1, job.f8Ring.size());

        const bool over = lag && *lag > 3.0;
        const bool high = lag && *lag > 10.0 && sample.verdictOk;
        job.f8OverStreak = high ? (sameGen ? job.f8OverStreak + 1 : 1) : 0;
        const bool kill = high && !job.streamKilled;
        auto logEvent = [&](const char *event, bool killEvent) {
            const bool capped = !killEvent && job.f8Lines == 600;
            if (capped) {
                if (job.f8Capped) return;
                job.f8Capped = true;
            } else if (!killEvent) ++job.f8Lines;
            const qint64 dUpto = sameGen ? sample.upto - previous.upto : -1;
            const qint64 dCommitted = sameGen ? sample.committed - previous.committed : -1;
            const qint64 sinceAdvanceMs = streamMessageUpto ? sample.nowMs - streamUptoAdvanceMs : -1;
            const char *cand = "na";
            if (killEvent && sameGen) {
                if (dUpto == 0 && dCommitted > 0 && job.f8OverStreak >= 2) cand = "fire";
                else if (dUpto == 0 && dCommitted > 0 && sinceAdvanceMs >= tickGapMs) cand = "stalled";
                else if ((dUpto > 0 && streamMessageUpto > previous.upto)
                         || (sinceAdvanceMs >= 0 && sinceAdvanceMs < tickGapMs)) cand = "progress";
            }
            qInfo().nospace().noquote() << "[SubDiag:streamF8] event=" << (capped ? "capped" : event)
                << " utcMs=" << QDateTime::currentMSecsSinceEpoch()
                << " job=" << job.id << " gen=" << sample.gen << " level=" << sample.level
                << " lag=" << (lag ? QString::number(*lag, 'f', 3) : QStringLiteral("none")) << " why=" << (capped ? "" : sample.why)
                << " bandMs=" << sample.nowMs - job.f8BandStartMs << " overStreak=" << job.f8OverStreak
                << " upto=" << sample.upto << " committed=" << sample.committed << " dUpto=" << dUpto << " dCommitted=" << dCommitted
                << " sinceAdvanceMs=" << sinceAdvanceMs << " tickGapMs=" << tickGapMs << " verdict=" << f8Verdict(checked, verdict)
                << " f8=" << int(kill) << " cand=" << cand;
            if (killEvent) job.logF8Trail(sample);
        };
        if (job.f8InBand && (!over || !sameGen)) {
            job.f8InBand = false;
            const bool reloading = !sameGen && !job.streamDisabled && job.streamFallbackReason.empty();
            if (streamActive || reloading) logEvent("end", false);
        }
        if (over) {
            if (!job.f8InBand) job.f8BandStartMs = sample.nowMs;
            job.f8InBand = !kill;
            logEvent(kill ? "kill" : "over", kill);
        }
    }
    void tick() {
        if (!active) return; auto &j = *active;
        auto verdict = HostWatchdog::Verdict::Ok;
        bool watchdogChecked = false;
        if (host && host->isRunning() && !expectedExit) {
            // B2b: a dropped partial (B1) leaves its busy unanswered, and the host sends nothing more
            // until it has new input. busy carries no kind, so while the host has no input beyond
            // the in-flight busy, restart its decode clock; it runs in full once input arrives.
            if (j.inFlight && waitsForInput(j)) j.watchdog.onBusy(j.busyBegin, j.busyBegin, j.busySamples);
            verdict = j.watchdog.poll(clock.nowMs());
            watchdogChecked = true;
            if (verdict != HostWatchdog::Verdict::Ok) {
                if (verdict == HostWatchdog::Verdict::KillLoadTimeout) { fail(j, int(ErrorCode::EngineLoadFailed), "ASR load timed out"); return; }
                exitOverride = int(verdict == HostWatchdog::Verdict::KillDecodeTimeout ? ErrorCode::HostDecodeTimeout : ErrorCode::HostHeartbeatLost);
                finishLog(j.id, "watchdog kill") << "code=" << exitOverride << "b16k=" << j.busyBegin << "e16k=" << j.busyEnd
                                                 << "committed=" << j.committed;
                host->kill();
            }
        }
        if (!j.finishing) {
            LoadSample s; s.nowMs = clock.nowMs(); s.lagSec = std::max<qint64>(0, j.committed - j.done) / 16000.0; s.rtfEwma = j.rtf; s.health = health;
            std::optional<double> streamLag;
            if (streamActive && !j.streamDisabled && j.degrade.level() == DegradeLevel::L0Live
                && !j.paused && !j.finishing && opened && s.nowMs >= streamGraceUntilMs) {
                streamLag = std::max<qint64>(0, j.committed - streamUpto) / 16000.0;
                double prev = diagnostic->streamLagMaxSec.load(std::memory_order_relaxed);
                while (*streamLag > prev && !diagnostic->streamLagMaxSec.compare_exchange_weak(prev, *streamLag, std::memory_order_relaxed)) {}
            }
            s.streamLagSec = streamLag;
#ifdef Q_OS_WIN
            auto u64 = [](FILETIME f) { return (uint64_t(f.dwHighDateTime) << 32) | f.dwLowDateTime; };
            FILETIME idle{}, kernel{}, user{};
            if (GetSystemTimes(&idle, &kernel, &user)) {
                auto i = u64(idle), k = u64(kernel), u = u64(user), total = k - cpuKernel + u - cpuUser;
                if (cpuAt && total) s.sysCpu = 100.0 * (1.0 - double(i - cpuIdle) / total);
                cpuIdle = i; cpuKernel = k; cpuUser = u;
            }
            if (host) {
                auto process = host->findChild<QProcess *>();
                auto h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, process ? DWORD(process->processId()) : 0);
                FILETIME created{}, ended{};
                if (h) {
                    if (GetProcessTimes(h, &created, &ended, &kernel, &user)) {
                        auto n = u64(kernel) + u64(user);
                        if (cpuAt && n >= procCpu && s.nowMs > cpuAt) s.hostCpuCores = double(n - procCpu) / ((s.nowMs - cpuAt) * 10000.0);
                        procCpu = n;
                    }
                    CloseHandle(h);
                }
            }
            cpuAt = s.nowMs;
#endif
            // Deterministic health tests use the same gated injection as the
            // existing test clock scale; production keeps the measured CPU.
            double cpuCoresOverride = 0;
            if (capture::test::readTestAsrHostCpuCoresOverride(cpuCoresOverride)) {
                s.hostCpuCores = cpuCoresOverride;
            } else if (const auto value = capture::test::hookEnvironment("SUBREC_TEST_ASR_HOST_CPU_CORES")) {
                bool ok = false; const auto cores = QString::fromLatin1(value).toDouble(&ok);
                if (ok && std::isfinite(cores) && cores >= 0) s.hostCpuCores = cores;
            }
            if (j.lastSample.nowMs == 0 || s.nowMs - j.windowStartSample.nowMs > 10000)
                j.windowStartSample = j.lastSample.nowMs ? j.lastSample : s;
            j.lastSample = s;
            // O8: level lines alone cannot show rtf/lag between transitions; sample every 5 s.
            if (s.nowMs - j.loadLogAt >= 5000) {
                j.loadLogAt = s.nowMs;
                qInfo() << "[SubDiag:load] utcMs=" << QDateTime::currentMSecsSinceEpoch() << "job=" << j.id
                        << "level=" << int(j.degrade.level()) << "lagSec=" << s.lagSec << "rtf=" << s.rtfEwma
                        << "sysCpu=" << s.sysCpu << "hostCpuCores=" << s.hostCpuCores
                        << "committed=" << j.committed << "done=" << j.done
                        << "lineChanges=" << j.lineChanges << "lineChars=" << (confirmed.size() + tentative.size());
                j.lineChanges = 0;
            }
            // O2: the level diagnostics above keep raw measurements; only the controller's
            // rec inputs are narrowed. rec means live ASR starves a running recording, so
            // (a) a host that is not open (model load/reload) contributes no CPU: pausing
            // the job cannot relieve it; (b) drops/frames count from a baseline taken once
            // the host is open and two successive health snapshots both show new frames,
            // which leaves capture-start timestamp artifacts outside every rec window.
            LoadSample fed = s;
            fed.streamLagSec = streamLag;
            observeF8(j, fed, watchdogChecked, verdict);
            if (streamLag && *streamLag > 10.0 && watchdogChecked && verdict == HostWatchdog::Verdict::Ok && !j.streamKilled) {
                j.streamKilled = true;
                j.streamDisabled = true;
                setReason(j, "kill");
                diagnostic->streamKills.fetch_add(1, std::memory_order_relaxed);
                qInfo() << "[SubDiag:stream] kill utcMs=" << QDateTime::currentMSecsSinceEpoch()
                        << "job=" << j.id << "streamLagSec=" << *streamLag
                        << "committed=" << j.committed << "streamUpto=" << streamUpto;
                launch();
                return;
            }
            if (!opened) fed.hostCpuCores = 0;
            if (j.recBase && (health.videoFrames < j.recBase->videoFrames || health.videoTickDrops < j.recBase->videoTickDrops)) {
                j.recBase.reset();   // New capture session: establish a fresh baseline.
                j.recordingWindow.reset();
            }
            if (!j.recBase && opened && j.recPrevFrames && health.videoFrames > j.recPrevFrames) {
                j.recBase = health;
                finishLog(j.id, "rec baseline") << "frames=" << health.videoFrames << "drops=" << health.videoTickDrops;
            }
            j.recPrevFrames = health.videoFrames;
            if (!j.recBase) fed.health = {};
            else { fed.health.videoFrames -= j.recBase->videoFrames; fed.health.videoTickDrops -= j.recBase->videoTickDrops; }
            const auto before = j.degrade.level();   // change() 会先改 m_level，需在 tick 前取 from
            std::optional<RecordingHealthDecision> decision;
            if (evidence) decision = j.recordingWindow.evaluate(fed, *evidence, opened && j.recBase.has_value());
            if (decision && decision->mature && s.nowMs - j.recWindowLogAt >= 10000) {
                j.recWindowLogAt = s.nowMs;
                qInfo() << "[SubDiag:rec] window utcMs=" << QDateTime::currentMSecsSinceEpoch()
                        << "job=" << j.id << "level=" << int(before) << "frames=" << double(decision->frames)
                        << "validatedDrops=" << decision->validatedDrops << "matchedPairs=" << decision->matchedPairs
                        << "phaseSlipPairs=" << decision->phaseSlipPairs << "lossBuckets=" << decision->lossBuckets
                        << "largestBurst=" << decision->largestBurst << "averageHostCpuCores=" << decision->averageCpu
                        << "qualification=" << decision->reason;
            }
            const std::string_view qualification = decision ? decision->reason : "";
            auto controllerDecision = decision;
            if (j.recSuppressed && controllerDecision && controllerDecision->unhealthy && qualification != "burst")
                controllerDecision->unhealthy = false;
            const auto changed = controllerDecision ? j.degrade.tick(fed, *controllerDecision) : j.degrade.tick(fed);
            if (changed) {
                if (decision && changed->second == "rec") {
                    qInfo() << "[SubDiag:rec] decision utcMs=" << QDateTime::currentMSecsSinceEpoch()
                            << "job=" << j.id << "windowMs=" << thresholds().recWindowMs
                            << "frames=" << double(decision->frames) << "rawDrops=" << double(decision->rawDrops)
                            << "validatedDrops=" << decision->validatedDrops << "matchedPairs=" << decision->matchedPairs
                            << "lossBuckets=" << decision->lossBuckets << "largestBurst=" << decision->largestBurst
                            << "averageHostCpuCores=" << decision->averageCpu << "latestHostCpuCores=" << decision->latestCpu
                            << "qualification=" << decision->reason << "generation=" << evidence->generation
                            << "sampleAgeMs=" << (s.nowMs - evidence->observedMs);
                    qInfo() << "[SubDiag:rec] phase utcMs=" << QDateTime::currentMSecsSinceEpoch()
                            << "job=" << j.id << "phaseSlipPairs=" << decision->phaseSlipPairs
                            << "rateLimitedPairs=" << decision->rateLimitedPairs
                            << "nominalFrames=" << double(decision->nominalFrames);
                    if (qualification == "sustained_loss" || qualification == "pair_rate") {
                        j.recProbe = true;
                        j.recProbeEffMs = 0; j.recProbeLastMs = s.nowMs; j.recProbeLossy = false;
                        qInfo() << "[SubDiag:rec] probe start utcMs=" << QDateTime::currentMSecsSinceEpoch()
                                << "job=" << j.id << "qualification=" << decision->reason;
                    }
                }
                level(j, changed->first, changed->second, before);
            }
            advanceRecProbe(j, decision);
        }
        display(j); report(j);
        if (j.merger.shouldFlushPart(clock.nowMs())) {
            const auto st = j.merger.flushPart(srtPartPath(j.srt), {});
            if (!st.ok()) fail(j, int(st.code), QString::fromStdString(st.message));
        }
    }
};
RunnerState *state(const SubtitleJobRunner *q) {
    for (auto c : q->children()) if (auto s = dynamic_cast<RunnerState *>(c)) return s;
    Q_UNREACHABLE();
}
}
SubtitleJobRunner::SubtitleJobRunner(AsrHostClientFactory *factory, QObject *parent) : QObject(parent) { new RunnerState(this, factory); }
SubtitleJobRunner::~SubtitleJobRunner() {
    auto s = state(this); s->closing = true;
    if (s->host) s->host->disconnect(s);
    delete s; // unique_ptr destroys/reaps the final host even without an event loop
}
void SubtitleJobRunner::submit(quint64 id, QString video, QString spool, EngineRequest request, CueConfig cues, bool live) {
    auto s = state(this);
    // Completed jobs no longer need a document; keep only active/queued work.
    for (auto it = s->jobs.begin(); it != s->jobs.end();) {
        if (it->second->terminal && it->second.get() != s->active) it = s->jobs.erase(it); else ++it;
    }
    if (s->closing || s->find(id)) { emit jobFailed(id, int(ErrorCode::InvalidArgument), "Duplicate job or service shut down"); return; }
    auto j = std::make_unique<Job>(id, video, spool, request, cues, live, s->config, s->clock);
    if (s->active) { s->active->merger.onHostRestarted(); s->display(*s->active, true); s->queued.push_back(s->active->id); s->detachHost(); }
    { std::lock_guard<std::mutex> lock(s->streamReasonMutex); s->streamReasons.erase(id); }
    s->resetStreamDiagnostics(); s->streamUpto = 0; s->streamGraceUntilMs = 0;
    s->active = j.get(); s->jobs.emplace(id, std::move(j));
    s->report(*s->active); if (live) s->launch(); else s->level(*s->active, DegradeLevel::L3Deferred, "after");
}
void SubtitleJobRunner::notifyCommitted(quint64 id, qint64 n) {
    auto s = state(this);
    if (auto j = s->find(id); j && !j->terminal) {
        const bool resumed = j->paused && n > j->committed && n > j->pauseAt16k + 1;
        j->committed = std::max(j->committed, n);
        if (resumed) {
            j->paused = false;
            j->pauseAt16k = -1;
            if (j == s->active) s->resetStreamOrigin(*j);
        }
        if (j == s->active && s->opened) s->host->append(id, j->committed);
    }
}
void SubtitleJobRunner::notifySplice(quint64 id, qint64 n) {
    auto s = state(this);
    if (auto j = s->find(id); j && !j->terminal) {
        j->paused = true;
        j->pauseAt16k = n;
        j->merger.onSplice(n);
        s->display(*j, true);
        if (j == s->active && s->opened) s->host->splice(id, n);
    }
}
void SubtitleJobRunner::finishJob(quint64 id, qint64 total, bool writeSrt) {
    FinishTrace trace(id, "finishJob");
    auto s = state(this); auto j = s->find(id); if (!j || j->terminal) return;
    finishLog(id, "finishing set") << "total16k=" << total << "writeSrt=" << writeSrt;
    j->recProbe = false;
    j->paused = false; j->pauseAt16k = -1;
    j->finishing = true; j->writeSrt = writeSrt; j->total = std::max<qint64>(0, total); j->committed = j->total; s->report(*j);
    if (!writeSrt) { if (j == s->active) s->complete(*j); else { j->terminal = true; j->merger.flushPart(srtPartPath(j->srt), {}); emit jobFailed(id, int(ErrorCode::JobCancelled), "Recording was not finalized"); } return; }
    if (j != s->active) return;
    if (j->deferredRetry) { j->afterRetry = true; j->watchdog.resetForJob(); s->launch(); }
    else if (!s->host) s->launch();
    else if (s->opened) s->finishCommand(*j);
}
void SubtitleJobRunner::cancelJob(quint64 id) { auto s = state(this); if (auto j = s->find(id)) s->fail(*j, int(ErrorCode::JobCancelled), "Subtitle job cancelled"); }
void SubtitleJobRunner::setLiveConfig(LiveConfig c) {
    auto s = state(this);
    const bool reload = c.maxSegmentMs != s->config.maxSegmentMs || c.endpointSilenceMs != s->config.endpointSilenceMs || c.appendThrottleMs != s->config.appendThrottleMs;
    s->config = c;
    for (auto &[id, j] : s->jobs) if (!j->terminal) {
        j->merger.setLiveConfig(c);
        if (j.get() == s->active && !(j->recProbe && j->degrade.level() == DegradeLevel::L3Deferred))
            s->level(*j, j->degrade.level(), j->degrade.reason());
    }
    if (reload && s->active && s->opened) s->launch();
}
void SubtitleJobRunner::onHealthSample(RecorderHealth h) { state(this)->health = h; }
void SubtitleJobRunner::onHealthSample(RecorderHealth h, const RecordingEvidence &e) {
    auto s = state(this); s->health = h; s->evidence = e;
}
void SubtitleJobRunner::onPauseSplice(JobId id) { auto s = state(this); if (auto j = s->find(id)) notifySplice(id, j->committed); }
void SubtitleJobRunner::restoreLive(JobId id) {
    auto s = state(this); auto j = s->find(id);
    if (!j || j->terminal || j->finishing || j->restored || j->degrade.level() != DegradeLevel::L3Deferred) return;
    j->recProbe = false;
    j->restored = true; s->level(*j, DegradeLevel::L2CatchUp, "manual");
    if (j == s->active && (!s->host || !s->host->isRunning())) s->launch();
}
void SubtitleJobRunner::shutdown(int timeoutMs) {
    auto s = state(this); if (s->closing) return; s->closing = true;
    QElapsedTimer elapsed; elapsed.start();
    // Nested event processing is confined to the subtitle thread, allowing final/done
    // and quit/kill deadlines to complete without blocking the GUI's event loop.
    while (s->active && s->active->finishing && elapsed.elapsed() < timeoutMs) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 5); QThread::msleep(1);
    }
    s->retry.stop(); s->poll.stop(); s->expectedExit = true;
    for (auto &[id, j] : s->jobs) if (!j->terminal) {
        j->merger.onHostRestarted();
        QElapsedTimer writeTime; writeTime.start();
        finishLog(id, "shutdown finalize start") << "writeSrt=" << (j->writeSrt && j->finishing);
        const auto st = j->writeSrt && j->finishing ? j->merger.finalize(j->srt, {}) : j->merger.flushPart(srtPartPath(j->srt), {});
        finishLog(id, "shutdown finalize end") << "elapsedMs=" << writeTime.elapsed() << "code=" << int(st.code);
        s->sidecar(*j, true); j->terminal = true;
        emit jobFailed(id, int(st.ok() ? ErrorCode::ShutdownIncomplete : st.code), "Subtitle output incomplete at shutdown");
    }
    if (s->host) {
        s->host->stop(std::max(0, timeoutMs - int(elapsed.elapsed())));
        while (s->host->isRunning() && elapsed.elapsed() < timeoutMs) { QCoreApplication::processEvents(QEventLoop::AllEvents, 5); QThread::msleep(1); }
        s->host->kill();
    }
}

// M0 puts Q_OBJECT on the class declaration line; explicitly request moc
// so CMake automoc does not miss that frozen spelling.
#include "moc_subtitle_job_runner.cpp"

std::shared_ptr<const subtitle::RunnerProgressDiagnostics> subtitle::runnerProgressDiagnostics(const SubtitleJobRunner *runner)
{
    return state(runner)->diagnostic;
}

namespace subtitle::detail {
std::string runnerStreamFallbackReason(const SubtitleJobRunner *runner, uint64_t job)
{
    if (!runner) return {};
    auto s = state(runner);
    std::lock_guard<std::mutex> lock(s->streamReasonMutex);
    auto it = s->streamReasons.find(job);
    return it == s->streamReasons.end() ? std::string{} : it->second;
}
}
