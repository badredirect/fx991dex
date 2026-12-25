/*
 * Reassembly of command packets from bulk OUT data, the way the original
 * firmware's usb.c does it (so that hosts see identical behaviour):
 *
 *  - the host sets a chunk size with vendor request 1 (default 64)
 *  - data is collected in windows of `chunk` bytes; when a USB packet
 *    fills the current window, its excess bytes are dropped and the next
 *    window starts right behind the previous one
 *  - a packet is complete when payloadSize (header bytes 12..15, LE) + 16
 *    equals the number of bytes received
 *  - sending a response re-arms the windows at the start of the buffer
 *
 * Unlike the original, writes past the end of the buffer are discarded.
 */
#ifndef UEASE_STREAM_H
#define UEASE_STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../uease.h"

#define STREAM_DEFAULT_CHUNK 64

struct ue_stream {
	uint8_t buf[UEASE_PKT_MAX];
	uint32_t chunk;     /* BulkTransferSize */
	uint32_t win_start; /* start of the current window in buf */
	uint32_t win_pos;   /* bytes in the current window */
	uint32_t received;  /* BulkReceivedBytes */
	uint32_t dropped;   /* statistics: bytes dropped (window or buffer end) */
};

void stream_init(struct ue_stream *s);
/* USB bus reset / deconfiguration. */
void stream_bus_reset(struct ue_stream *s);
/* Data stage of vendor request 1: n bytes of the new chunk size (LE). */
void stream_set_chunk(struct ue_stream *s, const uint8_t *data, size_t n);
/* Current chunk size as the IN data stage would return it. */
void stream_get_chunk(const struct ue_stream *s, uint8_t *data, size_t n);
/* One USB packet (or transfer) of bulk OUT data. */
void stream_rx(struct ue_stream *s, const uint8_t *data, size_t n);
/* True once a full packet is in buf (and resets the byte count). */
bool stream_packet_ready(struct ue_stream *s);
/* Length of the packet that stream_packet_ready() reported. */
size_t stream_packet_len(const struct ue_stream *s);
/* The response is being sent: collect the next packet from the start. */
void stream_rearm(struct ue_stream *s);

#endif
