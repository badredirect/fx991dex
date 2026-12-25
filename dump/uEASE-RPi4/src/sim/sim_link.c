#include "sim_link.h"

#include <stdlib.h>

/* ------------------------------------------------------------------------ */
/* Register-level link                                                       */

struct sim_link {
	ssio_link base;
	sim_target *t;
	bool pins; /* true for simpins */
};

static void sl_write(ssio_link *l, uint8_t reg, uint16_t v) { sim_target_write(((struct sim_link *)l)->t, reg, v); }
static uint16_t sl_read(ssio_link *l, uint8_t reg) { return sim_target_read(((struct sim_link *)l)->t, reg); }

static void sl_hw_reset(ssio_link *l, unsigned low_ms)
{
	sim_target *t = ((struct sim_link *)l)->t;
	t->vtime_us += (uint64_t)low_ms * 1000u;
	sim_target_hw_reset(t);
}

static void sl_set_vpp(ssio_link *l, bool on) { ((struct sim_link *)l)->t->vpp = on; }
static uint64_t sl_now_us(ssio_link *l) { return ((struct sim_link *)l)->t->vtime_us; }
static void sl_sleep_us(ssio_link *l, unsigned us) { ((struct sim_link *)l)->t->vtime_us += us; }
static void sl_close(ssio_link *l) { free(l); }

static const struct ssio_link_ops sim_ops = {
	.reg_write = sl_write,
	.reg_read = sl_read,
	.hw_reset = sl_hw_reset,
	.set_vpp = sl_set_vpp,
	.now_us = sl_now_us,
	.sleep_us = sl_sleep_us,
	.close = sl_close,
};

ssio_link *sim_link_open(sim_target *t)
{
	struct sim_link *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->base.ops = &sim_ops;
	s->base.name = "sim";
	s->t = t;
	return &s->base;
}

/* ------------------------------------------------------------------------ */
/* Pin-level link: bit-bang engine + wire decoder                            */

#define PIN_OP_NS 10u                 /* virtual time per pin operation */
#define RESET_LOW_NS 100000ull        /* low pulses >= 100 us reset the target */

struct wire {
	sim_target *t;
	int clk;
	int host_dir, host_val;
	int tgt_drive, tgt_val;
	int phase; /* 0 address, 1 write data, 2 read data */
	int nbits;
	uint32_t shift;
	uint8_t reg;
	uint16_t rdval;
	uint64_t t_ns, t_fall;
	struct sim_wire_stats st;
};

struct simpins_link {
	struct sim_link sl;
	struct wire w;
	struct bb_timing timing;
};

static void w_reset_xfer(struct wire *w)
{
	w->phase = 0;
	w->nbits = 0;
	w->shift = 0;
	w->tgt_drive = 0;
}

static void w_clk(void *c, int level)
{
	struct wire *w = c;
	w->t_ns += PIN_OP_NS;
	if (level == w->clk)
		return;
	w->clk = level;
	if (!level) {
		w->t_fall = w->t_ns;
		if (w->phase == 2) {
			w->tgt_drive = 1;
			w->tgt_val = (w->rdval >> (15 - w->nbits)) & 1;
		}
		return;
	}
	uint64_t low = w->t_ns - w->t_fall;
	if (low >= RESET_LOW_NS) {
		w->st.resets++;
		w_reset_xfer(w);
		sim_target_hw_reset(w->t);
		return;
	}
	if (low > w->st.max_low_ns)
		w->st.max_low_ns = low;
	switch (w->phase) {
	case 0:
		if (!w->host_dir)
			w->st.protocol_errors++;
		w->shift = (w->shift << 1) | (uint32_t)(w->host_val & 1);
		if (++w->nbits == 8) {
			w->reg = (uint8_t)(w->shift >> 1);
			w->nbits = 0;
			if (w->shift & 1) {
				w->rdval = sim_target_read(w->t, w->reg);
				w->phase = 2;
			} else {
				w->phase = 1;
			}
			w->shift = 0;
		}
		break;
	case 1:
		if (!w->host_dir)
			w->st.protocol_errors++;
		w->shift = (w->shift << 1) | (uint32_t)(w->host_val & 1);
		if (++w->nbits == 16) {
			sim_target_write(w->t, w->reg, (uint16_t)w->shift);
			w->st.transactions++;
			w_reset_xfer(w);
		}
		break;
	case 2:
		if (w->host_dir)
			w->st.contention++;
		if (++w->nbits == 16) {
			w->st.transactions++;
			w_reset_xfer(w);
		}
		break;
	}
}

static void w_dout(void *c, int level)
{
	struct wire *w = c;
	w->t_ns += PIN_OP_NS;
	w->host_val = level & 1;
}

static void w_ddir(void *c, int out)
{
	struct wire *w = c;
	w->t_ns += PIN_OP_NS;
	w->host_dir = out;
	if (out && w->tgt_drive)
		w->st.contention++;
}

static int w_din(void *c)
{
	struct wire *w = c;
	w->t_ns += PIN_OP_NS;
	if (w->tgt_drive)
		return w->tgt_val;
	return w->host_dir ? w->host_val : 0; /* pull-down */
}

static void w_delay(void *c, unsigned ns)
{
	((struct wire *)c)->t_ns += ns;
}

static const struct bb_pins wire_pins = {
	.clk = w_clk, .dout = w_dout, .ddir = w_ddir, .din = w_din, .delay_ns = w_delay,
};

static void sp_write(ssio_link *l, uint8_t reg, uint16_t v)
{
	struct simpins_link *s = (struct simpins_link *)l;
	bb_reg_write(&wire_pins, &s->w, &s->timing, reg, v);
}

static uint16_t sp_read(ssio_link *l, uint8_t reg)
{
	struct simpins_link *s = (struct simpins_link *)l;
	return bb_reg_read(&wire_pins, &s->w, &s->timing, reg);
}

static void sp_hw_reset(ssio_link *l, unsigned low_ms)
{
	struct simpins_link *s = (struct simpins_link *)l;
	w_clk(&s->w, 0);
	w_delay(&s->w, low_ms * 1000000u);
	w_clk(&s->w, 1);
}

static uint64_t sp_now_us(ssio_link *l) { return ((struct simpins_link *)l)->w.t_ns / 1000u; }
static void sp_sleep_us(ssio_link *l, unsigned us) { ((struct simpins_link *)l)->w.t_ns += (uint64_t)us * 1000u; }

static const struct ssio_link_ops simpins_ops = {
	.reg_write = sp_write,
	.reg_read = sp_read,
	.hw_reset = sp_hw_reset,
	.set_vpp = sl_set_vpp,
	.now_us = sp_now_us,
	.sleep_us = sp_sleep_us,
	.close = sl_close,
};

ssio_link *simpins_link_open(sim_target *t, const struct bb_timing *timing)
{
	struct simpins_link *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->sl.base.ops = &simpins_ops;
	s->sl.base.name = "simpins";
	s->sl.t = t;
	s->sl.pins = true;
	s->w.t = t;
	s->w.clk = 1;      /* idle: RESET_N high */
	s->w.host_dir = 1; /* TEST driven low */
	if (timing)
		s->timing = *timing;
	else
		s->timing = (struct bb_timing){ 150, 150 };
	return &s->sl.base;
}

const struct sim_wire_stats *simpins_stats(ssio_link *l)
{
	struct sim_link *s = (struct sim_link *)l;
	return s->pins ? &((struct simpins_link *)l)->w.st : NULL;
}

sim_target *sim_link_target(ssio_link *l)
{
	return ((struct sim_link *)l)->t;
}
