// SPDX-License-Identifier: GPL-3.0-only
// A standalone C host. Only the public header, the linked renderer and libpng are needed.
#include <providence/eop.h>
#include <png.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc < 4 || argc > 5) {
        fprintf(stderr, "Usage: eop_replay CONSOLE INPUT OUTPUT.png [SCALE]\n");
        return 2;
    }
    if (eop_api_version() < EOP_API_VERSION) {
        fputs("Eye of Providence header and library versions differ.\n", stderr);
        return 2;
    }
    unsigned scale = 1;
    if (argc == 5) {
        if (argv[4][0] < '1' || argv[4][0] > '8' || argv[4][1]) {
            fputs("Scale must be an integer in [1, 8].\n", stderr);
            return 2;
        }
        scale = (unsigned)(argv[4][0] - '0');
    }
    FILE *f = fopen(argv[2], "rb");
    if (!f) { perror(argv[2]); return 2; }
    long n = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (n <= 0 || n > 256L * 1024 * 1024 || fseek(f, 0, SEEK_SET) != 0) {
        fputs("Expected one frame between 1 byte and 256 MiB.\n", stderr);
        fclose(f);
        return 2;
    }
    unsigned char *frame = malloc((size_t)n);
    int complete = frame && fread(frame, 1, (size_t)n, f) == (size_t)n;
    fclose(f);
    if (!complete) { fputs("Could not read the complete frame.\n", stderr); free(frame); return 2; }

    EopContext *ctx = eop_open(argv[1], scale);
    unsigned w = 0, h = 0;
    int ok = ctx && eop_submit(ctx, frame, (size_t)n);
    free(frame); // the caller owns its input, even on success
    if (!ok || !eop_wait(ctx, 10000) || !eop_read_rgba8(ctx, NULL, 0, &w, &h)) {
        fprintf(stderr, "Renderer: %s\n", eop_last_error());
        eop_close(ctx);
        return 1;
    }
    if (!w || !h || w > SIZE_MAX / 4 / h) { eop_close(ctx); return 1; }
    size_t bytes = (size_t)w * h * 4;
    unsigned char *pixels = malloc(bytes);
    if (!pixels || !eop_read_rgba8(ctx, pixels, bytes, &w, &h)) {
        fprintf(stderr, "Readback: %s\n", pixels ? eop_last_error() : "out of memory");
        free(pixels);
        eop_close(ctx);
        return 1;
    }
    eop_close(ctx);
    if (*eop_last_error()) {
        fprintf(stderr, "Shutdown: %s\n", eop_last_error());
        free(pixels);
        return 1;
    }
    png_image image = {0};
    image.version = PNG_IMAGE_VERSION;
    image.width = w;
    image.height = h;
    image.format = PNG_FORMAT_RGBA;
    if (!png_image_write_to_file(&image, argv[3], 0, pixels, 0, NULL)) {
        fprintf(stderr, "PNG: %s\n", image.message);
        png_image_free(&image);
        free(pixels);
        return 1;
    }
    png_image_free(&image);
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < bytes; ++i) hash = (hash ^ pixels[i]) * UINT64_C(1099511628211);
    free(pixels);
    printf("%s  %ux%u  RGBA8 FNV-1a %016" PRIx64 "\n", argv[3], w, h, hash);
    return 0;
}
