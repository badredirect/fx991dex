#include "stream.h"

#include <string.h>

void stream_init(struct ue_stream *s)
{
	memset(s, 0, sizeof(*s));
	s->chunk = STREAM_DEFAULT_CHUNK;
}

void stream_bus_reset(struct ue_stream *s)
{
	memset(s->buf, 0, sizeof(s->buf));
	s->received = 0;
	/* The original leaves the window where it was; a fresh start is what
	 * any host expects after a reset. */
	s->win_start = 0;
	s->win_pos = 0;
}

void stream_set_chunk(struct ue_stream *s, const uint8_t *data, size_t n)
{
	/* TinyUSB writes the data stage straight into the 32-bit variable */
	uint8_t v[4] = { (uint8_t)s->chunk, (uint8_t)(s->chunk >> 8), (uint8_t)(s->chunk >> 16),
			 (uint8_t)(s->chunk >> 24) };
	memcpy(v, data, n < 4 ? n : 4);
	s->chunk = (uint32_t)v[0] | (uint32_t)v[1] << 8 | (uint32_t)v[2] << 16 | (uint32_t)v[3] << 24;
	s->received = 0;
	s->win_start = 0;
	s->win_pos = 0;
}

void stream_get_chunk(const struct ue_stream *s, uint8_t *data, size_t n)
{
	for (size_t i = 0; i < n; i++)
		data[i] = i < 4 ? (uint8_t)(s->chunk >> (8 * i)) : 0;
}

/* Copy into buf at off, discarding whatever lies beyond the buffer. */
static void put(struct ue_stream *s, uint32_t off, const uint8_t *data, uint32_t n)
{
	if (off >= sizeof(s->buf)) {
		s->dropped += n;
		return;
	}
	uint32_t room = (uint32_t)sizeof(s->buf) - off;
	if (n > room) {
		s->dropped += n - room;
		n = room;
	}
	memcpy(s->buf + off, data, n);
}

void stream_rx(struct ue_stream *s, const uint8_t *data, size_t len)
{
	uint32_t n = len > 0xFFFFFFFFu ? 0xFFFFFFFFu : (uint32_t)len;
	uint32_t remaining = s->chunk - s->win_pos;
	if (n >= remaining) {
		put(s, s->win_start + s->win_pos, data, remaining);
		s->dropped += n - remaining;
		s->received += remaining;
		s->win_start += s->chunk;
		s->win_pos = 0;
		return;
	}
	put(s, s->win_start + s->win_pos, data, n);
	s->received += n;
	s->win_pos += n;
}

bool stream_packet_ready(struct ue_stream *s)
{
	uint32_t size = (uint32_t)s->buf[12] | (uint32_t)s->buf[13] << 8 | (uint32_t)s->buf[14] << 16 |
			(uint32_t)s->buf[15] << 24;
	if (size + UEASE_HDR_SIZE == s->received) {
		s->received = 0;
		return true;
	}
	return false;
}

size_t stream_packet_len(const struct ue_stream *s)
{
	uint32_t size = (uint32_t)s->buf[12] | (uint32_t)s->buf[13] << 8 | (uint32_t)s->buf[14] << 16 |
			(uint32_t)s->buf[15] << 24;
	size_t len = (size_t)size + UEASE_HDR_SIZE;
	return len < sizeof(s->buf) ? len : sizeof(s->buf);
}

void stream_rearm(struct ue_stream *s)
{
	s->win_start = 0;
	s->win_pos = 0;
}
