// LogMel.h — Cohere Transcribe 2.0 로그 멜 특징(transformers CohereAsrFeatureExtractor와 같은 식)
// 순서: dither → preemphasis(0.97) → STFT(n_fft 512, Hann 400(periodic=False), hop 160, center=True, 0 패딩)
//       → 파워 → 멜 128(slaney 척도·slaney 정규화) → log(x + 2^-24) → 멜 채널별 평균·표준편차 정규화(유효 프레임만, 분산 n-1)
// 출력: [T][128] 행 우선, T = n/160 + 1. 마지막 프레임(유효 길이 밖)은 0.
#pragma once
#include <cstddef>
#include <cstdint>
#include <vector>

namespace asr {

struct LogMelConfig {
    int sampleRate = 16000;
    int nFft = 512;
    int winLength = 400;
    int hopLength = 160;
    int nMels = 128;
    double preemphasis = 0.97;
    double dither = 1.0e-5;   // 0이면 끔(비교 시험용)
    uint64_t ditherSeed = 0;  // dither 난수 시드. 0이면 입력 길이 n(기존 동작). 호출마다 시드로 다시 시작(D16)
};

class LogMel {
public:
    explicit LogMel(const LogMelConfig& cfg = LogMelConfig());

    // pcm: float PCM(16 kHz, -1~1). out은 T*nMels로 크기가 바뀐다. 반환: 프레임 수 T(입력이 너무 짧으면 0).
    int Compute(const float* pcm, size_t n, std::vector<float>& out);

    void SetDither(double dither) { cfg_.dither = dither; }
    void SetDitherSeed(uint64_t seed) { cfg_.ditherSeed = seed; }
    void SetConfig(const LogMelConfig& cfg) { cfg_ = cfg; }   // dither·시드만 바꿔 되돌릴 때 사용(크기 항목은 생성 때와 같아야 함)
    const LogMelConfig& Config() const { return cfg_; }
    static int FrameCount(size_t n, int hop) { return static_cast<int>(n / static_cast<size_t>(hop)) + 1; }

private:
    void BuildWindow();
    void BuildMelFilters();
    void BuildFftTables();
    void Fft(double* re, double* im) const;  // 제자리 radix-2 FFT(크기 nFft)

    LogMelConfig cfg_;
    int nBins_ = 0;                       // nFft/2 + 1
    std::vector<double> window_;          // nFft 길이(가운데 winLength만 값, 양쪽 0)
    std::vector<float> melW_;             // [nMels][nBins] (float32 — transformers와 같은 정밀도)
    std::vector<int> melLo_, melHi_;      // 필터별 0이 아닌 빈 구간 [lo, hi)
    std::vector<int> bitrev_;
    std::vector<double> twRe_, twIm_;
    // 작업 버퍼(호출 간 재사용)
    std::vector<double> sig_, re_, im_, power_;
    std::vector<double> logMel_;
};

}  // namespace asr
