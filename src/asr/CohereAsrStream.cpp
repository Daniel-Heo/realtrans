// CohereAsrStream.cpp — CohereAsr 스트림(NemoVAD 소유·작업 스레드·결과 큐)과 토큰 디코드(NemoTokenizer)
// 빌드 조건: 포함 경로에 src\vad(nemo_vad.h)·src\tokenizer(nemo_tokenizer.h), 링크에 WebRtcVad,
//            nemo_vad.cpp·AudioDevice.cpp 함께 컴파일.
// 흐름: VAD 스레드 콜백(VadSink) → 대기 구간 큐 → 작업 스레드(StreamWorker): 300 ms 미만 버림 → 언어 결정 → 인식 → 디코드 → 결과 큐
#include "CohereAsr.h"

#include <chrono>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "../pipeline/FaultInject.h"
#include "../pipeline/TextConv.h"

// 외부 사본 헤더(수정 금지)의 형 변환 경고만 끈다(src/tokenizer, src/vad)
#pragma warning(push)
#pragma warning(disable : 4244 4267)
#include "nemo_tokenizer.h"
#include "nemo_vad.h"
#pragma warning(pop)

namespace asr {
namespace {
constexpr int kSampleRate = 16000;
constexpr int kSamplesPerMs = kSampleRate / 1000;
constexpr float kInt16Scale = 1.0f / 32768.0f;
// VAD 옵션: 기존 realtrans(runTransWin.py)와 같은 값 — test\cpp_vad\vad_cli 와 같음
constexpr int kVadAggressiveness = 2;
constexpr int kVadMinMs = 300;
constexpr int kVadMidMs = 3000;
constexpr int kVadMaxMs = 5000;
constexpr int kVadSilenceMinMs = 300;
constexpr float kVadRatio = 0.6f;
// 인식 조건
constexpr int kMinSegmentMs = 300;          // 이보다 짧은 구간은 인식하지 않고 버림
constexpr int kAutoLangMinMs = 4000;        // 자동 언어: 이보다 짧으면 직전 언어(§2.1, 모델 카드 4초)
constexpr int kLeadSilenceMs = 110;         // 모델에 넘기기 직전 구간 앞에 붙이는 0 무음
constexpr uint64_t kStreamDitherSeed = 0x5EED2026ull;   // D16: 구간마다 같은 시드로 다시 시작

double MsSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

struct PendingSegment {
    int64_t startSample = 0, endSample = 0;
    std::vector<int16_t> audio;
};
}  // namespace

const char* AsrInputName(AsrInput in) {
    switch (in) {
    case AsrInput::Microphone: return "microphone";
    case AsrInput::External: return kNemoExternalDevice;
    default: return "speaker";
    }
}

struct AsrStreamState {
    CohereAsr* owner = nullptr;
    NemoTokenizer tok;
    bool tokLoaded = false;
    std::mutex tokMutex;

    std::unique_ptr<NemoVAD> vad;
    std::thread worker;
    bool running = false;
    AsrStreamOptions opt;
    LogMelConfig savedMel;
    AsrLangHook hook = nullptr;
    void* hookCtx = nullptr;

    // 대기 구간(VAD 스레드 → 작업 스레드)
    mutable std::mutex m;
    std::condition_variable cv;
    std::deque<PendingSegment> pending;
    bool stop = false;
    bool working = false;
    AsrStreamStats stats;

    // 결과 큐(작업 스레드 → 사용자)
    std::mutex outM;
    std::condition_variable outCv;
    std::deque<AsrSegment> results;

    // 작업 스레드 전용
    std::string prevLang;
    uint64_t nextIndex = 0;
    std::vector<float> pcmF;
};

namespace {
// VAD 콜백(VAD 스레드): 구간을 복사해 대기 큐에 넣는다
struct VadSink {
    AsrStreamState* s;
    void operator()(const VADResult& r) const {
        try {   // VAD 스레드로 예외를 넘기지 않는다(메모리 부족 등 → 구간만 버림)
            PendingSegment p;
            p.startSample = r.start_sample;
            p.endSample = r.end_sample;
            p.audio = r.audio_data;
            {
                std::lock_guard<std::mutex> lock(s->m);
                s->pending.push_back(std::move(p));
            }
            s->cv.notify_one();
        } catch (...) {
            std::lock_guard<std::mutex> lock(s->m);
            ++s->stats.errors;
        }
    }
};

struct HasWorkOrStop {
    const AsrStreamState* s;
    bool operator()() const { return s->stop || !s->pending.empty(); }
};

struct HasResult {
    const AsrStreamState* s;
    bool operator()() const { return !s->results.empty(); }
};

// 언어 결정(§2.1, runTransWin.py main 규칙): 시험 훅 > 고정 언어 > (4초 미만 && 직전 언어 있음) 직전 언어 > unklang(감지)
void ProcessSegment(AsrStreamState* s, PendingSegment& seg) {
    const size_t n = seg.audio.size();
    if (n < static_cast<size_t>(kMinSegmentMs) * kSamplesPerMs) {
        std::lock_guard<std::mutex> lock(s->m);
        ++s->stats.droppedShort;
        return;
    }
    faultinject::Point("asr_segment");
    const auto t0 = std::chrono::steady_clock::now();
    AsrSegment out;
    out.startMs = static_cast<double>(seg.startSample) / kSamplesPerMs;
    out.endMs = static_cast<double>(seg.endSample) / kSamplesPerMs;
    out.audioMs = static_cast<double>(n) / kSamplesPerMs;

    const char* hookLang = s->hook ? s->hook(seg.startSample, seg.endSample, s->hookCtx) : nullptr;
    bool detect = false;
    if (hookLang != nullptr) out.promptLang = hookLang;
    else if (!s->opt.sourceLang.empty()) out.promptLang = s->opt.sourceLang;
    else if (n < static_cast<size_t>(kAutoLangMinMs) * kSamplesPerMs && !s->prevLang.empty()) out.promptLang = s->prevLang;
    else detect = true;   // 프롬프트 unklang

    // 모델에 넘기기 직전에만 앞에 0 무음 110ms를 붙인다. 길이 기준·audioMs·저장 wav는 실제 소리 기준 그대로
    const size_t pad = static_cast<size_t>(kLeadSilenceMs) * kSamplesPerMs;
    s->pcmF.assign(pad + n, 0.0f);
    for (size_t i = 0; i < n; ++i) s->pcmF[pad + i] = static_cast<float>(seg.audio[i]) * kInt16Scale;
    std::string err;
    bool ok = s->owner->Transcribe(s->pcmF.data(), pad + n, out.promptLang, out.asr, err);
    if (ok) ok = s->owner->DecodeText(out.asr.tokens, out.text, err);
    out.lang = detect ? out.asr.detectedLang : out.promptLang;
    if (ok) s->prevLang = out.lang;
    out.asr.text = out.text;
    out.error = ok ? std::string() : err;
    out.procMs = MsSince(t0);
    {
        std::lock_guard<std::mutex> lock(s->m);
        if (ok) ++s->stats.recognized; else ++s->stats.errors;
    }
    out.index = s->nextIndex++;
    {
        std::lock_guard<std::mutex> lock(s->outM);
        s->results.push_back(std::move(out));
    }
    s->outCv.notify_all();
}

// 작업 스레드에서 잡은 예외 → 오류 결과 하나(그 구간만 버리고 계속)
void PushFault(AsrStreamState* s, const PendingSegment& seg, const std::string& msg) noexcept {
    try {
        AsrSegment out;
        out.startMs = static_cast<double>(seg.startSample) / kSamplesPerMs;
        out.endMs = static_cast<double>(seg.endSample) / kSamplesPerMs;
        out.error = msg;
        {
            std::lock_guard<std::mutex> lock(s->m);
            ++s->stats.errors;
        }
        out.index = s->nextIndex++;
        {
            std::lock_guard<std::mutex> lock(s->outM);
            s->results.push_back(std::move(out));
        }
        s->outCv.notify_all();
    } catch (...) {
    }
}

void StreamWorker(AsrStreamState* s) {
    for (;;) {
        PendingSegment seg;
        {
            std::unique_lock<std::mutex> lock(s->m);
            s->cv.wait(lock, HasWorkOrStop{ s });
            if (s->stop) break;
            seg = std::move(s->pending.front());
            s->pending.pop_front();
            ++s->stats.segments;
            s->working = true;
        }
        std::string fault;
        try {
            ProcessSegment(s, seg);
        } catch (const std::exception& e) {
            fault = std::string("인식 작업 예외(구간 버림): ") + e.what();
        } catch (...) {
            fault = "인식 작업 예외(구간 버림): 알 수 없는 예외";
        }
        if (!fault.empty()) PushFault(s, seg, fault);
        {
            std::lock_guard<std::mutex> lock(s->m);
            s->working = false;
        }
    }
    std::lock_guard<std::mutex> lock(s->m);
    s->stats.segments += static_cast<int64_t>(s->pending.size());
    s->stats.discardedOnStop += static_cast<int64_t>(s->pending.size());
    s->pending.clear();
    s->working = false;
}

// VAD 정지(콜백 종료) → 작업 스레드 정지. 멜 설정은 restoreMel 이면 되돌림
void StopState(AsrStreamState* s, bool restoreMel) {
    if (!s->running) return;
    if (s->vad) s->vad->Stop();
    {
        std::lock_guard<std::mutex> lock(s->m);
        s->stop = true;
    }
    s->cv.notify_all();
    if (s->worker.joinable()) s->worker.join();
    s->vad.reset();
    if (restoreMel) s->owner->Mel().SetConfig(s->savedMel);
    s->running = false;
}

void FreeState(AsrStreamState* s) {
    if (s == nullptr) return;
    StopState(s, false);   // 소유자 소멸 중: 멜 복원 불필요
    delete s;
}
}  // namespace

AsrStreamState* CohereAsr::Stream() {
    if (stream_ == nullptr) {
        stream_ = new AsrStreamState();
        stream_->owner = this;
        streamFree_ = &FreeState;
    }
    return stream_;
}

bool CohereAsr::DecodeText(const std::vector<int32_t>& tokens, std::string& text, std::string& err) {
    AsrStreamState* s = Stream();
    std::lock_guard<std::mutex> lock(s->tokMutex);
    if (!s->tokLoaded) {
        if (tokenizerPath_.empty()) { err = "모델이 로드되지 않음(tokenizer.json 경로 없음)"; return false; }
        try {
            s->tok.loadTokenizer(tokenizerPath_);   // wide 경로(코드 페이지 무관)
        } catch (const std::exception& e) {
            err = std::string("토크나이저 로드 실패: ") + e.what();
            return false;
        }
        s->tokLoaded = true;
    }
    try {
        faultinject::Point("asr_decode");
        const std::vector<int> ids(tokens.begin(), tokens.end());
        text = s->tok.decode(ids, true);
    } catch (const std::exception& e) {
        err = std::string("토큰 디코드 실패: ") + e.what();
        return false;
    }
    return true;
}

bool CohereAsr::TranscribeText(const float* pcm, size_t n, const std::string& lang, AsrResult& out, std::string& err) {
    if (!Transcribe(pcm, n, lang, out, err)) return false;
    return DecodeText(out.tokens, out.text, err);
}

bool CohereAsr::StartStream(const AsrStreamOptions& opt, std::string& err) {
    if (!enc_ || !dec_) { err = "모델이 로드되지 않음"; return false; }
    AsrStreamState* s = Stream();
    if (s->running) { err = "스트림이 이미 실행 중"; return false; }
    std::string dummy;
    if (!DecodeText({}, dummy, err)) return false;   // 토크나이저를 시작 전에 읽어 둔다

    s->opt = opt;
    s->savedMel = mel_.Config();
    mel_.SetDither(opt.dither);
    mel_.SetDitherSeed(kStreamDitherSeed);
    {
        std::lock_guard<std::mutex> lock(s->m);
        s->stats = AsrStreamStats();
        s->pending.clear();
        s->stop = false;
        s->working = false;
    }
    {
        std::lock_guard<std::mutex> lock(s->outM);
        s->results.clear();
    }
    s->prevLang.clear();
    s->nextIndex = 0;

    s->vad = std::make_unique<NemoVAD>(kVadAggressiveness, AsrInputName(opt.input), kSampleRate);
    VADOptions o = s->vad->GetOptions();
    o.voiced_duration_min_ms = kVadMinMs;
    o.voiced_duration_mid_ms = kVadMidMs;
    o.voiced_duration_max_ms = kVadMaxMs;
    o.silence_duration_min_ms = kVadSilenceMinMs;
    o.ratio = kVadRatio;
    s->vad->SetOptions(o);
    s->vad->SetSpeechCallback(VadSink{ s });
    s->worker = std::thread(&StreamWorker, s);
    s->running = true;
    if (!s->vad->Start()) {
        StopState(s, true);
        err = std::string("VAD 시작 실패(") + AsrInputName(opt.input) + ")";
        return false;
    }
    return true;
}

void CohereAsr::StopStream() {
    if (stream_ != nullptr) StopState(stream_, true);
}

bool CohereAsr::IsStreaming() const { return stream_ != nullptr && stream_->running; }

bool CohereAsr::FeedPcm(const int16_t* data, size_t frames, int sampleRate, int channels, int timeoutMs) {
    if (!IsStreaming()) return false;
    return stream_->vad->FeedPcm(data, frames, sampleRate, channels, timeoutMs);
}

bool CohereAsr::FeedPcm(const float* data, size_t frames, int sampleRate, int channels, int timeoutMs) {
    if (!IsStreaming()) return false;
    return stream_->vad->FeedPcm(data, frames, sampleRate, channels, timeoutMs);
}

size_t CohereAsr::PendingInputSamples() const { return IsStreaming() ? stream_->vad->PendingSamples() : 0; }

int64_t CohereAsr::ProcessedInputSamples() const { return IsStreaming() ? stream_->vad->ProcessedSamples() : 0; }

bool CohereAsr::StreamIdle() const {
    if (stream_ == nullptr) return true;
    std::lock_guard<std::mutex> lock(stream_->m);
    return stream_->pending.empty() && !stream_->working;
}

bool CohereAsr::PopSegment(AsrSegment& out) {
    if (stream_ == nullptr) return false;
    std::lock_guard<std::mutex> lock(stream_->outM);
    if (stream_->results.empty()) return false;
    out = std::move(stream_->results.front());
    stream_->results.pop_front();
    return true;
}

bool CohereAsr::WaitSegment(AsrSegment& out, int timeoutMs) {
    AsrStreamState* s = Stream();
    std::unique_lock<std::mutex> lock(s->outM);
    if (!s->outCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), HasResult{ s })) return false;
    out = std::move(s->results.front());
    s->results.pop_front();
    return true;
}

AsrStreamStats CohereAsr::StreamStats() const {
    if (stream_ == nullptr) return AsrStreamStats();
    std::lock_guard<std::mutex> lock(stream_->m);
    return stream_->stats;
}

void CohereAsr::SetLangHook(AsrLangHook fn, void* ctx) {
    AsrStreamState* s = Stream();
    s->hook = fn;
    s->hookCtx = ctx;
}

}  // namespace asr
