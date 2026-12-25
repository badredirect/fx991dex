/*
 * Runs the bit-bang engine against a recording pin backend and prints a
 * canonical wire trace, for comparison with the original PIO program
 * (see pio_equiv.py).
 *
 * usage: bb_trace w:RR:VVVV r:RR ...      (hex register / value)
 *
 * Output line 1: trace tokens
 *   W<v>   rising clock edge while we drive TEST with value v
 *   Z      rising clock edge while TEST is released
 *   I<v>@<clk>  TEST sampled (value, clock level at that moment)
 *   D<d>@<clk>  TEST direction changed (1 = output)
 * Output line 2: values returned by the reads.
 *
 * The simulated target drives read data from the falling edge after the
 * R/W bit, MSB first; its value for register r is 0x1357 ^ (r * 0x0101).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/bitbang.h"

struct rec {
	int clk, dir, val;
	int tgt_drive, tgt_val;
	int phase, nbits;
	unsigned shift;
	unsigned rdval;
};

static void tok(const char *s) { fputs(s, stdout); fputc(' ', stdout); }

static void r_clk(void *c, int level)
{
	struct rec *r = c;
	char b[16];
	if (level == r->clk)
		return;
	r->clk = level;
	if (!level) {
		if (r->phase == 2) {
			r->tgt_drive = 1;
			r->tgt_val = (r->rdval >> (15 - r->nbits)) & 1;
		}
		return;
	}
	if (r->dir) snprintf(b, sizeof b, "W%d", r->val); else snprintf(b, sizeof b, "Z");
	tok(b);
	switch (r->phase) {
	case 0:
		r->shift = (r->shift << 1) | (unsigned)r->val;
		if (++r->nbits == 8) {
			unsigned reg = r->shift >> 1;
			r->phase = (r->shift & 1) ? 2 : 1;
			r->rdval = (0x1357u ^ (reg * 0x0101u)) & 0xFFFFu;
			r->nbits = 0;
			r->shift = 0;
		}
		break;
	case 1:
		if (++r->nbits == 16) { r->phase = 0; r->nbits = 0; }
		break;
	case 2:
		if (++r->nbits == 16) { r->phase = 0; r->nbits = 0; r->tgt_drive = 0; }
		break;
	}
}

static void r_dout(void *c, int level) { ((struct rec *)c)->val = level; }

static void r_ddir(void *c, int out)
{
	struct rec *r = c;
	char b[16];
	r->dir = out;
	snprintf(b, sizeof b, "D%d@%d", out, r->clk);
	tok(b);
}

static int r_din(void *c)
{
	struct rec *r = c;
	char b[16];
	int v = r->tgt_drive ? r->tgt_val : (r->dir ? r->val : 0);
	snprintf(b, sizeof b, "I%d@%d", v, r->clk);
	tok(b);
	return v;
}

static void r_delay(void *c, unsigned ns) { (void)c; (void)ns; }

static const struct bb_pins rec_pins = {
	.clk = r_clk, .dout = r_dout, .ddir = r_ddir, .din = r_din, .delay_ns = r_delay,
};

int main(int argc, char **argv)
{
	struct rec r = { .clk = 1, .dir = 1, .val = 0 };
	struct bb_timing t = { 0, 0 };
	unsigned results[256];
	int nres = 0;
	for (int i = 1; i < argc; i++) {
		unsigned reg, val;
		if (sscanf(argv[i], "w:%x:%x", &reg, &val) == 2) {
			bb_reg_write(&rec_pins, &r, &t, (uint8_t)reg, (uint16_t)val);
		} else if (sscanf(argv[i], "r:%x", &reg) == 1) {
			if (nres < 256)
				results[nres++] = bb_reg_read(&rec_pins, &r, &t, (uint8_t)reg);
		} else {
			fprintf(stderr, "bad transaction '%s'\n", argv[i]);
			return 2;
		}
	}
	putchar('\n');
	for (int i = 0; i < nres; i++)
		printf("%04X ", results[i]);
	putchar('\n');
	return 0;
}
