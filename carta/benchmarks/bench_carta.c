/*
 * bench_carta.c - Carta benchmarks
 */

#include "carta.h"
#include "sh_pal.h"
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t splitmix64_next(uint64_t *state)
{
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static double splitmix64_unit(uint64_t *state)
{
    return (double)(splitmix64_next(state) >> 11) * (1.0 / 9007199254740992.0);
}

static uint64_t fnv1a_bytes(const uint8_t *data, size_t len)
{
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ULL;
    }
    return h;
}

typedef struct {
    double lat;
    double lon;
    int zoom;
} LatLonInput;

typedef struct {
    int x0, y0, x1, y1;
    CTColor color;
} LineInput;

typedef struct {
    CTTilePoint pts[3];
    CTColor color;
} PolyInput;

static int bench_tile_math(int scale)
{
    printf("Tile coordinate math:\n");

    const size_t n_inputs = 65536;
    const size_t mask = n_inputs - 1;
    const int iterations = 2000000 * scale;

    LatLonInput *ll_inputs = malloc(n_inputs * sizeof(LatLonInput));
    CTTileCoord *tile_inputs = malloc(n_inputs * sizeof(CTTileCoord));
    if (!ll_inputs || !tile_inputs) {
        fprintf(stderr, "  Failed to allocate tile math inputs\n");
        free(ll_inputs);
        free(tile_inputs);
        return 1;
    }

    /* Pre-generate varied deterministic runtime inputs outside timed regions */
    uint64_t rng = 0x4341525441303031ULL;
    for (size_t i = 0; i < n_inputs; i++) {
        ll_inputs[i].lat = -85.0 + splitmix64_unit(&rng) * 170.0;
        ll_inputs[i].lon = -179.999 + splitmix64_unit(&rng) * 359.998;
        ll_inputs[i].zoom = 1 + (int)(splitmix64_next(&rng) % 18ULL);
    }

    /* Validate latlon_to_tile invariants outside timed loop */
    for (size_t i = 0; i < n_inputs; i++) {
        int x = -1, y = -1;
        ct_latlon_to_tile(ll_inputs[i].lat, ll_inputs[i].lon,
                          ll_inputs[i].zoom, &x, &y);
        int limit = 1 << ll_inputs[i].zoom;
        if (x < 0 || x >= limit || y < 0 || y >= limit) {
            fprintf(stderr,
                    "  latlon_to_tile invariant failed at %zu: z=%d x=%d y=%d\n",
                    i, ll_inputs[i].zoom, x, y);
            free(ll_inputs);
            free(tile_inputs);
            return 1;
        }
    }

    /* Warmup */
    uint64_t warmup_sink = 0;
    for (size_t i = 0; i < n_inputs; i++) {
        int x = 0, y = 0;
        ct_latlon_to_tile(ll_inputs[i].lat, ll_inputs[i].lon,
                          ll_inputs[i].zoom, &x, &y);
        warmup_sink = (warmup_sink * 1315423911ULL) ^
                      ((uint64_t)(uint32_t)x << 32) ^ (uint64_t)(uint32_t)y;
    }

    uint64_t start_ns = sh_monotonic_ns();
    uint64_t checksum = 0;
    for (int i = 0; i < iterations; i++) {
        const LatLonInput *in = &ll_inputs[(size_t)i & mask];
        int x = 0, y = 0;
        ct_latlon_to_tile(in->lat, in->lon, in->zoom, &x, &y);
        checksum = (checksum * 1315423911ULL) ^
                   ((uint64_t)(uint32_t)x << 32) ^ (uint64_t)(uint32_t)y;
    }
    uint64_t elapsed_ns = sh_monotonic_ns() - start_ns;
    double elapsed_ms = (double)elapsed_ns * 1e-6;
    double mops = (elapsed_ns > 0) ? ((double)iterations / ((double)elapsed_ns * 1e-3)) : 0.0;
    printf("  latlon_to_tile: %.2f M ops/sec (%.2f ms, iters=%d, checksum=0x%016" PRIx64 ")\n",
           mops, elapsed_ms, iterations, checksum);

    /* Pre-generate varied non-diagonal tile coordinates */
    rng = 0x4341525441303032ULL;
    for (size_t i = 0; i < n_inputs; i++) {
        int z = 1 + (int)(splitmix64_next(&rng) % 18ULL);
        uint64_t limit = 1ULL << z;
        int tx = (int)(splitmix64_next(&rng) % limit);
        int ty = (int)(splitmix64_next(&rng) % limit);
        if (tx == ty && limit > 1) {
            ty = (int)(((uint64_t)ty + 1ULL) % limit);
        }
        tile_inputs[i].z = z;
        tile_inputs[i].x = tx;
        tile_inputs[i].y = ty;
    }

    /* Validate tile_bounds invariants outside timed loop */
    for (size_t i = 0; i < n_inputs; i++) {
        CTBBox bbox = ct_tile_bounds(tile_inputs[i]);
        if (!(bbox.min_lat < bbox.max_lat && bbox.min_lon < bbox.max_lon)) {
            fprintf(stderr,
                    "  tile_bounds invariant failed at %zu: z=%d x=%d y=%d\n",
                    i, tile_inputs[i].z, tile_inputs[i].x, tile_inputs[i].y);
            free(ll_inputs);
            free(tile_inputs);
            return 1;
        }
    }

    /* Warmup */
    double warmup_bounds = 0.0;
    for (size_t i = 0; i < n_inputs; i++) {
        CTBBox bbox = ct_tile_bounds(tile_inputs[i]);
        warmup_bounds += bbox.min_lat + bbox.max_lat + bbox.min_lon + bbox.max_lon;
    }
    if (warmup_sink == 0 && warmup_bounds == 0.0) {
        printf("  (warmup zero)\n");
    }

    start_ns = sh_monotonic_ns();
    double bounds_sum = 0.0;
    for (int i = 0; i < iterations; i++) {
        CTBBox bbox = ct_tile_bounds(tile_inputs[(size_t)i & mask]);
        bounds_sum += bbox.min_lat + bbox.max_lat + bbox.min_lon + bbox.max_lon;
    }
    elapsed_ns = sh_monotonic_ns() - start_ns;
    elapsed_ms = (double)elapsed_ns * 1e-6;
    mops = (elapsed_ns > 0) ? ((double)iterations / ((double)elapsed_ns * 1e-3)) : 0.0;
    printf("  tile_bounds:    %.2f M ops/sec (%.2f ms, iters=%d, checksum=%.3f)\n",
           mops, elapsed_ms, iterations, bounds_sum);

    free(ll_inputs);
    free(tile_inputs);
    return 0;
}

static int bench_rendering(int scale)
{
    printf("\nRendering:\n");

    const int width = 256;
    const int height = 256;
    const size_t pixel_bytes = (size_t)width * (size_t)height * 4;
    CTRenderContext *ctx = ct_render_create(width, height);
    if (!ctx) {
        fprintf(stderr, "  Failed to create render context\n");
        return 1;
    }

    const size_t n_inputs = 4096;
    const size_t mask = n_inputs - 1;
    LineInput *line_inputs = malloc(n_inputs * sizeof(LineInput));
    PolyInput *poly_inputs = malloc(n_inputs * sizeof(PolyInput));
    if (!line_inputs || !poly_inputs) {
        fprintf(stderr, "  Failed to allocate rendering inputs\n");
        free(line_inputs);
        free(poly_inputs);
        ct_render_free(ctx);
        return 1;
    }

    uint64_t rng = 0x4341525441303033ULL;
    for (size_t i = 0; i < n_inputs; i++) {
        line_inputs[i].x0 = (int)(splitmix64_next(&rng) % (uint64_t)width);
        line_inputs[i].y0 = (int)(splitmix64_next(&rng) % (uint64_t)height);
        line_inputs[i].x1 = (int)(splitmix64_next(&rng) % (uint64_t)width);
        line_inputs[i].y1 = (int)(splitmix64_next(&rng) % (uint64_t)height);
        uint8_t r = (uint8_t)(64 + (splitmix64_next(&rng) % 192ULL));
        uint8_t g = (uint8_t)(64 + (splitmix64_next(&rng) % 192ULL));
        uint8_t b = (uint8_t)(64 + (splitmix64_next(&rng) % 192ULL));
        line_inputs[i].color = CT_RGB(r, g, b);
    }

    for (size_t i = 0; i < n_inputs; i++) {
        int cx = 40 + (int)(splitmix64_next(&rng) % (uint64_t)(width - 80));
        int cy = 40 + (int)(splitmix64_next(&rng) % (uint64_t)(height - 80));
        int r0 = 15 + (int)(splitmix64_next(&rng) % 35ULL);
        int r1 = 15 + (int)(splitmix64_next(&rng) % 35ULL);
        int r2 = 15 + (int)(splitmix64_next(&rng) % 35ULL);
        poly_inputs[i].pts[0] = (CTTilePoint){cx - r0, cy - r0 / 2};
        poly_inputs[i].pts[1] = (CTTilePoint){cx + r1, cy - r1 / 3};
        poly_inputs[i].pts[2] = (CTTilePoint){cx + (r2 - r0) / 3, cy + r2};
        uint8_t r = (uint8_t)(64 + (splitmix64_next(&rng) % 192ULL));
        uint8_t g = (uint8_t)(64 + (splitmix64_next(&rng) % 192ULL));
        uint8_t b = (uint8_t)(64 + (splitmix64_next(&rng) % 192ULL));
        poly_inputs[i].color = CT_RGB(r, g, b);
    }

    /* Warmup line drawing */
    ct_render_clear(ctx);
    for (int i = 0; i < 256; i++) {
        const LineInput *ln = &line_inputs[(size_t)i & mask];
        ct_render_line(ctx, ln->x0, ln->y0, ln->x1, ln->y1, ln->color, 2.0f);
    }

    /* Benchmark line drawing */
    ct_render_clear(ctx);
    int lines = 20000 * scale;
    uint64_t start_ns = sh_monotonic_ns();
    for (int i = 0; i < lines; i++) {
        const LineInput *ln = &line_inputs[(size_t)i & mask];
        ct_render_line(ctx, ln->x0, ln->y0, ln->x1, ln->y1, ln->color, 2.0f);
    }
    uint64_t elapsed_ns = sh_monotonic_ns() - start_ns;
    uint64_t line_checksum = fnv1a_bytes(ct_render_pixels(ctx), pixel_bytes);
    if (line_checksum == 0) {
        fprintf(stderr, "  Line rendering produced zero pixel checksum\n");
        free(line_inputs);
        free(poly_inputs);
        ct_render_free(ctx);
        return 1;
    }
    double elapsed_ms = (double)elapsed_ns * 1e-6;
    double lines_per_sec = (elapsed_ns > 0) ? ((double)lines * 1e9 / (double)elapsed_ns) : 0.0;
    printf("  Line drawing (w=2): %.0f lines/sec (%.2f ms, pixels=0x%016" PRIx64 ")\n",
           lines_per_sec, elapsed_ms, line_checksum);

    /* Warmup polygon filling */
    ct_render_clear(ctx);
    for (int i = 0; i < 256; i++) {
        const PolyInput *pl = &poly_inputs[(size_t)i & mask];
        ct_render_polygon(ctx, pl->pts, 3, pl->color);
    }

    /* Benchmark polygon filling */
    ct_render_clear(ctx);
    int polys = 20000 * scale;
    start_ns = sh_monotonic_ns();
    for (int i = 0; i < polys; i++) {
        const PolyInput *pl = &poly_inputs[(size_t)i & mask];
        ct_render_polygon(ctx, pl->pts, 3, pl->color);
    }
    elapsed_ns = sh_monotonic_ns() - start_ns;
    uint64_t poly_checksum = fnv1a_bytes(ct_render_pixels(ctx), pixel_bytes);
    if (poly_checksum == 0) {
        fprintf(stderr, "  Polygon rendering produced zero pixel checksum\n");
        free(line_inputs);
        free(poly_inputs);
        ct_render_free(ctx);
        return 1;
    }
    elapsed_ms = (double)elapsed_ns * 1e-6;
    double polys_per_sec = (elapsed_ns > 0) ? ((double)polys * 1e9 / (double)elapsed_ns) : 0.0;
    printf("  Polygon fill:       %.0f polys/sec (%.2f ms, pixels=0x%016" PRIx64 ")\n",
           polys_per_sec, elapsed_ms, poly_checksum);

    free(line_inputs);
    free(poly_inputs);
    ct_render_free(ctx);
    return 0;
}

static int bench_png_encoding(int scale)
{
    printf("\nPNG encoding:\n");

    int sizes[] = {64, 128, 256, 512};

    for (int s = 0; s < 4; s++) {
        int size = sizes[s];
        CTRenderContext *ctx = ct_render_create(size, size);
        if (!ctx) {
            fprintf(stderr, "  Failed to create render context for %dx%d\n", size, size);
            return 1;
        }
        ct_render_clear(ctx);

        /* Draw some content */
        for (int i = 0; i < 50; i++) {
            ct_render_line(ctx, i * size / 50, 0, size - i * size / 50, size,
                           CT_RGB(100, 150, 200), 1.0f);
        }

        size_t capacity = ct_png_max_size(size, size);
        uint8_t *buffer = malloc(capacity);
        if (!buffer) {
            fprintf(stderr, "  Failed to allocate PNG buffer\n");
            ct_render_free(ctx);
            return 1;
        }

        /* Warmup */
        for (int i = 0; i < 5; i++) {
            size_t sz = ct_encode_png(ct_render_pixels(ctx), size, size, NULL,
                                      buffer, capacity);
            if (sz == 0) {
                fprintf(stderr, "  PNG encode warmup failed for %dx%d\n", size, size);
                free(buffer);
                ct_render_free(ctx);
                return 1;
            }
        }

        int iterations = 100 * scale;
        uint64_t start_ns = sh_monotonic_ns();
        uint64_t checksum = 0;
        size_t min_size = capacity + 1;
        size_t last_size = 0;

        for (int i = 0; i < iterations; i++) {
            size_t png_size = ct_encode_png(ct_render_pixels(ctx),
                                            size, size, NULL,
                                            buffer, capacity);
            last_size = png_size;
            if (png_size < min_size) min_size = png_size;
            uint64_t sample = (png_size > 0)
                ? (((uint64_t)buffer[0] << 16) ^
                   ((uint64_t)buffer[png_size / 2] << 8) ^
                   (uint64_t)buffer[png_size - 1])
                : 0;
            checksum = (checksum * 1315423911ULL) ^ (uint64_t)png_size ^ sample;
        }

        uint64_t elapsed_ns = sh_monotonic_ns() - start_ns;
        if (min_size == 0) {
            fprintf(stderr, "  PNG encoding produced 0 bytes for %dx%d\n", size, size);
            free(buffer);
            ct_render_free(ctx);
            return 1;
        }

        double elapsed_ms = (double)elapsed_ns * 1e-6;
        double rate = (elapsed_ns > 0) ? ((double)iterations * 1e9 / (double)elapsed_ns) : 0.0;
        printf("  %dx%d: %.1f encodes/sec (%.2f ms/encode, %zu bytes, checksum=0x%016" PRIx64 ")\n",
               size, size, rate, elapsed_ms / iterations, last_size, checksum);

        free(buffer);
        ct_render_free(ctx);
    }

    return 0;
}

static int bench_mvt_encoding(int scale)
{
    printf("\nMVT encoding:\n");

    int feature_counts[] = {10, 100, 1000};

    for (int f = 0; f < 3; f++) {
        int num_features = feature_counts[f];

        CTTile tile;
        ct_tile_init(&tile, (CTTileCoord){14, 1000, 1000});

        for (int i = 0; i < num_features; i++) {
            CTTilePoint *points = malloc(5 * sizeof(CTTilePoint));
            if (!points) {
                ct_tile_free(&tile);
                return 1;
            }
            points[0] = (CTTilePoint){(i * 100) % 4096, (i * 50) % 4096};
            points[1] = (CTTilePoint){(i * 100 + 500) % 4096, (i * 50 + 200) % 4096};
            points[2] = (CTTilePoint){(i * 100 + 1000) % 4096, (i * 50) % 4096};
            points[3] = (CTTilePoint){(i * 100 + 500) % 4096, (i * 50 + 500) % 4096};
            points[4] = points[0];

            CTFeature feature = {
                .type = CT_GEOM_LINESTRING,
                .points = points,
                .num_points = 5,
                .layer = CT_LAYER_ROADS,
                .feature_type = i % 8
            };
            ct_tile_add_feature(&tile, &feature);
        }

        const size_t buf_cap = 1024 * 1024;
        uint8_t *buffer = malloc(buf_cap);
        if (!buffer) {
            ct_tile_free(&tile);
            return 1;
        }

        /* Warmup */
        for (int i = 0; i < 5; i++) {
            size_t sz = ct_encode_mvt(&tile, NULL, buffer, buf_cap);
            if (sz == 0) {
                fprintf(stderr, "  MVT encode warmup failed for %d features\n", num_features);
                free(buffer);
                ct_tile_free(&tile);
                return 1;
            }
        }

        int iterations = 100 * scale;
        uint64_t start_ns = sh_monotonic_ns();
        uint64_t checksum = 0;
        size_t min_size = buf_cap + 1;
        size_t last_size = 0;

        for (int i = 0; i < iterations; i++) {
            size_t mvt_size = ct_encode_mvt(&tile, NULL, buffer, buf_cap);
            last_size = mvt_size;
            if (mvt_size < min_size) min_size = mvt_size;
            uint64_t sample = (mvt_size > 0)
                ? (((uint64_t)buffer[0] << 16) ^
                   ((uint64_t)buffer[mvt_size / 2] << 8) ^
                   (uint64_t)buffer[mvt_size - 1])
                : 0;
            checksum = (checksum * 1315423911ULL) ^ (uint64_t)mvt_size ^ sample;
        }

        uint64_t elapsed_ns = sh_monotonic_ns() - start_ns;
        if (min_size == 0) {
            fprintf(stderr, "  MVT encoding produced 0 bytes for %d features\n", num_features);
            free(buffer);
            ct_tile_free(&tile);
            return 1;
        }

        double elapsed_ms = (double)elapsed_ns * 1e-6;
        double rate = (elapsed_ns > 0) ? ((double)iterations * 1e9 / (double)elapsed_ns) : 0.0;
        printf("  %d features: %.1f encodes/sec (%.2f ms, %zu bytes, checksum=0x%016" PRIx64 ")\n",
               num_features, rate, elapsed_ms / iterations, last_size, checksum);

        free(buffer);
        ct_tile_free(&tile);
    }

    return 0;
}

static int bench_pbf_loading(const char *filename, int scale)
{
    printf("\nPBF loading (%s):\n", filename);

    uint64_t start_ns = sh_monotonic_ns();
    CTPBFContext *ctx = ct_load_pbf(filename);
    uint64_t elapsed_ns = sh_monotonic_ns() - start_ns;

    if (!ctx) {
        fprintf(stderr, "  Failed to load PBF file\n");
        return 1;
    }

    size_t nodes, ways, features;
    CTBBox bbox;
    ct_pbf_stats(ctx, &nodes, &ways, &features, &bbox);

    printf("  Load time: %.3f sec\n", (double)elapsed_ns * 1e-9);
    printf("  Nodes: %zu, Ways: %zu, Features: %zu\n", nodes, ways, features);
    printf("  Bounds: [%.4f, %.4f] to [%.4f, %.4f]\n",
           bbox.min_lon, bbox.min_lat, bbox.max_lon, bbox.max_lat);

    printf("\n  Tile generation (z14):\n");

    double center_lat = (bbox.min_lat + bbox.max_lat) / 2.0;
    double center_lon = (bbox.min_lon + bbox.max_lon) / 2.0;
    int tx = 0, ty = 0;
    ct_latlon_to_tile(center_lat, center_lon, 14, &tx, &ty);

    CTTileCoord test_tile = {14, tx, ty};

    /* MVT generation */
    const size_t mvt_cap = 1024 * 1024;
    uint8_t *mvt_buf = malloc(mvt_cap);
    size_t png_capacity = ct_png_max_size(256, 256);
    uint8_t *png_buf = malloc(png_capacity);
    if (!mvt_buf || !png_buf) {
        free(mvt_buf);
        free(png_buf);
        ct_free_pbf_context(ctx);
        return 1;
    }

    int mvt_iters = 50 * scale;
    uint64_t mvt_checksum = 0;
    start_ns = sh_monotonic_ns();
    for (int i = 0; i < mvt_iters; i++) {
        size_t size = ct_generate_mvt(ctx, test_tile, NULL, NULL, mvt_buf, mvt_cap);
        mvt_checksum = (mvt_checksum * 1315423911ULL) ^ (uint64_t)size ^
                       (size > 0 ? (uint64_t)mvt_buf[size - 1] : 0ULL);
    }
    elapsed_ns = sh_monotonic_ns() - start_ns;
    printf("    MVT: %.2f ms/tile (checksum=0x%016" PRIx64 ")\n",
           ((double)elapsed_ns * 1e-6) / mvt_iters, mvt_checksum);

    /* PNG generation */
    int png_iters = 20 * scale;
    uint64_t png_checksum = 0;
    start_ns = sh_monotonic_ns();
    for (int i = 0; i < png_iters; i++) {
        size_t size = ct_generate_png(ctx, test_tile, NULL, NULL,
                                      png_buf, png_capacity);
        png_checksum = (png_checksum * 1315423911ULL) ^ (uint64_t)size ^
                       (size > 0 ? (uint64_t)png_buf[size - 1] : 0ULL);
    }
    elapsed_ns = sh_monotonic_ns() - start_ns;
    printf("    PNG: %.2f ms/tile (checksum=0x%016" PRIx64 ")\n",
           ((double)elapsed_ns * 1e-6) / png_iters, png_checksum);

    free(mvt_buf);
    free(png_buf);
    ct_free_pbf_context(ctx);
    return 0;
}

int main(int argc, char *argv[])
{
    int scale = 1;
    const char *pbf_file = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--scale") == 0 && i + 1 < argc) {
            scale = atoi(argv[++i]);
            if (scale < 1) scale = 1;
            if (scale > 100) scale = 100;
        } else if (argv[i][0] != '-') {
            pbf_file = argv[i];
        }
    }

    printf("\n=== Carta Benchmarks (scale=%dx) ===\n\n", scale);

    if (bench_tile_math(scale) != 0) return 1;
    if (bench_rendering(scale) != 0) return 1;
    if (bench_png_encoding(scale) != 0) return 1;
    if (bench_mvt_encoding(scale) != 0) return 1;

    if (pbf_file) {
        if (bench_pbf_loading(pbf_file, scale) != 0) return 1;
    } else {
        printf("\nTo benchmark PBF loading, run: ./bench_carta <file.osm.pbf>\n");
    }

    printf("\n");
    return 0;
}
