// 표본률 변환기 내적 커널 AVX-512F판 — 이 파일만 /arch:AVX512로 컴파일(미리 컴파일된 헤더 안 씀). ResamplerKernel.h 참고
#include "ResamplerKernel.h"

template float resampler_simd::DotKernel::operator()<xsimd::avx512f>(xsimd::avx512f, const float*, const float*, int) const;
