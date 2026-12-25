/*
 * uease -- read and program LAPIS (ML62Q/ML610) microcontrollers through
 * their one-wire-plus-reset on-chip debug interface from a Raspberry Pi.
 *
 *   uease [options] probe|info|read|write|verify|blank|erase|run [FILE]
 *
 * See `uease --help` and README.md.
 */
#include <errno.h>
#include <getopt.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include "../backend.h"
#include "../image.h"
#include "../session.h"
#include "../uease.h"

#ifndef UEASE_VERSION
#define UEASE_VERSION "1.0"
#endif

enum { EXIT_OK = 0, EXIT_FAIL = 1, EXIT_USAGE = 2 };

struct opts {
	struct backend be;
	uint16_t password[64];
	unsigned password_words;
	int id_format;
	bool no_reset;
	bool have_start, have_size;
	uint32_t start, size;
	enum mem_space space;
	enum image_format format;
	bool chip_erase, no_erase, no_verify, no_run, erase_chip;
	uint32_t erase_blocks[64];
	unsigned n_erase_blocks;
	unsigned count;
	int verbose;
	bool quiet;
};

static ssio_link *volatile g_link;
static volatile sig_atomic_t g_interrupted;

static void on_signal(int sig)
{
	g_interrupted = 1;
	/* Make every further link access fail, so the current operation stops
	 * at the next packet and the pins are released on the normal path. */
	if (g_link)
		g_link->err = 1;
}

static void usage(FILE *f)
{
	fprintf(f,
		"usage: uease [options] COMMAND [FILE]\n"
		"\n"
		"Commands:\n"
		"  probe           connect, print the target ID (repeat with --count)\n"
		"  info            connect and print what is known about the target\n"
		"  read FILE       read memory into FILE (.hex = Intel HEX, else binary)\n"
		"  write FILE      erase, program and verify code flash from FILE\n"
		"  verify FILE     compare code flash with FILE\n"
		"  blank           check that code flash is erased\n"
		"  erase           erase blocks (--block ADDR, repeatable) or the chip (--chip)\n"
		"  run             reset the target and let it run\n"
		"\n"
		"Connection:\n"
		"%s"
		"      --no-reset        connect without resetting the target\n"
		"      --id-format F     auto (default), old, new\n"
		"  -p, --password W,...  unlock with these 16-bit hex words\n"
		"\n"
		"Memory:\n"
		"  -s, --start ADDR      first address (read; base address of a .bin to write)\n"
		"  -n, --size N          byte count (read; default: the whole code flash)\n"
		"      --space S         code (default), dflash (data flash), data (RAM/SFR; read only)\n"
		"  -f, --format F        bin or hex (default: by file extension)\n"
		"      --chip-erase      write: erase the whole chip instead of touched blocks\n"
		"      --no-erase        write: do not erase (flash must be blank)\n"
		"      --no-verify       write: skip the read-back comparison\n"
		"      --no-run          leave the target halted afterwards\n"
		"      --block ADDR      erase: the block containing ADDR\n"
		"      --chip            erase: the whole chip\n"
		"      --count N         probe: repeat N times\n"
		"\n"
		"  -v, --verbose   -q, --quiet   -h, --help   -V, --version\n"
		"Numbers may be decimal, 0x hex, or end in k (KiB).\n",
		backend_usage);
}

static bool parse_password(const char *s, struct opts *o)
{
	o->password_words = 0;
	while (*s) {
		char *end;
		unsigned long v = strtoul(s, &end, 16);
		if (end == s || v > 0xFFFF || o->password_words >= 64)
			return false;
		o->password[o->password_words++] = (uint16_t)v;
		s = end;
		if (*s == ',' || *s == ':' || *s == ' ')
			s++;
		else if (*s)
			return false;
	}
	return o->password_words > 0;
}

enum {
	O_NO_RESET = 0x100, O_ID_FORMAT, O_SPACE, O_CHIP_ERASE, O_NO_ERASE,
	O_NO_VERIFY, O_NO_RUN, O_BLOCK, O_CHIP, O_COUNT,
};

static const struct option long_opts[] = {
	BACKEND_LONG_OPTIONS,
	{ "no-reset", no_argument, 0, O_NO_RESET },
	{ "id-format", required_argument, 0, O_ID_FORMAT },
	{ "password", required_argument, 0, 'p' },
	{ "start", required_argument, 0, 's' },
	{ "size", required_argument, 0, 'n' },
	{ "space", required_argument, 0, O_SPACE },
	{ "format", required_argument, 0, 'f' },
	{ "chip-erase", no_argument, 0, O_CHIP_ERASE },
	{ "no-erase", no_argument, 0, O_NO_ERASE },
	{ "no-verify", no_argument, 0, O_NO_VERIFY },
	{ "no-run", no_argument, 0, O_NO_RUN },
	{ "block", required_argument, 0, O_BLOCK },
	{ "chip", no_argument, 0, O_CHIP },
	{ "count", required_argument, 0, O_COUNT },
	{ "verbose", no_argument, 0, 'v' },
	{ "quiet", no_argument, 0, 'q' },
	{ "help", no_argument, 0, 'h' },
	{ "version", no_argument, 0, 'V' },
	{ 0, 0, 0, 0 },
};

static int bad_arg(const char *opt, const char *val)
{
	fprintf(stderr, "uease: invalid value for %s: '%s'\n", opt, val);
	return EXIT_USAGE;
}

/* Returns -1 to go on, otherwise an exit code. */
static int parse_args(int argc, char **argv, struct opts *o)
{
	memset(o, 0, sizeof(*o));
	backend_defaults(&o->be);
	o->count = 1;
	int c, r;
	uint32_t u;
	while ((c = getopt_long(argc, argv, BACKEND_SHORT_OPTIONS "p:s:n:f:vqhV", long_opts, NULL)) != -1) {
		switch (c) {
		case O_NO_RESET: o->no_reset = true; break;
		case O_ID_FORMAT:
			if (!strcmp(optarg, "auto")) o->id_format = 0;
			else if (!strcmp(optarg, "old")) o->id_format = 1;
			else if (!strcmp(optarg, "new")) o->id_format = 2;
			else return bad_arg("--id-format", optarg);
			break;
		case 'p': if (!parse_password(optarg, o)) return bad_arg("--password", optarg); break;
		case 's':
			if (!parse_u32(optarg, &o->start) || o->start >= IMAGE_SPACE) return bad_arg("--start", optarg);
			o->have_start = true;
			break;
		case 'n':
			if (!parse_u32(optarg, &o->size) || !o->size || o->size > IMAGE_SPACE) return bad_arg("--size", optarg);
			o->have_size = true;
			break;
		case O_SPACE:
			if (!strcmp(optarg, "code")) o->space = SPACE_CODE;
			else if (!strcmp(optarg, "dflash")) o->space = SPACE_DATA_FLASH;
			else if (!strcmp(optarg, "data")) o->space = SPACE_DATA;
			else return bad_arg("--space", optarg);
			break;
		case 'f':
			if (!strcmp(optarg, "bin")) o->format = FMT_BIN;
			else if (!strcmp(optarg, "hex") || !strcmp(optarg, "ihex")) o->format = FMT_HEX;
			else return bad_arg("--format", optarg);
			break;
		case O_CHIP_ERASE: o->chip_erase = true; break;
		case O_NO_ERASE: o->no_erase = true; break;
		case O_NO_VERIFY: o->no_verify = true; break;
		case O_NO_RUN: o->no_run = true; break;
		case O_BLOCK:
			if (!parse_u32(optarg, &u) || u >= IMAGE_SPACE) return bad_arg("--block", optarg);
			if (o->n_erase_blocks >= 64) return bad_arg("--block", "too many");
			o->erase_blocks[o->n_erase_blocks++] = u;
			break;
		case O_CHIP: o->erase_chip = true; break;
		case O_COUNT:
			if (!parse_u32(optarg, &u) || !u) return bad_arg("--count", optarg);
			o->count = u;
			break;
		case 'v': o->verbose++; break;
		case 'q': o->quiet = true; break;
		case 'h': usage(stdout); return EXIT_OK;
		case 'V': printf("uease %s (uEASE firmware 3.21 protocol)\n", UEASE_VERSION); return EXIT_OK;
		default:
			r = backend_option(&o->be, c, optarg);
			if (r < 0)
				return EXIT_USAGE;
			if (!r) {
				usage(stderr);
				return EXIT_USAGE;
			}
			break;
		}
	}
	if (o->chip_erase && o->no_erase) {
		fprintf(stderr, "uease: --chip-erase and --no-erase exclude each other\n");
		return EXIT_USAGE;
	}
	return -1;
}

/* ------------------------------------------------------------------ */

struct ctx {
	struct opts *o;
	ssio_link *link;
	uease u;
	struct session s;
};

static void close_link(struct ctx *c)
{
	g_link = NULL;
	backend_close(&c->o->be);
	c->link = NULL;
}

static int fail(struct ctx *c, const char *what, unsigned rc)
{
	if (g_interrupted)
		fprintf(stderr, "\nuease: interrupted\n");
	else
		fprintf(stderr, "\nuease: %s failed: %s (0x%04X)\n", what, uease_ret_name(rc), rc);
	return EXIT_FAIL;
}

static void print_id(struct ctx *c)
{
	struct session *s = &c->s;
	printf("target ID:");
	for (int i = 0; i < (s->new_id_format ? 8 : 4); i++)
		printf(" %04X", s->id.w[i]);
	printf("  (%s format)\n", s->new_id_format ? "new" : "old");
}

static unsigned connect_target(struct ctx *c)
{
	struct connect_opts co = {
		.hw_reset = !c->o->no_reset,
		.id_format = c->o->id_format,
		.password = c->o->password,
		.password_words = c->o->password_words,
	};
	unsigned rc = session_connect(&c->s, &co);
	if (rc)
		return rc;
	if (c->o->verbose)
		print_id(c);
	if (c->s.locked)
		fprintf(stderr, "uease: target is locked%s\n",
			c->o->password_words ? " (wrong password?)" : "; use --password or erase the chip");
	return RET_SUCC;
}

/* ------------------------------------------------------------------ */

static int cmd_probe(struct ctx *c)
{
	unsigned ok = 0;
	for (unsigned i = 0; i < c->o->count && !g_interrupted; i++) {
		unsigned rc = connect_target(c);
		if (!rc)
			rc = session_disconnect(&c->s, !c->o->no_run);
		if (rc) {
			fprintf(stderr, "uease: probe %u: %s (0x%04X)\n", i + 1, uease_ret_name(rc), rc);
			c->link->err = 0;
			continue;
		}
		if (!ok)
			print_id(c);
		ok++;
	}
	if (c->o->count > 1)
		printf("%u/%u probes succeeded\n", ok, c->o->count);
	return ok == c->o->count ? EXIT_OK : EXIT_FAIL;
}

static int cmd_info(struct ctx *c)
{
	unsigned rc = connect_target(c);
	if (rc)
		return fail(c, "connect", rc);
	const target_info *ti = session_info(&c->s);
	const struct target_id *id = &c->s.id;
	print_id(c);
	printf("revision:       %u\n", id->revision);
	printf("core revision:  %u\n", ti->core_rev);
	printf("code flash:     %u bytes, %u blocks of %u bytes\n", session_flash_size(&c->s), ti->block_num_far,
	       ti->block_size);
	if (ti->block_num_near != ti->block_num_far)
		printf("near area:      %u blocks\n", ti->block_num_near);
	printf("ROM window:     0x%04X-0x%04X\n", ti->rom_window_start, ti->rom_window_end);
	printf("test area:      0x%05X, %u bytes\n", ti->test_area_addr, ti->test_area_size);
	if (ti->mask_option_size)
		printf("mask option:    0x%05X, %u bytes\n", ti->mask_option_addr, ti->mask_option_size);
	printf("password addr:  0x%05X\n", ti->flash_pwd_addr);
	printf("breakpoints:    %u\n", ti->breakpoint_num);
	printf("memory model:   %s\n", ti->memory_model ? "large" : "small");
	printf("VPP:            %s\n", id->internal_vpp ? "internal" : "external");
	printf("ROM read:       %s\n", ti->rom_read_enabled ? "enabled" : "disabled");
	printf("locked:         %s\n", c->s.locked ? "yes" : "no");
	rc = session_disconnect(&c->s, !c->o->no_run);
	return rc ? fail(c, "disconnect", rc) : EXIT_OK;
}

static int cmd_read(struct ctx *c, const char *path)
{
	struct opts *o = c->o;
	unsigned rc = connect_target(c);
	if (rc)
		return fail(c, "connect", rc);
	uint32_t start = o->have_start ? o->start : 0;
	uint32_t size = o->size;
	if (!o->have_size) {
		if (o->space != SPACE_CODE) {
			fprintf(stderr, "uease: --size is required for --space dflash/data\n");
			session_disconnect(&c->s, !o->no_run);
			return EXIT_USAGE;
		}
		uint32_t fs = session_flash_size(&c->s);
		size = start < fs ? fs - start : 0;
	}
	if (!size || size > IMAGE_SPACE - start) {
		fprintf(stderr, "uease: nothing to read at 0x%X\n", start);
		session_disconnect(&c->s, !o->no_run);
		return EXIT_USAGE;
	}
	uint8_t *buf = malloc(size);
	if (!buf)
		return EXIT_FAIL;
	rc = session_read(&c->s, o->space, start, buf, size);
	if (rc) {
		free(buf);
		return fail(c, "read", rc);
	}
	rc = session_disconnect(&c->s, !o->no_run);
	char err[256];
	int ret = EXIT_OK;
	if (image_save(buf, start, size, path, o->format, err, sizeof(err))) {
		fprintf(stderr, "uease: %s\n", err);
		ret = EXIT_FAIL;
	} else if (!o->quiet) {
		printf("read %u bytes from 0x%05X into %s\n", size, start, path);
	}
	free(buf);
	if (rc)
		return fail(c, "disconnect", rc);
	return ret;
}

static int load_image(struct ctx *c, const char *path, struct image *im, uint32_t *lo, uint32_t *hi)
{
	char err[256];
	image_init(im);
	if (image_load(im, path, c->o->format, c->o->have_start ? c->o->start : 0, err, sizeof(err))) {
		fprintf(stderr, "uease: %s\n", err);
		return EXIT_FAIL;
	}
	image_bounds(im, lo, hi);
	return -1;
}

static bool check_fits(struct ctx *c, uint32_t hi)
{
	uint32_t fs = session_flash_size(&c->s);
	if (hi >= fs) {
		fprintf(stderr, "uease: image ends at 0x%X, beyond the code flash (0x%X bytes)\n", hi, fs);
		return false;
	}
	return true;
}

/* Compare flash with the image. Returns 0, or a uEASE return code, or -1
 * on a mismatch (printed). */
static int compare(struct ctx *c, const struct image *im, size_t *mismatches)
{
	static uint8_t buf[0x10000];
	uint32_t total = (uint32_t)image_count(im), done = 0, a = 0, n;
	*mismatches = 0;
	bool prog = c->s.progress;
	c->s.progress = false; /* our own progress over all runs */
	while ((n = image_next_run(im, &a, IMAGE_SPACE - 1)) != 0) {
		while (n) {
			uint32_t k = n < sizeof(buf) ? n : (uint32_t)sizeof(buf);
			unsigned rc = session_read(&c->s, SPACE_CODE, a, buf, k);
			if (rc) {
				c->s.progress = prog;
				return (int)rc;
			}
			for (uint32_t i = 0; i < k; i++) {
				uint8_t want;
				image_get(im, a + i, &want);
				if (buf[i] != want && (*mismatches)++ < 10)
					fprintf(stderr, "\nmismatch at 0x%05X: flash %02X, file %02X", a + i, buf[i], want);
			}
			a += k;
			n -= k;
			done += k;
			if (prog) {
				fprintf(stderr, "\rverify %3u%% (%u/%u bytes)", (unsigned)((uint64_t)done * 100 / total),
					done, total);
				fflush(stderr);
			}
		}
	}
	if (prog)
		fputc('\n', stderr);
	if (*mismatches > 10)
		fprintf(stderr, "... %zu mismatches in total\n", *mismatches);
	else if (*mismatches)
		fputc('\n', stderr);
	c->s.progress = prog;
	return *mismatches ? -1 : 0;
}

/* Program the image into erased flash. Erased flash reads 0xFF, so runs of
 * 16 or more 0xFF bytes are skipped (shorter ones are cheaper to write). */
static unsigned program(struct ctx *c, const struct image *im, size_t total)
{
	static uint8_t buf[0x10000];
	uint32_t a = 0, n, done = 0, written = 0;
	bool prog = c->s.progress;
	unsigned rc = RET_SUCC;
	c->s.progress = false; /* one progress bar over all runs */
	while (!rc && (n = image_next_run(im, &a, IMAGE_SPACE - 1)) != 0) {
		uint32_t end = a + n;
		while (a < end) {
			uint8_t v;
			uint32_t s = a;
			while (s < end && image_get(im, s, &v) && v == 0xFF)
				s++;
			done += s - a;
			a = s;
			if (a >= end)
				break;
			uint32_t b = a, last = a; /* last: one past the last non-0xFF byte */
			while (b < end && b - a < sizeof(buf)) {
				image_get(im, b, &v);
				if (v != 0xFF)
					last = b + 1;
				else if (b + 1 - last >= 16)
					break;
				b++;
			}
			uint32_t k = last - a;
			for (uint32_t i = 0; i < k; i++)
				image_get(im, a + i, &buf[i]);
			rc = g_interrupted ? RET_ERROR : session_write(&c->s, SPACE_CODE, a, buf, k);
			if (rc)
				break;
			written += k;
			done += k;
			a = last;
			if (prog) {
				fprintf(stderr, "\rprogram %3u%% (%u/%zu bytes)", (unsigned)((uint64_t)done * 100 / total),
					done, total);
				fflush(stderr);
			}
		}
	}
	c->s.progress = prog;
	if (rc)
		return rc;
	if (prog)
		fprintf(stderr, "\rprogram 100%% (%zu/%zu bytes)\n", total, total);
	if (c->o->verbose)
		fprintf(stderr, "programmed %u bytes, skipped %zu erased (0xFF) bytes\n", written, total - written);
	return RET_SUCC;
}

static int cmd_write(struct ctx *c, const char *path)
{
	struct opts *o = c->o;
	struct image im;
	uint32_t lo, hi;
	int r = load_image(c, path, &im, &lo, &hi);
	if (r >= 0)
		return r;
	if (o->space != SPACE_CODE) {
		fprintf(stderr, "uease: write supports code flash only\n");
		image_free(&im);
		return EXIT_USAGE;
	}
	unsigned rc = connect_target(c);
	if (rc) {
		image_free(&im);
		return fail(c, "connect", rc);
	}
	if (!check_fits(c, hi)) {
		session_disconnect(&c->s, false);
		image_free(&im);
		return EXIT_FAIL;
	}
	size_t total = image_count(&im);
	if (!o->quiet)
		printf("%s: %zu bytes in 0x%05X-0x%05X\n", path, total, lo, hi);

	/* Erase */
	const target_info *ti = session_info(&c->s);
	if (o->chip_erase || (c->s.locked && !o->no_erase)) {
		if (c->s.locked && !o->chip_erase && !o->quiet)
			printf("target is locked: erasing the whole chip\n");
		if (!o->quiet)
			printf("erasing chip\n");
		rc = session_chip_erase(&c->s);
		if (rc)
			goto out_fail_erase;
	} else if (!o->no_erase) {
		unsigned nb = 0;
		for (unsigned i = 0; i < UEASE_MAX_BLOCKS && ti->blocks[i].end && !g_interrupted; i++) {
			uint32_t a = ti->blocks[i].start;
			if (!image_next_run(&im, &a, ti->blocks[i].end))
				continue;
			if (o->verbose)
				fprintf(stderr, "erasing block 0x%05X-0x%05X\n", ti->blocks[i].start, ti->blocks[i].end);
			rc = session_erase_block(&c->s, ti->blocks[i].start);
			if (rc)
				goto out_fail_erase;
			nb++;
		}
		if (!o->quiet)
			printf("erased %u block%s\n", nb, nb == 1 ? "" : "s");
	}

	/* Program */
	rc = program(c, &im, total);
	if (rc) {
		image_free(&im);
		return fail(c, "program", rc);
	}

	/* Verify */
	if (!o->no_verify) {
		size_t mism;
		r = compare(c, &im, &mism);
		if (r > 0) {
			image_free(&im);
			return fail(c, "verify read", (unsigned)r);
		}
		if (r < 0) {
			fprintf(stderr, "uease: verify FAILED\n");
			session_disconnect(&c->s, false);
			image_free(&im);
			return EXIT_FAIL;
		}
		if (!o->quiet)
			printf("verified %zu bytes\n", total);
	}
	image_free(&im);
	rc = session_disconnect(&c->s, !o->no_run);
	if (rc)
		return fail(c, "disconnect", rc);
	if (!o->quiet)
		printf("done%s\n", o->no_run ? " (target halted)" : ", target running");
	return EXIT_OK;

out_fail_erase:
	image_free(&im);
	return fail(c, "erase", rc);
}

static int cmd_verify(struct ctx *c, const char *path)
{
	struct image im;
	uint32_t lo, hi;
	int r = load_image(c, path, &im, &lo, &hi);
	if (r >= 0)
		return r;
	unsigned rc = connect_target(c);
	if (rc) {
		image_free(&im);
		return fail(c, "connect", rc);
	}
	if (!check_fits(c, hi)) {
		image_free(&im);
		session_disconnect(&c->s, !c->o->no_run);
		return EXIT_FAIL;
	}
	size_t mism;
	r = compare(c, &im, &mism);
	size_t total = image_count(&im);
	image_free(&im);
	if (r > 0)
		return fail(c, "read", (unsigned)r);
	rc = session_disconnect(&c->s, !c->o->no_run);
	if (r < 0) {
		printf("verify FAILED: %zu of %zu bytes differ\n", mism, total);
		return EXIT_FAIL;
	}
	if (!c->o->quiet)
		printf("verify OK: %zu bytes match\n", total);
	return rc ? fail(c, "disconnect", rc) : EXIT_OK;
}

static int cmd_blank(struct ctx *c)
{
	unsigned rc = connect_target(c);
	if (rc)
		return fail(c, "connect", rc);
	uint32_t size = session_flash_size(&c->s);
	uint8_t *buf = malloc(size ? size : 1);
	if (!buf)
		return EXIT_FAIL;
	rc = session_read(&c->s, SPACE_CODE, 0, buf, size);
	if (rc) {
		free(buf);
		return fail(c, "read", rc);
	}
	uint32_t used = 0, first = 0;
	for (uint32_t i = 0; i < size; i++)
		if (buf[i] != 0xFF && !used++)
			first = i;
	free(buf);
	rc = session_disconnect(&c->s, !c->o->no_run);
	if (used) {
		printf("not blank: %u bytes programmed, first at 0x%05X\n", used, first);
		return EXIT_FAIL;
	}
	if (!c->o->quiet)
		printf("blank (%u bytes)\n", size);
	return rc ? fail(c, "disconnect", rc) : EXIT_OK;
}

static int cmd_erase(struct ctx *c)
{
	struct opts *o = c->o;
	if (!o->erase_chip && !o->n_erase_blocks) {
		fprintf(stderr, "uease: erase needs --chip or --block ADDR\n");
		return EXIT_USAGE;
	}
	unsigned rc = connect_target(c);
	if (rc)
		return fail(c, "connect", rc);
	if (o->erase_chip) {
		rc = session_chip_erase(&c->s);
		if (rc)
			return fail(c, "chip erase", rc);
		if (!o->quiet)
			printf("chip erased\n");
	} else {
		for (unsigned i = 0; i < o->n_erase_blocks; i++) {
			rc = session_erase_block(&c->s, o->erase_blocks[i]);
			if (rc)
				return fail(c, "block erase", rc);
			if (!o->quiet)
				printf("erased the block at 0x%05X\n", o->erase_blocks[i]);
		}
	}
	rc = session_disconnect(&c->s, !o->no_run);
	return rc ? fail(c, "disconnect", rc) : EXIT_OK;
}

static int cmd_run(struct ctx *c)
{
	unsigned rc = connect_target(c);
	if (rc)
		return fail(c, "connect", rc);
	rc = session_disconnect(&c->s, true);
	if (rc)
		return fail(c, "run", rc);
	if (!c->o->quiet)
		printf("target running\n");
	return EXIT_OK;
}

int main(int argc, char **argv)
{
	struct opts o;
	int r = parse_args(argc, argv, &o);
	if (r >= 0)
		return r;
	if (optind >= argc) {
		usage(stderr);
		return EXIT_USAGE;
	}
	const char *cmd = argv[optind];
	const char *file = optind + 1 < argc ? argv[optind + 1] : NULL;
	bool needs_file = !strcmp(cmd, "read") || !strcmp(cmd, "write") || !strcmp(cmd, "verify");
	bool known = needs_file || !strcmp(cmd, "probe") || !strcmp(cmd, "info") || !strcmp(cmd, "blank") ||
		     !strcmp(cmd, "erase") || !strcmp(cmd, "run");
	if (!known) {
		fprintf(stderr, "uease: unknown command '%s'\n", cmd);
		usage(stderr);
		return EXIT_USAGE;
	}
	if (needs_file != (file != NULL) || optind + 2 < argc) {
		fprintf(stderr, needs_file ? "uease: %s needs exactly one FILE\n" : "uease: %s takes no FILE\n", cmd);
		return EXIT_USAGE;
	}

	static struct ctx c;
	c.o = &o;
	c.link = backend_open(&o.be);
	if (!c.link) {
		close_link(&c);
		return EXIT_FAIL;
	}
	g_link = c.link;
	struct sigaction sa;
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = on_signal;
	sa.sa_flags = SA_RESETHAND; /* a second Ctrl-C kills */
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);

	struct uease_options uo;
	uease_default_options(&uo);
	uease_init(&c.u, c.link, &uo);
	c.u.verbose = o.verbose > 1;
	c.s.u = &c.u;
	c.s.log = stderr;
	c.s.progress = !o.quiet && isatty(fileno(stderr));

	if (!strcmp(cmd, "probe")) r = cmd_probe(&c);
	else if (!strcmp(cmd, "info")) r = cmd_info(&c);
	else if (!strcmp(cmd, "read")) r = cmd_read(&c, file);
	else if (!strcmp(cmd, "write")) r = cmd_write(&c, file);
	else if (!strcmp(cmd, "verify")) r = cmd_verify(&c, file);
	else if (!strcmp(cmd, "blank")) r = cmd_blank(&c);
	else if (!strcmp(cmd, "erase")) r = cmd_erase(&c);
	else r = cmd_run(&c);

	if (r != EXIT_OK && c.s.connected && !g_interrupted) {
		c.link->err = 0;
		session_disconnect(&c.s, false); /* leave the debug unit cleanly */
	}
	close_link(&c);
	if (g_interrupted && r == EXIT_OK)
		r = EXIT_FAIL;
	return r;
}
