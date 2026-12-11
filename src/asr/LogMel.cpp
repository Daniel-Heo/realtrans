// LogMel.cpp — transformers CohereAsrFeatureExtractor / audio_utils.mel_filter_bank 식을 그대로 옮김
#include "LogMel.h"

#include <algorithm>
#include <cmath>
#include <random>

namespace asr {
namespace {
constexpr double kPi = 3.14159265358979323846;
constexpr double kLogGuard = 5.9604644775390625e-8;   // 2^-24 (LOG_ZERO_GUARD_VALUE)
constexpr double kStdEps = 1.0e-5;                     // EPSILON
// slaney 멜 척도 상수(audio_utils.hertz_to_mel)
constexpr double kMinLogHz = 1000.0;
constexpr double kMinLogMel = 15.0;
constexpr double kLinSlope = 3.0 / 200.0;

double HzToMelSlaney(double hz) {
    if (hz >= kMinLogHz) return kMinLogMel + std::log(hz / kMinLogHz) * (27.0 / std::log(6.4));
    return hz * kLinSlope;
}
double MelToHzSlaney(double mel) {
    if (mel >= kMinLogMel) return kMinLogHz * std::exp((std::log(6.4) / 27.0) * (mel - kMinLogMel));
    return mel / kLinSlope;
}
}  // namespace

LogMel::LogMel(const LogMelConfig& cfg) : cfg_(cfg) {
    nBins_ = cfg_.nFft / 2 + 1;
    BuildWindow();
    BuildMelFilters();
    BuildFftTables();
}

void LogMel::BuildWindow() {
    // torch.hann_window(win, periodic=False) 를 nFft 가운데에 둔다(torch.stft가 양쪽에 (nFft-win)/2 씩 0을 채움)
    window_.assign(cfg_.nFft, 0.0);
    const int off = (cfg_.nFft - cfg_.winLength) / 2;
    const double denom = static_cast<double>(cfg_.winLength - 1);
    for (int i = 0; i < cfg_.winLength; ++i)
        window_[off + i] = 0.5 - 0.5 * std::cos(2.0 * kPi * i / denom);
}

void LogMel::BuildMelFilters() {
    // mel_filter_bank(n_bins, n_mels, 0, sr/2, sr, norm="slaney", mel_scale="slaney", dtype=float32)
    const int nm = cfg_.nMels;
    const double melMin = HzToMelSlaney(0.0);
    const double melMax = HzToMelSlaney(cfg_.sampleRate / 2.0);
    std::vector<double> filtHz(nm + 2);
    for (int i = 0; i < nm + 2; ++i) {
        const double mel = melMin + (melMax - melMin) * i / static_cast<double>(nm + 1);  // np.linspace
        filtHz[i] = MelToHzSlaney(mel);
    }
    std::vector<double> fftHz(nBins_);
    const double nyq = static_cast<double>(cfg_.sampleRate / 2);  // np.linspace(0, sr // 2, n_bins)
    for (int k = 0; k < nBins_; ++k) fftHz[k] = nyq * k / static_cast<double>(nBins_ - 1);

    melW_.assign(static_cast<size_t>(nm) * nBins_, 0.0f);
    melLo_.assign(nm, nBins_);
    melHi_.assign(nm, 0);
    for (int m = 0; m < nm; ++m) {
        const double dLo = filtHz[m + 1] - filtHz[m];
        const double dHi = filtHz[m + 2] - filtHz[m + 1];
        const double enorm = 2.0 / (filtHz[m + 2] - filtHz[m]);
        for (int k = 0; k < nBins_; ++k) {
            const double down = -(filtHz[m] - fftHz[k]) / dLo;
            const double up = (filtHz[m + 2] - fftHz[k]) / dHi;
            const double tri = std::max(0.0, std::min(down, up));
            // float64로 삼각형 계산 → float32로 변환 → slaney 정규화 곱(결과 float32)
            const float w = static_cast<float>(static_cast<double>(static_cast<float>(tri)) * enorm);
            melW_[static_cast<size_t>(m) * nBins_ + k] = w;
            if (w != 0.0f) {
                melLo_[m] = std::min(melLo_[m], k);
                melHi_[m] = std::max(melHi_[m], k + 1);
            }
        }
        if (melLo_[m] >= melHi_[m]) { melLo_[m] = 0; melHi_[m] = 0; }
    }
}

void LogMel::BuildFftTables() {
    const int n = cfg_.nFft;
    int bits = 0;
    while ((1 << bits) < n) ++bits;
    bitrev_.resize(n);
    for (int i = 0; i < n; ++i) {
        int r = 0;
        for (int b = 0; b < bits; ++b)
            if (i & (1 << b)) r |= 1 << (bits - 1 - b);
        bitrev_[i] = r;
    }
    twRe_.resize(n / 2);
    twIm_.resize(n / 2);
    for (int i = 0; i < n / 2; ++i) {
        twRe_[i] = std::cos(-2.0 * kPi * i / n);
        twIm_[i] = std::sin(-2.0 * kPi * i / n);
    }
}

void LogMel::Fft(double* re, double* im) const {
    const int n = cfg_.nFft;
    for (int i = 0; i < n; ++i) {
        const int j = bitrev_[i];
        if (j > i) { std::swap(re[i], re[j]); std::swap(im[i], im[j]); }
    }
    for (int len = 2; len <= n; len <<= 1) {
        const int half = len >> 1;
        const int step = n / len;
        for (int s = 0; s < n; s += len) {
            for (int k = 0; k < half; ++k) {
                const double wr = twRe_[k * step], wi = twIm_[k * step];
                const int a = s + k, b = a + half;
                const double xr = re[b] * wr - im[b] * wi;
                const double xi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr; im[a] += xi;
            }
        }
    }
}

int LogMel::Compute(const float* pcm, size_t n, std::vector<float>& out) {
    out.clear();
    if (pcm == nullptr || n < 2) return 0;
    const int nFft = cfg_.nFft, hop = cfg_.hopLength, nm = cfg_.nMels;
    const int T = FrameCount(n, hop);
    const int valid = static_cast<int>(n / static_cast<size_t>(hop));  // features_lengths = (n + 2*(nFft/2) - nFft) / hop
    const int pad = nFft / 2;

    // dither(시드: ditherSeed 또는 유효 샘플 길이 — 호출마다 다시 시작해 결정적) + preemphasis. 앞뒤 pad 만큼 0(center=True, pad_mode constant)
    sig_.assign(n + 2 * static_cast<size_t>(pad), 0.0);
    double* s = sig_.data() + pad;
    for (size_t i = 0; i < n; ++i) s[i] = pcm[i];
    if (cfg_.dither > 0.0) {
        std::mt19937_64 gen(cfg_.ditherSeed != 0 ? cfg_.ditherSeed : static_cast<uint64_t>(n));
        std::normal_distribution<double> nd(0.0, 1.0);
        for (size_t i = 0; i < n; ++i) s[i] += cfg_.dither * nd(gen);
    }
    if (cfg_.preemphasis != 0.0) {
        for (size_t i = n - 1; i >= 1; --i) s[i] -= cfg_.preemphasis * s[i - 1];
    }

    // STFT → 파워 → 멜 → log
    re_.resize(nFft); im_.resize(nFft); power_.resize(nBins_);
    logMel_.assign(static_cast<size_t>(T) * nm, 0.0);
    for (int t = 0; t < T; ++t) {
        const double* fr = sig_.data() + static_cast<size_t>(t) * hop;
        for (int i = 0; i < nFft; ++i) { re_[i] = fr[i] * window_[i]; im_[i] = 0.0; }
        Fft(re_.data(), im_.data());
        for (int k = 0; k < nBins_; ++k) power_[k] = re_[k] * re_[k] + im_[k] * im_[k];
        double* row = logMel_.data() + static_cast<size_t>(t) * nm;
        for (int m = 0; m < nm; ++m) {
            const float* w = melW_.data() + static_cast<size_t>(m) * nBins_;
            double acc = 0.0;
            for (int k = melLo_[m]; k < melHi_[m]; ++k) acc += static_cast<double>(w[k]) * power_[k];
            row[m] = std::log(acc + kLogGuard);
        }
    }

    // 멜 채널별 정규화(유효 프레임 valid 개, 분산은 n-1로 나눔), 유효 밖 프레임은 0
    out.assign(static_cast<size_t>(T) * nm, 0.0f);
    const int nv = std::max(valid, 1);
    const double dv = static_cast<double>(std::max(valid - 1, 1));
    for (int m = 0; m < nm; ++m) {
        double sum = 0.0;
        for (int t = 0; t < valid; ++t) sum += logMel_[static_cast<size_t>(t) * nm + m];
        const double mean = sum / nv;
        double sq = 0.0;
        for (int t = 0; t < valid; ++t) {
            const double d = logMel_[static_cast<size_t>(t) * nm + m] - mean;
            sq += d * d;
        }
        const double inv = 1.0 / (std::sqrt(sq / dv) + kStdEps);
        for (int t = 0; t < valid; ++t)
            out[static_cast<size_t>(t) * nm + m] = static_cast<float>((logMel_[static_cast<size_t>(t) * nm + m] - mean) * inv);
    }
    return T;
}

}  // namespace asr
