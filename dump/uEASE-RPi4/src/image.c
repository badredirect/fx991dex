#include "image.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void image_init(struct image *im)
{
	memset(im, 0, sizeof(*im));
}

void image_free(struct image *im)
{
	for (int i = 0; i < 256; i++) {
		free(im->data[i]);
		free(im->used[i]);
	}
	image_init(im);
}

int image_put(struct image *im, uint32_t addr, const uint8_t *src, size_t n)
{
	if (addr >= IMAGE_SPACE || n > IMAGE_SPACE - addr)
		return -1;
	for (size_t i = 0; i < n; i++, addr++) {
		unsigned pg = addr >> 16;
		if (!im->data[pg]) {
			im->data[pg] = malloc(0x10000);
			im->used[pg] = calloc(1, 0x10000);
			if (!im->data[pg] || !im->used[pg])
				return -1;
			memset(im->data[pg], 0xFF, 0x10000);
		}
		im->data[pg][addr & 0xFFFF] = src[i];
		im->used[pg][addr & 0xFFFF] = 1;
	}
	return 0;
}

bool image_get(const struct image *im, uint32_t addr, uint8_t *out)
{
	if (addr >= IMAGE_SPACE)
		return false;
	unsigned pg = addr >> 16;
	if (!im->used[pg] || !im->used[pg][addr & 0xFFFF])
		return false;
	*out = im->data[pg][addr & 0xFFFF];
	return true;
}

static bool present(const struct image *im, uint32_t a)
{
	return im->used[a >> 16] && im->used[a >> 16][a & 0xFFFF];
}

uint32_t image_next_run(const struct image *im, uint32_t *addr, uint32_t limit)
{
	uint32_t a = *addr;
	if (limit >= IMAGE_SPACE)
		limit = IMAGE_SPACE - 1;
	while (a <= limit && !present(im, a)) {
		if (!im->used[a >> 16])
			a = (a | 0xFFFF) + 1; /* skip empty page */
		else
			a++;
	}
	if (a > limit)
		return 0;
	uint32_t b = a;
	while (b <= limit && present(im, b))
		b++;
	*addr = a;
	return b - a;
}

bool image_bounds(const struct image *im, uint32_t *lo, uint32_t *hi)
{
	uint32_t a = 0;
	if (!image_next_run(im, &a, IMAGE_SPACE - 1))
		return false;
	*lo = a;
	for (int pg = 255; pg >= 0; pg--) {
		if (!im->used[pg])
			continue;
		for (int i = 0xFFFF; i >= 0; i--)
			if (im->used[pg][i]) {
				*hi = ((uint32_t)pg << 16) | (uint32_t)i;
				return true;
			}
	}
	return false;
}

size_t image_count(const struct image *im)
{
	size_t n = 0;
	for (int pg = 0; pg < 256; pg++)
		if (im->used[pg])
			for (int i = 0; i < 0x10000; i++)
				n += im->used[pg][i];
	return n;
}

enum image_format image_format_for(const char *path, enum image_format fmt)
{
	if (fmt != FMT_AUTO)
		return fmt;
	const char *dot = strrchr(path, '.');
	if (dot && (!strcasecmp(dot, ".hex") || !strcasecmp(dot, ".ihex") || !strcasecmp(dot, ".ihx")))
		return FMT_HEX;
	return FMT_BIN;
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	c = tolower(c);
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	return -1;
}

int image_load_hex_text(struct image *im, const char *text, char *err, size_t errlen)
{
	uint32_t upper = 0;
	unsigned line = 0;
	const char *p = text;
	bool eof = false;
	while (*p && !eof) {
		line++;
		const char *end = strchr(p, '\n');
		size_t len = end ? (size_t)(end - p) : strlen(p);
		while (len && (p[len - 1] == '\r' || isspace((unsigned char)p[len - 1])))
			len--;
		if (!len) {
			p = end ? end + 1 : p + strlen(p);
			continue;
		}
		if (p[0] != ':' || len < 11 || (len - 1) % 2) {
			snprintf(err, errlen, "line %u: not an Intel HEX record", line);
			return -1;
		}
		uint8_t rec[300];
		size_t n = (len - 1) / 2;
		if (n > sizeof(rec)) {
			snprintf(err, errlen, "line %u: record too long", line);
			return -1;
		}
		uint8_t sum = 0;
		for (size_t i = 0; i < n; i++) {
			int h = hexval(p[1 + 2 * i]), l = hexval(p[2 + 2 * i]);
			if (h < 0 || l < 0) {
				snprintf(err, errlen, "line %u: invalid hex digit", line);
				return -1;
			}
			rec[i] = (uint8_t)(h << 4 | l);
			sum = (uint8_t)(sum + rec[i]);
		}
		if (n != (size_t)rec[0] + 5) {
			snprintf(err, errlen, "line %u: length mismatch", line);
			return -1;
		}
		if (sum) {
			snprintf(err, errlen, "line %u: checksum error", line);
			return -1;
		}
		uint16_t off = (uint16_t)(rec[1] << 8 | rec[2]);
		switch (rec[3]) {
		case 0x00:
			if (image_put(im, upper + off, rec + 4, rec[0])) {
				snprintf(err, errlen, "line %u: address 0x%X out of range", line, upper + off);
				return -1;
			}
			break;
		case 0x01:
			eof = true;
			break;
		case 0x02:
			if (rec[0] != 2)
				goto bad;
			upper = (uint32_t)(rec[4] << 8 | rec[5]) << 4;
			break;
		case 0x04:
			if (rec[0] != 2)
				goto bad;
			upper = (uint32_t)(rec[4] << 8 | rec[5]) << 16;
			break;
		case 0x03:
		case 0x05:
			break; /* start address: not needed */
		default:
		bad:
			snprintf(err, errlen, "line %u: unsupported record type %02X", line, rec[3]);
			return -1;
		}
		p = end ? end + 1 : p + strlen(p);
	}
	return 0;
}

static char *read_file(const char *path, size_t *len, char *err, size_t errlen)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		snprintf(err, errlen, "cannot open %s: %s", path, strerror(errno));
		return NULL;
	}
	size_t cap = 1 << 16, n = 0;
	char *buf = malloc(cap + 1);
	while (buf) {
		size_t r = fread(buf + n, 1, cap - n, f);
		n += r;
		if (n < cap)
			break;
		cap *= 2;
		char *nb = realloc(buf, cap + 1);
		if (!nb) {
			free(buf);
			buf = NULL;
		}
		buf = nb;
	}
	fclose(f);
	if (!buf) {
		snprintf(err, errlen, "out of memory");
		return NULL;
	}
	buf[n] = 0;
	*len = n;
	return buf;
}

int image_load(struct image *im, const char *path, enum image_format fmt, uint32_t bin_base, char *err,
	       size_t errlen)
{
	size_t len;
	char *buf = read_file(path, &len, err, errlen);
	if (!buf)
		return -1;
	int rc;
	if (image_format_for(path, fmt) == FMT_HEX) {
		rc = image_load_hex_text(im, buf, err, errlen);
		if (rc == 0 && image_count(im) == 0) {
			snprintf(err, errlen, "%s contains no data", path);
			rc = -1;
		}
	} else {
		rc = image_put(im, bin_base, (const uint8_t *)buf, len);
		if (rc)
			snprintf(err, errlen, "%s does not fit at 0x%X", path, bin_base);
		else if (!len) {
			snprintf(err, errlen, "%s is empty", path);
			rc = -1;
		}
	}
	free(buf);
	return rc;
}

int image_save(const uint8_t *buf, uint32_t base, uint32_t len, const char *path, enum image_format fmt, char *err,
	       size_t errlen)
{
	FILE *f = fopen(path, image_format_for(path, fmt) == FMT_HEX ? "w" : "wb");
	if (!f) {
		snprintf(err, errlen, "cannot create %s: %s", path, strerror(errno));
		return -1;
	}
	if (image_format_for(path, fmt) == FMT_HEX) {
		uint32_t upper = 0;
		for (uint32_t i = 0; i < len;) {
			uint32_t a = base + i;
			if ((a & 0xFFFF0000u) != upper) {
				upper = a & 0xFFFF0000u;
				unsigned hi = upper >> 16;
				fprintf(f, ":02000004%04X%02X\n", hi, (unsigned)(uint8_t)(0 - (2 + 4 + (hi >> 8) + (hi & 0xFF))));
			}
			uint32_t n = len - i < 16 ? len - i : 16;
			uint32_t to_seg = 0x10000 - (a & 0xFFFF);
			if (n > to_seg)
				n = to_seg;
			uint8_t sum = (uint8_t)(n + ((a >> 8) & 0xFF) + (a & 0xFF));
			fprintf(f, ":%02X%04X00", (unsigned)n, (unsigned)(a & 0xFFFF));
			for (uint32_t j = 0; j < n; j++) {
				fprintf(f, "%02X", buf[i + j]);
				sum = (uint8_t)(sum + buf[i + j]);
			}
			fprintf(f, "%02X\n", (unsigned)(uint8_t)(0 - sum));
			i += n;
		}
		fprintf(f, ":00000001FF\n");
	} else {
		fwrite(buf, 1, len, f);
	}
	if (fclose(f) != 0) {
		snprintf(err, errlen, "cannot write %s: %s", path, strerror(errno));
		return -1;
	}
	return 0;
}
