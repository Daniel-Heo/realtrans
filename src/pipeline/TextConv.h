// TextConv.h — UTF-8 ↔ UTF-16 변환 한 벌(TASK_13). 경로는 NemoTokenizer::loadTokenizer(std::wstring) 로 직접 연다(TASK_16).
// 헤더 전용(inline): 엔진 소스를 직접 컴파일하는 시험 프로젝트(test\cpp*)에 새 .cpp 를 넣지 않아도 되게.
// - Try* 함수: 잘못된 입력(짝 없는 서로게이트, 깨진 UTF-8)이면 false(손실 변환 없음).
// - WideToUtf8 / Utf8ToWide: 메시지·표시용. 잘못된 부분만 U+FFFD 로 바꾼다('?' 로 뭉개지 않음).
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#include <string>

namespace textconv {

inline bool TryWideToUtf8(const std::wstring& w, std::string& out) {
    out.clear();
    if (w.empty()) return true;
    const int len = static_cast<int>(w.size());
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return false;
    out.resize(static_cast<size_t>(n));
    return WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w.data(), len, &out[0], n, nullptr, nullptr) == n;
}

inline bool TryUtf8ToWide(const std::string& s, std::wstring& out) {
    out.clear();
    if (s.empty()) return true;
    const int len = static_cast<int>(s.size());
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), len, nullptr, 0);
    if (n <= 0) return false;
    out.resize(static_cast<size_t>(n));
    return MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), len, &out[0], n) == n;
}

inline std::string WideToUtf8(const std::wstring& w) {
    std::string out;
    if (TryWideToUtf8(w, out)) return out;
    const int len = static_cast<int>(w.size());   // 잘못된 서로게이트 → U+FFFD
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), len, nullptr, 0, nullptr, nullptr);
    if (n <= 0) return std::string();
    out.resize(static_cast<size_t>(n));
    WideCharToMultiByte(CP_UTF8, 0, w.data(), len, &out[0], n, nullptr, nullptr);
    return out;
}

inline std::wstring Utf8ToWide(const std::string& s) {
    std::wstring out;
    if (TryUtf8ToWide(s, out)) return out;
    const int len = static_cast<int>(s.size());   // 깨진 바이트 → U+FFFD
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), len, nullptr, 0);
    if (n <= 0) return std::wstring();
    out.resize(static_cast<size_t>(n));
    MultiByteToWideChar(CP_UTF8, 0, s.data(), len, &out[0], n);
    return out;
}

}  // namespace textconv
