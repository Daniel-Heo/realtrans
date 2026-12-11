// OrtRuntime.cpp
#include "OrtRuntime.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <psapi.h>

#include <cstdlib>
#include <unordered_map>
#include <vector>

namespace asr {
namespace {
constexpr int kSessionLogSeverity = 2;   // 경고 이상(공급자 배정 실패 경고 확인용, asr_eval.py와 같음)
constexpr int kCudaDeviceId = 0;
constexpr double kBytesPerMb = 1048576.0;
// CUDA 커널 이미지 지연 로드 강제(TASK_05 후속 1): 사용자 환경의 EAGER 는 CPU 메모리를 약 3.9 GB 늘린다(측정).
// CUDA 드라이버가 처음 초기화되기 전에(=첫 세션 생성 전) 프로세스 환경변수로 덮어쓴다.
constexpr const char* kCudaModuleLoadingVar = "CUDA_MODULE_LOADING";
constexpr const char* kCudaModuleLoadingValue = "LAZY";

void ForceCudaLazyLoading() {
    // Win32 환경 블록과 CRT 환경 둘 다(나중에 올라오는 DLL 은 어느 쪽이든 읽을 수 있음)
    SetEnvironmentVariableA(kCudaModuleLoadingVar, kCudaModuleLoadingValue);
    _putenv_s(kCudaModuleLoadingVar, kCudaModuleLoadingValue);
}

// base 에 over 를 합친다(같은 키는 over 값)
OrtConfigEntries MergeConfig(const OrtConfigEntries& base, const OrtConfigEntries& over) {
    OrtConfigEntries r = base;
    for (const auto& o : over) {
        bool found = false;
        for (auto& b : r)
            if (b.first == o.first) { b.second = o.second; found = true; }
        if (!found) r.push_back(o);
    }
    return r;
}
}  // namespace

const char* OrtDeviceName(OrtDevice d) { return d == OrtDevice::Cuda ? "cuda" : "cpu"; }

ProcessMemoryMb QueryProcessMemory() {
    PROCESS_MEMORY_COUNTERS_EX pmc{};
    pmc.cb = sizeof(pmc);
    ProcessMemoryMb m;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
        return m;
    m.privateMb = pmc.PrivateUsage / kBytesPerMb;
    m.workingSetMb = pmc.WorkingSetSize / kBytesPerMb;
    m.peakPrivateMb = pmc.PeakPagefileUsage / kBytesPerMb;
    return m;
}

// CUDA: 가중치 사전 변환(prepack) 끔 — prepack 사본이 GPU 메모리를 추가로 잡는다.
//   TASK_05 측정(Cohere fp16, 28클립 후): GPU 6,391 → 4,943 MB, CPU private 1,882 → 1,700 MB, 토큰·시간 변화 없음.
// CPU: 기본값 유지(MatMulNBits 등 CPU 커널은 prepack 으로 빨라짐).
OrtConfigEntries OrtRuntime::DefaultConfig(OrtDevice device) {
    if (device == OrtDevice::Cuda) return {{"session.disable_prepacking", "1"}};
    return {};
}

OrtConfigEntries OrtRuntime::DefaultCudaOptions() { return {{"device_id", std::to_string(kCudaDeviceId)}}; }

OrtRuntime::OrtRuntime() : env_((ForceCudaLazyLoading(), ORT_LOGGING_LEVEL_WARNING), "realtrans") {}

bool OrtRuntime::MakeSessionOptions(OrtDevice device, Ort::SessionOptions& out, std::string& err) {
    try {
        Ort::SessionOptions so;
        so.SetLogSeverityLevel(kSessionLogSeverity);
        so.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);
        if (!memPattern_) so.DisableMemPattern();
        for (const auto& kv : MergeConfig(DefaultConfig(device), extra_))
            so.AddConfigEntry(kv.first.c_str(), kv.second.c_str());
        if (device == OrtDevice::Cuda) {
            Ort::CUDAProviderOptions cuda;
            std::unordered_map<std::string, std::string> opts;
            for (const auto& kv : MergeConfig(DefaultCudaOptions(), extraCuda_)) opts[kv.first] = kv.second;
            cuda.Update(opts);
            so.AppendExecutionProvider_CUDA_V2(*cuda);
        }
        out = std::move(so);
        return true;
    } catch (const Ort::Exception& e) {
        err = std::string("세션 옵션 생성 실패(") + OrtDeviceName(device) + "): " + e.what();
        return false;
    }
}

bool OrtRuntime::AddDllSearchDir(const std::wstring& dir) {
    if (dir.empty()) return false;
    const DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) return false;
    AddDllDirectory(dir.c_str());
    const DWORD n = GetEnvironmentVariableW(L"PATH", nullptr, 0);
    std::vector<wchar_t> buf(n + 1, L'\0');
    if (n > 0) GetEnvironmentVariableW(L"PATH", buf.data(), n);
    std::wstring path = dir + L";" + buf.data();
    return SetEnvironmentVariableW(L"PATH", path.c_str()) != 0;
}

}  // namespace asr
