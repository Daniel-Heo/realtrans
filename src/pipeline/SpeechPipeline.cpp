// SpeechPipeline.cpp — 작업 스레드(엔진 로드·스트림·번역·파일 번역)와 결과 큐(SpeechPipeline.h)
#include "SpeechPipeline.h"

#include <chrono>
#include <cstdio>

#include <windows.h>

#include "CohereAsr.h"
#include "FaultInject.h"
#include "TextConv.h"
#include "HalluFilter.h"
#include "HyMtTranslator.h"
#include "OrtRuntime.h"
#include "ort_genai_c.h"

namespace pipeline {
namespace {
constexpr int kSegmentPollMs = 50;        // 스트림 중 결과 대기 단위(명령 반응 시간)
constexpr int kIdleWaitMs = 200;          // 스트림이 없을 때 명령 대기 단위
constexpr int kFilePercentStart = 10;     // 파일 번역 진행률: 시작 10%, 끝 100%(기존 runTransWin.py 와 같은 척도)
constexpr int kFilePercentSpan = 90;
constexpr size_t kMinTextCodepoints = 2;  // 1글자 이하 구간은 버림(runTransWin.py: len(text) > 1)
constexpr wchar_t kFilterFile[] = L"hallucination_filter_cohere.json";
constexpr wchar_t kTokenizerFile[] = L"tokenizer.json";
constexpr char kLineBreak[] = "\r\n";     // 파일 번역 결과 줄바꿈(RichEdit)
constexpr char kJoinSpace[] = " ";
const char* const kNoSpaceLangs[] = {"zh", "ja"};
constexpr char kStopped[] = "종료 요청으로 중단";   // 조각 이음 없이 붙이는 목표 언어(HyMtTranslator 와 같은 규칙)

// CUDA 판 실행에 필요한 사용자 설치 DLL(CUDA 13·cuDNN 9). 배포본에는 넣지 않는다.
const wchar_t* const kCudaDlls[] = {L"cudart64_13.dll", L"cublas64_13.dll", L"cublasLt64_13.dll", L"cudnn64_9.dll"};

// 표준 DLL 검색 경로(실행 폴더·PATH 등)에서 못 찾는 CUDA DLL 이름. 모두 있으면 빈 문자열.
std::string FindMissingCudaDll() {
    for (const wchar_t* name : kCudaDlls) {
        HMODULE h = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_AS_DATAFILE);
        if (!h) return textconv::WideToUtf8(name);
        FreeLibrary(h);
    }
    return std::string();
}

// 같은 언어면 번역하지 않는다(기존 동작). 자동 언어의 짧은 구간(4초 미만)은 직전 언어를 쓰므로,
// 언어가 바뀐 직후 번역이 빠지지 않게 감지 언어(매 구간 계산됨)도 목표 언어일 때만 생략한다.
bool IsSameLangAsTarget(const asr::AsrSegment& seg, const std::string& tgtLang, bool autoLang) {
    if (tgtLang != seg.lang) return false;
    if (!autoLang || seg.asr.detectedLang.empty()) return true;
    return seg.asr.detectedLang == tgtLang;
}

double MsSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

std::string Fmt1(double v) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.1f", v);
    return buf;
}

bool IsSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string TrimCopy(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && IsSpace(s[b])) ++b;
    while (e > b && IsSpace(s[e - 1])) --e;
    return s.substr(b, e - b);
}

bool IsNoSpaceLang(const std::string& code) {
    for (const char* c : kNoSpaceLangs) {
        if (code == c) return true;
    }
    return false;
}

// 줄 단위로 나눈다(\r\n, \r, \n 모두 줄바꿈). 빈 줄도 유지.
void SplitLines(const std::string& text, std::vector<std::string>& lines) {
    lines.clear();
    std::string cur;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '\r' || c == '\n') {
            lines.push_back(cur);
            cur.clear();
            if (c == '\r' && i + 1 < text.size() && text[i + 1] == '\n') ++i;
        } else if (c != '\0') {
            cur += c;
        }
    }
    lines.push_back(cur);
}

asr::OrtDevice ToOrt(Device d) { return d == Device::Cuda ? asr::OrtDevice::Cuda : asr::OrtDevice::Cpu; }
mt::MtDevice ToMt(Device d) { return d == Device::Cuda ? mt::MtDevice::Cuda : mt::MtDevice::Cpu; }
asr::AsrInput ToAsr(Input in) { return in == Input::Microphone ? asr::AsrInput::Microphone : asr::AsrInput::Speaker; }

std::string ExceptionText(const char* what) { return what != nullptr ? std::string(what) : std::string("(설명 없음)"); }
}  // namespace

bool SpeechPipeline::HasCommand::operator()() const {
    return p->stop_ || p->dirty_ || !p->jobs_.empty();
}

SpeechPipeline::SpeechPipeline() = default;

SpeechPipeline::~SpeechPipeline() { Stop(); }

void SpeechPipeline::Start(const PipelineSettings& s) {
    if (th_.joinable()) {
        Apply(s);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_);
        want_ = s;
        stop_ = false;
        dirty_ = true;
    }
    cancel_.store(false);
    th_ = std::thread(&SpeechPipeline::ThreadMain, this);
}

double SpeechPipeline::Stop() {
    if (!th_.joinable()) return 0.0;
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(m_);
        stop_ = true;
    }
    cancel_.store(true);   // 진행 중인 인식(디코드 토큰마다)·번역(생성 토큰마다)이 바로 멈춘다
    cv_.notify_all();      // 명령 대기 깨움. 구간 대기(WaitSegment)는 kSegmentPollMs 안에 돌아온다
    th_.join();
    return MsSince(t0);
}

void SpeechPipeline::Apply(const PipelineSettings& s) {
    {
        std::lock_guard<std::mutex> lock(m_);
        want_ = s;
        dirty_ = true;
    }
    cv_.notify_all();
}

void SpeechPipeline::SetPaused(bool paused) {
    {
        std::lock_guard<std::mutex> lock(m_);
        paused_ = paused;
        dirty_ = true;
    }
    cv_.notify_all();
}

uint64_t SpeechPipeline::TranslateFile(const std::string& textUtf8, const std::string& tgtLang) {
    uint64_t id = 0;
    {
        std::lock_guard<std::mutex> lock(m_);
        id = nextJob_++;
        FileJob j;
        j.id = id;
        j.text = textUtf8;
        j.tgtLang = tgtLang;
        jobs_.push_back(std::move(j));
    }
    cv_.notify_all();
    return id;
}

bool SpeechPipeline::Pop(PipelineItem& out) {
    std::lock_guard<std::mutex> lock(outM_);
    if (out_.empty()) return false;
    out = std::move(out_.front());
    out_.pop_front();
    return true;
}

PipelineCounters SpeechPipeline::Counters() const {
    std::lock_guard<std::mutex> lock(cntM_);
    return cnt_;
}

void SpeechPipeline::Push(PipelineItem&& item) {
    std::lock_guard<std::mutex> lock(outM_);
    out_.push_back(std::move(item));
}

void SpeechPipeline::PushText(ItemKind kind, const std::string& text) {
    PipelineItem it;
    it.kind = kind;
    it.text = text;
    Push(std::move(it));
}

bool SpeechPipeline::StopRequested() const {
    std::lock_guard<std::mutex> lock(m_);
    return stop_;
}

// 스레드 경계: 한 반복 안에서 난 예외는 오류 항목으로 바꾸고 그 작업(구간·문장)만 버린 뒤 계속한다
void SpeechPipeline::ThreadMain() {
    try {
        filter_ = std::make_unique<HalluFilter>();
        filter_->SetEnabled(false);
        filter_->Load(ExeDir() + L"\\" + kFilterFile);   // 경로만 기억(켤 때 한 번 읽음)
    } catch (const std::exception& e) {
        PushText(ItemKind::Error, "환각 필터 준비 실패: " + ExceptionText(e.what()));
    }
    for (;;) {
        std::string fault;
        try {
            if (StopRequested()) break;
            RunOnce();
        } catch (const std::exception& e) {
            fault = ExceptionText(e.what());
        } catch (...) {
            fault = "알 수 없는 예외";
        }
        if (fault.empty()) continue;
        try {
            PushText(ItemKind::Error, "작업 스레드 예외(그 작업만 버리고 계속): " + fault);
        } catch (...) {
        }
        std::unique_lock<std::mutex> lock(m_);   // 같은 예외가 되풀이돼도 헛돌지 않게 한 번 쉰다
        cv_.wait_for(lock, std::chrono::milliseconds(kIdleWaitMs), HasCommand{this});
    }
    try {
        StopStream();
        UnloadEngine();
        rt_.reset();
        filter_.reset();
        if (genAiUsed_) OgaShutdown();   // GenAI 객체를 모두 해제한 뒤
    } catch (...) {
    }
}

void SpeechPipeline::RunOnce() {
    PipelineSettings want;
    bool paused = false;
    bool retry = false;
    bool hasJob = false;
    FileJob job;
    {
        std::lock_guard<std::mutex> lock(m_);
        if (stop_) return;
        want = want_;
        paused = paused_;
        retry = dirty_;   // 설정 변경·일시정지 해제 등 명령이 있었으면 실패한 스트림도 다시 시도
        dirty_ = false;
        if (!jobs_.empty()) {
            job = std::move(jobs_.front());
            jobs_.pop_front();
            hasJob = true;
        }
    }
    SyncFilter(want.halluFilter, retry);
    SyncEngine(want.engine, retry);
    if (StopRequested()) return;

    if (hasJob) {
        StopStream();          // 파일 번역 중 음성인식 일시정지(다음 반복에서 다시 시작)
        try {
            RunFileJob(job);
        } catch (...) {
            PipelineItem done;   // 번역창이 진행 중으로 남지 않게 끝 항목은 보낸다
            done.kind = ItemKind::FileDone;
            done.job = job.id;
            done.percent = 100;
            Push(std::move(done));
            throw;
        }
        return;
    }
    SyncStream(loaded_ && !paused, retry, want);

    if (streaming_) {
        asr::AsrSegment seg;
        if (asr_->WaitSegment(seg, kSegmentPollMs)) HandleSegment(seg, want.tgtLang);
    } else {
        std::unique_lock<std::mutex> lock(m_);
        cv_.wait_for(lock, std::chrono::milliseconds(kIdleWaitMs), HasCommand{this});
    }
}

// 환각 필터: 켤 때 한 번 읽고, 실패하면 오류를 한 번만 알린다. 다시 읽기는 설정 변경(retry) 때만.
void SpeechPipeline::SyncFilter(bool enabled, bool retry) {
    if (!filter_) return;
    filter_->SetEnabled(enabled);
    if (!enabled || filter_->IsLoaded()) return;
    if (retry && filterErrShown_) {
        filter_->Load(ExeDir() + L"\\" + kFilterFile);
        filterErrShown_ = false;
        if (filter_->IsLoaded()) return;
    }
    if (filterErrShown_) return;
    filterErrShown_ = true;
    PushText(ItemKind::Error, "환각 필터 로드 실패(필터 없이 계속): " + textconv::WideToUtf8(filter_->GetError()));
}

void SpeechPipeline::SyncEngine(const EngineConfig& want, bool retry) {
    if (loaded_ && SameEngine(want, loadedCfg_)) return;
    if (!loaded_ && loadFailed_ && SameEngine(want, failedCfg_) && !retry) return;   // 같은 설정 실패는 명령이 있을 때만 다시
    const bool reload = loaded_;
    PushText(ItemKind::Status, std::string(reload ? "엔진 다시 불러오는 중… (" : "엔진 불러오는 중… (") +
                                   DeviceName(want.device) + ", 음성인식 int4, 번역 int4)");
    const auto t0 = std::chrono::steady_clock::now();
    std::string err;
    bool ok = false;
    try {
        ok = LoadEngine(want, err);
    } catch (const std::exception& e) {
        err = "예외: " + ExceptionText(e.what());
    }
    if (ok) {
        loaded_ = true;
        loadFailed_ = false;
        loadedCfg_ = want;
        {
            std::lock_guard<std::mutex> lock(cntM_);
            ++cnt_.loads;
        }
        PushText(ItemKind::Status, "준비 완료 (" + Fmt1(MsSince(t0) / 1000.0) + "초)");
    } else {
        UnloadEngine();
        loadFailed_ = true;
        failedCfg_ = want;
        if (!StopRequested()) {
            const std::string missing = want.device == Device::Cuda ? FindMissingCudaDll() : std::string();
            if (!missing.empty())
                PushText(ItemKind::Error, "CUDA 13·cuDNN 9가 없습니다. 설치하거나 설정에서 CPU를 고르세요. (없는 파일: " +
                                              missing + ")");
            else
                PushText(ItemKind::Error, "엔진 로드 실패: " + err);
        }
    }
}

bool SpeechPipeline::LoadEngine(const EngineConfig& cfg, std::string& err) {
    UnloadEngine();
    if (!rt_) rt_ = std::make_unique<asr::OrtRuntime>();   // GenAI 보다 먼저(CUDA_MODULE_LOADING=LAZY, TASK_06)

    const std::wstring root = ModelsRoot();
    const ModelSet ms = RequiredModels(cfg);
    for (const ModelEntry* e : ModelList(ms)) {
        if (!IsModelInstalled(root, *e)) {
            err = std::string("모델이 없음: models\\") + e->folder;
            return false;
        }
    }
    asr_ = std::make_unique<asr::CohereAsr>(*rt_);
    asr_->SetCancelFlag(&cancel_);
    const std::wstring asrTok = ModelDir(root, *ms.asrTokenizer) + L"\\" + kTokenizerFile;
    if (!asr_->Load(ModelDir(root, *ms.asr), asrTok, ToOrt(cfg.device), err)) {
        err = "음성인식(" + textconv::WideToUtf8(ModelDir(root, *ms.asr)) + "): " + err;
        return false;
    }
    if (StopRequested()) { err = kStopped; return false; }   // 종료 요청: 단계 사이에서 멈춘다
    std::vector<std::pair<int, double>> warm;
    if (!asr_->Warmup(warm, err)) {
        err = "음성인식 예열: " + err;
        return false;
    }
    if (StopRequested()) { err = kStopped; return false; }
    mt_ = std::make_unique<mt::HyMtTranslator>();
    mt_->SetCancelFlag(&cancel_);
    genAiUsed_ = true;
    const std::wstring mtDir = ModelDir(root, *ms.mt);
    if (!mt_->Load(mtDir, mtDir + L"\\" + kTokenizerFile, ToMt(cfg.device), err)) {
        err = "번역(" + textconv::WideToUtf8(mtDir) + "): " + err;
        return false;
    }
    return true;
}

void SpeechPipeline::UnloadEngine() {
    StopStream();
    asr_.reset();
    mt_.reset();
    loaded_ = false;
}

void SpeechPipeline::StopStream() {
    if (streaming_ && asr_) asr_->StopStream();
    streaming_ = false;
}

void SpeechPipeline::SyncStream(bool wantStream, bool retry, const PipelineSettings& want) {
    if (streaming_ && (!wantStream || want.input != streamInput_ || want.srcLang != streamSrc_)) StopStream();
    if (!wantStream || streaming_ || !asr_) return;
    if (streamFailed_ && !retry) return;
    asr::AsrStreamOptions opt;
    opt.input = ToAsr(want.input);
    opt.sourceLang = want.srcLang;
    std::string err;
    if (!asr_->StartStream(opt, err)) {
        PushText(ItemKind::Error, "음성 입력 시작 실패: " + err);
        streamFailed_ = true;   // 같은 설정으로 반복 시도하지 않음(설정 변경·재개 때 다시 시도)
        return;
    }
    streamFailed_ = false;
    streaming_ = true;
    streamInput_ = want.input;
    streamSrc_ = want.srcLang;
}

void SpeechPipeline::HandleSegment(asr::AsrSegment& seg, const std::string& tgtLang) {
    {
        std::lock_guard<std::mutex> lock(cntM_);
        ++cnt_.segments;
    }
    faultinject::Point("pipe_segment");
    if (!seg.error.empty()) {
        if (StopRequested()) return;   // 종료로 취소된 구간
        PushText(ItemKind::Error, "음성인식 실패: " + seg.error);
        return;
    }
    std::string text = TrimCopy(seg.text);
    if (filter_->IsEnabled()) HalluFilter::CollapseRepeatedWords(text);   // 5번 이상 반복 단어는 첫 번째만
    if (HalluFilter::CodepointCount(text) < kMinTextCodepoints) {
        std::lock_guard<std::mutex> lock(cntM_);
        ++cnt_.tooShort;
        return;
    }
    if (filter_->IsHallucination(text, seg.lang)) {
        std::lock_guard<std::mutex> lock(cntM_);
        ++cnt_.filtered;
        return;
    }
    PipelineItem it;
    it.kind = ItemKind::Speech;
    it.lang = seg.lang;
    if (!tgtLang.empty() && !IsSameLangAsTarget(seg, tgtLang, streamSrc_.empty()) && mt_) {
        const char* name = mt::LangNameFromCode(tgtLang);
        if (name == nullptr) {
            PushText(ItemKind::Error, "번역 목표 언어를 모름: " + tgtLang);
        } else {
            mt::MtResult r;
            std::string err;
            if (mt_->Translate(text, name, r, err)) {
                it.trans = r.text;
                std::lock_guard<std::mutex> lock(cntM_);
                ++cnt_.translated;
            } else if (!StopRequested()) {
                PushText(ItemKind::Error, "번역 실패: " + err);
            }
        }
    }
    it.src = std::move(text);
    Push(std::move(it));
}

void SpeechPipeline::RunFileJob(const FileJob& job) {
    PipelineItem done;
    done.kind = ItemKind::FileDone;
    done.job = job.id;
    done.percent = 100;
    const char* name = mt::LangNameFromCode(job.tgtLang);
    if (!mt_ || name == nullptr) {
        PushText(ItemKind::Error, !mt_ ? "번역 엔진이 준비되지 않음" : "번역 목표 언어를 모름: " + job.tgtLang);
        Push(std::move(done));
        return;
    }
    // 줄마다 조각으로 나눈다(번역기와 같은 규칙, 조각당 원문 토큰 상한 — TASK_11)
    std::vector<std::string> lines;
    SplitLines(job.text, lines);
    std::vector<std::vector<std::string>> pieces(lines.size());
    size_t total = 0;
    std::string err;
    for (size_t i = 0; i < lines.size(); ++i) {
        const std::string t = TrimCopy(lines[i]);
        if (t.empty()) continue;
        std::vector<int> toks;
        if (!mt_->SplitSource(t, pieces[i], toks, err)) {
            PushText(ItemKind::Error, "파일 번역 분할 실패: " + err);
            Push(std::move(done));
            return;
        }
        total += pieces[i].size();
    }
    const bool noSpace = IsNoSpaceLang(job.tgtLang);
    size_t finished = 0;
    int lastPercent = -1;
    std::string outText;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (StopRequested()) return;
        std::string line;
        for (const std::string& piece : pieces[i]) {
            if (StopRequested()) return;
            mt::MtResult r;
            if (!mt_->Translate(piece, name, r, err)) {
                PushText(ItemKind::Error, "파일 번역 실패: " + err);
            } else if (!r.text.empty()) {
                if (!line.empty() && !noSpace) line += kJoinSpace;
                line += r.text;
            }
            ++finished;
            const int pct = kFilePercentStart + static_cast<int>(finished * kFilePercentSpan / (total ? total : 1));
            if (pct != lastPercent && pct < 100) {
                PipelineItem p;
                p.kind = ItemKind::FileProgress;
                p.job = job.id;
                p.percent = pct;
                Push(std::move(p));
                lastPercent = pct;
            }
        }
        if (i > 0) outText += kLineBreak;
        outText += line;
    }
    done.text = std::move(outText);
    Push(std::move(done));
}

}  // namespace pipeline
