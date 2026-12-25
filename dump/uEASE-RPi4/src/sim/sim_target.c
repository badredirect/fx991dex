#include "sim_target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/*
 * Simulated targets.
 *
 * ml610411: old-style 4-word ID (and one of the IDs the firmware patches),
 *           16 KiB flash in one block, needs flash clock enable and external VPP.
 * newid128k: new-style 8-word ID (IdVersion bit 2), 2 KiB blocks, 64 blocks,
 *           128 KiB flash, internal VPP.
 */
const struct sim_model sim_models[] = {
	{
		.name = "ml610411",
		.id = { 0x4110, 0x0011, 0x1131, 0x1F18, 0, 0, 0, 0 },
		.code_size = 0x4000, .block_size = 0x4000,
		.test_area = 0x3E00, .test_size = 0x200,
		.needs_clock = true, .needs_vpp = true,
		.rom_window_end = 0x3FFF,
	},
	{
		.name = "newid128k",
		.id = { 0x1701, 0x4111, 0x0031, 0x7F70, 0x0024, 0, 0, 0 },
		.code_size = 0x20000, .block_size = 0x800,
		.test_area = 0xFE00, .test_size = 0x200,
		.needs_clock = true, .needs_vpp = false,
		.rom_window_end = 0x7FFF,
	},
	{ 0 }
};

const struct sim_model *sim_model_find(const char *name)
{
	for (const struct sim_model *m = sim_models; m->name; m++)
		if (!strcmp(m->name, name))
			return m;
	return NULL;
}

static const uint8_t pwd_reg_list[10] = { 0x45, 0x44, 0x46, 0x47, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F };

sim_target *sim_target_new(const struct sim_model *m)
{
	sim_target *t = calloc(1, sizeof(*t));
	if (!t)
		return NULL;
	t->m = *m;
	t->flash = malloc(SIM_FLASH_SPACE);
	if (!t->flash) {
		free(t);
		return NULL;
	}
	memset(t->flash, 0xFF, SIM_FLASH_SPACE);
	memset(t->password, 0xFF, sizeof(t->password));
	t->prog_busy = 2;
	t->erase_busy = 5;
	t->exec_delay = 1;
	t->prefix_seg = -1;
	t->running = true;
	return t;
}

void sim_target_free(sim_target *t)
{
	if (!t)
		return;
	for (int i = 0; i < 256; i++)
		free(t->dmem[i]);
	free(t->flash);
	free(t);
}

void sim_target_hw_reset(sim_target *t)
{
	t->n_hw_resets++;
	t->ocd_enabled = false;
	t->reg0_ctrl = 0;
	t->running = true;
	t->brk_ctrl = 0;
	t->brk_flags = 0;
	t->exec_busy = 0;
	t->fbusy = 0;
	t->fmode = t->fcmd = 0;
	t->prefix_seg = -1;
	memset(t->pwd_regs, 0, sizeof(t->pwd_regs));
	/* Protection is enabled whenever a non-blank password is programmed. */
	t->locked = false;
	for (int i = 0; i < 10; i++)
		if (t->password[i] != 0xFFFF)
			t->locked = true;
}

/* ---- data memory ---- */

uint8_t sim_dmem_read(sim_target *t, uint8_t seg, uint16_t off)
{
	if (seg == 0 && off == 0xF000)
		return t->dsr;
	if (seg == 0 && off <= t->m.rom_window_end)
		return t->flash[off];
	if (!t->dmem[seg])
		return 0;
	return t->dmem[seg][off];
}

void sim_dmem_write(sim_target *t, uint8_t seg, uint16_t off, uint8_t v)
{
	if (seg == 0 && off == 0xF000) {
		t->dsr = v;
		return;
	}
	if (seg == 0 && off <= t->m.rom_window_end)
		return; /* ROM window is read-only */
	if (!t->dmem[seg]) {
		t->dmem[seg] = calloc(1, 0x10000);
		if (!t->dmem[seg])
			return;
	}
	t->dmem[seg][off] = v;
}

/* ---- CPU ---- */

static void halt(sim_target *t, uint16_t flags)
{
	t->running = false;
	t->brk_flags |= flags;
	t->psw = 3; /* break mode runs at ELEVEL 3 */
}

static void resume(sim_target *t)
{
	if (t->brk_ctrl & 4) { /* single step */
		t->elr[3] += 2;
		halt(t, 0x8);
	} else if (t->brk_ctrl & 2) { /* PC breakpoint 0 */
		t->elr[3] = t->regs[0x10];
		t->ecsr[3] = t->regs[0x11] & 0xF;
		halt(t, 0x2);
	} else if (t->brk_ctrl & 0x20) { /* PC breakpoint with pass count */
		t->elr[3] = t->regs[0x12];
		t->ecsr[3] = (t->regs[0x11] >> 4) & 0xF;
		halt(t, 0x2);
	} else {
		t->running = true;
	}
}

static uint8_t mem_seg(sim_target *t)
{
	return t->prefix_seg >= 0 ? (uint8_t)t->prefix_seg : 0;
}

/* Execute one instruction word; returns the number of words consumed. */
static int exec_word(sim_target *t, uint16_t w, uint16_t next)
{
	unsigned n = (w >> 8) & 0xF, m = (w >> 4) & 0xF;
	unsigned el = t->psw & 3;
	bool keep_prefix = false;
	int used = 1;
	uint8_t seg = mem_seg(t);

	if (w == 0xF00C) { /* LEA Dadr */
		t->ea = next;
		used = 2;
	} else if ((w & 0xF000) == 0x0000) { /* MOV Rn, #imm8 */
		t->r[n] = (uint8_t)w;
	} else if ((w & 0xFF00) == 0xE300) { /* DSR prefix #imm8 */
		t->prefix_seg = w & 0xFF;
		keep_prefix = true;
	} else if ((w & 0xF00F) == 0x8000) { /* MOV Rn, Rm */
		t->r[n] = t->r[m];
	} else if ((w & 0xF0FF) == 0x9050) { /* L Rn, [EA+] */
		t->r[n] = sim_dmem_read(t, seg, t->ea);
		t->ea++;
	} else if ((w & 0xF0FF) == 0x9051) { /* ST Rn, [EA+] */
		sim_dmem_write(t, seg, t->ea, t->r[n]);
		t->ea++;
	} else if ((w & 0xF1FF) == 0x9052) { /* L ERn, [EA+] */
		uint16_t a = t->ea & 0xFFFE;
		t->r[n] = sim_dmem_read(t, seg, a);
		t->r[n | 1] = sim_dmem_read(t, seg, (uint16_t)(a + 1));
		t->ea = (uint16_t)(a + 2);
	} else if ((w & 0xF1FF) == 0x9053) { /* ST ERn, [EA+] */
		uint16_t a = t->ea & 0xFFFE;
		sim_dmem_write(t, seg, a, t->r[n]);
		sim_dmem_write(t, seg, (uint16_t)(a + 1), t->r[n | 1]);
		t->ea = (uint16_t)(a + 2);
	} else if ((w & 0xF0FF) == 0x9030) { /* L Rn, [EA] */
		t->r[n] = sim_dmem_read(t, seg, t->ea);
	} else if ((w & 0xF0FF) == 0x9031) { /* ST Rn, [EA] */
		sim_dmem_write(t, seg, t->ea, t->r[n]);
	} else if (w == 0xFE8F) { /* NOP */
	} else if (w == 0xFE7F) { /* return from ICE */
		resume(t);
	} else if ((w & 0xFF0F) == 0xA10A) { /* MOV SP, ERm */
		t->sp = (uint16_t)(t->r[m & 0xE] | (t->r[m | 1] << 8));
	} else if ((w & 0xF0FF) == 0xA01A) { /* MOV ERn, SP */
		t->r[n & 0xE] = (uint8_t)t->sp;
		t->r[n | 1] = (uint8_t)(t->sp >> 8);
	} else if ((w & 0xFF0F) == 0xA00B) { /* MOV PSW, Rm */
		t->psw = t->r[m];
	} else if ((w & 0xFF0F) == 0xA00C) { /* MOV EPSW, Rm */
		t->epsw[el] = t->r[m];
	} else if ((w & 0xFF0F) == 0xA00D) { /* MOV ELR, ERm */
		t->elr[el] = (uint16_t)(t->r[m & 0xE] | (t->r[m | 1] << 8));
	} else if ((w & 0xFF0F) == 0xA00F) { /* MOV ECSR, Rm */
		t->ecsr[el] = t->r[m] & 0xF;
	} else if ((w & 0xF0FF) == 0xA004) { /* MOV Rn, EPSW */
		t->r[n] = t->epsw[el];
	} else if ((w & 0xF0FF) == 0xA005) { /* MOV ERn, ELR */
		t->r[n & 0xE] = (uint8_t)t->elr[el];
		t->r[n | 1] = (uint8_t)(t->elr[el] >> 8);
	} else if ((w & 0xF00F) == 0xA006) { /* MOV Rn, CRm */
		t->r[n] = t->cr[m];
	} else if ((w & 0xF00F) == 0xA00E) { /* MOV CRn, Rm */
		t->cr[n] = t->r[m];
	} else {
		fprintf(stderr, "sim: unknown instruction %04X\n", w);
	}
	if (!keep_prefix)
		t->prefix_seg = -1;
	return used;
}

static void exec_pair(sim_target *t)
{
	uint16_t w0 = t->regs[2], w1 = t->regs[3];
	if (exec_word(t, w0, w1) == 1)
		exec_word(t, w1, 0xFE8F);
}

static void release_reset(sim_target *t)
{
	t->running = true;
	if (t->brk_ctrl & 2) {
		t->elr[3] = t->regs[0x10];
		t->ecsr[3] = t->regs[0x11] & 0xF;
		halt(t, 0x2);
	} else if (t->brk_ctrl & 8) {
		halt(t, 0x4);
	}
}

/* ---- flash ---- */

static uint32_t faddr(sim_target *t)
{
	return (((uint32_t)t->fseg << 16) | t->foff) & ~1u;
}

static bool in_code(sim_target *t, uint32_t a) { return a < t->m.code_size; }

static void flash_cmd(sim_target *t, uint16_t cmd)
{
	uint32_t a = faddr(t);
	t->fcmd = cmd;
	switch (cmd) {
	case 1: /* read word */
		if (t->fmode != 1 && t->fmode != 3)
			break;
		if (a + 1 < SIM_FLASH_SPACE && !(t->locked && in_code(t, a)))
			t->frdata = (uint16_t)(t->flash[a] | (t->flash[a + 1] << 8));
		else
			t->frdata = t->locked ? 0x0000 : 0xFFFF;
		t->foff += 2;
		break;
	case 4: { /* program word */
		if (t->fmode != 1 && t->fmode != 5)
			break;
		bool ok = !t->fbusy && a + 1 < SIM_FLASH_SPACE;
		if (in_code(t, a)) {
			if (t->m.needs_clock && !(t->fclk & 1))
				ok = false;
			if (t->m.needs_vpp && !t->vpp)
				ok = false;
			if (a >= t->m.test_area && a < t->m.test_area + t->m.test_size && !(t->ftest & 2))
				ok = false;
			if (t->locked)
				ok = false;
		}
		if (ok) {
			t->flash[a] &= (uint8_t)t->fwdata;
			t->flash[a + 1] &= (uint8_t)(t->fwdata >> 8);
			t->n_prog++;
		} else {
			t->n_prog_rejected++;
		}
		t->fbusy = t->prog_busy;
		t->foff += 2;
		break;
	}
	case 5: /* block erase */
		if (t->fmode != 1)
			break;
		if (in_code(t, a) && !t->locked) {
			uint32_t b = a - a % t->m.block_size;
			memset(t->flash + b, 0xFF, t->m.block_size);
			t->n_block_erase++;
		}
		t->fbusy = t->erase_busy;
		break;
	case 6: /* chip erase */
		if (t->fmode != 1)
			break;
		memset(t->flash, 0xFF, t->m.code_size);
		memset(t->password, 0xFF, sizeof(t->password));
		t->locked = false;
		t->n_chip_erase++;
		t->fbusy = t->erase_busy;
		break;
	default:
		break;
	}
}

static void check_password(sim_target *t)
{
	if (!memcmp(t->pwd_regs, t->password, sizeof(t->password)))
		t->locked = false;
}

/* ---- register interface ---- */

void sim_target_write(sim_target *t, uint8_t reg, uint16_t v)
{
	t->n_writes++;
	t->vtime_us += 5;
	reg &= 0x7F;
	if (reg == 0 && v == 0xAAFE) {
		t->ocd_enabled = true;
		return;
	}
	if (!t->ocd_enabled)
		return;
	switch (reg) {
	case 0x00: {
		uint16_t old = t->reg0_ctrl;
		t->reg0_ctrl = v & 0x1F;
		if (v & 1)
			t->running = false;
		else if (old & 1)
			release_reset(t);
		break;
	}
	case 0x0A: t->elr[3] = v; break;
	case 0x0B:
		for (int i = 0; i < 4; i++)
			t->ecsr[i] = (v >> (4 * i)) & 0xF;
		break;
	case 0x0C:
		if (v & 1) {
			if (t->running) {
				t->exec_busy = ~0u; /* cannot execute while running */
			} else {
				exec_pair(t);
				t->exec_busy = t->exec_delay;
			}
		}
		break;
	case 0x0D:
		t->brk_ctrl = v;
		if ((v & 8) && t->running)
			halt(t, 0x4);
		break;
	case 0x0E: t->brk_flags = v; break;
	case 0x0F:
		if (v == 0x5555) { /* release the target */
			t->brk_ctrl = 0;
			t->running = true;
		}
		break;
	case 0x60: t->fmode = v; break;
	case 0x61: flash_cmd(t, v); break;
	case 0x63: t->fseg = v; break;
	case 0x64: t->foff = v; break;
	case 0x65: t->fwdata = v; break;
	case 0x67: t->fclk = v; break;
	case 0x68: t->ftest = v; break;
	default:
		for (int i = 0; i < 10; i++) {
			if (pwd_reg_list[i] == reg) {
				t->pwd_regs[i] = v;
				if (reg == 0x44 || reg == 0x45)
					check_password(t);
				return;
			}
		}
		t->regs[reg] = v;
		break;
	}
}

uint16_t sim_target_read(sim_target *t, uint8_t reg)
{
	t->n_reads++;
	t->vtime_us += 5;
	reg &= 0x7F;
	if (!t->ocd_enabled)
		return 0;
	switch (reg) {
	case 0x00:
		return (uint16_t)(0x480 | (t->running ? 0x20 : 0) | (t->reg0_ctrl & 0x1F & ~0x20));
	case 0x04: return (uint16_t)(t->r[0] | (t->r[1] << 8));
	case 0x05: return t->ea;
	case 0x07: return t->elr[0];
	case 0x08: return t->elr[1];
	case 0x09: return t->elr[2];
	case 0x0A: return t->elr[3];
	case 0x0B:
		return (uint16_t)(t->ecsr[0] | (t->ecsr[1] << 4) | (t->ecsr[2] << 8) | (t->ecsr[3] << 12));
	case 0x0C:
		if (!t->exec_busy)
			return 0;
		if (t->exec_busy != ~0u)
			t->exec_busy--;
		return 1;
	case 0x0D: return t->brk_ctrl;
	case 0x0E: return t->brk_flags;
	case 0x16: case 0x1F: return 0; /* pass counters */
	case 0x40: case 0x41: case 0x42: case 0x43: return t->m.id[reg - 0x40];
	case 0x48: return t->locked ? 1 : 0;
	case 0x50: case 0x51: case 0x52: case 0x53: return t->m.id[4 + reg - 0x50];
	case 0x60: return t->fmode;
	case 0x61: return t->fcmd;
	case 0x62:
		if (t->stuck_busy)
			return 0x0100;
		if (t->fbusy) {
			t->fbusy--;
			return 0x0100;
		}
		return 0;
	case 0x63: return t->fseg;
	case 0x64: return t->foff;
	case 0x65: return t->fwdata;
	case 0x66: return t->frdata;
	case 0x67: return t->fclk;
	case 0x68: return t->ftest;
	default:
		return t->regs[reg];
	}
}

int sim_target_load_flash(sim_target *t, const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return -1;
	size_t n = fread(t->flash, 1, SIM_FLASH_SPACE, f);
	(void)n;
	fclose(f);
	return 0;
}

int sim_target_save_flash(sim_target *t, const char *path)
{
	FILE *f = fopen(path, "wb");
	if (!f)
		return -1;
	size_t n = fwrite(t->flash, 1, SIM_FLASH_SPACE, f);
	fclose(f);
	return n == SIM_FLASH_SPACE ? 0 : -1;
}
