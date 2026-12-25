/*
 * SSIO link: the 2-wire on-chip-debug connection to a LAPIS nX-U8/U16 target.
 *
 *   RESET_N  - clock, driven by the debugger, idles high
 *   TEST     - bidirectional data
 *
 * One transaction addresses one 16-bit OCD register. The wire format was
 * derived from the PIO program (ssio.pio) of the RP2040 uEASE firmware:
 *
 *   8 address bits : reg[6:0] (MSB first) followed by R/W (1 = read)
 *   16 data bits   : MSB first
 *
 * Data is changed at the falling clock edge and sampled at the rising edge.
 * For a read the debugger releases TEST at the falling edge after the R/W bit
 * and samples the target-driven bits just before each rising edge.
 *
 * A backend implements the ops below. Register accesses cannot fail in the
 * original firmware, so they don't return errors here either; a backend that
 * hits an OS error records it in the sticky `err` field instead.
 */
#ifndef UEASE_LINK_H
#define UEASE_LINK_H

#include <stdbool.h>
#include <stdint.h>

typedef struct ssio_link ssio_link;

struct ssio_link_ops {
	void (*reg_write)(ssio_link *l, uint8_t reg, uint16_t val);
	uint16_t (*reg_read)(ssio_link *l, uint8_t reg);
	/* Hold RESET_N low for low_ms milliseconds, then release it high. */
	void (*hw_reset)(ssio_link *l, unsigned low_ms);
	void (*set_vpp)(ssio_link *l, bool on);
	void (*set_busy)(ssio_link *l, bool on);
	/* Optional: time source and sleep. Simulators use virtual time. */
	uint64_t (*now_us)(ssio_link *l);
	void (*sleep_us)(ssio_link *l, unsigned us);
	/* Release the pins and free the backend. */
	void (*close)(ssio_link *l);
};

struct ssio_link {
	const struct ssio_link_ops *ops;
	int err;          /* sticky errno-style error, 0 if none */
	const char *name; /* backend name, for messages */
};

static inline void ssio_write(ssio_link *l, uint8_t reg, uint16_t val) { l->ops->reg_write(l, reg, val); }
static inline uint16_t ssio_read(ssio_link *l, uint8_t reg) { return l->ops->reg_read(l, reg); }
static inline void ssio_hw_reset(ssio_link *l, unsigned low_ms) { l->ops->hw_reset(l, low_ms); }
static inline void ssio_set_vpp(ssio_link *l, bool on) { if (l->ops->set_vpp) l->ops->set_vpp(l, on); }
static inline void ssio_set_busy(ssio_link *l, bool on) { if (l->ops->set_busy) l->ops->set_busy(l, on); }

uint64_t ssio_now_us(ssio_link *l);
void ssio_sleep_us(ssio_link *l, unsigned us);
void ssio_close(ssio_link *l);

/* Wall-clock helpers used by the real backends. */
uint64_t mono_now_ns(void);
uint64_t mono_now_us(void);
void mono_sleep_us(unsigned us);
/* Busy-wait; used for sub-millisecond waits where sleeping is too coarse. */
void mono_spin_ns(uint64_t ns);

#endif
