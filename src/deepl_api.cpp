#include <iostream>
#include <codecvt>
#include <chrono>
#include "deepl_api.h"
#include "openai_api.h"
#include "json.hpp"
#include "StrConvert.h"
//#include "CDlgSummary.h"

using json = nlohmann::json;
#pragma comment(lib, "winhttp.lib")

//extern CDlgSummary* DlgSum;

// 입력 문자열에서 특정 문자를 필터링하는 함수
std::string FilterString(const std::string& input) {
    std::string result;
    for (char ch : input) {
        if (ch != '\"' && ch != '\\' && ch != '\r' && ch != '\n') {
            result += ch;
        }
        else if (ch == '\n') {
            result += ' ';
        }
    }
    return result;
}

// dns_type → 호스트 이름
std::wstring DeepLHost(int dns_type) {
    if (dns_type == 1) return L"api-free.deepl.com";
    if (dns_type == 2) return L"api.deepl.com";
    return std::wstring();
}

// DeepL API를 사용하여 번역할 경우(동기, 기존 API)
//  결과는 가져오는데 내용이 없는 경우가 있다. 이것은 deepL에서 발생하는 문제로 보인다.
void RequestDeepL(const std::string& text, std::string& strOut, const std::string& lang, const std::string& api_key, const int dns_type) {
    RequestDeepLHost(text, strOut, lang, api_key, DeepLHost(dns_type), nullptr);
}

// ---- DeepLCancel ----
bool DeepLCancel::Attach(HINTERNET hRequest) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (cancelled_) return false;
    hRequest_ = hRequest;
    return true;
}

bool DeepLCancel::Detach() {
    std::lock_guard<std::mutex> lock(mtx_);
    const bool mine = (hRequest_ != nullptr);
    hRequest_ = nullptr;
    return mine;
}

void DeepLCancel::Cancel() {
    std::lock_guard<std::mutex> lock(mtx_);
    cancelled_ = true;
    if (hRequest_) {   // 대기 중인 동기 호출이 ERROR_WINHTTP_OPERATION_CANCELLED 로 돌아온다
        WinHttpCloseHandle(hRequest_);
        hRequest_ = nullptr;
    }
}

void DeepLCancel::Reset() {
    std::lock_guard<std::mutex> lock(mtx_);
    cancelled_ = false;
    hRequest_ = nullptr;
}

bool DeepLCancel::Cancelled() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return cancelled_;
}

namespace {
// WinHTTP 핸들 정리(한 곳). 요청 핸들은 취소로 이미 닫혔으면 다시 닫지 않는다
struct DeepLHandles {
    HINTERNET hSession = nullptr;
    HINTERNET hConnect = nullptr;
    HINTERNET hRequest = nullptr;
    DeepLCancel* cancel = nullptr;
    bool attached = false;
    ~DeepLHandles() {
        if (hRequest) {
            const bool mine = attached ? cancel->Detach() : true;
            if (mine) WinHttpCloseHandle(hRequest);
        }
        if (hConnect) WinHttpCloseHandle(hConnect);
        if (hSession) WinHttpCloseHandle(hSession);
    }
};

bool IsCancelled(const DeepLCancel* cancel) { return cancel && cancel->Cancelled(); }
}  // namespace

void RequestDeepLHost(const std::string& text, std::string& strOut, const std::string& lang, const std::string& api_key,
                      const std::wstring& host, DeepLCancel* cancel) {
    strOut.clear();
    if (host.empty()) return;
    DeepLHandles h;
    h.cancel = cancel;

    // WinHTTP 세션 초기화
    h.hSession = WinHttpOpen(L"A WinHTTP Example Program/1.0",
        WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
        WINHTTP_NO_PROXY_NAME,
        WINHTTP_NO_PROXY_BYPASS,
        0);
    if (!h.hSession) return;

    // HTTP/2 사용 설정(실패해도 HTTP/1.1 로 진행)
    DWORD dwHttp2Option = WINHTTP_PROTOCOL_FLAG_HTTP2;
    WinHttpSetOption(h.hSession, WINHTTP_OPTION_ENABLE_HTTP_PROTOCOL, &dwHttp2Option, sizeof(dwHttp2Option));

    // 연결 핸들 생성
    h.hConnect = WinHttpConnect(h.hSession, host.c_str(), INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!h.hConnect) return;

    // 요청 핸들 생성
    h.hRequest = WinHttpOpenRequest(h.hConnect, L"POST",
        L"/v2/translate",
        NULL, WINHTTP_NO_REFERER,
        WINHTTP_DEFAULT_ACCEPT_TYPES,
        WINHTTP_FLAG_SECURE);
    if (!h.hRequest) return;
    if (cancel) {
        if (!cancel->Attach(h.hRequest)) return;   // 이미 취소됨
        h.attached = true;
    }

    // 필요한 헤더 추가
    std::wstring headers = L"Content-Type: application/json\r\n";
    headers += L"Authorization: DeepL-Auth-Key ";
    headers += StringToWString(api_key);
    std::string postData = "{\"target_lang\": \"";
    postData += lang;
    postData += "\",\"text\": [\"" + FilterString(text) + "\"]}";

    BOOL bResults = WinHttpSendRequest(h.hRequest,
        headers.c_str(), static_cast<DWORD>(-1),
        (LPVOID)postData.c_str(), static_cast<DWORD>(postData.size()),
        static_cast<DWORD>(postData.size()),
        0);

    // 응답 받기
    if (!bResults || IsCancelled(cancel)) return;
    bResults = WinHttpReceiveResponse(h.hRequest, NULL);
    if (!bResults || IsCancelled(cancel)) return;

    // 상태 코드
    DWORD dwSize = sizeof(DWORD);
    DWORD dwStatusCode = 0;
    bResults = WinHttpQueryHeaders(h.hRequest,
        WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        NULL,
        &dwStatusCode,
        &dwSize,
        WINHTTP_NO_HEADER_INDEX);
    if (!bResults) return;

    // 응답 내용 읽기
    std::string response;
    std::string chunk;
    do {
        dwSize = 0;
        if (IsCancelled(cancel) || !WinHttpQueryDataAvailable(h.hRequest, &dwSize)) break;
        if (dwSize == 0) break;
        chunk.assign(dwSize, '\0');
        DWORD dwDownloaded = 0;
        if (!WinHttpReadData(h.hRequest, &chunk[0], dwSize, &dwDownloaded)) break;
        response.append(chunk.data(), dwDownloaded);
    } while (dwSize > 0);
    if (IsCancelled(cancel)) return;

    json j = json::parse(response);
    if (dwStatusCode == 200)
    {
        if (j.contains("translations")) {
            //{"translations": [{"detected_source_language":"EN", "text" : "결과"}] }
            j["translations"][0]["text"].get_to(strOut);
        }
        else {
            // {"message":"Value for 'target_lang' not supported."}
            j["message"].get_to(strOut);
        }
    }
    else
    {
        if (j.contains("message"))
            j["message"].get_to(strOut);
        else strOut = "Unknown error code:" + std::to_string(dwStatusCode);
    }
}

// ---- DeepLWorker ----
DeepLWorker::~DeepLWorker() {
    Stop();
}

uint64_t DeepLWorker::Submit(DeepLJob job) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (stop_) return 0;
    if (!th_.joinable()) th_ = std::thread(&DeepLWorker::ThreadMain, this);   // 처음 쓸 때 시작
    job.id = nextId_++;
    const uint64_t id = job.id;
    jobs_.push_back(std::move(job));
    cv_.notify_one();
    return id;
}

bool DeepLWorker::PopDone(DeepLDone& out) {
    std::lock_guard<std::mutex> lock(mtx_);
    if (done_.empty()) return false;
    out = std::move(done_.front());
    done_.pop_front();
    return true;
}

size_t DeepLWorker::Pending() const {
    std::lock_guard<std::mutex> lock(mtx_);
    return jobs_.size() + running_;
}

double DeepLWorker::Stop() {
    const auto t0 = std::chrono::steady_clock::now();
    {
        std::lock_guard<std::mutex> lock(mtx_);
        stop_ = true;
        jobs_.clear();
    }
    cancel_.Cancel();   // stop_ 다음에: 작업 스레드는 mtx_ 안에서 Reset 하므로 이 취소가 지워지지 않는다
    cv_.notify_all();
    if (th_.joinable()) th_.join();
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

void DeepLWorker::ThreadMain() {
    for (;;) {
        DeepLJob job;
        {
            std::unique_lock<std::mutex> lock(mtx_);
            while (!stop_ && jobs_.empty()) cv_.wait(lock);
            if (stop_) return;
            job = std::move(jobs_.front());
            jobs_.pop_front();
            running_ = 1;
            cancel_.Reset();
        }
        DeepLDone done;
        done.id = job.id;
        const auto t0 = std::chrono::steady_clock::now();
        try {   // 스레드 밖으로 예외를 내보내지 않는다(응답이 JSON 이 아니면 parse 예외)
            RequestDeepLHost(job.text, done.text, job.lang, job.apiKey, job.host, &cancel_);
        } catch (const std::exception& e) {
            done.text.clear();
            done.err = e.what();
        } catch (...) {
            done.text.clear();
            done.err = "unknown exception";
        }
        done.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
        std::lock_guard<std::mutex> lock(mtx_);
        running_ = 0;
        if (stop_) return;
        done_.push_back(std::move(done));
    }
}

/*
int main()
{
    // DeepL API
    std::string apiKey = "xx";
    std::string textToTranslate = "Hello, world!";
    std::string targetLanguage = "KO"; // 한국어로 번역
    std::string strOut;
    RequestDeepL(textToTranslate, strOut, targetLanguage, apiKey);
}
*/