#include "ModelDownloader.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>
#include <bcrypt.h>

#include <cstdio>
#include <fstream>
#include <iterator>

#include "../pipeline/FaultInject.h"
#include "../pipeline/TextConv.h"
#include "../tokenizer/json.hpp"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace {
const wchar_t kUserAgent[] = L"realtrans-model-downloader/1.0";
const wchar_t kHfHost[] = L"https://huggingface.co";
const wchar_t kOkFileName[] = L"ok";
const wchar_t kPartSuffix[] = L".part";
constexpr int kResolveTimeoutMs = 30000;
constexpr int kConnectTimeoutMs = 30000;
constexpr int kSendTimeoutMs = 30000;
constexpr int kReceiveTimeoutMs = 60000;   // 읽기 제한 시간(취소는 요청 핸들을 닫아 즉시 깨운다)
constexpr DWORD kReadChunk = 1u << 20;      // 1 MiB
constexpr DWORD kHashChunk = 4u << 20;      // 4 MiB
constexpr int kMaxAttempts = 5;             // 한 파일 연결 끊김 시 이어받기 재시도 횟수
constexpr DWORD kRetryWaitMs = 2000;
constexpr int kMaxListPages = 100;          // tree API 페이지 한도
constexpr uint64_t kMiB = 1024ull * 1024ull;

// ---------- 문자열 ----------
using textconv::Utf8ToWide;

// URL 경로 인코딩('/'는 유지)
std::string PercentEncodePath(const std::string& s) {
    static const char kHex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(s.size() * 3);
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        const bool keep = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                          c == '-' || c == '.' || c == '_' || c == '~' || c == '/';
        if (keep) {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0xF]);
        }
    }
    return out;
}

std::wstring FormatW(const wchar_t* fmt, ...) {
    wchar_t buf[1024];
    va_list ap;
    va_start(ap, fmt);
    _vsnwprintf_s(buf, _countof(buf), _TRUNCATE, fmt, ap);
    va_end(ap);
    return buf;
}

std::string ToHex(const unsigned char* p, size_t n) {
    static const char kHex[] = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) {
        s.push_back(kHex[p[i] >> 4]);
        s.push_back(kHex[p[i] & 0xF]);
    }
    return s;
}

// ---------- 파일 ----------
bool FileSize(const std::wstring& path, uint64_t& size) {
    WIN32_FILE_ATTRIBUTE_DATA fa;
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fa)) return false;
    if (fa.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) return false;
    size = (static_cast<uint64_t>(fa.nFileSizeHigh) << 32) | fa.nFileSizeLow;
    return true;
}

bool FileExists(const std::wstring& path) {
    const DWORD a = GetFileAttributesW(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

// 폴더를 상위부터 차례로 만든다
bool CreateDirs(const std::wstring& dir) {
    if (dir.empty()) return false;
    size_t pos = 0;
    // "\\?\" 또는 드라이브 "C:\" 다음부터
    if (dir.size() >= 3 && dir[1] == L':') pos = 3;
    while (pos <= dir.size()) {
        const size_t next = dir.find_first_of(L"\\/", pos);
        const std::wstring part = dir.substr(0, next == std::wstring::npos ? dir.size() : next);
        if (!part.empty() && GetFileAttributesW(part.c_str()) == INVALID_FILE_ATTRIBUTES) {
            if (!CreateDirectoryW(part.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return false;
        }
        if (next == std::wstring::npos) break;
        pos = next + 1;
    }
    return true;
}

std::wstring ParentDir(const std::wstring& path) {
    const size_t p = path.find_last_of(L"\\/");
    return p == std::wstring::npos ? std::wstring() : path.substr(0, p);
}

// ---------- 해시(BCrypt) ----------
class Hasher {
public:
    explicit Hasher(LPCWSTR alg) {
        if (BCryptOpenAlgorithmProvider(&m_alg, alg, nullptr, 0) != 0) { m_alg = nullptr; return; }
        DWORD len = 0, got = 0;
        BCryptGetProperty(m_alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&len), sizeof(len), &got, 0);
        m_digest.resize(len);
        if (BCryptCreateHash(m_alg, &m_hash, nullptr, 0, nullptr, 0, 0) != 0) m_hash = nullptr;
    }
    ~Hasher() {
        if (m_hash) BCryptDestroyHash(m_hash);
        if (m_alg) BCryptCloseAlgorithmProvider(m_alg, 0);
    }
    Hasher(const Hasher&) = delete;
    Hasher& operator=(const Hasher&) = delete;
    bool Ok() const { return m_hash != nullptr && !m_digest.empty(); }
    bool Update(const void* p, size_t n) {
        return BCryptHashData(m_hash, static_cast<PUCHAR>(const_cast<void*>(p)), static_cast<ULONG>(n), 0) == 0;
    }
    bool Finish(std::string& hex) {
        if (BCryptFinishHash(m_hash, m_digest.data(), static_cast<ULONG>(m_digest.size()), 0) != 0) return false;
        hex = ToHex(m_digest.data(), m_digest.size());
        return true;
    }

private:
    BCRYPT_ALG_HANDLE m_alg = nullptr;
    BCRYPT_HASH_HANDLE m_hash = nullptr;
    std::vector<unsigned char> m_digest;
};

// prefix를 먼저 넣고 파일 전체를 해시(git blob sha1은 "blob <크기>\0" 접두)
bool HashFileWithPrefix(const std::wstring& path, LPCWSTR alg, const std::string& prefix, std::string& hex,
                        const std::atomic<bool>* cancel) {
    Hasher h(alg);
    if (!h.Ok()) return false;
    if (!prefix.empty() && !h.Update(prefix.data(), prefix.size())) return false;
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    std::vector<unsigned char> buf(kHashChunk);
    bool ok = true;
    for (;;) {
        if (cancel && cancel->load()) { ok = false; break; }
        DWORD got = 0;
        if (!ReadFile(f, buf.data(), kHashChunk, &got, nullptr)) { ok = false; break; }
        if (got == 0) break;
        if (!h.Update(buf.data(), got)) { ok = false; break; }
    }
    CloseHandle(f);
    return ok && h.Finish(hex);
}

// ---------- WinHTTP ----------
class InetHandle {
public:
    InetHandle() = default;
    explicit InetHandle(HINTERNET h) : m_h(h) {}
    ~InetHandle() { Reset(nullptr); }
    InetHandle(const InetHandle&) = delete;
    InetHandle& operator=(const InetHandle&) = delete;
    void Reset(HINTERNET h) {
        if (m_h) WinHttpCloseHandle(m_h);
        m_h = h;
    }
    HINTERNET Get() const { return m_h; }
    void Release() { m_h = nullptr; }   // 다른 곳에서 이미 닫은 핸들: 닫지 않고 놓는다

private:
    HINTERNET m_h = nullptr;
};
}  // namespace

// 취소 신호: Cancel(다른 스레드)이 이벤트를 세우고, 진행 중인 요청 핸들을 닫아 동기 WinHTTP 호출을 깨운다.
struct DownloadCancelSlot {
    std::mutex m;
    HINTERNET active = nullptr;     // 작업 스레드가 쓰는 중인 요청 핸들
    bool closedByCancel = false;    // Cancel 이 active 를 닫았음(작업 스레드는 닫지 않고 놓는다)
    HANDLE wake = CreateEventW(nullptr, TRUE, FALSE, nullptr);   // 수동 초기화: 재시도 대기 깨움
    DownloadCancelSlot() = default;
    DownloadCancelSlot(const DownloadCancelSlot&) = delete;
    DownloadCancelSlot& operator=(const DownloadCancelSlot&) = delete;
    ~DownloadCancelSlot() {
        if (wake) CloseHandle(wake);
    }
};

namespace {
// 요청 핸들을 취소 대상으로 등록(생성자)·해제(소멸자). 소멸 때 Cancel 이 이미 닫았으면 핸들을 놓는다.
class RequestRegistration {
public:
    RequestRegistration() = default;
    RequestRegistration(const RequestRegistration&) = delete;
    RequestRegistration& operator=(const RequestRegistration&) = delete;
    ~RequestRegistration() {
        if (m_slot == nullptr) return;
        std::lock_guard<std::mutex> lock(m_slot->m);
        if (m_slot->closedByCancel) {
            m_req->Release();
            m_slot->closedByCancel = false;
        } else if (m_slot->active == m_req->Get()) {
            m_slot->active = nullptr;
        }
    }
    // false: 이미 취소됨(요청을 보내지 않는다)
    bool Arm(DownloadCancelSlot* slot, InetHandle* req, const std::atomic<bool>& cancel) {
        if (slot == nullptr) return !cancel.load();
        std::lock_guard<std::mutex> lock(slot->m);
        if (cancel.load()) return false;
        m_slot = slot;
        m_req = req;
        slot->active = req->Get();
        slot->closedByCancel = false;
        return true;
    }

private:
    DownloadCancelSlot* m_slot = nullptr;
    InetHandle* m_req = nullptr;
};

struct HttpResponse {
    InetHandle connect;
    InetHandle request;
    DWORD status = 0;
    RequestRegistration reg;   // request 보다 먼저 소멸(선언 역순)
};

HINTERNET OpenSession() {
    HINTERNET s = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) {
        s = WinHttpOpen(kUserAgent, WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME,
                        WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (s) WinHttpSetTimeouts(s, kResolveTimeoutMs, kConnectTimeoutMs, kSendTimeoutMs, kReceiveTimeoutMs);
    return s;
}

// GET 요청을 보내고 응답 헤더까지 받는다(리다이렉트는 WinHTTP 기본 정책으로 따라감)
bool HttpGet(HINTERNET session, const std::wstring& url, const std::wstring& headers, HttpResponse& resp,
             std::wstring& err, DownloadCancelSlot* slot, const std::atomic<bool>& cancel) {
    URL_COMPONENTS uc;
    ZeroMemory(&uc, sizeof(uc));
    uc.dwStructSize = sizeof(uc);
    uc.dwHostNameLength = static_cast<DWORD>(-1);
    uc.dwUrlPathLength = static_cast<DWORD>(-1);
    uc.dwExtraInfoLength = static_cast<DWORD>(-1);
    uc.dwSchemeLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
        err = FormatW(L"URL 해석 실패(오류 %lu)", GetLastError());
        return false;
    }
    const std::wstring host(uc.lpszHostName, uc.dwHostNameLength);
    std::wstring object(uc.lpszUrlPath, uc.dwUrlPathLength);
    if (uc.lpszExtraInfo) object.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
    const bool secure = (uc.nScheme == INTERNET_SCHEME_HTTPS);

    resp.connect.Reset(WinHttpConnect(session, host.c_str(), uc.nPort, 0));
    if (!resp.connect.Get()) {
        err = FormatW(L"서버 연결 실패(오류 %lu)", GetLastError());
        return false;
    }
    resp.request.Reset(WinHttpOpenRequest(resp.connect.Get(), L"GET", object.c_str(), nullptr,
                                          WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                          secure ? WINHTTP_FLAG_SECURE : 0));
    if (!resp.request.Get()) {
        err = FormatW(L"요청 생성 실패(오류 %lu)", GetLastError());
        return false;
    }
    if (!resp.reg.Arm(slot, &resp.request, cancel)) {
        err = L"취소됨";
        return false;
    }
    const wchar_t* hdr = headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str();
    const DWORD hdrLen = headers.empty() ? 0 : static_cast<DWORD>(-1L);
    if (!WinHttpSendRequest(resp.request.Get(), hdr, hdrLen, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(resp.request.Get(), nullptr)) {
        err = FormatW(L"요청 전송/응답 실패(오류 %lu)", GetLastError());
        return false;
    }
    DWORD status = 0, len = sizeof(status);
    if (!WinHttpQueryHeaders(resp.request.Get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &len, WINHTTP_NO_HEADER_INDEX)) {
        err = FormatW(L"상태 코드 읽기 실패(오류 %lu)", GetLastError());
        return false;
    }
    resp.status = status;
    return true;
}

std::wstring QueryHeader(HINTERNET request, DWORD level, const wchar_t* name) {
    DWORD len = 0;
    WinHttpQueryHeaders(request, level, name, WINHTTP_NO_OUTPUT_BUFFER, &len, WINHTTP_NO_HEADER_INDEX);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || len == 0) return std::wstring();
    std::wstring v(len / sizeof(wchar_t) + 1, L'\0');
    if (!WinHttpQueryHeaders(request, level, name, &v[0], &len, WINHTTP_NO_HEADER_INDEX)) return std::wstring();
    v.resize(len / sizeof(wchar_t));
    return v;
}

bool ReadAll(HINTERNET request, std::string& body, std::wstring& err) {
    std::vector<char> buf(kReadChunk);
    for (;;) {
        DWORD got = 0;
        if (!WinHttpReadData(request, buf.data(), kReadChunk, &got)) {
            err = FormatW(L"응답 읽기 실패(오류 %lu)", GetLastError());
            return false;
        }
        if (got == 0) return true;
        body.append(buf.data(), got);
    }
}

// Link 헤더에서 rel="next" 주소(없으면 빈 문자열)
std::wstring NextLink(const std::wstring& link) {
    const size_t rel = link.find(L"rel=\"next\"");
    if (rel == std::wstring::npos) return std::wstring();
    const size_t close = link.rfind(L'>', rel);
    const size_t open = (close == std::wstring::npos) ? std::wstring::npos : link.rfind(L'<', close);
    if (open == std::wstring::npos) return std::wstring();
    return link.substr(open + 1, close - open - 1);
}

bool MatchAny(const std::vector<std::string>& patterns, const std::string& path) {
    if (patterns.empty()) return true;
    for (const std::string& p : patterns) {
        if (ModelDownloader::WildcardMatch(p.c_str(), path.c_str())) return true;
    }
    return false;
}

// 저장소 경로가 폴더 밖으로 나가지 않는지(.. 구성요소, 절대 경로, 드라이브 금지)
bool IsSafeRelativePath(const std::string& p) {
    if (p.empty() || p[0] == '/' || p[0] == '\\' || p.find(':') != std::string::npos) return false;
    size_t start = 0;
    while (start <= p.size()) {
        size_t end = p.find_first_of("/\\", start);
        if (end == std::string::npos) end = p.size();
        if (p.compare(start, end - start, "..") == 0 && end - start == 2) return false;
        start = end + 1;
    }
    return true;
}
}  // namespace

// ================= ModelDownloader =================

ModelDownloader::ModelDownloader() = default;   // m_slot(불완전 형) 때문에 여기서 정의

ModelDownloader::~ModelDownloader() {
    Cancel();
    Wait();
}   // m_slot 은 스레드 종료 뒤 해제

bool ModelDownloader::WildcardMatch(const char* pattern, const char* text) {
    // '*'(0개 이상, '/' 포함) '?'(1글자). 되돌아가기 1단계 탐욕 매칭.
    const char* starP = nullptr;
    const char* starT = nullptr;
    while (*text) {
        if (*pattern == '?' || *pattern == *text) {
            ++pattern;
            ++text;
        } else if (*pattern == '*') {
            starP = pattern++;
            starT = text;
        } else if (starP) {
            pattern = starP + 1;
            text = ++starT;
        } else {
            return false;
        }
    }
    while (*pattern == '*') ++pattern;
    return *pattern == '\0';
}

bool ModelDownloader::Sha256File(const std::wstring& path, std::string& hexOut, const std::atomic<bool>* cancel) {
    return HashFileWithPrefix(path, BCRYPT_SHA256_ALGORITHM, std::string(), hexOut, cancel);
}

bool ModelDownloader::LoadSources(const std::wstring& jsonPath, std::vector<ModelSource>& out, std::wstring& error) {
    out.clear();
    std::ifstream in(jsonPath, std::ios::binary);
    if (!in) {
        error = L"설정 표 파일을 열 수 없음: " + jsonPath;
        return false;
    }
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const nlohmann::json root = nlohmann::json::parse(text, nullptr, false);
    if (root.is_discarded() || !root.is_object() || !root.contains("models") || !root["models"].is_object()) {
        error = L"설정 표 형식 오류(models 객체 없음)";
        return false;
    }
    const nlohmann::json& models = root["models"];
    for (auto it = models.begin(); it != models.end(); ++it) {
        const nlohmann::json& m = it.value();
        ModelSource s;
        s.name = it.key();
        if (!m.is_object() || !m.contains("repo") || !m["repo"].is_string() || !m.contains("rev") ||
            !m["rev"].is_string() || !m.contains("folder") || !m["folder"].is_string()) {
            error = L"설정 표 항목 형식 오류(repo/rev/folder): " + Utf8ToWide(s.name);
            return false;
        }
        s.repo = m["repo"].get<std::string>();
        s.rev = m["rev"].get<std::string>();
        s.folder = m["folder"].get<std::string>();
        if (!IsSafeRelativePath(s.folder)) {
            error = L"저장 폴더 이름이 잘못됨: " + Utf8ToWide(s.folder);
            return false;
        }
        if (m.contains("files") && m["files"].is_array()) {
            for (const auto& p : m["files"]) {
                if (p.is_string()) s.patterns.push_back(p.get<std::string>());
            }
        }
        if (m.contains("reserve_bytes") && m["reserve_bytes"].is_number_unsigned()) {
            s.reserveBytes = m["reserve_bytes"].get<uint64_t>();
        }
        out.push_back(s);
    }
    error.clear();
    return true;
}

const ModelSource* ModelDownloader::FindSource(const std::vector<ModelSource>& list, const std::string& name) {
    for (const ModelSource& s : list) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

std::wstring ModelDownloader::DefaultModelsRoot() {
    wchar_t buf[MAX_PATH * 4];
    const DWORD n = GetModuleFileNameW(nullptr, buf, _countof(buf));
    std::wstring exe(buf, n);
    return ParentDir(exe) + L"\\models";
}

std::wstring ModelDownloader::ModelFolder(const std::wstring& modelsRoot, const ModelSource& src) {
    std::wstring f = Utf8ToWide(src.folder);
    for (wchar_t& c : f) {
        if (c == L'/') c = L'\\';
    }
    return modelsRoot + L"\\" + f;
}

bool ModelDownloader::IsInstalled(const std::wstring& modelsRoot, const ModelSource& src) {
    return FileExists(ModelFolder(modelsRoot, src) + L"\\" + kOkFileName);
}

std::wstring ModelDownloader::LocalPath(const RemoteFile& f) const {
    std::wstring p = Utf8ToWide(f.path);
    for (wchar_t& c : p) {
        if (c == L'/') c = L'\\';
    }
    return ModelFolder(m_root, m_src) + L"\\" + p;
}

bool ModelDownloader::Start(const ModelSource& src, const std::wstring& modelsRoot) {
    if (IsRunning()) return false;
    if (m_thread.joinable()) m_thread.join();
    m_src = src;
    m_root = modelsRoot;
    if (!m_slot) m_slot = std::make_unique<DownloadCancelSlot>();
    if (m_slot->wake) ResetEvent(m_slot->wake);
    m_cancel.store(false);
    m_alreadyInstalled.store(false);
    m_doneBytes.store(0);
    m_totalBytes.store(0);
    m_resumedBytes.store(0);
    {
        std::lock_guard<std::mutex> lock(m_textMutex);
        m_error.clear();
        m_currentFile.clear();
    }
    m_state.store(State::Listing);
    m_thread = std::thread(&ModelDownloader::ThreadMain, this);
    return true;
}

void ModelDownloader::Cancel() {
    m_cancel.store(true);
    if (!m_slot) return;
    if (m_slot->wake) SetEvent(m_slot->wake);   // 재시도 대기 깨움
    std::lock_guard<std::mutex> lock(m_slot->m);
    if (m_slot->active != nullptr) {   // 동기 송수신 중인 요청을 닫으면 그 호출이 바로 실패로 돌아온다
        WinHttpCloseHandle(m_slot->active);
        m_slot->active = nullptr;
        m_slot->closedByCancel = true;
    }
}

void ModelDownloader::Wait() {
    if (m_thread.joinable()) m_thread.join();
}

bool ModelDownloader::IsRunning() const {
    const State s = m_state.load();
    return s == State::Listing || s == State::Downloading || s == State::Verifying;
}

std::wstring ModelDownloader::GetError() const {
    std::lock_guard<std::mutex> lock(m_textMutex);
    return m_error;
}

std::string ModelDownloader::GetCurrentFile() const {
    std::lock_guard<std::mutex> lock(m_textMutex);
    return m_currentFile;
}

void ModelDownloader::Fail(const std::wstring& msg) {
    {
        std::lock_guard<std::mutex> lock(m_textMutex);
        m_error = msg;
    }
    m_state.store(m_cancel.load() ? State::Cancelled : State::Failed);
}

void ModelDownloader::SetCurrentFile(const std::string& path) {
    std::lock_guard<std::mutex> lock(m_textMutex);
    m_currentFile = path;
}

// 스레드 경계: 예외는 실패 상태로 바꾼다(앱 종료 방지)
void ModelDownloader::ThreadMain() {
    try {
        faultinject::Point("dl_thread");
        if (Run()) m_state.store(State::Done);
    } catch (const std::exception& e) {
        try {
            Fail(L"받기 작업 예외: " + Utf8ToWide(e.what()));
        } catch (...) {
            m_state.store(State::Failed);
        }
    } catch (...) {
        m_state.store(State::Failed);
    }
}

bool ModelDownloader::Run() {
    const std::wstring folder = ModelFolder(m_root, m_src);
    if (IsInstalled(m_root, m_src)) {
        m_alreadyInstalled.store(true);
        return true;
    }
    if (!CreateDirs(folder)) {
        Fail(L"모델 폴더를 만들 수 없음: " + folder);
        return false;
    }
    std::vector<RemoteFile> files;
    if (!ListFiles(files)) return false;
    if (files.empty()) {
        Fail(L"받을 파일이 없음(패턴과 맞는 파일 0개)");
        return false;
    }
    if (!CheckDisk(files)) return false;

    m_state.store(State::Downloading);
    for (const RemoteFile& f : files) {
        if (m_cancel.load()) {
            Fail(L"취소됨");
            return false;
        }
        if (!DownloadOne(f)) return false;
    }
    // 모든 파일 완료 → ok 표시
    const std::wstring okPath = folder + L"\\" + kOkFileName;
    HANDLE h = CreateFileW(okPath.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        Fail(L"ok 표시 파일을 쓸 수 없음: " + okPath);
        return false;
    }
    const std::string body = m_src.repo + "@" + m_src.rev + "\n";
    DWORD written = 0;
    const BOOL wr = WriteFile(h, body.data(), static_cast<DWORD>(body.size()), &written, nullptr);
    CloseHandle(h);
    if (!wr) {
        Fail(L"ok 표시 파일 쓰기 실패");
        return false;
    }
    SetCurrentFile(std::string());
    return true;
}

bool ModelDownloader::ListFiles(std::vector<RemoteFile>& files) {
    InetHandle session(OpenSession());
    if (!session.Get()) {
        Fail(FormatW(L"WinHTTP 세션 생성 실패(오류 %lu)", GetLastError()));
        return false;
    }
    std::wstring url = std::wstring(kHfHost) + L"/api/models/" + Utf8ToWide(PercentEncodePath(m_src.repo)) +
                       L"/tree/" + Utf8ToWide(PercentEncodePath(m_src.rev)) + L"?recursive=true";
    for (int page = 0; page < kMaxListPages && !url.empty(); ++page) {
        if (m_cancel.load()) {
            Fail(L"취소됨");
            return false;
        }
        HttpResponse resp;
        std::wstring err;
        if (!HttpGet(session.Get(), url, std::wstring(), resp, err, m_slot.get(), m_cancel)) {
            Fail(L"파일 목록 조회 실패: " + err);
            return false;
        }
        if (resp.status != 200) {
            Fail(FormatW(L"파일 목록 조회 실패: HTTP %lu (저장소·커밋 확인)", resp.status));
            return false;
        }
        std::string body;
        if (!ReadAll(resp.request.Get(), body, err)) {
            Fail(L"파일 목록 조회 실패: " + err);
            return false;
        }
        const nlohmann::json arr = nlohmann::json::parse(body, nullptr, false);
        if (arr.is_discarded() || !arr.is_array()) {
            Fail(L"파일 목록 형식 오류");
            return false;
        }
        for (const auto& e : arr) {
            if (!e.is_object() || !e.contains("type") || e["type"] != "file") continue;
            if (!e.contains("path") || !e["path"].is_string() || !e.contains("size") || !e["size"].is_number_unsigned()) continue;
            RemoteFile f;
            f.path = e["path"].get<std::string>();
            if (!MatchAny(m_src.patterns, f.path)) continue;
            if (!IsSafeRelativePath(f.path)) {
                Fail(L"저장소 파일 경로가 잘못됨: " + Utf8ToWide(f.path));
                return false;
            }
            f.size = e["size"].get<uint64_t>();
            if (e.contains("lfs") && e["lfs"].is_object() && e["lfs"].contains("oid") && e["lfs"]["oid"].is_string()) {
                f.isLfs = true;
                f.hash = e["lfs"]["oid"].get<std::string>();
                if (e["lfs"].contains("size") && e["lfs"]["size"].is_number_unsigned()) f.size = e["lfs"]["size"].get<uint64_t>();
            } else if (e.contains("oid") && e["oid"].is_string()) {
                f.hash = e["oid"].get<std::string>();
            }
            if (f.hash.empty()) {
                Fail(L"파일 해시 정보 없음: " + Utf8ToWide(f.path));
                return false;
            }
            files.push_back(f);
        }
        url = NextLink(QueryHeader(resp.request.Get(), WINHTTP_QUERY_CUSTOM, L"Link"));
    }
    return true;
}

bool ModelDownloader::CheckDisk(const std::vector<RemoteFile>& files) {
    uint64_t total = 0, have = 0;
    for (const RemoteFile& f : files) {
        total += f.size;
        const std::wstring local = LocalPath(f);
        uint64_t sz = 0;
        if (FileSize(local, sz) && sz == f.size) {
            have += f.size;  // 이미 검증 후 정식 이름으로 바뀐 파일
        } else if (FileSize(local + kPartSuffix, sz) && sz <= f.size) {
            have += sz;
        }
    }
    m_totalBytes.store(total);
    m_doneBytes.store(have);
    const uint64_t need = (total - have) + m_src.reserveBytes;
    ULARGE_INTEGER freeAvail;
    const std::wstring folder = ModelFolder(m_root, m_src) + L"\\";
    if (!GetDiskFreeSpaceExW(folder.c_str(), &freeAvail, nullptr, nullptr)) {
        Fail(FormatW(L"남은 디스크 용량 확인 실패(오류 %lu)", GetLastError()));
        return false;
    }
    if (freeAvail.QuadPart < need) {
        Fail(FormatW(L"디스크 공간 부족: 필요 %llu MB, 남음 %llu MB (%s)", need / kMiB,
                     freeAvail.QuadPart / kMiB, folder.c_str()));
        return false;
    }
    return true;
}

bool ModelDownloader::VerifyFile(const std::wstring& path, const RemoteFile& f) {
    uint64_t sz = 0;
    if (!FileSize(path, sz) || sz != f.size) {
        Fail(FormatW(L"크기 불일치: %s (받음 %llu, 기대 %llu)", Utf8ToWide(f.path).c_str(), sz, f.size));
        return false;
    }
    std::string hex;
    bool ok;
    if (f.isLfs) {
        ok = HashFileWithPrefix(path, BCRYPT_SHA256_ALGORITHM, std::string(), hex, &m_cancel);
    } else {
        char prefix[64];
        const int n = sprintf_s(prefix, "blob %llu", static_cast<unsigned long long>(f.size));
        ok = HashFileWithPrefix(path, BCRYPT_SHA1_ALGORITHM, std::string(prefix, static_cast<size_t>(n) + 1), hex,
                                &m_cancel);
    }
    if (!ok) {
        Fail(m_cancel.load() ? std::wstring(L"취소됨") : L"해시 계산 실패: " + Utf8ToWide(f.path));
        return false;
    }
    if (hex != f.hash) {
        Fail(L"해시 불일치: " + Utf8ToWide(f.path));
        return false;
    }
    return true;
}

bool ModelDownloader::DownloadOne(const RemoteFile& f) {
    SetCurrentFile(f.path);
    const std::wstring local = LocalPath(f);
    const std::wstring part = local + kPartSuffix;
    uint64_t sz = 0;
    if (FileSize(local, sz) && sz == f.size) return true;  // 이전 실행에서 완료(검증 후 이름 바꿈)
    if (!CreateDirs(ParentDir(local))) {
        Fail(L"폴더를 만들 수 없음: " + ParentDir(local));
        return false;
    }
    const std::wstring url = std::wstring(kHfHost) + L"/" + Utf8ToWide(PercentEncodePath(m_src.repo)) +
                             L"/resolve/" + Utf8ToWide(PercentEncodePath(m_src.rev)) + L"/" +
                             Utf8ToWide(PercentEncodePath(f.path));
    InetHandle session(OpenSession());
    if (!session.Get()) {
        Fail(FormatW(L"WinHTTP 세션 생성 실패(오류 %lu)", GetLastError()));
        return false;
    }
    std::vector<char> buf(kReadChunk);
    std::wstring lastErr;
    for (int attempt = 0; attempt < kMaxAttempts; ++attempt) {
        if (m_cancel.load()) {
            Fail(L"취소됨");
            return false;
        }
        if (attempt > 0) {   // 재시도 대기: Cancel 이 이벤트로 바로 깨운다
            if (m_slot && m_slot->wake) WaitForSingleObject(m_slot->wake, kRetryWaitMs);
            else Sleep(kRetryWaitMs);
            if (m_cancel.load()) {
                Fail(L"취소됨");
                return false;
            }
        }
        HANDLE fh = CreateFileW(part.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fh == INVALID_HANDLE_VALUE) {
            Fail(FormatW(L"파일을 열 수 없음(오류 %lu): %s", GetLastError(), part.c_str()));
            return false;
        }
        LARGE_INTEGER li;
        GetFileSizeEx(fh, &li);
        uint64_t offset = static_cast<uint64_t>(li.QuadPart);
        if (offset > f.size) {  // 잘못된 .part → 처음부터
            LARGE_INTEGER zero;
            zero.QuadPart = 0;
            SetFilePointerEx(fh, zero, nullptr, FILE_BEGIN);
            SetEndOfFile(fh);
            offset = 0;
        }
        if (offset == f.size) {
            CloseHandle(fh);
            break;  // 다 받아 둔 .part → 검증으로
        }
        std::wstring headers;
        if (offset > 0) headers = FormatW(L"Range: bytes=%llu-\r\n", offset);
        HttpResponse resp;
        if (!HttpGet(session.Get(), url, headers, resp, lastErr, m_slot.get(), m_cancel)) {
            CloseHandle(fh);
            continue;  // 연결 실패 → 재시도
        }
        if (offset > 0 && resp.status == 206) {
            const std::wstring cr = QueryHeader(resp.request.Get(), WINHTTP_QUERY_CONTENT_RANGE,
                                                WINHTTP_HEADER_NAME_BY_INDEX);
            const std::wstring expect = FormatW(L"bytes %llu-", offset);
            if (cr.compare(0, expect.size(), expect) != 0) {
                CloseHandle(fh);
                Fail(L"이어받기 응답 범위가 다름: " + cr);
                return false;
            }
            m_resumedBytes.fetch_add(offset);
        } else if (resp.status == 200) {
            if (offset > 0) {  // 서버가 Range를 무시 → 처음부터
                LARGE_INTEGER zero;
                zero.QuadPart = 0;
                SetFilePointerEx(fh, zero, nullptr, FILE_BEGIN);
                SetEndOfFile(fh);
                m_doneBytes.fetch_sub(offset);
                offset = 0;
            }
        } else {
            CloseHandle(fh);
            Fail(FormatW(L"받기 실패: HTTP %lu (%s)", resp.status, Utf8ToWide(f.path).c_str()));
            return false;
        }
        LARGE_INTEGER end;
        end.QuadPart = static_cast<LONGLONG>(offset);
        SetFilePointerEx(fh, end, nullptr, FILE_BEGIN);
        bool writeFail = false;
        for (;;) {
            if (m_cancel.load()) break;
            DWORD got = 0;
            if (!WinHttpReadData(resp.request.Get(), buf.data(), kReadChunk, &got)) {
                lastErr = FormatW(L"응답 읽기 실패(오류 %lu)", GetLastError());
                break;
            }
            if (got == 0) break;
            if (offset + got > f.size) {  // 기대보다 큼 → 데이터 이상
                writeFail = true;
                lastErr = L"받은 크기가 기대보다 큼";
                break;
            }
            DWORD written = 0;
            if (!WriteFile(fh, buf.data(), got, &written, nullptr) || written != got) {
                writeFail = true;
                lastErr = FormatW(L"파일 쓰기 실패(오류 %lu)", GetLastError());
                break;
            }
            offset += got;
            m_doneBytes.fetch_add(got);
        }
        CloseHandle(fh);
        if (m_cancel.load()) {
            Fail(L"취소됨");
            return false;
        }
        if (writeFail) {
            Fail(lastErr + L": " + Utf8ToWide(f.path));
            return false;
        }
        if (offset == f.size) break;
        // 끊김 → 다음 시도에서 Range로 이어받기
        lastErr = lastErr.empty() ? std::wstring(L"연결이 중간에 끊김") : lastErr;
    }
    uint64_t partSize = 0;
    if (!FileSize(part, partSize) || partSize != f.size) {
        Fail(FormatW(L"받기 실패(%d회 시도): %s — %s", kMaxAttempts, Utf8ToWide(f.path).c_str(), lastErr.c_str()));
        return false;
    }
    m_state.store(State::Verifying);
    if (!VerifyFile(part, f)) {
        if (!m_cancel.load()) {
            DeleteFileW(part.c_str());  // 손상 → 다음에 처음부터
            m_doneBytes.fetch_sub(f.size);
        }
        return false;
    }
    if (!MoveFileExW(part.c_str(), local.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        Fail(FormatW(L"이름 바꾸기 실패(오류 %lu): %s", GetLastError(), local.c_str()));
        return false;
    }
    m_state.store(State::Downloading);
    return true;
}
