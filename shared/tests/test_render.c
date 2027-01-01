/*
 * test_render.c - Parity, alignment, and edge-case test suite for sh_render.c
 *
 * Verifies bit-for-bit parity between active SIMD paths (AVX2/SSE2/NEON)
 * and the portable scalar reference implementation across:
 *   - Backend reporting
 *   - Exhaustive 256-alpha sweep and full 256x256 (sa, da) matrix
 *   - Empty/inverted spans, non-vector-aligned lengths (1..65, 255..257),
 *     and varied x_start offsets
 *   - Unaligned buffer base offsets 0..31 with 0xA5 canary sentinels (ASan+UBSan)
 *   - Boundary coordinates, clipping, negative/zero buffer dimensions,
 *     and sh_clear_rect edge cases
 *   - 1,000 deterministic randomized multi-layer rendering trials
 */

#include "sh_render.h"
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CANARY_BYTE 0xA5u
#define CANARY_LEN  32

static int tests_run = 0;
static int tests_passed = 0;

#define TEST(name) static void test_##name(void)
#define RUN_TEST(name) do { \
    printf("  %-52s ", #name); \
    fflush(stdout); \
    test_##name(); \
    tests_run++; \
    tests_passed++; \
    printf("[PASS]\n"); \
} while (0)

#define FAIL_MSG(...) do { \
    printf("[FAIL]\n    "); \
    printf(__VA_ARGS__); \
    printf("\n"); \
    exit(1); \
} while (0)

#define ASSERT_TRUE(cond, ...) do { \
    if (!(cond)) { \
        FAIL_MSG(__VA_ARGS__); \
    } \
} while (0)

static void check_canaries(const uint8_t *raw, size_t offset, size_t payload_len,
                           const char *ctx)
{
    for (size_t i = 0; i < offset; i++) {
        if (raw[i] != CANARY_BYTE) {
            FAIL_MSG("%s: leading canary corrupted at raw[%zu] (got 0x%02x, expected 0x%02x)",
                     ctx, i, raw[i], CANARY_BYTE);
        }
    }
    size_t tail_start = offset + payload_len;
    for (size_t i = 0; i < CANARY_LEN; i++) {
        if (raw[tail_start + i] != CANARY_BYTE) {
            FAIL_MSG("%s: trailing canary corrupted at +%zu (got 0x%02x, expected 0x%02x)",
                     ctx, i, raw[tail_start + i], CANARY_BYTE);
        }
    }
}

static void assert_buffers_equal(const uint8_t *got, const uint8_t *expected,
                                 size_t len, const char *ctx)
{
    if (memcmp(got, expected, len) != 0) {
        for (size_t i = 0; i < len; i++) {
            if (got[i] != expected[i]) {
                size_t px = i / 4;
                size_t ch = i % 4;
                FAIL_MSG("%s: mismatch at pixel %zu ch %zu (byte %zu): SIMD=%u, scalar=%u "
                         "(SIMD RGBA=[%u,%u,%u,%u], scalar RGBA=[%u,%u,%u,%u])",
                         ctx, px, ch, i, got[i], expected[i],
                         got[px * 4 + 0], got[px * 4 + 1],
                         got[px * 4 + 2], got[px * 4 + 3],
                         expected[px * 4 + 0], expected[px * 4 + 1],
                         expected[px * 4 + 2], expected[px * 4 + 3]);
            }
        }
    }
}

/* Compute expected backend string using the same two-step capability logic */
#ifndef SH_RENDER_FORCE_SCALAR
    #if defined(__AVX2__)
        #if defined(__has_include)
            #if __has_include(<immintrin.h>)
                #define TEST_EXPECTED_BACKEND "avx2"
            #endif
        #else
            #define TEST_EXPECTED_BACKEND "avx2"
        #endif
    #endif
    #if !defined(TEST_EXPECTED_BACKEND) && (defined(__SSE2__) || defined(_M_X64) || \
        (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
        #if defined(__has_include)
            #if __has_include(<emmintrin.h>)
                #define TEST_EXPECTED_BACKEND "sse2"
            #endif
        #else
            #define TEST_EXPECTED_BACKEND "sse2"
        #endif
    #endif
    #if !defined(TEST_EXPECTED_BACKEND) && (defined(__ARM_NEON) || defined(__ARM_NEON__))
        #if defined(__has_include)
            #if __has_include(<arm_neon.h>)
                #define TEST_EXPECTED_BACKEND "neon"
            #endif
        #else
            #define TEST_EXPECTED_BACKEND "neon"
        #endif
    #endif
#endif
#ifndef TEST_EXPECTED_BACKEND
    #define TEST_EXPECTED_BACKEND "scalar"
#endif

static const char *expected_backend_name(void)
{
    return TEST_EXPECTED_BACKEND;
}

/* ============================================================================
 * 1. Backend Reporting
 * ============================================================================ */

TEST(backend_reporting)
{
    const char *backend = sh_render_simd_backend();
    const char *expected = expected_backend_name();

    ASSERT_TRUE(backend != NULL, "sh_render_simd_backend() returned NULL");
    ASSERT_TRUE(strcmp(backend, expected) == 0,
                "unexpected backend: got '%s', expected '%s'", backend, expected);
}

/* ============================================================================
 * 2. Exhaustive 256-Alpha Sweep & 256x256 (sa, da) Parity
 * ============================================================================ */

TEST(alpha_bug_regression_a128_over_transparent)
{
    /*
     * Regression for the old SSE2/NEON alpha bug where src_pattern loaded
     * `sa` instead of `sa << 8`:
     *   sa=128, da=0: old SIMD gave (128 + 0 + 128) >> 8 = 1 instead of 128.
     *   sa=128, da=255: old SIMD gave (128 + 255*127 + 128) >> 8 = 127 instead of 255.
     */
    uint8_t simd_buf[5 * 4];
    uint8_t scalar_buf[5 * 4];

    /* Case A: da = 0, sa = 128 */
    memset(simd_buf, 0, sizeof(simd_buf));
    memset(scalar_buf, 0, sizeof(scalar_buf));

    uint32_t col = SH_RGBA(255, 128, 64, 128);
    sh_fill_span_unchecked(simd_buf, 0, 4, col);
    sh_fill_span_unchecked_scalar(scalar_buf, 0, 4, col);

    assert_buffers_equal(simd_buf, scalar_buf, sizeof(simd_buf),
                         "alpha_bug_a128_da0");
    ASSERT_TRUE(simd_buf[3] == 128,
                "da=0, sa=128: SIMD pixel 0 alpha=%u (expected 128)", simd_buf[3]);
    ASSERT_TRUE(simd_buf[4 * 4 + 3] == 128,
                "da=0, sa=128: tail pixel 4 alpha=%u (expected 128)", simd_buf[4 * 4 + 3]);

    /* Case B: da = 255, sa = 128 */
    for (int i = 0; i < 5; i++) {
        simd_buf[i * 4 + 0] = 200;
        simd_buf[i * 4 + 1] = 100;
        simd_buf[i * 4 + 2] = 50;
        simd_buf[i * 4 + 3] = 255;
    }
    memcpy(scalar_buf, simd_buf, sizeof(simd_buf));

    sh_fill_span_unchecked(simd_buf, 0, 4, col);
    sh_fill_span_unchecked_scalar(scalar_buf, 0, 4, col);

    assert_buffers_equal(simd_buf, scalar_buf, sizeof(simd_buf),
                         "alpha_bug_a128_da255");
    ASSERT_TRUE(simd_buf[3] == 255,
                "da=255, sa=128: SIMD pixel 0 alpha=%u (expected 255)", simd_buf[3]);
}

TEST(alpha_sweep_256_lengths_1_to_17)
{
    static const uint8_t src_rgbs[][3] = {
        {0, 0, 0},
        {255, 255, 255},
        {255, 0, 128},
        {1, 127, 254},
        {17, 85, 170}
    };
    static const uint8_t dst_pixels[][4] = {
        {0, 0, 0, 0},
        {255, 255, 255, 255},
        {0, 255, 128, 1},
        {127, 128, 254, 127},
        {128, 1, 255, 128},
        {254, 64, 32, 254}
    };

    const size_t num_src = sizeof(src_rgbs) / sizeof(src_rgbs[0]);
    const size_t num_dst = sizeof(dst_pixels) / sizeof(dst_pixels[0]);

    uint8_t raw_simd[CANARY_LEN + 17 * 4 + CANARY_LEN];
    uint8_t raw_scalar[CANARY_LEN + 17 * 4 + CANARY_LEN];
    uint8_t *buf_simd = raw_simd + CANARY_LEN;
    uint8_t *buf_scalar = raw_scalar + CANARY_LEN;

    for (int sa = 0; sa <= 255; sa++) {
        for (size_t si = 0; si < num_src; si++) {
            uint32_t color = SH_RGBA(src_rgbs[si][0], src_rgbs[si][1],
                                     src_rgbs[si][2], (uint8_t)sa);
            for (size_t di = 0; di < num_dst; di++) {
                for (int len = 1; len <= 17; len++) {
                    size_t bytes = (size_t)len * 4;
                    memset(raw_simd, CANARY_BYTE, sizeof(raw_simd));
                    memset(raw_scalar, CANARY_BYTE, sizeof(raw_scalar));

                    for (int p = 0; p < len; p++) {
                        memcpy(buf_simd + (size_t)p * 4, dst_pixels[di], 4);
                        memcpy(buf_scalar + (size_t)p * 4, dst_pixels[di], 4);
                    }

                    sh_fill_span_unchecked(buf_simd, 0, len - 1, color);
                    sh_fill_span_unchecked_scalar(buf_scalar, 0, len - 1, color);

                    char ctx[128];
                    snprintf(ctx, sizeof(ctx), "sa=%d si=%zu di=%zu len=%d",
                             sa, si, di, len);
                    assert_buffers_equal(buf_simd, buf_scalar, bytes, ctx);
                    check_canaries(raw_simd, CANARY_LEN, bytes, ctx);
                    check_canaries(raw_scalar, CANARY_LEN, bytes, ctx);
                }
            }
        }
    }
}

TEST(alpha_matrix_full_256x256)
{
    /*
     * Exhaustively check all 256 * 256 (sa, da) pairs on a 5-pixel span
     * (4 SIMD + 1 scalar tail) to prove zero overflow and exact bit parity.
     */
    uint8_t simd_buf[5 * 4];
    uint8_t scalar_buf[5 * 4];

    for (int sa = 0; sa <= 255; sa++) {
        uint32_t color = SH_RGBA(255, 127, 1, (uint8_t)sa);
        for (int da = 0; da <= 255; da++) {
            for (int p = 0; p < 5; p++) {
                simd_buf[p * 4 + 0] = 255;
                simd_buf[p * 4 + 1] = 128;
                simd_buf[p * 4 + 2] = 0;
                simd_buf[p * 4 + 3] = (uint8_t)da;
            }
            memcpy(scalar_buf, simd_buf, sizeof(simd_buf));

            sh_fill_span_unchecked(simd_buf, 0, 4, color);
            sh_fill_span_unchecked_scalar(scalar_buf, 0, 4, color);

            char ctx[64];
            snprintf(ctx, sizeof(ctx), "matrix sa=%d da=%d", sa, da);
            assert_buffers_equal(simd_buf, scalar_buf, sizeof(simd_buf), ctx);

            /* SIMD pixel 0 and scalar tail pixel 4 must match identically */
            ASSERT_TRUE(memcmp(simd_buf, simd_buf + 4 * 4, 4) == 0,
                        "matrix sa=%d da=%d: SIMD pixel 0 != tail pixel 4", sa, da);

            if (sa >= 1 && sa <= 254) {
                uint16_t inv_sa = (uint16_t)(255 - sa);
                uint16_t expected_a = (uint16_t)(sa + (((uint16_t)da * inv_sa + 128) >> 8));
                if (expected_a > 255) expected_a = 255;
                ASSERT_TRUE(simd_buf[3] == (uint8_t)expected_a,
                            "matrix sa=%d da=%d: out_a=%u != expected %u",
                            sa, da, simd_buf[3], expected_a);
            }
        }
    }
}

/* ============================================================================
 * 3. Empty/Inverted Spans, Non-Vector-Aligned Lengths, Varied x_start Offsets
 * ============================================================================ */

TEST(span_lengths_offsets_and_inverted)
{
    static const int x_starts[] = {0, 1, 2, 3, 4, 5, 7, 8, 9, 15, 16, 17};
    static const uint32_t colors[] = {
        SH_RGBA(220, 110, 55, 255),
        SH_RGBA(220, 110, 55, 0),
        SH_RGBA(220, 110, 55, 1),
        SH_RGBA(220, 110, 55, 64),
        SH_RGBA(220, 110, 55, 128),
        SH_RGBA(220, 110, 55, 200),
        SH_RGBA(220, 110, 55, 254)
    };
    const int row_width = 300;
    const size_t row_bytes = (size_t)row_width * 4;

    uint8_t raw_simd[CANARY_LEN + 300 * 4 + CANARY_LEN];
    uint8_t raw_scalar[CANARY_LEN + 300 * 4 + CANARY_LEN];
    uint8_t *row_simd = raw_simd + CANARY_LEN;
    uint8_t *row_scalar = raw_scalar + CANARY_LEN;

    /* Empty / inverted spans must be no-ops */
    for (size_t ci = 0; ci < sizeof(colors) / sizeof(colors[0]); ci++) {
        memset(raw_simd, CANARY_BYTE, sizeof(raw_simd));
        memset(raw_scalar, CANARY_BYTE, sizeof(raw_scalar));
        for (size_t i = 0; i < row_bytes; i++) {
            row_simd[i] = (uint8_t)((i * 37 + 13) & 0xFF);
            row_scalar[i] = row_simd[i];
        }

        sh_fill_span_unchecked(row_simd, 5, 4, colors[ci]);
        sh_fill_span_unchecked(row_simd, 10, 0, colors[ci]);
        sh_fill_span_unchecked(row_simd, 0, -1, colors[ci]);
        sh_fill_span_unchecked(row_simd, -5, 5, colors[ci]);
        sh_fill_span(row_simd, row_width, 1, 0, 10, 5, colors[ci]);

        assert_buffers_equal(row_simd, row_scalar, row_bytes, "inverted_span_noop");
        check_canaries(raw_simd, CANARY_LEN, row_bytes, "inverted_span_noop");
    }

    /* Lengths 1..65 and 255..257 across varied x_start offsets */
    int lengths[68];
    int n_lengths = 0;
    for (int l = 1; l <= 65; l++) lengths[n_lengths++] = l;
    lengths[n_lengths++] = 255;
    lengths[n_lengths++] = 256;
    lengths[n_lengths++] = 257;

    for (size_t ci = 0; ci < sizeof(colors) / sizeof(colors[0]); ci++) {
        for (size_t xi = 0; xi < sizeof(x_starts) / sizeof(x_starts[0]); xi++) {
            int xs = x_starts[xi];
            for (int li = 0; li < n_lengths; li++) {
                int len = lengths[li];
                int xe = xs + len - 1;
                if (xe >= row_width) continue;

                memset(raw_simd, CANARY_BYTE, sizeof(raw_simd));
                memset(raw_scalar, CANARY_BYTE, sizeof(raw_scalar));

                for (size_t i = 0; i < row_bytes; i++) {
                    uint8_t v = (uint8_t)((i * 29 + ci * 7 + xi * 11) & 0xFF);
                    row_simd[i] = v;
                    row_scalar[i] = v;
                }

                sh_fill_span_unchecked(row_simd, xs, xe, colors[ci]);
                sh_fill_span_unchecked_scalar(row_scalar, xs, xe, colors[ci]);

                char ctx[96];
                snprintf(ctx, sizeof(ctx), "span ci=%zu xs=%d len=%d", ci, xs, len);
                assert_buffers_equal(row_simd, row_scalar, row_bytes, ctx);
                check_canaries(raw_simd, CANARY_LEN, row_bytes, ctx);
                check_canaries(raw_scalar, CANARY_LEN, row_bytes, ctx);
            }
        }
    }
}

/* ============================================================================
 * 4. Unaligned Buffer Base Offsets 0..31 with 0xA5 Canaries (ASan + UBSan)
 * ============================================================================ */

TEST(unaligned_buffers_offsets_0_to_31)
{
    /*
     * Exercise every byte alignment offset 0..31 across sh_fill_span_unchecked,
     * sh_fill_span, sh_clear_buffer, and sh_clear_rect. Under UBSan this catches
     * any unaligned uint32_t* cast or misaligned vector load/store.
     */
    const int max_w = 19;
    const int max_h = 3;
    const size_t max_payload = (size_t)max_w * (size_t)max_h * 4;
    const size_t raw_size = CANARY_LEN + 32 + max_payload + CANARY_LEN;

    uint8_t *raw_simd = malloc(raw_size);
    uint8_t *raw_scalar = malloc(raw_size);
    ASSERT_TRUE(raw_simd != NULL && raw_scalar != NULL, "malloc failed");

    static const uint32_t test_colors[] = {
        SH_RGBA(12, 34, 56, 255),   /* opaque non-uniform */
        SH_RGBA(77, 77, 77, 77),    /* uniform (memset fast path) */
        SH_RGBA(200, 100, 50, 128), /* semi-transparent */
        SH_RGBA(10, 20, 30, 0)      /* transparent */
    };

    for (size_t align_off = 0; align_off < 32; align_off++) {
        size_t lead = CANARY_LEN + align_off;
        uint8_t *buf_simd = raw_simd + lead;
        uint8_t *buf_scalar = raw_scalar + lead;

        /* 4a. sh_fill_span_unchecked across lengths 1..19 */
        for (int len = 1; len <= max_w; len++) {
            size_t bytes = (size_t)len * 4;
            for (size_t ci = 0; ci < sizeof(test_colors) / sizeof(test_colors[0]); ci++) {
                memset(raw_simd, CANARY_BYTE, raw_size);
                memset(raw_scalar, CANARY_BYTE, raw_size);
                for (size_t i = 0; i < bytes; i++) {
                    buf_simd[i] = (uint8_t)((i * 13 + align_off) & 0xFF);
                    buf_scalar[i] = buf_simd[i];
                }

                sh_fill_span_unchecked(buf_simd, 0, len - 1, test_colors[ci]);
                sh_fill_span_unchecked_scalar(buf_scalar, 0, len - 1, test_colors[ci]);

                char ctx[96];
                snprintf(ctx, sizeof(ctx), "unaligned_span off=%zu len=%d ci=%zu",
                         align_off, len, ci);
                assert_buffers_equal(buf_simd, buf_scalar, bytes, ctx);
                check_canaries(raw_simd, lead, bytes, ctx);
                check_canaries(raw_scalar, lead, bytes, ctx);
            }
        }

        /* 4b. sh_clear_buffer across non-aligned pixel counts */
        static const int clear_dims[][2] = {
            {1, 1}, {3, 1}, {4, 1}, {5, 1}, {7, 1}, {8, 1}, {9, 1}, {17, 3}
        };
        for (size_t di = 0; di < sizeof(clear_dims) / sizeof(clear_dims[0]); di++) {
            int w = clear_dims[di][0];
            int h = clear_dims[di][1];
            size_t bytes = (size_t)w * (size_t)h * 4;
            for (size_t ci = 0; ci < 3; ci++) {
                memset(raw_simd, CANARY_BYTE, raw_size);
                memset(raw_scalar, CANARY_BYTE, raw_size);

                sh_clear_buffer(buf_simd, w, h, test_colors[ci]);
                sh_clear_buffer_scalar(buf_scalar, w, h, test_colors[ci]);

                char ctx[96];
                snprintf(ctx, sizeof(ctx), "unaligned_clear off=%zu %dx%d ci=%zu",
                         align_off, w, h, ci);
                assert_buffers_equal(buf_simd, buf_scalar, bytes, ctx);
                check_canaries(raw_simd, lead, bytes, ctx);
                check_canaries(raw_scalar, lead, bytes, ctx);
            }
        }

        /* 4c. sh_clear_rect on unaligned 17x3 buffer */
        {
            const int w = 17, h = 3;
            const size_t bytes = (size_t)w * (size_t)h * 4;
            memset(raw_simd, CANARY_BYTE, raw_size);
            memset(raw_scalar, CANARY_BYTE, raw_size);
            for (size_t i = 0; i < bytes; i++) {
                buf_simd[i] = (uint8_t)((i * 5 + 1) & 0xFF);
                buf_scalar[i] = buf_simd[i];
            }

            sh_clear_rect(buf_simd, w, h, 1, 0, 15, 3, test_colors[0]);
            sh_clear_rect_scalar(buf_scalar, w, h, 1, 0, 15, 3, test_colors[0]);
            sh_clear_rect(buf_simd, w, h, 2, 1, 13, 2, test_colors[2]);
            sh_clear_rect_scalar(buf_scalar, w, h, 2, 1, 13, 2, test_colors[2]);

            char ctx[96];
            snprintf(ctx, sizeof(ctx), "unaligned_rect off=%zu", align_off);
            assert_buffers_equal(buf_simd, buf_scalar, bytes, ctx);
            check_canaries(raw_simd, lead, bytes, ctx);
            check_canaries(raw_scalar, lead, bytes, ctx);
        }
    }

    free(raw_simd);
    free(raw_scalar);
}

/* ============================================================================
 * 5. Boundary Coordinates, Clipping, and Clear Edge Cases
 * ============================================================================ */

TEST(boundary_clipping_and_clear_edge_cases)
{
    uint32_t red = SH_RGBA(255, 10, 20, 255);
    uint32_t semi = SH_RGBA(20, 200, 100, 128);

    /* NULL pointer safety */
    sh_clear_buffer(NULL, 8, 8, red);
    sh_clear_buffer(NULL, 0, 0, red);
    sh_clear_buffer(NULL, -4, -4, red);
    sh_clear_buffer_scalar(NULL, 8, 8, red);
    sh_clear_rect(NULL, 8, 8, 0, 0, 4, 4, red);
    sh_clear_rect_scalar(NULL, 8, 8, 0, 0, 4, 4, red);
    sh_fill_span(NULL, 8, 8, 0, 0, 4, red);
    sh_fill_span_scalar(NULL, 8, 8, 0, 0, 4, red);
    sh_fill_span_unchecked(NULL, 0, 4, red);
    sh_fill_span_unchecked_scalar(NULL, 0, 4, red);

    /* Non-positive dimensions in sh_clear_buffer must be complete no-ops.
     * Note: (-4) * (-4) == +16 without the guard, which would corrupt memory! */
    uint8_t sentinel[64];
    memset(sentinel, CANARY_BYTE, sizeof(sentinel));

    static const int bad_dims[][2] = {
        {0, 0}, {0, 4}, {4, 0}, {-1, 4}, {4, -1}, {-4, -4}, {-100, -100}
    };
    for (size_t i = 0; i < sizeof(bad_dims) / sizeof(bad_dims[0]); i++) {
        int bw = bad_dims[i][0];
        int bh = bad_dims[i][1];
        sh_clear_buffer(sentinel, bw, bh, red);
        sh_clear_buffer_scalar(sentinel, bw, bh, red);
        sh_clear_rect(sentinel, bw, bh, 0, 0, 4, 4, red);
        sh_clear_rect_scalar(sentinel, bw, bh, 0, 0, 4, 4, red);
        sh_fill_span(sentinel, bw, bh, 0, 0, 3, red);
        sh_fill_span_scalar(sentinel, bw, bh, 0, 0, 3, red);
        for (size_t b = 0; b < sizeof(sentinel); b++) {
            ASSERT_TRUE(sentinel[b] == CANARY_BYTE,
                        "bad_dims (%d,%d) modified sentinel[%zu]=0x%02x",
                        bw, bh, b, sentinel[b]);
        }
    }

    /* sh_clear_rect clipping edge cases */
    const int w = 13, h = 7;
    const size_t bytes = (size_t)w * (size_t)h * 4;
    uint8_t raw_simd[CANARY_LEN + 13 * 7 * 4 + CANARY_LEN];
    uint8_t raw_scalar[CANARY_LEN + 13 * 7 * 4 + CANARY_LEN];
    uint8_t *buf_simd = raw_simd + CANARY_LEN;
    uint8_t *buf_scalar = raw_scalar + CANARY_LEN;

    static const int rect_cases[][4] = {
        {0, 0, 0, 5},         /* zero width */
        {0, 0, 5, 0},         /* zero height */
        {2, 2, -5, 3},        /* negative width */
        {2, 2, 3, -5},        /* negative height */
        {-10, 0, 5, 5},       /* completely left */
        {13, 0, 5, 5},        /* completely right */
        {0, -10, 5, 5},       /* completely above */
        {0, 7, 5, 5},         /* completely below */
        {INT_MIN, 0, 10, 5},  /* INT_MIN x (overflow guard) */
        {0, INT_MIN, 5, 10},  /* INT_MIN y (overflow guard) */
        {-3, -2, 8, 5},       /* top-left overlap */
        {9, 4, 10, 10},       /* bottom-right overlap */
        {-5, -5, 100, 100},   /* covers entire buffer */
        {10, 3, INT_MAX, 2},  /* huge w (overflow guard) */
        {3, 5, 2, INT_MAX}    /* huge h (overflow guard) */
    };

    for (size_t i = 0; i < sizeof(rect_cases) / sizeof(rect_cases[0]); i++) {
        memset(raw_simd, CANARY_BYTE, sizeof(raw_simd));
        memset(raw_scalar, CANARY_BYTE, sizeof(raw_scalar));
        for (size_t b = 0; b < bytes; b++) {
            buf_simd[b] = (uint8_t)((b * 17 + i) & 0xFF);
            buf_scalar[b] = buf_simd[b];
        }

        uint32_t c = (i % 2 == 0) ? red : semi;
        int rx = rect_cases[i][0], ry = rect_cases[i][1];
        int rw = rect_cases[i][2], rh = rect_cases[i][3];

        sh_clear_rect(buf_simd, w, h, rx, ry, rw, rh, c);
        sh_clear_rect_scalar(buf_scalar, w, h, rx, ry, rw, rh, c);

        char ctx[64];
        snprintf(ctx, sizeof(ctx), "clear_rect case %zu", i);
        assert_buffers_equal(buf_simd, buf_scalar, bytes, ctx);
        check_canaries(raw_simd, CANARY_LEN, bytes, ctx);
        check_canaries(raw_scalar, CANARY_LEN, bytes, ctx);
    }

    /* sh_fill_span clipping edge cases */
    static const int span_cases[][3] = {
        {-1, 0, 5},         /* y < 0 */
        {7, 0, 5},          /* y >= h */
        {0, -10, -1},       /* completely left */
        {0, 13, 20},        /* completely right */
        {0, 8, 3},          /* inverted */
        {0, -5, 20},        /* clips both sides */
        {3, 0, 0},          /* single left pixel */
        {3, 12, 12},        /* single right pixel */
        {6, -2, 6},         /* left clip */
        {6, 6, 30}          /* right clip */
    };

    for (size_t i = 0; i < sizeof(span_cases) / sizeof(span_cases[0]); i++) {
        memset(raw_simd, CANARY_BYTE, sizeof(raw_simd));
        memset(raw_scalar, CANARY_BYTE, sizeof(raw_scalar));
        for (size_t b = 0; b < bytes; b++) {
            buf_simd[b] = (uint8_t)((b * 31 + i) & 0xFF);
            buf_scalar[b] = buf_simd[b];
        }

        uint32_t c = (i % 2 == 0) ? red : semi;
        sh_fill_span(buf_simd, w, h, span_cases[i][0], span_cases[i][1], span_cases[i][2], c);
        sh_fill_span_scalar(buf_scalar, w, h, span_cases[i][0], span_cases[i][1], span_cases[i][2], c);

        char ctx[64];
        snprintf(ctx, sizeof(ctx), "fill_span case %zu", i);
        assert_buffers_equal(buf_simd, buf_scalar, bytes, ctx);
        check_canaries(raw_simd, CANARY_LEN, bytes, ctx);
        check_canaries(raw_scalar, CANARY_LEN, bytes, ctx);
    }
}

/* ============================================================================
 * 6. 1,000 Deterministic Randomized Multi-Layer Rendering Trials
 * ============================================================================ */

static uint32_t prng_next(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

static uint32_t random_color(uint32_t *rng)
{
    uint32_t v = prng_next(rng);
    uint8_t r = (uint8_t)(v & 0xFF);
    uint8_t g = (uint8_t)((v >> 8) & 0xFF);
    uint8_t b = (uint8_t)((v >> 16) & 0xFF);
    uint32_t mode = (v >> 24) & 7u;
    uint8_t a;
    if (mode == 0) {
        a = 255;
    } else if (mode == 1) {
        a = 0;
    } else if (mode == 2) {
        /* Uniform byte to exercise memset fast path */
        return SH_RGBA(r, r, r, r);
    } else {
        a = (uint8_t)(1 + (prng_next(rng) % 254));
    }
    return SH_RGBA(r, g, b, a);
}

TEST(randomized_multilayer_parity_1000)
{
    uint32_t rng = 0x5EED1234u;
    const size_t max_bytes = 67 * 19 * 4;
    const size_t raw_size = CANARY_LEN + 32 + max_bytes + CANARY_LEN;

    uint8_t *raw_simd = malloc(raw_size);
    uint8_t *raw_scalar = malloc(raw_size);
    ASSERT_TRUE(raw_simd != NULL && raw_scalar != NULL, "malloc failed");

    for (int trial = 0; trial < 1000; trial++) {
        int w = 1 + (int)(prng_next(&rng) % 67);
        int h = 1 + (int)(prng_next(&rng) % 19);
        size_t align_off = (size_t)(prng_next(&rng) % 32);
        size_t lead = CANARY_LEN + align_off;
        size_t bytes = (size_t)w * (size_t)h * 4;

        uint8_t *buf_simd = raw_simd + lead;
        uint8_t *buf_scalar = raw_scalar + lead;

        memset(raw_simd, CANARY_BYTE, raw_size);
        memset(raw_scalar, CANARY_BYTE, raw_size);

        /* Initial clear */
        uint32_t bg = random_color(&rng);
        sh_clear_buffer(buf_simd, w, h, bg);
        sh_clear_buffer_scalar(buf_scalar, w, h, bg);

        /* Multi-layer random operations */
        int layers = 8 + (int)(prng_next(&rng) % 9);
        for (int layer = 0; layer < layers; layer++) {
            uint32_t op = prng_next(&rng) % 3;
            uint32_t color = random_color(&rng);

            if (op == 0) {
                /* sh_fill_span (with possible out-of-bounds / clipping / inverted) */
                int y = (int)(prng_next(&rng) % (uint32_t)(h + 4)) - 2;
                int x0 = (int)(prng_next(&rng) % (uint32_t)(w + 8)) - 4;
                int x1 = (int)(prng_next(&rng) % (uint32_t)(w + 8)) - 4;
                sh_fill_span(buf_simd, w, h, y, x0, x1, color);
                sh_fill_span_scalar(buf_scalar, w, h, y, x0, x1, color);
            } else if (op == 1) {
                /* sh_fill_span_unchecked (valid row & coordinates) */
                int y = (int)(prng_next(&rng) % (uint32_t)h);
                int a = (int)(prng_next(&rng) % (uint32_t)w);
                int b = (int)(prng_next(&rng) % (uint32_t)w);
                int xs = (a < b) ? a : b;
                int xe = (a < b) ? b : a;
                size_t row_off = (size_t)y * (size_t)w * 4;
                sh_fill_span_unchecked(buf_simd + row_off, xs, xe, color);
                sh_fill_span_unchecked_scalar(buf_scalar + row_off, xs, xe, color);
            } else {
                /* sh_clear_rect (with possible clipping / negative dims) */
                int rx = (int)(prng_next(&rng) % (uint32_t)(w + 6)) - 3;
                int ry = (int)(prng_next(&rng) % (uint32_t)(h + 6)) - 3;
                int rw = (int)(prng_next(&rng) % (uint32_t)(w + 6)) - 2;
                int rh = (int)(prng_next(&rng) % (uint32_t)(h + 6)) - 2;
                sh_clear_rect(buf_simd, w, h, rx, ry, rw, rh, color);
                sh_clear_rect_scalar(buf_scalar, w, h, rx, ry, rw, rh, color);
            }
        }

        char ctx[96];
        snprintf(ctx, sizeof(ctx), "trial=%d %dx%d off=%zu", trial, w, h, align_off);
        assert_buffers_equal(buf_simd, buf_scalar, bytes, ctx);
        check_canaries(raw_simd, lead, bytes, ctx);
        check_canaries(raw_scalar, lead, bytes, ctx);
    }

    free(raw_simd);
    free(raw_scalar);
}

int main(void)
{
    printf("Running sh_render parity tests (backend: %s)...\n",
           sh_render_simd_backend());

    RUN_TEST(backend_reporting);
    RUN_TEST(alpha_bug_regression_a128_over_transparent);
    RUN_TEST(alpha_sweep_256_lengths_1_to_17);
    RUN_TEST(alpha_matrix_full_256x256);
    RUN_TEST(span_lengths_offsets_and_inverted);
    RUN_TEST(unaligned_buffers_offsets_0_to_31);
    RUN_TEST(boundary_clipping_and_clear_edge_cases);
    RUN_TEST(randomized_multilayer_parity_1000);

    printf("All %d/%d sh_render tests passed (backend: %s).\n",
           tests_passed, tests_run, sh_render_simd_backend());
    return 0;
}
