#include "session.h"

#include <stdarg.h>
#include <string.h>

#define CHUNK 0x400u /* bytes per MemoryRead/MemoryWrite packet */

static void slog(struct session *s, const char *fmt, ...)
{
	if (!s->log)
		return;
	va_list ap;
	va_start(ap, fmt);
	vfprintf(s->log, fmt, ap);
	va_end(ap);
}

unsigned session_cmd(struct session *s, unsigned cmd, const uint8_t *params, size_t n)
{
	if (n > UEASE_MAX_PAYLOAD - 2)
		n = UEASE_MAX_PAYLOAD - 2;
	put_le32(s->tx, UEASE_MAGIC_CMD);
	s->tx[4] = 1;
	s->tx[5] = s->next_id++;
	memcpy(s->tx + 6, "\0\0\0\0\0\1", 6);
	put_le32(s->tx + 12, (uint32_t)(n + 2));
	put_be16(s->tx + UEASE_HDR_SIZE, cmd);
	if (n)
		memcpy(s->tx + UEASE_HDR_SIZE + 2, params, n);
	s->rx_len = uease_handle_packet(s->u, s->tx, UEASE_HDR_SIZE + 2 + n, s->rx);
	if (s->u->reboot_requested)
		uease_reboot(s->u);
	s->last_rc = s->rx_len >= UEASE_HDR_SIZE + 2 ? be16(s->rx + UEASE_HDR_SIZE) : RET_ERROR;
	if (s->u->link->err)
		s->last_rc = RET_ERROR;
	return s->last_rc;
}

const uint8_t *session_rsp(struct session *s) { return s->rx + UEASE_HDR_SIZE; }
size_t session_rsp_len(struct session *s) { return s->rx_len - UEASE_HDR_SIZE; }

static unsigned cmd_u8(struct session *s, unsigned cmd, uint8_t v) { return session_cmd(s, cmd, &v, 1); }

static unsigned parse_id(struct session *s, int format)
{
	unsigned rc;
	/* The new-format command reads all 8 ID words; use it to look at the
	 * IdVersion field unless the format is forced. */
	if (format != 1) {
		rc = session_cmd(s, CMD_PARSE_NEW_TARGET_ID, NULL, 0);
		if (rc)
			return rc;
		const uint8_t *r = session_rsp(s);
		for (int i = 0; i < 8; i++)
			s->id.w[7 - i] = be16(r + 2 + 2 * i);
		target_id_decode(&s->id);
		s->new_id_format = (s->id.id_version & 4) || format == 2;
		if (s->new_id_format)
			return RET_SUCC;
	}
	rc = session_cmd(s, CMD_PARSE_OLD_TARGET_ID, NULL, 0);
	if (rc == RET_UNSUPPORTED_TARGET && format == 0) {
		s->new_id_format = true;
		return session_cmd(s, CMD_PARSE_NEW_TARGET_ID, NULL, 0);
	}
	if (rc)
		return rc;
	const uint8_t *r = session_rsp(s);
	for (int i = 0; i < 4; i++)
		s->id.w[3 - i] = be16(r + 2 + 2 * i);
	target_id_decode(&s->id);
	s->new_id_format = false;
	return RET_SUCC;
}

unsigned session_connect(struct session *s, const struct connect_opts *o)
{
	unsigned rc;
	s->connected = false;

	rc = session_cmd(s, CMD_INIT_CONNECTION, NULL, 0);
	if (rc)
		return rc;
	unsigned state = session_rsp(s)[2];
	if (o->hw_reset || state != 3) {
		if (state != 3)
			slog(s, "debug unit not answering (state %u), resetting the target\n", state);
		rc = cmd_u8(s, CMD_RESET_CONNECTION, 1);
		if (rc)
			return rc;
	}
	rc = parse_id(s, o->id_format);
	if (rc)
		return rc;

	rc = session_cmd(s, CMD_SYNC_LOCK_STATE, NULL, 0);
	if (rc)
		return rc;
	s->locked = be16(session_rsp(s) + 2) != 0;
	if (s->locked && o->password_words) {
		uint8_t p[2 * 64];
		unsigned n = o->password_words > 64 ? 64 : o->password_words;
		for (unsigned i = 0; i < n; i++)
			put_be16(p + 2 * i, o->password[i]);
		rc = session_cmd(s, CMD_INPUT_PASSWORD, p, 2 * n);
		if (rc)
			return rc;
		rc = session_cmd(s, CMD_SYNC_LOCK_STATE, NULL, 0);
		if (rc)
			return rc;
		s->locked = be16(session_rsp(s) + 2) != 0;
	}
	s->connected = true;
	return RET_SUCC;
}

/* UninitConnection answers "target not connected" when it succeeded. */
static unsigned uninit(struct session *s, uint8_t mode)
{
	unsigned rc = cmd_u8(s, CMD_UNINIT_CONNECTION, mode);
	return rc == RET_TARGET_NOT_CONNECTED ? RET_SUCC : rc;
}

unsigned session_disconnect(struct session *s, bool run)
{
	unsigned rc;
	if (!s->connected)
		return RET_SUCC;
	s->connected = false;
	if (!run)
		return uninit(s, 1);
	/* Restart from the reset vector, let it run, release the debug unit. */
	rc = session_cmd(s, CMD_RESET_AND_BREAK, NULL, 0);
	if (!rc) {
		uint8_t p[60];
		memset(p, 0, sizeof(p)); /* no breakpoints */
		rc = session_cmd(s, CMD_START_EMULATION, p, sizeof(p));
	}
	if (rc) {
		uninit(s, 1);
		return rc;
	}
	return uninit(s, 0);
}

static unsigned resource(enum mem_space sp, uint32_t addr)
{
	switch (sp) {
	case SPACE_CODE: return addr < 0x10000 ? RES_CODE_FLASH_NEAR : RES_CODE_FLASH_FAR;
	case SPACE_DATA_FLASH: return addr < 0x10000 ? RES_DATA_FLASH_NEAR : RES_DATA_FLASH_FAR;
	default: return RES_DATA_MEMORY;
	}
}

/* Bytes that can go into one packet from addr: at most `max`, never across
 * a 64 KiB segment (near/far resources differ there). */
static uint32_t chunk_len(uint32_t addr, uint32_t left, uint32_t max)
{
	uint32_t n = left < max ? left : max;
	uint32_t to_seg = 0x10000 - (addr & 0xFFFF);
	return n < to_seg ? n : to_seg;
}

static void progress(struct session *s, const char *what, uint32_t done, uint32_t total)
{
	if (!s->progress || !s->log || !total)
		return;
	unsigned pct = (unsigned)((uint64_t)done * 100 / total);
	fprintf(s->log, "\r%s %3u%% (%u/%u bytes)", what, pct, done, total);
	if (done == total)
		fputc('\n', s->log);
	fflush(s->log);
}

unsigned session_read(struct session *s, enum mem_space sp, uint32_t addr, uint8_t *buf, uint32_t len)
{
	uint32_t done = 0;
	while (done < len) {
		uint32_t a = addr + done;
		uint32_t n = chunk_len(a, len - done, CHUNK);
		uint8_t p[9];
		put_be16(p, resource(sp, a));
		put_be32(p + 2, a);
		put_be16(p + 6, n);
		p[8] = 2; /* byte mode */
		unsigned rc = session_cmd(s, CMD_MEMORY_READ, p, sizeof(p));
		if (rc)
			return rc;
		const uint8_t *r = session_rsp(s);
		if (be16(r + 2) != n || session_rsp_len(s) < 4 + n)
			return RET_ERROR;
		memcpy(buf + done, r + 4, n);
		done += n;
		progress(s, "read  ", done, len);
	}
	return RET_SUCC;
}

unsigned session_write(struct session *s, enum mem_space sp, uint32_t addr, const uint8_t *buf, uint32_t len)
{
	static uint8_t p[UEASE_MAX_PAYLOAD];
	uint32_t done = 0;
	while (done < len) {
		uint32_t a = addr + done;
		uint32_t n = chunk_len(a, len - done, CHUNK);
		put_be16(p, resource(sp, a));
		put_be32(p + 2, a);
		p[6] = 2; /* byte mode */
		put_be16(p + 7, n);
		memcpy(p + 9, buf + done, n);
		unsigned rc = session_cmd(s, CMD_MEMORY_WRITE, p, 9 + n);
		if (rc)
			return rc;
		done += n;
		progress(s, "write ", done, len);
	}
	return RET_SUCC;
}

unsigned session_erase_block(struct session *s, uint32_t addr)
{
	uint8_t p[4];
	put_be32(p, addr);
	return session_cmd(s, CMD_FLASH_BLOCK_ERASE, p, sizeof(p));
}

unsigned session_chip_erase(struct session *s)
{
	return session_cmd(s, CMD_INITIALIZE_FLASH, NULL, 0);
}

const target_info *session_info(struct session *s)
{
	return &s->u->info;
}

uint32_t session_flash_size(struct session *s)
{
	const target_info *ti = session_info(s);
	return ti->block_size * ti->block_num_far;
}
