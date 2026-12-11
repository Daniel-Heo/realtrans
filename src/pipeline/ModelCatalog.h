// ModelCatalog.h — 앱이 쓰는 모델 표(설계서 §2.5, D11·D13·D10)
// 모든 모델은 실행 폴더\models\<폴더>\ 아래. 다운로더는 저장소 경로를 그대로 쓰므로(예: int4/encoder…)
// 파일이 <폴더>\<하위 폴더>\ 에 있으면 그곳을, 없으면 <폴더>\ 를 모델 폴더로 본다.
// 설치 완료 판정은 ModelDownloader 와 같은 규칙(<폴더>\ok 표시 파일).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace pipeline {

enum class Device { Cuda, Cpu };      // 실행 장치(D2)
// 정밀도: 음성인식·번역 모두 int4만(TASK_25, D10)

struct EngineConfig {                 // 바뀌면 엔진을 다시 불러온다
    Device device = Device::Cuda;
};
bool SameEngine(const EngineConfig& a, const EngineConfig& b);
const char* DeviceName(Device d);     // "CUDA" / "CPU"

struct ModelEntry {
    const char* name;         // model_sources.json 의 모델 이름
    const char* folder;       // models\ 아래 폴더
    const wchar_t* subdir;    // 저장소 안 하위 폴더(없으면 L"")
    uint64_t approxBytes;     // 받기 전 안내용 대략 크기
    const wchar_t* label;     // 안내 문구용 이름
};

struct ModelSet {
    const ModelEntry* asrTokenizer;
    const ModelEntry* asr;
    const ModelEntry* mt;
};

ModelSet RequiredModels(const EngineConfig& cfg);
std::vector<const ModelEntry*> ModelList(const ModelSet& set);

std::wstring ExeDir();                              // 실행 파일 폴더(끝 '\' 없음)
std::wstring ModelsRoot();                          // ExeDir()\models
std::wstring ModelFolder(const std::wstring& root, const ModelEntry& e);   // root\folder
std::wstring ModelDir(const std::wstring& root, const ModelEntry& e);      // 파일이 있는 폴더
bool IsModelInstalled(const std::wstring& root, const ModelEntry& e);
std::vector<const ModelEntry*> MissingModels(const std::wstring& root, const EngineConfig& cfg);

}  // namespace pipeline
