#pragma once
// 표본률 변환기의 내적 커널 선택(선언만, xsimd 없음). 본문: ResamplerKernel.h, ResamplerKernel*.cpp.
// 실행 중 CPU를 보고 가장 넓은 것을 고른다: AVX-512F(512) → AVX2+FMA(256) → SSE2(128). 0 = 스칼라(예전 계산 순서).
namespace resampler_simd {
enum Level { kScalar = 0, kSse2 = 1, kAvx2 = 2, kAvx512 = 3 };
using DotFn = float (*)(const float* s, const float* h, int n);

int CpuLevel();                  // 이 CPU에서 되는 가장 높은 수준(xsimd::available_architectures 기준)
const char* LevelName(int level);
DotFn Pick(int level);           // CPU가 안 되는 수준을 주면 되는 수준까지 낮춘다
int& ForcedLevel();              // 시험용: -1 = 자동
}
