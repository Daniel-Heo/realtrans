// FaultInject.h — 시험용 예외 주입 스위치(TASK_13). 환경 변수가 없으면 항상 꺼짐(제품 동작 영향 없음).
// 환경 변수 REALTRANS_FAULT = 쉼표로 나눈 지점 이름. 예: set REALTRANS_FAULT=asr_segment,pipe_segment
// 지점: asr_segment(인식 작업 스레드), asr_decode(토큰 디코드), pipe_segment(파이프라인 구간 처리),
//       mt_decode(번역 디코드), dl_thread(모델 받기 스레드)
#pragma once
#include <cstdlib>
#include <stdexcept>
#include <string>

namespace faultinject {

constexpr char kEnvName[] = "REALTRANS_FAULT";

inline std::string ReadSpec() {
    char* buf = nullptr;
    size_t len = 0;
    std::string s;
    if (_dupenv_s(&buf, &len, kEnvName) == 0 && buf != nullptr) {
        s = std::string(",") + buf + ",";
        free(buf);
    }
    return s;
}

inline const std::string& Spec() {
    static const std::string spec = ReadSpec();   // 처음 한 번만 읽음(스레드 안전 초기화)
    return spec;
}

// 지점이 켜져 있으면 std::runtime_error 를 던진다
inline void Point(const char* name) {
    const std::string& s = Spec();
    if (s.empty()) return;
    if (s.find(std::string(",") + name + ",") != std::string::npos)
        throw std::runtime_error(std::string("시험용 예외 주입: ") + name);
}

}  // namespace faultinject
