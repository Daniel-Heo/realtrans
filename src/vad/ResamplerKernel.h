#pragma once
// 표본률 변환기 내적 커널(명령어 집합별): material\SIMD_FindBytes.h와 같은 xsimd 실행 중 분기 방식.
// 템플릿 본문은 여기 있고, 명령어 집합마다 따로 컴파일한 파일에서만 명시적으로 만든다.
//   SSE2         : ResamplerKernel.cpp        (기본 빌드 옵션)
//   AVX2+FMA     : ResamplerKernel_avx2.cpp   (/arch:AVX2)
//   AVX-512F     : ResamplerKernel_avx512.cpp (/arch:AVX512)
// 주의: 여러 명령어 집합 파일에 같이 들어가므로 보조 함수는 static, 표준 라이브러리 객체를 쓰지 않는다.
#include <xsimd/xsimd.hpp>

namespace resampler_simd {
// sum(s[i]*h[i]), i < n. 두 누산기로 덧셈 의존을 끊고, 남은 꼬리는 스칼라로 더한다.
struct DotKernel {
    template <class Arch>
    float operator()(Arch, const float* s, const float* h, int n) const {
        using B = xsimd::batch<float, Arch>;
        const int W = (int)B::size;
        B a0((float)0), a1((float)0);
        int i = 0;
        for (; i + 2 * W <= n; i += 2 * W) {
            a0 = xsimd::fma(B::load_unaligned(s + i), B::load_unaligned(h + i), a0);
            a1 = xsimd::fma(B::load_unaligned(s + i + W), B::load_unaligned(h + i + W), a1);
        }
        if (i + W <= n) {
            a0 = xsimd::fma(B::load_unaligned(s + i), B::load_unaligned(h + i), a0);
            i += W;
        }
        float acc = xsimd::reduce_add(a0 + a1);
        for (; i < n; ++i) acc += s[i] * h[i];
        return acc;
    }
};
}

// 명령어 집합별 파일에서 만든다(여기서는 만들지 않음)
extern template float resampler_simd::DotKernel::operator()<xsimd::avx512f>(xsimd::avx512f, const float*, const float*, int) const;
extern template float resampler_simd::DotKernel::operator()<xsimd::fma3<xsimd::avx2>>(xsimd::fma3<xsimd::avx2>, const float*, const float*, int) const;
