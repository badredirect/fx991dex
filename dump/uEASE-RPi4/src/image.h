/* Sparse memory images and their file formats (raw binary, Intel HEX). */
#ifndef UEASE_IMAGE_H
#define UEASE_IMAGE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define IMAGE_SPACE 0x1000000u /* 24-bit address space */

enum image_format { FMT_AUTO, FMT_BIN, FMT_HEX };

struct image {
	uint8_t *data[256]; /* 64 KiB pages, allocated on demand */
	uint8_t *used[256]; /* 1 where data is present */
};

void image_init(struct image *im);
void image_free(struct image *im);
int image_put(struct image *im, uint32_t addr, const uint8_t *src, size_t n);
bool image_get(const struct image *im, uint32_t addr, uint8_t *out);
/* Lowest and highest present address; false if the image is empty. */
bool image_bounds(const struct image *im, uint32_t *lo, uint32_t *hi);
/* Next run of present bytes at or after *addr, up to `limit` (inclusive).
 * Returns its length (0 if none) and moves *addr to its start. */
uint32_t image_next_run(const struct image *im, uint32_t *addr, uint32_t limit);
size_t image_count(const struct image *im);

enum image_format image_format_for(const char *path, enum image_format fmt);
int image_load(struct image *im, const char *path, enum image_format fmt, uint32_t bin_base, char *err,
	       size_t errlen);
int image_load_hex_text(struct image *im, const char *text, char *err, size_t errlen);
/* Save `len` bytes of `buf` located at `base`. */
int image_save(const uint8_t *buf, uint32_t base, uint32_t len, const char *path, enum image_format fmt, char *err,
	       size_t errlen);

#endif
