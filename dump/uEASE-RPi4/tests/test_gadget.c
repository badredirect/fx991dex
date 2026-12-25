/* USB gadget logic: packet reassembly, descriptors, and the gadget core
 * driven like the FunctionFS threads would drive it, against the simulator. */
#include <pthread.h>
#include <string.h>
#include <time.h>

#include "../src/gadget/ffs_desc.h"
#include "../src/gadget/gadget.h"
#include "../src/gadget/stream.h"
#include "../src/sim/sim_link.h"
#include "../src/uease.h"
#include "test.h"

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

void test_stream_windows(void)
{
	static struct ue_stream s;
	uint8_t d[200];
	for (int i = 0; i < 200; i++)
		d[i] = (uint8_t)i;
	stream_init(&s);
	CHECK_EQ(s.chunk, 64);

	/* chunk size 32 via the vendor request (LE, 4 bytes) */
	const uint8_t cs[4] = { 32, 0, 0, 0 };
	stream_set_chunk(&s, cs, 4);
	CHECK_EQ(s.chunk, 32);
	stream_rx(&s, d, 40); /* fills the window: 8 bytes dropped */
	CHECK_EQ(s.received, 32);
	CHECK_EQ(s.dropped, 8);
	CHECK_EQ(s.win_start, 32);
	stream_rx(&s, d + 100, 10);
	CHECK_EQ(s.received, 42);
	CHECK(!memcmp(s.buf, d, 32));
	CHECK(!memcmp(s.buf + 32, d + 100, 10));

	/* a 2-byte data stage only replaces the low bytes */
	const uint8_t cs2[2] = { 0x00, 0x04 };
	stream_set_chunk(&s, cs2, 2);
	CHECK_EQ(s.chunk, 0x400);
	CHECK_EQ(s.received, 0);
	CHECK_EQ(s.win_start, 0);
	uint8_t out[6];
	stream_get_chunk(&s, out, sizeof(out));
	CHECK(!memcmp(out, "\x00\x04\x00\x00\x00\x00", 6));

	/* packet completion: payloadSize + 16 == received */
	uint8_t pkt[0x410];
	memset(pkt, 0xA5, sizeof(pkt));
	memcpy(pkt, "CHRM\x01\x07\0\0\0\0\0\x01", 12);
	pkt[12] = 0x00, pkt[13] = 0x04, pkt[14] = 0, pkt[15] = 0; /* 0x400 */
	for (size_t off = 0; off < sizeof(pkt); off += 64) {
		CHECK(!stream_packet_ready(&s));
		stream_rx(&s, pkt + off, sizeof(pkt) - off < 64 ? sizeof(pkt) - off : 64);
	}
	CHECK(stream_packet_ready(&s));
	CHECK_EQ(stream_packet_len(&s), 0x410);
	CHECK(!memcmp(s.buf, pkt, sizeof(pkt)));
	CHECK_EQ(s.received, 0);
	CHECK(!stream_packet_ready(&s));

	/* no writes beyond the buffer however much the host sends */
	stream_set_chunk(&s, (const uint8_t[]){ 0xFF, 0xFF, 0xFF, 0x7F }, 4);
	for (int i = 0; i < 100; i++)
		stream_rx(&s, d, 200);
	CHECK_EQ(s.received, 20000);
	CHECK_EQ(s.dropped, 8 + 20000 - UEASE_PKT_MAX);

	/* bus reset restarts collection */
	stream_bus_reset(&s);
	CHECK_EQ(s.received, 0);
	CHECK_EQ(s.win_start + s.win_pos, 0);
	CHECK_EQ(s.buf[0], 0);
}

void test_ffs_descriptors(void)
{
	uint8_t b[256];
	size_t n = ffs_build_descriptors(b, sizeof(b));
	CHECK_EQ(n, 20 + 2 * (9 + 7 + 7));
	CHECK_EQ(rd32(b), 3);             /* FUNCTIONFS_DESCRIPTORS_MAGIC_V2 */
	CHECK_EQ(rd32(b + 4), n);
	CHECK_EQ(rd32(b + 8), 1 | 2 | 16 | 64 | 128);
	CHECK_EQ(rd32(b + 12), 3);
	CHECK_EQ(rd32(b + 16), 3);
	const uint8_t fs[23] = { 9, 4, 0, 0, 2, 0xFF, 1, 1, 1, 7, 5, 0x01, 2, 64, 0, 0, 7, 5, 0x82, 2, 64, 0, 0 };
	CHECK(!memcmp(b + 20, fs, sizeof(fs)));
	CHECK_EQ(b[20 + 23 + 13], 0x00); /* HS: 512 */
	CHECK_EQ(b[20 + 23 + 14], 0x02);
	CHECK_EQ(ffs_build_descriptors(b, 10), 0);

	n = ffs_build_strings(b, sizeof(b));
	CHECK_EQ(n, 16 + 2 + sizeof("Bulk-LoopBack"));
	CHECK_EQ(rd32(b), 2);
	CHECK_EQ(rd32(b + 4), n);
	CHECK_EQ(rd32(b + 8), 1);
	CHECK_EQ(rd32(b + 12), 1);
	CHECK(b[16] == 0x09 && b[17] == 0x04);
	CHECK(!strcmp((const char *)b + 18, "Bulk-LoopBack"));

	CHECK(gadget_setup_match(0x40, 1, 1));
	CHECK(gadget_setup_match(0xC0, 1, 1));
	CHECK(gadget_setup_match(0x42, 1, 1));
	CHECK(!gadget_setup_match(0x21, 1, 1));
	CHECK(!gadget_setup_match(0x40, 2, 1));
	CHECK(!gadget_setup_match(0x40, 1, 0));
}

/* ------------------------------------------------------------------ */

struct host {
	struct gadget g;
	uease u;
	sim_target *t;
	ssio_link *l;
	uint8_t in[0x4000];
	size_t in_len, max_write;
	unsigned writes;
	unsigned responses; /* atomic */
	uint8_t id;
};

static int cap_write(void *ctx, const uint8_t *b, size_t n)
{
	struct host *h = ctx;
	if (h->in_len + n > sizeof(h->in))
		return -1;
	memcpy(h->in + h->in_len, b, n);
	h->in_len += n;
	h->writes++;
	if (n > h->max_write)
		h->max_write = n;
	if (h->in_len >= 16 && h->in_len == 16 + rd32(h->in + 12))
		__atomic_add_fetch(&h->responses, 1, __ATOMIC_SEQ_CST);
	return 0;
}

static void host_open(struct host *h, const char *model)
{
	memset(h, 0, sizeof(*h));
	h->t = sim_target_new(sim_model_find(model));
	h->l = sim_link_open(h->t);
	uease_init(&h->u, h->l, NULL);
	struct gadget_io io = { h, cap_write };
	gadget_init(&h->g, &h->u, &io, 64);
}

static void host_close(struct host *h)
{
	gadget_destroy(&h->g);
	ssio_close(h->l);
	sim_target_free(h->t);
}

static size_t build(struct host *h, uint8_t *pkt, unsigned cmd, const uint8_t *p, size_t n)
{
	memcpy(pkt, "CHRM", 4);
	pkt[4] = 1;
	pkt[5] = ++h->id;
	memcpy(pkt + 6, "\0\0\0\0\0\1", 6);
	put_le32(pkt + 12, (uint32_t)(n + 2));
	put_be16(pkt + 16, cmd);
	if (n)
		memcpy(pkt + 18, p, n);
	return 18 + n;
}

static void send(struct host *h, const uint8_t *pkt, size_t len, size_t piece)
{
	for (size_t off = 0; off < len; off += piece)
		gadget_rx(&h->g, pkt + off, len - off < piece ? len - off : piece);
}

/* Send a command in `piece`-byte USB packets, run the worker once, check
 * the response framing; returns the return code. */
static unsigned xfer(struct host *h, unsigned cmd, const uint8_t *p, size_t n, size_t piece)
{
	static uint8_t pkt[UEASE_PKT_MAX];
	size_t len = build(h, pkt, cmd, p, n);
	h->in_len = 0;
	h->writes = 0;
	h->max_write = 0;
	send(h, pkt, len, piece);
	CHECK(gadget_step(&h->g, 0));
	CHECK(h->in_len >= 18);
	CHECK(!memcmp(h->in, "CHPM", 4));
	CHECK_EQ(h->in[5], h->id);
	CHECK_EQ(h->in_len, 16 + rd32(h->in + 12));
	CHECK_EQ(h->writes, (h->in_len + 63) / 64); /* one write per packet, no ZLP */
	CHECK(h->max_write <= 64);
	return h->in_len >= 18 ? be16(h->in + 16) : 0xFFFF;
}

void test_gadget_commands(void)
{
	static struct host h;
	host_open(&h, "ml610411");
	for (uint32_t i = 0; i < 0x4000; i++)
		h.t->flash[i] = (uint8_t)(i * 13 + 5);

	/* nothing to do: the worker polls and returns */
	CHECK(gadget_step(&h.g, 0));
	CHECK_EQ(h.g.n_packets, 0);

	CHECK_EQ(xfer(&h, CMD_INIT_CONNECTION, NULL, 0, 64), RET_SUCC);
	const uint8_t one = 1;
	CHECK_EQ(xfer(&h, CMD_RESET_CONNECTION, &one, 1, 64), RET_SUCC);
	CHECK_EQ(h.in[18], 3);
	CHECK_EQ(xfer(&h, CMD_PARSE_OLD_TARGET_ID, NULL, 0, 7), RET_SUCC); /* odd USB packets */

	/* the host raises the chunk size, then reads 0x600 bytes of flash
	 * (a 0x614-byte response: 21 IN packets) */
	gadget_setup_out(&h.g, (const uint8_t[]){ 0x00, 0x04, 0x00, 0x00 }, 4);
	CHECK_EQ(h.g.st.chunk, 0x400);
	uint8_t p[9];
	put_be16(p, RES_CODE_FLASH_NEAR);
	put_be32(p + 2, 0x100);
	put_be16(p + 6, 0x600);
	p[8] = 2;
	CHECK_EQ(xfer(&h, CMD_MEMORY_READ, p, sizeof(p), 64), RET_SUCC);
	CHECK_EQ(be16(h.in + 18), 0x600);
	CHECK(!memcmp(h.in + 20, h.t->flash + 0x100, 0x600));
	CHECK_EQ(h.writes, 25);

	/* a write packet larger than the chunk size spans several windows */
	static uint8_t w[9 + 0x700];
	put_be16(w, RES_CODE_FLASH_NEAR);
	put_be32(w + 2, 0);
	w[6] = 2;
	put_be16(w + 7, 0x700);
	memset(w + 9, 0x5A, 0x700);
	CHECK_EQ(xfer(&h, CMD_INITIALIZE_FLASH, NULL, 0, 64), RET_SUCC);
	CHECK_EQ(xfer(&h, CMD_MEMORY_WRITE, w, sizeof(w), 64), RET_SUCC);
	CHECK_EQ(h.t->flash[0x6FF], 0x5A);
	CHECK_EQ(h.t->flash[0x700], 0xFF);

	/* with 64-byte windows, a 100-byte USB transfer loses its last 36
	 * bytes, as on the original: the packet never completes... */
	gadget_setup_out(&h.g, (const uint8_t[]){ 64, 0, 0, 0 }, 4);
	static uint8_t pkt[UEASE_PKT_MAX];
	uint8_t params[82];
	memset(params, 0, sizeof(params));
	memcpy(params, p, sizeof(p));
	CHECK_EQ(build(&h, pkt, CMD_MEMORY_READ, params, sizeof(params)), 100);
	h.in_len = 0;
	gadget_rx(&h.g, pkt, 100);
	CHECK_EQ(h.g.st.received, 64);
	CHECK(gadget_step(&h.g, 0));
	CHECK_EQ(h.in_len, 0);
	/* ...until the host resets the bus */
	gadget_bus_reset(&h.g);
	CHECK(gadget_step(&h.g, 0));
	CHECK_EQ(h.u.conn, TRG_NOT_CONNECTED);
	CHECK_EQ(xfer(&h, CMD_MEMORY_READ, p, sizeof(p), 64), RET_TARGET_NOT_CONNECTED);

	/* vendor IN request returns the chunk size and restarts collection */
	uint8_t cs[4];
	send(&h, pkt, 10, 10);
	gadget_setup_in(&h.g, cs, 4);
	CHECK(!memcmp(cs, "\x40\0\0\0", 4));
	CHECK_EQ(h.g.st.received, 0);

	/* ResetConnection mode 2 reboots after the response */
	const uint8_t two = 2;
	xfer(&h, CMD_RESET_CONNECTION, &two, 1, 64);
	CHECK(h.g.rebooted);
	CHECK_EQ(h.g.n_tx_errors, 0);
	host_close(&h);
}

static void *worker(void *arg)
{
	struct host *h = arg;
	while (gadget_step(&h->g, 1000))
		;
	return NULL;
}

/* Worker in its own thread, woken by gadget_rx like with FunctionFS. */
void test_gadget_threaded(void)
{
	static struct host h;
	host_open(&h, "newid128k");
	pthread_t t;
	CHECK(!pthread_create(&t, NULL, worker, &h));
	static uint8_t pkt[UEASE_PKT_MAX];
	unsigned done = 0;
	for (unsigned i = 0; i < 200; i++) {
		h.in_len = 0;
		size_t len = build(&h, pkt, CMD_INIT_CONNECTION, NULL, 0);
		send(&h, pkt, len, 64);
		struct timespec ts = { 0, 50 * 1000 };
		for (int k = 0; k < 40000 && __atomic_load_n(&h.responses, __ATOMIC_SEQ_CST) == done; k++)
			nanosleep(&ts, NULL);
		if (__atomic_load_n(&h.responses, __ATOMIC_SEQ_CST) != done + 1)
			break;
		done++;
		CHECK_EQ(h.in[5], h.id);
	}
	CHECK_EQ(done, 200);
	gadget_stop(&h.g);
	pthread_join(t, NULL);
	host_close(&h);
}
