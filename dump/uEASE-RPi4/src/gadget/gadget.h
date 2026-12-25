/*
 * USB-side logic of the uEASE gadget, independent of FunctionFS so that it
 * can be tested in-process:
 *
 *   ep0 thread   -> gadget_setup_*(), gadget_bus_reset()
 *   OUT thread   -> gadget_rx()
 *   worker       -> gadget_step(): runs commands, sends responses through
 *                   io.ep_in_write, does the idle-time target polling
 *
 * The worker is the only thread touching the target.
 */
#ifndef UEASE_GADGET_H
#define UEASE_GADGET_H

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "../uease.h"
#include "stream.h"

struct gadget_io {
	void *ctx;
	/* Send one bulk IN packet (<= mps bytes). 0 on success. */
	int (*ep_in_write)(void *ctx, const uint8_t *buf, size_t n);
};

struct gadget {
	uease *u;
	struct gadget_io io;
	unsigned mps;

	pthread_mutex_t mu;
	pthread_cond_t cv;
	struct ue_stream st;
	uint8_t inbox[UEASE_PKT_MAX]; /* last complete packet */
	bool pkt_ready;
	size_t pkt_len;
	bool reset_pending;
	bool stop;

	/* worker-only */
	uint8_t pkt[UEASE_PKT_MAX];
	uint8_t tx[UEASE_HDR_SIZE + UEASE_RSP_MAX];
	bool rebooted; /* set when a command asked for a reboot (see gadget_step) */
	unsigned long n_packets, n_tx_errors;
	int verbose;
};

void gadget_init(struct gadget *g, uease *u, const struct gadget_io *io, unsigned mps);
void gadget_destroy(struct gadget *g);

/* Vendor request 1 to endpoint/wIndex 1 is the only control request the
 * firmware answers; everything else is stalled. */
bool gadget_setup_match(uint8_t bRequestType, uint8_t bRequest, uint16_t wIndex);
void gadget_setup_out(struct gadget *g, const uint8_t *data, size_t n);
void gadget_setup_in(struct gadget *g, uint8_t *data, size_t n);

void gadget_bus_reset(struct gadget *g);
void gadget_rx(struct gadget *g, const uint8_t *data, size_t n);
void gadget_stop(struct gadget *g);

/*
 * Wait up to timeout_us for work, then do it: a bus reset, one command
 * (response sent before returning), or the idle-time target polling.
 * Returns false once gadget_stop() was called.
 */
bool gadget_step(struct gadget *g, unsigned timeout_us);

#endif
