/* ---------------------------------------
* Util.h
 * 특정 사용목적이 없는 함수들과 디버그용 함수들로 이루어짐
 -----------------------------------------*/
#pragma once
#include <windows.h>
#include <string>

COLORREF HexToCOLORREF(const std::string& hexCode);

// DEBUG용
void DebugInt(HWND hEdit, int value);
void TRACE(const TCHAR* format, ...);
void TRACE(const CHAR* format, ...);

// 앱 로그: 실행 파일 폴더ealtrans.log 에 시각과 함께 한 줄 추가(UTF-8 BOM) + OutputDebugString
void AppLog(const std::wstring& line);

// UTF-8 → UTF-16(끝 NUL 없음, 잘못된 바이트는 U+FFFD). StrConvert 의 Utf8ToWideString 은 끝 NUL 을 포함한다.
std::wstring Utf8ToWide(const std::string& utf8);