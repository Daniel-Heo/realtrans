// 표본률 변환기 내적 커널 선택과 SSE2판(기본 빌드 옵션). ResamplerKernel.h 참고
#include "ResamplerKernel.h"
#include "ResamplerSimd.h"

template float resampler_simd::DotKernel::operator()<xsimd::sse2>(xsimd::sse2, const float*, const float*, int) const;

namespace resampler_simd {
static float DotScalar(const float* s, const float* h, int n) {
    float acc = 0.0f;
    for (int i = 0; i < n; ++i) acc += s[i] * h[i];
    return acc;
}
static float DotSse2(const float* s, const float* h, int n) { return DotKernel{}(xsimd::sse2{}, s, h, n); }
static float DotAvx2(const float* s, const float* h, int n) { return DotKernel{}(xsimd::fma3<xsimd::avx2>{}, s, h, n); }
static float DotAvx512(const float* s, const float* h, int n) { return DotKernel{}(xsimd::avx512f{}, s, h, n); }

int CpuLevel() {
    // material SIMD::FindBytesArch와 같은 기준(실행 중 CPU·운영체제 확인). Arch::available()은 늘 true라 쓰지 않음
    static const int level = [] {
        const auto archs = xsimd::available_architectures();
        if (archs.has(xsimd::avx512f{})) return (int)kAvx512;
        if (archs.has(xsimd::fma3<xsimd::avx2>{})) return (int)kAvx2;
        return (int)kSse2;
    }();
    return level;
}

const char* LevelName(int level) {
    switch (level) {
    case kAvx512: return "avx512f(512)";
    case kAvx2: return "avx2+fma(256)";
    case kSse2: return "sse2(128)";
    case kScalar: return "scalar";
    default: return "?";
    }
}

DotFn Pick(int level) {
    if (level > CpuLevel()) level = CpuLevel();
    switch (level) {
    case kAvx512: return DotAvx512;
    case kAvx2: return DotAvx2;
    case kSse2: return DotSse2;
    default: return DotScalar;
    }
}

int& ForcedLevel() {
    static int forced = -1;
    return forced;
}
}
