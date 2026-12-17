#pragma once
// FFmpeg 없는 표본률 변환기 (2026-12-17 이음). 출력: 모노 int16, 16 kHz.
// 예전 FFmpeg swr 래퍼를 대신한다(LGPL 의무를 없애려고). 원본·대조 시험: mic\tests\resampler\.
// 필터 설계는 FFmpeg swr 엔진 기본값과 같은 방식을 따른다:
//   카이저 창(beta 9) sinc, filter_size 32, cutoff 0.97, 필터 길이는 짝수로 올림, 정확한 유리수 비율 다위상(exact_rational),
//   비율이 정확히 나뉘지 않으면 1024 위상 중 가까운 위상(linear_interp 0).
// 출력 표본 n은 입력 시각 n*in/out에 맞춘다(지연 보정). 시작 전 입력은 0으로 본다.
// 내적은 실행 중 CPU를 보고 AVX-512F → AVX2+FMA → SSE2 커널을 고른다(ResamplerSimd.h, ResamplerKernel*.cpp).
#include <vector>
#include <cstdint>
#include <cmath>
#include <numeric>
#include <algorithm>
#include <xmmintrin.h>
#include "ResamplerSimd.h"

#ifndef AVUTIL_SAMPLEFMT_H
#define AVUTIL_SAMPLEFMT_H
// FFmpeg와 같은 값(호출하는 쪽이 int로 넘기는 값과 맞아야 한다)
enum AVSampleFormat {
    AV_SAMPLE_FMT_NONE = -1,
    AV_SAMPLE_FMT_U8, AV_SAMPLE_FMT_S16, AV_SAMPLE_FMT_S32, AV_SAMPLE_FMT_FLT, AV_SAMPLE_FMT_DBL,
    AV_SAMPLE_FMT_U8P, AV_SAMPLE_FMT_S16P, AV_SAMPLE_FMT_S32P, AV_SAMPLE_FMT_FLTP, AV_SAMPLE_FMT_DBLP,
    AV_SAMPLE_FMT_S64, AV_SAMPLE_FMT_S64P, AV_SAMPLE_FMT_NB
};
#endif

class AudioResampler {
public:
    AudioResampler() = default;
    ~AudioResampler() { destroy(); }

    // 입력 데이터는 채널이 섞인(interleaved) 배열로 본다. S16P도 같은 배열로 받는다
    // (WASAPI 자료는 늘 interleaved라서. 예전 swr 래퍼는 S16P에 포인터 하나만 넘겨 2채널 이상에서 틀렸다).
    // 2채널 이상이면 첫 채널만 쓴다(아빠 설계: 좌우 마이크를 섞으면 위상 차로 음성인식이 나빠진다).
    bool Initialize(int in_rate, int in_channels, AVSampleFormat in_fmt) {
        destroy();
        if (in_rate <= 0 || in_channels <= 0) return false;
        if (in_fmt != AV_SAMPLE_FMT_FLT && in_fmt != AV_SAMPLE_FMT_S16 && in_fmt != AV_SAMPLE_FMT_S16P) return false;
        in_rate_ = in_rate;
        channels_ = in_channels;
        int f = resampler_simd::ForcedLevel();
        level_ = f < 0 ? resampler_simd::CpuLevel() : std::min(f, resampler_simd::CpuLevel());
        dot_ = resampler_simd::Pick(level_);
        BuildFilter();
        Reset();
        initialized_ = true;
        return true;
    }

    bool Resample(const float* in, size_t frames, std::vector<int16_t>& out) {
        if (!initialized_) return false;
        size_t start = buf_.size();
        buf_.resize(start + frames);
        float* dst = buf_.data() + start;
        const int ch = channels_;
        if (ch == 1) {
            std::copy(in, in + frames, dst);
        } else {
            for (size_t f = 0; f < frames; ++f) dst[f] = in[f * ch];   // 첫 채널만
        }
        in_total_ += (int64_t)frames;
        Produce(out);
        return true;
    }

    bool Resample(const int16_t* in, size_t frames, std::vector<int16_t>& out) {
        if (!initialized_) return false;
        size_t start = buf_.size();
        buf_.resize(start + frames);
        float* dst = buf_.data() + start;
        const int ch = channels_;
        const float k = 1.0f / 32768.0f;
        for (size_t f = 0; f < frames; ++f) dst[f] = (float)in[f * ch] * k;   // 첫 채널만
        in_total_ += (int64_t)frames;
        Produce(out);
        return true;
    }

    void destroy() {
        initialized_ = false;
        buf_.clear();
        bank_.clear();
    }

    // 남은 표본을 모두 낸다(뒤를 0으로 채움). 예전 래퍼처럼 output을 덮어쓴다.
    bool flush(std::vector<int16_t>& out) {
        out.clear();
        if (!initialized_) return false;
        int64_t target = (in_total_ * out_rate_ + in_rate_ - 1) / in_rate_;
        buf_.insert(buf_.end(), (size_t)taps_, 0.0f);
        int64_t saved_total = in_total_;
        in_total_ += taps_;
        Produce(out, target);
        in_total_ = saved_total;   // 가짜 0은 다음 입력에 섞이지 않게 상태를 처음으로 돌린다
        Reset();
        return !out.empty();
    }

    int Taps() const { return taps_; }
    int Phases() const { return phases_; }
    int SimdLevel() const { return level_; }   // resampler_simd::Level

private:
    int level_ = 0;
    resampler_simd::DotFn dot_ = nullptr;

    int in_rate_ = 0;
    int out_rate_ = 16000;
    int channels_ = 0;
    bool initialized_ = false;

    bool exact_ = true;
    int64_t step_num_ = 0;      // 출력 한 표본마다 위상 누적값이 늘어나는 양
    int64_t step_den_ = 1;      // 근사 비율일 때 나누는 값
    int phases_ = 1;
    int taps_ = 1;
    int center_ = 0;
    std::vector<float> bank_;   // phases_ * taps_

    std::vector<float> buf_;    // 모노 입력. buf_[0] = 절대 위치 base_
    int64_t base_ = 0;
    int64_t in_total_ = 0;
    int64_t n_out_ = 0;

    static double BesselI0(double x) {
        double sum = 1.0, term = 1.0, q = x * x / 4.0;
        for (int k = 1; k < 200; ++k) {
            term *= q / ((double)k * k);
            sum += term;
            if (term < sum * 1e-17) break;
        }
        return sum;
    }

    void BuildFilter() {
        const double cutoff = 0.97, beta = 9.0;
        const int filter_size = 32;
        if (in_rate_ == out_rate_) {
            exact_ = true; phases_ = 1; taps_ = 1; center_ = 0;
            step_num_ = 1; step_den_ = 1;
            bank_.assign(1, 1.0f);
            return;
        }
        int64_t g = std::gcd((int64_t)in_rate_, (int64_t)out_rate_);
        int64_t L = out_rate_ / g, M = in_rate_ / g;
        if (L <= 1024) {
            exact_ = true; phases_ = (int)L; step_num_ = M; step_den_ = 1;
        } else {
            exact_ = false; phases_ = 1024;
            step_num_ = (int64_t)in_rate_ * phases_; step_den_ = out_rate_;
        }
        double factor = std::min((double)out_rate_ * cutoff / in_rate_, 1.0);
        taps_ = std::max((int)std::ceil(filter_size / factor), 1);
        if (taps_ > 1) taps_ = (taps_ + 1) & ~1;   // FFmpeg resample.c:195처럼 짝수로 올림(48k=100, 44.1k=92)
        center_ = (taps_ - 1) / 2;
        bank_.assign((size_t)phases_ * taps_, 0.0f);
        const double pi = 3.14159265358979323846;
        const double i0b = BesselI0(beta);
        std::vector<double> tab(taps_);
        for (int ph = 0; ph < phases_; ++ph) {
            double norm = 0.0;
            for (int i = 0; i < taps_; ++i) {
                double x = pi * ((double)(i - center_) - (double)ph / phases_) * factor;
                double y = (x == 0.0) ? 1.0 : std::sin(x) / x;
                double w = 2.0 * x / (factor * taps_ * pi);
                y *= BesselI0(beta * std::sqrt(std::max(1.0 - w * w, 0.0))) / i0b;
                tab[i] = y;
                norm += y;
            }
            for (int i = 0; i < taps_; ++i) bank_[(size_t)ph * taps_ + i] = (float)(tab[i] / norm);
        }
    }

    void Reset() {
        buf_.assign((size_t)center_, 0.0f);   // 시작 전 입력 = 0
        base_ = -center_;
        in_total_ = 0;
        n_out_ = 0;
    }

    // 출력 n의 (입력 위치, 위상)
    void Locate(int64_t n, int64_t& idx, int& ph) const {
        int64_t acc = exact_ ? n * step_num_ : (n * step_num_ + step_den_ / 2) / step_den_;
        idx = acc / phases_;
        ph = (int)(acc % phases_);
    }

    void Produce(std::vector<int16_t>& out, int64_t limit = INT64_MAX) {
        const float* bank = bank_.data();
        const int T = taps_;
        const resampler_simd::DotFn dot = dot_;
        // 정확한 비율이면 위치·위상을 나눗셈 없이 더해 간다(Locate와 같은 값)
        const int64_t step_idx = exact_ ? step_num_ / phases_ : 0;
        const int step_ph = exact_ ? (int)(step_num_ % phases_) : 0;
        const int64_t last_idx = in_total_ - T + center_;   // first + T <= in_total_ 인 가장 큰 idx
        int64_t idx; int ph;
        Locate(n_out_, idx, ph);
        for (; n_out_ < limit && idx <= last_idx; ++n_out_) {
            const float* s = buf_.data() + (idx - center_ - base_);
            const float* h = bank + (size_t)ph * T;
            // MSVC lrintf는 CRT 함수 호출이라 느리다(60초에 27.1ms → 0.8ms): 먼저 정수 경계로 자르고
            // cvtss2si(기본 반올림=가장 가까운 짝수, lrintf와 같은 값. 대조 시험에서 다른 값 0건)
            float x = std::clamp(dot(s, h, T) * 32768.0f, -32768.0f, 32767.0f);
            out.push_back((int16_t)_mm_cvt_ss2si(_mm_set_ss(x)));
            if (exact_) {
                idx += step_idx; ph += step_ph;
                if (ph >= phases_) { ph -= phases_; ++idx; }
            } else {
                Locate(n_out_ + 1, idx, ph);
            }
        }
        // 다음 출력에 필요 없는 앞부분을 버린다(idx는 n_out_의 값)
        int64_t keep = std::min(idx - center_, in_total_);
        if (keep > base_) {
            size_t drop = (size_t)std::min<int64_t>(keep - base_, (int64_t)buf_.size());
            buf_.erase(buf_.begin(), buf_.begin() + drop);
            base_ += (int64_t)drop;
        }
    }
};
