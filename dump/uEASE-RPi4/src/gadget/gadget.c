#include "gadget.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

void gadget_init(struct gadget *g, uease *u, const struct gadget_io *io, unsigned mps)
{
	memset(g, 0, sizeof(*g));
	g->u = u;
	g->io = *io;
	g->mps = mps ? mps : 64;
	pthread_mutex_init(&g->mu, NULL);
	pthread_condattr_t ca;
	pthread_condattr_init(&ca);
	pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
	pthread_cond_init(&g->cv, &ca);
	pthread_condattr_destroy(&ca);
	stream_init(&g->st);
}

void gadget_destroy(struct gadget *g)
{
	pthread_cond_destroy(&g->cv);
	pthread_mutex_destroy(&g->mu);
}

bool gadget_setup_match(uint8_t bRequestType, uint8_t bRequest, uint16_t wIndex)
{
	return (bRequestType & 0x60) == 0x40 /* vendor */ && bRequest == 1 && wIndex == 1;
}

void gadget_setup_out(struct gadget *g, const uint8_t *data, size_t n)
{
	pthread_mutex_lock(&g->mu);
	stream_set_chunk(&g->st, data, n);
	pthread_mutex_unlock(&g->mu);
	if (g->verbose)
		fprintf(stderr, "gadget: bulk chunk size %u\n", g->st.chunk);
}

void gadget_setup_in(struct gadget *g, uint8_t *data, size_t n)
{
	pthread_mutex_lock(&g->mu);
	stream_get_chunk(&g->st, data, n);
	/* TinyUSB runs the data stage callback for both directions */
	stream_set_chunk(&g->st, data, 0);
	pthread_mutex_unlock(&g->mu);
}

void gadget_bus_reset(struct gadget *g)
{
	pthread_mutex_lock(&g->mu);
	stream_bus_reset(&g->st);
	g->pkt_ready = false;
	g->reset_pending = true;
	pthread_cond_signal(&g->cv);
	pthread_mutex_unlock(&g->mu);
}

void gadget_rx(struct gadget *g, const uint8_t *data, size_t n)
{
	pthread_mutex_lock(&g->mu);
	stream_rx(&g->st, data, n);
	if (stream_packet_ready(&g->st)) {
		if (g->pkt_ready && g->verbose)
			fprintf(stderr, "gadget: packet overrun\n");
		g->pkt_len = stream_packet_len(&g->st);
		memcpy(g->inbox, g->st.buf, g->pkt_len);
		g->pkt_ready = true;
		pthread_cond_signal(&g->cv);
	}
	pthread_mutex_unlock(&g->mu);
}

void gadget_stop(struct gadget *g)
{
	pthread_mutex_lock(&g->mu);
	g->stop = true;
	pthread_cond_signal(&g->cv);
	pthread_mutex_unlock(&g->mu);
}

static void send_response(struct gadget *g, size_t len)
{
	/* One write per USB packet like the original (no zero-length packet
	 * after a response that is a multiple of the packet size). */
	for (size_t off = 0; off < len; off += g->mps) {
		size_t n = len - off < g->mps ? len - off : g->mps;
		if (g->io.ep_in_write(g->io.ctx, g->tx + off, n)) {
			g->n_tx_errors++;
			if (g->verbose)
				fprintf(stderr, "gadget: response not sent (%zu of %zu bytes)\n", off, len);
			return;
		}
	}
}

bool gadget_step(struct gadget *g, unsigned timeout_us)
{
	pthread_mutex_lock(&g->mu);
	if (!g->pkt_ready && !g->reset_pending && !g->stop && timeout_us) {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		ts.tv_nsec += (long)(timeout_us % 1000000) * 1000;
		ts.tv_sec += timeout_us / 1000000 + ts.tv_nsec / 1000000000;
		ts.tv_nsec %= 1000000000;
		while (!g->pkt_ready && !g->reset_pending && !g->stop)
			if (pthread_cond_timedwait(&g->cv, &g->mu, &ts) == ETIMEDOUT)
				break;
	}
	if (g->stop) {
		pthread_mutex_unlock(&g->mu);
		return false;
	}
	bool reset = g->reset_pending, have_pkt = g->pkt_ready;
	g->reset_pending = false;
	g->pkt_ready = false;
	size_t len = g->pkt_len;
	if (have_pkt)
		memcpy(g->pkt, g->inbox, len);
	pthread_mutex_unlock(&g->mu);

	if (reset)
		uease_bus_reset(g->u);
	if (!have_pkt) {
		uease_poll(g->u);
		return true;
	}

	size_t tx_len = uease_handle_packet(g->u, g->pkt, len, g->tx);
	g->n_packets++;
	if (g->verbose > 1) {
		unsigned cmd = len >= UEASE_HDR_SIZE + 2 ? be16(g->pkt + UEASE_HDR_SIZE) : 0;
		unsigned rc = tx_len >= UEASE_HDR_SIZE + 2 ? be16(g->tx + UEASE_HDR_SIZE) : 0;
		fprintf(stderr, "gadget: %04X %-22s -> %s\n", cmd, uease_cmd_name(cmd), uease_ret_name(rc));
	}
	pthread_mutex_lock(&g->mu);
	stream_rearm(&g->st);
	pthread_mutex_unlock(&g->mu);
	if (tx_len)
		send_response(g, tx_len);
	if (g->u->reboot_requested) {
		uease_reboot(g->u);
		g->rebooted = true;
	}
	return true;
}
