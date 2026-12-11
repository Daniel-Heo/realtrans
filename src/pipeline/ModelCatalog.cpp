// ModelCatalog.cpp — 모델 표와 경로(ModelCatalog.h)
#include "ModelCatalog.h"

#include <windows.h>
#include "TextConv.h"

namespace pipeline {
namespace {
constexpr wchar_t kModelsDir[] = L"models";
constexpr wchar_t kOkMarker[] = L"ok";   // ModelDownloader 와 같은 표시 파일

// 대략 크기(바이트): 설계서 §9·§11 측정 파일 크기 기준(안내용)
constexpr uint64_t kMiB = 1024ull * 1024ull;
const ModelEntry kAsrTokenizer = {"cohere_tokenizer", "cohere_tokenizer", L"", 2 * kMiB, L"Cohere tokenizer"};
const ModelEntry kAsrInt4 = {"cohere_asr_int4", "cohere_asr_int4", L"int4", 1573 * kMiB, L"Cohere Transcribe 2.0 int4"};
const ModelEntry kMtCuda = {"hymt3_int4", "hymt3_int4", L"int4", 1035 * kMiB, L"Hy-MT3-1.8B int4 (CUDA)"};
const ModelEntry kMtCpu = {"hymt3_int4_cpu", "hymt3_int4_cpu", L"int4", 1206 * kMiB, L"Hy-MT3-1.8B int4 (CPU)"};

bool IsDir(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

bool IsFile(const std::wstring& p) {
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

using textconv::Utf8ToWide;
}  // namespace

bool SameEngine(const EngineConfig& a, const EngineConfig& b) {
    return a.device == b.device;
}

const char* DeviceName(Device d) { return d == Device::Cuda ? "CUDA" : "CPU"; }

ModelSet RequiredModels(const EngineConfig& cfg) {
    ModelSet s;
    s.asrTokenizer = &kAsrTokenizer;
    s.asr = &kAsrInt4;
    s.mt = cfg.device == Device::Cuda ? &kMtCuda : &kMtCpu;
    return s;
}

std::vector<const ModelEntry*> ModelList(const ModelSet& set) {
    return {set.asrTokenizer, set.asr, set.mt};
}

std::wstring ExeDir() {
    wchar_t buf[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, buf, static_cast<DWORD>(sizeof(buf) / sizeof(buf[0])));
    std::wstring p(buf, n);
    const size_t pos = p.find_last_of(L"\\/");
    return pos == std::wstring::npos ? std::wstring(L".") : p.substr(0, pos);
}

std::wstring ModelsRoot() { return ExeDir() + L"\\" + kModelsDir; }

std::wstring ModelFolder(const std::wstring& root, const ModelEntry& e) {
    return root + L"\\" + Utf8ToWide(e.folder);
}

std::wstring ModelDir(const std::wstring& root, const ModelEntry& e) {
    const std::wstring base = ModelFolder(root, e);
    if (e.subdir[0] != L'\0') {
        const std::wstring sub = base + L"\\" + e.subdir;
        if (IsDir(sub)) return sub;
    }
    return base;
}

bool IsModelInstalled(const std::wstring& root, const ModelEntry& e) {
    return IsFile(ModelFolder(root, e) + L"\\" + kOkMarker);
}

std::vector<const ModelEntry*> MissingModels(const std::wstring& root, const EngineConfig& cfg) {
    std::vector<const ModelEntry*> out;
    for (const ModelEntry* e : ModelList(RequiredModels(cfg))) {
        if (!IsModelInstalled(root, *e)) out.push_back(e);
    }
    return out;
}

}  // namespace pipeline
