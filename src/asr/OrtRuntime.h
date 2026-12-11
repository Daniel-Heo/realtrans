// OrtRuntime.h — ONNX Runtime 환경(Ort::Env 1개)과 실행 장치별 세션 옵션
// 실행 장치는 CUDA / CPU 두 가지(DESIGN_ONNX D2). CUDA 준비에 실패하면 오류를 돌려주고 CPU로 자동 전환하지 않는다.
#pragma once
#include <string>
#include <utility>
#include <vector>

#include <onnxruntime_cxx_api.h>

namespace asr {

enum class OrtDevice { Cuda, Cpu };

const char* OrtDeviceName(OrtDevice d);

// 프로세스 메모리(MB): private(커밋 전용), 작업 집합, 최대 private
struct ProcessMemoryMb {
    double privateMb = 0.0;
    double workingSetMb = 0.0;
    double peakPrivateMb = 0.0;
};
ProcessMemoryMb QueryProcessMemory();

// 세션 설정 항목(키, 값) — onnxruntime_session_options_config_keys.h 의 키
using OrtConfigEntries = std::vector<std::pair<std::string, std::string>>;

class OrtRuntime {
public:
    OrtRuntime();
    OrtRuntime(const OrtRuntime&) = delete;
    OrtRuntime& operator=(const OrtRuntime&) = delete;

    Ort::Env& Env() { return env_; }

    // 장치에 맞는 세션 옵션을 만든다. 실패 시 false + err(UTF-8).
    bool MakeSessionOptions(OrtDevice device, Ort::SessionOptions& out, std::string& err);

    // 개발용: CUDA·cuDNN DLL이 있는 폴더를 DLL 검색 경로(AddDllDirectory + PATH 앞)에 넣는다.
    static bool AddDllSearchDir(const std::wstring& dir);

    // 장치별 기본 설정 항목(메모리 절감 설정 포함, TASK_05). MakeSessionOptions 가 이것을 먼저 넣는다.
    static OrtConfigEntries DefaultConfig(OrtDevice device);
    // 추가 설정 항목(시험용). 같은 키는 기본값을 덮어쓴다. 이후 MakeSessionOptions 에 적용.
    void SetExtraConfig(const OrtConfigEntries& entries) { extra_ = entries; }
    const OrtConfigEntries& ExtraConfig() const { return extra_; }
    // CUDA 실행 공급자 옵션 추가(시험용, 예: arena_extend_strategy). 같은 키는 기본값을 덮어쓴다.
    static OrtConfigEntries DefaultCudaOptions();
    void SetExtraCudaOptions(const OrtConfigEntries& entries) { extraCuda_ = entries; }
    // 메모리 패턴(같은 입력 모양의 할당 계획 재사용) 사용 여부(시험용, 기본 켬)
    void SetMemPattern(bool on) { memPattern_ = on; }

private:
    Ort::Env env_;
    OrtConfigEntries extra_;
    OrtConfigEntries extraCuda_;
    bool memPattern_ = true;
};

}  // namespace asr
