/* libFLAC - Free Lossless Audio Codec library
 *
 * ARM NEON LPC restoration for the *decoder*.
 *
 * libFLAC 1.5.0 ships NEON code only for the encoder (lpc_intrin_neon.c:
 * autocorrelation analysis and residual computation).  The decoder's hot
 * function, FLAC__lpc_restore_signal()/_wide(), is plain C, so this file adds
 * NEON kernels for it, following the same bridge convention as the ESP32-S3
 * Xtensa port (lib/libflac/lpc_intrin_xtensa.c):
 *
 *   - keep libFLAC's calling convention: `data` points at the first output
 *     sample, the `order` warm-up samples live at data[-order .. -1];
 *   - coefficient/order/quantization validation, falling back to C (return 0)
 *     for anything the kernels do not cover;
 *   - bit-exact results (verified against the C reference on ARM under QEMU).
 *
 * Algorithm
 * ---------
 * The restoration is a serial recurrence:
 *
 *     out[n] = residual[n] + ((sum_{j=0..order-1} qlp_coeff[j] * out[n-1-j])
 *                             >> lp_quantization)
 *
 * Four outputs are produced per iteration.  The contribution of the *known*
 * samples is accumulated as a vector over the four output lanes:
 *
 *     A[k] = sum_{j=k..order-1} qlp_coeff[j] * data[n+k-1-j]
 *
 * so lane k only needs taps j >= k (for j < k the sample is another output of
 * the same block and must not be used), which is expressed by masking the
 * first three coefficient vectors.  Once A is known, the triangular dependency
 * inside the block is resolved with three short scalar dot products:
 *
 *     out[n]   = r0 + (A0 >> q)
 *     out[n+1] = r1 + ((A1 + c[0]*out[n]) >> q)
 *     out[n+2] = r2 + ((A2 + c[0]*out[n+1] + c[1]*out[n]) >> q)
 *     out[n+3] = r3 + ((A3 + c[0]*out[n+2] + c[1]*out[n+1] + c[2]*out[n]) >> q)
 *
 * The remaining data_len % 4 outputs are done with the plain scalar loop.
 */

#ifdef HAVE_CONFIG_H
#  include <config.h>
#endif

#include <stdint.h>

#include "FLAC/assert.h"
#include "FLAC/format.h" /* FLAC__int32, FLAC__MAX_LPC_ORDER */

#if defined(FLAC__ARM_NEON_RESTORE) && (defined(__ARM_NEON) || defined(__ARM_NEON__))

#include <arm_neon.h>

/* Return non-zero when the NEON kernel handled the whole request. */
int flac_lpc_restore_signal_neon(const FLAC__int32 *residual, uint32_t data_len,
                                 const FLAC__int32 *qlp_coeff, uint32_t order,
                                 int lp_quantization, FLAC__int32 *data);
int flac_lpc_restore_signal_wide_neon(const FLAC__int32 *residual, uint32_t data_len,
                                      const FLAC__int32 *qlp_coeff, uint32_t order,
                                      int lp_quantization, FLAC__int32 *data);

/* { -1, 0, 0, 0 } .. { -1, -1, -1, 0 }: which lanes may use tap j (j = 0..2). */
static const int32_t kPrefixMask[3][4] = {
    {-1, 0, 0, 0},
    {-1, -1, 0, 0},
    {-1, -1, -1, 0},
};

/* Scalar tail, identical to libFLAC's loop. */
static void restore_tail(const FLAC__int32 *residual, uint32_t data_len,
                         const FLAC__int32 *qlp_coeff, uint32_t order,
                         int lp_quantization, FLAC__int32 *data)
{
    uint32_t n;
    for (n = 0; n < data_len; n++) {
        FLAC__int32 sum = 0;
        uint32_t    j;
        for (j = 0; j < order; j++)
            sum += qlp_coeff[j] * data[n - 1 - (int32_t)j];
        data[n] = residual[n] + (sum >> lp_quantization);
    }
}

static void restore_tail_wide(const FLAC__int32 *residual, uint32_t data_len,
                              const FLAC__int32 *qlp_coeff, uint32_t order,
                              int lp_quantization, FLAC__int32 *data)
{
    uint32_t n;
    for (n = 0; n < data_len; n++) {
        FLAC__int64 sum = 0;
        uint32_t    j;
        for (j = 0; j < order; j++)
            sum += (FLAC__int64)qlp_coeff[j] * (FLAC__int64)data[n - 1 - (int32_t)j];
        data[n] = (FLAC__int32)(residual[n] + (sum >> lp_quantization));
    }
}

int flac_lpc_restore_signal_neon(const FLAC__int32 *residual, uint32_t data_len,
                                 const FLAC__int32 *qlp_coeff, uint32_t order,
                                 int lp_quantization, FLAC__int32 *data)
{
    uint32_t n;

    if (order == 0 || order > FLAC__MAX_LPC_ORDER)
        return 0;
    if (lp_quantization < 0 || lp_quantization > 31)
        return 0;
    if (data_len == 0)
        return 1; /* nothing to restore */
    if (data_len < 4)
        return 0; /* let the C loop handle tiny blocks */

    for (n = 0; n + 4 <= data_len; n += 4) {
        int32x4_t acc_e = vdupq_n_s32(0); /* even taps */
        int32x4_t acc_o = vdupq_n_s32(0); /* odd taps: two chains hide VMLA latency */
        int32_t   a[4];
        int32_t   o0, o1, o2, o3;
        uint32_t  j = 0;

        /* Taps j < 3 need a lane mask: lane k may only use tap j >= k. */
        for (; j < order && j < 3; j++) {
            int32x4_t cv = vandq_s32(vdupq_n_s32(qlp_coeff[j]),
                                     vld1q_s32(kPrefixMask[j]));
            int32x4_t dv = vld1q_s32(data + n - 1 - j);
            if (j & 1)
                acc_o = vmlaq_s32(acc_o, cv, dv);
            else
                acc_e = vmlaq_s32(acc_e, cv, dv);
        }

        /* Remaining taps are valid for all four lanes. */
        for (; j + 2 <= order; j += 2) {
            int32x2_t c2 = vld1_s32(qlp_coeff + j);
            acc_e = vmlaq_lane_s32(acc_e, vld1q_s32(data + n - 1 - j), c2, 0);
            acc_o = vmlaq_lane_s32(acc_o, vld1q_s32(data + n - 2 - j), c2, 1);
        }
        for (; j < order; j++) {
            int32x4_t dv = vld1q_s32(data + n - 1 - j);
            if (j & 1)
                acc_o = vmlaq_lane_s32(acc_o, dv, vdup_n_s32(qlp_coeff[j]), 0);
            else
                acc_e = vmlaq_lane_s32(acc_e, dv, vdup_n_s32(qlp_coeff[j]), 0);
        }

        vst1q_s32(a, vaddq_s32(acc_e, acc_o));

        /* Resolve the in-block triangular dependency. */
        o0 = residual[n] + (a[0] >> lp_quantization);
        o1 = residual[n + 1] + ((a[1] + qlp_coeff[0] * o0) >> lp_quantization);
        o2 = residual[n + 2] +
             ((a[2] + qlp_coeff[0] * o1 + (order > 1 ? qlp_coeff[1] * o0 : 0))
              >> lp_quantization);
        o3 = residual[n + 3] +
             ((a[3] + qlp_coeff[0] * o2 + (order > 1 ? qlp_coeff[1] * o1 : 0) +
               (order > 2 ? qlp_coeff[2] * o0 : 0))
              >> lp_quantization);

        data[n]     = o0;
        data[n + 1] = o1;
        data[n + 2] = o2;
        data[n + 3] = o3;
    }

    if (n < data_len)
        restore_tail(residual + n, data_len - n, qlp_coeff, order, lp_quantization, data + n);

    return 1;
}

int flac_lpc_restore_signal_wide_neon(const FLAC__int32 *residual, uint32_t data_len,
                                      const FLAC__int32 *qlp_coeff, uint32_t order,
                                      int lp_quantization, FLAC__int32 *data)
{
    uint32_t n;

    if (order == 0 || order > FLAC__MAX_LPC_ORDER)
        return 0;
    if (lp_quantization < 0 || lp_quantization > 31)
        return 0;
    if (data_len == 0)
        return 1;
    if (data_len < 4)
        return 0;

    for (n = 0; n + 4 <= data_len; n += 4) {
        int64x2_t acc0e = vdupq_n_s64(0); /* lanes k = 0,1, even taps */
        int64x2_t acc0o = vdupq_n_s64(0); /* lanes k = 0,1, odd taps  */
        int64x2_t acc1e = vdupq_n_s64(0); /* lanes k = 2,3, even taps */
        int64x2_t acc1o = vdupq_n_s64(0); /* lanes k = 2,3, odd taps  */
        int32_t   clo[2], chi[2];
        int64_t   a0, a1, a2, a3;
        int32_t   o0, o1, o2, o3;
        int64_t   s1, s2, s3;
        uint32_t  j = 0;

        /* Taps j < 3: lane k may only use tap j >= k. */
        for (; j < order && j < 3; j++) {
            int32x4_t dv = vld1q_s32(data + n - 1 - j);
            int32_t   c  = qlp_coeff[j];

            clo[0] = c;
            clo[1] = (j >= 1) ? c : 0;
            chi[0] = (j >= 2) ? c : 0;
            chi[1] = (j >= 3) ? c : 0;
            if (j & 1) {
                acc0o = vmlal_s32(acc0o, vget_low_s32(dv), vld1_s32(clo));
                acc1o = vmlal_s32(acc1o, vget_high_s32(dv), vld1_s32(chi));
            } else {
                acc0e = vmlal_s32(acc0e, vget_low_s32(dv), vld1_s32(clo));
                acc1e = vmlal_s32(acc1e, vget_high_s32(dv), vld1_s32(chi));
            }
        }

        for (; j + 2 <= order; j += 2) {
            int32x2_t c2  = vld1_s32(qlp_coeff + j);
            int32x4_t dv0 = vld1q_s32(data + n - 1 - j);
            int32x4_t dv1 = vld1q_s32(data + n - 2 - j);
            if (j & 1) {
                acc0o = vmlal_lane_s32(acc0o, vget_low_s32(dv0), c2, 0);
                acc1o = vmlal_lane_s32(acc1o, vget_high_s32(dv0), c2, 0);
                acc0e = vmlal_lane_s32(acc0e, vget_low_s32(dv1), c2, 1);
                acc1e = vmlal_lane_s32(acc1e, vget_high_s32(dv1), c2, 1);
            } else {
                acc0e = vmlal_lane_s32(acc0e, vget_low_s32(dv0), c2, 0);
                acc1e = vmlal_lane_s32(acc1e, vget_high_s32(dv0), c2, 0);
                acc0o = vmlal_lane_s32(acc0o, vget_low_s32(dv1), c2, 1);
                acc1o = vmlal_lane_s32(acc1o, vget_high_s32(dv1), c2, 1);
            }
        }
        for (; j < order; j++) {
            int32x4_t dv = vld1q_s32(data + n - 1 - j);
            int32x2_t c2 = vdup_n_s32(qlp_coeff[j]);
            if (j & 1) {
                acc0o = vmlal_lane_s32(acc0o, vget_low_s32(dv), c2, 0);
                acc1o = vmlal_lane_s32(acc1o, vget_high_s32(dv), c2, 0);
            } else {
                acc0e = vmlal_lane_s32(acc0e, vget_low_s32(dv), c2, 0);
                acc1e = vmlal_lane_s32(acc1e, vget_high_s32(dv), c2, 0);
            }
        }

        acc0e = vaddq_s64(acc0e, acc0o);
        acc1e = vaddq_s64(acc1e, acc1o);
        a0 = vgetq_lane_s64(acc0e, 0);
        a1 = vgetq_lane_s64(acc0e, 1);
        a2 = vgetq_lane_s64(acc1e, 0);
        a3 = vgetq_lane_s64(acc1e, 1);

        o0 = (int32_t)(residual[n] + (a0 >> lp_quantization));
        s1 = a1 + (int64_t)qlp_coeff[0] * o0;
        o1 = (int32_t)(residual[n + 1] + (s1 >> lp_quantization));
        s2 = a2 + (int64_t)qlp_coeff[0] * o1 +
             (order > 1 ? (int64_t)qlp_coeff[1] * o0 : 0);
        o2 = (int32_t)(residual[n + 2] + (s2 >> lp_quantization));
        s3 = a3 + (int64_t)qlp_coeff[0] * o2 +
             (order > 1 ? (int64_t)qlp_coeff[1] * o1 : 0) +
             (order > 2 ? (int64_t)qlp_coeff[2] * o0 : 0);
        o3 = (int32_t)(residual[n + 3] + (s3 >> lp_quantization));

        data[n]     = o0;
        data[n + 1] = o1;
        data[n + 2] = o2;
        data[n + 3] = o3;
    }

    if (n < data_len)
        restore_tail_wide(residual + n, data_len - n, qlp_coeff, order, lp_quantization,
                          data + n);

    return 1;
}

#else /* !FLAC__ARM_NEON_RESTORE */

/* Keep the translation unit non-empty on non-ARM builds. */
typedef int flac_lpc_neon_restore_unused;

#endif
