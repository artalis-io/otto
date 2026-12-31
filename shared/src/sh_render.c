/*
 * sh_render.c - Shared Rendering Utilities
 *
 * SIMD-optimized span fill and alpha blending.
 * Extracted from carta/src/ct_render.c for reuse across modules.
 */

#include "sh_render.h"
#include <string.h>

/* ============================================================================
 * SIMD Support Detection
 *
 * Uses two-step __has_include capability checks so compilers that define an
 * architecture macro without shipping SIMD intrinsic headers degrade cleanly
 * to the portable scalar implementation.
 *
 * Define SH_RENDER_FORCE_SCALAR at compile time to force the scalar backend
 * for verification or benchmarking.
 * ============================================================================ */

#ifndef SH_RENDER_FORCE_SCALAR
    #if defined(__AVX2__)
        #if defined(__has_include)
            #if __has_include(<immintrin.h>)
                #include <immintrin.h>
                #define SH_HAVE_AVX2 1
                #define SH_HAVE_SSE2 1
            #endif
        #else
            #include <immintrin.h>
            #define SH_HAVE_AVX2 1
            #define SH_HAVE_SSE2 1
        #endif
    #endif
    #if !defined(SH_HAVE_SSE2) && (defined(__SSE2__) || defined(_M_X64) || \
        (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
        #if defined(__has_include)
            #if __has_include(<emmintrin.h>)
                #include <emmintrin.h>
                #define SH_HAVE_SSE2 1
            #endif
        #else
            #include <emmintrin.h>
            #define SH_HAVE_SSE2 1
        #endif
    #endif
    #if !defined(SH_HAVE_SSE2) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
        #if defined(__has_include)
            #if __has_include(<arm_neon.h>)
                #include <arm_neon.h>
                #define SH_HAVE_NEON 1
            #endif
        #else
            #include <arm_neon.h>
            #define SH_HAVE_NEON 1
        #endif
    #endif
#endif

/* ============================================================================
 * Backend Introspection
 * ============================================================================ */

const char *sh_render_simd_backend(void)
{
#if defined(SH_HAVE_AVX2)
    return "avx2";
#elif defined(SH_HAVE_SSE2)
    return "sse2";
#elif defined(SH_HAVE_NEON)
    return "neon";
#else
    return "scalar";
#endif
}

/* ============================================================================
 * Pixel Operations (Single)
 * ============================================================================ */

uint32_t sh_get_pixel(const uint8_t *pixels, int buf_width, int buf_height,
                      int x, int y)
{
    if (!pixels || x < 0 || x >= buf_width || y < 0 || y >= buf_height) {
        return 0;
    }
    size_t offset = ((size_t)y * (size_t)buf_width + (size_t)x) * 4;
    return SH_RGBA(pixels[offset], pixels[offset + 1],
                   pixels[offset + 2], pixels[offset + 3]);
}

void sh_set_pixel(uint8_t *pixels, int buf_width, int buf_height,
                  int x, int y, uint32_t color)
{
    if (!pixels || x < 0 || x >= buf_width || y < 0 || y >= buf_height) {
        return;
    }
    size_t offset = ((size_t)y * (size_t)buf_width + (size_t)x) * 4;
    pixels[offset + 0] = SH_COLOR_R(color);
    pixels[offset + 1] = SH_COLOR_G(color);
    pixels[offset + 2] = SH_COLOR_B(color);
    pixels[offset + 3] = SH_COLOR_A(color);
}

void sh_blend_pixel_unchecked(uint8_t *pixel, uint32_t color)
{
    if (!pixel) return;

    uint8_t sr = SH_COLOR_R(color);
    uint8_t sg = SH_COLOR_G(color);
    uint8_t sb = SH_COLOR_B(color);
    uint8_t sa = SH_COLOR_A(color);

    /* Fast path: fully opaque */
    if (sa == 255) {
        pixel[0] = sr;
        pixel[1] = sg;
        pixel[2] = sb;
        pixel[3] = 255;
        return;
    }

    /* Fast path: fully transparent */
    if (sa == 0) return;

    /* Alpha blending */
    uint8_t dr = pixel[0];
    uint8_t dg = pixel[1];
    uint8_t db = pixel[2];
    uint8_t da = pixel[3];

    /* Porter-Duff source-over: out_a = src_a + dst_a * (1 - src_a) */
    uint16_t out_a = (uint16_t)(sa + (da * (255 - sa)) / 255);
    if (out_a == 0) return;

    pixel[0] = (uint8_t)((sr * sa + dr * da * (255 - sa) / 255) / out_a);
    pixel[1] = (uint8_t)((sg * sa + dg * da * (255 - sa) / 255) / out_a);
    pixel[2] = (uint8_t)((sb * sa + db * da * (255 - sa) / 255) / out_a);
    pixel[3] = (uint8_t)out_a;
}

void sh_blend_pixel(uint8_t *pixels, int buf_width, int buf_height,
                    int x, int y, uint32_t color)
{
    if (!pixels || x < 0 || x >= buf_width || y < 0 || y >= buf_height) {
        return;
    }
    size_t offset = ((size_t)y * (size_t)buf_width + (size_t)x) * 4;
    sh_blend_pixel_unchecked(pixels + offset, color);
}

/* ============================================================================
 * Span Fill (Scalar Reference)
 * ============================================================================ */

void sh_fill_span_unchecked_scalar(uint8_t *row, int x_start, int x_end,
                                   uint32_t color)
{
    if (!row || x_start < 0 || x_start > x_end) return;

    uint8_t sr = SH_COLOR_R(color);
    uint8_t sg = SH_COLOR_G(color);
    uint8_t sb = SH_COLOR_B(color);
    uint8_t sa = SH_COLOR_A(color);

    if (sa == 255) {
        const uint8_t px[4] = {sr, sg, sb, 255};
        for (size_t x = (size_t)x_start; x <= (size_t)x_end; x++) {
            memcpy(row + x * 4, px, 4);
        }
        return;
    }

    if (sa == 0) return;

    /*
     * Alpha blending using fast integer approximation.
     *   rgb: (src * sa + dst * inv_sa + 128) >> 8
     *   a:   sa + ((da * inv_sa + 128) >> 8)
     */
    uint16_t inv_sa = (uint16_t)(255 - sa);
    uint16_t sr_sa = (uint16_t)((uint16_t)sr * sa);
    uint16_t sg_sa = (uint16_t)((uint16_t)sg * sa);
    uint16_t sb_sa = (uint16_t)((uint16_t)sb * sa);

    for (size_t x = (size_t)x_start; x <= (size_t)x_end; x++) {
        uint8_t *p = row + x * 4;
        uint8_t dr = p[0];
        uint8_t dg = p[1];
        uint8_t db = p[2];
        uint8_t da = p[3];

        p[0] = (uint8_t)((sr_sa + (uint16_t)dr * inv_sa + 128) >> 8);
        p[1] = (uint8_t)((sg_sa + (uint16_t)dg * inv_sa + 128) >> 8);
        p[2] = (uint8_t)((sb_sa + (uint16_t)db * inv_sa + 128) >> 8);

        uint16_t out_a = (uint16_t)(sa + (((uint16_t)da * inv_sa + 128) >> 8));
        p[3] = (uint8_t)(out_a > 255 ? 255 : out_a);
    }
}

void sh_fill_span_scalar(uint8_t *pixels, int buf_width, int buf_height,
                         int y, int x_start, int x_end, uint32_t color)
{
    if (!pixels || buf_width <= 0 || buf_height <= 0) return;
    if (y < 0 || y >= buf_height) return;

    if (x_start < 0) x_start = 0;
    if (x_end >= buf_width) x_end = buf_width - 1;
    if (x_start > x_end) return;

    uint8_t *row = pixels + (size_t)y * (size_t)buf_width * 4;
    sh_fill_span_unchecked_scalar(row, x_start, x_end, color);
}

/* ============================================================================
 * Span Fill (SIMD-Optimized)
 * ============================================================================ */

void sh_fill_span_unchecked(uint8_t *row, int x_start, int x_end, uint32_t color)
{
    if (!row || x_start < 0 || x_start > x_end) return;

#if !defined(SH_HAVE_AVX2) && !defined(SH_HAVE_SSE2) && !defined(SH_HAVE_NEON)
    sh_fill_span_unchecked_scalar(row, x_start, x_end, color);
#else
    uint8_t sr = SH_COLOR_R(color);
    uint8_t sg = SH_COLOR_G(color);
    uint8_t sb = SH_COLOR_B(color);
    uint8_t sa = SH_COLOR_A(color);

    size_t x = (size_t)x_start;
    size_t remaining = (size_t)x_end - x + 1;

    /* Fast path: opaque color - use SIMD when available */
    if (sa == 255) {
        const uint8_t px[4] = {sr, sg, sb, 255};

#if defined(SH_HAVE_AVX2) || defined(SH_HAVE_SSE2)
        int rgba_i;
        memcpy(&rgba_i, px, sizeof(rgba_i));
#endif
#if defined(SH_HAVE_AVX2)
        /* AVX2: write 8 pixels (32 bytes) at a time */
        if (remaining >= 8) {
            __m256i rgba_vec = _mm256_set1_epi32(rgba_i);
            for (; remaining >= 8; x += 8, remaining -= 8) {
                _mm256_storeu_si256((void *)(row + x * 4), rgba_vec);
            }
        }
#endif
#if defined(SH_HAVE_SSE2)
        /* SSE2: write 4 pixels (16 bytes) at a time */
        if (remaining >= 4) {
            __m128i rgba_vec = _mm_set1_epi32(rgba_i);
            for (; remaining >= 4; x += 4, remaining -= 4) {
                _mm_storeu_si128((void *)(row + x * 4), rgba_vec);
            }
        }
#elif defined(SH_HAVE_NEON)
        /* NEON: write 4 pixels (16 bytes) at a time via unaligned byte store */
        if (remaining >= 4) {
            uint32_t rgba_u32;
            memcpy(&rgba_u32, px, sizeof(rgba_u32));
            uint8x16_t rgba_vec = vreinterpretq_u8_u32(vdupq_n_u32(rgba_u32));
            for (; remaining >= 4; x += 4, remaining -= 4) {
                vst1q_u8(row + x * 4, rgba_vec);
            }
        }
#endif
        /* Scalar remainder */
        if (remaining > 0) {
            sh_fill_span_unchecked_scalar(row, (int)x, x_end, color);
        }
        return;
    }

    /* Transparent - nothing to do */
    if (sa == 0) return;

    /*
     * Alpha blending using fast integer approximation.
     *   rgb: (src * sa + dst * inv_sa + 128) >> 8
     *   a:   ((sa << 8) + da * inv_sa + 128) >> 8
     *        == sa + ((da * inv_sa + 128) >> 8)
     *
     * Range proof for 16-bit unsigned arithmetic (sa in [1,254], da in [0,255]):
     *   max RGB sum = 255*sa + 255*(255 - sa) + 128 = 65153 <= 65535
     *   max A   sum = 256*sa + 255*(255 - sa) + 128 = 65153 + sa <= 65407 <= 65535
     *   max shifted = 65407 >> 8 = 255
     */
    uint16_t inv_sa = (uint16_t)(255 - sa);
    uint16_t sr_sa = (uint16_t)((uint16_t)sr * sa);
    uint16_t sg_sa = (uint16_t)((uint16_t)sg * sa);
    uint16_t sb_sa = (uint16_t)((uint16_t)sb * sa);
    uint16_t sa_hi = (uint16_t)((uint16_t)sa << 8);

#if defined(SH_HAVE_SSE2)
    /*
     * SIMD alpha blending: process 4 pixels at a time.
     * Each pixel is RGBA (4 bytes), so 4 pixels = 16 bytes = 128 bits.
     */
    if (remaining >= 4) {
        __m128i inv_alpha = _mm_set1_epi16((short)inv_sa);
        __m128i const_128 = _mm_set1_epi16(128);
        __m128i const_255 = _mm_set1_epi16(255);
        __m128i zero = _mm_setzero_si128();

        /* src pattern for 2 pixels: sr_sa, sg_sa, sb_sa, sa_hi (repeated) */
        __m128i src_pattern = _mm_set_epi16((short)sa_hi, (short)sb_sa,
                                            (short)sg_sa, (short)sr_sa,
                                            (short)sa_hi, (short)sb_sa,
                                            (short)sg_sa, (short)sr_sa);

        for (; remaining >= 4; x += 4, remaining -= 4) {
            uint8_t *p = row + x * 4;
            __m128i dst = _mm_loadu_si128((const void *)p);

            /* Unpack to 16-bit: dst_lo = pixels 0-1, dst_hi = pixels 2-3 */
            __m128i dst_lo = _mm_unpacklo_epi8(dst, zero);
            __m128i dst_hi = _mm_unpackhi_epi8(dst, zero);

            /* Multiply destination by inv_alpha */
            __m128i d_inv_lo = _mm_mullo_epi16(dst_lo, inv_alpha);
            __m128i d_inv_hi = _mm_mullo_epi16(dst_hi, inv_alpha);

            /* Add src + dst*inv + 128 */
            __m128i sum_lo = _mm_add_epi16(d_inv_lo, src_pattern);
            __m128i sum_hi = _mm_add_epi16(d_inv_hi, src_pattern);
            sum_lo = _mm_add_epi16(sum_lo, const_128);
            sum_hi = _mm_add_epi16(sum_hi, const_128);

            /* Logical shift right by 8 (unsigned 16-bit) */
            sum_lo = _mm_srli_epi16(sum_lo, 8);
            sum_hi = _mm_srli_epi16(sum_hi, 8);

            /* Clamp to 255 */
            sum_lo = _mm_min_epi16(sum_lo, const_255);
            sum_hi = _mm_min_epi16(sum_hi, const_255);

            /* Pack back to 8-bit */
            __m128i result = _mm_packus_epi16(sum_lo, sum_hi);

            /* Store 4 pixels */
            _mm_storeu_si128((void *)p, result);
        }
    }
#elif defined(SH_HAVE_NEON)
    /*
     * NEON alpha blending: process 4 pixels at a time.
     */
    if (remaining >= 4) {
        uint16_t src_vals[8] = {
            sr_sa, sg_sa, sb_sa, sa_hi,
            sr_sa, sg_sa, sb_sa, sa_hi
        };
        uint16x8_t src_pattern = vld1q_u16(src_vals);
        uint16x8_t inv_alpha = vdupq_n_u16(inv_sa);
        uint16x8_t const_128 = vdupq_n_u16(128);

        for (; remaining >= 4; x += 4, remaining -= 4) {
            uint8_t *p = row + x * 4;
            uint8x16_t dst = vld1q_u8(p);

            /* Unpack to 16-bit: lo = pixels 0-1, hi = pixels 2-3 */
            uint16x8_t dst_lo = vmovl_u8(vget_low_u8(dst));
            uint16x8_t dst_hi = vmovl_u8(vget_high_u8(dst));

            /* Multiply destination by inv_alpha */
            uint16x8_t d_inv_lo = vmulq_u16(dst_lo, inv_alpha);
            uint16x8_t d_inv_hi = vmulq_u16(dst_hi, inv_alpha);

            /* Add src + dst*inv + 128 */
            uint16x8_t sum_lo = vaddq_u16(d_inv_lo, src_pattern);
            uint16x8_t sum_hi = vaddq_u16(d_inv_hi, src_pattern);
            sum_lo = vaddq_u16(sum_lo, const_128);
            sum_hi = vaddq_u16(sum_hi, const_128);

            /* Shift right by 8 */
            sum_lo = vshrq_n_u16(sum_lo, 8);
            sum_hi = vshrq_n_u16(sum_hi, 8);

            /* Pack back to 8-bit (saturating narrow) */
            uint8x8_t result_lo = vqmovn_u16(sum_lo);
            uint8x8_t result_hi = vqmovn_u16(sum_hi);
            uint8x16_t result = vcombine_u8(result_lo, result_hi);

            /* Store 4 pixels */
            vst1q_u8(p, result);
        }
    }
#endif

    /* Scalar remainder */
    if (remaining > 0) {
        sh_fill_span_unchecked_scalar(row, (int)x, x_end, color);
    }
#endif
}

void sh_fill_span(uint8_t *pixels, int buf_width, int buf_height,
                  int y, int x_start, int x_end, uint32_t color)
{
    if (!pixels || buf_width <= 0 || buf_height <= 0) return;

    /* Bounds check y once */
    if (y < 0 || y >= buf_height) return;

    /* Clip x range to buffer */
    if (x_start < 0) x_start = 0;
    if (x_end >= buf_width) x_end = buf_width - 1;
    if (x_start > x_end) return;

    uint8_t *row = pixels + (size_t)y * (size_t)buf_width * 4;
    sh_fill_span_unchecked(row, x_start, x_end, color);
}

/* ============================================================================
 * Buffer Operations (Scalar Reference)
 * ============================================================================ */

void sh_clear_buffer_scalar(uint8_t *pixels, int buf_width, int buf_height,
                            uint32_t color)
{
    if (!pixels || buf_width <= 0 || buf_height <= 0) return;

    uint8_t r = SH_COLOR_R(color);
    uint8_t g = SH_COLOR_G(color);
    uint8_t b = SH_COLOR_B(color);
    uint8_t a = SH_COLOR_A(color);

    size_t num_pixels = (size_t)buf_width * (size_t)buf_height;

    /* Fast path: if all components are the same, use memset */
    if (r == g && g == b && b == a) {
        memset(pixels, r, num_pixels * 4);
        return;
    }

    const uint8_t px[4] = {r, g, b, a};
    for (size_t i = 0; i < num_pixels; i++) {
        memcpy(pixels + i * 4, px, 4);
    }
}

void sh_clear_rect_scalar(uint8_t *pixels, int buf_width, int buf_height,
                          int x, int y, int w, int h, uint32_t color)
{
    if (!pixels || buf_width <= 0 || buf_height <= 0 || w <= 0 || h <= 0) {
        return;
    }

    /* Clip to buffer bounds (overflow-safe) */
    if (x < 0) {
        if (x <= -w) return;
        w += x;
        x = 0;
    }
    if (y < 0) {
        if (y <= -h) return;
        h += y;
        y = 0;
    }
    if (x >= buf_width || y >= buf_height) return;
    if (w > buf_width - x) w = buf_width - x;
    if (h > buf_height - y) h = buf_height - y;
    if (w <= 0 || h <= 0) return;

    /* Fill each row as a span */
    for (int row = y; row < y + h; row++) {
        sh_fill_span_scalar(pixels, buf_width, buf_height, row,
                            x, x + w - 1, color);
    }
}

/* ============================================================================
 * Buffer Operations (SIMD-Optimized)
 * ============================================================================ */

void sh_clear_buffer(uint8_t *pixels, int buf_width, int buf_height,
                     uint32_t color)
{
    if (!pixels || buf_width <= 0 || buf_height <= 0) return;

#if !defined(SH_HAVE_AVX2) && !defined(SH_HAVE_SSE2) && !defined(SH_HAVE_NEON)
    sh_clear_buffer_scalar(pixels, buf_width, buf_height, color);
#else
    uint8_t r = SH_COLOR_R(color);
    uint8_t g = SH_COLOR_G(color);
    uint8_t b = SH_COLOR_B(color);
    uint8_t a = SH_COLOR_A(color);

    size_t num_pixels = (size_t)buf_width * (size_t)buf_height;

    /* Fast path: if all components are the same, use memset */
    if (r == g && g == b && b == a) {
        memset(pixels, r, num_pixels * 4);
        return;
    }

    const uint8_t px[4] = {r, g, b, a};
    size_t i = 0;

#if defined(SH_HAVE_AVX2) || defined(SH_HAVE_SSE2)
    int rgba_i;
    memcpy(&rgba_i, px, sizeof(rgba_i));
#endif
#if defined(SH_HAVE_AVX2)
    /* AVX2: clear 8 pixels at a time */
    if (num_pixels - i >= 8) {
        __m256i rgba_vec = _mm256_set1_epi32(rgba_i);
        for (; num_pixels - i >= 8; i += 8) {
            _mm256_storeu_si256((void *)(pixels + i * 4), rgba_vec);
        }
    }
#endif
#if defined(SH_HAVE_SSE2)
    /* SSE2: clear 4 pixels at a time */
    if (num_pixels - i >= 4) {
        __m128i rgba_vec = _mm_set1_epi32(rgba_i);
        for (; num_pixels - i >= 4; i += 4) {
            _mm_storeu_si128((void *)(pixels + i * 4), rgba_vec);
        }
    }
#elif defined(SH_HAVE_NEON)
    /* NEON: clear 4 pixels at a time via unaligned byte store */
    if (num_pixels - i >= 4) {
        uint32_t rgba_u32;
        memcpy(&rgba_u32, px, sizeof(rgba_u32));
        uint8x16_t rgba_vec = vreinterpretq_u8_u32(vdupq_n_u32(rgba_u32));
        for (; num_pixels - i >= 4; i += 4) {
            vst1q_u8(pixels + i * 4, rgba_vec);
        }
    }
#endif

    /* Scalar remainder (at most 3 pixels) */
    if (i < num_pixels) {
        sh_clear_buffer_scalar(pixels + i * 4, (int)(num_pixels - i), 1, color);
    }
#endif
}

void sh_clear_rect(uint8_t *pixels, int buf_width, int buf_height,
                   int x, int y, int w, int h, uint32_t color)
{
    if (!pixels || buf_width <= 0 || buf_height <= 0 || w <= 0 || h <= 0) {
        return;
    }

    /* Clip to buffer bounds (overflow-safe) */
    if (x < 0) {
        if (x <= -w) return;
        w += x;
        x = 0;
    }
    if (y < 0) {
        if (y <= -h) return;
        h += y;
        y = 0;
    }
    if (x >= buf_width || y >= buf_height) return;
    if (w > buf_width - x) w = buf_width - x;
    if (h > buf_height - y) h = buf_height - y;
    if (w <= 0 || h <= 0) return;

    /* Fill each row as a span */
    for (int row = y; row < y + h; row++) {
        sh_fill_span(pixels, buf_width, buf_height, row, x, x + w - 1, color);
    }
}
