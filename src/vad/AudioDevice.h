#ifndef AUDIO_DEVICE_H
#define AUDIO_DEVICE_H

// 온보드 오디오 장치를 사용하는 동안 오디오를 캡처하려고 하면 오류가 발생합니다.
// CSCore.CoreAudioAPI.CoreAudioAPIException: 'IAudioClient::Initialize caused an error: 0x88890008, "Unknown HRESULT".'
// 기본 장치를 초기화할 때 :
// _soundIn = new WasapiLoopbackCapture(100, new WaveFormat(48000, 24, 2));
// CSCore가 2개의 채널을 활용하도록 강제하면 정상적으로 작동합니다.

//#include <windows.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <wrl/client.h>
#include <iostream>
#include <audiopolicy.h>  // IAudioSessionManager2 사용을 위해 추가
#include <atomic>
#include <cstdint>
#include "nemo_vad.h" // AudioDeviceInfo 구조체 사용


using Microsoft::WRL::ComPtr;

enum DataType { Float_type, Int_type, Unknown_Type };

// [추가 TASK_15] 루프백 무패킷 구간 0 채움 계산(단위 시험용으로 공개)
// idle_us: 마지막 데이터 이후 경과(us). 기준(kLoopbackIdleMs) 미만이면 0, 넘으면 min(idle, 상한) 길이의 출력 샘플 수.
size_t LoopbackIdleFillSamples(long long idle_us, int sample_rate);
// 한 번에 채우는 0의 상한(ms). 링버퍼(1초) 절반 — 큰 간격(절전 복귀 등)에도 링버퍼를 덮어쓰지 않게
long long LoopbackIdleFillMaxMs();

//class MFResampler;
class AudioResampler;

class AudioDevice {
public:
    AudioDevice(std::string device_type);
    ~AudioDevice();

    bool Initialize(int sample_rate);
    bool SelectDefaultDevice();
    bool SelectFirstDevice();
    AudioDeviceInfo GetCurrentDeviceInfo() const;
    void PrintWaveFormat(const char* prefix, const WAVEFORMATEX* format);
    bool CaptureAudioFrame(int frame_size, std::vector<int16_t>& frame_data);
    void Cleanup();
    bool Start();
    void Stop();

    // 세션 상태 확인 및 재연결 메서드 추가
    bool CheckAndReconnectSession();

    // [추가 TASK_15] 마지막 오류(시작 실패·캡처 오류). 캡처 오류는 0 채움으로 덮지 않고 여기에 남긴다
    bool HasCaptureError() const { return capture_error_; }
    const std::string& LastError() const { return last_error_; }
    // [추가 TASK_15] 무패킷 경과 시계를 지금으로(시작·일시정지 중 호출 — 그동안은 0을 채우지 않는다)
    void ResetIdleClock();
    // [추가 TASK_17] 루프백 무패킷 0 채움으로 넣은 출력 샘플 수(실제 무음 패킷과 구분). Start()·ResetIdleFillStats() 에서 0으로.
    uint64_t IdleFillTotalSamples() const { return idle_fill_total_.load(std::memory_order_relaxed); }  // 누적
    uint64_t IdleFillLastSamples() const { return idle_fill_last_.load(std::memory_order_relaxed); }    // 최근 1회
    uint64_t IdleFillMaxSamples() const { return idle_fill_max_.load(std::memory_order_relaxed); }      // 1회 최대
    void ResetIdleFillStats();

private:
    bool is_speaker_;
    ComPtr<IMMDeviceEnumerator> device_enumerator_;
    ComPtr<IMMDevice> device_;
    ComPtr<IAudioClient> audio_client_;
    ComPtr<IAudioCaptureClient> capture_client_;

    // device info
    AudioDeviceInfo current_device_info_;
    WAVEFORMATEX* wave_format_;
    DataType data_type_;
    bool is_initialized_;

    // out info
    int sample_rate_;

    // 리샘플러
    //MFResampler *resampler_;
    AudioResampler* resampler_;

#ifdef DEVICE_RECORDING
    AudioRecorder recorder_; // 녹음 ( 디버그용 )
#endif

    // 세션 관련 멤버 추가
    ComPtr<IAudioSessionManager2> session_manager_;

    // 무음 상태 추적용 변수
    int silent_frame_count_;
    std::chrono::steady_clock::time_point last_reset_time_;

    // 세션 상태 확인 메서드
    bool IsAudioSessionActive();
    bool ReconnectAudioSession();

    // [추가 TASK_15] 루프백 무패킷 0 채움(장치 쪽 한 곳) · 오류 상태
    std::chrono::steady_clock::time_point last_data_time_;
    bool capture_error_ = false;
    std::string last_error_;
    bool AppendIdleSilence(std::vector<int16_t>& frame_data);
    // [추가 TASK_17] 0 채움 통계(캡처 스레드가 쓰고 다른 스레드가 읽을 수 있음)
    std::atomic<uint64_t> idle_fill_total_{ 0 };
    std::atomic<uint64_t> idle_fill_last_{ 0 };
    std::atomic<uint64_t> idle_fill_max_{ 0 };
    void SetError(const char* what, HRESULT hr);

    bool InitializeAudioClient();
    void CheckAudioFormat(WAVEFORMATEX* wf); // 캡춰 data형 : float, int, unknown
};

#endif // WASAPI_LOOPBACK_DEVICE_H