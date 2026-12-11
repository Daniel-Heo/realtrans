// ModelDownloadDlg.h — 필요한 모델이 없을 때 받기(설계서 §2.5, TASK_12 작업 5)
// 흐름: 없는 모델 목록 → 받기 전 안내(대략 크기·남은 디스크) → 예 → 진행 창(진행률·취소) → 모델마다 ModelDownloader
// 문구는 리소스 문자열 표(IDS_DL_*). 진행 창은 모달(소유 창 비활성).
#pragma once
#include <windows.h>

#include <string>

#include "ModelCatalog.h"

namespace pipeline {

enum class EnsureResult { Ready, Declined, Cancelled, Failed };

// cfg 에 필요한 모델이 모두 있으면 바로 Ready. 없으면 받을지 묻고 받는다. 실패·취소 시 message 에 사용자 문구.
EnsureResult EnsureModels(HWND owner, HINSTANCE hInst, const EngineConfig& cfg, std::wstring& message);

}  // namespace pipeline
