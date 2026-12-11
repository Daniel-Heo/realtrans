#pragma once
// 모델 다운로더(설계서 §2.5, D11·D12). Hugging Face 저장소에서 커밋을 고정해 모델 파일을 받는다.
// 흐름: 설정 표(json) → 파일 목록(HF tree API) → 남은 디스크 확인 → 파일.part로 받기(끊기면 Range 이어받기)
//       → 크기 + 해시 확인(LFS는 sha256, 일반 파일은 git blob sha1) → 정식 이름 → 폴더에 ok 표시 파일.
// 작업 스레드 1개. 진행률·상태·오류는 조회 함수로(어느 스레드에서나 호출 가능). 취소 시 .part는 남긴다.
// 통신 WinHTTP, 해시 BCrypt(Windows 기본). 외부 라이브러리 없음.
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// 설정 표 한 줄: 모델 이름 → 저장소·커밋·받을 파일 패턴·저장 폴더
struct ModelSource {
    std::string name;                   // 표의 키(예: "hymt3_int4")
    std::string repo;                   // "사용자/저장소"
    std::string rev;                    // 커밋 해시(고정)
    std::vector<std::string> patterns;  // 저장소 안 경로 패턴('*' '?' 사용, 예: "onnx/*.onnx")
    std::string folder;                 // models\ 아래 저장 폴더 이름
    uint64_t reserveBytes = 0;          // 받은 뒤에도 남겨 둘 여유 용량(바이트)
};

struct DownloadCancelSlot;   // 취소 신호(대기 깨움 이벤트 + 진행 중 요청 핸들), ModelDownloader.cpp

class ModelDownloader {
public:
    enum class State { Idle, Listing, Downloading, Verifying, Done, Cancelled, Failed };

    ModelDownloader();
    ~ModelDownloader();  // 진행 중이면 취소하고 스레드 종료를 기다림
    ModelDownloader(const ModelDownloader&) = delete;
    ModelDownloader& operator=(const ModelDownloader&) = delete;

    // 설정 표 읽기. 형식: {"models": {"이름": {"repo","rev","files":[패턴...],"folder","reserve_bytes"(선택)}}}
    static bool LoadSources(const std::wstring& jsonPath, std::vector<ModelSource>& out, std::wstring& error);
    static const ModelSource* FindSource(const std::vector<ModelSource>& list, const std::string& name);
    // 실행 파일 폴더\models
    static std::wstring DefaultModelsRoot();
    // modelsRoot\folder\ok 가 있으면 설치 완료로 본다(로드 전에 이것만 확인)
    static bool IsInstalled(const std::wstring& modelsRoot, const ModelSource& src);
    static std::wstring ModelFolder(const std::wstring& modelsRoot, const ModelSource& src);

    // 작업 스레드 시작. 이미 진행 중이면 false. ok가 있으면 받지 않고 바로 Done(WasAlreadyInstalled true).
    bool Start(const ModelSource& src, const std::wstring& modelsRoot);
    void Cancel();  // 재시도 대기를 깨우고 진행 중인 요청 핸들을 닫아 바로 멈춘다(.part 는 남김)
    void Wait();    // 스레드 끝날 때까지 대기

    State GetState() const { return m_state.load(); }
    bool IsRunning() const;
    uint64_t GetDoneBytes() const { return m_doneBytes.load(); }    // 받은 바이트(이전에 받아 둔 .part 포함)
    uint64_t GetTotalBytes() const { return m_totalBytes.load(); }  // 받을 파일 전체 바이트
    uint64_t GetResumedBytes() const { return m_resumedBytes.load(); }  // Range 이어받기로 건너뛴 바이트 합
    bool WasAlreadyInstalled() const { return m_alreadyInstalled.load(); }
    std::wstring GetError() const;
    std::string GetCurrentFile() const;  // 받는 중인 저장소 경로

    // 공용 도구(시험에서도 사용)
    static bool WildcardMatch(const char* pattern, const char* text);
    // 파일 sha256(소문자 hex). cancel이 true가 되면 중단하고 false.
    static bool Sha256File(const std::wstring& path, std::string& hexOut, const std::atomic<bool>* cancel);

private:
    struct RemoteFile {
        std::string path;
        uint64_t size = 0;
        std::string hash;  // 소문자 hex
        bool isLfs = false;  // true: hash=sha256, false: hash=git blob sha1
    };

    void ThreadMain();
    bool Run();
    bool ListFiles(std::vector<RemoteFile>& files);
    bool CheckDisk(const std::vector<RemoteFile>& files);
    bool DownloadOne(const RemoteFile& f);
    bool VerifyFile(const std::wstring& path, const RemoteFile& f);
    void Fail(const std::wstring& msg);
    void SetCurrentFile(const std::string& path);
    std::wstring LocalPath(const RemoteFile& f) const;

    ModelSource m_src;
    std::wstring m_root;
    std::thread m_thread;
    std::atomic<State> m_state{ State::Idle };
    std::atomic<bool> m_cancel{ false };
    std::atomic<bool> m_alreadyInstalled{ false };
    std::atomic<uint64_t> m_doneBytes{ 0 };
    std::atomic<uint64_t> m_totalBytes{ 0 };
    std::atomic<uint64_t> m_resumedBytes{ 0 };
    std::unique_ptr<DownloadCancelSlot> m_slot;   // Start 에서 만든다
    mutable std::mutex m_textMutex;
    std::wstring m_error;
    std::string m_currentFile;
};
