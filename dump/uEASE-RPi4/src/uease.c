/*
 * Port of uEASE.c from the RP2040 uEASE firmware.
 *
 * The structure and the names of the original are kept so the two can be
 * compared side by side. Differences:
 *  - global variables live in struct uease, register accesses go through
 *    the ssio_link, delays and timeouts use the link's clock
 *  - the flash/data memory loops were rewritten around a per-word address
 *    iterator. The original
 *      * skipped every other word when programming flash in word mode,
 *      * wrote to the wrong segment for ranges crossing a 64 KiB boundary,
 *      * over-ran byte ranges with odd edges,
 *      * looped (practically) forever on word-mode data memory accesses,
 *      * masked word-mode addresses with 0xFFFE, dropping the segment
 *  - response sizes are bounds checked (MemoryRead could overflow RspPayload)
 *  - FlashBlockErase rejects addresses outside all blocks instead of erasing
 *    block 0, and the block list includes blocks added from reg 0x50
 *  - timeouts re-check the condition once after expiring, so being preempted
 *    by Linux cannot produce a false timeout
 *  - ResetConnection mode 2 (reboot) re-initialises the state instead of
 *    resetting the MCU
 */
#include "uease.h"

#include <stdio.h>
#include <string.h>

#define RW(r, v) ssio_write(u->link, (uint8_t)(r), (uint16_t)(v))
#define RR(r) ssio_read(u->link, (uint8_t)(r))
#define SAFE_EXEC_INSTRUCTION(x, y)              \
	do {                                     \
		RW(2, (x));                      \
		RW(3, (y));                      \
		if (TargetInstructionExec(u))    \
			return RET_TIMEOUT;      \
	} while (0)

#define PAYLOAD (u->rx + UEASE_HDR_SIZE)
#define RX_PAYLOAD_SIZE le32(u->rx + 12)

/* Hardware version is defined by PIOF04, PIOF05 and PIOF06 in uEASE. Valid range is 01 to 07. */
static const unsigned char hardware_version = 0x03;
static const char ice_type[] = "uEASE";
static const char firmware_version[] = "3.21";

static const uint16_t TargetIDToFix[3][4] = {
	{ 0x4110, 0x0011, 0x1131, 0x1F18 }, /* ML610411 */
	{ 0x4120, 0x0011, 0x1131, 0x1F18 }, /* ML610412 */
	{ 0x4150, 0x0011, 0x1131, 0x1F18 }, /* ML610415 */
};

static const uint8_t PasswordRegList[10] = {
	0x45, 0x44, 0x46, 0x47, 0x4A,
	0x4B, 0x4C, 0x4D, 0x4E, 0x4F
};

/* ------------------------------------------------------------------------ */
/* Helpers                                                                   */

static uint64_t now_us(uease *u) { return ssio_now_us(u->link); }
static void sleep_us(uease *u, unsigned us) { ssio_sleep_us(u->link, us); }
static void TurnOnBusyIndicator(uease *u) { ssio_set_busy(u->link, true); }
static void TurnOffBusyIndicator(uease *u) { ssio_set_busy(u->link, false); }
static void EnableVPP(uease *u) { ssio_set_vpp(u->link, true); }
static void DisableVPP(uease *u) { ssio_set_vpp(u->link, false); }

static void SetGlobalState(uease *u, GLOBAL_STATE state)
{
	if (state == STATE_BUSY && u->state != STATE_BUSY)
		u->tick_last_us = now_us(u);
	u->state = state;
}

static inline bool in_range(uint32_t a, uint32_t start, uint32_t end) { return a >= start && a <= end; }

/* The word at even address a, taken from buf (which holds [start, end]),
 * with dflt for the bytes outside the range. */
static uint16_t buf_word(const uint8_t *buf, uint32_t start, uint32_t end, uint32_t a, uint16_t dflt)
{
	unsigned lo = in_range(a, start, end) ? buf[a - start] : (dflt & 0xFFu);
	unsigned hi = in_range(a + 1, start, end) ? buf[a + 1 - start] : (unsigned)(dflt >> 8);
	return (uint16_t)(lo | (hi << 8));
}

static uint16_t range_mask(uint32_t start, uint32_t end, uint32_t a)
{
	return (uint16_t)((in_range(a, start, end) ? 0x00FF : 0) | (in_range(a + 1, start, end) ? 0xFF00 : 0));
}

/* Word mode transfers whole words: widen [start, end] to word boundaries. */
static bool normalize_align(int align, uint32_t *start, uint32_t *end)
{
	if (align == 1) {
		*start &= ~1u;
		*end |= 1u;
		return true;
	}
	return align == 2;
}

static void flash_seek(uease *u, uint32_t a)
{
	RW(0x63, (a >> 16) & 0xFF);
	RW(0x64, a & 0xFFFE);
}

/* The flash offset register auto-increments by 2 and wraps at 64 KiB; the
 * segment register has to be advanced by hand. */
static void flash_next(uease *u, uint32_t *a, uint32_t end)
{
	*a += 2;
	if (!(*a & 0xFFFF) && *a <= end)
		RW(0x63, (*a >> 16) & 0xFF);
}

/* Wait until the flash controller is idle (reg 0x62 bit 8 clear). */
static RETCODE wait_flash_ready(uease *u, unsigned timeout_us)
{
	uint64_t deadline = now_us(u) + timeout_us;
	for (;;) {
		if (!(RR(0x62) & 0x0100))
			return RET_SUCC;
		if (now_us(u) >= deadline)
			return (RR(0x62) & 0x0100) ? RET_FLASH_TIMEOUT : RET_SUCC;
	}
}

/* Wait while reg0 reports the target running (bit 5); true if it stopped. */
static bool wait_target_stopped(uease *u, unsigned timeout_us)
{
	uint64_t deadline = now_us(u) + timeout_us;
	while (RR(0) & 0x20)
		if (now_us(u) >= deadline)
			return !(RR(0) & 0x20);
	return true;
}

static void flash_abort_cleanup(uease *u)
{
	DisableVPP(u);
	RW(0x67, RR(0x67) & ~1);
	if (u->opt.test_area_write)
		RW(0x68, RR(0x68) & ~2);
	RW(0x60, 0);
	RW(0x61, 0);
}

static void hex_lower(unsigned v, char *out)
{
	char tmp[8];
	int n = 0;
	do {
		unsigned d = v & 0xF;
		tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v >>= 4;
	} while (v);
	while (n)
		*out++ = tmp[--n];
	*out = 0;
}

void target_id_decode(struct target_id *id)
{
	const uint16_t *w = id->w;
	id->revision = w[0] & 0xF;
	id->model = w[0] >> 4;
	id->rom_read = w[1] & 0xF;
	id->rom_program = (w[1] >> 4) & 0xF;
	id->category = (w[1] >> 8) & 0xF;
	id->id_version = (w[1] >> 12) & 0xF;
	id->core_rev = w[2] & 0xFF;
	id->near_l = (w[2] >> 8) & 0xF;
	id->far_l = (w[2] >> 12) & 0xF;
	id->block_size_code = w[3] & 0xF;
	id->internal_clock = (w[3] >> 4) & 1;
	id->internal_vpp = (w[3] >> 5) & 1;
	id->memory_model = (w[3] >> 6) & 1;
	id->locked_init_disabled = (w[3] >> 7) & 1;
	id->flash_characteristics = (w[3] >> 4) & 3;
	id->rom_window_end = w[3] >> 8;
	id->far_h = w[4] & 0xF;
	id->near_h = (w[4] >> 4) & 0xF;
	id->sector_size = (w[4] >> 8) & 3;
	id->mask_option_size_code = (w[4] >> 10) & 7;
	id->test_area_size_code = (w[4] >> 13) & 7;
	id->copro_id = w[5] & 0xFF;
	id->extra_info = (w[5] >> 8) & 0xF;
	id->extra_flag = (w[5] >> 12) & 1;
}

/* ------------------------------------------------------------------------ */
/* Code flash                                                                */

static RETCODE TargetFlashWrite(uease *u, const void *buffer, uint32_t startAddr, uint32_t endAddr, int alignMode,
				uint16_t *writeCount)
{
	const uint8_t *buf = buffer;
	if (!normalize_align(alignMode, &startAddr, &endAddr))
		return RET_INVALID_PARAM;
	unsigned char flashCharacteristics = u->info.flash_characteristics;
	if (flashCharacteristics != 0) {
		RW(0x67, RR(0x67) | 1);
		sleep_us(u, 2000);
		if (!(flashCharacteristics & 2))
			EnableVPP(u);
	}
	if (u->opt.test_area_write)
		RW(0x68, RR(0x68) | 2);
	RW(0x60, 5);
	uint32_t a = startAddr & ~1u;
	flash_seek(u, a);
	while (a <= endAddr) {
		RW(0x65, buf_word(buf, startAddr, endAddr, a, 0xFFFF));
		RW(0x61, 4);
		RR(0x61);
		if (wait_flash_ready(u, u->opt.prog_timeout_us))
			return RET_FLASH_TIMEOUT;
		*writeCount += 2;
		flash_next(u, &a, endAddr);
	}
	if (u->opt.test_area_write)
		RW(0x68, RR(0x68) & ~2);
	if (flashCharacteristics != 0) {
		if (!(flashCharacteristics & 2))
			DisableVPP(u);
		RW(0x67, RR(0x67) & ~1);
	}
	if (u->opt.write_verify) {
		RW(0x60, 3);
		a = startAddr & ~1u;
		flash_seek(u, a);
		while (a <= endAddr) {
			RW(0x61, 1);
			uint16_t m = range_mask(startAddr, endAddr, a);
			if ((RR(0x66) ^ buf_word(buf, startAddr, endAddr, a, 0xFFFF)) & m)
				return RET_FLASH_VERIFY_FAILURE;
			flash_next(u, &a, endAddr);
		}
	}
	RW(0x60, 0);
	RW(0x61, 0);
	return RET_SUCC;
}

static RETCODE TargetFlashEraseCmd(uease *u, uint32_t addr, unsigned cmd)
{
	unsigned char flashCharacteristics = u->info.flash_characteristics;
	if (flashCharacteristics != 0) {
		RW(0x67, RR(0x67) | 1);
		sleep_us(u, 2000);
		if (!(flashCharacteristics & 2))
			EnableVPP(u);
	}
	if (u->opt.test_area_write)
		RW(0x68, RR(0x68) | 2);
	RW(0x60, 1);
	RW(0x63, (addr >> 16) & 0xFF);
	RW(0x64, addr & 0xFFFE);
	RW(0x61, cmd);
	RR(0x61);
	if (wait_flash_ready(u, u->opt.erase_timeout_us))
		return RET_FLASH_TIMEOUT;
	RW(0x60, 0);
	RW(0x61, 0);
	if (u->opt.test_area_write)
		RW(0x68, RR(0x68) & ~2);
	if (flashCharacteristics != 0) {
		if (!(flashCharacteristics & 2))
			DisableVPP(u);
		RW(0x67, RR(0x67) & ~1);
	}
	return RET_SUCC;
}

static RETCODE TargetFlashChipErase(uease *u) { return TargetFlashEraseCmd(u, 0, 6); }
static RETCODE TargetFlashBlockErase(uease *u, uint32_t addr) { return TargetFlashEraseCmd(u, addr, 5); }

static RETCODE TargetFlashRead(uease *u, void *buffer, uint32_t startAddr, uint32_t endAddr, int alignMode)
{
	uint8_t *buf = buffer;
	if (!normalize_align(alignMode, &startAddr, &endAddr))
		return RET_INVALID_PARAM;
	RW(0x60, 3);
	uint32_t a = startAddr & ~1u;
	flash_seek(u, a);
	while (a <= endAddr) {
		RW(0x61, 1);
		uint16_t w = RR(0x66);
		if (in_range(a, startAddr, endAddr))
			buf[a - startAddr] = (uint8_t)w;
		if (in_range(a + 1, startAddr, endAddr))
			buf[a + 1 - startAddr] = (uint8_t)(w >> 8);
		flash_next(u, &a, endAddr);
	}
	RW(0x60, 0);
	RW(0x61, 0);
	return RET_SUCC;
}

static RETCODE TargetFlashFill(uease *u, uint32_t blockStartAddr, uint32_t blockEndAddr, uint32_t fillStartAddr,
			       uint32_t fillEndAddr, int alignMode, uint16_t FillWord, uint8_t FillByte)
{
	if (!u->opt.test_area_write &&
	    blockEndAddr == u->info.test_area_addr + u->info.test_area_size - 1)
		blockEndAddr -= u->info.test_area_size;
	uint32_t startAddr = blockStartAddr;
	uint32_t endAddr = blockEndAddr;
	int bufStartAddr = 0;      /* bytes of the block kept before the fill range */
	int bufEndAddr = 0x4000;   /* start of the kept bytes after it, from the buffer end */
	if (fillStartAddr > blockStartAddr) {
		if (fillStartAddr - blockStartAddr > 0x4000)
			return RET_PARAM_TOO_LARGE;
		bufStartAddr = (int)(fillStartAddr - blockStartAddr);
		TargetFlashRead(u, u->fill_buf, blockStartAddr, fillStartAddr - 1, alignMode);
		startAddr = fillStartAddr;
	}
	if (fillEndAddr < blockEndAddr) {
		if (blockEndAddr - fillEndAddr > 0x4000)
			return RET_PARAM_TOO_LARGE;
		bufEndAddr = 0x4000 - (int)(blockEndAddr - fillEndAddr);
		if (bufEndAddr < bufStartAddr)
			return RET_PARAM_TOO_LARGE;
		TargetFlashRead(u, u->fill_buf + bufEndAddr, fillEndAddr + 1, blockEndAddr, alignMode);
		endAddr = fillEndAddr;
	}
	if (startAddr > endAddr)
		return RET_SUCC;
	RETCODE retcode = TargetFlashBlockErase(u, blockStartAddr);
	uint16_t writeCount = 0;
	if (retcode != RET_SUCC)
		goto abort;
	TurnOnBusyIndicator(u);
	if (bufStartAddr > 0) {
		retcode = TargetFlashWrite(u, u->fill_buf, blockStartAddr, fillStartAddr - 1, alignMode, &writeCount);
		if (retcode != RET_SUCC)
			goto abort;
	}
	if (bufEndAddr < 0x4000) {
		retcode = TargetFlashWrite(u, u->fill_buf + bufEndAddr, fillEndAddr + 1, blockEndAddr, alignMode,
					   &writeCount);
		if (retcode != RET_SUCC)
			goto abort;
	}
	if (alignMode == 1) {
		for (int i = 0; i < 0x4000; i += 2) {
			u->fill_buf[i] = (uint8_t)FillWord;
			u->fill_buf[i + 1] = (uint8_t)(FillWord >> 8);
		}
	} else {
		memset(u->fill_buf, FillByte, 0x4000);
	}
	for (uint32_t addr = blockStartAddr + 0x3FFF; addr < endAddr; addr += 0x4000) {
		retcode = TargetFlashWrite(u, u->fill_buf, startAddr, addr, alignMode, &writeCount);
		if (retcode != RET_SUCC)
			goto abort;
		startAddr = addr + 1;
	}
	retcode = TargetFlashWrite(u, u->fill_buf, startAddr, endAddr, alignMode, &writeCount);
	if (retcode != RET_SUCC) {
	abort:
		flash_abort_cleanup(u);
	}
	TurnOffBusyIndicator(u);
	return retcode;
}

/* ------------------------------------------------------------------------ */
/* Data flash                                                                */

static void TargetDataFlashWordWrite(uease *u, uint32_t a, uint16_t data)
{
	RW(0x60, 1);
	RW(0x63, (a >> 16) & 0xFF);
	RW(0x64, a & 0xFFFE);
	RW(0x65, data);
	RW(0x61, 4);
	RR(0x61);
}

static uint16_t TargetDataFlashWordRead(uease *u, uint32_t a)
{
	RW(0x60, 1);
	RW(0x63, (a >> 16) & 0xFF);
	RW(0x64, a & 0xFFFE);
	RW(0x61, 1);
	return RR(0x66);
}

static RETCODE TargetDataFlashWrite(uease *u, const void *buffer, uint32_t startAddr, uint32_t endAddr, int alignMode,
				    uint16_t *writeCount)
{
	const uint8_t *buf = buffer;
	if (!normalize_align(alignMode, &startAddr, &endAddr))
		return RET_INVALID_PARAM;
	for (uint32_t a = startAddr & ~1u; a <= endAddr; a += 2) {
		uint16_t m = range_mask(startAddr, endAddr, a);
		uint16_t data = buf_word(buf, startAddr, endAddr, a, 0xFFFF);
		if (m != 0xFFFF) /* partial word: keep the other byte */
			data = (uint16_t)((data & m) | (TargetDataFlashWordRead(u, a) & ~m));
		TargetDataFlashWordWrite(u, a, data);
		if (wait_flash_ready(u, u->opt.prog_timeout_us))
			return RET_FLASH_TIMEOUT;
		if (u->opt.write_verify && TargetDataFlashWordRead(u, a) != data)
			return RET_FLASH_VERIFY_FAILURE;
		*writeCount += 2;
	}
	RW(0x60, 0);
	RW(0x61, 0);
	return RET_SUCC;
}

static RETCODE TargetDataFlashFill(uease *u, uint32_t startAddr, uint32_t endAddr, int alignMode, uint16_t FillWord,
				   uint8_t FillByte)
{
	uint16_t FillData = alignMode == 1 ? FillWord : (uint16_t)(FillByte | (FillByte << 8));
	normalize_align(alignMode, &startAddr, &endAddr);
	for (uint32_t a = startAddr & ~1u; a <= endAddr; a += 2) {
		uint16_t m = range_mask(startAddr, endAddr, a);
		uint16_t data = FillData;
		if (m != 0xFFFF)
			data = (uint16_t)((data & m) | (TargetDataFlashWordRead(u, a) & ~m));
		TargetDataFlashWordWrite(u, a, data);
		if (wait_flash_ready(u, u->opt.prog_timeout_us))
			return RET_FLASH_TIMEOUT;
	}
	if (u->opt.write_verify) {
		RW(0x60, 3);
		uint32_t a = startAddr & ~1u;
		flash_seek(u, a);
		while (a <= endAddr) {
			RW(0x61, 1);
			if ((RR(0x66) ^ FillData) & range_mask(startAddr, endAddr, a))
				return RET_FLASH_VERIFY_FAILURE;
			flash_next(u, &a, endAddr);
		}
	}
	RW(0x60, 0);
	RW(0x61, 0);
	return RET_SUCC;
}

/* ------------------------------------------------------------------------ */
/* Data memory, through instructions executed by the halted CPU              */

static RETCODE TargetInstructionExec(uease *u)
{
	RW(0xC, 1);
	uint64_t deadline = now_us(u) + u->opt.exec_timeout_us;
	while (RR(0xC))
		if (now_us(u) >= deadline)
			return RR(0xC) ? RET_TIMEOUT : RET_SUCC;
	return RET_SUCC;
}

/* Byte count of [startAddr, endAddr] in the given mode; 0 for an empty range. */
static uint32_t span_bytes(int alignMode, uint32_t startAddr, uint32_t endAddr)
{
	if (alignMode == 1) {
		startAddr &= ~1u;
		endAddr |= 1u;
	}
	return endAddr < startAddr ? 0 : endAddr - startAddr + 1;
}

static RETCODE TargetDataMemoryWrite(uease *u, const void *buffer, uint32_t startAddr, uint32_t endAddr, int alignMode,
				     uint16_t *writeCount)
{
	const uint8_t *buf = buffer;
	unsigned short seg = u->data_model == DATA_MODEL_NEAR ? 0 : (startAddr >> 16) & 0xFF;
	unsigned short offset;
	uint32_t size = span_bytes(alignMode, startAddr, endAddr);
	if (!size)
		return alignMode == 1 || alignMode == 2 ? RET_SUCC : RET_INVALID_PARAM;
	switch (alignMode) {
	case 1:
		offset = startAddr & 0xFFFE;
		SAFE_EXEC_INSTRUCTION(0xF00C, offset);
		do {
			unsigned short data = (unsigned short)(buf[0] | (buf[1] << 8));
			if (!seg) {
				if (offset == 0xF000) {
					u->dsr_backup = data & 0xFF;
					SAFE_EXEC_INSTRUCTION(0xF00C, offset + 1);
					SAFE_EXEC_INSTRUCTION(data >> 8, 0x9051);
				} else if (offset == u->fcon_addr) {
					u->fcon_backup = data & 0xFF;
					SAFE_EXEC_INSTRUCTION(0xF00C, offset + 1);
					SAFE_EXEC_INSTRUCTION(data >> 8, 0x9051);
				} else if (offset + 1 == u->fcon_addr) {
					u->fcon_backup = data >> 8;
					SAFE_EXEC_INSTRUCTION(data & 0xFF, 0x9051);
					SAFE_EXEC_INSTRUCTION(0xF00C, offset + 2);
				} else {
					SAFE_EXEC_INSTRUCTION(data & 0xFF, 0x0100 | (data >> 8));
					SAFE_EXEC_INSTRUCTION(0xE300, 0x9053);
				}
			} else {
				SAFE_EXEC_INSTRUCTION(data & 0xFF, 0x0100 | (data >> 8));
				SAFE_EXEC_INSTRUCTION(0xE300 | seg, 0x9053);
			}
			buf += 2;
			*writeCount += 2;
			if (!(offset += 2))
				seg++;
		} while (size -= 2);
		return RET_SUCC;
	case 2:
		offset = startAddr & 0xFFFF;
		SAFE_EXEC_INSTRUCTION(0xF00C, offset);
		do {
			if (!seg && offset == 0xF000) {
				u->dsr_backup = *buf;
				SAFE_EXEC_INSTRUCTION(0xF00C, offset + 1);
			} else if (!seg && offset == u->fcon_addr) {
				u->fcon_backup = *buf;
				SAFE_EXEC_INSTRUCTION(0xF00C, offset + 1);
			} else {
				SAFE_EXEC_INSTRUCTION(*buf, 0xFE8F);
				SAFE_EXEC_INSTRUCTION(0xE300 | seg, 0x9051);
			}
			buf++;
			(*writeCount)++;
			if (!(++offset))
				seg++;
		} while (--size);
		return RET_SUCC;
	default:
		return RET_INVALID_PARAM;
	}
}

static RETCODE TargetDataMemoryRead(uease *u, void *buffer, uint32_t startAddr, uint32_t endAddr, int alignMode)
{
	uint8_t *buf = buffer;
	unsigned short seg = u->data_model == DATA_MODEL_NEAR ? 0 : (startAddr >> 16) & 0xFF;
	unsigned short offset;
	uint32_t size = span_bytes(alignMode, startAddr, endAddr);
	if (!size)
		return alignMode == 1 || alignMode == 2 ? RET_SUCC : RET_INVALID_PARAM;
	switch (alignMode) {
	case 1:
		offset = startAddr & 0xFFFE;
		SAFE_EXEC_INSTRUCTION(0xF00C, offset);
		RW(2, 0xE300 | seg);
		RW(3, 0x9052);
		do {
			if (TargetInstructionExec(u))
				return RET_TIMEOUT;
			unsigned short data = RR(4);
			if (!seg) {
				if (offset == 0xF000)
					data = (data & 0xFF00) | u->dsr_backup;
				else if (offset == u->fcon_addr)
					data = (data & 0xFF00) | u->fcon_backup;
				else if (offset + 1 == u->fcon_addr)
					data = (unsigned short)((data & 0xFF) | (u->fcon_backup << 8));
			}
			buf[0] = (uint8_t)data;
			buf[1] = (uint8_t)(data >> 8);
			buf += 2;
			if (!(offset += 2))
				RW(2, 0xE300 | (++seg));
		} while (size -= 2);
		return RET_SUCC;
	case 2:
		offset = startAddr & 0xFFFF;
		SAFE_EXEC_INSTRUCTION(0xF00C, offset);
		RW(2, 0xE300 | seg);
		RW(3, 0x9050);
		do {
			if (TargetInstructionExec(u))
				return RET_TIMEOUT;
			if (!seg && offset == 0xF000)
				*buf = u->dsr_backup;
			else if (!seg && offset == u->fcon_addr)
				*buf = u->fcon_backup;
			else
				*buf = (uint8_t)RR(4);
			buf++;
			if (!(++offset))
				RW(2, 0xE300 | (++seg));
		} while (--size);
		return RET_SUCC;
	default:
		return RET_INVALID_PARAM;
	}
}

static RETCODE TargetDataMemoryFill(uease *u, uint32_t startAddr, uint32_t endAddr, int alignMode, uint16_t FillWord,
				    uint8_t FillByte)
{
	unsigned short seg = u->data_model == DATA_MODEL_NEAR ? 0 : (startAddr >> 16) & 0xFF;
	unsigned short offset;
	uint32_t size = span_bytes(alignMode, startAddr, endAddr);
	if (!size)
		return alignMode == 1 || alignMode == 2 ? RET_SUCC : RET_INVALID_PARAM;
	switch (alignMode) {
	case 1:
		offset = startAddr & 0xFFFE;
		SAFE_EXEC_INSTRUCTION(0xF00C, offset);
		SAFE_EXEC_INSTRUCTION(FillWord & 0xFF, 0x0100 | (FillWord >> 8));
		RW(2, 0xE300 | seg);
		RW(3, 0x9053);
		do {
			if (TargetInstructionExec(u))
				return RET_TIMEOUT;
			if (!(offset += 2))
				RW(2, 0xE300 | (++seg));
		} while (size -= 2);
		return RET_SUCC;
	case 2:
		offset = startAddr & 0xFFFF;
		SAFE_EXEC_INSTRUCTION(0xF00C, offset);
		SAFE_EXEC_INSTRUCTION(FillByte, 0xFE8F);
		RW(2, 0xE300 | seg);
		RW(3, 0x9051);
		do {
			if (TargetInstructionExec(u))
				return RET_TIMEOUT;
			if (!(++offset))
				RW(2, 0xE300 | (++seg));
		} while (--size);
		return RET_SUCC;
	default:
		return RET_INVALID_PARAM;
	}
}

/* ------------------------------------------------------------------------ */
/* CPU control                                                               */

static RETCODE TargetBackupCPURegisters(uease *u)
{
	u->er0_backup = RR(4);
	u->ea_backup = RR(5);
	SAFE_EXEC_INSTRUCTION(0xA004, 0xFE8F);
	u->psw_backup = (uint8_t)RR(4);
	if (u->data_model == DATA_MODEL_FAR) {
		SAFE_EXEC_INSTRUCTION(0xF00C, 0xF000);
		SAFE_EXEC_INSTRUCTION(0xFE8F, 0x9030);
		u->dsr_backup = (uint8_t)RR(4);
	}
	SAFE_EXEC_INSTRUCTION(0xF00C, u->fcon_addr);
	SAFE_EXEC_INSTRUCTION(0xE300, 0x9030);
	u->fcon_backup = (uint8_t)RR(4);
	SAFE_EXEC_INSTRUCTION(u->l2hbit, 0xFE8F);
	SAFE_EXEC_INSTRUCTION(0xE300, 0x9031);
	SAFE_EXEC_INSTRUCTION(0xE300, 0x9031);
	sleep_us(u, 200);
	return RET_SUCC;
}

static RETCODE TargetSetELR(uease *u, uint32_t elr)
{
	SAFE_EXEC_INSTRUCTION(elr & 0xFF, 0x0100 | ((elr >> 8) & 0xFF));
	SAFE_EXEC_INSTRUCTION(0xA00D, 0xFE8F);
	SAFE_EXEC_INSTRUCTION((elr >> 16) & 0xFF, 0xA00F);
	return RET_SUCC;
}

static RETCODE TargetRaiseNMICE(uease *u)
{
	RETCODE retcode = RET_SUCC;
	u->target_available = true;
	if (!(RR(0) & 0x20))
		return retcode;
	unsigned short RegBackup = RR(0xD);
	RW(0xE, 0);
	RW(0xD, 8);
	wait_target_stopped(u, 2000000);
	if (!(RR(0xE) & 0xC))
		retcode = RET_ERROR;
	RW(0xD, RegBackup);
	RW(0xE, 0);
	return retcode;
}

static RETCODE TargetResumeEmulation(uease *u)
{
	SAFE_EXEC_INSTRUCTION(0xF00C, u->fcon_addr);
	SAFE_EXEC_INSTRUCTION(u->fcon_backup, 0xFE8F);
	SAFE_EXEC_INSTRUCTION(0xE300, 0x9031);
	if (u->data_model == DATA_MODEL_FAR) {
		SAFE_EXEC_INSTRUCTION(0xF00C, 0xF000);
		SAFE_EXEC_INSTRUCTION(u->dsr_backup, 0x9031);
	}
	SAFE_EXEC_INSTRUCTION(0xF00C, u->ea_backup);
	SAFE_EXEC_INSTRUCTION(u->psw_backup, 0xA00C);
	SAFE_EXEC_INSTRUCTION(u->er0_backup & 0xFF, 0x0100 | (u->er0_backup >> 8));
	SAFE_EXEC_INSTRUCTION(0xFE7F, 0xFE8F);
	return RET_SUCC;
}

static RETCODE TargetResetAndBreak(uease *u)
{
	RETCODE retcode = TargetRaiseNMICE(u);
	if (retcode != RET_SUCC)
		return retcode;
	unsigned short Reg0DBackup = RR(0xD);
	unsigned short Reg10Backup = RR(0x10);
	unsigned short Reg11Backup = RR(0x11);
	/* Break on the reset vector: put its target into PC breakpoint 0. */
	RW(0x60, 1);
	RW(0x63, 0);
	RW(0x64, 2);
	RW(0x61, 1);
	RW(0x10, RR(0x66));
	RW(0x11, 0);
	RW(0xD, 2);
	RW(0, 1);
	if (!(RR(0) & 1))
		return RET_ERROR;
	sleep_us(u, 200);
	RW(0xE, 0);
	RW(0, 0);
	bool stopped = wait_target_stopped(u, 2000000);
	if (!(RR(0xE) & 2))
		retcode = RET_RESET_FAILURE;
	if (!stopped) {
		RW(0xE, 0);
		RW(0xD, 8);
		wait_target_stopped(u, 2000000);
		if (!(RR(0xE) & 0xC))
			retcode = RET_ERROR;
		else
			retcode = RET_RESET_FAILURE;
	}
	RW(0xE, 0);
	RW(0x10, Reg10Backup);
	RW(0x11, Reg11Backup);
	RW(0xD, Reg0DBackup);
	return retcode;
}

static unsigned short TargetGetNMICESource(uease *u)
{
	unsigned short NMICESource = 0;
	if (u->nmice_flag) {
		unsigned int ELR3 = ((RR(0xB) & 0xF000u) << 4) | RR(0xA);
		unsigned int BP1_addr = ((RR(0x11) & 0x00F0u) << 12) | RR(0x12);
		if (u->nmice_flag & 2)
			NMICESource |= (u->nmice_control & 0x20) && ELR3 == BP1_addr ? 2 : 4;
		if (u->nmice_flag & 0xC)
			NMICESource |= (u->nmice_control & 4) ? 0x40 : 0x80;
		if (u->nmice_flag & 0x10)
			NMICESource |= 8;
	}
	return NMICESource;
}

static void TargetFixConnection(uease *u)
{
	RW(0, 0);
	RW(0, 0);
	RW(0, 0);
	RW(0, 0);
	RR(0);
}

static void TargetInputPassword(uease *u, int size)
{
	for (int i = size - 1; i >= 0; i--)
		RW(PasswordRegList[i], u->password_buf[i]);
}

static void TargetHardwareReset(uease *u)
{
	sleep_us(u, 30);
	ssio_hw_reset(u->link, u->opt.hw_reset_ms);
}

/* ------------------------------------------------------------------------ */
/* State checks shared by the command handlers                               */

/* Commands that need a connected, halted target. */
static RETCODE require_available(uease *u)
{
	switch (u->state) {
	case STATE_ILLEGAL_VDD: return RET_ILLEGAL_VDD;
	case STATE_DEVICE_IDLE: return RET_TARGET_NOT_CONNECTED;
	case STATE_TARGET_IDLE: return u->target_available ? RET_SUCC : RET_BUSY;
	case STATE_BUSY: return RET_BUSY;
	default: return RET_ERROR;
	}
}

/* Commands that need a connected target, running or not. */
static RETCODE require_connected(uease *u)
{
	switch (u->state) {
	case STATE_ILLEGAL_VDD: return RET_ILLEGAL_VDD;
	case STATE_DEVICE_IDLE: return RET_TARGET_NOT_CONNECTED;
	case STATE_TARGET_IDLE:
	case STATE_BUSY: return RET_SUCC;
	default: return RET_ERROR;
	}
}

/* Commands that need the TARGET_IDLE state. */
static RETCODE require_idle(uease *u)
{
	switch (u->state) {
	case STATE_ILLEGAL_VDD: return RET_ILLEGAL_VDD;
	case STATE_DEVICE_IDLE: return RET_TARGET_NOT_CONNECTED;
	case STATE_TARGET_IDLE: return RET_SUCC;
	case STATE_BUSY: return RET_BUSY;
	default: return RET_ERROR;
	}
}

static RETCODE rsp_ok(uease *u)
{
	put_be16(u->rsp, RET_SUCC);
	u->rsp_size = 2;
	return RET_SUCC;
}

static RETCODE resume_target(uease *u)
{
	u->target_available = false;
	SetGlobalState(u, STATE_BUSY);
	TurnOnBusyIndicator(u);
	if (TargetResumeEmulation(u) != RET_SUCC) {
		u->target_available = true;
		SetGlobalState(u, STATE_DEVICE_IDLE);
		return RET_TIMEOUT;
	}
	return rsp_ok(u);
}

/* ------------------------------------------------------------------------ */
/* Command handlers                                                          */

static RETCODE Cmd0100_StartEmulation(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	const uint8_t *P = PAYLOAD;
	unsigned int PCBPAddr = be32(P + 2);
	unsigned int RAMBPAddr = be32(P + 8);
	unsigned int RAMBPAddrMask = be32(P + 12);
	unsigned short RAMBPCmpData = (unsigned short)((P[28] << 8) | P[16]);
	unsigned short RAMBPCmpDataMask = (unsigned short)((P[29] << 8) | P[17]);
	if (PCBPAddr > 0xFFFFF || RAMBPAddr > 0xFFFFFF || RAMBPAddrMask > 0xFFFFFF)
		return RET_ADDR_OUT_OF_RANGE;
	unsigned short NMICEControlSetup = RR(0xD) & 0xFFCF;
	if (P[59] & 1) {
		NMICEControlSetup |= 0x20;
		RW(0x12, PCBPAddr);
		RW(0x11, (RR(0x11) & 0xFF0F) | ((PCBPAddr >> 12) & 0x00F0));
		RW(0x15, be16(P + 6) - 1);
	}
	if (P[59] & 2) {
		NMICEControlSetup |= 0x10;
		RW(0x18, RAMBPAddr);
		RW(0x19, ((RAMBPAddr >> 16) & 0xFF) | ((RAMBPAddrMask >> 8) & 0xFF00));
		RW(0x1A, RAMBPAddrMask);
		RW(0x1B, RAMBPCmpData);
		RW(0x1C, RAMBPCmpDataMask);
		unsigned short RAMBPControl = (unsigned short)((P[58] == 6 ? 0x10 : 0) |
							       (RAMBPCmpDataMask ? 8 : 0) |
							       (P[18] ? 4 : 0) |
							       ((P[19] + 1) & 3));
		RW(0x1D, RAMBPControl);
		RW(0x1E, be16(P + 56) - 1);
	}
	RW(0xD, NMICEControlSetup);
	RW(0xE, 0);
	u->emulation_time = 1;
	return resume_target(u);
}

static RETCODE Cmd0120_StepInto(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	RW(0xD, 4);
	RW(0xE, 0);
	return resume_target(u);
}

static RETCODE Cmd0122_StepOver(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	if (!(u->info_state & 1))
		return RET_TARGET_INFO_ERROR;
	unsigned short pc = RR(0xA);
	unsigned char csr = (unsigned char)(RR(0xB) >> 12);
	RW(0x60, 1);
	RW(0x63, csr);
	RW(0x64, pc);
	RW(0x61, 1);
	unsigned short insn = RR(0x66);
	if ((insn & 0xF00F) == 0xF001) { /* BL Cadr: 2-word call */
		RW(0x10, pc + 4);
		RW(0x11, (RR(0x11) & 0xFFF0) | csr);
		RW(0xD, 2);
	} else if ((insn & 0xF00F) == 0xF003 || (insn & 0xFFC0) == 0xE500) { /* BL ERn / SWI */
		RW(0x10, pc + 2);
		RW(0x11, (RR(0x11) & 0xFFF0) | csr);
		RW(0xD, 2);
	} else {
		RW(0xD, 4);
	}
	RW(0xE, 0);
	return resume_target(u);
}

static RETCODE Cmd0300_SetPCBreakpoint(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	if (!(u->info_state & 2))
		return RET_TARGET_INFO_ERROR;
	const uint8_t *P = PAYLOAD;
	unsigned short BreakpointNum = be16(P + 2);
	if (BreakpointNum > u->info.breakpoint_num) {
		BreakpointNum = u->info.breakpoint_num;
		put_be16(u->rsp, RET_TOO_MANY_HW_BREAKPOINTS);
	} else {
		put_be16(u->rsp, RET_SUCC);
	}
	put_be16(u->rsp + 2, BreakpointNum);
	u->rsp_size = 4;
	unsigned short NMICEControlSetup = RR(0xD) & 0x3C;
	unsigned short BreakpointCSR = 0;
	unsigned int BreakpointAddr;
	switch (BreakpointNum) {
	default:
		BreakpointAddr = be32(P + 12);
		if (BreakpointAddr > 0xFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		RW(0x14, BreakpointAddr);
		BreakpointCSR |= (BreakpointAddr >> 4) & 0xF000;
		NMICEControlSetup |= 0x80;
		put_be16(u->rsp + 8, 0xFEFF);
		u->rsp_size += 2;
		/* fall through */
	case 2:
		BreakpointAddr = be32(P + 8);
		if (BreakpointAddr > 0xFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		RW(0x13, BreakpointAddr);
		BreakpointCSR |= (BreakpointAddr >> 8) & 0x0F00;
		NMICEControlSetup |= 0x40;
		put_be16(u->rsp + 6, 0xFEFF);
		u->rsp_size += 2;
		/* fall through */
	case 1:
	case 0:
		BreakpointAddr = be32(P + 4);
		if (BreakpointAddr > 0xFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		RW(0x10, BreakpointAddr);
		BreakpointCSR |= (BreakpointAddr >> 16) & 0xF;
		NMICEControlSetup |= 2;
		put_be16(u->rsp + 4, 0xFEFF);
		u->rsp_size += 2;
	}
	RW(0x11, BreakpointCSR);
	RW(0xD, NMICEControlSetup);
	return RET_SUCC;
}

static RETCODE Cmd0302_ClearPCBreakpoint(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	const uint8_t *P = PAYLOAD;
	unsigned short requestNum = be16(P + 2);
	unsigned short BreakpointCSR = RR(0x11);
	unsigned int BPAddr0 = RR(0x10) | ((BreakpointCSR & 0xFu) << 16);
	unsigned int BPAddr1 = RR(0x13) | ((BreakpointCSR & 0x0F00u) << 8);
	unsigned int BPAddr2 = RR(0x14) | ((BreakpointCSR & 0xF000u) << 4);
	for (unsigned short i = 0; i < requestNum; i++) {
		if (i >= 3)
			return RET_TOO_MANY_HW_BREAKPOINTS;
		unsigned int BreakpointAddr = be32(P + 6 * i + 4);
		if (BreakpointAddr > 0xFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		BreakpointAddr &= 0xFFFFE;
		if (BreakpointAddr == BPAddr0)
			RW(0xD, RR(0xD) & 0xFD);
		else if (BreakpointAddr == BPAddr1)
			RW(0xD, RR(0xD) & 0xBF);
		else if (BreakpointAddr == BPAddr2)
			RW(0xD, RR(0xD) & 0x7F);
	}
	return rsp_ok(u);
}

static RETCODE Cmd0500_MemoryWrite(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	const uint8_t *P = PAYLOAD;
	RETCODE retcode = RET_SUCC;
	RESOURCE_NUMBER resNum = be16(P + 2);
	unsigned int startAddr = be32(P + 4);
	int alignMode = P[8];
	unsigned short size = be16(P + 9);
	unsigned int endAddr;
	switch (alignMode) {
	case 1:
		startAddr &= ~1u;
		endAddr = startAddr + 2u * size - 1;
		break;
	case 2:
		endAddr = startAddr + size - 1;
		break;
	default:
		return RET_INVALID_PARAM;
	}
	if (endAddr - startAddr + 1 > UEASE_WRITE_MAX && size)
		return RET_PARAM_TOO_LARGE;
	const uint8_t *data = P + 11;
	unsigned short writeCount = 0;
	switch ((unsigned)resNum) {
	case RES_CODE_FLASH_NEAR:
		if (endAddr > 0xFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		goto code_flash_write;
	case RES_CODE_FLASH_FAR:
		if (startAddr < 0x10000 || endAddr > 0xFFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
	code_flash_write:
		if (startAddr < 0x100000) {
			TurnOnBusyIndicator(u);
			retcode = TargetFlashWrite(u, data, startAddr, endAddr, alignMode, &writeCount);
			if (retcode != RET_SUCC)
				flash_abort_cleanup(u);
			TurnOffBusyIndicator(u);
		} else {
			retcode = TargetDataMemoryWrite(u, data, startAddr, endAddr, alignMode, &writeCount);
		}
		break;
	case RES_DATA_FLASH_NEAR:
		if (endAddr > 0xFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		goto data_flash_write;
	case RES_DATA_FLASH_FAR:
		if (startAddr < 0x10000 || endAddr > 0xFFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
	data_flash_write:
		TurnOnBusyIndicator(u);
		retcode = TargetDataFlashWrite(u, data, startAddr, endAddr, alignMode, &writeCount);
		if (retcode != RET_SUCC) {
			RW(0x60, 0);
			RW(0x61, 0);
		}
		TurnOffBusyIndicator(u);
		break;
	case RES_DATA_MEMORY:
		if (endAddr > 0xFFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		retcode = TargetDataMemoryWrite(u, data, startAddr, endAddr, alignMode, &writeCount);
		break;
	default:
		return RET_INVALID_RES_NUMBER;
	}
	if (!retcode)
		rsp_ok(u);
	return retcode;
}

static RETCODE Cmd0504_GetMemFillState(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	put_be16(u->rsp, u->mem_fill_retcode);
	u->mem_fill_retcode = RET_SUCC;
	u->rsp[2] = u->mem_fill_available;
	u->rsp_size = 3;
	return RET_SUCC;
}

static RETCODE Cmd0506_SyncMemFillState(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	u->mem_fill_available = true;
	if (u->mem_fill_retcode != RET_SUCC) {
		/* sic: the original encodes the error code in one byte here */
		u->rsp[0] = (uint8_t)u->mem_fill_retcode;
		put_be32(u->rsp + 1, u->mem_fill_end_addr);
	} else {
		put_be16(u->rsp, RET_SUCC);
		put_be32(u->rsp + 2, u->mem_fill_end_addr);
	}
	u->rsp_size = 6;
	return RET_SUCC;
}

static RETCODE Cmd0502_MemoryFill(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	const uint8_t *P = PAYLOAD;
	RETCODE retcode = RET_SUCC;
	RESOURCE_NUMBER resNum = be16(P + 2);
	unsigned int startAddr = be32(P + 4);
	unsigned int endAddr = be32(P + 8);
	int alignMode = be16(P + 12);
	unsigned short FillWord = 0;
	unsigned char FillByte = 0;
	if (endAddr < startAddr)
		return RET_ADDR_OUT_OF_RANGE;
	switch (alignMode) {
	case 1:
		FillWord = be16(P + 14);
		break;
	case 2:
		FillByte = P[14];
		break;
	default:
		return RET_INVALID_PARAM;
	}
	uint32_t blockStartAddr, blockEndAddr;
	const code_block *blocks = u->info.blocks;
	switch ((unsigned)resNum) {
	case RES_CODE_FLASH_NEAR:
		if (endAddr > 0xFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		goto code_flash_fill;
	case RES_CODE_FLASH_FAR:
		if (startAddr < 0x10000 || endAddr > 0xFFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
	code_flash_fill: {
		rsp_ok(u);
		u->mem_fill_retcode = RET_SUCC;
		u->mem_fill_available = false;
		if (!blocks[0].end)
			return RET_TARGET_INFO_ERROR;
		int firstBlockIdx = 0;
		while (blocks[firstBlockIdx].start > startAddr || blocks[firstBlockIdx].end < startAddr) {
			firstBlockIdx++;
			if (firstBlockIdx >= UEASE_MAX_BLOCKS || !blocks[firstBlockIdx].end)
				return RET_ADDR_OUT_OF_RANGE;
		}
		int lastBlockIdx = 0;
		while (blocks[lastBlockIdx].start > endAddr || blocks[lastBlockIdx].end < endAddr) {
			lastBlockIdx++;
			if (lastBlockIdx >= UEASE_MAX_BLOCKS || !blocks[lastBlockIdx].end)
				return RET_ADDR_OUT_OF_RANGE;
		}
		int blockIdx = firstBlockIdx;
		blockStartAddr = blocks[blockIdx].start;
		do {
			blockEndAddr = blocks[blockIdx].end;
			retcode = TargetFlashFill(u, blockStartAddr, blockEndAddr, startAddr, endAddr, alignMode, FillWord,
						  FillByte);
			if (retcode != RET_SUCC) {
				u->mem_fill_available = true;
				u->mem_fill_retcode = retcode;
				return RET_SUCC;
			}
			if (++blockIdx >= UEASE_MAX_BLOCKS)
				return RET_TARGET_INFO_ERROR;
			blockStartAddr = blocks[blockIdx].start;
			if (!blockStartAddr)
				blockStartAddr = blockEndAddr + 1;
		} while (blockEndAddr < blocks[lastBlockIdx].end);
		u->mem_fill_available = true;
		u->mem_fill_end_addr = blockEndAddr;
		return RET_SUCC;
	}
	case RES_DATA_FLASH_NEAR:
		if (endAddr > 0xFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		goto data_flash_fill;
	case RES_DATA_FLASH_FAR:
		if (startAddr < 0x10000 || endAddr > 0xFFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
	data_flash_fill:
		rsp_ok(u);
		u->mem_fill_retcode = RET_SUCC;
		blockStartAddr = startAddr;
		do {
			blockEndAddr = endAddr > blockStartAddr + 0xFF ? blockStartAddr + 0xFF : endAddr;
			TurnOnBusyIndicator(u);
			retcode = TargetDataFlashFill(u, blockStartAddr, blockEndAddr, alignMode, FillWord, FillByte);
			if (retcode != RET_SUCC) {
				RW(0x60, 0);
				RW(0x61, 0);
				TurnOffBusyIndicator(u);
				u->mem_fill_end_addr = alignMode == 1 ? (uint32_t)-2 : (uint32_t)-1;
				u->mem_fill_retcode = retcode;
				return RET_SUCC;
			}
			TurnOffBusyIndicator(u);
			blockStartAddr = blockEndAddr + 1;
		} while (blockEndAddr < endAddr);
		u->mem_fill_end_addr = blockEndAddr;
		return RET_SUCC;
	case RES_DATA_MEMORY:
		if (endAddr > 0xFFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		rsp_ok(u);
		u->mem_fill_retcode = RET_SUCC;
		blockStartAddr = startAddr;
		do {
			blockEndAddr = endAddr > blockStartAddr + 0xFF ? blockStartAddr + 0xFF : endAddr;
			retcode = TargetDataMemoryFill(u, blockStartAddr, blockEndAddr, alignMode, FillWord, FillByte);
			if (retcode != RET_SUCC) {
				u->mem_fill_end_addr = alignMode == 1 ? (uint32_t)-2 : (uint32_t)-1;
				u->mem_fill_retcode = retcode;
				return RET_SUCC;
			}
			blockStartAddr = blockEndAddr + 1;
		} while (blockEndAddr < endAddr);
		u->mem_fill_end_addr = blockEndAddr;
		return RET_SUCC;
	default:
		return RET_INVALID_RES_NUMBER;
	}
}

static RETCODE flash_read_or_abort(uease *u, void *buf, uint32_t start, uint32_t end, int align)
{
	RETCODE retcode = TargetFlashRead(u, buf, start, end, align);
	if (retcode != RET_SUCC) {
		RW(0x60, 0);
		RW(0x61, 0);
	}
	return retcode;
}

static RETCODE Cmd0510_MemoryRead(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	if (!(u->info_state & 1))
		return RET_TARGET_INFO_ERROR;
	const uint8_t *P = PAYLOAD;
	RETCODE retcode;
	RESOURCE_NUMBER resNum = be16(P + 2);
	unsigned int startAddr = be32(P + 4);
	unsigned int size = be16(P + 8);
	int alignMode = P[10];
	if (alignMode == 1) {
		startAddr &= ~1u;
		size <<= 1;
	} else if (alignMode != 2) {
		return RET_INVALID_PARAM;
	}
	if (size > UEASE_READ_MAX)
		return RET_PARAM_TOO_LARGE;
	unsigned int endAddr = startAddr + size - 1;
	put_be16(u->rsp, RET_SUCC);
	put_be16(u->rsp + 2, size);
	u->rsp_size = 4 + size;
	uint8_t *out = u->rsp + 4;
	unsigned int winStart = u->info.rom_window_start, winEnd = u->info.rom_window_end;
	switch ((unsigned)resNum) {
	case RES_CODE_FLASH_NEAR:
		if (endAddr > 0xFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		goto code_flash_read;
	case RES_CODE_FLASH_FAR:
		if (startAddr < 0x10000 || endAddr > 0xFFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
	code_flash_read:
		if (startAddr < 0x100000)
			return flash_read_or_abort(u, out, startAddr, endAddr, alignMode);
		return TargetDataMemoryRead(u, out, startAddr, endAddr, alignMode);
	case RES_DATA_FLASH_NEAR:
		if (endAddr > 0xFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		goto data_flash_read;
	case RES_DATA_FLASH_FAR:
		if (startAddr < 0x10000 || endAddr > 0xFFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
	data_flash_read:
		return flash_read_or_abort(u, out, startAddr, endAddr, alignMode);
	case RES_DATA_MEMORY:
		if (endAddr > 0xFFFFFF)
			return RET_ADDR_OUT_OF_RANGE;
		/* The ROM window of the data space maps code flash; read that part
		 * from the flash directly. */
		if (!u->info.rom_read_enabled || startAddr > winEnd || endAddr < winStart)
			return TargetDataMemoryRead(u, out, startAddr, endAddr, alignMode);
		if (startAddr >= winStart) {
			if (endAddr <= winEnd)
				return flash_read_or_abort(u, out, startAddr, endAddr, alignMode);
			retcode = flash_read_or_abort(u, out, startAddr, winEnd, alignMode);
			if (retcode != RET_SUCC)
				return retcode;
			return TargetDataMemoryRead(u, out + (winEnd - startAddr + 1), winEnd + 1, endAddr, alignMode);
		}
		retcode = TargetDataMemoryRead(u, out, startAddr, winStart - 1, alignMode);
		if (retcode != RET_SUCC)
			return retcode;
		if (endAddr <= winEnd)
			return flash_read_or_abort(u, out + (winStart - startAddr), winStart, endAddr, alignMode);
		retcode = flash_read_or_abort(u, out + (winStart - startAddr), winStart, winEnd, alignMode);
		if (retcode != RET_SUCC)
			return retcode;
		return TargetDataMemoryRead(u, out + (winEnd - startAddr + 1), winEnd + 1, endAddr, alignMode);
	default:
		return RET_INVALID_RES_NUMBER;
	}
}

static RETCODE Cmd0530_SetPC(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	unsigned int pc = be32(PAYLOAD + 2);
	if (pc > 0xFFFFF)
		return RET_ADDR_OUT_OF_RANGE;
	if (TargetSetELR(u, pc) != RET_SUCC)
		return RET_TIMEOUT;
	return rsp_ok(u);
}

static RETCODE Cmd0532_GetPC(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	unsigned int pc = ((RR(0xB) & 0xF000u) << 4) | RR(0xA);
	put_be16(u->rsp, RET_SUCC);
	put_be32(u->rsp + 2, pc);
	u->rsp_size = 6;
	return RET_SUCC;
}

static RETCODE Cmd0540_SetCPURegister(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	const uint8_t *P = PAYLOAD;
	unsigned short requestNum = be16(P + 2);
	if (!requestNum || requestNum > 50)
		return RET_PARAM_TOO_LARGE;
	for (unsigned short i = 0; i < requestNum; i++) {
		unsigned resNum = be16(P + i * 6 + 4);
		unsigned int value = be32(P + i * 6 + 6);
		if (resNum == RES_R0) {
			u->er0_backup = (uint16_t)((u->er0_backup & 0xFF00) | (value & 0xFF));
		} else if (resNum == RES_R1) {
			u->er0_backup = (uint16_t)((u->er0_backup & 0xFF) | (value << 8));
		} else if (resNum >= RES_R2 && resNum <= RES_R15) {
			SAFE_EXEC_INSTRUCTION(((resNum << 8) | (value & 0xFF)) & 0xFFFF, 0xFE8F);
		} else if (resNum >= RES_LR && resNum <= RES_ELR3) {
			SAFE_EXEC_INSTRUCTION(resNum - RES_LR, 0xA00B);
			SAFE_EXEC_INSTRUCTION(value & 0xFF, 0x0100 | ((value >> 8) & 0xFF));
			SAFE_EXEC_INSTRUCTION(0xA00D, 0xFE8F);
			SAFE_EXEC_INSTRUCTION(0x0003, 0xA00B);
		} else if (resNum >= RES_CSR && resNum <= RES_ECSR3) {
			SAFE_EXEC_INSTRUCTION((resNum - RES_LCSR) & 3, 0xA00B);
			SAFE_EXEC_INSTRUCTION(value & 0xF, 0xA00F);
			SAFE_EXEC_INSTRUCTION(0x0003, 0xA00B);
		} else if (resNum == RES_DSR) {
			u->dsr_backup = (uint8_t)value;
		} else if (resNum == RES_EA) {
			u->ea_backup = (uint16_t)value;
		} else if (resNum == RES_SP) {
			SAFE_EXEC_INSTRUCTION(value & 0xFF, 0x0100 | ((value >> 8) & 0xFF));
			SAFE_EXEC_INSTRUCTION(0xA10A, 0xFE8F);
		} else if (resNum == RES_PSW) {
			u->psw_backup = (uint8_t)value;
		} else if (resNum >= RES_EPSW1 && resNum <= RES_EPSW3) {
			SAFE_EXEC_INSTRUCTION(resNum - RES_EPSW1 + 1, 0xA00B);
			SAFE_EXEC_INSTRUCTION(value & 0xFF, 0xA00C);
			SAFE_EXEC_INSTRUCTION(0x0003, 0xA00B);
		} else if (resNum >= RES_PSW_C && resNum <= RES_PSW_HC) {
			unsigned char bitmask = (unsigned char)(0x80 >> (resNum - RES_PSW_C));
			if (value & 1)
				u->psw_backup |= bitmask;
			else
				u->psw_backup &= (uint8_t)~bitmask;
		} else if (resNum == RES_PSW_ELEVEL) {
			u->psw_backup = (uint8_t)((u->psw_backup & 0xFC) | (value & 3));
		} else if (resNum >= RES_EPSW1_C && resNum <= RES_EPSW3_ELEVEL) {
			unsigned idx;
			if (resNum <= RES_EPSW1_ELEVEL) {
				SAFE_EXEC_INSTRUCTION(0x0001, 0xA00B);
				idx = resNum - RES_EPSW1_C;
			} else if (resNum <= RES_EPSW2_ELEVEL) {
				SAFE_EXEC_INSTRUCTION(0x0002, 0xA00B);
				idx = resNum - RES_EPSW2_C;
			} else {
				SAFE_EXEC_INSTRUCTION(0x0003, 0xA00B);
				idx = resNum - RES_EPSW3_C;
			}
			SAFE_EXEC_INSTRUCTION(0xA004, 0xFE8F);
			unsigned char epsw = (unsigned char)RR(4);
			if (idx == 6) {
				epsw = (unsigned char)((epsw & 0xFC) | (value & 3));
			} else {
				unsigned char bitmask = (unsigned char)(0x80 >> idx);
				if (value & 1)
					epsw |= bitmask;
				else
					epsw &= (unsigned char)~bitmask;
			}
			SAFE_EXEC_INSTRUCTION(epsw, 0xA00C);
			SAFE_EXEC_INSTRUCTION(0x0003, 0xA00B);
		} else if (resNum >= RES_CR0 && resNum <= RES_CR15) {
			SAFE_EXEC_INSTRUCTION(value & 0xFF, (0xA00E | (resNum << 8)) & 0xFFFF);
		} else {
			return RET_INVALID_RES_NUMBER;
		}
	}
	return rsp_ok(u);
}

static RETCODE Cmd0542_GetCPURegister(uease *u)
{
	RETCODE rc = require_available(u);
	if (rc)
		return rc;
	const uint8_t *P = PAYLOAD;
	unsigned int requestNum = be16(P + 2);
	if (!requestNum || requestNum > 50)
		return RET_PARAM_TOO_LARGE;
	for (unsigned short i = 0; i < requestNum; i++) {
		unsigned resNum = be16(P + i * 2 + 4);
		unsigned int value;
		if (resNum == RES_R0) {
			value = u->er0_backup & 0xFF;
		} else if (resNum == RES_R1) {
			value = u->er0_backup >> 8;
		} else if (resNum >= RES_R2 && resNum <= RES_R15) {
			SAFE_EXEC_INSTRUCTION(0x8000 | (resNum & 0xF) << 4, 0xFE8F);
			value = RR(4) & 0xFF;
		} else if (resNum >= RES_LR && resNum <= RES_ELR3) {
			value = RR(7 + resNum - RES_LR);
		} else if (resNum >= RES_CSR && resNum <= RES_ECSR3) {
			value = (RR(0xB) >> (((resNum - RES_LCSR) & 3) << 2)) & 0xF;
		} else if (resNum == RES_DSR) {
			value = u->dsr_backup;
		} else if (resNum == RES_EA) {
			value = u->ea_backup;
		} else if (resNum == RES_SP) {
			SAFE_EXEC_INSTRUCTION(0xA01A, 0xFE8F);
			value = RR(4);
		} else if (resNum == RES_PSW) {
			value = u->psw_backup;
		} else if (resNum >= RES_EPSW1 && resNum <= RES_EPSW3) {
			SAFE_EXEC_INSTRUCTION(resNum - RES_EPSW1 + 1, 0xA00B);
			SAFE_EXEC_INSTRUCTION(0xA004, 0xFE8F);
			value = RR(4) & 0xFF;
			SAFE_EXEC_INSTRUCTION(0x0003, 0xA00B);
		} else if (resNum >= RES_PSW_C && resNum <= RES_PSW_HC) {
			unsigned char bitmask = (unsigned char)(0x80 >> (resNum - RES_PSW_C));
			value = (u->psw_backup & bitmask) ? 1 : 0;
		} else if (resNum == RES_PSW_ELEVEL) {
			value = u->psw_backup & 3;
		} else if (resNum >= RES_EPSW1_C && resNum <= RES_EPSW3_ELEVEL) {
			unsigned idx;
			if (resNum <= RES_EPSW1_ELEVEL) {
				SAFE_EXEC_INSTRUCTION(0x0001, 0xA00B);
				idx = resNum - RES_EPSW1_C;
			} else if (resNum <= RES_EPSW2_ELEVEL) {
				SAFE_EXEC_INSTRUCTION(0x0002, 0xA00B);
				idx = resNum - RES_EPSW2_C;
			} else {
				SAFE_EXEC_INSTRUCTION(0x0003, 0xA00B);
				idx = resNum - RES_EPSW3_C;
			}
			SAFE_EXEC_INSTRUCTION(0xA004, 0xFE8F);
			unsigned char epsw = (unsigned char)RR(4);
			if (idx == 6)
				value = epsw & 3;
			else
				value = (epsw & (0x80 >> idx)) ? 1 : 0;
			SAFE_EXEC_INSTRUCTION(0x0003, 0xA00B);
		} else if (resNum >= RES_CR0 && resNum <= RES_CR15) {
			SAFE_EXEC_INSTRUCTION(0xA006 | ((resNum & 0xF) << 4), 0xFE8F);
			value = RR(4) & 0xFF;
		} else {
			return RET_INVALID_RES_NUMBER;
		}
		put_be16(u->rsp + i * 6 + 4, resNum);
		put_be32(u->rsp + i * 6 + 6, value);
	}
	put_be16(u->rsp, RET_SUCC);
	put_be16(u->rsp + 2, requestNum);
	u->rsp_size = requestNum * 6 + 4;
	return RET_SUCC;
}

static RETCODE Cmd0700_ResetAndBreak(uease *u)
{
	RETCODE retcode = require_available(u);
	if (retcode)
		return retcode;
	if ((retcode = TargetResetAndBreak(u)))
		return retcode;
	if ((retcode = TargetBackupCPURegisters(u)))
		return retcode;
	TurnOffBusyIndicator(u);
	u->nmice_flag = 0;
	u->emulation_time = 0;
	return rsp_ok(u);
}

static RETCODE Cmd1210_InitializeFlash(uease *u)
{
	RETCODE retcode = require_idle(u);
	if (retcode)
		return retcode;
	if (!(u->info_state & 1))
		return RET_TARGET_INFO_ERROR;
	if (!(RR(0x48) && u->info.locked_flash_init_disabled)) {
		retcode = TargetFlashChipErase(u);
		if (retcode != RET_SUCC) {
			flash_abort_cleanup(u);
			return retcode;
		}
		if (u->opt.fill_mask_option_on_init && u->info.mask_option_size) {
			uint8_t MOBuffer[0x800];
			uint16_t writeCount = 0;
			uint16_t n = u->info.mask_option_size > sizeof(MOBuffer) ? sizeof(MOBuffer) : u->info.mask_option_size;
			memset(MOBuffer, 0xFF, n);
			retcode = TargetFlashWrite(u, MOBuffer, u->info.mask_option_addr,
						   u->info.mask_option_addr + n - 1, 2, &writeCount);
			if (retcode != RET_SUCC) {
				flash_abort_cleanup(u);
				return retcode;
			}
		}
	}
	return rsp_ok(u);
}

static RETCODE Cmd1212_FlashBlockErase(uease *u)
{
	RETCODE retcode = require_idle(u);
	if (retcode)
		return retcode;
	if (!(u->info_state & 1))
		return RET_TARGET_INFO_ERROR;
	unsigned int addr = be32(PAYLOAD + 2);
	int blockIdx = 0;
	while (blockIdx < UEASE_MAX_BLOCKS && u->info.blocks[blockIdx].end) {
		if (u->info.blocks[blockIdx].start <= addr && u->info.blocks[blockIdx].end >= addr)
			break;
		blockIdx++;
	}
	if (blockIdx >= UEASE_MAX_BLOCKS || !u->info.blocks[blockIdx].end)
		return RET_ADDR_OUT_OF_RANGE;
	addr = u->info.blocks[blockIdx].start;
	retcode = TargetFlashBlockErase(u, addr);
	if (retcode != RET_SUCC) {
		flash_abort_cleanup(u);
		return retcode;
	}
	put_be16(u->rsp, RET_SUCC);
	u->rsp[2] = u->info.flash_pwd_addr >= addr && u->info.flash_pwd_addr <= u->info.blocks[blockIdx].end;
	u->rsp_size = 3;
	return RET_SUCC;
}

static RETCODE Cmd1230_InputPassword(uease *u)
{
	RETCODE retcode = require_idle(u);
	if (retcode)
		return retcode;
	if (u->password_input_cnt < u->opt.password_input_max) {
		const uint8_t *P = PAYLOAD;
		uint32_t psize = RX_PAYLOAD_SIZE;
		if (psize > UEASE_MAX_PAYLOAD)
			psize = UEASE_MAX_PAYLOAD;
		int bufSize = psize >= 2 ? (int)((psize - 2) & ~1u) : 0;
		if (bufSize > UEASE_MAX_PAYLOAD - 4)
			bufSize = UEASE_MAX_PAYLOAD - 4;
		if (bufSize == 2) {
			RW(0x44, be16(P + 2));
		} else if (bufSize) {
			u->password_buf[0] = be16(P + bufSize - 2);
			u->password_buf[1] = be16(P + bufSize);
			for (int i = 2, j = bufSize - 4; i < 10 && j; i++, j -= 2)
				u->password_buf[i] = be16(P + j);
			if (bufSize > 20)
				bufSize = 20;
			TargetInputPassword(u, bufSize >> 1);
		}
		u->password_input_cnt |= 0x8000;
	}
	return rsp_ok(u);
}

static RETCODE Cmd1232_SyncLockState(uease *u)
{
	RETCODE retcode = require_idle(u);
	if (retcode)
		return retcode;
	unsigned short lockState = RR(0x48);
	if (lockState) {
		if (u->password_input_cnt & 0x8000) {
			u->password_input_cnt = (u->password_input_cnt & 0x7FFF) + 1;
			if (u->password_input_cnt >= 0xF)
				u->password_input_cnt = 0xF;
		}
	} else {
		u->password_input_cnt = 0;
		if (TargetBackupCPURegisters(u))
			return RET_TIMEOUT;
	}
	put_be16(u->rsp, RET_SUCC);
	put_be16(u->rsp + 2, lockState);
	u->rsp_size = 4;
	return RET_SUCC;
}

static RETCODE Cmd0140_RaiseNMICE(uease *u)
{
	switch (u->state) {
	case STATE_ILLEGAL_VDD: return RET_ILLEGAL_VDD;
	case STATE_DEVICE_IDLE: return RET_TARGET_NOT_CONNECTED;
	case STATE_TARGET_IDLE: return RET_NOT_BUSY;
	case STATE_BUSY:
		RW(0xD, RR(0xD) | 8);
		return rsp_ok(u);
	default: return RET_ERROR;
	}
}

/* Common part of the two state synchronisation commands. */
static RETCODE sync_halt(uease *u, bool check_bp_insn)
{
	if (u->target_available)
		return RET_SUCC;
	u->nmice_flag = RR(0xE) & 0x1E;
	u->nmice_control = RR(0xD) & 0xFE;
	if (!(RR(0) & 0x20)) {
		SetGlobalState(u, STATE_TARGET_IDLE);
		u->target_available = true;
		if (check_bp_insn) {
			/* Stopped on a software break instruction (BRK = 0xFEFF)? */
			unsigned short pc = RR(0xA);
			unsigned char csr = (unsigned char)(RR(0xB) >> 12);
			RW(0x60, 1);
			RW(0x63, csr);
			RW(0x64, pc);
			RW(0x61, 1);
			if (RR(0x66) == 0xFEFF)
				u->nmice_flag |= 2;
		}
		RW(0xD, 0);
		if (TargetBackupCPURegisters(u))
			return RET_TIMEOUT;
	}
	return RET_SUCC;
}

static RETCODE Cmd0150_SyncTargetState(uease *u)
{
	switch (u->state) {
	case STATE_ILLEGAL_VDD:
		return RET_ILLEGAL_VDD;
	case STATE_DEVICE_IDLE:
		u->target_reset_flag = false;
		return RET_TARGET_NOT_CONNECTED;
	case STATE_TARGET_IDLE:
	case STATE_BUSY: {
		u->target_reset_flag = false;
		if (sync_halt(u, true))
			return RET_TIMEOUT;
		if (u->target_available)
			TurnOffBusyIndicator(u);
		put_be16(u->rsp, RET_SUCC);
		u->rsp[2] = u->target_available;
		put_be32(u->rsp + 3, 0);
		put_be32(u->rsp + 7, 0);
		put_be32(u->rsp + 11, TargetGetNMICESource(u));
		put_be32(u->rsp + 15, u->emulation_time);
		if (u->nmice_control & 0x20)
			put_be16(u->rsp + 19, (uint16_t)(RR(0x15) - RR(0x16) + 1));
		else
			put_be16(u->rsp + 19, 0);
		if (u->nmice_flag & 0x10)
			put_be16(u->rsp + 21, (uint16_t)(RR(0x1E) - RR(0x1F) + 1));
		else
			put_be16(u->rsp + 21, 0);
		u->rsp_size = 23;
		return RET_SUCC;
	}
	default:
		return RET_ERROR;
	}
}

static RETCODE Cmd0152_SyncEmulationState(uease *u)
{
	RETCODE rc = require_connected(u);
	if (rc)
		return rc;
	if (sync_halt(u, false))
		return RET_TIMEOUT;
	if (u->target_available)
		TurnOffBusyIndicator(u);
	put_be16(u->rsp, RET_SUCC);
	u->rsp[2] = u->target_available;
	put_be32(u->rsp + 3, 0);
	put_be32(u->rsp + 7, 0);
	put_be32(u->rsp + 11, TargetGetNMICESource(u));
	put_be32(u->rsp + 15, 0);
	u->rsp_size = 19;
	return RET_SUCC;
}

static RETCODE Cmd0320_GetNMICESource(uease *u)
{
	RETCODE rc = require_connected(u);
	if (rc)
		return rc;
	unsigned short NMICESource = TargetGetNMICESource(u);
	put_be16(u->rsp, RET_SUCC);
	put_be16(u->rsp + 2, 0xFEFF);
	put_be16(u->rsp + 4, NMICESource);
	u->rsp_size = 6;
	return RET_SUCC;
}

static RETCODE Cmd0A00_GetInfo(uease *u)
{
	unsigned resNum = be16(PAYLOAD + 2);
	char *s = (char *)u->rsp + 3;
	if (resNum == RES_ERROR) {
		/* The real uEASE blinks its POWER LED here. */
		put_be16(u->rsp, RET_SUCC);
		u->rsp[2] = 0;
		u->rsp_size = 3;
		return RET_SUCC;
	}
	RETCODE rc = require_connected(u);
	if (rc)
		return rc;
	switch (resNum) {
	case RES_ICE_TYPE:
		strcpy(s, ice_type);
		break;
	case RES_TRG_NAME:
		memcpy(s, u->info.name, sizeof(u->info.name));
		s[sizeof(u->info.name) - 1] = 0;
		break;
	case RES_FIRMWARE_VERSION:
		strcpy(s, firmware_version);
		break;
	case RES_HARDWARE_VERSION:
		s[0] = '0';
		s[1] = (char)(hardware_version + '1');
		s[2] = 0;
		break;
	case RES_OCD_ID: {
		unsigned char OCDId_L = (u->ocd_id >> 8) & 0xF;
		unsigned char OCDId_H = (unsigned char)(u->ocd_id >> 12);
		s[0] = (char)(OCDId_H >= 0xA ? OCDId_H + 'A' - 10 : OCDId_H + '0');
		s[1] = (char)(OCDId_L >= 0xA ? OCDId_L + 'A' - 10 : OCDId_L + '0');
		s[2] = 0;
		break;
	}
	default:
		return RET_INVALID_RES_NUMBER;
	}
	put_be16(u->rsp, RET_SUCC);
	size_t length = strlen(s);
	u->rsp[2] = (uint8_t)length;
	u->rsp_size = (uint32_t)length + 3;
	return RET_SUCC;
}

static RETCODE Cmd0A01_SetDataModel(uease *u)
{
	RETCODE rc = require_connected(u);
	if (rc)
		return rc;
	u->data_model = PAYLOAD[2] ? DATA_MODEL_FAR : DATA_MODEL_NEAR;
	u->dsr_addr = be32(PAYLOAD + 3);
	if (u->dsr_addr >= 0x10000)
		return RET_ADDR_OUT_OF_RANGE;
	return rsp_ok(u);
}

static void read_id_words(uease *u, int n)
{
	for (int i = 0; i < 4; i++)
		u->id.w[i] = RR(0x40 + i);
	for (int i = 4; i < n; i++)
		u->id.w[i] = RR(0x50 + i - 4);
	for (int i = 0; i < 3; i++) {
		if (!memcmp(u->id.w, TargetIDToFix[i], sizeof(TargetIDToFix[i]))) {
			u->id.w[3] = 0x3F18;
			break;
		}
	}
	target_id_decode(&u->id);
}

static void derive_layout(uease *u)
{
	target_info *ti = &u->info;
	ti->test_area_addr = ti->block_size * ti->block_num_near - ti->test_area_size;
	ti->mask_option_addr = ti->test_area_addr - ti->mask_option_size;
	ti->flash_pwd_addr = ti->test_area_addr - 0x10;
	unsigned n = ti->block_num_far < UEASE_MAX_BLOCKS ? ti->block_num_far : UEASE_MAX_BLOCKS;
	for (unsigned i = 0; i < UEASE_MAX_BLOCKS; i++) {
		ti->blocks[i].start = i < n ? ti->block_size * i : 0;
		ti->blocks[i].end = i < n ? ti->block_size * (i + 1) - 1 : 0;
	}
}

static RETCODE Cmd0A03_ParseOldTargetID(uease *u)
{
	RETCODE rc = require_connected(u);
	if (rc)
		return rc;
	read_id_words(u, 4);
	const struct target_id *id = &u->id;
	target_info *ti = &u->info;
	unsigned category = (id->w[1] >> 8) & 0x7F;
	int ModelNamePtr;
	switch (category) {
	case 0: strcpy(ti->name, "610"); ModelNamePtr = 3; break;
	case 1: strcpy(ti->name, "22"); ModelNamePtr = 2; break;
	case 2: strcpy(ti->name, "7"); ModelNamePtr = 1; break;
	case 3: strcpy(ti->name, "8"); ModelNamePtr = 1; break;
	case 4: strcpy(ti->name, "6"); ModelNamePtr = 1; break;
	case 5: strcpy(ti->name, "615"); ModelNamePtr = 3; break;
	default: return RET_UNSUPPORTED_TARGET;
	}
	hex_lower((id->w[0] & 0xF) ? id->w[0] : (unsigned)(id->w[0] >> 4), ti->name + ModelNamePtr);
	ti->rom_window_end = (uint16_t)((id->rom_window_end << 8) | 0xFF);
	ti->locked_flash_init_disabled = id->locked_init_disabled;
	ti->memory_model = id->memory_model;
	ti->flash_characteristics = (uint8_t)id->flash_characteristics;
	ti->block_size = id->block_size_code << 11;
	ti->block_num_near = (uint16_t)id->near_l;
	ti->block_num_far = (uint16_t)id->far_l;
	ti->core_rev = (uint8_t)id->core_rev;
	ti->rom_read_enabled = id->rom_read != 0;
	ti->mask_option_size = 0x200;
	ti->test_area_size = 0x200;
	if (category == 2)
		ti->block_num_far |= (uint16_t)(RR(0x50) << 4);
	derive_layout(u);
	if (category == 0 && id->w[0] == 0xF)
		u->fcon_addr = 0xF00A;
	else
		u->fcon_addr = 0xF003;
	u->l2hbit = 3;
	u->h2lbit = 3;
	u->info_state |= 1;
	put_be16(u->rsp, RET_SUCC);
	put_be16(u->rsp + 2, id->w[3]);
	put_be16(u->rsp + 4, id->w[2]);
	put_be16(u->rsp + 6, id->w[1]);
	put_be16(u->rsp + 8, id->w[0]);
	u->rsp_size = 10;
	return RET_SUCC;
}

static RETCODE Cmd0A04_SetTargetInfo(uease *u)
{
	RETCODE rc = require_connected(u);
	if (rc)
		return rc;
	const uint8_t *P = PAYLOAD;
	u->info.rom_window_start = be16(P + 2);
	u->info.rom_window_end = be16(P + 4);
	u->info.flash_pwd_addr = be32(P + 6);
	u->info.breakpoint_num = P[10];
	u->info_state |= 2;
	return rsp_ok(u);
}

/* 4-bit or 3-bit signed shift count applied to base. */
static uint32_t signed_shift(uint32_t base, unsigned code, unsigned bits)
{
	unsigned sign = 1u << (bits - 1), mask = (1u << bits) - 1;
	return (code & sign) ? base >> ((0u - code) & mask) : base << code;
}

static RETCODE Cmd0A05_ParseNewTargetID(uease *u)
{
	RETCODE rc = require_connected(u);
	if (rc)
		return rc;
	read_id_words(u, 8);
	const struct target_id *id = &u->id;
	target_info *ti = &u->info;
	if (id->id_version & 4) {
		ti->block_size = signed_shift(0x800, id->block_size_code, 4);
		ti->mask_option_size = (uint16_t)(signed_shift(0x200, id->mask_option_size_code, 3) & 0xFFF);
		ti->test_area_size = (uint16_t)(signed_shift(0x200, id->test_area_size_code, 3) & 0xFFF);
		ti->block_num_near = (uint16_t)(id->near_l | (id->near_h << 4));
		ti->block_num_far = (uint16_t)(id->far_l | (id->far_h << 4));
	} else {
		ti->block_size = id->block_size_code << 11;
		ti->block_num_near = (uint16_t)id->near_l;
		ti->block_num_far = (uint16_t)id->far_l;
		ti->mask_option_size = 0x200;
		ti->test_area_size = 0x200;
	}
	derive_layout(u);
	ti->rom_window_end = (uint16_t)((id->rom_window_end << 8) | 0xFF);
	ti->rom_read_enabled = id->rom_read != 0;
	ti->core_rev = (uint8_t)id->core_rev;
	ti->flash_characteristics = (uint8_t)id->flash_characteristics;
	ti->memory_model = id->memory_model;
	ti->locked_flash_init_disabled = id->locked_init_disabled;
	u->fcon_addr = 0xF003;
	u->l2hbit = 3;
	u->h2lbit = 3;
	u->info_state |= 1;
	put_be16(u->rsp, RET_SUCC);
	for (int i = 0; i < 8; i++)
		put_be16(u->rsp + 2 + 2 * i, id->w[7 - i]);
	u->rsp_size = 18;
	return RET_SUCC;
}

static void connected_defaults(uease *u)
{
	u->fcon_addr = 0xF003;
	u->l2hbit = 3;
	u->h2lbit = 3;
	memset(u->password_buf, 0xFF, sizeof(u->password_buf));
	TargetInputPassword(u, 10);
}

static RETCODE Cmd00FD_InitConnection(uease *u)
{
	RETCODE retcode = RET_SUCC;
	switch (u->state) {
	case STATE_ILLEGAL_VDD:
		if (u->conn != TRG_NOT_CONNECTED) {
			retcode = RET_ILLEGAL_VDD;
			break;
		}
		/* fall through */
	case STATE_DEVICE_IDLE:
		if (u->conn != TRG_CONNECTED)
			u->conn = TRG_CONNECTION_INIT;
		u->ocd_id = RR(0) & 0xFF80;
		if (u->ocd_id != 0x480) {
			RW(0, 0xAAFE);
			u->ocd_id = RR(0) & 0xFF80;
		}
		if (u->ocd_id == 0x480) {
			u->conn = TRG_CONNECTED;
			retcode = RET_SUCC;
			if (u->target_reset_flag) {
				RW(0, 1);
				RR(0);
				sleep_us(u, 200);
				RW(0, 0);
				u->target_reset_flag = false;
				RW(0xD, 8);
				if (!wait_target_stopped(u, 2000000))
					retcode = RET_ERROR;
				RW(0xD, 0);
			} else {
				retcode = TargetRaiseNMICE(u);
			}
			if (retcode != RET_SUCC) {
				u->rsp[2] = 1;
				SetGlobalState(u, STATE_CONNECTION_ERROR);
			} else {
				u->rsp[2] = 3;
				SetGlobalState(u, STATE_TARGET_IDLE);
				connected_defaults(u);
			}
		} else {
			u->rsp[2] = 0;
			SetGlobalState(u, STATE_CONNECTION_ERROR);
		}
		put_be16(u->rsp, 0);
		u->rsp_size = 3;
		break;
	case STATE_TARGET_IDLE:
	case STATE_BUSY:
		put_be16(u->rsp, 0);
		u->rsp[2] = 3;
		u->rsp_size = 3;
		retcode = RET_SUCC;
		break;
	default:
		retcode = RET_ERROR;
		break;
	}
	return retcode;
}

static RETCODE Cmd0706_ResetConnection(uease *u)
{
	RETCODE retcode = RET_SUCC;
	unsigned mode = PAYLOAD[2];
	switch (u->state) {
	case STATE_ILLEGAL_VDD:
		retcode = RET_ILLEGAL_VDD;
		break;
	case STATE_DEVICE_IDLE:
		retcode = (RETCODE)STATE_DEVICE_IDLE; /* sic */
		if (mode == 1)
			return retcode;
		break;
	case STATE_CONNECTION_ERROR:
	case STATE_TARGET_IDLE:
	case STATE_BUSY:
		if (u->conn == TRG_CONNECTED)
			RW(0, RR(0) & 0xFFF7);
		TargetHardwareReset(u);
		sleep_us(u, 300000);
		break;
	default:
		return RET_ERROR;
	}
	(void)retcode;
	switch (mode) {
	case 0:
		SetGlobalState(u, STATE_DEVICE_IDLE);
		u->target_reset_flag = true;
		u->conn = TRG_NOT_CONNECTED;
		memset(&u->info, 0, sizeof(u->info));
		put_be16(u->rsp, RET_TARGET_NOT_CONNECTED);
		u->rsp[2] = 0;
		u->rsp_size = 3;
		return RET_SUCC;
	case 1:
		RW(0, 0xAAFE);
		u->ocd_id = RR(0) & 0xFF80;
		if (u->ocd_id != 0x480) {
			SetGlobalState(u, STATE_CONNECTION_ERROR);
			return RET_CONNECTION_ERROR;
		}
		u->conn = TRG_CONNECTED;
		memset(u->password_buf, 0xFF, sizeof(u->password_buf));
		TargetInputPassword(u, 10);
		RW(0, 1);
		RR(0);
		sleep_us(u, 200);
		RW(0, 0);
		if (RR(0x48))
			retcode = TargetRaiseNMICE(u);
		else
			retcode = TargetResetAndBreak(u);
		if (retcode != RET_SUCC) {
			SetGlobalState(u, STATE_CONNECTION_ERROR);
			return retcode == RET_RESET_FAILURE ? retcode : RET_TIMEOUT;
		}
		SetGlobalState(u, STATE_TARGET_IDLE);
		put_be16(u->rsp, 0);
		u->rsp[2] = 3;
		u->rsp_size = 3;
		return retcode;
	case 2:
		put_be16(u->rsp, RET_TARGET_NOT_CONNECTED);
		u->rsp[2] = 0;
		u->rsp_size = 3;
		u->reboot_requested = true;
		return RET_SUCC;
	default:
		return RET_PARAM_TOO_LARGE;
	}
}

static RETCODE Cmd0708_UninitConnection(uease *u)
{
	switch (PAYLOAD[2]) {
	case 0:
		switch (u->state) {
		case STATE_ILLEGAL_VDD:
			return RET_ILLEGAL_VDD;
		case STATE_TARGET_IDLE:
			return RET_TRG_NOT_IN_EMULATION;
		case STATE_DEVICE_IDLE:
		case STATE_BUSY:
			RW(0xD, 0);
			RW(0xF, 0x5555);
			break;
		default:
			return RET_ERROR;
		}
		break;
	case 1:
		switch (u->state) {
		case STATE_TARGET_IDLE:
		case STATE_BUSY:
			if (u->info.rom_read_enabled && u->info.mask_option_size) {
				uint8_t PasswordLoDword[4];
				TargetFlashRead(u, PasswordLoDword, u->info.flash_pwd_addr, u->info.flash_pwd_addr + 3, 1);
				unsigned w0 = PasswordLoDword[0] | (PasswordLoDword[1] << 8);
				unsigned w1 = PasswordLoDword[2] | (PasswordLoDword[3] << 8);
				RW(0x44, w0 ? 0 : 0xFFFF);
				RW(0x45, w1);
			}
			break;
		case STATE_ILLEGAL_VDD:
		case STATE_DEVICE_IDLE:
		case STATE_CONNECTION_ERROR:
			break;
		default:
			return RET_ERROR;
		}
		break;
	default:
		return RET_PARAM_TOO_LARGE;
	}
	SetGlobalState(u, STATE_DEVICE_IDLE);
	u->conn = TRG_NOT_CONNECTED;
	memset(&u->info, 0, sizeof(u->info));
	put_be16(u->rsp, RET_TARGET_NOT_CONNECTED);
	u->rsp_size = 2;
	return RET_SUCC;
}

/* Not supported */
static RETCODE Cmd1400_UpdateFirmware(uease *u)
{
	switch (u->state) {
	case STATE_ILLEGAL_VDD:
	case STATE_DEVICE_IDLE:
	case STATE_CONNECTION_ERROR:
	case STATE_TARGET_IDLE:
		return RET_ISP_VERIFY_FAILURE;
	case STATE_BUSY:
		return RET_BUSY;
	default:
		return RET_ERROR;
	}
}

static RETCODE CmdFFFF_InvalidCommand(uease *u)
{
	switch (u->state) {
	case STATE_ILLEGAL_VDD:
	case STATE_CONNECTION_ERROR:
	case STATE_TARGET_IDLE:
	case STATE_BUSY:
		return RET_INVALID_COMMAND;
	case STATE_DEVICE_IDLE:
		return RET_TARGET_NOT_CONNECTED;
	default:
		return RET_ERROR;
	}
}

/* ------------------------------------------------------------------------ */
/* Dispatcher                                                                */

typedef struct {
	unsigned short CmdId;
	RETCODE (*CmdHandler)(uease *u);
	const char *name;
} uEASECommand;

static const uEASECommand CmdList[] = {
	{ 0x0100, Cmd0100_StartEmulation, "StartEmulation" },
	{ 0x0120, Cmd0120_StepInto, "StepInto" },
	{ 0x0122, Cmd0122_StepOver, "StepOver" },
	{ 0x0300, Cmd0300_SetPCBreakpoint, "SetPCBreakpoint" },
	{ 0x0302, Cmd0302_ClearPCBreakpoint, "ClearPCBreakpoint" },
	{ 0x0500, Cmd0500_MemoryWrite, "MemoryWrite" },
	{ 0x0502, Cmd0502_MemoryFill, "MemoryFill" },
	{ 0x0504, Cmd0504_GetMemFillState, "GetMemFillState" },
	{ 0x0506, Cmd0506_SyncMemFillState, "SyncMemFillState" },
	{ 0x0510, Cmd0510_MemoryRead, "MemoryRead" },
	{ 0x0530, Cmd0530_SetPC, "SetPC" },
	{ 0x0532, Cmd0532_GetPC, "GetPC" },
	{ 0x0540, Cmd0540_SetCPURegister, "SetCPURegister" },
	{ 0x0542, Cmd0542_GetCPURegister, "GetCPURegister" },
	{ 0x0700, Cmd0700_ResetAndBreak, "ResetAndBreak" },
	{ 0x1210, Cmd1210_InitializeFlash, "InitializeFlash" },
	{ 0x1212, Cmd1212_FlashBlockErase, "FlashBlockErase" },
	{ 0x1230, Cmd1230_InputPassword, "InputPassword" },
	{ 0x1232, Cmd1232_SyncLockState, "SyncLockState" },
	{ 0x0140, Cmd0140_RaiseNMICE, "RaiseNMICE" },
	{ 0x0150, Cmd0150_SyncTargetState, "SyncTargetState" },
	{ 0x0152, Cmd0152_SyncEmulationState, "SyncEmulationState" },
	{ 0x0320, Cmd0320_GetNMICESource, "GetNMICESource" },
	{ 0x0A00, Cmd0A00_GetInfo, "GetInfo" },
	{ 0x0A01, Cmd0A01_SetDataModel, "SetDataModel" },
	{ 0x0A03, Cmd0A03_ParseOldTargetID, "ParseOldTargetID" },
	{ 0x0A04, Cmd0A04_SetTargetInfo, "SetTargetInfo" },
	{ 0x0A05, Cmd0A05_ParseNewTargetID, "ParseNewTargetID" },
	{ 0x0706, Cmd0706_ResetConnection, "ResetConnection" },
	{ 0x00FD, Cmd00FD_InitConnection, "InitConnection" },
	{ 0x0708, Cmd0708_UninitConnection, "UninitConnection" },
	{ 0x1400, Cmd1400_UpdateFirmware, "UpdateFirmware" },
	{ 0xFFFF, CmdFFFF_InvalidCommand, "InvalidCommand" },
};

const char *uease_cmd_name(unsigned cmd)
{
	size_t i = 0;
	while (CmdList[i].CmdId != 0xFFFF && CmdList[i].CmdId != cmd)
		i++;
	return CmdList[i].name;
}

const char *uease_ret_name(unsigned ret)
{
	switch (ret) {
	case RET_SUCC: return "success";
	case RET_TARGET_NOT_CONNECTED: return "target not connected";
	case STATE_DEVICE_IDLE: return "device idle";
	case RET_INVALID_PARAM: return "invalid parameter";
	case RET_ADDR_OUT_OF_RANGE: return "address out of range";
	case RET_INVALID_RES_NUMBER: return "invalid resource number";
	case RET_PARAM_TOO_LARGE: return "parameter too large";
	case RET_TOO_MANY_HW_BREAKPOINTS: return "too many hardware breakpoints";
	case RET_FLASH_VERIFY_FAILURE: return "flash verify failure";
	case RET_BUSY: return "busy";
	case RET_NOT_BUSY: return "not busy";
	case RET_TIMEOUT: return "timeout";
	case RET_RESET_FAILURE: return "reset failure";
	case RET_FLASH_TIMEOUT: return "flash timeout";
	case RET_ERROR: return "error";
	case RET_ILLEGAL_FLASH_VDD: return "illegal flash VDD";
	case RET_CONNECTION_ERROR: return "connection error";
	case RET_ILLEGAL_VPP: return "illegal VPP";
	case RET_ILLEGAL_VDD: return "illegal VDD";
	case RET_TARGET_INFO_ERROR: return "target info error";
	case RET_TRG_NOT_IN_EMULATION: return "target not in emulation";
	case RET_UNSUPPORTED_TARGET: return "unsupported target";
	case RET_ISP_VERIFY_FAILURE: return "ISP verify failure";
	case RET_INVALID_COMMAND: return "invalid command";
	default: return "unknown";
	}
}

static RETCODE parseReceivePacket(uease *u)
{
	if (le32(u->rx) == UEASE_MAGIC_CMD && u->rx[4] == 1 && !memcmp(u->rx + 6, "\0\0\0\0\0\1", 6))
		u->pending_id = u->rx[5];
	unsigned cmdId = be16(PAYLOAD);
	size_t idx = 0;
	while (CmdList[idx].CmdId != 0xFFFF && CmdList[idx].CmdId != cmdId)
		idx++;
	if (u->conn == TRG_CONNECTED && (RR(0) & 0xFF80) != 0x480) {
		TargetFixConnection(u);
		if ((RR(0) & 0xFF80) != 0x480)
			return RET_ERROR;
	}
	return CmdList[idx].CmdHandler(u);
}

size_t uease_handle_packet(uease *u, const uint8_t *pkt, size_t len, uint8_t *tx)
{
	if (len > sizeof(u->rx))
		len = sizeof(u->rx);
	memcpy(u->rx, pkt, len);
	RETCODE rc = parseReceivePacket(u);
	uint32_t size;
	if (rc != RET_SUCC) {
		put_be16(u->rsp, rc);
		size = 2;
	} else {
		size = u->rsp_size > UEASE_RSP_MAX ? UEASE_RSP_MAX : u->rsp_size;
	}
	if (u->verbose)
		fprintf(stderr, "uease: %04X %-18s -> %04X (%s), %u bytes\n", be16(PAYLOAD),
			uease_cmd_name(be16(PAYLOAD)), rc, uease_ret_name(rc), (unsigned)size);
	put_le32(tx, UEASE_MAGIC_RSP);
	tx[4] = 1;
	tx[5] = u->pending_id;
	memcpy(tx + 6, "\0\0\0\0\0\1", 6);
	put_le32(tx + 12, size);
	memcpy(tx + UEASE_HDR_SIZE, u->rsp, size);
	return UEASE_HDR_SIZE + size;
}

/* ------------------------------------------------------------------------ */
/* Life cycle                                                                */

void uease_default_options(struct uease_options *o)
{
	o->test_area_write = true;
	o->write_verify = true;
	o->fill_mask_option_on_init = true;
	o->password_input_max = 3;
	o->prog_timeout_us = 1024; /* SysTick reload 0x400 at 1 MHz */
	o->erase_timeout_us = 200000;
	o->exec_timeout_us = 2000000;
	o->hw_reset_ms = 100;
}

void uease_init(uease *u, ssio_link *link, const struct uease_options *opt)
{
	int verbose = u->verbose;
	memset(u, 0, sizeof(*u));
	u->verbose = verbose;
	u->link = link;
	if (opt)
		u->opt = *opt;
	else
		uease_default_options(&u->opt);
	SetGlobalState(u, STATE_DEVICE_IDLE);
	u->conn = TRG_NOT_CONNECTED;
	u->mem_fill_retcode = RET_SUCC;
	u->target_available = true;
	u->mem_fill_available = true;
	u->fcon_addr = 0xF003;
	u->l2hbit = u->h2lbit = 3;
}

void uease_bus_reset(uease *u)
{
	SetGlobalState(u, STATE_DEVICE_IDLE);
	u->password_input_cnt = 0;
	memset(&u->info, 0, sizeof(u->info));
	u->conn = TRG_NOT_CONNECTED;
	memset(u->rx, 0, sizeof(u->rx));
}

void uease_reboot(uease *u)
{
	struct uease_options opt = u->opt;
	uease_init(u, u->link, &opt);
}

void uease_poll(uease *u)
{
	if (u->state != STATE_BUSY || u->conn != TRG_CONNECTED)
		return;
	uint64_t now = now_us(u);
	uint64_t ticks = (now - u->tick_last_us) / UEASE_TICK_US;
	if (!ticks)
		return;
	u->tick_last_us += ticks * UEASE_TICK_US;
	if (u->target_running)
		u->emulation_time += (uint32_t)ticks;
	unsigned short OCDState = RR(0);
	if ((OCDState & 0xFF80) != 0x480) {
		TargetFixConnection(u);
		OCDState = RR(0);
	}
	u->target_running = (OCDState >> 5) & 1;
}
