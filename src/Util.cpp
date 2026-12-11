#include "Util.h"
#include <tchar.h>
#include <cstdio>
#include <mutex>

// HEX 색상 코드를 COLORREF로 변환
COLORREF HexToCOLORREF(const std::string& hexCode) {
    // 색상 코드에서 '#' 문자를 제거합니다.
    std::string hex = hexCode.substr(1);

    // 16진수 값을 10진수로 변환합니다.
    int r = std::stoi(hex.substr(0, 2), nullptr, 16);
    int g = std::stoi(hex.substr(2, 2), nullptr, 16);
    int b = std::stoi(hex.substr(4, 2), nullptr, 16);

    // COLORREF 값으로 변환합니다. RGB 매크로를 사용합니다.
    return RGB(r, g, b);
}

// int 값을 요약창에 보이게
void DebugInt(HWND hEdit, int value)
{
    WCHAR buf[200];
    wsprintf(buf, L"int: [%d]", value);
    SendMessage(hEdit, EM_REPLACESEL, (WPARAM)TRUE, (LPARAM)buf);
}

void TRACE(const TCHAR* format, ...)
{
    TCHAR buffer[1024];
    va_list args;
    va_start(args, format);
    _vsntprintf_s(buffer, sizeof(buffer) / sizeof(TCHAR), _TRUNCATE, format, args);
    va_end(args);
    OutputDebugString(buffer);
}

void TRACE(const CHAR* format, ...)
{
    CHAR utf8Buffer[1024] = { 0 };
    va_list args;
    va_start(args, format);
    _vsnprintf_s(utf8Buffer, sizeof(utf8Buffer) - 1, _TRUNCATE, format, args);
    va_end(args);

    // CP_UTF8을 사용하여 현재 코드 페이지로 변환
    int len = MultiByteToWideChar(CP_UTF8, 0, utf8Buffer, -1, NULL, 0);
    WCHAR* wBuf = new WCHAR[len];
    MultiByteToWideChar(CP_UTF8, 0, utf8Buffer, -1, wBuf, len);

    OutputDebugStringW(wBuf);
    delete[] wBuf;
}

namespace {
constexpr wchar_t kAppLogFile[] = L"realtrans.log";
constexpr char kUtf8Bom[] = "\xEF\xBB\xBF";
std::mutex g_logMutex;
}

void AppLog(const std::wstring& line)
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[64];
    swprintf_s(stamp, L"%04d-%02d-%02d %02d:%02d:%02d.%03d ", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
    const std::wstring full = std::wstring(stamp) + line + L"\r\n";
    OutputDebugStringW(full.c_str());

    wchar_t exe[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH * 4);
    std::wstring path(exe, n);
    path = path.substr(0, path.find_last_of(L"\\/") + 1) + kAppLogFile;

    const int bytes = WideCharToMultiByte(CP_UTF8, 0, full.c_str(), (int)full.size(), nullptr, 0, nullptr, nullptr);
    std::string utf8((size_t)bytes, '\0');
    WideCharToMultiByte(CP_UTF8, 0, full.c_str(), (int)full.size(), &utf8[0], bytes, nullptr, nullptr);

    std::lock_guard<std::mutex> lock(g_logMutex);
    FILE* f = nullptr;
    const bool isNew = GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
    if (_wfopen_s(&f, path.c_str(), L"ab") != 0 || f == nullptr) return;
    if (isNew) fwrite(kUtf8Bom, 1, 3, f);
    fwrite(utf8.data(), 1, utf8.size(), f);
    fclose(f);
}

std::wstring Utf8ToWide(const std::string& utf8)
{
    if (utf8.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), nullptr, 0);
    if (n <= 0) return std::wstring();
    std::wstring w((size_t)n, L' ');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), (int)utf8.size(), &w[0], n);
    return w;
}
