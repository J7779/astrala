// Portable BLAS subset for the knowledge library off macOS (see kb_blas.hpp). Straightforward loops ordered so the
// compiler vectorises the inner one; accumulation in float like the BLAS libraries (sums of dot products in double
// would differ from Accelerate more, not less). Arguments are trusted: the callers pass consistent sizes.
#include "kb_blas.hpp"

#if !ASTRALA_MACOS   // macOS uses Accelerate

#include <cmath>
#include <cstddef>
#include <vector>

namespace astrala::feat_knowledge {

namespace {

std::size_t z(int v) noexcept { return v > 0 ? static_cast<std::size_t>(v) : 0; }

}   // namespace

void cblas_sgemm(CBLAS_ORDER order, CBLAS_TRANSPOSE ta, CBLAS_TRANSPOSE tb, int m, int n, int k, float alpha, const float* a,
                 int lda, const float* b, int ldb, float beta, float* c, int ldc) noexcept {
    if (order != CblasRowMajor || m <= 0 || n <= 0) return;
    const std::size_t M = z(m), N = z(n), K = z(k), LDA = z(lda), LDB = z(ldb), LDC = z(ldc);
    for (std::size_t i = 0; i < M; ++i) {
        float* crow = c + i * LDC;
        if (beta == 0.0F) {
            for (std::size_t j = 0; j < N; ++j) crow[j] = 0.0F;
        } else if (beta != 1.0F) {
            for (std::size_t j = 0; j < N; ++j) crow[j] *= beta;
        }
    }
    if (K == 0 || alpha == 0.0F) return;
    if (tb == CblasTrans) {
        // C[i][j] += alpha * dot(row i of op(A), row j of B): both contiguous when A is not transposed.
        std::vector<float> arow(K);
        for (std::size_t i = 0; i < M; ++i) {
            for (std::size_t p = 0; p < K; ++p) arow[p] = ta == CblasNoTrans ? a[i * LDA + p] : a[p * LDA + i];
            float* crow = c + i * LDC;
            for (std::size_t j = 0; j < N; ++j) {
                const float* brow = b + j * LDB;
                float s = 0.0F;
                for (std::size_t p = 0; p < K; ++p) s += arow[p] * brow[p];
                crow[j] += alpha * s;
            }
        }
        return;
    }
    // B not transposed: C[i][:] += alpha * A[i][p] * B[p][:] (rows of B and C contiguous).
    for (std::size_t i = 0; i < M; ++i) {
        float* crow = c + i * LDC;
        for (std::size_t p = 0; p < K; ++p) {
            const float aip = alpha * (ta == CblasNoTrans ? a[i * LDA + p] : a[p * LDA + i]);
            if (aip == 0.0F) continue;
            const float* brow = b + p * LDB;
            for (std::size_t j = 0; j < N; ++j) crow[j] += aip * brow[j];
        }
    }
}

void cblas_sgemv(CBLAS_ORDER order, CBLAS_TRANSPOSE ta, int m, int n, float alpha, const float* a, int lda, const float* x,
                 int incx, float beta, float* y, int incy) noexcept {
    if (order != CblasRowMajor || m <= 0 || n <= 0 || incx <= 0 || incy <= 0) return;
    const std::size_t M = z(m), N = z(n), LDA = z(lda), IX = z(incx), IY = z(incy);
    const std::size_t ylen = ta == CblasNoTrans ? M : N;
    for (std::size_t i = 0; i < ylen; ++i) y[i * IY] = beta == 0.0F ? 0.0F : y[i * IY] * beta;
    if (ta == CblasNoTrans) {
        for (std::size_t i = 0; i < M; ++i) {
            const float* row = a + i * LDA;
            float s = 0.0F;
            for (std::size_t j = 0; j < N; ++j) s += row[j] * x[j * IX];
            y[i * IY] += alpha * s;
        }
    } else {
        for (std::size_t i = 0; i < M; ++i) {
            const float xi = alpha * x[i * IX];
            const float* row = a + i * LDA;
            for (std::size_t j = 0; j < N; ++j) y[j * IY] += xi * row[j];
        }
    }
}

float cblas_sdot(int n, const float* x, int incx, const float* y, int incy) noexcept {
    if (n <= 0 || incx <= 0 || incy <= 0) return 0.0F;
    float s = 0.0F;
    for (std::size_t i = 0; i < z(n); ++i) s += x[i * z(incx)] * y[i * z(incy)];
    return s;
}

float cblas_snrm2(int n, const float* x, int incx) noexcept {
    if (n <= 0 || incx <= 0) return 0.0F;
    double s = 0.0;   // in double: no overflow for large components (BLAS scales instead)
    for (std::size_t i = 0; i < z(n); ++i) s += static_cast<double>(x[i * z(incx)]) * static_cast<double>(x[i * z(incx)]);
    return static_cast<float>(std::sqrt(s));
}

}   // namespace astrala::feat_knowledge

#endif
