/*
 * Bit-banged SSIO link on Raspberry Pi GPIOs.
 *
 * The clock (RESET_N) must never stay low for long, or the target sees a
 * reset. Three measures keep the low phases short under Linux:
 *  - the bit loop is inlined with direct register accesses,
 *  - the process runs SCHED_FIFO, memory-locked and pinned to one CPU
 *    (ideally isolated with isolcpus=, see the README),
 *  - before the kernel's real-time throttling (95% of each second by
 *    default) can suspend us at a random point, we sleep voluntarily for a
 *    moment between two transactions, when the clock is idle high.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rpi_link.h"

#define RT_RUN_NS   20000000ull /* run at most 20 ms ... */
#define RT_REST_US  1500u       /* ... then rest 1.5 ms (93% duty) */

struct gpio_link {
	ssio_link base;
	struct rpi_gpio g;
	struct rpi_aux aux;
	int clk, dat;
	uint32_t clk_mask, dat_mask;
	struct bb_timing timing;
	bool realtime;
	uint64_t run_start;
};

static void p_clk(void *c, int level)
{
	struct gpio_link *s = c;
	s->g.reg[level ? GPSET0 : GPCLR0] = s->clk_mask;
	if (!level)
		(void)s->g.reg[GPLEV0]; /* make sure the edge reached the pin before timing the low phase */
}

static void p_dout(void *c, int level)
{
	struct gpio_link *s = c;
	s->g.reg[level ? GPSET0 : GPCLR0] = s->dat_mask;
}

static void p_ddir(void *c, int out)
{
	struct gpio_link *s = c;
	rpi_gpio_fsel(&s->g, s->dat, out ? GPIO_FSEL_OUT : GPIO_FSEL_IN);
}

static int p_din(void *c)
{
	struct gpio_link *s = c;
	return (s->g.reg[GPLEV0] & s->dat_mask) ? 1 : 0;
}

static void p_delay(void *c, unsigned ns)
{
	(void)c;
	if (ns)
		mono_spin_ns(ns);
}

static void p_idle(void *c)
{
	struct gpio_link *s = c;
	if (!s->realtime)
		return;
	uint64_t now = mono_now_ns();
	if (now - s->run_start > RT_RUN_NS) {
		mono_sleep_us(RT_REST_US);
		s->run_start = mono_now_ns();
	}
}

static const struct bb_pins gpio_pins = {
	.clk = p_clk, .dout = p_dout, .ddir = p_ddir, .din = p_din, .delay_ns = p_delay, .idle = p_idle,
};

static void gl_write(ssio_link *l, uint8_t reg, uint16_t v)
{
	struct gpio_link *s = (struct gpio_link *)l;
	bb_reg_write(&gpio_pins, s, &s->timing, reg, v);
}

static uint16_t gl_read(ssio_link *l, uint8_t reg)
{
	struct gpio_link *s = (struct gpio_link *)l;
	return bb_reg_read(&gpio_pins, s, &s->timing, reg);
}

static void gl_hw_reset(ssio_link *l, unsigned low_ms)
{
	struct gpio_link *s = (struct gpio_link *)l;
	rpi_gpio_write(&s->g, s->clk, 0);
	mono_sleep_us(low_ms * 1000u);
	rpi_gpio_write(&s->g, s->clk, 1);
	s->run_start = mono_now_ns();
}

static void gl_vpp(ssio_link *l, bool on) { rpi_aux_vpp(&((struct gpio_link *)l)->aux, on); }
static void gl_busy(ssio_link *l, bool on) { rpi_aux_led(&((struct gpio_link *)l)->aux, on); }

static void gl_close(ssio_link *l)
{
	struct gpio_link *s = (struct gpio_link *)l;
	rpi_aux_vpp(&s->aux, false);
	rpi_aux_led(&s->aux, false);
	/* Release the debug pins: TEST to its pull-down, RESET_N to the
	 * target's own pull-up. */
	rpi_gpio_fsel(&s->g, s->dat, GPIO_FSEL_IN);
	rpi_gpio_write(&s->g, s->clk, 1);
	rpi_gpio_fsel(&s->g, s->clk, GPIO_FSEL_IN);
	rpi_gpio_close(&s->g);
	free(s);
}

static const struct ssio_link_ops gpio_ops = {
	.reg_write = gl_write,
	.reg_read = gl_read,
	.hw_reset = gl_hw_reset,
	.set_vpp = gl_vpp,
	.set_busy = gl_busy,
	.close = gl_close,
};

ssio_link *gpio_link_open(const struct rpi_link_cfg *c, char *err, size_t errlen)
{
	if (rpi_check_pin(c->pin_reset, false, "RESET_N", err, errlen) ||
	    rpi_check_pin(c->pin_test, false, "TEST", err, errlen) ||
	    rpi_check_pin(c->pin_vpp, true, "VPP", err, errlen) ||
	    rpi_check_pin(c->pin_led, true, "LED", err, errlen))
		return NULL;
	if (c->pin_reset == c->pin_test) {
		snprintf(err, errlen, "RESET_N and TEST must use different GPIOs");
		return NULL;
	}
	struct gpio_link *s = calloc(1, sizeof(*s));
	if (!s) {
		snprintf(err, errlen, "out of memory");
		return NULL;
	}
	if (rpi_gpio_open(&s->g, err, errlen)) {
		free(s);
		return NULL;
	}
	s->base.ops = &gpio_ops;
	s->base.name = "gpio";
	s->clk = c->pin_reset;
	s->dat = c->pin_test;
	s->clk_mask = 1u << s->clk;
	s->dat_mask = 1u << s->dat;
	s->timing = c->timing;

	/* Idle state as in the RP2040 firmware: RESET_N high, TEST driven low.
	 * TEST also gets the pull-down the RP2040 pads have by default. */
	rpi_gpio_output(&s->g, s->clk, 1);
	rpi_gpio_pull(&s->g, s->dat, GPIO_PULL_DOWN);
	rpi_gpio_output(&s->g, s->dat, 0);
	rpi_aux_init(&s->aux, &s->g, c);

	if (c->realtime)
		s->realtime = rpi_realtime_setup(c->cpu);
	s->run_start = mono_now_ns();
	return &s->base;
}
