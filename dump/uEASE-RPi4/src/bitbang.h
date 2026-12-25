/*
 * Software SSIO engine. It is a header of static inline functions so that the
 * real GPIO backend and the pin-level simulator share exactly the same code,
 * and the compiler can inline the pin operations of the GPIO backend.
 *
 * The waveform reproduces the RP2040 PIO program (ssio.pio):
 *
 *   write: 24 x { clk=0, TEST=bit, wait low_ns, clk=1, wait high_ns }
 *          bits = reg[6:0], 0, data[15:0]
 *
 *   read:  8  x { clk=0, TEST=bit, wait, clk=1, wait }   bits = reg[6:0], 1
 *          16 x { clk=0, (first: release TEST), wait, sample TEST, clk=1, wait }
 *          then drive TEST again (it keeps the latched R/W bit, 1)
 *
 * RESET_N (the clock) idles high between transactions.
 */
#ifndef UEASE_BITBANG_H
#define UEASE_BITBANG_H

#include <stdint.h>

struct bb_pins {
	void (*clk)(void *ctx, int level);   /* RESET_N level */
	void (*dout)(void *ctx, int level);  /* TEST output latch */
	void (*ddir)(void *ctx, int output); /* TEST direction, 1 = driven by us */
	int (*din)(void *ctx);               /* sample TEST */
	void (*delay_ns)(void *ctx, unsigned ns);
	void (*idle)(void *ctx);             /* optional, called with clk high after each transaction */
};

struct bb_timing {
	unsigned low_ns;  /* extra time the clock stays low per bit */
	unsigned high_ns; /* extra time the clock stays high per bit */
};

static inline void bb_bit_out(const struct bb_pins *p, void *c, const struct bb_timing *t, int bit)
{
	p->clk(c, 0);
	p->dout(c, bit);
	p->delay_ns(c, t->low_ns);
	p->clk(c, 1);
	p->delay_ns(c, t->high_ns);
}

static inline void bb_reg_write(const struct bb_pins *p, void *c, const struct bb_timing *t,
				uint8_t reg, uint16_t val)
{
	uint32_t w = ((uint32_t)(reg & 0x7F) << 17) | val; /* 24 bits, R/W = 0 */
	for (int i = 23; i >= 0; i--)
		bb_bit_out(p, c, t, (int)((w >> i) & 1));
	if (p->idle)
		p->idle(c);
}

static inline uint16_t bb_reg_read(const struct bb_pins *p, void *c, const struct bb_timing *t, uint8_t reg)
{
	uint8_t a = (uint8_t)(((reg & 0x7F) << 1) | 1);
	for (int i = 7; i >= 0; i--)
		bb_bit_out(p, c, t, (a >> i) & 1);
	uint16_t v = 0;
	for (int i = 0; i < 16; i++) {
		p->clk(c, 0);
		if (i == 0)
			p->ddir(c, 0);
		p->delay_ns(c, t->low_ns);
		v = (uint16_t)((v << 1) | (p->din(c) & 1));
		p->clk(c, 1);
		p->delay_ns(c, t->high_ns);
	}
	p->ddir(c, 1);
	if (p->idle)
		p->idle(c);
	return v;
}

#endif
