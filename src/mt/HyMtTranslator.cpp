// HyMtTranslator.cpp
#include "HyMtTranslator.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstring>

#include <ort_genai_c.h>

#include "../pipeline/FaultInject.h"
#include "../pipeline/TextConv.h"

// 외부 사본 헤더(수정 금지)의 형 변환 경고만 끈다
#pragma warning(push)
#pragma warning(disable : 4244 4267)
#include "../tokenizer/nemo_tokenizer.h"
#pragma warning(pop)

namespace mt {
namespace {

// 모델 카드 기본 번역 지시문(영어판) — test\mt_eval_ort.py build_ids 와 같은 문장
constexpr const char kPromptHead[] = "Translate the following text into ";
constexpr const char kPromptMid[] =
    ". Note that you should only output the translated result without any additional explanation:\n\n";
// chat_template.jinja: 시스템 메시지 없음 → BOS, 사용자 턴, add_generation_prompt → 어시스턴트 시작
constexpr const char kTplBegin[] = "<｜hy_begin▁of▁sentence｜><｜hy_User｜>";
constexpr const char kTplEnd[] = "<｜hy_Assistant｜>";
constexpr const char kProviderCuda[] = "cuda";

struct LangEntry {
    const char* code;
    const char* name;
};
// Cohere Transcribe 14개 언어(DESIGN_ONNX §2.4)
constexpr LangEntry kLangs[] = {
    {"ar", "Arabic"},  {"de", "German"},   {"el", "Greek"},  {"en", "English"},    {"es", "Spanish"},
    {"fr", "French"},  {"it", "Italian"},  {"ja", "Japanese"}, {"ko", "Korean"},   {"nl", "Dutch"},
    {"pl", "Polish"},  {"pt", "Portuguese"}, {"vi", "Vietnamese"}, {"zh", "Simplified Chinese"},
};

using Clock = std::chrono::steady_clock;

double MsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

// OgaResult 처리: 실패면 메시지를 err에 넣고 false. result는 항상 해제.
bool OgaOk(OgaResult* r, const char* what, std::string& err) {
    if (!r) return true;
    err = std::string(what) + ": " + (OgaResultGetError(r) ? OgaResultGetError(r) : "(메시지 없음)");
    OgaDestroyResult(r);
    return false;
}

struct ConfigDeleter {
    void operator()(OgaConfig* p) const { OgaDestroyConfig(p); }
};
struct ParamsDeleter {
    void operator()(OgaGeneratorParams* p) const { OgaDestroyGeneratorParams(p); }
};
struct GeneratorDeleter {
    void operator()(OgaGenerator* p) const { OgaDestroyGenerator(p); }
};
using ConfigPtr = std::unique_ptr<OgaConfig, ConfigDeleter>;
using ParamsPtr = std::unique_ptr<OgaGeneratorParams, ParamsDeleter>;
using GeneratorPtr = std::unique_ptr<OgaGenerator, GeneratorDeleter>;

// Python str.strip()과 같은 범위의 공백(번역문에 나올 수 있는 것: ASCII 공백류, NBSP, 전각 공백)
size_t WsLenAt(const std::string& s, size_t i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == ' ' || (c >= 0x09 && c <= 0x0D) || (c >= 0x1C && c <= 0x1F)) return 1;
    if (c == 0xC2 && i + 1 < s.size() && (static_cast<unsigned char>(s[i + 1]) == 0xA0 || static_cast<unsigned char>(s[i + 1]) == 0x85)) return 2;
    if (c == 0xE3 && i + 2 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0x80 && static_cast<unsigned char>(s[i + 2]) == 0x80) return 3;
    return 0;
}

std::string StripWs(const std::string& s) {
    size_t b = 0;
    for (size_t k; b < s.size() && (k = WsLenAt(s, b)) > 0;) b += k;
    size_t e = s.size();
    while (e > b) {
        size_t k = 0;
        for (size_t w = 1; w <= 3 && w <= e - b; ++w) {
            if (WsLenAt(s, e - w) == w) { k = w; break; }
        }
        if (k == 0) break;
        e -= k;
    }
    return s.substr(b, e - b);
}

// ---- 긴 입력 분할(TASK_11) ----
// 분할 단계: 문장 끝(. ! ? 뒤 공백·끝, 。！？, 줄바꿈) → 공백 → 문자(코드 포인트 균등)
enum class SplitLevel { Sentence = 0, Space = 1, CodePoint = 2 };
constexpr int kMinSplitTokens = 8;  // 상한이 이보다 작으면 이 값(한 코드 포인트는 최대 4토큰)
constexpr char kJoinSpace[] = " ";
// 이음 없이 붙이는 대상 언어(이름에 포함되면): zh·ja
constexpr const char* kNoSpaceLangs[] = {"Chinese", "Japanese"};

bool IsAsciiTerminator(unsigned char c) { return c == '.' || c == '!' || c == '?'; }

// i 위치의 전각 종결 부호(。 E3 80 82, ！ EF BC 81, ？ EF BC 9F) 길이, 아니면 0
size_t CjkTerminatorLenAt(const std::string& s, size_t i) {
    if (i + 3 > s.size()) return 0;
    const unsigned char a = static_cast<unsigned char>(s[i]), b = static_cast<unsigned char>(s[i + 1]),
                        c = static_cast<unsigned char>(s[i + 2]);
    if (a == 0xE3 && b == 0x80 && c == 0x82) return 3;
    if (a == 0xEF && b == 0xBC && (c == 0x81 || c == 0x9F)) return 3;
    return 0;
}

size_t SkipWs(const std::string& s, size_t i) {
    for (size_t k; i < s.size() && (k = WsLenAt(s, i)) > 0;) i += k;
    return i;
}

// 문장 단위: 종결 부호(+뒤 공백) 또는 줄바꿈(+뒤 공백)까지를 한 단위로(공백은 앞 단위 끝에 붙인다)
void SplitSentences(const std::string& s, std::vector<std::string>& units) {
    size_t start = 0, i = 0;
    const size_t n = s.size();
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        size_t cut = 0;
        if (c == '\n') {
            cut = SkipWs(s, i + 1);
        } else if (IsAsciiTerminator(c)) {
            size_t j = i + 1;
            while (j < n && IsAsciiTerminator(static_cast<unsigned char>(s[j]))) ++j;
            if (j == n || WsLenAt(s, j) > 0) cut = SkipWs(s, j);
            else i = j - 1;  // 3.14, e.g.x 등 — 문장 끝 아님
        } else if (const size_t k = CjkTerminatorLenAt(s, i)) {
            cut = SkipWs(s, i + k);
        }
        if (cut > 0) {
            units.push_back(s.substr(start, cut - start));
            start = i = cut;
        } else {
            ++i;
        }
    }
    if (start < n) units.push_back(s.substr(start));
}

// 공백 단위: 단어 + 뒤 공백
void SplitSpaces(const std::string& s, std::vector<std::string>& units) {
    size_t start = 0, i = 0;
    const size_t n = s.size();
    while (i < n) {
        const size_t k = WsLenAt(s, i);
        if (k == 0) { ++i; continue; }
        const size_t cut = SkipWs(s, i);
        units.push_back(s.substr(start, cut - start));
        start = i = cut;
    }
    if (start < n) units.push_back(s.substr(start));
}

// UTF-8 코드 포인트 시작 위치들(끝 포함)
void CodePointBounds(const std::string& s, std::vector<size_t>& bounds) {
    bounds.clear();
    for (size_t i = 0; i < s.size(); ++i) {
        if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) bounds.push_back(i);
    }
    bounds.push_back(s.size());
}

// 상한 이하 조각 묶기. 토크나이저 예외는 호출자가 잡는다.
class ChunkSplitter {
public:
    ChunkSplitter(const NemoTokenizer& tok, size_t limit, std::vector<std::string>& chunks)
        : tok_(tok), limit_(limit), chunks_(chunks) {}

    void Run(const std::string& text, SplitLevel level) {
        std::vector<std::string> units;
        if (level == SplitLevel::Sentence) SplitSentences(text, units);
        else if (level == SplitLevel::Space) SplitSpaces(text, units);
        else { SplitCodePoints(text); return; }
        std::string cur;
        size_t curTok = 0;
        for (const std::string& u : units) {
            const size_t t = tok_.encode(u, false).size();
            if (t > limit_) {
                Flush(cur, curTok);
                Run(u, static_cast<SplitLevel>(static_cast<int>(level) + 1));
            } else if (curTok + t > limit_) {
                Flush(cur, curTok);
                cur = u;
                curTok = t;
            } else {
                cur += u;
                curTok += t;
            }
        }
        Flush(cur, curTok);
    }

private:
    void Flush(std::string& cur, size_t& curTok) {
        std::string c = StripWs(cur);
        if (!c.empty()) chunks_.push_back(std::move(c));
        cur.clear();
        curTok = 0;
    }

    // 공백 없는 긴 덩어리: 코드 포인트 수로 균등 k등분(각 조각이 상한을 넘으면 다시 나눔)
    void SplitCodePoints(const std::string& text) {
        const size_t t = tok_.encode(text, false).size();
        if (t <= limit_) {
            std::string c = StripWs(text);
            if (!c.empty()) chunks_.push_back(std::move(c));
            return;
        }
        std::vector<size_t> b;
        CodePointBounds(text, b);
        const size_t cps = b.size() - 1;
        const size_t k = std::min(cps, (t + limit_ - 1) / limit_);
        for (size_t p = 0; p < k; ++p) {
            const size_t from = b[cps * p / k], to = b[cps * (p + 1) / k];
            SplitCodePoints(text.substr(from, to - from));
        }
    }

    const NemoTokenizer& tok_;
    size_t limit_;
    std::vector<std::string>& chunks_;
};

bool IsNoSpaceLang(const std::string& targetLangName) {
    for (const char* name : kNoSpaceLangs) {
        if (targetLangName.find(name) != std::string::npos) return true;
    }
    return false;
}

}  // namespace

const char* MtDeviceName(MtDevice d) { return d == MtDevice::Cuda ? "cuda" : "cpu"; }

const char* LangNameFromCode(const std::string& code) {
    for (const LangEntry& e : kLangs) {
        if (code == e.code) return e.name;
    }
    return nullptr;
}

HyMtTranslator::HyMtTranslator() = default;

HyMtTranslator::~HyMtTranslator() { Unload(); }

void HyMtTranslator::Unload() {
    if (model_) {
        OgaDestroyModel(model_);
        model_ = nullptr;
    }
}

bool HyMtTranslator::LoadTokenizer(const std::wstring& tokenizerJson, std::string& err) {
    try {
        std::unique_ptr<NemoTokenizer> t(new NemoTokenizer());
        t->loadTokenizer(tokenizerJson);   // wide 경로(코드 페이지 무관)
        tok_ = std::move(t);
        return true;
    } catch (const std::exception& e) {
        err = std::string("토크나이저 로드 실패: ") + e.what();
        return false;
    }
}

bool HyMtTranslator::Load(const std::wstring& modelDir, const std::wstring& tokenizerJson, MtDevice device,
                          std::string& err) {
    Unload();
    const Clock::time_point t0 = Clock::now();
    if (!LoadTokenizer(tokenizerJson, err)) return false;

    OgaConfig* rawCfg = nullptr;
    if (!OgaOk(OgaCreateConfig(textconv::WideToUtf8(modelDir).c_str(), &rawCfg), "GenAI 설정 읽기 실패", err)) return false;
    ConfigPtr cfg(rawCfg);
    if (!OgaOk(OgaConfigClearProviders(cfg.get()), "실행 장치 초기화 실패", err)) return false;
    if (device == MtDevice::Cuda &&
        !OgaOk(OgaConfigAppendProvider(cfg.get(), kProviderCuda), "CUDA 실행 장치 추가 실패", err))
        return false;
    if (!OgaOk(OgaCreateModelFromConfig(cfg.get(), &model_), "모델 로드 실패", err)) {
        model_ = nullptr;
        return false;
    }
    loadMs_ = MsSince(t0);
    return true;
}

bool HyMtTranslator::BuildPromptIds(const std::string& srcUtf8, const std::string& targetLangName,
                                    std::vector<int>& ids, std::string& err) const {
    if (!tok_) { err = "토크나이저가 로드되지 않음"; return false; }
    std::string text;
    text.reserve(sizeof(kTplBegin) + sizeof(kPromptHead) + sizeof(kPromptMid) + sizeof(kTplEnd) +
                 targetLangName.size() + srcUtf8.size());
    text.append(kTplBegin).append(kPromptHead).append(targetLangName).append(kPromptMid).append(srcUtf8).append(kTplEnd);
    try {
        ids = tok_->encode(text, false);  // 특수 토큰은 문자열 안에서 added token으로 인식됨
    } catch (const std::exception& e) {
        err = std::string("토큰화 실패: ") + e.what();
        return false;
    }
    return true;
}

bool HyMtTranslator::CountTokens(const std::string& textUtf8, size_t& n, std::string& err) const {
    if (!tok_) { err = "토크나이저가 로드되지 않음"; return false; }
    try {
        n = tok_->encode(textUtf8, false).size();
    } catch (const std::exception& e) {
        err = std::string("토큰화 실패: ") + e.what();
        return false;
    }
    return true;
}

bool HyMtTranslator::SplitSource(const std::string& srcUtf8, std::vector<std::string>& chunks,
                                 std::vector<int>& chunkTokens, std::string& err) const {
    chunks.clear();
    chunkTokens.clear();
    size_t total = 0;
    if (!CountTokens(srcUtf8, total, err)) return false;
    const size_t limit = static_cast<size_t>(std::max(tuning_.maxSrcTokens, kMinSplitTokens));
    if (tuning_.maxSrcTokens <= 0 || total <= limit) {
        chunks.push_back(srcUtf8);
        chunkTokens.push_back(static_cast<int>(total));
        return true;
    }
    try {
        ChunkSplitter sp(*tok_, limit, chunks);
        sp.Run(srcUtf8, SplitLevel::Sentence);
    } catch (const std::exception& e) {
        err = std::string("토큰화 실패: ") + e.what();
        return false;
    }
    for (const std::string& c : chunks) {
        size_t n = 0;
        if (!CountTokens(c, n, err)) return false;
        chunkTokens.push_back(static_cast<int>(n));
    }
    return true;
}

int HyMtTranslator::ChunkMaxNewTokens(size_t srcTokens) const {
    const double want = static_cast<double>(srcTokens) * tuning_.newTokensPerSrcToken;
    return std::max(tuning_.maxNewTokens, static_cast<int>(want + 0.999999));
}

bool HyMtTranslator::Translate(const std::string& srcUtf8, const std::string& targetLangName, MtResult& out,
                               std::string& err) {
    // 원문 바이트 수 ≥ 토큰 수(바이트 수준 BPE) → 바이트가 상한 이하면 분할 없음,
    // 바이트 × 비율이 기본 출력 상한 이하면 토큰도 세지 않는다(출력 상한 = 기본값, TASK_11 이전과 같은 경로)
    const size_t bytes = srcUtf8.size();
    if (tuning_.maxSrcTokens <= 0 || bytes <= static_cast<size_t>(tuning_.maxSrcTokens)) {
        int maxNew = tuning_.maxNewTokens;
        if (static_cast<double>(bytes) * tuning_.newTokensPerSrcToken > static_cast<double>(tuning_.maxNewTokens)) {
            size_t n = 0;
            if (!CountTokens(srcUtf8, n, err)) return false;
            maxNew = ChunkMaxNewTokens(n);
        }
        return TranslateOne(srcUtf8, targetLangName, maxNew, out, err);
    }
    std::vector<std::string> chunks;
    std::vector<int> chunkTokens;
    if (!SplitSource(srcUtf8, chunks, chunkTokens, err)) return false;
    if (chunks.size() == 1 && chunks[0] == srcUtf8)
        return TranslateOne(srcUtf8, targetLangName, ChunkMaxNewTokens(static_cast<size_t>(chunkTokens[0])), out, err);

    MtResult all;
    MtResult part;
    const bool noSpace = IsNoSpaceLang(targetLangName);
    for (size_t i = 0; i < chunks.size(); ++i) {
        if (cancel_ != nullptr && cancel_->load()) { err = "취소됨"; return false; }
        const int maxNew = ChunkMaxNewTokens(static_cast<size_t>(chunkTokens[i]));
        if (!TranslateOne(chunks[i], targetLangName, maxNew, part, err)) {
            err = "조각 " + std::to_string(i + 1) + "/" + std::to_string(chunks.size()) + ": " + err;
            return false;
        }
        if (!part.text.empty()) {
            if (!all.text.empty() && !noSpace) all.text += kJoinSpace;
            all.text += part.text;
        }
        all.promptIds.insert(all.promptIds.end(), part.promptIds.begin(), part.promptIds.end());
        all.outIds.insert(all.outIds.end(), part.outIds.begin(), part.outIds.end());
        if (i == 0) all.firstMs = part.firstMs;
        all.ms += part.ms;
        all.capHits += part.capHits;
    }
    all.chunks = static_cast<int>(chunks.size());
    all.chunkSrcTokens = std::move(chunkTokens);
    out = std::move(all);
    return true;
}

bool HyMtTranslator::TranslateOne(const std::string& srcUtf8, const std::string& targetLangName, int maxNewTokens,
                                  MtResult& out, std::string& err) {
    out = MtResult();
    if (!model_) { err = "모델이 로드되지 않음"; return false; }
    if (!BuildPromptIds(srcUtf8, targetLangName, out.promptIds, err)) return false;

    OgaGeneratorParams* rawParams = nullptr;
    if (!OgaOk(OgaCreateGeneratorParams(model_, &rawParams), "생성 설정 생성 실패", err)) return false;
    ParamsPtr params(rawParams);
    if (!OgaOk(OgaGeneratorParamsSetSearchBool(params.get(), "do_sample", false), "do_sample 설정 실패", err) ||
        !OgaOk(OgaGeneratorParamsSetSearchNumber(params.get(), "repetition_penalty", tuning_.repetitionPenalty),
               "repetition_penalty 설정 실패", err) ||
        !OgaOk(OgaGeneratorParamsSetSearchNumber(params.get(), "max_length",
                                                 static_cast<double>(out.promptIds.size() + static_cast<size_t>(maxNewTokens))),
               "max_length 설정 실패", err))
        return false;

    OgaGenerator* rawGen = nullptr;
    if (!OgaOk(OgaCreateGenerator(model_, params.get(), &rawGen), "생성기 생성 실패", err)) return false;
    GeneratorPtr gen(rawGen);
    if (stageHook_) stageHook_("t1_generator_created", stageCtx_);

    out.outIds.reserve(static_cast<size_t>(maxNewTokens));
    const Clock::time_point t0 = Clock::now();  // prefill 포함(Python 측정과 같은 구간)
    static_assert(sizeof(int) == sizeof(int32_t), "토큰 ID 크기");
    if (!OgaOk(OgaGenerator_AppendTokens(gen.get(), reinterpret_cast<const int32_t*>(out.promptIds.data()),
                                         out.promptIds.size()),
               "프롬프트 입력 실패", err))
        return false;
    if (stageHook_) stageHook_("t2_after_prefill", stageCtx_);
    while (!OgaGenerator_IsDone(gen.get())) {
        if (cancel_ != nullptr && cancel_->load()) { err = "취소됨"; return false; }
        if (!OgaOk(OgaGenerator_GenerateNextToken(gen.get()), "토큰 생성 실패", err)) return false;
        if (out.outIds.empty()) out.firstMs = MsSince(t0);
        const int32_t* next = nullptr;
        size_t cnt = 0;
        if (!OgaOk(OgaGenerator_GetNextTokens(gen.get(), &next, &cnt), "토큰 읽기 실패", err)) return false;
        if (cnt == 0 || !next) { err = "생성 토큰 없음"; return false; }
        out.outIds.push_back(next[0]);
        if (stageHook_ && out.outIds.size() == 1) stageHook_("t3_after_first_token", stageCtx_);
    }
    out.ms = MsSince(t0);
    out.capHits = out.outIds.size() >= static_cast<size_t>(maxNewTokens) ? 1 : 0;  // max_length로 끝남(EOS 아님)
    try {
        faultinject::Point("mt_decode");
        out.text = StripWs(tok_->decode(out.outIds, true));
    } catch (const std::exception& e) {
        err = std::string("번역문 디코드 실패: ") + e.what();
        return false;
    }
    return true;
}

}  // namespace mt
