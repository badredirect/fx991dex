#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../src/image.h"
#include "test.h"

void test_image_sparse(void)
{
	struct image im;
	image_init(&im);
	uint32_t lo, hi, a;
	CHECK(!image_bounds(&im, &lo, &hi));
	a = 0;
	CHECK_EQ(image_next_run(&im, &a, IMAGE_SPACE - 1), 0);

	uint8_t d[300];
	for (int i = 0; i < 300; i++)
		d[i] = (uint8_t)i;
	CHECK_EQ(image_put(&im, 0xFFF0, d, 300), 0); /* crosses a page */
	CHECK_EQ(image_put(&im, 0x30000, d, 2), 0);
	CHECK(image_put(&im, IMAGE_SPACE - 1, d, 2) != 0);
	CHECK_EQ(image_count(&im), 302);
	CHECK(image_bounds(&im, &lo, &hi));
	CHECK_EQ(lo, 0xFFF0);
	CHECK_EQ(hi, 0x30001);

	uint8_t v;
	CHECK(image_get(&im, 0x10000, &v));
	CHECK_EQ(v, 16);
	CHECK(!image_get(&im, 0xFFEF, &v));

	a = 0;
	CHECK_EQ(image_next_run(&im, &a, IMAGE_SPACE - 1), 300);
	CHECK_EQ(a, 0xFFF0);
	a = 0xFFF0 + 300;
	CHECK_EQ(image_next_run(&im, &a, IMAGE_SPACE - 1), 2);
	CHECK_EQ(a, 0x30000);
	a = 0;
	CHECK_EQ(image_next_run(&im, &a, 0xFFFF), 16); /* clipped at the limit */
	a = 0x30002;
	CHECK_EQ(image_next_run(&im, &a, IMAGE_SPACE - 1), 0);
	image_free(&im);
}

void test_image_hex_parse(void)
{
	struct image im;
	char err[128];
	uint8_t v;
	image_init(&im);
	const char *text = ":0400000001020304F2\r\n"
			   ":020000040001F9\n"
			   ":02FFFF00AABB9B\n" /* 0x1FFFF, runs into 0x20000 */
			   ":020000021000EC\n"  /* segment 0x1000 -> base 0x10000 */
			   ":01000000CC33\n"
			   ":0400000500000000F7\n"
			   ":00000001FF\n"
			   "garbage after EOF is ignored\n";
	CHECK_EQ(image_load_hex_text(&im, text, err, sizeof(err)), 0);
	CHECK_EQ(image_count(&im), 7);
	CHECK(image_get(&im, 3, &v) && v == 4);
	CHECK(image_get(&im, 0x1FFFF, &v) && v == 0xAA);
	CHECK(image_get(&im, 0x20000, &v) && v == 0xBB);
	CHECK(image_get(&im, 0x10000, &v) && v == 0xCC);
	image_free(&im);

	static const char *bad[] = {
		":0400000001020304F3\n", /* checksum */
		"0400000001020304F2\n",  /* no colon */
		":04000000010203F2\n",   /* length */
		":0400000001020G04F2\n", /* digit */
		":00000006FA\n",         /* record type */
	};
	for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		image_init(&im);
		err[0] = 0;
		CHECK(image_load_hex_text(&im, bad[i], err, sizeof(err)) != 0);
		CHECK(strstr(err, "line 1") != NULL);
		image_free(&im);
	}
}

static void tmpname(char *buf, size_t n, const char *suffix)
{
	snprintf(buf, n, "/tmp/uease_test_%d_%s", (int)getpid(), suffix);
}

void test_image_file_roundtrip(void)
{
	char path[128], err[128];
	uint8_t buf[0x2345];
	for (size_t i = 0; i < sizeof(buf); i++)
		buf[i] = (uint8_t)(i * 7 + (i >> 8));
	CHECK_EQ(image_format_for("x.HEX", FMT_AUTO), FMT_HEX);
	CHECK_EQ(image_format_for("x.bin", FMT_AUTO), FMT_BIN);
	CHECK_EQ(image_format_for("x.hex", FMT_BIN), FMT_BIN);

	/* Intel HEX across a 64 KiB boundary */
	tmpname(path, sizeof(path), "a.hex");
	CHECK_EQ(image_save(buf, 0xFF00, sizeof(buf), path, FMT_AUTO, err, sizeof(err)), 0);
	struct image im;
	image_init(&im);
	CHECK_EQ(image_load(&im, path, FMT_AUTO, 0, err, sizeof(err)), 0);
	CHECK_EQ(image_count(&im), sizeof(buf));
	uint32_t lo, hi;
	CHECK(image_bounds(&im, &lo, &hi));
	CHECK_EQ(lo, 0xFF00);
	CHECK_EQ(hi, 0xFF00 + sizeof(buf) - 1);
	int same = 1;
	for (size_t i = 0; i < sizeof(buf); i++) {
		uint8_t v;
		if (!image_get(&im, 0xFF00 + (uint32_t)i, &v) || v != buf[i])
			same = 0;
	}
	CHECK(same);
	image_free(&im);
	unlink(path);

	/* raw binary at a base address */
	tmpname(path, sizeof(path), "b.bin");
	CHECK_EQ(image_save(buf, 0, 100, path, FMT_AUTO, err, sizeof(err)), 0);
	image_init(&im);
	CHECK_EQ(image_load(&im, path, FMT_AUTO, 0x8000, err, sizeof(err)), 0);
	CHECK(image_bounds(&im, &lo, &hi));
	CHECK_EQ(lo, 0x8000);
	CHECK_EQ(hi, 0x8000 + 99);
	image_free(&im);
	unlink(path);

	image_init(&im);
	CHECK(image_load(&im, "/nonexistent/x.bin", FMT_AUTO, 0, err, sizeof(err)) != 0);
	CHECK(strstr(err, "cannot open") != NULL);
	image_free(&im);
}
