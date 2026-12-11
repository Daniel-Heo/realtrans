#include "AudioDevice.h"
#include <cstring>
#include <cstdio>
#include <string>
#include <algorithm>
#include <cmath>
#include <thread>
#include <chrono>

// Windows 전용 구현
#include <windows.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <avrt.h>
#include <iomanip>  // std::hex 사용
//#include "MFResampler.h"
#include "AudioResampler.h"

#ifndef AUDCLNT_STREAMFLAGS_LOOPBACK
#define AUDCLNT_STREAMFLAGS_LOOPBACK 0x00020000
#endif

#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "avrt.lib")

namespace {
    // [추가 2026-12-09] 무음 패킷(AUDCLNT_BUFFERFLAGS_SILENT) 길이만큼 0을 장치 형식 그대로 변환기에 넣는다
    // 캡처 스레드마다 임시 버퍼를 따로 쓴다(장치 여러 개 동시 캡처 대비)
    bool ResampleSilence(AudioResampler* resampler, DataType type, int bits, int channels, UINT32 frames,
                         std::vector<int16_t>& out) {
        if (!resampler || frames == 0 || channels <= 0) {
            return false;
        }
        const size_t n = static_cast<size_t>(frames) * static_cast<size_t>(channels);
        if (type == Float_type) {
            thread_local std::vector<float> zf;
            zf.assign(n, 0.0f);
            return resampler->Resample(zf.data(), frames, out);
        }
        if (type == Int_type && bits == 16) {
            thread_local std::vector<int16_t> zi;
            zi.assign(n, 0);
            return resampler->Resample(zi.data(), frames, out);
        }
        return false;
    }

    // [추가 TASK_15] 루프백 무패킷 0 채움 튜닝 값(nemo_vad.cpp 캡처 스레드에서 옮겨 옴)
    // 재생 중인 스트림이 없으면 루프백은 패킷을 아예 주지 않는다 → 이 시간 이상 끊기면 끊긴 만큼 0을 채운다
    constexpr long long kLoopbackIdleMs = 100;      // 재생 중 패킷 간격 10~20ms보다 충분히 크게
    constexpr long long kLoopbackIdleFillMaxMs = 500;  // 한 번에 채우는 상한(링버퍼 1초의 절반)
    constexpr long long kUsPerSec = 1000000;
}

size_t LoopbackIdleFillSamples(long long idle_us, int sample_rate) {
    if (idle_us < kLoopbackIdleMs * 1000 || sample_rate <= 0) {
        return 0;
    }
    const long long capped_us = (std::min)(idle_us, kLoopbackIdleFillMaxMs * 1000);
    return static_cast<size_t>(capped_us * sample_rate / kUsPerSec);
}

long long LoopbackIdleFillMaxMs() {
    return kLoopbackIdleFillMaxMs;
}

/* -----------------------------------------------------------------
 * AudioDevice
 * ---------------------------------------------------------------*/

AudioDevice::AudioDevice(std::string device_type)
    : wave_format_(nullptr)
    , sample_rate_(16000)
    , is_initialized_(false)
    , device_enumerator_(nullptr)
    , device_(nullptr)
    , audio_client_(nullptr)
    , capture_client_(nullptr)
    , data_type_(Unknown_Type)
    , session_manager_(nullptr)  // 세션 매니저 초기화
    , silent_frame_count_(0)
{
    is_speaker_ = device_type == "speaker" ? true : false;
    //resampler_ = new MFResampler();
    resampler_ = new AudioResampler();
    last_reset_time_ = std::chrono::steady_clock::now();
    last_data_time_ = last_reset_time_;  // [추가 TASK_15]

#ifdef DEVICE_RECORDING
    // 레코딩 ( 디버그용 )
    recorder_.StartRecording();
#endif
}

AudioDevice::~AudioDevice() {
    Cleanup();

    // 리소스 정리
    // resampler_->Cleanup();
    resampler_->destroy();

    // COM 해제
    CoUninitialize();

#ifdef DEVICE_RECORDING
    recorder_.StopRecording();
#endif
}

void AudioDevice::SetError(const char* what, HRESULT hr) {
    char buf[32];
    snprintf(buf, sizeof(buf), " (HRESULT 0x%08lX)", static_cast<unsigned long>(hr));
    last_error_ = std::string(what) + buf;
}

void AudioDevice::ResetIdleClock() {
    last_data_time_ = std::chrono::steady_clock::now();
}

// [추가 TASK_17] 0 채움 통계 초기화
void AudioDevice::ResetIdleFillStats() {
    idle_fill_total_.store(0, std::memory_order_relaxed);
    idle_fill_last_.store(0, std::memory_order_relaxed);
    idle_fill_max_.store(0, std::memory_order_relaxed);
}

bool AudioDevice::Start() {
    // [수정 TASK_15] 장치 선택·클라이언트 초기화에 실패했으면 null 역참조 대신 실패를 돌려준다
    if (!audio_client_ || !capture_client_) {
        last_error_ = "오디오 장치를 열지 못했습니다(장치 선택 또는 클라이언트 초기화 실패)";
        return false;
    }
    capture_error_ = false;
    last_error_.clear();
    ResetIdleClock();
    ResetIdleFillStats();  // [추가 TASK_17]

    HRESULT hr;
    // 오디오 클라이언트 시작
    hr = audio_client_->Start();
    if (FAILED(hr)) {
        SetError("오디오 클라이언트 시작 실패", hr);
        std::cerr << "Audio client start fail: 0x" << std::hex << hr << std::dec << std::endl;
        capture_client_.Reset();
        CoTaskMemFree(wave_format_);
        wave_format_ = nullptr;
        audio_client_.Reset();
        return false;
    }
    return true;
}

void AudioDevice::Stop() {
    if (audio_client_) {
        audio_client_->Stop();
    }
}

bool AudioDevice::Initialize(int sample_rate) {
    HRESULT hr;
    // COM 초기화
    // mic 이전 설정 : COINIT_MULTITHREADED | COINIT_DISABLE_OLE1DDE(공통)  COINIT_APARTMENTTHREADED
    hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
        std::cerr << "COM init failure. HRESULT: 0x"
            << std::hex << hr << std::dec << std::endl;
        return false;
    }

    // 기존 enumerator 해제
    //if (device_enumerator_) {
    //    device_enumerator_.Reset();
    //}

    // 디바이스 열거자 생성
    hr = CoCreateInstance(
        __uuidof(MMDeviceEnumerator),
        nullptr,
        CLSCTX_ALL,
        __uuidof(IMMDeviceEnumerator),
        (void**)&device_enumerator_
    );

    if (FAILED(hr)) {
        std::cerr << "Fail : create device enumerator: " << hr << std::endl;
        return false;
    }

    sample_rate_ = sample_rate;
    is_initialized_ = true;

    return true;
}

bool AudioDevice::SelectDefaultDevice() {
    if (!is_initialized_) {
        return false;
    }

    HRESULT hr;

    // 기본 마이크 장치 가져오기 (eCapture - 입력 장치)
    hr = device_enumerator_->GetDefaultAudioEndpoint(
        is_speaker_ ? eRender : eCapture,  // 입력 장치
        eConsole,  // 기본 콘솔 장치
        &device_
    );

    if (FAILED(hr)) {
        std::cerr << "Failed to get default device. HRESULT: 0x"
            << std::hex << hr << std::dec << std::endl;

        // 다른 역할들도 시도해보기
        hr = device_enumerator_->GetDefaultAudioEndpoint(
            is_speaker_ ? eRender : eCapture,
            eMultimedia,
            &device_
        );

        if (FAILED(hr)) {
            hr = device_enumerator_->GetDefaultAudioEndpoint(
                is_speaker_ ? eRender : eCapture,
                eCommunications,
                &device_
            );

            if (FAILED(hr)) {
                std::cerr << "Failed to get any default device" << std::endl;
                return false;
            }
        }
    }

    // 오디오 클라이언트 초기화 : device_ 정보로 wave_format_ 설정됨
    if (!InitializeAudioClient()) {
        std::cerr << "Failed to initialize audio client" << std::endl;
        return false;
    }

    // 현재 장치 정보 업데이트
    ComPtr<IPropertyStore> properties;
    hr = device_->OpenPropertyStore(STGM_READ, &properties);
    if (SUCCEEDED(hr)) {
        // 장치 이름 가져오기
        PROPVARIANT var_name;
        PropVariantInit(&var_name);
        hr = properties->GetValue(PKEY_Device_FriendlyName, &var_name);
        if (SUCCEEDED(hr) && var_name.pwszVal) {
            // 와이드 문자열을 UTF-8로 변환
            int size_needed = WideCharToMultiByte(CP_UTF8, 0, var_name.pwszVal, -1, nullptr, 0, nullptr, nullptr);
            if (size_needed > 0) {
                std::vector<char> buffer(size_needed);
                WideCharToMultiByte(CP_UTF8, 0, var_name.pwszVal, -1, buffer.data(), size_needed, nullptr, nullptr);
                current_device_info_.name = buffer.data();
            }
            PropVariantClear(&var_name);
        }

        // 장치 ID 가져오기
        LPWSTR pwszID = nullptr;
        hr = device_->GetId(&pwszID);
        if (SUCCEEDED(hr) && pwszID) {
            // 와이드 문자열을 UTF-8로 변환
            int size_needed = WideCharToMultiByte(CP_UTF8, 0, pwszID, -1, nullptr, 0, nullptr, nullptr);
            if (size_needed > 0) {
                std::vector<char> buffer(size_needed);
                WideCharToMultiByte(CP_UTF8, 0, pwszID, -1, buffer.data(), size_needed, nullptr, nullptr);
                current_device_info_.id = buffer.data();
            }
            CoTaskMemFree(pwszID);
        }
    }

    // 기타 장치 정보 설정
    current_device_info_.is_loopback = is_speaker_ ? true : false;  // 마이크는 루프백이 아님
    current_device_info_.index = 0;  // 기본 장치는 인덱스 0

    if (wave_format_) {
        current_device_info_.channels = wave_format_->nChannels;
        current_device_info_.sample_rate = wave_format_->nSamplesPerSec;
    }

    return true;
}

bool AudioDevice::SelectFirstDevice() {
    if (!is_initialized_) {
        return false;
    }

    HRESULT hr;
    ComPtr<IMMDeviceCollection> device_collection;

    // 마이크 장치 컬렉션 가져오기
    hr = device_enumerator_->EnumAudioEndpoints(
        is_speaker_ ? eRender : eCapture,  // 입력 장치
        DEVICE_STATE_ACTIVE,
        &device_collection
    );

    if (FAILED(hr)) {
        return false;
    }

    UINT count;
    hr = device_collection->GetCount(&count);
    if (FAILED(hr) || count == 0) {
        return false;
    }

    hr = device_collection->Item(0, &device_);
    if (FAILED(hr)) return false;

    current_device_info_.index = 0;
    current_device_info_.is_loopback = is_speaker_ ? true : false;  // 마이크는 루프백이 아님

    // 장치 이름 가져오기
    ComPtr<IPropertyStore> properties;
    hr = device_->OpenPropertyStore(STGM_READ, &properties);
    if (SUCCEEDED(hr)) {
        PROPVARIANT var_name;
        PropVariantInit(&var_name);
        hr = properties->GetValue(PKEY_Device_FriendlyName, &var_name);
        if (SUCCEEDED(hr) && var_name.pwszVal) {
            // 와이드 문자열을 UTF-8로 변환
            int size_needed = WideCharToMultiByte(CP_UTF8, 0, var_name.pwszVal, -1, nullptr, 0, nullptr, nullptr);
            if (size_needed > 0) {
                std::vector<char> buffer(size_needed);
                WideCharToMultiByte(CP_UTF8, 0, var_name.pwszVal, -1, buffer.data(), size_needed, nullptr, nullptr);
                current_device_info_.name = buffer.data();
            }
            PropVariantClear(&var_name);
        }

        // 장치 ID 가져오기
        LPWSTR pwszID = nullptr;
        hr = device_->GetId(&pwszID);
        if (SUCCEEDED(hr) && pwszID) {
            // 와이드 문자열을 UTF-8로 변환
            int size_needed = WideCharToMultiByte(CP_UTF8, 0, pwszID, -1, nullptr, 0, nullptr, nullptr);
            if (size_needed > 0) {
                std::vector<char> buffer(size_needed);
                WideCharToMultiByte(CP_UTF8, 0, pwszID, -1, buffer.data(), size_needed, nullptr, nullptr);
                current_device_info_.id = buffer.data();
            }
            CoTaskMemFree(pwszID);
        }
    }
    else {
        return false;
    }

    // 포맷 정보 가져오기 (옵션)
    ComPtr<IAudioClient> audio_client;
    hr = device_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**)&audio_client);
    if (SUCCEEDED(hr)) {
        WAVEFORMATEX* format;
        hr = audio_client->GetMixFormat(&format);
        if (SUCCEEDED(hr)) {
            current_device_info_.channels = format->nChannels;
            current_device_info_.sample_rate = format->nSamplesPerSec;
            CoTaskMemFree(format);
        }
    }
    else {
        return false;
    }

    // 기본 채널 수는 2 (스테레오)
    if (current_device_info_.channels == 0) {
        current_device_info_.channels = 2;
    }

    // 테스트하고 구현해야 할 부분
    // 오디오 클라이언트 초기화 : device_ 정보로 wave_format_ 설정됨
    //if (!InitializeAudioClient()) {
    //    std::cerr << "Failed to initialize audio client" << std::endl;
    //    return false;
    //}

    return true;
}

AudioDeviceInfo AudioDevice::GetCurrentDeviceInfo() const {
    return current_device_info_;
}

// 디버깅용 포맷 출력 함수 추가
void AudioDevice::PrintWaveFormat(const char* prefix, const WAVEFORMATEX* format) {
    if (!format) return;

    /*
    typedef struct {
      WORD  wFormatTag;       // 포맷 타입 (예: WAVE_FORMAT_PCM)
      WORD  nChannels;        // 채널 수
      DWORD nSamplesPerSec;   // 샘플링 주파수
      DWORD nAvgBytesPerSec;  // 초당 바이트 수 : 1초에 해당하는 바이트 = 샘플레이트 * 블록정렬단위
      WORD  nBlockAlign;      // 블록 정렬 단위(한개의 데이터가 가지는 바이트 수) : 채널수*비트수/8
      WORD  wBitsPerSample;   // 샘플당 비트 수
      WORD  cbSize;           // 확장 필드 크기 (WAVEFORMATEX의 추가 바이트 수)
    } WAVEFORMATEX;

    WAVEFORMATEXTENSIBLE
        wValidBitsPerSample: 32 ( 실제 사용하는 비트 수 : 이게 wBitsPerSample와 다르면 나머지 비트는 사용X )
        dwChannelMask: 0x3 (스피커 채널 위치 마스크.  0이면 front left, 1이면 front right 스피커
        SubFormat: {00000003-0000-0010-8000-00aa00389b71}
            이 GUID는 실제 오디오 데이터의 형식을 나타냅니다.
            {00000003-0000-0010-8000-00aa00389b71}는 다음과 같은 의미를 가집니다:
            -> KSDATAFORMAT_SUBTYPE_IEEE_FLOAT	32비트 IEEE float 오디오 데이터 포맷

    */

    std::cout << "[" << prefix << "]" << std::endl;
    std::cout << "  wFormatTag: " << format->wFormatTag << std::endl;
    std::cout << "  nChannels: " << format->nChannels << std::endl;
    std::cout << "  nSamplesPerSec: " << format->nSamplesPerSec << std::endl;
    std::cout << "  wBitsPerSample: " << format->wBitsPerSample << std::endl;
    std::cout << "  nBlockAlign: " << format->nBlockAlign << std::endl;
    std::cout << "  nAvgBytesPerSec: " << format->nAvgBytesPerSec << std::endl;
    std::cout << "  cbSize: " << format->cbSize << std::endl;

    // WAVEFORMATEXTENSIBLE 구조체인지 확인
    if (format->wFormatTag == WAVE_FORMAT_EXTENSIBLE && format->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const WAVEFORMATEXTENSIBLE* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(format);

        std::cout << "  (EXTENSIBLE)" << std::endl;
        std::cout << "    wValidBitsPerSample: " << ext->Samples.wValidBitsPerSample << std::endl;
        std::cout << "    dwChannelMask: 0x" << std::hex << ext->dwChannelMask << std::dec << std::endl;

        // SubFormat GUID 출력
        const GUID& guid = ext->SubFormat;
        std::cout << "    SubFormat: {"
            << std::hex << std::setw(8) << std::setfill('0') << guid.Data1 << "-"
            << std::setw(4) << guid.Data2 << "-"
            << std::setw(4) << guid.Data3 << "-";
        for (int i = 0; i < 2; ++i)
            std::cout << std::setw(2) << static_cast<int>(guid.Data4[i]);
        std::cout << "-";
        for (int i = 2; i < 8; ++i)
            std::cout << std::setw(2) << static_cast<int>(guid.Data4[i]);
        std::cout << "}" << std::dec << std::endl;
    }
}

/*
 float vs int 구별법

    WAVE_FORMAT_PCM (0x0001): wBitsPerSample은 8, 16, 24, 32 등으로 설정
    WAVE_FORMAT_IEEE_FLOAT (0x0003): wBitsPerSample은 보통 32 또는 64로 설정
    WAVE_FORMAT_EXTENSIBLE (0xFFFE): 추가 데이터가 포함된 WAVEFORMATEXTENSIBLE 구조체를 확인 (보통 cbSize와 함께 서브포맷을 확인).
        WAVEFORMATEXTENSIBLE의 SubFormat GUID를 확인하여 데이터 타입을 판단합니다:
        KSDATAFORMAT_SUBTYPE_PCM: int형 데이터.
        KSDATAFORMAT_SUBTYPE_IEEE_FLOAT: float형 데이터.
 */
void AudioDevice::CheckAudioFormat(WAVEFORMATEX* wf) {
    DataType dtype = Unknown_Type;

    if (wf->wFormatTag == WAVE_FORMAT_PCM) {
        //printf("Data type: Integer (PCM), Bits per sample: %d\n", wf->wBitsPerSample);
        dtype = Int_type;
    }
    else if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        //printf("Data type: Float, Bits per sample: %d\n", wf->wBitsPerSample);
        dtype = Float_type;
    }
    else if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        // WAVEFORMATEXTENSIBLE로 캐스팅
        WAVEFORMATEXTENSIBLE* wfe = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(wf);
        // cbSize 확인으로 캐스팅 안전성 확보
        if (wf->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
            // SubFormat GUID 확인 - 포인터가 아닌 값으로 비교
            if (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_PCM)) {
                //printf("Data type: Integer (PCM), Bits per sample: %d\n", wf->wBitsPerSample);
                dtype = Int_type;
            }
            else if (IsEqualGUID(wfe->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT)) {
                //printf("Data type: Float, Bits per sample: %d\n", wf->wBitsPerSample);
                dtype = Float_type;
            }
        }
    }

    data_type_ = dtype;
}

void AudioDevice::Cleanup() {
    if (audio_client_) {
        audio_client_->Stop();
    }

    if (wave_format_) {
        CoTaskMemFree(wave_format_);
        wave_format_ = nullptr;
    }

    capture_client_.Reset();
    audio_client_.Reset();
    device_.Reset();
    device_enumerator_.Reset();

    is_initialized_ = false;
}

bool AudioDevice::InitializeAudioClient() {
    if (!device_) {
        return false;
    }

    HRESULT hr;

    // 기존 오디오 클라이언트 해제
    if (audio_client_) {
        audio_client_->Stop();
        audio_client_.Reset();
    }

    // 세션 매니저 초기화
    session_manager_.Reset();
    hr = device_->Activate(
        __uuidof(IAudioSessionManager2),
        CLSCTX_ALL,
        nullptr,
        (void**)&session_manager_
    );

    if (FAILED(hr)) {
        std::cerr << "세션 매니저 활성화 실패: 0x"
            << std::hex << hr << std::dec << std::endl;
        // 실패해도 계속 진행 - 필수 기능이 아님
    }

    // 오디오 클라이언트 활성화
    hr = device_->Activate(
        __uuidof(IAudioClient),
        CLSCTX_ALL,
        nullptr,
        (void**)&audio_client_
    );

    if (FAILED(hr)) {
        std::cerr << "Failed to activate audio client. HRESULT: 0x"
            << std::hex << hr << std::dec << std::endl;
        return false;
    }

    // 믹스 포맷 가져오기
    hr = audio_client_->GetMixFormat(&wave_format_);
    if (FAILED(hr)) {
        std::cerr << "Failed to get mix format. HRESULT: 0x"
            << std::hex << hr << std::dec << std::endl;
        return false;
    }

    // 포맷 조정 (32비트 부동소수점으로 변환)
    //if (wave_format_->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
    //    WAVEFORMATEXTENSIBLE* wave_format_ext = reinterpret_cast<WAVEFORMATEXTENSIBLE*>(wave_format_);
    //    wave_format_ext->SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    //}
    //else {
    //    wave_format_->wFormatTag = WAVE_FORMAT_IEEE_FLOAT;
    //}

    // 데이터 타입 설정
    CheckAudioFormat(wave_format_);

    // MF 리샘플러 초기화
    //if (!resampler_->Initialize(wave_format_->nSamplesPerSec, wave_format_->nChannels, sample_rate_, 1, data_type_==Float_type?true:false)) {
    //    std::cerr << "Media Foundation resampler init fail" << std::endl;
    //    return false;
    //}
    if (!resampler_->Initialize(wave_format_->nSamplesPerSec, wave_format_->nChannels, data_type_ == Float_type ? AV_SAMPLE_FMT_FLT : AV_SAMPLE_FMT_S16P)) {
        std::cerr << "Resampler init fail" << std::endl;
        return false;
    }

    // 요청 버퍼 기간 (밀리초)
    REFERENCE_TIME requested_buffer_duration = 10000000; // 10000을 나누면 ms단위가 된다. 현재 1초 ( 작으면 노이즈 발생 )

    // 오디오 클라이언트 초기화 - 스피커/마이크 모드에 따라 다른 플래그 사용
    hr = audio_client_->Initialize(
        AUDCLNT_SHAREMODE_SHARED,        // 공유 모드
        is_speaker_ ? AUDCLNT_STREAMFLAGS_LOOPBACK : 0,  // 스피커인 경우 루프백 플래그 사용
        requested_buffer_duration,       // 버퍼 기간 요청
        0,                              // 주기 - 공유 모드에서는 무시됨
        wave_format_,                    // 파형 형식
        nullptr                          // 세션 GUID
    );

    if (FAILED(hr)) {
        std::cerr << "Microphone audio client init fail: 0x" << std::hex << hr << std::endl;
        CoTaskMemFree(wave_format_);
        wave_format_ = nullptr;
        audio_client_.Reset();
        return false;
    }

    // 캡처 클라이언트 가져오기
    hr = audio_client_->GetService(
        __uuidof(IAudioCaptureClient),
        (void**)&capture_client_
    );

    if (FAILED(hr)) {
        std::cerr << "Capture client load fail: 0x" << std::hex << hr << std::endl;
        CoTaskMemFree(wave_format_);
        wave_format_ = nullptr;
        audio_client_.Reset();
        return false;
    }

    /*std::cout << "WASAPI microphone device init success (channel: " << wave_format_->nChannels
        << ", samplerate: " << wave_format_->nSamplesPerSec << "Hz)" << std::endl;*/
    return true;
}

bool AudioDevice::CaptureAudioFrame(int frame_size, std::vector<int16_t>& frame_data) {
    if (!is_initialized_ || !capture_client_ || !audio_client_) {
        return false;
    }

    // 사용 가능한 패킷 크기 확인
    UINT32 packet_length = 0;
    HRESULT hr = capture_client_->GetNextPacketSize(&packet_length);
    if (FAILED(hr)) {
        // [수정 TASK_15] 캡처 오류(장치 분리 등)는 0 채움으로 덮지 않고 오류로 남긴다
        capture_error_ = true;
        SetError("오디오 캡처 오류(GetNextPacketSize)", hr);
        return false;
    }
    if (packet_length == 0) {
        // [수정 TASK_15] 패킷 없음: 루프백이면 끊긴 시간만큼 0을 채운다(상한 있음), 마이크는 데이터 없음
        return is_speaker_ ? AppendIdleSilence(frame_data) : false;
    }

    /*
        QPC 기준 시간 → 초 단위로 변환 예제
            LARGE_INTEGER freq;
            QueryPerformanceFrequency(&freq); // QPC 주파수 (ticks per second)
            double seconds = static_cast<double>(qpc_position) / freq.QuadPart;
            std::cout << "녹음 시간: " << seconds << " 초" << std::endl;
    */

    // 패킷 데이터 및 정보 가져오기
    BYTE* data;
    UINT32 num_frames_to_read;
    DWORD flags;
    UINT64 device_position;
    UINT64 qpc_position;
    bool bRes = false;

    while (true) {
        hr = capture_client_->GetBuffer(
            &data,
            &num_frames_to_read,
            &flags,
            &device_position, // 이전위치 + 프레임 수가 이 값과 같으면 끊김없음.
            &qpc_position // QPC 타임스탬프로 실시간 경과 시간 계산
        );
        if (FAILED(hr)) {
            capture_error_ = true;  // [수정 TASK_15]
            SetError("오디오 캡처 오류(GetBuffer)", hr);
            break;
        }
        last_data_time_ = std::chrono::steady_clock::now();  // [추가 TASK_15] 패킷(무음 패킷 포함)이 오면 무패킷 시계 갱신

        if (num_frames_to_read == 0) {
            capture_client_->ReleaseBuffer(0); // GetBuffer가 lock을 걸기 때문에 ReleaseBuffer 호출로 unlock을 시켜줘야한다.
            break;
        }

        // 채널 수 가져오기
        //int channels = wave_format_->nChannels;

        // 무음 처리
        if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
            silent_frame_count_++;
            capture_client_->ReleaseBuffer(num_frames_to_read);

            // [추가 2026-12-09] 무음 패킷을 버리지 않고 같은 길이의 0을 같은 변환기로 넣는다
            // (소리가 멈춘 뒤에도 VAD가 비음성 프레임을 받아 마지막 구간을 끝낼 수 있게)
            if (ResampleSilence(resampler_, data_type_, wave_format_->wBitsPerSample, wave_format_->nChannels,
                                num_frames_to_read, frame_data)) {
                bRes = true;
            }

            // 일정 수 이상의 연속 무음 프레임이 발생하면 세션 확인
            const int session_check_threshold = 50;  // 약 1초 (20ms * 50)

            if (silent_frame_count_ > session_check_threshold) {
                //std::cerr << "continue silent frame " << silent_frame_count_  << "Count detection: Check session status" << std::endl;

                // 세션 확인 및 필요시 재연결
                CheckAndReconnectSession();

                // 무음 카운터 리셋
                silent_frame_count_ = 0;
            }

            break;
        }

		silent_frame_count_ = 0;

        int device_channels = wave_format_->nChannels;
        int device_samplerate = wave_format_->nSamplesPerSec;
        int out_channels = 1;
        int out_samplerate = sample_rate_;
        float ratio = static_cast<float>(out_samplerate) / device_samplerate;
        size_t inDataSize = num_frames_to_read * device_channels;
        size_t outputFrames = static_cast<size_t>(round(num_frames_to_read * ratio));
        //printf("size[%d] num_frames_to_read[%d] ratio[%f]\n", outputFrames, num_frames_to_read, ratio);
        bool bResResample = false;
        //printf("inSR[%d] inCN[%d] outSR[%d] outCN[%d] size[%d/%d]\n", device_samplerate, device_channels, out_samplerate, out_channels, outputFrames, num_frames_to_read);
        //printf("#");
        // 형식에 따라 데이터 변환
        if (data_type_ == Float_type) {
            // IEEE 부동소수점 형식에서 INT16 모노로 변환
            const float* float_data = reinterpret_cast<const float*>(data);
            //frame_data.insert(frame_data.end(), float_data, float_data + num_frames_to_read * device_channels);

#ifdef DEVICE_RECORDING
            recorder_.ProcessAudioFrame(float_data, inDataSize);
#endif
            bResResample = resampler_->Resample(float_data, num_frames_to_read, frame_data);
        }
        else if (data_type_ == Int_type) {
            // PCM 형식 - 비트 깊이에 따라 처리
            if (wave_format_->wBitsPerSample == 16) {
                // 16비트 PCM
                const int16_t* pcm_data = reinterpret_cast<const int16_t*>(data);
                bResResample = resampler_->Resample(pcm_data, num_frames_to_read, frame_data);
            }
            else {
                std::cerr << "Not supported format: " << wave_format_->wBitsPerSample << "bit" << std::endl;
                capture_client_->ReleaseBuffer(num_frames_to_read); // 포멧이 맞지 않는 데이터는 skip한다.
                break;
            }
        }
        
        if (bResResample) bRes = true; // 리샘플이 성공이면 데이터를 읽은 것으로 간주

        // 버퍼 해제
        hr = capture_client_->ReleaseBuffer(num_frames_to_read);
        if (FAILED(hr)) {
            break;
        }

        if (!bResResample) {
            std::cerr << "Failure Resampling: " << wave_format_->wBitsPerSample << "bit" << std::endl;
            break;
        }
    }

    return bRes;
}

// [추가 TASK_15] 루프백 무패킷 구간 0 채움(이전에는 nemo_vad.cpp 캡처 스레드에 있었음)
// 출력 형식(sample_rate_ 모노 int16)으로 바로 넣는다. 큰 간격은 상한까지만 채우고 나머지는 버린다.
bool AudioDevice::AppendIdleSilence(std::vector<int16_t>& frame_data) {
    const auto now = std::chrono::steady_clock::now();
    const long long idle_us = std::chrono::duration_cast<std::chrono::microseconds>(now - last_data_time_).count();
    const size_t n = LoopbackIdleFillSamples(idle_us, sample_rate_);
    if (n == 0) {
        return false;
    }
    frame_data.insert(frame_data.end(), n, 0);
    // [추가 TASK_17] 0 채움 통계(최대값 갱신은 쓰는 쪽이 캡처 스레드 하나라 load→store 로 충분)
    const uint64_t n64 = static_cast<uint64_t>(n);
    idle_fill_total_.fetch_add(n64, std::memory_order_relaxed);
    idle_fill_last_.store(n64, std::memory_order_relaxed);
    if (n64 > idle_fill_max_.load(std::memory_order_relaxed)) {
        idle_fill_max_.store(n64, std::memory_order_relaxed);
    }
    if (idle_us > kLoopbackIdleFillMaxMs * 1000) {
        last_data_time_ = now;  // 상한을 넘은 나머지 간격은 버린다(수십 초 0이 쏟아지지 않게)
    }
    else {
        last_data_time_ += std::chrono::microseconds(static_cast<long long>(n) * kUsPerSec / sample_rate_);
    }
    return true;
}

// 오디오 세션 상태 확인 메서드
bool AudioDevice::IsAudioSessionActive() {
    if (!session_manager_) {
        return false;  // 세션 매니저가 없으면 확인 불가
    }

    HRESULT hr;
    ComPtr<IAudioSessionEnumerator> sessionEnum;

    // 세션 열거자 가져오기
    hr = session_manager_->GetSessionEnumerator(&sessionEnum);
    if (FAILED(hr)) {
        return false;
    }

    // 세션 수 확인
    int sessionCount = 0;
    hr = sessionEnum->GetCount(&sessionCount);
    if (FAILED(hr) || sessionCount == 0) {
        return false;  // 세션이 없음
    }

    // 활성 세션 확인
    bool hasActiveSession = false;

    for (int i = 0; i < sessionCount; i++) {
        ComPtr<IAudioSessionControl> sessionControl;
        hr = sessionEnum->GetSession(i, &sessionControl);

        if (SUCCEEDED(hr)) {
            // 세션 상태 확인
            AudioSessionState state;
            hr = sessionControl->GetState(&state);

            if (SUCCEEDED(hr) && state == AudioSessionStateActive) {
                // 활성 세션 정보 로깅
                ComPtr<IAudioSessionControl2> sessionControl2;
                hr = sessionControl.As(&sessionControl2);

                if (SUCCEEDED(hr)) {
                    DWORD processId = 0;
                    if (SUCCEEDED(sessionControl2->GetProcessId(&processId))) {
                        // 프로세스 이름 가져오기 (디버깅용)
                        WCHAR procName[MAX_PATH] = { 0 };
                        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, processId);
                        if (hProc) {
                            DWORD size = MAX_PATH;
                            if (QueryFullProcessImageNameW(hProc, 0, procName, &size)) {
                                std::wcout << L"활성 세션 감지: 프로세스 ID = " << processId
                                    << L", 이름 = " << procName << std::endl;
                            }
                            CloseHandle(hProc);
                        }
                    }
                }

                hasActiveSession = true;
                break;  // 하나라도 활성 세션이 있으면 충분
            }
        }
    }

    return hasActiveSession;
}

// 세션 재연결 메서드
bool AudioDevice::ReconnectAudioSession() {
    // 오디오 클라이언트 중지
    if (audio_client_) {
        audio_client_->Stop();
    }

    // 리소스 해제
    capture_client_.Reset();
    audio_client_.Reset();

    if (wave_format_) {
        CoTaskMemFree(wave_format_);
        wave_format_ = nullptr;
    }

    // 오디오 클라이언트 재초기화
    if (!InitializeAudioClient()) {
        std::cerr << "Failed to reinitialize audio client" << std::endl;
        return false;
    }

    audio_client_->Start();

    //std::cout << "Audio session reconnection successful" << std::endl;
    return true;
}

// 세션 확인 및 재연결 메서드
bool AudioDevice::CheckAndReconnectSession() {
    // 최소 재연결 간격 확인 (10초)
    auto current_time = std::chrono::steady_clock::now();
    auto time_since_last_reset =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            current_time - last_reset_time_).count();

    if (time_since_last_reset < 10000) {
        return false;  // 최근에 재연결했으면 건너뜀
    }

    // 활성 세션 확인
    if (!IsAudioSessionActive()) {
        //std::cerr << "No active audio session detected: Attempt to reconnect" << std::endl;

        // 세션 재연결
        bool result = ReconnectAudioSession();

        // 재연결 시간 갱신
        last_reset_time_ = std::chrono::steady_clock::now();

        // 카운터 초기화
        silent_frame_count_ = 0;

        return result;
    }

    return false;  // 활성 세션이 있으면 재연결 필요 없음
}