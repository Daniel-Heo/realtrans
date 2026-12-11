// SpeechPipeline.h — 음성인식(CohereAsr 스트림) → 환각 필터 → 번역(HyMtTranslator) → 결과 큐 (설계서 §1·§2, TASK_12)
// 작업 스레드 1개가 엔진 로드·재로드, 스트림 시작/정지, 구간 번역, 파일 번역을 모두 맡는다(UI 스레드에서 번역하지 않음).
// UI 는 명령 함수(Apply·SetPaused·TranslateFile)를 부르고, 타이머에서 Pop 으로 결과를 꺼낸다. 문자열은 모두 UTF-8.
// - 장치·음성인식 정밀도 변경: 앱 재시작 없이 엔진만 다시 불러온다(그동안 상태 항목).
// - 일시정지: 캡처·VAD만 멈춘다(StopStream). 모델은 그대로, 재개 때 VAD 상태는 새로 시작.
// - 파일 번역: 그동안 음성인식 정지, 진행률 = 끝난 조각 수 / 전체 조각 수.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "ModelCatalog.h"

namespace asr {
class OrtRuntime;
class CohereAsr;
struct AsrSegment;
}
namespace mt {
class HyMtTranslator;
}
class HalluFilter;

namespace pipeline {

enum class Input { Speaker, Microphone };

struct PipelineSettings {
    EngineConfig engine;
    Input input = Input::Speaker;
    std::string srcLang;        // 음성 언어 코드("ko" …), 빈 문자열 = 자동
    std::string tgtLang;        // 번역 목표 언어 코드, 빈 문자열 = 번역 안 함
    bool halluFilter = true;    // 설계서 §2.4
};

enum class ItemKind { Status, Error, Speech, FileProgress, FileDone };

struct PipelineItem {
    ItemKind kind = ItemKind::Status;
    std::string text;           // Status·Error: 문구, FileDone: 번역문 전체
    std::string src;            // Speech: 원문
    std::string lang;           // Speech: 원문 언어 코드
    std::string trans;          // Speech: 번역문(번역 안 했으면 빈 문자열)
    int percent = 0;            // FileProgress·FileDone
    uint64_t job = 0;           // FileProgress·FileDone: TranslateFile 반환값
};

struct PipelineCounters {       // 진단용 누계
    int64_t segments = 0;       // 받은 인식 구간
    int64_t filtered = 0;       // 환각 필터로 버림
    int64_t tooShort = 0;       // 1글자 이하라 버림
    int64_t translated = 0;     // 번역한 구간
    int64_t loads = 0;          // 엔진 로드 횟수(성공)
};

class SpeechPipeline {
public:
    SpeechPipeline();
    ~SpeechPipeline();          // Stop()
    SpeechPipeline(const SpeechPipeline&) = delete;
    SpeechPipeline& operator=(const SpeechPipeline&) = delete;

    // 작업 스레드 시작(엔진 로드는 스레드 안에서). 이미 실행 중이면 Apply 와 같다.
    void Start(const PipelineSettings& s);
    // 정지 요청(대기 중인 구간·번역·파일 번역을 깨워 멈춤) → 작업 스레드 join → 엔진 해제. 분리(detach)하지 않는다.
    // 엔진 로드 단계(세션 생성)는 끊을 수 없어 그 단계가 끝날 때까지 기다린다. 반환: 걸린 ms.
    double Stop();
    bool IsRunning() const { return th_.joinable(); }

    void Apply(const PipelineSettings& s);
    void SetPaused(bool paused);
    // 파일 번역 요청. tgtLang: 언어 코드. 반환: 작업 번호(결과 항목의 job)
    uint64_t TranslateFile(const std::string& textUtf8, const std::string& tgtLang);

    bool Pop(PipelineItem& out);
    PipelineCounters Counters() const;

private:
    struct FileJob {
        uint64_t id = 0;
        std::string text;
        std::string tgtLang;
    };
    struct HasCommand {
        const SpeechPipeline* p;
        bool operator()() const;
    };

    void ThreadMain();
    void SyncEngine(const EngineConfig& want, bool retry);
    bool LoadEngine(const EngineConfig& cfg, std::string& err);
    void UnloadEngine();
    void SyncStream(bool wantStream, bool retry, const PipelineSettings& want);
    void StopStream();
    void RunOnce();
    void SyncFilter(bool enabled, bool retry);
    void HandleSegment(asr::AsrSegment& seg, const std::string& tgtLang);
    void RunFileJob(const FileJob& job);
    bool StopRequested() const;

    void Push(PipelineItem&& item);
    void PushText(ItemKind kind, const std::string& text);

    // 명령(UI 스레드 ↔ 작업 스레드)
    mutable std::mutex m_;
    std::condition_variable cv_;
    PipelineSettings want_;
    bool paused_ = false;
    bool stop_ = false;
    bool dirty_ = false;
    std::deque<FileJob> jobs_;
    uint64_t nextJob_ = 1;

    // 결과 큐
    mutable std::mutex outM_;
    std::deque<PipelineItem> out_;

    std::thread th_;
    std::atomic<bool> cancel_{false};   // Stop 이 세움: 인식·번역이 토큰 단위로 확인(엔진에 포인터로 넘김)

    // 작업 스레드 전용
    std::unique_ptr<asr::OrtRuntime> rt_;
    std::unique_ptr<asr::CohereAsr> asr_;
    std::unique_ptr<mt::HyMtTranslator> mt_;
    std::unique_ptr<HalluFilter> filter_;
    bool filterErrShown_ = false;   // 필터 로드 실패를 이미 알림(다시 시도할 때 초기화)
    bool loaded_ = false;
    bool loadFailed_ = false;
    bool genAiUsed_ = false;
    EngineConfig loadedCfg_;
    EngineConfig failedCfg_;
    bool streaming_ = false;
    bool streamFailed_ = false;
    Input streamInput_ = Input::Speaker;
    std::string streamSrc_;

    mutable std::mutex cntM_;
    PipelineCounters cnt_;
};

}  // namespace pipeline
