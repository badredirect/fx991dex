/*
 * Register-level model of a LAPIS target's on-chip debug unit, used to test
 * the debugger without hardware. It models what the uEASE firmware relies on:
 *
 *  - OCD status/control (reg 0x00) incl. the 0xAAFE enable key and reset bit
 *  - break control/flags (0x0D/0x0E), forced break, step, PC breakpoint
 *  - instruction execution while halted (0x02/0x03/0x0C) for the handful of
 *    nX-U8 instructions the firmware issues (LEA, MOV, L/ST via EA, ...)
 *  - target ID (0x40-0x43, 0x50-0x53), password/lock (0x44-0x4F)
 *  - flash controller (0x60-0x68): read, word program (NOR semantics: bits
 *    can only be cleared), block erase, chip erase, busy flag, VPP/clock checks
 *
 * It is not cycle accurate and runs no target code; "running" just means the
 * CPU is not in break mode.
 */
#ifndef UEASE_SIM_TARGET_H
#define UEASE_SIM_TARGET_H

#include <stdbool.h>
#include <stdint.h>

#define SIM_FLASH_SPACE 0x100000u /* 1 MiB of flash-backed address space */

struct sim_model {
	const char *name;
	uint16_t id[8];        /* regs 0x40..0x43 then 0x50..0x53 */
	uint32_t code_size;    /* code flash bytes */
	uint32_t block_size;   /* erase block size */
	uint32_t test_area;    /* address of the test area (writes need reg 0x68 bit 1) */
	uint32_t test_size;
	bool needs_clock;      /* writes need reg 0x67 bit 0 */
	bool needs_vpp;        /* writes need the VPP pin */
	uint16_t rom_window_end;
};

extern const struct sim_model sim_models[];
const struct sim_model *sim_model_find(const char *name);

typedef struct sim_target {
	struct sim_model m;

	/* OCD */
	bool ocd_enabled;
	uint16_t reg0_ctrl;   /* writable low bits of reg 0 */
	bool running;
	uint16_t regs[0x80];  /* plain storage for registers without behaviour */
	uint16_t brk_ctrl;    /* 0x0D */
	uint16_t brk_flags;   /* 0x0E */
	unsigned exec_busy;   /* reads of 0x0C that still return busy */
	unsigned exec_delay;  /* busy reads per executed instruction pair */

	/* CPU state visible to the debugger */
	uint8_t r[16];
	uint16_t ea, sp;
	uint8_t psw;          /* debugger-visible PSW; ELEVEL = psw & 3 */
	uint8_t epsw[4];
	uint16_t elr[4];      /* elr[0] = LR */
	uint8_t ecsr[4];      /* ecsr[0] = LCSR */
	uint8_t cr[16];
	uint8_t dsr;
	int prefix_seg;       /* -1 if no DSR prefix pending */
	uint8_t *dmem[256];   /* data memory, 64 KiB pages allocated on demand */

	/* Security */
	bool locked;
	uint16_t password[10]; /* in PasswordRegList order: 0x45,0x44,0x46,0x47,0x4A..0x4F */
	uint16_t pwd_regs[10];

	/* Flash */
	uint8_t *flash;       /* SIM_FLASH_SPACE bytes */
	uint16_t fmode, fcmd, fseg, foff, fwdata, frdata, fclk, ftest;
	unsigned fbusy;       /* reads of 0x62 that still return busy */
	unsigned prog_busy, erase_busy;
	bool stuck_busy;      /* never finish (to test timeouts) */
	bool vpp;

	/* Statistics / diagnostics for tests */
	unsigned n_reads, n_writes, n_hw_resets, n_prog, n_prog_rejected, n_block_erase, n_chip_erase;
	uint64_t vtime_us;    /* virtual time, advanced per access */
} sim_target;

sim_target *sim_target_new(const struct sim_model *m);
void sim_target_free(sim_target *t);
void sim_target_hw_reset(sim_target *t);
void sim_target_write(sim_target *t, uint8_t reg, uint16_t v);
uint16_t sim_target_read(sim_target *t, uint8_t reg);

/* Data memory helpers (segment:offset addressing). */
uint8_t sim_dmem_read(sim_target *t, uint8_t seg, uint16_t off);
void sim_dmem_write(sim_target *t, uint8_t seg, uint16_t off, uint8_t v);

/* Load/save the flash contents (raw, SIM_FLASH_SPACE bytes max). */
int sim_target_load_flash(sim_target *t, const char *path);
int sim_target_save_flash(sim_target *t, const char *path);

#endif
