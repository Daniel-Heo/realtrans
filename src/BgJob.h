#pragma once
#include <strsafe.h>
#include <windows.h>
#include <iostream>
#include <atomic>
#include <memory>
#include <string>
#include <mutex>
#include "NemoViewer.h"

// 전방 선언
class CDlgSummary;
class CDlgTrans;
class DeepLWorker;
namespace pipeline {
class SpeechPipeline;
struct PipelineItem;
struct PipelineSettings;
}

// 백그라운드 작업: 음성인식·번역 엔진(SpeechPipeline, 작업 스레드) 결과를 20ms 타이머에서 꺼내 화면에 표시하고,
// 요약 등 부수 작업을 BgProc 스레드에서 처리한다(TASK_12: Python 실행·파이프·pymsg.json 경로 제거).
class BgJob {
public:
    BgJob();
    ~BgJob();

    // 싱글톤 접근자
    static BgJob* GetInstance();

    // 백그라운드 작업 초기화 및 시작
    bool Initialize();

    // 텍스트와 번역 처리를 위한 타이머 실행
    void RunTimer();

    // 리소스 정리 및 중지(Shutdown 과 같음)
    void Cleanup();

    // 외부 포인터 및 참조 설정
    void SetSummaryDialog(CDlgSummary* pDlgSum);
    void SetTransDialog(CDlgTrans* pDlgTrans);
    void SetViewer(NemoViewer* pViewer);

    // 뮤텍스 보호로 공유 데이터 접근
    bool AddTextToBuffer(const std::string& text);
    std::string GetSrcText();
    int GetSrcSize();

    // 요약 실행
    void SetRunSummary(bool value) { m_runSummary = value; }
    void ResetSummaryTime();

    // 스레드 제어 플래그
    void RequestExit();
    bool IsExitRequested() const;

    // 스레드 시작 (요약 등 부수 작업 스레드)
    bool StartThreads();

    // ---- 음성인식·번역 엔진(SpeechPipeline) ----
    // 필요한 모델 확인(없으면 받기 창) → 작업 스레드 시작(엔진 로드는 작업 스레드에서)
    void StartPipeline(HWND owner);
    // 설정 저장 후 호출: 장치·정밀도(엔진 재로드), 입력 장치·음성 언어(스트림 재시작), 번역 언어·켜기, 환각 필터
    void ApplySettings(HWND owner);
    // 일시정지/재개: 캡처·VAD만 멈춘다(모델 유지)
    void SetPaused(bool paused);
    // 파일 번역 요청(UTF-8). 결과는 번역창(CDlgTrans)으로. 엔진이 없으면 false
    bool TranslateFile(const std::string& textUtf8, const std::string& tgtLang);
    // 종료: 파이프라인 정지(스레드 join) → 엔진 해제 → 부수 작업 스레드 종료
    void Shutdown();

private:
    // 개인 메서드
    void RunJobs();
    void OnTimer();
    // 표시 대기열(원문 순서 유지): DeepL 이 필요한 항목은 작업 스레드 결과가 올 때까지 그 뒤 항목과 함께 기다린다
    void EnqueueItem(const pipeline::PipelineItem& item);
    void TakeDeepLResults();
    void FlushShow();
    // deeplOut: DeepL 결과(요청 안 했으면 nullptr)
    void ShowItem(const pipeline::PipelineItem& item, const std::string* deeplOut);
    void ShowLine(const std::wstring& text);
    static pipeline::PipelineSettings SettingsFromJson();

    // 스레드 프로시저
    static DWORD WINAPI BgProc(LPVOID lpParam);
    static void CALLBACK TimerProc(HWND hWnd, UINT message, UINT_PTR idTimer, DWORD dwTime);

    // 스레드 핸들
    HANDLE m_hBgThread;

    // 스레드 제어 변수
    bool m_bBgThread;
    std::atomic<bool> m_isExit;   // UI·부수 스레드가 함께 읽고 씀

    // 공유 데이터
    std::string m_addText;
    std::string m_strSrc;
    std::atomic<bool> m_addFlag;

    // 요약 관련 변수
    time_t m_nSummaryTime;
    bool m_runSummary;

    // 외부 포인터
    CDlgSummary* m_pDlgSum;
    CDlgTrans* m_pDlgTrans;

    // 네모 에디터
    NemoViewer* m_pViewer;

    // 뮤텍스
    mutable std::mutex m_mtx;

    // 음성인식·번역 엔진
    std::unique_ptr<pipeline::SpeechPipeline> m_pipeline;
    std::unique_ptr<pipeline::PipelineSettings> m_applied;   // 작업 스레드에 넘긴 마지막 설정
    bool m_paused;
    UINT_PTR m_timerId;

    // DeepL 작업 스레드(처음 요청 때 생성)와 표시 대기열(UI 스레드 전용)
    struct ShowState;
    std::unique_ptr<DeepLWorker> m_deepl;
    std::unique_ptr<ShowState> m_show;

    // 클래스 인스턴스 (싱글톤 패턴용)
    static BgJob* s_instance;
};
