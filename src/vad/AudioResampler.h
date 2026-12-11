#pragma once
#include <iostream>
#include <vector>
#include <string>
#include <cstdint>

// FFmpeg 라이브러리 헤더 포함
extern "C" {
#include <libavutil/opt.h>
#include <libavutil/channel_layout.h>
#include <libavutil/samplefmt.h>
#include <libswresample/swresample.h>
}

class AudioResampler {
private:
    SwrContext* swr_ctx;
    int in_sample_rate;
    int out_sample_rate;
    int in_channels;
    int out_channels;
    AVSampleFormat in_sample_fmt;
    AVSampleFormat out_sample_fmt;
    bool initialized;

public:
    // 생성자: 기본값으로 초기화
    AudioResampler() :
        swr_ctx(nullptr),
        in_sample_rate(0),
        out_sample_rate(16000),    // 출력은 16kHz로 고정
        in_channels(0),
        out_channels(1),           // 출력은 모노로 고정
        in_sample_fmt(AV_SAMPLE_FMT_NONE),
        out_sample_fmt(AV_SAMPLE_FMT_S16),  // 출력은 16비트 정수로 고정
        initialized(false) {
    }

    // 소멸자: 리소스 해제
    ~AudioResampler() {
        destroy();
    }

    // 리샘플러 초기화
    bool Initialize(int _in_sample_rate, int _in_channels, AVSampleFormat _in_sample_fmt) {
        // 기존 컨텍스트가 있으면 해제
        if (swr_ctx) {
            swr_free(&swr_ctx);
            swr_ctx = nullptr;
        }

        in_sample_rate = _in_sample_rate;
        in_channels = _in_channels;
        in_sample_fmt = _in_sample_fmt;

        // AVChannelLayout 구조체 생성
        AVChannelLayout in_ch_layout;
        AVChannelLayout out_ch_layout;

        // 입력 채널 레이아웃 설정
        switch (in_channels) {
        case 1:
            in_ch_layout = AV_CHANNEL_LAYOUT_MONO;
            break;
        case 2:
            in_ch_layout = AV_CHANNEL_LAYOUT_STEREO;
            break;
        case 3:
            in_ch_layout = AV_CHANNEL_LAYOUT_SURROUND;
            break;
        case 4:
            in_ch_layout = AV_CHANNEL_LAYOUT_QUAD;
            break;
        case 5:
            in_ch_layout = AV_CHANNEL_LAYOUT_5POINT0;
            break;
        case 6:
            in_ch_layout = AV_CHANNEL_LAYOUT_5POINT1;
            break;
        default:
            // 기본 채널 레이아웃 생성
            av_channel_layout_default(&in_ch_layout, in_channels);
            break;
        }

        // 출력 채널 레이아웃 (모노)
        out_ch_layout = AV_CHANNEL_LAYOUT_MONO;

        // SwrContext 할당
        swr_ctx = swr_alloc();
        if (!swr_ctx) {
            std::cerr << "SwrContext allocation failed" << std::endl;
            av_channel_layout_uninit(&in_ch_layout);
            av_channel_layout_uninit(&out_ch_layout);
            return false;
        }

        // 고급 리샘플링 옵션 추가
        //av_opt_set_int(swr_ctx, "filter_size", 128, 0);    // 필터 크기 증가
        //av_opt_set_double(swr_ctx, "cutoff", 0.95, 0);     // 컷오프 주파수 조정
        //av_opt_set_int(swr_ctx, "dither_method", SWR_DITHER_TRIANGULAR_HIGHPASS, 0); // 고품질 디더링
        av_opt_set_int(swr_ctx, "precision", 28, 0);       // 내부 계산 정밀도 증가 (기본값 보다 높게)
        av_opt_set_int(swr_ctx, "linear_interp", 0, 0);    // 비선형 보간법 사용
        av_opt_set_int(swr_ctx, "phase_shift", 10, 0);     // 위상 이동 증가로 오버샘플링 품질 개선

        // 리샘플러 옵션 설정
        av_opt_set_chlayout(swr_ctx, "in_chlayout", &in_ch_layout, 0);
        av_opt_set_chlayout(swr_ctx, "out_chlayout", &out_ch_layout, 0);
        av_opt_set_int(swr_ctx, "in_sample_rate", in_sample_rate, 0);
        av_opt_set_int(swr_ctx, "out_sample_rate", out_sample_rate, 0);
        av_opt_set_sample_fmt(swr_ctx, "in_sample_fmt", in_sample_fmt, 0);
        av_opt_set_sample_fmt(swr_ctx, "out_sample_fmt", out_sample_fmt, 0);

        // 리샘플러 초기화
        int ret = swr_init(swr_ctx);
        if (ret < 0) {
            char errbuf[256];
            av_strerror(ret, errbuf, sizeof(errbuf));
            std::cerr << "Resampler initialization failed: " << errbuf << std::endl;
            av_channel_layout_uninit(&in_ch_layout);
            av_channel_layout_uninit(&out_ch_layout);
            return false;
        }

        // 사용이 끝난 후 AVChannelLayout 해제
        av_channel_layout_uninit(&in_ch_layout);
        av_channel_layout_uninit(&out_ch_layout);

        initialized = true;
        return true;
    }

    // 리샘플 실행 (float 입력 버전)
    bool Resample(const float* input_data, size_t input_frames, std::vector<int16_t>& output) {
        if (!initialized || !swr_ctx) {
            std::cerr << "The resampler is not initialized." << std::endl;
            return false;
        }
        size_t base_size = output.size();

        // 입력 데이터 포인터 배열 설정
        const uint8_t* input_data_ptr = reinterpret_cast<const uint8_t*>(input_data);
        const uint8_t* input_ptrs[1] = { input_data_ptr };

        // 출력 버퍼 크기 계산 및 할당
        int64_t delay = swr_get_delay(swr_ctx, in_sample_rate);
        int output_frames = av_rescale_rnd(delay + input_frames,
            out_sample_rate, in_sample_rate, AV_ROUND_UP);
        output.resize(base_size + output_frames);

        // 출력 데이터 포인터 설정
        uint8_t* output_ptr = reinterpret_cast<uint8_t*>(output.data()+base_size);
        uint8_t* output_ptrs[1] = { output_ptr };

        // 리샘플링 실행
        int ret = swr_convert(swr_ctx, output_ptrs, output_frames,
            const_cast<const uint8_t**>(input_ptrs), input_frames);
        if (ret < 0) {
            char errbuf[256];
            av_strerror(ret, errbuf, sizeof(errbuf));
            std::cerr << "Resampling failed: " << errbuf << std::endl;
            return false;
        }

        // 실제 출력된 프레임 수가 계산된 것보다 적을 수 있으므로 조정
        output.resize(base_size+ret);
        return true;
    }

    // 리샘플 실행 (int16_t 입력 버전)
    bool Resample(const int16_t* input_data, size_t input_frames, std::vector<int16_t>& output) {
        if (!initialized || !swr_ctx) {
            std::cerr << "The resampler is not initialized." << std::endl;
            return false;
        }

        size_t base_size = output.size();

        // 입력 데이터 포인터 배열 설정
        const uint8_t* input_data_ptr = reinterpret_cast<const uint8_t*>(input_data);
        const uint8_t* input_ptrs[1] = { input_data_ptr };

        // 출력 버퍼 크기 계산 및 할당
        int64_t delay = swr_get_delay(swr_ctx, in_sample_rate);
        int output_frames = av_rescale_rnd(delay + input_frames,
            out_sample_rate, in_sample_rate, AV_ROUND_UP);
        output.resize(base_size+output_frames);

        // 출력 데이터 포인터 설정
        uint8_t* output_ptr = reinterpret_cast<uint8_t*>(output.data()+base_size);
        uint8_t* output_ptrs[1] = { output_ptr };

        // 리샘플링 실행
        int ret = swr_convert(swr_ctx, output_ptrs, output_frames,
            const_cast<const uint8_t**>(input_ptrs), input_frames);
        if (ret < 0) {
            char errbuf[256];
            av_strerror(ret, errbuf, sizeof(errbuf));
            std::cerr << "Resampling failed: " << errbuf << std::endl;
            return false;
        }

        // 실제 출력된 프레임 수가 계산된 것보다 적을 수 있으므로 조정
        output.resize(base_size+ret);
        return true;
    }

    // 리샘플러 컨텍스트 정리
    void destroy() {
        if (swr_ctx) {
            swr_free(&swr_ctx);
            swr_ctx = nullptr;
        }
        initialized = false;
    }

    // 마지막 샘플 플러시
    bool flush(std::vector<int16_t>& output) {
        if (!initialized || !swr_ctx) {
            return false;
        }

        // 출력 버퍼 크기 계산 및 할당
        int output_frames = 1024;  // 여유있게 할당
        output.resize(output_frames);

        // 출력 데이터 포인터 설정
        uint8_t* output_ptr = reinterpret_cast<uint8_t*>(output.data());
        uint8_t* output_ptrs[1] = { output_ptr };

        // 입력을 NULL로 하여 남은 샘플 플러시
        int ret = swr_convert(swr_ctx, output_ptrs, output_frames, NULL, 0);
        if (ret < 0) {
            char errbuf[256];
            av_strerror(ret, errbuf, sizeof(errbuf));
            std::cerr << "Flush failed: " << errbuf << std::endl;
            return false;
        }

        // 실제 출력된 프레임 수가 계산된 것보다 적을 수 있으므로 조정
        output.resize(ret);
        return ret > 0;
    }
};

/*
예제 )
#include "AudioResampler.h"

void example_usage() {
    // 1. 리샘플러 인스턴스 생성
    AudioResampler resampler;

    // 2. 입력 오디오 형식 설정 (예: 44.1kHz, 2채널, 32비트 부동소수점)
    int input_sample_rate = 44100;
    int input_channels = 2;
    AVSampleFormat input_format = AV_SAMPLE_FMT_FLT; // AV_SAMPLE_FMT_S16P ( int16_t )

    // 3. 리샘플러 초기화
    if (!resampler.initialize(input_sample_rate, input_channels, input_format)) {
        std::cerr << "리샘플러 초기화 실패" << std::endl;
        return;
    }

    // 4. 입력 데이터 (여기서는 예시로 빈 벡터를 생성)
    std::vector<float> input_data(1024 * input_channels);  // 1024 프레임, 2채널

    // 5. 출력 데이터를 저장할 벡터
    std::vector<int16_t> output_data;

    // 6. 리샘플링 수행
    resampler.resample(input_data.data(), input_data.size() / input_channels, output_data);

    // 7. 남은 샘플들 플러시
    std::vector<int16_t> flush_data;
    resampler.flush(flush_data);

    // 8. 출력 데이터 사용 (여기서는 예시로 크기만 출력)
    std::cout << "리샘플링된 데이터 크기: " << output_data.size() << " 샘플" << std::endl;
    std::cout << "플러시된 데이터 크기: " << flush_data.size() << " 샘플" << std::endl;

    // 9. 리샘플러 정리 (소멸자에서 자동으로 호출되지만, 명시적으로 호출할 수도 있습니다)
    resampler.destroy();
}
*/