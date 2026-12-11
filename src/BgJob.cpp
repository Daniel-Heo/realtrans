#include "BgJob.h"
#include "CDlgSummary.h"
#include "CDlgTrans.h"
#include "StrConvert.h"
#include "deepl_api.h"
#include "json.hpp"
#include "Util.h"
#include "resource.h"
#include "pipeline/SpeechPipeline.h"
#include "pipeline/ModelDownloadDlg.h"
#include <chrono>
#include <deque>

using json = nlohmann::json;

// 싱글톤 인스턴스 초기화
BgJob* BgJob::s_instance = nullptr;
extern json settings;

namespace {
constexpr UINT kTimerElapseMs = 20;          // 결과 표시 타이머(기존 값)
constexpr DWORD kBgSleepMs = 100;            // 부수 작업 주기(기존 값)
constexpr DWORD kBgThreadJoinMs = 500;
constexpr int kSecondsPerMinute = 60;
constexpr int kMaxItemsPerTick = 32;         // 타이머 한 번에 표시할 최대 항목
constexpr wchar_t kStatusPrefix[] = L"# ";   // 상태 줄 표시(기존 runTransWin.py '#' 줄과 같은 자리)
constexpr wchar_t kSourcePrefix[] = L"- ";   // 원문 줄 표시(기존 '-' 줄)
constexpr char kAutoLang[] = "auto";

// 설정 읽기(타이머·부수 스레드용): 키가 없거나 형이 다르면 기본값. operator[] 와 달리 키를 넣지 않고 던지지 않는다.
bool SettingBool(const char* key, bool def) {
    const auto it = settings.find(key);
    return (it != settings.end() && it->is_boolean()) ? it->get<bool>() : def;
}

int SettingInt(const char* key, int def) {
    const auto it = settings.find(key);
    return (it != settings.end() && it->is_number_integer()) ? it->get<int>() : def;
}

std::string SettingStr(const char* key, const char* def) {
    const auto it = settings.find(key);
    return (it != settings.end() && it->is_string()) ? it->get<std::string>() : std::string(def);
}

std::wstring LoadStr(UINT id) {
    const wchar_t* p = nullptr;
    const int n = LoadStringW(GetModuleHandle(nullptr), id, reinterpret_cast<LPWSTR>(&p), 0);
    return n > 0 ? std::wstring(p, static_cast<size_t>(n)) : std::wstring();
}
}

// 표시 대기열(UI 스레드 전용)
struct BgJob::ShowState {
    struct Pending {
        pipeline::PipelineItem item;
        uint64_t deeplId = 0;     // 0 = DeepL 요청 안 함
        bool ready = true;        // 표시해도 되는가(DeepL 결과 도착 또는 요청 없음)
        std::string deepl;        // DeepL 결과
    };
    std::deque<Pending> q;
    std::chrono::steady_clock::time_point lastTick;
    bool hasLastTick = false;
    double maxGapMsWhileDeepL = 0.0;   // DeepL 요청 중 표시 타이머 최대 간격(진단)
    long long deeplRequests = 0;
};

BgJob::BgJob()
    : m_hBgThread(NULL)
    , m_bBgThread(false)
    , m_isExit(false)
    , m_addFlag(false)
    , m_nSummaryTime(0)
    , m_runSummary(false)
    , m_pDlgSum(nullptr)
    , m_pDlgTrans(nullptr)
    , m_pViewer(nullptr)
    , m_paused(false)
    , m_timerId(0)
    , m_show(new ShowState())
{
}

BgJob::~BgJob() {
    Cleanup();
}

// 싱글톤 접근자
BgJob* BgJob::GetInstance() {
    if (s_instance == nullptr) {
        s_instance = new BgJob();
    }
    return s_instance;
}

bool BgJob::Initialize() {
    return true;
}

void BgJob::RunTimer() {
    // 타이머 설정
    m_timerId = SetTimer(NULL, 1, kTimerElapseMs, TimerProc);
    if (m_timerId == 0) {
        AppLog(L"타이머 설정 실패");
    }
}

void BgJob::Cleanup() {
    Shutdown();
}

void BgJob::Shutdown() {
    // 종료 플래그 설정
    m_isExit = true;
    if (m_timerId != 0) {
        KillTimer(NULL, m_timerId);
        m_timerId = 0;
    }

    // DeepL 작업 스레드 정지(진행 중 요청은 핸들 닫기로 깨움 → join). 대기 중 표시 항목은 버린다(종료 중)
    if (m_deepl) {
        const double ms = m_deepl->Stop();
        AppLog(L"DeepL 정지 완료(join), " + std::to_wstring(static_cast<long long>(ms)) + L" ms, 요청 " +
               std::to_wstring(m_show->deeplRequests) + L"건, 요청 중 표시 타이머 최대 간격 " +
               std::to_wstring(static_cast<long long>(m_show->maxGapMsWhileDeepL)) + L" ms");
        m_deepl.reset();
    }
    if (m_show) m_show->q.clear();

    // 파이프라인 정지(정지 요청으로 대기 중인 인식·번역을 깨움 → 작업 스레드 join → 엔진 해제). 분리하지 않는다.
    if (m_pipeline) {
        const double ms = m_pipeline->Stop();
        AppLog(L"엔진 정지 완료(join), " + std::to_wstring(static_cast<long long>(ms)) + L" ms");
        m_pipeline.reset();
    }

    // 부수 작업 스레드 종료 대기
    if (m_hBgThread != NULL) {
        WaitForSingleObject(m_hBgThread, kBgThreadJoinMs);
        CloseHandle(m_hBgThread);
        m_hBgThread = NULL;
    }
}

void BgJob::SetSummaryDialog(CDlgSummary* pDlgSum) {
    m_pDlgSum = pDlgSum;
}

void BgJob::SetTransDialog(CDlgTrans* pDlgTrans) {
    m_pDlgTrans = pDlgTrans;
}

void BgJob::SetViewer(NemoViewer* pViewer) {
    m_pViewer = pViewer;
}

bool BgJob::AddTextToBuffer(const std::string& text) {
    std::lock_guard<std::mutex> lock(m_mtx);
    m_addText += text;
    m_addFlag = true;
    return true;
}

std::string BgJob::GetSrcText() {
    std::lock_guard<std::mutex> lock(m_mtx);
    std::string tmp = m_strSrc;
    m_strSrc.clear();
    return tmp;
}

int BgJob::GetSrcSize() {
    std::lock_guard<std::mutex> lock(m_mtx);
    return static_cast<int>(m_strSrc.size());
}

void BgJob::ResetSummaryTime() {
    m_nSummaryTime = 0;
}

void BgJob::RequestExit() {
    m_isExit = true;
}

bool BgJob::IsExitRequested() const {
    return m_isExit;
}

// 설정(json) → 파이프라인 설정. 키는 CSettings::DefaultJson / 변환(MigrateSettings)과 같다.
pipeline::PipelineSettings BgJob::SettingsFromJson() {
    pipeline::PipelineSettings s;
    if (settings.is_null()) return s;
    s.engine.device = settings.value("asr_device", "cuda") == "cpu" ? pipeline::Device::Cpu : pipeline::Device::Cuda;
    s.input = settings.value("input_dev", "speaker") == "mic" ? pipeline::Input::Microphone : pipeline::Input::Speaker;
    const std::string voice = settings.value("cb_voice_lang", kAutoLang);
    s.srcLang = voice == kAutoLang ? std::string() : voice;
    s.tgtLang = settings.value("ck_pctrans", true) ? settings.value("cb_pctrans_lang", "ko") : std::string();
    s.halluFilter = settings.value("hallu_filter", true);
    return s;
}

void BgJob::StartPipeline(HWND owner) {
    pipeline::PipelineSettings s = SettingsFromJson();
    std::wstring msg;
    const pipeline::EnsureResult r = pipeline::EnsureModels(owner, GetModuleHandle(nullptr), s.engine, msg);
    if (r != pipeline::EnsureResult::Ready) {
        ShowLine(kStatusPrefix + (msg.empty() ? LoadStr(IDS_DL_SKIPPED) : msg));
        AppLog(L"엔진 시작 안 함(모델 없음): " + msg);
        return;
    }
    if (!m_pipeline) m_pipeline = std::make_unique<pipeline::SpeechPipeline>();
    m_pipeline->SetPaused(m_paused);
    m_pipeline->Start(s);
    m_applied = std::make_unique<pipeline::PipelineSettings>(s);
    AppLog(L"엔진 시작 요청: " + Utf8ToWide(std::string(pipeline::DeviceName(s.engine.device)) + ", int4"));
}

void BgJob::ApplySettings(HWND owner) {
    if (!m_pipeline || !m_applied) {   // 아직 시작 못 했으면(모델 없음 등) 다시 시도
        StartPipeline(owner);
        return;
    }
    pipeline::PipelineSettings s = SettingsFromJson();
    if (!pipeline::SameEngine(s.engine, m_applied->engine)) {
        std::wstring msg;
        if (pipeline::EnsureModels(owner, GetModuleHandle(nullptr), s.engine, msg) != pipeline::EnsureResult::Ready) {
            ShowLine(kStatusPrefix + (msg.empty() ? LoadStr(IDS_DL_SKIPPED) : msg));
            AppLog(L"장치·정밀도 변경 보류(모델 없음): " + msg);
            s.engine = m_applied->engine;   // 엔진은 그대로, 나머지 설정만 반영
        }
    }
    m_pipeline->Apply(s);
    *m_applied = s;
}

void BgJob::SetPaused(bool paused) {
    m_paused = paused;
    if (m_pipeline) m_pipeline->SetPaused(paused);
}

bool BgJob::TranslateFile(const std::string& textUtf8, const std::string& tgtLang) {
    if (!m_pipeline) return false;
    m_pipeline->TranslateFile(textUtf8, tgtLang);
    return true;
}

void BgJob::ShowLine(const std::wstring& text) {
    if (m_pViewer && !text.empty()) m_pViewer->AddText(text.c_str());
}

// 파이프라인 항목을 표시 대기열에 넣는다. DeepL 을 쓰면 요청을 작업 스레드에 넘기고(설정은 여기서 값 복사) 결과를 기다린다
void BgJob::EnqueueItem(const pipeline::PipelineItem& it) {
    if (it.kind == pipeline::ItemKind::FileProgress || it.kind == pipeline::ItemKind::FileDone) {
        ShowItem(it, nullptr);   // 번역창 전용(자막 줄 순서와 무관)
        return;
    }
    ShowState::Pending p;
    p.item = it;
    if (it.kind == pipeline::ItemKind::Speech && SettingBool("ck_apitrans", false)) {
        // API 번역: 0 DeepL, 1 DeepL Pro
        const int api = SettingInt("cb_trans_api", -1);
        if (api == 0 || api == 1) {
            if (!m_deepl) m_deepl.reset(new DeepLWorker());
            DeepLJob job;
            job.text = it.src;
            job.lang = SettingStr("cb_apitrans_lang", "KO");
            job.apiKey = SettingStr("ed_trans_api_key", "");
            job.host = DeepLHost(api + 1);
            p.deeplId = m_deepl->Submit(std::move(job));
            p.ready = (p.deeplId == 0);
            if (p.deeplId != 0) ++m_show->deeplRequests;
        }
    }
    m_show->q.push_back(std::move(p));
}

// DeepL 결과를 대기열의 해당 항목에 붙인다(결과는 제출 순서대로 온다)
void BgJob::TakeDeepLResults() {
    if (!m_deepl) return;
    DeepLDone d;
    while (m_deepl->PopDone(d)) {
        if (!d.err.empty()) AppLog(L"[DeepL] 요청 실패: " + Utf8ToWide(d.err));
        for (ShowState::Pending& p : m_show->q) {
            if (p.deeplId != d.id) continue;
            p.deepl = std::move(d.text);
            p.ready = true;
            break;
        }
    }
}

// 대기열 앞에서부터 준비된 항목만 표시(앞 항목이 DeepL 을 기다리면 뒤 항목도 기다린다 → 원문 순서 유지)
void BgJob::FlushShow() {
    while (!m_show->q.empty() && m_show->q.front().ready) {
        ShowState::Pending p = std::move(m_show->q.front());
        m_show->q.pop_front();   // 표시 중 예외가 나도 같은 항목을 되풀이하지 않게 먼저 뺀다
        ShowItem(p.item, p.deeplId != 0 ? &p.deepl : nullptr);
    }
}

// 결과 항목 표시: 기존 표시 경로(원문 표시 옵션, DeepL, PC 번역 표시, 요약용 원문 누적)와 같다
void BgJob::ShowItem(const pipeline::PipelineItem& it, const std::string* deeplOut) {
    switch (it.kind) {
    case pipeline::ItemKind::Status:
        ShowLine(kStatusPrefix + Utf8ToWide(it.text));
        AppLog(L"[상태] " + Utf8ToWide(it.text));
        break;
    case pipeline::ItemKind::Error:
        ShowLine(kStatusPrefix + Utf8ToWide(it.text));
        AppLog(L"[오류] " + Utf8ToWide(it.text));
        break;
    case pipeline::ItemKind::Speech:
    {
        AppLog(L"[음성] " + Utf8ToWide(it.lang) + L": " + Utf8ToWide(it.src) +
               (it.trans.empty() ? std::wstring() : L" → " + Utf8ToWide(it.trans)));
        if (SettingBool("ck_orgin_subtext", false)) {
            ShowLine(kSourcePrefix + Utf8ToWide(it.src));
        }
        if (deeplOut) {   // DeepL 결과(작업 스레드, EnqueueItem 에서 요청)
            ShowLine(StringToWCHAR(*deeplOut));
        }
        if (SettingBool("ck_pctrans", true) && !it.trans.empty()) {
            ShowLine(Utf8ToWide(it.trans));
        }
        std::lock_guard<std::mutex> lock(m_mtx);
        if (!m_strSrc.empty()) m_strSrc += "\n";
        m_strSrc += it.src;
        break;
    }
    case pipeline::ItemKind::FileProgress:
        AppLog(L"[파일 번역] " + std::to_wstring(it.percent) + L"%");
        if (m_pDlgTrans != NULL && m_pDlgTrans->isTrans == TRUE) {
            m_pDlgTrans->ProgressBar(it.percent);
        }
        break;
    case pipeline::ItemKind::FileDone:
        AppLog(L"[파일 번역] 완료, 결과 " + std::to_wstring(Utf8ToWide(it.text).size()) + L"자");
        if (m_pDlgTrans != NULL) {
            m_pDlgTrans->SetTransResult(it.text);
            m_pDlgTrans->ProgressBar(100);
        }
        break;
    }
}

// static 타이머 프로시저(UI 스레드): 파이프라인 결과 큐를 꺼내 표시
void CALLBACK BgJob::TimerProc(HWND hWnd, UINT message, UINT_PTR idTimer, DWORD dwTime)
{
    BgJob* pInstance = BgJob::GetInstance();
    if (pInstance->IsExitRequested()) return;
    try {   // Win32 콜백 밖으로 C++ 예외를 내보내지 않는다
        pInstance->OnTimer();
    } catch (const std::exception& e) {
        AppLog(L"[오류] 표시 타이머 예외: " + Utf8ToWide(e.what()));
    } catch (...) {
        AppLog(L"[오류] 표시 타이머 예외(알 수 없음)");
    }
}

void BgJob::OnTimer() {
    if (m_addFlag) {
        std::string readBuf;
        {
            std::lock_guard<std::mutex> lock(m_mtx);
            readBuf = m_addText;
            m_addText.clear();
            m_addFlag = false;
        }
        readBuf = Trim(readBuf);
        if (!readBuf.empty()) ShowLine(Utf8ToWide(readBuf));
    }

    // 진단: DeepL 요청이 걸려 있는 동안 타이머 간격 최대값(UI 스레드가 막히지 않는지)
    const auto now = std::chrono::steady_clock::now();
    if (m_show->hasLastTick && m_deepl && m_deepl->Pending() > 0) {
        const double gap = std::chrono::duration<double, std::milli>(now - m_show->lastTick).count();
        if (gap > m_show->maxGapMsWhileDeepL) m_show->maxGapMsWhileDeepL = gap;
    }
    m_show->lastTick = now;
    m_show->hasLastTick = true;

    if (m_pipeline) {
        pipeline::PipelineItem item;
        for (int i = 0; i < kMaxItemsPerTick && m_pipeline->Pop(item); ++i) {
            EnqueueItem(item);
        }
    }
    TakeDeepLResults();
    FlushShow();
}

void BgJob::RunJobs() {
    if (m_isExit) return;

    // 자동요약 처리
    if (!settings.is_null() && SettingBool("ck_summary", false)) {
        time_t now = time(0);
        const time_t period = static_cast<time_t>(SettingInt("cb_summary_min", 1)) * kSecondsPerMinute;
        // 초기 요약시간 설정
        if (m_nSummaryTime == 0) m_nSummaryTime = now + period;

        if (m_nSummaryTime < now) {
            // 요약창의 요약버튼 클릭이벤트 발생
            m_nSummaryTime = now + period;
            m_runSummary = true;
        }
    }

    // 요약 실행
    if (m_runSummary == true && m_pDlgSum && GetSrcSize() > 0) {
        std::string src = GetSrcText();
        m_pDlgSum->BgSummary(src);
        m_runSummary = false;
    }
}

bool BgJob::StartThreads() {
    // 부수 작업 스레드 생성
    if (!m_bBgThread) {
        DWORD bgthreadId = 0;
        m_hBgThread = CreateThread(
            NULL,         // 기본 보안 속성
            0,            // 기본 스택 크기
            BgProc,       // 스레드 함수
            this,         // 스레드 함수에 전달될 파라미터 (this 포인터)
            0,            // 생성 옵션: 스레드 즉시 실행
            &bgthreadId); // 스레드 ID

        if (m_hBgThread == NULL) {
            AppLog(L"백그라운드 스레드 생성 실패");
            return false;
        }
        m_bBgThread = true;
    }

    return true;
}

// 부수 작업(요약 API 통신 등)
DWORD WINAPI BgJob::BgProc(LPVOID lpParam)
{
    BgJob* pThis = static_cast<BgJob*>(lpParam);

    while (1) {
        // Background Job 처리(예외는 스레드 밖으로 내보내지 않음)
        try {
            pThis->RunJobs();
        } catch (const std::exception& e) {
            AppLog(L"[오류] 부수 작업 예외: " + Utf8ToWide(e.what()));
        } catch (...) {
            AppLog(L"[오류] 부수 작업 예외(알 수 없음)");
        }

        Sleep(kBgSleepMs);
        if (pThis->m_isExit) break;
    }

    return 0;
}
