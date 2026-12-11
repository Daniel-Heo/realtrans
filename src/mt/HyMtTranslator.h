// HyMtTranslator.h — Hy-MT3-1.8B 번역기(ONNX Runtime GenAI C API, DESIGN_ONNX §2.2·D3·D10)
// 토큰화는 NemoTokenizer(tokenizer.json), 생성은 GenAI(토큰 ID 직접 입력, GenAI 토크나이저 안 씀).
// 지시문 + chat_template.jinja(시스템 메시지 없음, add_generation_prompt)를 C++로 조립한다.
// 실행 장치 CUDA / CPU(D2). 정밀도는 int4만 쓴다(D10, 2026-12-09 fp16 제외) — 모델 폴더(hymt3_int4)로 지정.
#pragma once
#include <atomic>
#include <memory>
#include <string>
#include <vector>

struct OgaModel;
class NemoTokenizer;

namespace mt {

enum class MtDevice { Cuda, Cpu };

const char* MtDeviceName(MtDevice d);

// Cohere 14개 언어 코드(ar de el en es fr it ja ko nl pl pt vi zh) → Hy-MT3 지시문용 영어 전체 이름. 없으면 nullptr.
const char* LangNameFromCode(const std::string& code);

// 생성 설정(측정 test\mt_eval_ort.py 와 같은 값)
struct MtTuning {
    double repetitionPenalty = 1.05;
    // 출력 토큰 상한 = max(maxNewTokens, 원문(조각) 토큰 × newTokensPerSrcToken). max_length = 프롬프트 길이 + 상한
    int maxNewTokens = 256;
    double newTokensPerSrcToken = 2.0;  // TASK_11 후속 1
    // 원문 토큰 상한(TASK_11, DESIGN_ONNX D10·§11). 원문만 센다 — 지시문·채팅 템플릿 토큰(kPromptTemplateTokens)은 제외.
    // 넘으면 문장 끝 → 공백 → 문자 순으로 나눠 조각마다 번역해 잇는다. 0 이하면 분할 안 함.
    int maxSrcTokens = 150;  // TASK_11 후속 1: 1000 → 150(조각 출력이 상한에 걸리지 않게)
};

// 지시문 + 채팅 템플릿이 원문 외에 더하는 토큰 수(대상 언어 이름에 따라 ±2, Korean 기준 실측) — 참고값
constexpr int kPromptTemplateTokens = 24;

struct MtResult {
    std::string text;           // 번역문(특수 토큰 제외 디코드 후 앞뒤 공백 제거)
    std::vector<int> promptIds; // 조립된 프롬프트 토큰
    std::vector<int> outIds;    // 생성 토큰(종료 토큰 포함, Python 측정과 같은 방식)
    double ms = 0.0;            // prefill 포함 전체 생성 시간
    double firstMs = 0.0;       // 첫 토큰까지(prefill)
    // 분할 번역(원문 토큰 > maxSrcTokens)일 때: promptIds·outIds는 조각 순서대로 이어 붙인 것, ms는 합, firstMs는 첫 조각 값
    int chunks = 1;                  // 조각 수(분할 안 했으면 1)
    std::vector<int> chunkSrcTokens; // 조각별 원문 토큰 수(분할했을 때만)
    int capHits = 0;                 // 출력 상한(max_length)으로 끝난 조각 수(EOS가 아니라) — 0이어야 정상
};

class HyMtTranslator {
public:
    HyMtTranslator();
    ~HyMtTranslator();
    HyMtTranslator(const HyMtTranslator&) = delete;
    HyMtTranslator& operator=(const HyMtTranslator&) = delete;

    // modelDir: genai_config.json·model.onnx 폴더, tokenizerJson: Hy-MT3 tokenizer.json. 실패 시 false + err(UTF-8).
    // CUDA 실패 시 CPU로 자동 전환하지 않는다.
    bool Load(const std::wstring& modelDir, const std::wstring& tokenizerJson, MtDevice device, std::string& err);
    void Unload();
    bool IsLoaded() const { return model_ != nullptr; }
    double LoadMs() const { return loadMs_; }

    // 지시문 + 채팅 템플릿 → 토큰 ID(HF apply_chat_template(add_generation_prompt=True)와 같아야 함). 토크나이저만 필요.
    bool BuildPromptIds(const std::string& srcUtf8, const std::string& targetLangName, std::vector<int>& ids,
                        std::string& err) const;

    // 원문(UTF-8) → 번역문. targetLangName은 영어 전체 이름(Korean, English, Simplified Chinese …).
    bool Translate(const std::string& srcUtf8, const std::string& targetLangName, MtResult& out, std::string& err);

    // 원문을 maxSrcTokens 이하 조각으로 나눈다(Translate 와 같은 규칙). 상한 이하면 조각 1개(원문 그대로).
    // chunkTokens: 조각별 토큰 수(조각을 따로 토큰화한 실측값). 토크나이저만 필요.
    bool SplitSource(const std::string& srcUtf8, std::vector<std::string>& chunks, std::vector<int>& chunkTokens,
                     std::string& err) const;

    // 토크나이저만 로드(프롬프트 토큰 검증용)
    bool LoadTokenizer(const std::wstring& tokenizerJson, std::string& err);

    MtTuning& Tuning() { return tuning_; }

    // 시험용 단계 알림(VRAM 단계 측정): Translate 안의 생성기 생성·prefill·첫 토큰 직후 호출. nullptr이면 끔.
    using StageHook = void (*)(const char* stage, void* ctx);
    void SetStageHook(StageHook fn, void* ctx) { stageHook_ = fn; stageCtx_ = ctx; }
    // 취소 플래그(nullptr 이면 끔): true 가 되면 토큰 생성마다 확인해 "취소됨" 오류로 끝낸다(호출자 소유)
    void SetCancelFlag(const std::atomic<bool>* flag) { cancel_ = flag; }

private:
    bool TranslateOne(const std::string& srcUtf8, const std::string& targetLangName, int maxNewTokens, MtResult& out,
                      std::string& err);
    int ChunkMaxNewTokens(size_t srcTokens) const;
    bool CountTokens(const std::string& textUtf8, size_t& n, std::string& err) const;

    std::unique_ptr<NemoTokenizer> tok_;
    OgaModel* model_ = nullptr;
    MtTuning tuning_;
    double loadMs_ = 0.0;
    StageHook stageHook_ = nullptr;
    const std::atomic<bool>* cancel_ = nullptr;
    void* stageCtx_ = nullptr;
};

}  // namespace mt
