// CohereAsr.h — Cohere Transcribe 2.0 ONNX 음성인식(파형 → 로그 멜 → 인코더 → 고정 길이 KV 디코더 → 토큰 ID)
// 기준 구현: test\asr_eval.py OnnxAsr.run_static (KV 버퍼 두 벌 교대, position 입력, cross_bias, 프롬프트 한 토큰씩, 그리디)
// - CUDA: 인코더 입력을 길이 구간(1000·2000·3500프레임)으로 0 패딩, KV·교차 K/V는 IoBinding으로 GPU에 유지
// - CPU : 패딩 없음
// 스트림(TASK_08): NemoVAD 소유·시작/정지, 작업 스레드가 VAD 구간을 인식해 결과 큐로 낸다. 토큰 → NemoTokenizer 디코드.
//   스트림·디코드 함수의 정의는 CohereAsrStream.cpp(nemo_vad·NemoTokenizer 필요). 이 함수들을 쓰지 않는
//   프로젝트는 CohereAsr.cpp·LogMel.cpp·OrtRuntime.cpp 만으로 빌드된다.
#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "LogMel.h"
#include "OrtRuntime.h"

namespace asr {

// 정밀도는 int4만(TASK_25, fp16 제거): 인코더·디코더 4비트, 디코더 KV 입출력 fp32

struct AsrLoadInfo {
    double encoderSessionMs = 0.0;
    double decoderSessionMs = 0.0;
    double initMs = 0.0;              // KV 버퍼 준비(CUDA는 초기 KV 생성 실행 1회 포함)
    // 단계별 프로세스 메모리(TASK_05): 세션 생성 전 / 인코더 세션 후 / 디코더 세션 후 / 초기화 후
    ProcessMemoryMb memBefore, memAfterEncoder, memAfterDecoder, memAfterInit;
};

// 로드 단계 알림(진단·측정용). stage: "before_session" / "after_encoder" / "after_decoder" / "after_init"
using AsrLoadProbe = void (*)(const char* stage, void* ctx);

struct AsrStepTop2 {                  // 생성 단계마다 로짓 상위 2개(불일치 진단용)
    int32_t id1 = -1, id2 = -1;
    float v1 = 0.0f, v2 = 0.0f;
};

struct AsrResult {
    std::vector<int32_t> tokens;      // 생성 토큰(프롬프트·종료 토큰 제외)
    std::vector<AsrStepTop2> top2;    // 생성 판단 단계별(종료 판단 포함)
    int frames = 0;                   // 멜 프레임 수(패딩 전)
    int bucket = 0;                   // 인코더에 넣은 프레임 수
    int steps = 0;                    // 디코더 실행 횟수(프롬프트 포함)
    double melMs = 0.0, encoderMs = 0.0, decoderMs = 0.0;
    // 언어 감지: 프롬프트 <|verbatim|> 다음 위치 로짓에서 14개 언어 토큰 중 최대(모델은 언어를 출력하지 않음 — README).
    // 측정(TASK_08 probe_lang.py, 28클립): 전체 길이 28/28, 앞 4초 26/28, 앞 2초 17/28 → 4초 미만은 직전 언어 사용(§2.1)
    std::string detectedLang;
    float langMargin = 0.0f;          // 1위 − 2위 로짓
    int64_t nonFiniteLogits = 0;      // 진단(SetCheckLogits): 모든 단계 logits 중 inf/NaN 개수
    std::string text;                 // 디코드 문장(TranscribeText·스트림에서만 채움, 특수 토큰 제외)
};

// ---- 스트림(VAD) ----
enum class AsrInput { Speaker, Microphone, External };
const char* AsrInputName(AsrInput in);

struct AsrStreamOptions {
    AsrInput input = AsrInput::Speaker;
    double dither = 1.0e-5;           // D16. 0이면 끔(비교 시험)
    std::string sourceLang;           // 빈 문자열: 자동(§2.1 규칙), 그 외: 고정 언어 코드("ko" …)
};

struct AsrSegment {                   // 결과 큐 항목
    uint64_t index = 0;               // 인식한 구간 순번(0부터, 버린 구간 제외)
    std::string text;                 // 원문(특수 토큰 제외)
    std::string lang;                 // 언어 코드(고정·직전·감지 중 사용한 값)
    std::string promptLang;           // 프롬프트에 넣은 언어(빈 문자열 = unklang)
    double startMs = 0.0, endMs = 0.0;   // 스트림 시작 이후 VAD 처리 샘플 기준 구간 위치
    double audioMs = 0.0;             // 구간 오디오 길이
    double procMs = 0.0;              // 인식 처리 시간(변환·멜·인코더·디코더·디코드)
    AsrResult asr;                    // 토큰·단계별 시간
    std::string error;                // 인식 실패 시 내용(성공이면 빈 문자열)
};

struct AsrStreamStats {
    int64_t segments = 0;             // VAD가 낸 구간
    int64_t droppedShort = 0;         // 300 ms 미만이라 버린 구간
    int64_t recognized = 0;           // 인식한 구간
    int64_t errors = 0;               // 인식 실패
    int64_t discardedOnStop = 0;      // 정지 시 처리하지 못하고 버린 구간
};

// 시험용: 구간 위치(샘플) → 프롬프트 언어. nullptr 반환이면 기본 규칙
using AsrLangHook = const char* (*)(int64_t startSample, int64_t endSample, void* ctx);

struct AsrStreamState;                // CohereAsrStream.cpp

class CohereAsr {
public:
    static constexpr int kMaxNewTokens = 256;   // asr_eval.py run_static 기본값

    explicit CohereAsr(OrtRuntime& rt);
    ~CohereAsr();
    CohereAsr(const CohereAsr&) = delete;
    CohereAsr& operator=(const CohereAsr&) = delete;

    // modelDir: ONNX 폴더, tokenizerJson: tokenizer.json 경로(특수 토큰 ID 조회)
    bool Load(const std::wstring& modelDir, const std::wstring& tokenizerJson, OrtDevice dev,
              std::string& err);
    const AsrLoadInfo& LoadInfo() const { return loadInfo_; }
    // Load 안의 단계마다 fn(stage, ctx) 호출(nullptr 이면 끔)
    void SetLoadProbe(AsrLoadProbe fn, void* ctx) { probe_ = fn; probeCtx_ = ctx; }

    // 인코더 길이 구간마다 1회 실행(0 입력, 최대 4토큰). msOut: 구간별 ms
    bool Warmup(std::vector<std::pair<int, double>>& msOut, std::string& err);

    // pcm: 16 kHz float PCM. lang: "en"·"ko" … (빈 문자열이면 unklang)
    bool Transcribe(const float* pcm, size_t n, const std::string& lang, AsrResult& out, std::string& err);
    // 진단용: 멜([T][128])을 직접 넣는다
    bool TranscribeMel(const float* mel, int frames, const std::string& lang, AsrResult& out, std::string& err,
                       int maxNew = kMaxNewTokens);

    // ---- 스트림·디코드(CohereAsrStream.cpp) ----
    // 스트림 실행 중에는 Transcribe·TranscribeMel 을 다른 스레드에서 부르지 않는다(세션·버퍼 공유).
    bool StartStream(const AsrStreamOptions& opt, std::string& err);
    void StopStream();                // 작업 스레드는 처리 중인 구간만 끝내고 종료, 남은 구간은 버림(수는 통계)
    bool IsStreaming() const;
    // 외부 입력(AsrInput::External): 인터리브 PCM, frames = 채널당 샘플 수. timeoutMs -1 = 링버퍼 여유까지 대기
    bool FeedPcm(const int16_t* data, size_t frames, int sampleRate, int channels, int timeoutMs = -1);
    bool FeedPcm(const float* data, size_t frames, int sampleRate, int channels, int timeoutMs = -1);
    size_t PendingInputSamples() const;   // VAD가 아직 읽지 않은 입력 샘플
    int64_t ProcessedInputSamples() const;
    bool StreamIdle() const;              // 대기 구간 없음 + 인식 중 아님
    bool PopSegment(AsrSegment& out);     // 결과 큐에서 하나(없으면 false)
    bool WaitSegment(AsrSegment& out, int timeoutMs);
    AsrStreamStats StreamStats() const;
    void SetLangHook(AsrLangHook fn, void* ctx);   // 시험용(StartStream 전에)

    // 토큰 → 문장(NemoTokenizer, 특수 토큰 제외). Load 의 tokenizer.json 을 처음 쓸 때 읽는다.
    bool DecodeText(const std::vector<int32_t>& tokens, std::string& text, std::string& err);
    // Transcribe + DecodeText(out.text)
    bool TranscribeText(const float* pcm, size_t n, const std::string& lang, AsrResult& out, std::string& err);

    // 취소 플래그(nullptr 이면 끔): true 가 되면 인식(인코더 전·디코드 토큰마다)을 멈추고 "취소됨" 오류로 끝낸다.
    // 플래그는 호출자가 소유하고 이 객체보다 오래 살아야 한다. StartStream 전에 설정.
    void SetCancelFlag(const std::atomic<bool>* flag) { cancel_ = flag; }
    // 진단(TASK_20): 켜면 디코더 단계마다 logits 의 inf/NaN 을 세어 AsrResult::nonFiniteLogits 에 넣는다(기본 끔)
    void SetCheckLogits(bool on) { checkLogits_ = on; }

    LogMel& Mel() { return mel_; }
    const std::vector<float>& LastMel() const { return melBuf_; }
    OrtDevice Device() const { return dev_; }

private:
    bool LoadTokens(const std::wstring& tokenizerJson, std::string& err);
    void Probe(const char* stage) const { if (probe_) probe_(stage, probeCtx_); }
    void PrepareDecoder();
    void InitZeroKvOnDevice();
    int PickBucket(int frames) const;
    void RunEncoder(const float* mel, int frames, int bucket);
    void BindCrossInputs(int frames);
    void Decode(const std::vector<int64_t>& prompt, int maxNew, AsrResult& out);
    void DetectLang(AsrResult& out) const;
    bool Cancelled() const { return cancel_ != nullptr && cancel_->load(); }
    bool BuildPrompt(const std::string& lang, std::vector<int64_t>& out, std::string& err) const;
    AsrStreamState* Stream();         // 없으면 만든다(CohereAsrStream.cpp)

    OrtRuntime& rt_;
    OrtDevice dev_ = OrtDevice::Cpu;
    LogMel mel_;
    AsrLoadInfo loadInfo_;
    AsrLoadProbe probe_ = nullptr;
    void* probeCtx_ = nullptr;

    // 특수 토큰
    std::unordered_map<std::string, int64_t> special_;
    std::vector<int64_t> promptHead_;   // ▁ <|startofcontext|> <|startoftranscript|> <|pnc|> <|verbatim|>
    int64_t eos_ = -1;
    std::vector<std::pair<std::string, int64_t>> langTokens_;   // 14개 언어 코드 → 토큰 ID(감지용)
    std::wstring tokenizerPath_;
    const std::atomic<bool>* cancel_ = nullptr;
    bool checkLogits_ = false;

    // 스트림 상태(CohereAsrStream.cpp 가 만들고 해제 함수를 넣는다 — CohereAsr.cpp 는 그 파일에 의존하지 않음)
    AsrStreamState* stream_ = nullptr;
    void (*streamFree_)(AsrStreamState*) = nullptr;

    // 세션(값보다 먼저 선언 — 해제는 역순)
    std::unique_ptr<Ort::Session> enc_, dec_;
    std::unique_ptr<Ort::Allocator> devAlloc_;
    Ort::MemoryInfo cpuMem_{nullptr};
    Ort::MemoryInfo devMem_{nullptr};

    std::vector<std::string> encOutNames_;
    std::vector<std::string> crossNames_, pastNames_, presentNames_;
    std::array<int64_t, 4> kvShape_{};    // (1, kvHeads, MAX, headDim)
    int64_t crossHeads_ = 0, headDim_ = 0, vocab_ = 0;

    // KV 세트 0: 초기값(첫 단계 입력 전용, 쓰지 않음), 1·2: 교대 버퍼
    std::vector<float> kvHost_[3];
    std::vector<Ort::Value> kv_[3];
    std::unique_ptr<Ort::IoBinding> decBind_[3];   // 0: Z→1, 1: 1→2, 2: 2→1
    std::vector<float> logits_;
    Ort::Value logitsVal_{nullptr};
    int64_t idVal_ = 0, posVal_ = 0;
    Ort::Value idTensor_{nullptr}, posTensor_{nullptr};
    std::vector<float> crossBias_;

    std::unique_ptr<Ort::IoBinding> encBind_;
    std::vector<Ort::Value> encOut_;
    int64_t inLen_ = 0;

    std::vector<float> melBuf_, melPad_;
    Ort::RunOptions runOpts_{nullptr};
};

}  // namespace asr
