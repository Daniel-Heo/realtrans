#define NOMINMAX
#include "nemo_vad.h"
#include "AudioDevice.h"  // 변경: AudioDevice 대신 WasapiLoopbackDevice 사용
#include <chrono>
#include <iostream>
#include <algorithm>
#include <cmath>
#include <windows.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <vector>
#ifdef small   // [추가] rpcndr.h(#define small char)가 xsimd 13의 변수명 small과 충돌
#undef small
#endif
#include <xsimd/xsimd.hpp>
#include "AudioResampler.h"  // [추가] 외부 입력 변환
// #include <cstring>

namespace {
    // [추가] 외부 입력(FeedPcm) 튜닝 값
    constexpr size_t kExtPendingLimitNum = 1;  // 링버퍼 대기 상한 = 용량 * Num / Den (덮어쓰기 방지)
    constexpr size_t kExtPendingLimitDen = 2;
    constexpr size_t kExtFeedChunk = 1600;     // 한 번에 넣는 샘플 수(16kHz 100ms)
    constexpr int kExtWaitMs = 2;              // 여유 대기 간격(ms)
    // [수정 TASK_15] 루프백 무패킷 0 채움(kLoopbackIdleMs)은 AudioDevice.cpp 한 곳으로 옮김

    // [추가 TASK_15] 장치 캡처가 받는 장치 종류 이름("external"은 별도 처리). 그 밖의 이름은 시작 실패
    bool IsKnownCaptureDevice(const std::string& type) {
        return type == "speaker" || type == "mic" || type == "microphone";
    }

    // [추가 TASK_15] int16 포화 변환(SIMD·스칼라 경로 공통)
    inline int16_t SaturateInt16(int32_t v) {
        return static_cast<int16_t>(std::max(-32768, std::min(32767, v)));
    }
}

/* -----------------------------------------------------------------
 * AudioRingBuffer
 * ---------------------------------------------------------------*/
AudioRingBuffer::AudioRingBuffer(int sampleRate)
    : buffer_size_(sampleRate)  // 1초 분량
    , write_position_(0)
    , read_position_(0)
{

    // 16kHz 이외의 샘플레이트 처리
    if (sampleRate != 16000) {
        std::cerr << "경고: 현재 구현은 16kHz 샘플레이트에 최적화되어 있습니다." << std::endl;
        buffer_size_ = 16000;  // 고정 배열 크기로 제한
    }

    Reset();
}

AudioRingBuffer::~AudioRingBuffer() {
    // 고정 배열 사용으로 별도 메모리 해제 필요 없음
}

bool AudioRingBuffer::Insert(const int16_t* data, size_t size) {
    if (!data || size == 0) {
        return false;
    }

    // 쓰기 작업에 대한 동기화
    std::lock_guard<std::mutex> lock(buffer_mutex_);

    size_t samples_written = 0;

    while (samples_written < size) {
        // 현재 버퍼의 남은 공간 계산
        size_t space_available = buffer_size_ - write_position_;
        // 이번에 쓸 데이터 크기 계산
        size_t chunk_size = std::min(space_available, size - samples_written);

        // 데이터 복사
        std::memcpy(
            &audio_buffers_[write_position_],
            &data[samples_written],
            chunk_size * sizeof(int16_t)
        );

        // 포인터 업데이트
        samples_written += chunk_size;
        write_position_ += chunk_size;

        // 버퍼가 다 찼으면 처음 버퍼로 이동
        if (write_position_ >= buffer_size_) {
            write_position_ = 0;
        }
    }

    return true;
}

bool AudioRingBuffer::Read(int16_t* output, size_t size) {
    if (!output || size == 0) {
        return false;
    }

    // 읽기 작업에 대한 동기화
    std::lock_guard<std::mutex> lock(buffer_mutex_);

    // 읽기 사이즈 계산
    int read_available_cnt;

    // 읽기가 앞에 있는 경우
    if (read_position_  <= write_position_) {
        read_available_cnt = write_position_ - read_position_;
    }
    // 읽기가 뒤에 있는 경우
    else {
        read_available_cnt = buffer_size_ - read_position_+ write_position_;
    }

    if (read_available_cnt < size) return false;

    size_t samples_read = 0;

    while (samples_read < size) {
        // 실제로 읽을 데이터 양 계산
        size_t chunk_size = std::min(buffer_size_- read_position_, size - samples_read);

        // 데이터 복사
        std::memcpy(
            &output[samples_read],
            &audio_buffers_[read_position_],
            chunk_size * sizeof(int16_t)
        );

        // 포인터 업데이트
        samples_read += chunk_size;
        read_position_ += chunk_size;

        // 버퍼의 끝에 도달했거나 현재 버퍼의 모든 데이터를 읽은 경우
        if (read_position_ >= buffer_size_) {
            // 버퍼의 끝에 도달한 경우 처음 위치로
            read_position_ = 0;
        }
    }

    return true;
}

void AudioRingBuffer::Reset() {
    // 위치 초기화
    write_position_ = 0;
    read_position_ = 0;

    // 버퍼 내용 초기화 (선택적)
    std::memset(audio_buffers_, 0, sizeof(audio_buffers_));
}

/* -----------------------------------------------------------------
 * NemoAudioReader
 * ---------------------------------------------------------------*/
// NemoAudioReader 클래스 구현 - WASAPI Loopback 버전
NemoAudioReader::NemoAudioReader(const std::string& device_type, int sample_rate)
    : device_type_(device_type),
    sample_rate_(sample_rate),
    frame_size_(sample_rate * 20 / 1000),  // 20ms 프레임 크기
    is_running_(false),
    is_paused_(false),
    is_microphone_(false),
    ring_buffer_(nullptr)
{
    // [추가] 외부 입력 모드: 장치를 만들지 않고 링버퍼만 쓴다
    if (device_type_ == kNemoExternalDevice) {
        is_external_ = true;
        device_info = {};
        device_info.name = kNemoExternalDevice;
        device_info.channels = 1;
        device_info.sample_rate = sample_rate_;
        device_sample_rate_ = sample_rate_;
        device_frame_size_ = frame_size_;
        ring_buffer_ = std::make_unique<AudioRingBuffer>(sample_rate_);
        return;
    }

    // 링버퍼 생성 (샘플 레이트에 맞춰서 1초 분량의 버퍼 크기 설정)
    ring_buffer_ = std::make_unique<AudioRingBuffer>(sample_rate_);

    // [추가 TASK_15] 모르는 장치 이름이면 장치를 만들지 않는다(Start가 false와 사유를 돌려준다)
    if (!IsKnownCaptureDevice(device_type_)) {
        SetLastError("알 수 없는 오디오 장치 종류: " + device_type_);
        device_info = {};
        device_sample_rate_ = sample_rate_;
        device_frame_size_ = frame_size_;
        return;
    }

    // 장치 타입에 따라 적절한 객체 생성
    audio_device_ = std::make_shared<AudioDevice>(device_type_);

    // 오디오 디바이스 초기화
    InitializeDeviceByType();

    device_info = GetCurrentDevice();
    device_sample_rate_ = device_info.sample_rate;
    device_frame_size_ = device_sample_rate_ * 20 / 1000; // (예: 48000 * 20 / 1000 = 960)
}

NemoAudioReader::~NemoAudioReader() {
    Stop();
    // 장치 해제
    if (audio_device_) {
        audio_device_.reset();
    }
}

void NemoAudioReader::InitializeDeviceByType() {
    if (!audio_device_) {
        std::cerr << "No microphone device was created." << std::endl;
        return;
    }

    // 오디오 장치 초기화
    audio_device_->Initialize(sample_rate_);

    // 기본 오디오 장치 선택
    if (!audio_device_->SelectDefaultDevice()) {
        if (!audio_device_->SelectFirstDevice()) {
            std::cerr << "Failed to select default device. Trying first device." << std::endl;
        }
    }
}

bool NemoAudioReader::SetDeviceType(const std::string& device_type) {
    // 이미 실행 중이면 중지
    bool was_running = is_running_;
    if (was_running) {
        Stop();
    }

    device_type_ = device_type;

    // 기존 장치들 해제
    audio_device_.reset();

    // [추가] 외부 입력 모드로 전환
    const bool was_external = is_external_;
    is_external_ = (device_type_ == kNemoExternalDevice);
    if (is_external_) {
        device_info = {};
        device_info.name = kNemoExternalDevice;
        device_info.channels = 1;
        device_info.sample_rate = sample_rate_;
        device_sample_rate_ = sample_rate_;
        device_frame_size_ = frame_size_;
        return was_running ? Start() : true;
    }

    // [추가 TASK_15] 모르는 장치 이름이면 장치 없이 둔다(Start가 false와 사유를 돌려준다)
    if (!IsKnownCaptureDevice(device_type_)) {
        SetLastError("알 수 없는 오디오 장치 종류: " + device_type_);
        return was_running ? Start() : false;
    }

    // 새로운 장치 타입에 따른 생성
    audio_device_ = std::make_shared<AudioDevice>(device_type_);

    // 새로운 장치 초기화
    InitializeDeviceByType();

    // [추가] 외부 입력에서 장치로 돌아온 경우 장치 정보 갱신
    if (was_external) {
        device_info = GetCurrentDevice();
        device_sample_rate_ = device_info.sample_rate;
        device_frame_size_ = device_sample_rate_ * 20 / 1000;
    }

    // 이전에 실행 중이었다면 다시 시작
    if (was_running) {
        return Start();
    }

    return true;
}

AudioDeviceInfo NemoAudioReader::GetCurrentDevice() const {
    if (is_external_) {
        return device_info;  // [추가] 외부 입력 모드
    }
    if (!audio_device_) {
        return {};
    }
    return audio_device_->GetCurrentDeviceInfo();
}

bool NemoAudioReader::Start() {
    if (is_running_) {
        return true;  // 이미 실행 중
    }

    is_paused_ = false;

    // 링버퍼 초기화
    if (ring_buffer_) {
        ring_buffer_->Reset();
    }

    // [추가] 외부 입력 모드는 캡처 스레드·장치 없음
    if (is_external_) {
        is_running_ = true;
        return true;
    }

    // [수정 TASK_15] 장치 시작 → 성공했을 때만 캡처 스레드 시작(부분 시작 상태를 만들지 않는다)
    if (!audio_device_) {
        if (LastError().empty()) {
            SetLastError("오디오 장치가 없습니다: " + device_type_);
        }
        return false;
    }
    if (!audio_device_->Start()) {
        SetLastError("오디오 장치 시작 실패: " + audio_device_->LastError());
        std::cerr << "NemoAudioReader::Start: " << LastError() << std::endl;
        return false;
    }
    SetLastError(std::string());

    is_running_ = true;
    capture_thread_ = std::thread(&NemoAudioReader::CaptureThreadFunc, this);

    return true;
}

void NemoAudioReader::SetLastError(const std::string& msg) {
    std::lock_guard<std::mutex> lock(error_mutex_);
    last_error_ = msg;
}

std::string NemoAudioReader::LastError() const {
    std::lock_guard<std::mutex> lock(error_mutex_);
    return last_error_;
}

bool NemoAudioReader::Stop() {
    if (!is_running_) {
        return true;  // 이미 중지됨
    }

    is_running_ = false;

    // 스레드가 실행 중이면 종료 대기
    if (capture_thread_.joinable()) {
        capture_thread_.join();
    }

    // [추가] 외부 입력 모드는 장치 없음
    if (is_external_) {
        // FeedPcm 대기 중인 호출이 끝날 때까지 기다린다(is_running_=false로 곧 빠져나옴)
        std::lock_guard<std::mutex> lock(feed_mutex_);
        return true;
    }

    audio_device_->Stop();

    return true;
}

bool NemoAudioReader::Pause() {
    if (!is_running_ || is_paused_) {
        return false;
    }

    is_paused_ = true;
    return true;
}

bool NemoAudioReader::Resume() {
    if (!is_running_ || !is_paused_) {
        return false;
    }

    is_paused_ = false;
    return true;
}

bool NemoAudioReader::IsPaused() const {
    return is_paused_;
}

bool NemoAudioReader::IsRunning() const {
    return is_running_;
}

std::vector<int16_t> NemoAudioReader::GetFrame() {
    if (!ring_buffer_) {
        return {};
    }

    // 데이터를 저장할 벡터 생성
    std::vector<int16_t> frame_data(frame_size_);
    //frame_data.resize(frame_size_);

    // 링버퍼에서 데이터 읽기
    if (ring_buffer_->Read(frame_data.data(), frame_size_)) {
        return frame_data;
    }

    return {};  // 읽기 실패
}

void NemoAudioReader::CaptureThreadFunc() {
    //std::vector<int16_t> frame_data;
    std::vector<int16_t> frame_data;
    frame_data.reserve(device_frame_size_ * 4);  // 여유 있게 메모리 할당
    bool capture_success = false;
    // [수정 TASK_15] 루프백 무패킷 구간 0 채움은 AudioDevice::CaptureAudioFrame 한 곳에서 한다(상한 있음).
    // 캡처 오류는 0으로 덮지 않고 LastError에 남긴다(같은 오류는 한 번만 출력).
    bool error_reported = false;
    while (is_running_) {
        if (!is_paused_) {
            capture_success = false;

            // 장치 타입에 따른 캡처 처리
            if (audio_device_) {
                frame_data.resize(0);
                capture_success = audio_device_->CaptureAudioFrame(device_frame_size_, frame_data);

                if (capture_success && !frame_data.empty()) {
                    // 링버퍼에 데이터 추가
                    //printf("+");
                    if (ring_buffer_) {
                        ring_buffer_->Insert(frame_data.data(), frame_data.size());
                    }
                    frame_data.resize(0);  // 버퍼 초기화
                }
                if (audio_device_->HasCaptureError() && !error_reported) {
                    SetLastError(audio_device_->LastError());
                    std::cerr << "NemoAudioReader: " << audio_device_->LastError() << std::endl;
                    error_reported = true;
                }
            }
        }
        else if (audio_device_) {
            audio_device_->ResetIdleClock();  // 일시정지 동안은 채우지 않는다
        }

        // 프레임 속도 맞추기 위한 지연
        std::this_thread::sleep_for(std::chrono::milliseconds(20)); // 10ms에 한번 20ms의 데이터를 요청한다.
    }
}

/* -----------------------------------------------------------------
 * [추가] 외부 PCM 입력 (device_type == "external")
 * ---------------------------------------------------------------*/
size_t AudioRingBuffer::Available() const {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    if (read_position_ <= write_position_) {
        return write_position_ - read_position_;
    }
    return buffer_size_ - read_position_ + write_position_;
}

size_t NemoAudioReader::PendingSamples() const {
    return ring_buffer_ ? ring_buffer_->Available() : 0;
}

bool NemoAudioReader::PrepareExternalResampler(int sample_rate, int channels, int sample_fmt) {
    if (ext_resampler_ && ext_rate_ == sample_rate && ext_channels_ == channels && ext_fmt_ == sample_fmt) {
        return true;
    }
    if (!ext_resampler_) {
        ext_resampler_ = std::make_unique<AudioResampler>();
    }
    if (!ext_resampler_->Initialize(sample_rate, channels, static_cast<AVSampleFormat>(sample_fmt))) {
        ext_rate_ = 0;
        return false;
    }
    ext_rate_ = sample_rate;
    ext_channels_ = channels;
    ext_fmt_ = sample_fmt;
    return true;
}

bool NemoAudioReader::FeedConverted(const int16_t* data, size_t size, int timeout_ms) {
    if (!ring_buffer_) {
        return false;
    }
    // 링버퍼가 꽉 차서 덮어쓰지 않도록 대기 상한을 둔다
    const size_t limit = ring_buffer_->Capacity() * kExtPendingLimitNum / kExtPendingLimitDen;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms < 0 ? 0 : timeout_ms);
    size_t done = 0;
    while (done < size) {
        if (!is_running_ || is_paused_) {
            return false;
        }
        const size_t chunk = std::min(kExtFeedChunk, size - done);
        if (ring_buffer_->Available() + chunk > limit) {
            if (timeout_ms >= 0 && std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(kExtWaitMs));
            continue;
        }
        ring_buffer_->Insert(data + done, chunk);
        done += chunk;
    }
    return true;
}

bool NemoAudioReader::FeedPcm(const int16_t* data, size_t frames, int sample_rate, int channels, int timeout_ms) {
    if (!is_external_ || !data || frames == 0 || channels <= 0 || sample_rate <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(feed_mutex_);
    if (sample_rate == sample_rate_ && channels == 1) {
        return FeedConverted(data, frames, timeout_ms);
    }
    if (!PrepareExternalResampler(sample_rate, channels, AV_SAMPLE_FMT_S16)) {
        return false;
    }
    ext_buf_.resize(0);
    if (!ext_resampler_->Resample(data, frames, ext_buf_)) {
        return false;
    }
    return ext_buf_.empty() ? true : FeedConverted(ext_buf_.data(), ext_buf_.size(), timeout_ms);
}

bool NemoAudioReader::FeedPcm(const float* data, size_t frames, int sample_rate, int channels, int timeout_ms) {
    if (!is_external_ || !data || frames == 0 || channels <= 0 || sample_rate <= 0) {
        return false;
    }
    std::lock_guard<std::mutex> lock(feed_mutex_);
    ext_buf_.resize(0);
    if (sample_rate == sample_rate_ && channels == 1) {
        ext_buf_.resize(frames);  // FloatToInt16은 출력 크기를 미리 잡아야 한다
        NemoUtils::FloatToInt16(data, frames, ext_buf_);
    }
    else {
        if (!PrepareExternalResampler(sample_rate, channels, AV_SAMPLE_FMT_FLT)) {
            return false;
        }
        if (!ext_resampler_->Resample(data, frames, ext_buf_)) {
            return false;
        }
    }
    return ext_buf_.empty() ? true : FeedConverted(ext_buf_.data(), ext_buf_.size(), timeout_ms);
}

/* -----------------------------------------------------------------
 * NemoVAD
 * ---------------------------------------------------------------*/
// NemoVAD 클래스 구현
NemoVAD::NemoVAD(int aggressiveness, const std::string& device, int sample_rate)
    : is_running_(false),
    voiced_duration_(0),
    silence_duration_(0),
    sample_rate_(sample_rate),
    has_new_speech_(false),
    vad_handle_(nullptr) {
    // 오디오 리더 생성
    audio_reader_ = std::make_unique<NemoAudioReader>(device, sample_rate);

    // VAD 초기화
    vad_handle_ = WebRtcVad_Create();
    if (vad_handle_ == 0) {
        std::cerr << "Failed to create VAD instance." << std::endl;
        return;
    }
    if (WebRtcVad_Init(vad_handle_) != 0) {
        std::cerr << "Failed to initialize VAD." << std::endl;
        return; // 초기화 실패
    }
    if (aggressiveness < 0 || aggressiveness > 3) {
        std::cerr << "Failed to set VAD mode. invalidate mode" << std::endl;
        return; // 유효하지 않은 핸들 또는 모드
    }
    if (WebRtcVad_set_mode(vad_handle_, aggressiveness) != 0) {
        std::cerr << "Failed to set VAD mode." << std::endl;
        return; // 모드 설정 실패
    }

    sample_rate_ms_ = sample_rate / 1000;
    frame_size_ = sample_rate / 50; // 20ms dummy

    // 기본 옵션 설정
    options_.frame_duration_ms = 20;  // 20ms 프레임
    options_.frame_size = sample_rate * options_.frame_duration_ms / 1000;  // 20ms 시간의 프레임
    options_.voiced_duration_min_ms = 500;  // 최소 0.5초
    options_.voiced_duration_mid_ms = 3000;  // 음성이 끊어지면 바로 끊기 시작 시간 : 3초
    options_.voiced_duration_max_ms = 5000;  // 최대 5초
    options_.silence_duration_min_ms = 300;  // 최소 무음 0.3초

#ifdef SPEECH_RECORDING
    recorder_.StartRecording();
#endif
}

NemoVAD::~NemoVAD() {
    Stop();
    if (vad_handle_ != nullptr) {
        WebRtcVad_Free(vad_handle_);
        vad_handle_ = nullptr;
    }
#ifdef SPEECH_RECORDING
    recorder_.StopRecording();
#endif
}

bool NemoVAD::Start() {
    if (is_running_) {
        return true;  // 이미 실행 중
    }

    // 오디오 리더 시작
    if (!audio_reader_->Start()) {
        return false;
    }

    is_running_ = true;
    voiced_duration_ = 0;
    silence_duration_ = 0;
    has_new_speech_ = false;
    processed_samples_ = 0;  // [추가]

    // VAD 처리 스레드 시작
    vad_thread_ = std::thread(&NemoVAD::ProcessThreadFunc, this);

    return true;
}

bool NemoVAD::Stop() {
    if (!is_running_) {
        return true;  // 이미 중지됨
    }

    is_running_ = false;

    // 오디오 리더 중지
    audio_reader_->Stop();

    // 스레드가 실행 중이면 종료 대기
    if (vad_thread_.joinable()) {
        vad_thread_.join();
    }

    return true;
}

bool NemoVAD::Pause() {
    if (!is_running_) {
        return false;
    }

    return audio_reader_->Pause();
}

bool NemoVAD::Resume() {
    if (!is_running_) {
        return false;
    }

    return audio_reader_->Resume();
}

std::string NemoVAD::LastError() const {  // [추가 TASK_15]
    return audio_reader_ ? audio_reader_->LastError() : std::string();
}

bool NemoVAD::IsPaused() const {
    return audio_reader_->IsPaused();
}

bool NemoVAD::IsRunning() const {
    return is_running_;
}

void NemoVAD::SetOptions(const VADOptions& options) {
    options_ = options;
}

VADOptions NemoVAD::GetOptions() const {
    return options_;
}

bool NemoVAD::HasNewSpeech() const {
    return has_new_speech_;
}

std::vector<int16_t>  NemoVAD::GetSpeechData() {
    std::lock_guard<std::mutex> lock(result_mutex_);

    // 새 음성 데이터가 없으면 빈 결과 반환
    if (!has_new_speech_) {
        return {};
    }

    has_new_speech_ = false;
    return speech_result_.audio_data;
}

// nemo_vad.cpp에 다음 함수 구현 추가
std::vector<float> NemoVAD::GetSpeechDataFloat32() {
    std::lock_guard<std::mutex> lock(result_mutex_);

    // 새 음성 데이터가 없으면 빈 결과 반환
    if (!has_new_speech_) {
        return {};
    }

    // 원본 int16_t 데이터 가져오기
    const std::vector<int16_t>& audio_data = speech_result_.audio_data;
    
    // 비어있는 데이터 처리
    if (audio_data.empty()) {
        has_new_speech_ = false;
        return {};
    }
    
    // 결과 벡터 초기화
    std::vector<float> float_data(audio_data.size());
    
    // SIMD 타입 정의
    using batch_float_type = xsimd::batch<float>;
    constexpr size_t simd_size = batch_float_type::size;
    
    // 최대 절대값 찾기 - SIMD 최적화 버전
    float max_abs_value = 0.0f;
    size_t i = 0;
    
    // 최대값을 저장할 SIMD 배치 초기화
    batch_float_type max_batch = batch_float_type(0.0f);
    
    // SIMD 블록으로 처리
    for (; i + simd_size <= audio_data.size(); i += simd_size) {
        // 임시 float 배열에 데이터 로드
        alignas(32) float temp_data[simd_size];
        
        // int16_t에서 float로 명시적 변환
        for (size_t j = 0; j < simd_size; ++j) {
            temp_data[j] = static_cast<float>(audio_data[i + j]);
        }
        
        // 배치 로드
        auto data_batch = xsimd::load_aligned(temp_data);
        
        // 절대값 계산
        auto abs_batch = xsimd::abs(data_batch);
        
        // 최대값 갱신
        max_batch = xsimd::max(max_batch, abs_batch);
    }
    
    // SIMD 배치에서 최대값 추출
    alignas(32) float max_values[simd_size];
    xsimd::store_aligned(max_values, max_batch);
    
    for (size_t j = 0; j < simd_size; ++j) {
        if (max_values[j] > max_abs_value) {
            max_abs_value = max_values[j];
        }
    }
    
    // 남은 요소들 스칼라 처리하여 최대값 계산
    for (; i < audio_data.size(); ++i) {
        float abs_val = std::abs(static_cast<float>(audio_data[i]));
        if (abs_val > max_abs_value) {
            max_abs_value = abs_val;
        }
    }
    
    // 정규화 스케일 계산 (0으로 나누기 방지)
    float scale = (max_abs_value > 0.0f) ? (1.0f / max_abs_value) : 0.0f;
    
    // SIMD를 사용한 정규화
    i = 0;
    auto scale_batch = batch_float_type(scale);
    
    // 메인 SIMD 루프
    for (; i + simd_size <= audio_data.size(); i += simd_size) {
        // 임시 float 배열에 데이터 로드
        alignas(32) float temp_data[simd_size];
        
        // int16_t에서 float로 명시적 변환
        for (size_t j = 0; j < simd_size; ++j) {
            temp_data[j] = static_cast<float>(audio_data[i + j]);
        }
        
        // 배치 로드
        auto data_batch = xsimd::load_aligned(temp_data);
        
        // 정규화
        auto result_batch = data_batch * scale_batch;
        
        // 결과 저장
        xsimd::store_aligned(&float_data[i], result_batch);
    }
    
    // 남은 요소들 스칼라 처리
    for (; i < audio_data.size(); ++i) {
        float_data[i] = static_cast<float>(audio_data[i]) * scale;
    }
    
    has_new_speech_ = false;
    return float_data;
}

void NemoVAD::SetSpeechCallback(SpeechCallback callback) {
    speech_callback_ = callback;
}

// [추가] 외부 PCM 입력
bool NemoVAD::FeedPcm(const int16_t* data, size_t frames, int sample_rate, int channels, int timeout_ms) {
    if (!is_running_) {
        return false;
    }
    return audio_reader_->FeedPcm(data, frames, sample_rate, channels, timeout_ms);
}

bool NemoVAD::FeedPcm(const float* data, size_t frames, int sample_rate, int channels, int timeout_ms) {
    if (!is_running_) {
        return false;
    }
    return audio_reader_->FeedPcm(data, frames, sample_rate, channels, timeout_ms);
}

size_t NemoVAD::PendingSamples() const {
    return audio_reader_->PendingSamples();
}

std::vector<int16_t> NemoVAD::ResampleTo16K(const std::vector<int16_t>& input, int inputRate) {
    const int targetRate = 16000;
    if (inputRate < 1000 || inputRate > 192000) return std::vector<int16_t>(); // 비정상 입력 방지

    if (inputRate == targetRate) {
        return input;
    }

    float ratio = static_cast<float>(targetRate) / static_cast<float>(inputRate);
    size_t outputSize = static_cast<size_t>(input.size() * ratio);
    std::vector<int16_t> output(outputSize, 0);

    // SIMD 타입 정의
    using simd_type = xsimd::simd_type<float>;
    constexpr size_t simd_size = simd_type::size;

    // SIMD 처리
    size_t i = 0;
    for (; i + simd_size <= outputSize; i += simd_size) {
        // 소스 위치 계산을 위한 배열
        alignas(32) float positions[simd_size];
        for (size_t j = 0; j < simd_size; ++j) {
            positions[j] = (i + j) / ratio;
        }

        // SIMD 벡터로 로딩
        auto pos_vec = xsimd::load_aligned(positions);

        // 정수 인덱스와 소수 부분 분리
        auto idx_vec = xsimd::floor(pos_vec);
        auto frac_vec = pos_vec - idx_vec;

        // 인덱스들을 스칼라로 추출해서 값 가져오기
        alignas(32) float val1_arr[simd_size];
        alignas(32) float val2_arr[simd_size];

        for (size_t j = 0; j < simd_size; ++j) {
            size_t srcIdx = static_cast<size_t>(positions[j]);
            if (srcIdx + 1 < input.size()) {
                val1_arr[j] = static_cast<float>(input[srcIdx]);
                val2_arr[j] = static_cast<float>(input[srcIdx + 1]);
            }
            else if (srcIdx < input.size()) {
                val1_arr[j] = static_cast<float>(input[srcIdx]);
                val2_arr[j] = static_cast<float>(input[srcIdx]);
            }
            else {
                val1_arr[j] = 0.0f;
                val2_arr[j] = 0.0f;
            }
        }

        // SIMD 벡터로 로딩
        auto val1_vec = xsimd::load_aligned(val1_arr);
        auto val2_vec = xsimd::load_aligned(val2_arr);

        // 선형 보간 계산
        auto one_minus_frac = 1.0f - frac_vec;
        auto interpolated = xsimd::fma(val1_vec, one_minus_frac, val2_vec * frac_vec);

        // 2배 스케일링
        interpolated = interpolated * 2.0f;

        // 반올림 후 정수로 변환
        auto rounded = xsimd::round(interpolated);

        // Int16으로 변환
        alignas(32) int32_t int_results[simd_size];
        xsimd::store_aligned(int_results, xsimd::to_int(rounded));

        // output 배열에 저장
        for (size_t j = 0; j < simd_size; ++j) {
            output[i + j] = SaturateInt16(int_results[j]);
        }
    }

    // 나머지 스칼라 처리
    for (; i < outputSize; i++) {
        float srcPos = i / ratio;
        size_t srcIdx = static_cast<size_t>(srcPos);
        float frac = srcPos - srcIdx;

        if (srcIdx + 1 < input.size()) {
            // 선형 보간
            int16_t val1 = input[srcIdx];
            int16_t val2 = input[srcIdx + 1];
            float interpolated = val1 * (1.0f - frac) + val2 * frac;
            output[i] = SaturateInt16(static_cast<int32_t>(std::round(interpolated)) * 2);  // [수정 TASK_15] SIMD 경로처럼 클램프
        }
        else if (srcIdx < input.size()) {
            // 마지막 샘플
            output[i] = SaturateInt16(static_cast<int32_t>(input[srcIdx]) * 2);  // [수정 TASK_15] 클램프
        }
    }

    return output;
}

void NemoVAD::RunCallback(VADResult &res) {
    // Python GIL 획득
    //PyGILState_STATE gstate = PyGILState_Ensure();
    
    //try {
        speech_callback_(res);
    //} catch (...) {
        // 예외 처리
    //}
    
    // GIL 해제
    //PyGILState_Release(gstate);
}

// [추가 TASK_15] 구간 방출 공통(이전 4벌 복사). 결과 저장만 result_mutex_ 안에서, 콜백은 락을 놓은 뒤 호출한다
// (콜백 안의 큐 락과 result_mutex_ 사이 락 순서 의존·지연을 없앤다)
void NemoVAD::EmitSegment(std::vector<int16_t>& audio, int64_t& seg_start, int64_t end, int voiced_ms) {
    VADResult res;
    res.audio_data.swap(audio);       // 수집 버퍼를 그대로 넘기고(복사 없음) 수집 버퍼는 새로 잡는다
    audio.reserve(res.audio_data.capacity());
    res.start_sample = seg_start;
    res.end_sample = end;
    res.duration = voiced_ms / 1000.0;  // 초 단위로 변환
    seg_start = end;                    // 트리거가 유지되면 다음 구간 시작
    {
        std::lock_guard<std::mutex> lock(result_mutex_);
        speech_result_ = res;
        has_new_speech_ = true;
    }
    if (speech_callback_) {
        RunCallback(res);
    }
}

void NemoVAD::ProcessThreadFunc() {
    const int frame_ms = options_.frame_duration_ms;
    const int max_voiced_ms = options_.voiced_duration_max_ms;
    const int mid_voiced_ms = options_.voiced_duration_mid_ms;
    const int min_voiced_ms = options_.voiced_duration_min_ms;
    const int min_silence_ms = options_.silence_duration_min_ms;
    const float ratio = options_.ratio;

    bool triggered = false;
    std::vector<int16_t> collect_audio;
    std::vector<int16_t> frame;
    std::vector<int16_t> rtc_buf;
    std::deque<std::pair<std::vector<int16_t>, bool>> ring_buffer;
    std::deque<bool> is_speech_buffer;
    int voiced_duration = 0;   // ms 단위로 추적
    int silence_duration = 0;  // ms 단위로 추적
    int ring_buffer_size = 20;
    int half_ring_buffer_size = ring_buffer_size / 2;
    bool is_speech;
    int64_t seg_start = 0;     // [추가] 현재 구간 시작 샘플
    int64_t pos = 0;           // [추가] 현재 프레임 끝 샘플

    collect_audio.reserve(sample_rate_ * 6); // 5초분 사전 할당

    while (is_running_) {
        // 프레임 가져오기 (int16_t 데이터)
        frame = audio_reader_->GetFrame();

        if (!frame.empty()) {
            // 녹화 ( 디버깅 )
#ifdef SPEECH_RECORDING
            recorder_.ProcessAudioFrame(frame.data(), frame.size());
#endif

            // 최소 프레임 크기 확인 (10ms 보다 작으면 skip)
            if (frame.size() < frame_size_) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            // 프레임 지속 시간 계산 (ms)
            int frame_duration = frame.size() / sample_rate_ms_;
            processed_samples_ += static_cast<int64_t>(frame.size());  // [추가] 누적 위치
            pos = processed_samples_;

            // 직접 int16_t 데이터를 사용하여 VAD 처리
            is_speech = false;
            //if (WebRtcVad_ValidRateAndFrameLength(sample_rate_, frame.size()) >= 0) {
                rtc_buf = NemoUtils::DoubleValue(frame);
                int result = WebRtcVad_Process(vad_handle_, sample_rate_, rtc_buf.data(), rtc_buf.size());
                if (result == -1) std::cerr << "Error: WebRtcVad_Process." << std::endl;
                is_speech = (result == 1) ? true : false;
            //}
            
            //int cnt = frame.size() / 160;
            //printf("%d", cnt);
            //printf("%s", is_speech ? "#": "-");

            // 트리거되지 않은 경우 (음성 시작 감지 전)
            if (!triggered) {
                // 링 버퍼에 추가
                ring_buffer.push_back(std::make_pair(frame, is_speech));

                // 링 버퍼 크기 제한 (최대 20프레임 = 약 0.4초)
                while (ring_buffer.size() > ring_buffer_size) {
                    ring_buffer.pop_front();
                }

                // 링 버퍼에서 음성 프레임 개수 계산
                int num_voiced = 0;
                int ring_buffer_ms = 0;
                for (const auto& buffer_item : ring_buffer) {
                    ring_buffer_ms += buffer_item.first.size() / sample_rate_ms_;
                    if (buffer_item.second) {
                        num_voiced++;
                    }
                }

                // 음성 비율이 임계값을 초과하면 트리거
                if (num_voiced > ratio * ring_buffer.size() && ring_buffer.size()>= ring_buffer_size) {
                    // 트리거 활성화 및 음성 수집 시작
                    voiced_duration = ring_buffer_ms;
                    seg_start = pos - static_cast<int64_t>(ring_buffer_ms) * sample_rate_ms_;  // [추가]
                    silence_duration = 0;
                    triggered = true;

                    // 링 버퍼에서 음성 프레임만 수집
                    collect_audio.resize(0);
                    for (const auto& buffer_item : ring_buffer) {
                        if (buffer_item.second) {  // 음성 프레임만 수집
                            collect_audio.insert(
                                collect_audio.end(),
                                buffer_item.first.begin(),
                                buffer_item.first.end()
                            );
                        }
                    }

                    // 링 버퍼 초기화
                    ring_buffer.clear();
                }
            }
            // 트리거된 경우 (음성 처리 중)
            else {
                if (is_speech) {
                    // 음성 프레임 처리
                    collect_audio.insert(
                        collect_audio.end(),
                        frame.begin(),
                        frame.end()
                    );
                    voiced_duration += frame_duration;
                    silence_duration = 0;  // 음성이 감지되면 정적 지속 시간을 리셋

                    // 최대 음성 길이(5초) 초과 처리
                    if (voiced_duration > max_voiced_ms) {
                        // 음성 세션 종료 및 결과 생성
                        EmitSegment(collect_audio, seg_start, pos, voiced_duration);  // [수정 TASK_15]
                        // 상태 초기화
                        voiced_duration = 0;
                        silence_duration = 0;
                    }
                }
                else {
                    // 비음성 프레임 처리 (비음성은 추가하지 않는다)
                    voiced_duration += frame_duration;
                    silence_duration += frame_duration;

                    // 3초 이상 음성 감지 후 정적 발생 시 (10ms 이상)
                    if (voiced_duration > mid_voiced_ms && silence_duration > 10) {
                        // 음성 세션 종료 및 결과 생성
                        EmitSegment(collect_audio, seg_start, pos, voiced_duration);  // [수정 TASK_15]
                        // 상태 초기화
                        voiced_duration = 0;
                        silence_duration = 0;
                    }
                    // 최대 음성 길이(5초) 초과 처리
                    else if (voiced_duration > max_voiced_ms) {
                        // 음성 세션 종료 및 결과 생성
                        EmitSegment(collect_audio, seg_start, pos, voiced_duration);  // [수정 TASK_15]
                        // 상태 초기화
                        voiced_duration = 0;
                        silence_duration = 0;
                    }
                }

                // 링 버퍼에 추가
                is_speech_buffer.push_back(is_speech);  // 또는 false
                //ring_buffer.push_back(std::make_pair(std::vector<int16_t>{}, is_speech));

                // 링 버퍼 크기 제한
                while (is_speech_buffer.size() > ring_buffer_size) {
                    is_speech_buffer.pop_front();
                }

                // 링 버퍼에서 비음성 프레임 개수 계산
                int num_unvoiced = std::count(is_speech_buffer.begin(), is_speech_buffer.end(), false);
                //int num_unvoiced = 0;
                //for (const auto& buffer_item : ring_buffer) {
                //    if (!buffer_item.second) {
                //        num_unvoiced++;
                //    }
                //}

                // 비음성 비율이 임계값을 초과하면 트리거 해제
                // [수정 2026-12-09] 트리거 중에는 ring_buffer가 비어 있어(트리거 시 clear) 이 조건이 항상 거짓이었다.
                // 트리거 중 프레임 판정을 쌓는 is_speech_buffer로 판정한다(webrtcvad 예제 vad_collector와 같은 동작).
                if (num_unvoiced > ratio * is_speech_buffer.size() && is_speech_buffer.size() >= ring_buffer_size) {
                    // 최소 음성 길이 확인
                    if (voiced_duration >= min_voiced_ms) {
                        // 음성 세션 종료 및 결과 생성
                        EmitSegment(collect_audio, seg_start, pos, voiced_duration);  // [수정 TASK_15]
                    }

                    // 상태 초기화
                    triggered = false;
                    voiced_duration = 0;
                    silence_duration = 0;
                    collect_audio.resize(0);
                    is_speech_buffer.clear();
                }
            }
        }

        // 약간의 지연 
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
}


double NemoVAD::GetCurrentTimestamp() const {
    auto now = std::chrono::high_resolution_clock::now();
    auto duration = now.time_since_epoch();
    return std::chrono::duration<double>(duration).count();
}

/* -----------------------------------------------------------------
 * NemoUtils
 * ---------------------------------------------------------------*/
// NemoUtils 네임스페이스 구현
namespace NemoUtils {

    std::vector<int16_t> FloatToInt16(const std::vector<float>& float_data) {
        std::vector<int16_t> int16_data(float_data.size());

        for (size_t i = 0; i < float_data.size(); ++i) {
            float sample = float_data[i];

            // 클리핑 적용
            if (sample > 1.0f) sample = 1.0f;
            if (sample < -1.0f) sample = -1.0f;

            // 스케일링 적용 (float -1.0 ~ 1.0 -> int16 -32768 ~ 32767)
            int16_data[i] = static_cast<int16_t>(sample * 32767.0f);
        }

        return int16_data;
    }

    std::vector<float> Int16ToFloat(const std::vector<int16_t>& int_data) {
        std::vector<float> float_data(int_data.size());

        for (size_t i = 0; i < int_data.size(); ++i) {
            // 스케일링 적용 (int16 -32768 ~ 32767 -> float -1.0 ~ 1.0)
            float_data[i] = static_cast<float>(int_data[i]) / 32768.0f;
        }

        return float_data;
    }

    // Float 데이터를 Int16 모노(0번 채널만)로 변환하는 SIMD 최적화 함수
    void FloatToInt16Mono(const float* float_data, size_t total_frames, int channels, std::vector<int16_t>& output_data) {
        // 출력 크기 조정 (모노로 변환하므로 프레임 수와 동일)
        output_data.resize(total_frames);

        if (channels == 1) {
            // 이미 모노인 경우 간단히 변환
            FloatToInt16(float_data, total_frames, output_data);
            return;
        }

        // SIMD 타입 정의
        using simd_type = xsimd::simd_type<float>;
        constexpr size_t simd_size = simd_type::size;

        // SIMD 상수들
        const auto min_val = xsimd::broadcast(-1.0f);
        const auto max_val = xsimd::broadcast(1.0f);
        const auto scale_factor = xsimd::broadcast(32767.0f);

        size_t i = 0;

        // SIMD 처리 - 0번 채널만 추출 및 변환
        for (; i + simd_size <= total_frames; i += simd_size) {
            alignas(32) float channel0_data[simd_size];

            // 0번 채널 데이터만 추출
            for (size_t j = 0; j < simd_size; j++) {
                channel0_data[j] = float_data[(i + j) * channels];
            }

            // SIMD 벡터로 로딩
            auto vec = xsimd::load_aligned(channel0_data);

            // 클리핑: [-1.0, 1.0] 범위로 제한
            vec = xsimd::max(min_val, xsimd::min(max_val, vec));

            // 스케일링: [-1.0, 1.0] -> [-32767, 32767]
            vec = vec * scale_factor;

            // Float에서 Int로 변환
            auto int_vec = xsimd::to_int(vec);

            // 결과 저장
            alignas(32) int32_t temp_results[simd_size];
            xsimd::store_aligned(temp_results, int_vec);

            // Int32에서 Int16으로 변환하여 저장
            for (size_t j = 0; j < simd_size; j++) {
                output_data[i + j] = static_cast<int16_t>(temp_results[j]);
            }
        }

        // 나머지 스칼라 처리
        for (; i < total_frames; i++) {
            float sample = float_data[i * channels]; // 0번 채널만 사용
            // 클리핑 적용
            if (sample > 1.0f) sample = 1.0f;
            if (sample < -1.0f) sample = -1.0f;
            output_data[i] = static_cast<int16_t>(sample * 32767.0f);
        }
    }

    void FloatToInt16Mono_basic(const float* float_data, size_t total_frames, int channels, std::vector<int16_t>& output_data) {
        // 48000Hz -> 16000Hz 리샘플링 (3:1 비율)
        const int resample_ratio = 3;

        // 출력 프레임 수 계산 (다운샘플링)
        size_t output_frames = total_frames / resample_ratio;

        // 출력 버퍼 크기 조정
        output_data.resize(output_frames);

        // 리샘플링 및 변환 처리
        for (size_t i = 0; i < output_frames; i++) {
            // 원본 데이터에서의 위치 (3개 샘플마다 1개 선택)
            size_t src_idx = i * resample_ratio;

            // 채널 수에 따른 처리
            if (channels == 1) {
                // 이미 모노인 경우
                float sample = float_data[src_idx];

                // 클리핑 적용
                if (sample > 1.0f) sample = 1.0f;
                if (sample < -1.0f) sample = -1.0f;

                // float -> int16_t 변환 (32767 곱하기)
                output_data[i] = static_cast<int16_t>(sample * 32767.0f);
            }
            else {
                // 다중 채널인 경우, 모든 채널의 평균을 계산
                float mixed_sample = 0.0f;

                for (int ch = 0; ch < channels; ch++) {
                    mixed_sample += float_data[src_idx * channels + ch];
                }

                // 채널 평균 계산
                mixed_sample /= channels;

                // 클리핑 적용
                if (mixed_sample > 1.0f) mixed_sample = 1.0f;
                if (mixed_sample < -1.0f) mixed_sample = -1.0f;

                // float -> int16_t 변환 (32767 곱하기)
                output_data[i] = static_cast<int16_t>(mixed_sample * 32767.0f);
            }
        }
    }

    // 부동소수점 오디오 데이터를 16kHz 모노 Int16 형식으로 변환
    // 음성 품질 강화를 위한 처리 포함
    void FloatToInt16Mono_simple(const float* float_data, size_t total_frames, int channels, std::vector<int16_t>& output_data) {
        // 출력 버퍼 크기 설정 (모노 형식으로 프레임 수 만큼)
        output_data.resize(total_frames);

        // 간단한 설정값 (과도한 처리 제거)
        constexpr float gain = 1.0f;         // 기본 게인 (필요시 조정)
        constexpr float clip_margin = 0.05f; // 클리핑 방지를 위한 여유 공간

        // 피크 정규화를 위한 최대값 찾기 (안정적인 볼륨 조절)
        float max_peak = 0.001f; // 0으로 나누는 것 방지
        for (size_t i = 0; i < total_frames; ++i) {
            float mixed_sample = 0.0f;

            // 채널 믹싱 (간단한 평균)
            for (int ch = 0; ch < channels; ++ch) {
                mixed_sample += float_data[i * channels + ch];
            }
            mixed_sample /= channels;

            // 최대값 갱신
            float abs_sample = std::abs(mixed_sample);
            if (abs_sample > max_peak) {
                max_peak = abs_sample;
            }
        }

        // 안전한 게인 조정 (클리핑 방지)
        float gain_adjustment = 1.0f;
        if (max_peak > 0.0f) {
            // 최대값이 0.95를 넘지 않도록 조정 (여유 공간 확보)
            gain_adjustment = (1.0f - clip_margin) / max_peak;

            // 너무 큰 게인 변화는 피함 (안정성 강화)
            if (gain_adjustment > 3.0f) gain_adjustment = 3.0f;
        }

        // 최종 게인 계산
        float final_gain = gain * gain_adjustment;

        // 실제 데이터 변환 처리
        for (size_t i = 0; i < total_frames; ++i) {
            float mixed_sample = 0.0f;

            // 간단한 채널 믹싱
            if (channels == 1) {
                // 이미 모노면 그대로 사용
                mixed_sample = float_data[i];
            }
            else {
                // 모든 채널의 단순 평균
                for (int ch = 0; ch < channels; ++ch) {
                    mixed_sample += float_data[i * channels + ch];
                }
                mixed_sample /= channels;
            }

            // 게인 적용
            mixed_sample *= final_gain;

            // 하드 클리핑 (간단하고 안정적)
            if (mixed_sample > 1.0f) mixed_sample = 1.0f;
            if (mixed_sample < -1.0f) mixed_sample = -1.0f;

            // float를 int16으로 변환
            output_data[i] = static_cast<int16_t>(mixed_sample * 32767.0f);
        }
    }

    // 16비트 PCM 데이터를 Int16 모노(0번 채널만)로 변환
    void Pcm16ToInt16Mono(const int16_t* pcm_data, size_t total_frames, int channels, std::vector<int16_t>& output_data) {
        // 출력 크기 조정
        output_data.resize(total_frames);

        if (channels == 1) {
            // 이미 모노이므로 직접 복사
            std::copy(pcm_data, pcm_data + total_frames, output_data.begin());
            return;
        }

        // SIMD 타입 정의
        using simd_type = xsimd::simd_type<int16_t>;
        constexpr size_t simd_size = simd_type::size;

        size_t i = 0;

        // SIMD 처리 - 0번 채널만 추출
        for (; i + simd_size <= total_frames; i += simd_size) {
            alignas(32) int16_t channel0_data[simd_size];

            // 0번 채널 데이터만 추출
            for (size_t j = 0; j < simd_size; j++) {
                channel0_data[j] = pcm_data[(i + j) * channels];
            }

            // SIMD 벡터로 로딩 및 저장
            auto vec = xsimd::load_aligned(channel0_data);
            xsimd::store_aligned(&output_data[i], vec);
        }

        // 나머지 스칼라 처리
        for (; i < total_frames; i++) {
            output_data[i] = pcm_data[i * channels]; // 0번 채널만 사용
        }
    }

    // 32비트 PCM 데이터를 Int16 모노(0번 채널만)로 변환
    void Pcm32ToInt16Mono(const int32_t* pcm_data, size_t total_frames, int channels, std::vector<int16_t>& output_data) {
        // 출력 크기 조정
        output_data.resize(total_frames);

        // SIMD 타입 정의
        using simd_type = xsimd::simd_type<int32_t>;
        constexpr size_t simd_size = simd_type::size;

        size_t i = 0;

        // SIMD 처리 - 0번 채널만 추출 및 변환
        for (; i + simd_size <= total_frames; i += simd_size) {
            alignas(32) int32_t channel0_data[simd_size];

            // 0번 채널 데이터만 추출
            for (size_t j = 0; j < simd_size; j++) {
                channel0_data[j] = pcm_data[(i + j) * channels];
            }

            // SIMD 벡터로 로딩
            auto vec = xsimd::load_aligned(channel0_data);

            // 32비트 -> 16비트로 스케일링 (비트 시프트)
            vec = vec >> 16;

            // 결과 저장
            alignas(32) int32_t temp_results[simd_size];
            xsimd::store_aligned(temp_results, vec);

            // Int32에서 Int16으로 변환하여 저장
            for (size_t j = 0; j < simd_size; j++) {
                output_data[i + j] = static_cast<int16_t>(temp_results[j]);
            }
        }

        // 나머지 스칼라 처리
        for (; i < total_frames; i++) {
            int32_t sample = pcm_data[i * channels]; // 0번 채널만 사용
            output_data[i] = static_cast<int16_t>(sample >> 16);
        }
    }

    // 24비트 PCM 데이터를 Int16 모노(0번 채널만)로 변환
    void Pcm24ToInt16Mono(const uint8_t* pcm_data, size_t total_frames, int channels, std::vector<int16_t>& output_data) {
        // 출력 크기 조정
        output_data.resize(total_frames);

        // 24비트 데이터는 SIMD 최적화가 복잡하므로 스칼라 처리
        for (size_t i = 0; i < total_frames; i++) {
            // 0번 채널만 가져옴
            const uint8_t* sample_ptr = &pcm_data[i * channels * 3]; // 3바이트씩

            // 리틀 엔디안 24비트 샘플 읽기
            int32_t sample24 = sample_ptr[0] | (sample_ptr[1] << 8) | (sample_ptr[2] << 16);

            // 부호 확장 (24 -> 32비트)
            if (sample24 & 0x800000) {
                sample24 |= 0xFF000000;
            }

            // 24비트 -> 16비트 스케일링
            output_data[i] = static_cast<int16_t>(sample24 >> 8);
        }
    }

    // 채널 데이터를 모노로 변환 (모든 채널 평균)
    std::vector<int16_t> ConvertToMono(const std::vector<int16_t>& multi_channel_data, int channels) {
        if (channels <= 1) {
            return multi_channel_data;  // 이미 모노
        }

        size_t samples_per_channel = multi_channel_data.size() / channels;
        std::vector<int16_t> mono_data(samples_per_channel, 0);

        // 모든 채널 평균 계산 (더 자연스러운 소리)
        for (size_t i = 0; i < samples_per_channel; ++i) {
            int32_t sum = 0; // 오버플로우 방지를 위해 int32_t 사용
            for (int ch = 0; ch < channels; ++ch) {
                sum += multi_channel_data[i * channels + ch];
            }
            // 평균값 계산 (반올림)
            mono_data[i] = static_cast<int16_t>(sum / channels);
        }

        return mono_data;
    }

    // 0번 채널만 데이터로 추출
    std::vector<int16_t> ConvertToMonoFirstChannel(const std::vector<int16_t>& multi_channel_data, int channels) {
        if (channels <= 1) {
            return multi_channel_data;  // 이미 모노
        }

        size_t samples_per_channel = multi_channel_data.size() / channels;
        std::vector<int16_t> mono_data(samples_per_channel);

        // 첫 번째 채널 데이터만 추출
        for (size_t i = 0; i < samples_per_channel; ++i) {
            mono_data[i] = multi_channel_data[i * channels];
        }

        return mono_data;
    }

    void FloatToInt16(const float* float_data, const size_t total_samples, std::vector<int16_t>& output_data) {
        // SIMD 타입 정의
        using simd_type = xsimd::simd_type<float>;
        constexpr size_t simd_size = simd_type::size;

        // SIMD 상수들
        const auto min_val = xsimd::broadcast(-1.0f);
        const auto max_val = xsimd::broadcast(1.0f);
        const auto scale_factor = xsimd::broadcast(32767.0f);

        UINT32 i = 0;

        // SIMD 처리
        for (; i + simd_size <= total_samples; i += simd_size) {
            // 데이터 로딩
            auto vec = xsimd::load_unaligned(&float_data[i]);

            // 클리핑: [-1.0, 1.0] 범위로 제한
            vec = xsimd::max(min_val, xsimd::min(max_val, vec));

            // 스케일링: [-1.0, 1.0] -> [-32767, 32767]
            vec = vec * scale_factor;

            // Float에서 Int로 변환
            auto int_vec = xsimd::to_int(vec);

            // 결과 저장
            alignas(32) int32_t temp_results[simd_size];
            xsimd::store_aligned(temp_results, int_vec);

            // Int32에서 Int16으로 변환하여 저장
            for (size_t j = 0; j < simd_size; ++j) {
                output_data[i + j] = static_cast<int16_t>(temp_results[j]);
            }
        }

        // 나머지 스칼라 처리
        for (; i < total_samples; ++i) {
            float sample = float_data[i];
            // 클리핑 적용
            if (sample > 1.0f) sample = 1.0f;
            if (sample < -1.0f) sample = -1.0f;
            output_data[i] = static_cast<int16_t>(sample * 32767.0f);
        }
    }

    std::vector<int16_t> DoubleValue(std::vector<int16_t>& in) {
        // 출력 벡터 초기화 (입력 벡터와 같은 크기)
        std::vector<int16_t> out(in.size());

        // SIMD 타입 정의
        using simd_type = xsimd::simd_type<int16_t>;
        constexpr size_t simd_size = simd_type::size;

        size_t i = 0;

        // SIMD 처리 - 벡터 크기 단위로 처리
        for (; i + simd_size <= in.size(); i += simd_size) {
            // 벡터 로드
            auto vec = xsimd::load_unaligned(&in[i]);

            // 왼쪽으로 1비트 시프트 (값 2배)
            auto shifted_vec = vec << 1;

            // 결과 저장
            xsimd::store_unaligned(&out[i], shifted_vec);
        }

        // 나머지 요소 처리 (SIMD 크기로 나누어떨어지지 않는 경우)
        for (; i < in.size(); ++i) {
            out[i] = static_cast<int16_t>(in[i] << 1);
        }

        return out;
    }

    // 모든 채널 합산하여 모노데이터 추출
    //std::vector<float> ConvertToMono(const std::vector<float>& multi_channel_data, int channels) {
    //    if (channels <= 1) {
    //        return multi_channel_data;  // 이미 모노
    //    }

    //    size_t samples_per_channel = multi_channel_data.size() / channels;
    //    std::vector<float> mono_data(samples_per_channel, 0.0f);

    //    for (size_t i = 0; i < samples_per_channel; ++i) {
    //        float sum = 0.0f;
    //        for (int ch = 0; ch < channels; ++ch) {
    //            sum += multi_channel_data[i * channels + ch];
    //        }
    //        mono_data[i] = sum / static_cast<float>(channels);
    //    }

    //    return mono_data;
    //}

} // namespace NemoUtils

