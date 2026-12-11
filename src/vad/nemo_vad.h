#ifndef NEMO_VAD_H
#define NEMO_VAD_H

#include <string>
#include <vector>
#include <deque>
#include <thread>
#include <mutex>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <memory>
//#include "wave_recorder.h"
//#include <cstdint>

// WebRTC VAD 헤더 추가
extern "C" {
#include "webrtc_vad.h"
}

// 오디오 정보 구조체
struct AudioDeviceInfo {
    std::string name;       // 장치 이름
    std::string id;         // 장치 ID
    int channels;           // 채널 수
    int index;              // 인덱스
    int sample_rate;        // 샘플레이트
    bool is_loopback;       // 루프백 여부
};

// VAD 관련 설정
struct VADOptions {
    int frame_duration_ms = 20;     // 프레임 지속 시간 (ms)
    int frame_size = 320; // 20ms간 프레임 사이즈
    int padding_ms = 300;           // 패딩 시간 (ms)
    float ratio = 0.60f;             // 음성으로 간주할 비율
    int voiced_duration_max_ms = 5000;  // 최대 음성 지속 시간 (10초)
    int voiced_duration_mid_ms = 3000; // 음성이 끊어지면 바로 끊기 시작 시간 : 3초
    int voiced_duration_min_ms = 500;   // 최소 음성 지속 시간 (0.5초)
    int silence_duration_min_ms = 300;   // 최소 무음 지속 시간 (300ms)
};

// 오디오 데이터 구조체
struct AudioFrame {
    std::vector<int16_t> data;
    int sample_rate;
};

// VAD 결과 구조체
struct VADResult {
    std::vector<int16_t> audio_data;  // Int16 오디오 데이터
    double duration;                  // 지속 시간 (초 단위)
    // [추가] VAD 스레드가 처리한 누적 샘플 기준 구간 위치 (Start 이후 0부터, 출력 샘플레이트 기준)
    int64_t start_sample = -1;        // 구간 시작(트리거 시 링버퍼 앞머리 또는 직전 구간 끝)
    int64_t end_sample = -1;          // 구간 끝(구간을 내보낸 프레임의 끝)
};

// [추가] 외부 PCM 입력용 장치 종류 이름 (장치 캡처 없이 FeedPcm으로 넣는다)
constexpr const char* kNemoExternalDevice = "external";

// Forward declarations
class AudioDevice; // 오디오 디바이스
class AudioResampler; // [추가] ffmpeg swr 래퍼 (외부 입력 변환)

class AudioRingBuffer {
public:
    AudioRingBuffer(int sampleRate = 16000);
    ~AudioRingBuffer();

    // 링버퍼에 데이터 삽입
    bool Insert(const int16_t* data, size_t size);
    // 링버퍼에서 데이터 읽기
    bool Read(int16_t* output, size_t size);
    // 버퍼 초기화
    void Reset();
    // [추가] 읽을 수 있는 샘플 수
    size_t Available() const;
    // [추가] 링버퍼 용량(샘플)
    size_t Capacity() const { return buffer_size_; }

private:
    static constexpr int BUFFER_COUNT = 2;  // 2개의 버퍼 사용

    // 링버퍼의 각 배열의 크기 (1초 분량)
    size_t buffer_size_;
    // 오디오 데이터 버퍼 (2개의 고정 크기 배열)
    int16_t audio_buffers_[16000];  // 16000은 1초 분량(16kHz)

    // 버퍼 포인터 관리
    size_t write_position_;     // 현재 쓰기 위치
    size_t read_position_;      // 현재 읽기 위치

    // 동기화를 위한 뮤텍스
    mutable std::mutex buffer_mutex_;
};

// 오디오 장치 접근을 위한 클래스
class NemoAudioReader {
public:
    NemoAudioReader(const std::string& device_type = "speaker", int sample_rate = 16000);
    ~NemoAudioReader();

    // 장치 유형 변경 메서드
    bool SetDeviceType(const std::string& device_type);

    // 오디오 디바이스 관련 메서드
    AudioDeviceInfo GetCurrentDevice() const;

    // 오디오 캡처 제어
    bool Start();
    bool Stop();
    bool Pause();
    bool Resume();
    bool IsPaused() const;
    bool IsRunning() const;

    // 오디오 데이터 접근 (int16_t 사용)
    std::vector<int16_t> GetFrame();
    int GetDeviceSampleRate() { return device_sample_rate_; }

    // [추가] 외부 PCM 입력 (device_type == "external"일 때만 사용)
    // data: 인터리브 PCM, frames: 채널당 샘플 수. sample_rate·channels가 출력(16kHz 모노)과 다르면 ffmpeg swr로 변환.
    // timeout_ms: 링버퍼 여유가 생길 때까지 기다리는 시간(-1 무한, 0 기다리지 않음). 시간 초과·정지·일시정지 시 false(데이터 버림).
    bool FeedPcm(const int16_t* data, size_t frames, int sample_rate, int channels, int timeout_ms = -1);
    bool FeedPcm(const float* data, size_t frames, int sample_rate, int channels, int timeout_ms = -1);
    bool IsExternal() const { return is_external_; }
    // [추가] 링버퍼에 남아 VAD 스레드가 아직 읽지 않은 샘플 수
    size_t PendingSamples() const;
    // [추가 TASK_15] 마지막 오류(시작 실패·캡처 오류). 없으면 빈 문자열
    std::string LastError() const;

private:
    // [추가] 외부 입력 공통 처리: 변환된 16kHz 모노를 링버퍼에 넣는다
    bool FeedConverted(const int16_t* data, size_t size, int timeout_ms);
    bool PrepareExternalResampler(int sample_rate, int channels, int sample_fmt);

    void SetLastError(const std::string& msg);       // [추가 TASK_15]
    mutable std::mutex error_mutex_;                 // [추가 TASK_15] last_error_ 보호(캡처 스레드·호출 스레드)
    std::string last_error_;                         // [추가 TASK_15]

    bool is_external_ = false;                       // [추가] 외부 입력 모드
    std::mutex feed_mutex_;                          // [추가] FeedPcm 직렬화
    std::unique_ptr<AudioResampler> ext_resampler_;  // [추가] 외부 입력 변환기
    int ext_rate_ = 0;                               // [추가] 변환기 입력 샘플레이트
    int ext_channels_ = 0;                           // [추가] 변환기 입력 채널
    int ext_fmt_ = -1;                               // [추가] 변환기 입력 형식(AVSampleFormat)
    std::vector<int16_t> ext_buf_;                   // [추가] 변환 결과 임시 버퍼

private:
#ifdef DEVICE_RECORDING
    AudioRecorder recorder_; // 녹음 ( 디버그용 )
#endif
    std::string device_type_;
    int sample_rate_;
    int frame_size_;
    int device_frame_size_;
    int device_sample_rate_;

    std::atomic<bool> is_running_;
    std::atomic<bool> is_paused_;

    // 오디오 디바이스
    std::shared_ptr<AudioDevice> audio_device_;
    bool is_microphone_;  // 마이크 여부 플래그

    AudioDeviceInfo device_info; // 현재 선택된 사운드 장치의 정보
    std::thread capture_thread_;

    // 링버퍼 객체
    std::unique_ptr<AudioRingBuffer> ring_buffer_;

    // 장치 유형에 따라 초기화하는 도우미 메서드
    void InitializeDeviceByType();
    void CaptureThreadFunc();
};

// 음성 활동 감지 처리 클래스
class NemoVAD {
public:
    NemoVAD(int aggressiveness = 3, const std::string& device = "speaker", int sample_rate = 16000);
    ~NemoVAD();

    // VAD 제어
    bool Start();
    bool Stop();
    bool Pause();
    bool Resume();
    bool IsPaused() const;
    bool IsRunning() const;

    // VAD 옵션 설정
    void SetOptions(const VADOptions& options);
    VADOptions GetOptions() const;

    // 결과 가져오기
    bool HasNewSpeech() const;
    //VADResult GetSpeechData();
    std::vector<int16_t>  GetSpeechData();
    std::vector<float> GetSpeechDataFloat32();

    // 콜백 설정
    using SpeechCallback = std::function<void(const VADResult&)>;
    void SetSpeechCallback(SpeechCallback callback);
    void RunCallback(VADResult &res);

    // 리샘플링 : 16K로 변경 (int16_t 사용)
    std::vector<int16_t> ResampleTo16K(const std::vector<int16_t>& input, int inputRate);

    // [추가] 외부 PCM 입력 (생성 시 device = "external"). Start() 뒤에 호출한다. 판정 로직은 장치 캡처와 같다.
    bool FeedPcm(const int16_t* data, size_t frames, int sample_rate, int channels, int timeout_ms = -1);
    bool FeedPcm(const float* data, size_t frames, int sample_rate, int channels, int timeout_ms = -1);
    // [추가] 아직 VAD가 처리하지 않은 입력 샘플 수 / Start 이후 VAD가 처리한 누적 샘플 수
    size_t PendingSamples() const;
    int64_t ProcessedSamples() const { return processed_samples_; }
    // [추가 TASK_15] Start 실패·캡처 오류 사유(없으면 빈 문자열)
    std::string LastError() const;

private:
    std::atomic<int64_t> processed_samples_{ 0 };  // [추가] VAD 스레드가 읽은 누적 샘플 수

private:
#ifdef SPEECH_RECORDING
    AudioRecorder recorder_; // 녹음 ( 디버그용 )
#endif
    std::unique_ptr<NemoAudioReader> audio_reader_;
    //std::unique_ptr<VadData> vad_data_;
    VADOptions options_;
    //CheckVoice vad_;
    VadInst* vad_handle_; // WebRTC VAD 핸들

    std::atomic<bool> is_running_;
    std::thread vad_thread_;
    std::mutex result_mutex_;

    float voiced_duration_;          // 음성 프레임 카운터
    float silence_duration_;         // 무음 프레임 카운터
    int sample_rate_;             // 샘플레이트
    int sample_rate_ms_;         // ms당 샘플 수
    int frame_size_;                // 10ms 더미 프레임 사이즈
    std::atomic<bool> has_new_speech_;

    std::deque<std::pair<std::vector<int16_t>, bool>> ring_buffer_;
    std::vector<int16_t> current_speech_buffer_;
    VADResult speech_result_;

    SpeechCallback speech_callback_;

    void ProcessThreadFunc();
    // [추가 TASK_15] 구간 방출(결과 저장은 result_mutex_ 안, 콜백은 락 밖). audio는 비우고 seg_start는 end로 옮긴다
    void EmitSegment(std::vector<int16_t>& audio, int64_t& seg_start, int64_t end, int voiced_ms);
    double GetCurrentTimestamp() const;
};

// 유틸리티 함수들
namespace NemoUtils {
    // Float 오디오 데이터를 Int16으로 변환
    std::vector<int16_t> FloatToInt16(const std::vector<float>& float_data);
    void FloatToInt16(const float* float_data, const size_t total_samples, std::vector<int16_t>& output_data);

    // Int16 오디오 데이터를 Float으로 변환
    std::vector<float> Int16ToFloat(const std::vector<int16_t>& int_data);

    // Float 데이터를 Int16 모노(0번 채널만)로 변환하는 SIMD 최적화 함수
    void FloatToInt16Mono(const float* float_data, size_t total_frames, int channels, std::vector<int16_t>& output_data);

    // 기본적인 스칼라 리샘플링
    void FloatToInt16Mono_basic(const float* float_data, size_t total_frames, int channels, std::vector<int16_t>& output_data);

    // 품질을 개선시킨 리샘플링
    void FloatToInt16Mono_simple(const float* float_data, size_t total_frames, int channels, std::vector<int16_t>& output_data);

    // 16비트 PCM 데이터를 Int16 모노(0번 채널만)로 변환
    void Pcm16ToInt16Mono(const int16_t* pcm_data, size_t total_frames, int channels, std::vector<int16_t>& output_data);

    // 32비트 PCM 데이터를 Int16 모노(0번 채널만)로 변환
    void Pcm32ToInt16Mono(const int32_t* pcm_data, size_t total_frames, int channels, std::vector<int16_t>& output_data);

    // 24비트 PCM 데이터를 Int16 모노(0번 채널만)로 변환
    void Pcm24ToInt16Mono(const uint8_t* pcm_data, size_t total_frames, int channels, std::vector<int16_t>& output_data);

    // 모노로 변환
    std::vector<int16_t> ConvertToMono(const std::vector<int16_t>& multi_channel_data, int channels);
    std::vector<int16_t> ConvertToMonoFirstChannel(const std::vector<int16_t>& multi_channel_data, int channels);

    std::vector<int16_t> DoubleValue(std::vector<int16_t>& in);
}

#endif // NEMO_VAD_H