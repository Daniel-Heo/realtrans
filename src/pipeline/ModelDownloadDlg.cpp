// ModelDownloadDlg.cpp — 모델 받기 안내·진행 창(ModelDownloadDlg.h)
#include "ModelDownloadDlg.h"

#include <commctrl.h>

#include <cstdarg>
#include <cstdio>
#include <vector>

#include "ModelDownloader.h"
#include "TextConv.h"
#include "../resource.h"

#pragma comment(lib, "comctl32.lib")

namespace pipeline {
namespace {
constexpr wchar_t kWndClass[] = L"RealTransModelDownload";
constexpr wchar_t kSourcesFile[] = L"model_sources.json";
const char* const kPlaceholders[] = {"YOUR_HF_ID", "REPLACE_WITH"};   // 배포 전 표의 자리표시(받을 수 없음)
constexpr UINT_PTR kTimerId = 1;
constexpr UINT kTimerMs = 200;
constexpr int kWndW = 480;
constexpr int kWndH = 175;
constexpr int kMargin = 12;
constexpr int kTextH = 54;
constexpr int kBarH = 18;
constexpr int kBtnW = 90;
constexpr int kBtnH = 26;
constexpr int kProgressMax = 1000;
constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
constexpr double kMiB = 1024.0 * 1024.0;

std::wstring LoadStr(HINSTANCE h, UINT id) {
    const wchar_t* p = nullptr;
    const int n = LoadStringW(h, id, reinterpret_cast<LPWSTR>(&p), 0);
    return n > 0 ? std::wstring(p, static_cast<size_t>(n)) : std::wstring();
}

std::wstring FormatV(const wchar_t* fmt, ...) {
    wchar_t buf[2048];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _TRUNCATE, fmt, ap);
    va_end(ap);
    return buf;
}

std::wstring FormatBytes(uint64_t b) {
    wchar_t buf[64];
    if (static_cast<double>(b) >= kGiB) swprintf_s(buf, L"%.2f GB", static_cast<double>(b) / kGiB);
    else swprintf_s(buf, L"%.0f MB", static_cast<double>(b) / kMiB);
    return buf;
}

using textconv::Utf8ToWide;

bool IsPlaceholder(const ModelSource& s) {
    for (const char* p : kPlaceholders) {
        if (s.repo.find(p) != std::string::npos || s.rev.find(p) != std::string::npos) return true;
    }
    return false;
}

struct DlState {
    HINSTANCE hInst = nullptr;
    std::wstring root;
    std::vector<ModelSource> sources;    // 받을 순서
    std::vector<std::wstring> labels;
    size_t index = 0;
    ModelDownloader dl;
    HWND hText = nullptr, hBar = nullptr, hBtn = nullptr;
    bool finished = false;
    EnsureResult result = EnsureResult::Failed;
    std::wstring message;
};

void Finish(DlState* s, EnsureResult r, const std::wstring& msg) {
    s->finished = true;
    s->result = r;
    s->message = msg;
}

void StartCurrent(DlState* s) {
    SendMessageW(s->hBar, PBM_SETPOS, 0, 0);
    if (!s->dl.Start(s->sources[s->index], s->root)) {
        Finish(s, EnsureResult::Failed, FormatV(LoadStr(s->hInst, IDS_DL_FAILED).c_str(), s->dl.GetError().c_str()));
    }
}

void Poll(DlState* s) {
    if (s->finished) return;
    const ModelDownloader::State st = s->dl.GetState();
    const std::wstring& label = s->labels[s->index];
    switch (st) {
    case ModelDownloader::State::Done:
        s->dl.Wait();
        if (++s->index < s->sources.size()) StartCurrent(s);
        else Finish(s, EnsureResult::Ready, std::wstring());
        return;
    case ModelDownloader::State::Cancelled:
        s->dl.Wait();
        Finish(s, EnsureResult::Cancelled, LoadStr(s->hInst, IDS_DL_CANCELLED));
        return;
    case ModelDownloader::State::Failed:
        s->dl.Wait();
        Finish(s, EnsureResult::Failed, FormatV(LoadStr(s->hInst, IDS_DL_FAILED).c_str(), s->dl.GetError().c_str()));
        return;
    case ModelDownloader::State::Downloading:
    case ModelDownloader::State::Verifying: {
        const uint64_t done = s->dl.GetDoneBytes();
        const uint64_t total = s->dl.GetTotalBytes();
        const int pos = total ? static_cast<int>(static_cast<double>(done) * kProgressMax / static_cast<double>(total)) : 0;
        SendMessageW(s->hBar, PBM_SETPOS, pos, 0);
        const std::wstring file = Utf8ToWide(s->dl.GetCurrentFile());
        SetWindowTextW(s->hText, FormatV(LoadStr(s->hInst, IDS_DL_PROGRESS).c_str(), label.c_str(), file.c_str(),
                                        FormatBytes(done).c_str(), FormatBytes(total).c_str()).c_str());
        return;
    }
    default:
        SetWindowTextW(s->hText, (label + L"\n" + LoadStr(s->hInst, IDS_DL_LISTING)).c_str());
        return;
    }
}

LRESULT CALLBACK DlWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    DlState* s = reinterpret_cast<DlState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
    case WM_CREATE: {
        s = static_cast<DlState*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(s));
        RECT rc;
        GetClientRect(hwnd, &rc);
        const int w = rc.right - 2 * kMargin;
        const HFONT font = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
        s->hText = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE | SS_LEFT, kMargin, kMargin, w, kTextH, hwnd,
                                   nullptr, s->hInst, nullptr);
        s->hBar = CreateWindowExW(0, PROGRESS_CLASSW, L"", WS_CHILD | WS_VISIBLE, kMargin, kMargin + kTextH + 4, w, kBarH,
                                  hwnd, nullptr, s->hInst, nullptr);
        s->hBtn = CreateWindowExW(0, L"BUTTON", LoadStr(s->hInst, IDS_DL_CANCEL).c_str(),
                                  WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON, rc.right - kMargin - kBtnW,
                                  rc.bottom - kMargin - kBtnH, kBtnW, kBtnH, hwnd, reinterpret_cast<HMENU>(IDCANCEL),
                                  s->hInst, nullptr);
        SendMessageW(s->hText, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        SendMessageW(s->hBtn, WM_SETFONT, reinterpret_cast<WPARAM>(font), FALSE);
        SendMessageW(s->hBar, PBM_SETRANGE32, 0, kProgressMax);
        SetTimer(hwnd, kTimerId, kTimerMs, nullptr);
        StartCurrent(s);
        Poll(s);
        return 0;
    }
    case WM_TIMER:
        if (s && wp == kTimerId) Poll(s);
        return 0;
    case WM_COMMAND:
        if (s && LOWORD(wp) == IDCANCEL) {
            EnableWindow(s->hBtn, FALSE);
            s->dl.Cancel();
        }
        return 0;
    case WM_CLOSE:
        if (s) {
            EnableWindow(s->hBtn, FALSE);
            s->dl.Cancel();
        }
        return 0;
    case WM_DESTROY:
        KillTimer(hwnd, kTimerId);
        return 0;
    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

bool RegisterOnce(HINSTANCE hInst) {
    WNDCLASSEXW wc{};
    if (GetClassInfoExW(hInst, kWndClass, &wc)) return true;
    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_PROGRESS_CLASS};
    InitCommonControlsEx(&icc);
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = DlWndProc;
    wc.hInstance = hInst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = reinterpret_cast<HBRUSH>(COLOR_BTNFACE + 1);
    wc.lpszClassName = kWndClass;
    return RegisterClassExW(&wc) != 0;
}

// 진행 창을 띄우고 끝날 때까지 메시지 루프(소유 창 비활성)
void RunProgress(HWND owner, DlState& st) {
    if (!RegisterOnce(st.hInst)) {
        Finish(&st, EnsureResult::Failed, L"window class");
        return;
    }
    RECT ro{};
    if (owner) GetWindowRect(owner, &ro);
    const int x = owner ? ro.left + ((ro.right - ro.left) - kWndW) / 2 : CW_USEDEFAULT;
    const int y = owner ? ro.top + ((ro.bottom - ro.top) - kWndH) / 2 : CW_USEDEFAULT;
    if (owner) EnableWindow(owner, FALSE);
    HWND w = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_TOPMOST, kWndClass, LoadStr(st.hInst, IDS_DL_TITLE).c_str(),
                             WS_POPUP | WS_CAPTION | WS_SYSMENU, x, y, kWndW, kWndH, owner, nullptr, st.hInst, &st);
    if (w == nullptr) {
        if (owner) EnableWindow(owner, TRUE);
        Finish(&st, EnsureResult::Failed, L"window");
        return;
    }
    ShowWindow(w, SW_SHOW);
    UpdateWindow(w);
    MSG msg;
    bool quit = false;
    while (!st.finished) {
        const BOOL r = GetMessageW(&msg, nullptr, 0, 0);
        if (r == 0 || r == -1) {      // 앱 종료 중: 취소하고 끝까지 기다린 뒤 WM_QUIT 다시 넣음
            quit = true;
            st.dl.Cancel();
            st.dl.Wait();
            Finish(&st, EnsureResult::Cancelled, LoadStr(st.hInst, IDS_DL_CANCELLED));
            break;
        }
        if (!IsDialogMessageW(w, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    if (owner) EnableWindow(owner, TRUE);
    DestroyWindow(w);
    if (owner) SetForegroundWindow(owner);
    if (quit) PostQuitMessage(0);
}
}  // namespace

EnsureResult EnsureModels(HWND owner, HINSTANCE hInst, const EngineConfig& cfg, std::wstring& message) {
    message.clear();
    const std::wstring root = ModelsRoot();
    const std::vector<const ModelEntry*> missing = MissingModels(root, cfg);
    if (missing.empty()) return EnsureResult::Ready;

    std::vector<ModelSource> table;
    std::wstring err;
    if (!ModelDownloader::LoadSources(ExeDir() + L"\\" + kSourcesFile, table, err)) {
        message = FormatV(LoadStr(hInst, IDS_DL_FAILED).c_str(), err.c_str());
        MessageBoxW(owner, message.c_str(), LoadStr(hInst, IDS_DL_TITLE).c_str(), MB_OK | MB_ICONERROR | MB_TOPMOST);
        return EnsureResult::Failed;
    }
    DlState st;
    st.hInst = hInst;
    st.root = root;
    std::wstring list, noSource;
    uint64_t approx = 0;
    for (const ModelEntry* e : missing) {
        const ModelSource* src = ModelDownloader::FindSource(table, e->name);
        if (src == nullptr || IsPlaceholder(*src)) {
            noSource += std::wstring(L"  - ") + e->label + L" (" + Utf8ToWide(e->name) + L")\n";
            continue;
        }
        st.sources.push_back(*src);
        st.labels.push_back(e->label);
        list += std::wstring(L"  - ") + e->label + L"  (" + FormatBytes(e->approxBytes) + L")\n";
        approx += e->approxBytes;
    }
    if (!noSource.empty()) {
        message = FormatV(LoadStr(hInst, IDS_DL_NOSOURCE).c_str(), noSource.c_str());
        MessageBoxW(owner, message.c_str(), LoadStr(hInst, IDS_DL_TITLE).c_str(), MB_OK | MB_ICONERROR | MB_TOPMOST);
        return EnsureResult::Failed;
    }
    ULARGE_INTEGER freeBytes{};
    std::wstring freeText = L"?";
    if (GetDiskFreeSpaceExW(ExeDir().c_str(), &freeBytes, nullptr, nullptr)) freeText = FormatBytes(freeBytes.QuadPart);
    const std::wstring ask = FormatV(LoadStr(hInst, IDS_DL_CONFIRM).c_str(), list.c_str(), FormatBytes(approx).c_str(),
                                    root.c_str(), freeText.c_str());
    if (MessageBoxW(owner, ask.c_str(), LoadStr(hInst, IDS_DL_TITLE).c_str(),
                    MB_YESNO | MB_ICONQUESTION | MB_TOPMOST) != IDYES) {
        message = LoadStr(hInst, IDS_DL_SKIPPED);
        return EnsureResult::Declined;
    }
    RunProgress(owner, st);
    message = st.message;
    if (st.result != EnsureResult::Ready) {
        MessageBoxW(owner, message.c_str(), LoadStr(hInst, IDS_DL_TITLE).c_str(),
                    MB_OK | (st.result == EnsureResult::Failed ? MB_ICONERROR : MB_ICONINFORMATION) | MB_TOPMOST);
    }
    return st.result;
}

}  // namespace pipeline
