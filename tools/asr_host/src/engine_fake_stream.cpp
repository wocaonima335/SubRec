#include "engine_fake_stream.h"
#include "engine_fake.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <limits>
#include <mutex>
#include <sstream>
#include <stdexcept>

namespace asrhost {
namespace {
using subtitle::ErrorCode;
using subtitle::Status;

class FakeStreamEngine final : public IStreamEngine {
public:
    explicit FakeStreamEngine(std::string options) : m_factoryOptions(std::move(options)) {}
    Status load(const StreamRequest &request, std::string *backend) override
    {
        if (backend) backend->clear();
        m_loaded = false;
        if (!fakeEngineAllowed())
            return Status::error(ErrorCode::EngineUnknown, "stream fake requires SUBREC_ASR_TEST_HOOKS=1");
        auto st = parseFakeStreamOptions(request.fakeOptions.empty() ? m_factoryOptions
                                                                   : request.fakeOptions, m_options);
        if (!st.ok()) return st;
        if (m_options.streamLoadFail == 105) throw std::bad_alloc();
        if (m_options.streamLoadFail)
            return Status::error(static_cast<ErrorCode>(m_options.streamLoadFail), "fake stream load failure");
        if (request.endpoint.rule1SilenceMs <= 0 || request.endpoint.rule2SilenceMs < 0
            || request.endpoint.rule3MaxMs <= 0)
            return Status::error(ErrorCode::InvalidArgument, "invalid stream endpoint rules");
        m_endpoint = request.endpoint;
        m_endpoint.rule2SilenceMs = std::max(500, m_endpoint.rule2SilenceMs);
        { std::lock_guard<std::mutex> lock(m_mutex); m_cancelled = false; }
        m_utt = -1;
        m_loaded = true;
        if (backend) *backend = "cpu";
        return {};
    }
    void begin(int64_t at) override
    {
        if (!m_loaded || at < 0) throw std::runtime_error("stream fake begin before load or invalid offset");
        ++m_utt;
        m_base = at;
        m_samples = m_silence = m_pending = 0;
        m_speechSamples.clear();
        m_result = {};
        m_resultCalls = 0;
        m_finished = false;
    }
    void accept(const float *pcm, size_t n) override
    {
        if (wait(0)) return;
        if (m_utt < 0 || m_finished || (!pcm && n)) throw std::runtime_error("invalid stream fake input");
        for (size_t i = 0; i < n; ++i) {
            ++m_samples;
            // 固定能量阈值；记录语音样本位置，静音不造字，时间戳保留静音间隙。
            if (pcm[i] * pcm[i] >= 0.0001f) {
                m_speechSamples.push_back(m_samples - 1);
                m_silence = 0;
            } else {
                ++m_silence;
            }
        }
        m_pending += static_cast<int64_t>(n);
    }
    void decodeAvailable() override
    {
        if (wait(static_cast<double>(m_pending) / 16.0 * m_options.streamRtf)) return;
        m_pending = 0;
        const size_t count = (m_speechSamples.size() + (m_finished ? 3199 : 0)) / 3200;
        static const char *letters[] = {"流", "式", "字", "幕", "测", "试"};
        while (m_result.tokens.size() < count) {
            const size_t i = m_result.tokens.size();
            subtitle::Word w;
            w.text = letters[(i + m_options.seed) % 6];
            w.beginMs = (m_base + m_speechSamples[i * 3200]) / 16;
            w.endMs = (m_base + m_speechSamples[std::min((i + 1) * 3200, m_speechSamples.size()) - 1] + 1) / 16;
            m_result.text += w.text;
            m_result.tokens.push_back(std::move(w));
        }
    }
    StreamResult result() const override
    {
        auto r = m_result;
        ++m_resultCalls;
        if (m_options.streamRevise > 0 && m_resultCalls == m_options.streamRevise && !r.tokens.empty()) {
            r.tokens.back().text = "改";
            r.text.clear();
            for (const auto &w : r.tokens) r.text += w.text;
        }
        return r;
    }
    bool endpoint() const override
    {
        return m_samples >= static_cast<int64_t>(m_endpoint.rule3MaxMs) * 16
            || m_silence >= static_cast<int64_t>(m_endpoint.rule1SilenceMs) * 16
            || (!m_result.text.empty() && m_silence >= static_cast<int64_t>(m_endpoint.rule2SilenceMs) * 16);
    }
    void inputFinished() override { m_finished = true; }
    void requestCancel() noexcept override
    {
        { std::lock_guard<std::mutex> lock(m_mutex); m_cancelled = true; }
        m_cv.notify_all();
    }
private:
    bool wait(double ms)
    {
        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_cancelled) return true;
        if (m_options.streamThrow >= 0 && m_utt == m_options.streamThrow)
            throw std::runtime_error("fake stream exception");
        if (m_options.streamCrashAt >= 0 && m_utt == m_options.streamCrashAt) {
            std::fprintf(stderr, "subrec-asr: fake streamCrashAt=%lld\n", static_cast<long long>(m_utt));
            std::fflush(stderr);
            // 与已有 crashAtSeg 相同，子进程通过访问违例退出。
            *static_cast<volatile int *>(nullptr) = 0;
        }
        if (m_options.streamHang >= 0 && m_utt == m_options.streamHang)
            m_cv.wait(lock, [this] { return m_cancelled; });
        else if (ms > 0)
            m_cv.wait_for(lock, std::chrono::duration<double, std::milli>(ms), [this] { return m_cancelled; });
        return m_cancelled;
    }
    std::string m_factoryOptions;
    FakeStreamOptions m_options;
    StreamRequest::Endpoint m_endpoint;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    bool m_cancelled = false, m_loaded = false, m_finished = false;
    int64_t m_utt = -1, m_base = 0, m_samples = 0, m_silence = 0, m_pending = 0;
    mutable int64_t m_resultCalls = 0;
    std::vector<int64_t> m_speechSamples;
    StreamResult m_result;
};
} // namespace

subtitle::Status parseFakeStreamOptions(const std::string &text, FakeStreamOptions &out)
{
    FakeStreamOptions options;
    std::istringstream input(text);
    std::string item;
    while (std::getline(input, item, ',')) {
        const auto eq = item.find('=');
        const std::string key = item.substr(0, eq);
        auto invalid = [&] { return Status::error(ErrorCode::InvalidArgument, "invalid stream fake option: " + item); };
        if (eq == std::string::npos || eq + 1 == item.size()) return invalid();
        const auto value = item.substr(eq + 1);
        try {
            size_t used = 0;
            if (key == "streamRtf") {
                const double n = std::stod(value, &used);
                if (used != value.size() || !std::isfinite(n) || n < 0) return invalid();
                options.streamRtf = n;
            } else {
                const auto n = std::stoll(value, &used);
                if (used != value.size()) return invalid();
                if (key == "seed") {
                    if (n < 0 || n > std::numeric_limits<uint32_t>::max()) return invalid();
                    options.seed = static_cast<uint32_t>(n);
                } else {
                    if (n < -1 || n > std::numeric_limits<int>::max()) return invalid();
                    if (key == "streamCrashAt") options.streamCrashAt = static_cast<int>(n);
                    else if (key == "streamThrow") options.streamThrow = static_cast<int>(n);
                    else if (key == "streamLoadFail" && n >= 0) options.streamLoadFail = static_cast<int>(n);
                    else if (key == "streamHang") options.streamHang = static_cast<int>(n);
                    else if (key == "streamRevise" && n >= 0) options.streamRevise = static_cast<int>(n);
                    else return invalid();
                }
            }
        } catch (const std::invalid_argument &) { return invalid(); }
          catch (const std::out_of_range &) { return invalid(); }
    }
    if (!text.empty() && text.back() == ',')
        return Status::error(ErrorCode::InvalidArgument, "empty stream fake option");
    out = options;
    return {};
}

std::unique_ptr<IStreamEngine> createFakeStreamEngine(const std::string &options, Status *err)
{
    Status st;
    FakeStreamOptions parsed;
    if (!fakeEngineAllowed())
        st = Status::error(ErrorCode::EngineUnknown, "stream fake requires SUBREC_ASR_TEST_HOOKS=1");
    else
        st = parseFakeStreamOptions(options, parsed);
    if (err) *err = st;
    if (!st.ok()) return nullptr;
    return std::make_unique<FakeStreamEngine>(options);
}
} // namespace asrhost
