// The few BLAS routines the knowledge library uses (sgemm, sgemv, sdot, snrm2): Accelerate on macOS, a portable
// implementation (kb_blas_portable.cpp) elsewhere, with the same CBLAS names and argument order so the call sites are
// shared. Only row-major storage is used by the callers and supported by the portable version.
#pragma once

#if ASTRALA_MACOS
#include <Accelerate/Accelerate.h>
#else
namespace astrala::feat_knowledge {

enum CBLAS_ORDER { CblasRowMajor = 101, CblasColMajor = 102 };
enum CBLAS_TRANSPOSE { CblasNoTrans = 111, CblasTrans = 112 };

// C = alpha * op(A) * op(B) + beta * C (row-major; op = identity or transpose).
void cblas_sgemm(CBLAS_ORDER order, CBLAS_TRANSPOSE ta, CBLAS_TRANSPOSE tb, int m, int n, int k, float alpha, const float* a,
                 int lda, const float* b, int ldb, float beta, float* c, int ldc) noexcept;
// y = alpha * op(A) * x + beta * y (row-major).
void cblas_sgemv(CBLAS_ORDER order, CBLAS_TRANSPOSE ta, int m, int n, float alpha, const float* a, int lda, const float* x,
                 int incx, float beta, float* y, int incy) noexcept;
[[nodiscard]] float cblas_sdot(int n, const float* x, int incx, const float* y, int incy) noexcept;
[[nodiscard]] float cblas_snrm2(int n, const float* x, int incx) noexcept;

}   // namespace astrala::feat_knowledge
#endif
