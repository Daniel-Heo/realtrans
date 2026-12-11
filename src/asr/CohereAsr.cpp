// CohereAsr.cpp
#include "CohereAsr.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <sstream>
#include <stdexcept>

#include "../json.hpp"

namespace asr {
namespace {
constexpr int kBuckets[] = {1000, 2000, 3500};          // 인코더 입력 길이 구간(10·20·35초), CUDA만
constexpr int kEncoderStrideHalvings = 3;               // 인코더가 시간축을 2배씩 3번 줄임(stride 8)
constexpr float kCrossMaskNeg = -1.0e4f;                // export_static_dec.py MASK_NEG
constexpr int kWarmupMaxNew = 4;
constexpr const char* kWarmupLang = "en";
const char* const kPromptHead[] = {"\xE2\x96\x81", "<|startofcontext|>", "<|startoftranscript|>", "<|pnc|>",
                                   "<|verbatim|>"};
constexpr const char* kEos = "<|endoftext|>";
constexpr const char* kUnkLang = "unklang";
// processor_config.json prompt_slots.language.values (감지 대상)
const char* const kLangCodes[] = {"ar", "de", "el", "en", "es", "fr", "it", "ja", "ko", "nl", "pl", "pt", "vi", "zh"};
constexpr const char* kPastPrefix = "past_key_values.";
constexpr const char* kPresentPrefix = "present.";
constexpr const char* kCrossPrefix = "cross_attn.";

struct FileNames {
    const wchar_t* encoder;
    const wchar_t* decoder;
};
// TASK_19: int4 인코더는 Conv 가중치 fp16 판(B2). TASK_25: 정밀도는 int4만
constexpr FileNames kModelFiles = {L"encoder_model_int4_b4.onnx", L"decoder_static_int4.onnx"};
constexpr ONNXTensorElementDataType kKvType = ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT;   // int4 디코더의 KV 선언

double MsSince(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

bool StartsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

std::wstring JoinPath(const std::wstring& dir, const wchar_t* name) {
    if (dir.empty()) return name;
    const wchar_t last = dir.back();
    return (last == L'\\' || last == L'/') ? dir + name : dir + L"\\" + name;
}

int ShrinkFrames(int frames) {
    int v = frames;
    for (int i = 0; i < kEncoderStrideHalvings; ++i) v = (v - 1) / 2 + 1;
    return v;
}

// 로짓 상위 2개(동률이면 앞 번호 — numpy argmax와 같음)
AsrStepTop2 Top2(const float* x, int64_t n) {
    AsrStepTop2 r;
    r.id1 = 0; r.v1 = x[0];
    r.id2 = -1; r.v2 = -3.0e38f;
    for (int64_t i = 1; i < n; ++i) {
        const float v = x[i];
        if (v > r.v1) { r.id2 = r.id1; r.v2 = r.v1; r.id1 = static_cast<int32_t>(i); r.v1 = v; }
        else if (v > r.v2) { r.id2 = static_cast<int32_t>(i); r.v2 = v; }
    }
    return r;
}

int64_t CountNonFinite(const float* x, int64_t n) {
    int64_t c = 0;
    for (int64_t i = 0; i < n; ++i) c += std::isfinite(x[i]) ? 0 : 1;
    return c;
}
}  // namespace

CohereAsr::CohereAsr(OrtRuntime& rt) : rt_(rt) {}
CohereAsr::~CohereAsr() {
    // 스트림 작업 스레드를 세션 해제(멤버 소멸)보다 먼저 멈춘다
    if (streamFree_ != nullptr) streamFree_(stream_);
    stream_ = nullptr;
}

bool CohereAsr::LoadTokens(const std::wstring& tokenizerJson, std::string& err) {
    std::ifstream f(tokenizerJson, std::ios::binary);
    if (!f) { err = "tokenizer.json 열기 실패"; return false; }
    special_.clear();
    promptHead_.clear();
    try {   // 파싱·형식(type_error, out_of_range) 오류 모두 여기서 잡는다
        const nlohmann::json j = nlohmann::json::parse(f);
        for (const auto& a : j.at("added_tokens")) special_[a.at("content").get<std::string>()] = a.at("id").get<int64_t>();
        // "▁"은 added_tokens가 아니라 model.vocab 에 있다
        const auto& vocab = j.at("model").at("vocab");
        for (const char* name : kPromptHead) {
            auto it = special_.find(name);
            if (it != special_.end()) { promptHead_.push_back(it->second); continue; }
            auto v = vocab.find(name);
            if (v == vocab.end()) { err = std::string("프롬프트 토큰 없음: ") + name; return false; }
            promptHead_.push_back(v->get<int64_t>());
        }
    } catch (const std::exception& e) {
        err = std::string("tokenizer.json 읽기 실패: ") + e.what();
        return false;
    }
    auto e = special_.find(kEos);
    if (e == special_.end()) { err = "종료 토큰 <|endoftext|> 없음"; return false; }
    eos_ = e->second;
    langTokens_.clear();
    for (const char* code : kLangCodes) {
        auto it = special_.find(std::string("<|") + code + "|>");
        if (it == special_.end()) { err = std::string("언어 토큰 없음: ") + code; return false; }
        langTokens_.emplace_back(code, it->second);
    }
    return true;
}

bool CohereAsr::BuildPrompt(const std::string& lang, std::vector<int64_t>& out, std::string& err) const {
    out = promptHead_;
    const std::string key = "<|" + (lang.empty() ? std::string(kUnkLang) : lang) + "|>";
    auto it = special_.find(key);
    if (it == special_.end()) { err = "언어 토큰 없음: " + key; return false; }
    out.push_back(it->second);
    return true;
}

bool CohereAsr::Load(const std::wstring& modelDir, const std::wstring& tokenizerJson, OrtDevice dev,
                     std::string& err) {
    dev_ = dev;
    if (!LoadTokens(tokenizerJson, err)) return false;
    tokenizerPath_ = tokenizerJson;
    try {
        Ort::SessionOptions so;
        if (!rt_.MakeSessionOptions(dev, so, err)) return false;
        const FileNames& fn = kModelFiles;
        loadInfo_.memBefore = QueryProcessMemory();
        Probe("before_session");
        auto t0 = std::chrono::steady_clock::now();
        enc_ = std::make_unique<Ort::Session>(rt_.Env(), JoinPath(modelDir, fn.encoder).c_str(), so);
        loadInfo_.encoderSessionMs = MsSince(t0);
        loadInfo_.memAfterEncoder = QueryProcessMemory();
        Probe("after_encoder");
        t0 = std::chrono::steady_clock::now();
        dec_ = std::make_unique<Ort::Session>(rt_.Env(), JoinPath(modelDir, fn.decoder).c_str(), so);
        loadInfo_.decoderSessionMs = MsSince(t0);
        loadInfo_.memAfterDecoder = QueryProcessMemory();
        Probe("after_decoder");

        t0 = std::chrono::steady_clock::now();
        cpuMem_ = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        if (dev_ == OrtDevice::Cuda) {
            devMem_ = Ort::MemoryInfo("Cuda", OrtArenaAllocator, 0, OrtMemTypeDefault);
            devAlloc_ = std::make_unique<Ort::Allocator>(*dec_, devMem_);
        } else {
            devMem_ = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        }
        runOpts_ = Ort::RunOptions();
        PrepareDecoder();
        loadInfo_.initMs = MsSince(t0);
        loadInfo_.memAfterInit = QueryProcessMemory();
        Probe("after_init");
    } catch (const Ort::Exception& e) {
        err = std::string("모델 로드 실패(") + OrtDeviceName(dev) + "): " + e.what();
        return false;
    } catch (const std::exception& e) {
        err = std::string("모델 로드 실패: ") + e.what();
        return false;
    }
    return true;
}

void CohereAsr::PrepareDecoder() {
    Ort::AllocatorWithDefaultOptions alloc;
    encOutNames_.clear();
    for (size_t i = 0; i < enc_->GetOutputCount(); ++i)
        encOutNames_.push_back(enc_->GetOutputNameAllocated(i, alloc).get());

    crossNames_.clear(); pastNames_.clear(); presentNames_.clear();
    for (size_t i = 0; i < dec_->GetInputCount(); ++i) {
        std::string name = dec_->GetInputNameAllocated(i, alloc).get();
        if (StartsWith(name, kCrossPrefix)) {
            crossNames_.push_back(name);
            if (crossHeads_ == 0) {
                auto shp = dec_->GetInputTypeInfo(i).GetTensorTypeAndShapeInfo().GetShape();  // (1,8,S,128)
                crossHeads_ = shp[1];
            }
        } else if (StartsWith(name, kPastPrefix)) {
            if (pastNames_.empty()) {
                const auto info = dec_->GetInputTypeInfo(i).GetTensorTypeAndShapeInfo();
                const auto shp = info.GetShape();  // (1,4,MAX,128)
                for (int d = 0; d < 4; ++d) kvShape_[d] = shp[d];
                headDim_ = shp[3];
                if (info.GetElementType() != kKvType)
                    throw std::runtime_error("디코더 KV 선언이 fp32가 아님(int4 디코더만 지원)");
            }
            pastNames_.push_back(name);
            presentNames_.push_back(kPresentPrefix + name.substr(std::char_traits<char>::length(kPastPrefix)));
        }
    }
    for (size_t i = 0; i < dec_->GetOutputCount(); ++i) {
        std::string name = dec_->GetOutputNameAllocated(i, alloc).get();
        if (name == "logits") vocab_ = dec_->GetOutputTypeInfo(i).GetTensorTypeAndShapeInfo().GetShape()[2];
    }

    const size_t kvCount = static_cast<size_t>(kvShape_[0] * kvShape_[1] * kvShape_[2] * kvShape_[3]);
    for (int s = 0; s < 3; ++s) {
        kv_[s].clear();
        kvHost_[s].clear();
        for (size_t i = 0; i < pastNames_.size(); ++i) {
            if (dev_ == OrtDevice::Cuda) {
                kv_[s].push_back(Ort::Value::CreateTensor(*devAlloc_, kvShape_.data(), kvShape_.size(), kKvType));
            }
        }
        if (dev_ == OrtDevice::Cpu) {
            kvHost_[s].assign(kvCount * pastNames_.size(), 0.0f);
            for (size_t i = 0; i < pastNames_.size(); ++i)
                kv_[s].push_back(Ort::Value::CreateTensor<float>(cpuMem_, kvHost_[s].data() + i * kvCount, kvCount,
                                                                 kvShape_.data(), kvShape_.size()));
        }
    }

    logits_.assign(static_cast<size_t>(vocab_), 0.0f);
    const int64_t logitShape[3] = {1, 1, vocab_};
    logitsVal_ = Ort::Value::CreateTensor<float>(cpuMem_, logits_.data(), logits_.size(), logitShape, 3);
    const int64_t one[2] = {1, 1};
    idTensor_ = Ort::Value::CreateTensor<int64_t>(cpuMem_, &idVal_, 1, one, 2);
    posTensor_ = Ort::Value::CreateTensor<int64_t>(cpuMem_, &posVal_, 1, one, 2);

    // 바인딩 3개: (입력 KV, 출력 KV) = (0,1), (1,2), (2,1). 세트 0은 첫 단계 입력 전용
    const int src[3] = {0, 1, 2};
    const int dst[3] = {1, 2, 1};
    for (int b = 0; b < 3; ++b) {
        decBind_[b] = std::make_unique<Ort::IoBinding>(*dec_);
        for (size_t i = 0; i < pastNames_.size(); ++i) {
            decBind_[b]->BindInput(pastNames_[i].c_str(), kv_[src[b]][i]);
            decBind_[b]->BindOutput(presentNames_[i].c_str(), kv_[dst[b]][i]);
        }
        decBind_[b]->BindOutput("logits", logitsVal_);
    }
    encBind_ = std::make_unique<Ort::IoBinding>(*enc_);
    if (dev_ == OrtDevice::Cuda) InitZeroKvOnDevice();
}

// CUDA: 세트 0(첫 단계 입력)을 GPU에 만든다. 0 입력으로 디코더를 1회 실행해 present를 세트 0에 받는다.
// 결과는 0번 칸만 값이 있고 나머지는 0 — 첫 단계는 0번 칸을 새 값으로 덮어쓰므로 전부 0인 버퍼와 결과가 같다.
// (GPU 메모리를 0으로 채우는 API 없이, 문장마다 호스트→GPU 0 복사를 피하기 위함)
void CohereAsr::InitZeroKvOnDevice() {
    const size_t kvCount = static_cast<size_t>(kvShape_[0] * kvShape_[1] * kvShape_[2] * kvShape_[3]);
    std::vector<float> zeroKv(kvCount, 0.0f);
    const int64_t crossShape[4] = {1, crossHeads_, 1, headDim_};
    std::vector<float> zeroCross(static_cast<size_t>(crossHeads_ * headDim_), 0.0f);
    float zeroBias = 0.0f;
    const int64_t biasShape[4] = {1, 1, 1, 1};

    Ort::IoBinding b(*dec_);
    std::vector<Ort::Value> keep;
    for (size_t i = 0; i < pastNames_.size(); ++i) {
        keep.push_back(Ort::Value::CreateTensor<float>(cpuMem_, zeroKv.data(), kvCount, kvShape_.data(), 4));
        b.BindInput(pastNames_[i].c_str(), keep.back());
        b.BindOutput(presentNames_[i].c_str(), kv_[0][i]);
    }
    for (const auto& n : crossNames_) {
        keep.push_back(Ort::Value::CreateTensor<float>(cpuMem_, zeroCross.data(), zeroCross.size(), crossShape, 4));
        b.BindInput(n.c_str(), keep.back());
    }
    keep.push_back(Ort::Value::CreateTensor<float>(cpuMem_, &zeroBias, 1, biasShape, 4));
    b.BindInput("cross_bias", keep.back());
    idVal_ = promptHead_[0];
    posVal_ = 0;
    b.BindInput("input_ids", idTensor_);
    b.BindInput("position", posTensor_);
    b.BindOutput("logits", logitsVal_);
    dec_->Run(runOpts_, b);
}

int CohereAsr::PickBucket(int frames) const {
    if (dev_ != OrtDevice::Cuda) return frames;   // CPU는 패딩하지 않는다(측정상 불필요)
    for (int b : kBuckets)
        if (frames <= b) return b;
    return frames;
}

void CohereAsr::RunEncoder(const float* mel, int frames, int bucket) {
    const int nm = mel_.Config().nMels;
    melPad_.assign(static_cast<size_t>(bucket) * nm, 0.0f);
    std::copy(mel, mel + static_cast<size_t>(frames) * nm, melPad_.begin());
    inLen_ = frames;
    const int64_t inShape[3] = {1, bucket, nm};
    const int64_t lenShape[1] = {1};
    Ort::Value feat = Ort::Value::CreateTensor<float>(cpuMem_, melPad_.data(), melPad_.size(), inShape, 3);
    Ort::Value len = Ort::Value::CreateTensor<int64_t>(cpuMem_, &inLen_, 1, lenShape, 1);
    encBind_->BindInput("input_features", feat);
    encBind_->BindInput("input_lengths", len);
    for (const auto& n : encOutNames_) encBind_->BindOutput(n.c_str(), devMem_);
    enc_->Run(runOpts_, *encBind_);
    encOut_ = encBind_->GetOutputValues();
}

void CohereAsr::BindCrossInputs(int frames) {
    // 교차 K/V(인코더 출력)는 장치에 둔 채 디코더 바인딩 3개에 연결, cross_bias는 유효 길이 밖을 -1e4
    int64_t sEnc = 0;
    for (size_t i = 0; i < encOutNames_.size(); ++i)
        if (StartsWith(encOutNames_[i], kCrossPrefix)) {
            sEnc = encOut_[i].GetTensorTypeAndShapeInfo().GetShape()[2];
            break;
        }
    const int valid = ShrinkFrames(frames);
    crossBias_.assign(static_cast<size_t>(sEnc), 0.0f);
    for (int64_t i = valid; i < sEnc; ++i) crossBias_[static_cast<size_t>(i)] = kCrossMaskNeg;
    const int64_t biasShape[4] = {1, 1, 1, sEnc};
    Ort::Value bias = Ort::Value::CreateTensor<float>(cpuMem_, crossBias_.data(), crossBias_.size(), biasShape, 4);
    for (int b = 0; b < 3; ++b) {
        decBind_[b]->BindInput("cross_bias", bias);
        for (size_t i = 0; i < encOutNames_.size(); ++i)
            if (StartsWith(encOutNames_[i], kCrossPrefix)) decBind_[b]->BindInput(encOutNames_[i].c_str(), encOut_[i]);
    }
}

void CohereAsr::Decode(const std::vector<int64_t>& prompt, int maxNew, AsrResult& out) {
    // run_static 과 같은 순서: 위치 0부터 한 토큰씩, 프롬프트가 끝난 뒤부터 argmax 로 다음 토큰
    const int64_t maxLen = kvShape_[2];
    const size_t nPrompt = prompt.size();
    int64_t pos = 0;
    int64_t next = 0;
    out.tokens.clear();
    out.top2.clear();
    out.steps = 0;
    out.detectedLang.clear();
    out.langMargin = 0.0f;
    out.nonFiniteLogits = 0;
    while (pos < maxLen) {
        if (Cancelled()) break;   // 호출자(TranscribeMel)가 취소 오류로 바꾼다
        idVal_ = (static_cast<size_t>(pos) < nPrompt) ? prompt[static_cast<size_t>(pos)] : next;
        posVal_ = pos;
        Ort::IoBinding& b = *decBind_[pos == 0 ? 0 : ((pos & 1) ? 1 : 2)];
        b.BindInput("input_ids", idTensor_);
        b.BindInput("position", posTensor_);
        dec_->Run(runOpts_, b);
        if (checkLogits_) out.nonFiniteLogits += CountNonFinite(logits_.data(), vocab_);
        ++out.steps;
        ++pos;
        if (static_cast<size_t>(pos) + 1 == nPrompt) DetectLang(out);   // 언어 슬롯 직전 로짓(추가 실행 없음)
        if (static_cast<size_t>(pos) < nPrompt) continue;
        const AsrStepTop2 t = Top2(logits_.data(), vocab_);
        out.top2.push_back(t);
        next = t.id1;
        if (next == eos_ || static_cast<int>(out.tokens.size()) >= maxNew) break;
        out.tokens.push_back(static_cast<int32_t>(next));
    }
}

void CohereAsr::DetectLang(AsrResult& out) const {
    int best = -1, second = -1;
    for (int i = 0; i < static_cast<int>(langTokens_.size()); ++i) {
        const float v = logits_[static_cast<size_t>(langTokens_[static_cast<size_t>(i)].second)];
        if (best < 0 || v > logits_[static_cast<size_t>(langTokens_[static_cast<size_t>(best)].second)]) { second = best; best = i; }
        else if (second < 0 || v > logits_[static_cast<size_t>(langTokens_[static_cast<size_t>(second)].second)]) second = i;
    }
    if (best < 0) return;
    out.detectedLang = langTokens_[static_cast<size_t>(best)].first;
    if (second >= 0)
        out.langMargin = logits_[static_cast<size_t>(langTokens_[static_cast<size_t>(best)].second)] -
                         logits_[static_cast<size_t>(langTokens_[static_cast<size_t>(second)].second)];
}

bool CohereAsr::TranscribeMel(const float* mel, int frames, const std::string& lang, AsrResult& out,
                              std::string& err, int maxNew) {
    if (!enc_ || !dec_) { err = "모델이 로드되지 않음"; return false; }
    if (mel == nullptr || frames <= 0) { err = "입력이 비어 있음"; return false; }
    std::vector<int64_t> prompt;
    if (!BuildPrompt(lang, prompt, err)) return false;
    if (Cancelled()) { err = "취소됨"; return false; }
    try {
        out.frames = frames;
        out.bucket = PickBucket(frames);
        auto t0 = std::chrono::steady_clock::now();
        RunEncoder(mel, frames, out.bucket);
        out.encoderMs = MsSince(t0);
        t0 = std::chrono::steady_clock::now();
        BindCrossInputs(frames);
        Decode(prompt, maxNew, out);
        out.decoderMs = MsSince(t0);
    } catch (const Ort::Exception& e) {
        err = std::string("추론 실패: ") + e.what();
        return false;
    } catch (const std::exception& e) {
        err = std::string("추론 실패: ") + e.what();
        return false;
    }
    if (Cancelled()) { err = "취소됨"; return false; }
    return true;
}

bool CohereAsr::Transcribe(const float* pcm, size_t n, const std::string& lang, AsrResult& out, std::string& err) {
    auto t0 = std::chrono::steady_clock::now();
    int frames = 0;
    try {
        frames = mel_.Compute(pcm, n, melBuf_);
    } catch (const std::exception& e) {
        err = std::string("멜 계산 실패: ") + e.what();
        return false;
    }
    const double melMs = MsSince(t0);
    if (frames <= 0) { err = "음성이 너무 짧음"; return false; }
    const bool ok = TranscribeMel(melBuf_.data(), frames, lang, out, err);
    out.melMs = melMs;
    return ok;
}

bool CohereAsr::Warmup(std::vector<std::pair<int, double>>& msOut, std::string& err) {
    msOut.clear();
    const int nm = mel_.Config().nMels;
    std::vector<float> zeros;
    AsrResult r;
    for (int b : kBuckets) {
        zeros.assign(static_cast<size_t>(b) * nm, 0.0f);
        auto t0 = std::chrono::steady_clock::now();
        if (!TranscribeMel(zeros.data(), b, kWarmupLang, r, err, kWarmupMaxNew)) return false;
        msOut.emplace_back(b, MsSince(t0));
    }
    return true;
}

}  // namespace asr
