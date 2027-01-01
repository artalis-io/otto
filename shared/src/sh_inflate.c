/*
 * sh_inflate.c - Zlib compression/decompression wrapper
 *
 * Uses miniz for zlib/deflate decompression of PBF blobs
 * and compression for PNG/MVT output.
 */

#include "sh_inflate.h"

/* Configure miniz: we only need inflate/deflate, not ZIP archives.
 * Core ABI macros (MINIZ_NO_STDIO, MINIZ_NO_TIME, MINIZ_NO_ZLIB_COMPATIBLE_NAMES)
 * come from $(MINIZ_DEFS) in mk/toolchain.mk and are enforced by sh_miniz.h. */
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_ARCHIVE_WRITING_APIS

#include "sh_miniz.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Decompression
 * ============================================================================ */

SHStatus sh_inflate(const uint8_t *src, size_t src_len,
                    uint8_t *dst, size_t dst_len,
                    size_t *actual_len)
{
    if (!src || !dst || !actual_len) {
        return SH_ERROR_INVALID_PARAM;
    }

    /* avail_in/avail_out are 32-bit. Narrowing silently would describe a
     * different buffer than the caller passed -- smaller, so not a memory
     * error, but a truncated result reported as success. Rejected instead. */
    if (src_len > (size_t)UINT32_MAX || dst_len > (size_t)UINT32_MAX) {
        return SH_ERROR_INVALID_PARAM;
    }

    mz_stream stream;
    memset(&stream, 0, sizeof(stream));

    stream.next_in = src;
    stream.avail_in = (mz_uint32)src_len;
    stream.next_out = dst;
    stream.avail_out = (mz_uint32)dst_len;

    int status = mz_inflateInit(&stream);
    if (status != MZ_OK) {
        return SH_ERROR_DECOMPRESS;
    }

    status = mz_inflate(&stream, MZ_FINISH);

    if (status != MZ_STREAM_END) {
        mz_inflateEnd(&stream);
        return SH_ERROR_DECOMPRESS;
    }

    *actual_len = stream.total_out;
    mz_inflateEnd(&stream);
    return SH_OK;
}

SHStatus sh_inflate_raw(const uint8_t *src, size_t src_len,
                        uint8_t *dst, size_t dst_len,
                        size_t *actual_len)
{
    if (!src || !dst || !actual_len) {
        return SH_ERROR_INVALID_PARAM;
    }

    /* tinfl_decompress_mem_to_mem returns the number of bytes written, or
     * TINFL_DECOMPRESS_MEM_TO_MEM_FAILED ((size_t)-1). Storing that in a
     * tinfl_status enum and testing it as a status worked only because a
     * count happens to be non-negative and the failure value happens to be
     * -1; the type said one thing and the value was another. */
    size_t written = tinfl_decompress_mem_to_mem(
        dst, dst_len,
        src, src_len,
        TINFL_FLAG_PARSE_ZLIB_HEADER
    );

    if (written == TINFL_DECOMPRESS_MEM_TO_MEM_FAILED) {
        return SH_ERROR_DECOMPRESS;
    }

    *actual_len = written;
    return SH_OK;
}

uint8_t *sh_inflate_alloc(const uint8_t *src, size_t src_len,
                          size_t expected_len, size_t *actual_len)
{
    if (!src || expected_len == 0) {
        return NULL;
    }

    uint8_t *dst = malloc(expected_len);
    if (!dst) {
        return NULL;
    }

    SHStatus status = sh_inflate(src, src_len, dst, expected_len, actual_len);
    if (status != SH_OK) {
        free(dst);
        return NULL;
    }

    return dst;
}

/* ============================================================================
 * Compression
 * ============================================================================ */

SHStatus sh_deflate(const uint8_t *src, size_t src_len,
                    uint8_t *dst, size_t dst_capacity,
                    size_t *actual_len, int level)
{
    if (!src || !dst || !actual_len) {
        return SH_ERROR_INVALID_PARAM;
    }

    mz_ulong dst_len = (mz_ulong)dst_capacity;

    int status = mz_compress2(dst, &dst_len, src, (mz_ulong)src_len, level);
    if (status != MZ_OK) {
        return SH_ERROR_COMPRESS;
    }

    *actual_len = (size_t)dst_len;
    return SH_OK;
}
