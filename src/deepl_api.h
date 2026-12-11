#pragma once
#include <windows.h>
#include <winhttp.h>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

// 동기 호출(기존 API). dns_type 1 = api-free.deepl.com, 2 = api.deepl.com. 실패면 strOut 비움(응답이 JSON 이 아니면 예외)
void RequestDeepL(const std::string& text, std::string& strOut, const std::string& lang, const std::string& api_key, const int dns_type);

// dns_type → 호스트 이름(1 free, 2 pro, 그 밖은 빈 문자열)
std::wstring DeepLHost(int dns_type);

// 진행 중인 동기 WinHTTP 요청을 다른 스레드에서 끊는다: 요청 핸들을 닫으면 대기 중인 Send/Receive/Read 가 실패로 돌아온다.
class DeepLCancel {
public:
    // 요청 스레드: 핸들 등록. 이미 취소됐으면 false(등록 안 함)
    bool Attach(HINTERNET hRequest);
    // 요청 스레드: 등록 해제. 핸들이 아직 내 것이면 true(호출자가 닫음), 취소로 이미 닫혔으면 false
    bool Detach();
    // 다른 스레드: 취소 표시 + 등록된 핸들 닫기
    void Cancel();
    // 새 요청 전 초기화(취소 표시 지움)
    void Reset();
    bool Cancelled() const;

private:
    mutable std::mutex mtx_;
    HINTERNET hRequest_ = nullptr;
    bool cancelled_ = false;
};

// host 로 요청(빈 host 면 실패). cancel 이 있으면 Cancel() 로 깨울 수 있다. 수신 타임아웃 등은 WinHTTP 기본값(기존과 같음)
void RequestDeepLHost(const std::string& text, std::string& strOut, const std::string& lang, const std::string& api_key,
                      const std::wstring& host, DeepLCancel* cancel);

// DeepL 요청 한 건
struct DeepLJob {
    uint64_t id = 0;
    std::string text;
    std::string lang;
    std::string apiKey;
    std::wstring host;
};

// DeepL 결과 한 건(제출 순서대로 나온다)
struct DeepLDone {
    uint64_t id = 0;
    std::string text;   // 번역 또는 DeepL 오류 메시지(기존 표시와 같음). 실패면 빈 문자열
    std::string err;    // 예외 메시지(로그용)
    double ms = 0.0;    // 요청 소요 시간
};

// DeepL 작업 스레드 1개: Submit 은 큐에 넣기만 하고 바로 돌아온다(UI 스레드용). 결과는 PopDone 으로 꺼낸다.
// Stop: 대기 요청 버림 → 진행 중 요청 핸들 닫아 깨움 → join(분리하지 않음).
class DeepLWorker {
public:
    DeepLWorker() = default;
    ~DeepLWorker();
    DeepLWorker(const DeepLWorker&) = delete;
    DeepLWorker& operator=(const DeepLWorker&) = delete;

    // job.id 는 무시하고 새 번호를 매겨 반환. 정지 후면 0
    uint64_t Submit(DeepLJob job);
    bool PopDone(DeepLDone& out);
    size_t Pending() const;   // 대기 + 진행 중
    // 반환: 정지에 걸린 ms
    double Stop();

private:
    void ThreadMain();

    mutable std::mutex mtx_;
    std::condition_variable cv_;
    std::deque<DeepLJob> jobs_;
    std::deque<DeepLDone> done_;
    std::thread th_;
    DeepLCancel cancel_;
    uint64_t nextId_ = 1;
    size_t running_ = 0;
    bool stop_ = false;
};
