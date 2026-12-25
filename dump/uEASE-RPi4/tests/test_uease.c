/* Tests of the ported uEASE command processor against the target simulator. */
#include <stdlib.h>
#include <string.h>

#include "../src/session.h"
#include "../src/sim/sim_link.h"
#include "test.h"

struct fixture {
	sim_target *t;
	ssio_link *l;
	uease u;
	struct session s;
};

static void setup(struct fixture *f, const char *model, bool pins)
{
	memset(f, 0, sizeof(*f));
	f->t = sim_target_new(sim_model_find(model));
	f->l = pins ? simpins_link_open(f->t, NULL) : sim_link_open(f->t);
	uease_init(&f->u, f->l, NULL);
	f->s.u = &f->u;
}

static void teardown(struct fixture *f)
{
	ssio_close(f->l);
	sim_target_free(f->t);
}

static unsigned connect(struct fixture *f)
{
	struct connect_opts o = { .hw_reset = true };
	return session_connect(&f->s, &o);
}

static void fill_random(uint8_t *b, size_t n, unsigned seed)
{
	srand(seed);
	for (size_t i = 0; i < n; i++)
		b[i] = (uint8_t)rand();
}

static const char *get_info_str(struct fixture *f, unsigned res, char *out)
{
	uint8_t p[2];
	put_be16(p, res);
	if (session_cmd(&f->s, CMD_GET_INFO, p, 2))
		return "<error>";
	const uint8_t *r = session_rsp(&f->s);
	memcpy(out, r + 3, r[2]);
	out[r[2]] = 0;
	return out;
}

void test_proto_not_connected(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	uint8_t p[9] = { 0 };
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_READ, p, sizeof(p)), RET_TARGET_NOT_CONNECTED);
	CHECK_EQ(session_cmd(&f.s, 0x1234, NULL, 0), RET_TARGET_NOT_CONNECTED);
	CHECK_EQ(session_cmd(&f.s, CMD_UPDATE_FIRMWARE, NULL, 0), RET_ISP_VERIFY_FAILURE);
	/* ResetConnection mode 1 needs a prior InitConnection */
	uint8_t m = 1;
	CHECK_EQ(session_cmd(&f.s, CMD_RESET_CONNECTION, &m, 1), 2);
	teardown(&f);
}

void test_proto_packet_framing(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	uint8_t pkt[UEASE_HDR_SIZE + 4], tx[UEASE_HDR_SIZE + UEASE_RSP_MAX];
	put_le32(pkt, UEASE_MAGIC_CMD);
	pkt[4] = 1;
	pkt[5] = 0x5A;
	memcpy(pkt + 6, "\0\0\0\0\0\1", 6);
	put_le32(pkt + 12, 4);
	put_be16(pkt + 16, CMD_GET_INFO);
	put_be16(pkt + 18, RES_ERROR);
	size_t n = uease_handle_packet(&f.u, pkt, sizeof(pkt), tx);
	CHECK_EQ(n, UEASE_HDR_SIZE + 3);
	CHECK(!memcmp(tx, "CHPM", 4));
	CHECK_EQ(tx[4], 1);
	CHECK_EQ(tx[5], 0x5A);
	CHECK(!memcmp(tx + 6, "\0\0\0\0\0\1", 6));
	CHECK_EQ(le32(tx + 12), 3);
	CHECK_EQ(be16(tx + 16), RET_SUCC);
	/* An invalid header keeps the previous packet id. */
	pkt[0] = 'X';
	pkt[5] = 0x77;
	uease_handle_packet(&f.u, pkt, sizeof(pkt), tx);
	CHECK_EQ(tx[5], 0x5A);
	teardown(&f);
}

void test_proto_connect_old_id(void)
{
	struct fixture f;
	char str[64];
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	CHECK(!f.s.new_id_format);
	CHECK_EQ(f.s.id.w[3], 0x3F18); /* patched by the firmware's fix table */
	CHECK_EQ(f.t->n_hw_resets, 1);
	CHECK(!f.t->running);        /* halted at the reset vector */
	CHECK_EQ(f.u.state, STATE_TARGET_IDLE);
	const target_info *ti = session_info(&f.s);
	CHECK(!strcmp(ti->name, "610411"));
	CHECK_EQ(ti->block_size, 0x4000);
	CHECK_EQ(ti->block_num_near, 1);
	CHECK_EQ(ti->block_num_far, 1);
	CHECK_EQ(ti->test_area_addr, 0x3E00);
	CHECK_EQ(ti->mask_option_addr, 0x3C00);
	CHECK_EQ(ti->flash_pwd_addr, 0x3DF0);
	CHECK_EQ(ti->flash_characteristics, 1);
	CHECK_EQ(ti->rom_window_end, 0x3FFF);
	CHECK_EQ(session_flash_size(&f.s), 0x4000);
	CHECK(!strcmp(get_info_str(&f, RES_ICE_TYPE, str), "uEASE"));
	CHECK(!strcmp(get_info_str(&f, RES_FIRMWARE_VERSION, str), "3.21"));
	CHECK(!strcmp(get_info_str(&f, RES_HARDWARE_VERSION, str), "04"));
	CHECK(!strcmp(get_info_str(&f, RES_TRG_NAME, str), "610411"));
	CHECK(!strcmp(get_info_str(&f, RES_OCD_ID, str), "04"));
	teardown(&f);
}

void test_proto_connect_new_id(void)
{
	struct fixture f;
	setup(&f, "newid128k", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	CHECK(f.s.new_id_format);
	const target_info *ti = session_info(&f.s);
	CHECK_EQ(ti->block_size, 0x800);
	CHECK_EQ(ti->block_num_near, 32);
	CHECK_EQ(ti->block_num_far, 64);
	CHECK_EQ(ti->test_area_addr, 0xFE00);
	CHECK_EQ(ti->flash_characteristics, 3);
	CHECK_EQ(session_flash_size(&f.s), 0x20000);
	CHECK_EQ(ti->blocks[63].start, 63 * 0x800);
	CHECK_EQ(ti->blocks[63].end, 0x1FFFF);
	CHECK_EQ(ti->blocks[64].end, 0);
	teardown(&f);
}

void test_proto_hot_connect(void)
{
	/* Without a hardware reset the running target is just halted. */
	struct fixture f;
	setup(&f, "ml610411", false);
	struct connect_opts o = { .hw_reset = false };
	CHECK_EQ(session_connect(&f.s, &o), RET_SUCC);
	CHECK_EQ(f.t->n_hw_resets, 0);
	CHECK(!f.t->running);
	CHECK(f.t->brk_flags == 0); /* flags cleared after the forced break */
	teardown(&f);
}

static void write_read_whole_flash(const char *model, bool pins)
{
	struct fixture f;
	setup(&f, model, pins);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint32_t size = session_flash_size(&f.s);
	uint8_t *img = malloc(size), *back = malloc(size);
	fill_random(img, size, 42);
	CHECK_EQ(session_chip_erase(&f.s), RET_SUCC);
	CHECK_EQ(session_write(&f.s, SPACE_CODE, 0, img, size), RET_SUCC);
	CHECK(!memcmp(f.t->flash, img, size));
	CHECK_EQ(f.t->n_prog_rejected, 0); /* clock, VPP and test area were enabled */
	CHECK(!f.t->vpp);
	CHECK_EQ(f.t->fclk & 1, 0);
	CHECK_EQ(f.t->ftest & 2, 0);
	memset(back, 0, size);
	CHECK_EQ(session_read(&f.s, SPACE_CODE, 0, back, size), RET_SUCC);
	CHECK(!memcmp(back, img, size));
	if (pins) {
		const struct sim_wire_stats *st = simpins_stats(f.l);
		CHECK_EQ(st->protocol_errors, 0);
		CHECK_EQ(st->contention, 0);
		CHECK_EQ(st->resets, 1); /* only the deliberate one */
	}
	free(img);
	free(back);
	teardown(&f);
}

void test_proto_flash_roundtrip_old(void) { write_read_whole_flash("ml610411", false); }
void test_proto_flash_roundtrip_new(void) { write_read_whole_flash("newid128k", false); }
void test_proto_flash_roundtrip_pins(void) { write_read_whole_flash("ml610411", true); }

void test_proto_flash_odd_edges(void)
{
	/* Byte-mode reads/writes with odd start and end, and across 64 KiB. */
	struct fixture f;
	setup(&f, "newid128k", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t data[0x101], back[0x101];
	fill_random(data, sizeof(data), 7);
	uint8_t p[9 + sizeof(data)];
	uint32_t a = 0xFF81; /* crosses into segment 1 */
	put_be16(p, RES_CODE_FLASH_NEAR);
	put_be32(p + 2, a);
	p[6] = 2;
	put_be16(p + 7, 0x7F);
	memcpy(p + 9, data, 0x7F);
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_WRITE, p, 9 + 0x7F), RET_SUCC); /* 0xFF81..0xFFFF */
	CHECK_EQ(session_write(&f.s, SPACE_CODE, 0x10000, data + 0x7F, sizeof(data) - 0x7F), RET_SUCC);
	CHECK(!memcmp(f.t->flash + a, data, sizeof(data)));
	CHECK_EQ(f.t->flash[a - 1], 0xFF); /* neighbours untouched */
	CHECK_EQ(f.t->flash[a + sizeof(data)], 0xFF);
	/* session_read splits the range at the segment boundary (near/far). */
	CHECK_EQ(session_read(&f.s, SPACE_CODE, a, back, sizeof(back)), RET_SUCC);
	CHECK(!memcmp(back, data, sizeof(data)));
	/* A single 3-byte read at an odd address. */
	uint8_t r3[3];
	CHECK_EQ(session_read(&f.s, SPACE_CODE, a + 2, r3, 3), RET_SUCC);
	CHECK(!memcmp(r3, data + 2, 3));
	teardown(&f);
}

void test_proto_flash_word_mode(void)
{
	/* Word mode (align 1) MemoryWrite/MemoryRead, including a far address. */
	struct fixture f;
	setup(&f, "newid128k", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t p[11 + 16];
	put_be16(p, RES_CODE_FLASH_FAR);
	put_be32(p + 2, 0x12346);
	p[6] = 1;
	put_be16(p + 7, 8); /* words */
	for (int i = 0; i < 16; i++)
		p[9 + i] = (uint8_t)(0x10 + i);
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_WRITE, p, 9 + 16), RET_SUCC);
	for (int i = 0; i < 16; i++)
		CHECK_EQ(f.t->flash[0x12346 + i], 0x10 + i);
	uint8_t q[9];
	put_be16(q, RES_CODE_FLASH_FAR);
	put_be32(q + 2, 0x12347); /* odd address is rounded down in word mode */
	put_be16(q + 6, 8);
	q[8] = 1;
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_READ, q, sizeof(q)), RET_SUCC);
	CHECK_EQ(be16(session_rsp(&f.s) + 2), 16);
	CHECK(!memcmp(session_rsp(&f.s) + 4, p + 9, 16));
	teardown(&f);
}

void test_proto_block_erase(void)
{
	struct fixture f;
	setup(&f, "newid128k", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t img[0x3000];
	fill_random(img, sizeof(img), 3);
	CHECK_EQ(session_write(&f.s, SPACE_CODE, 0, img, sizeof(img)), RET_SUCC);
	CHECK_EQ(session_erase_block(&f.s, 0x0A00), RET_SUCC); /* block 1: 0x800-0xFFF */
	CHECK_EQ(session_rsp(&f.s)[2], 0);                      /* password not in this block */
	CHECK(!memcmp(f.t->flash, img, 0x800));
	for (int i = 0x800; i < 0x1000; i++)
		if (f.t->flash[i] != 0xFF) {
			CHECK_EQ(f.t->flash[i], 0xFF);
			break;
		}
	CHECK(!memcmp(f.t->flash + 0x1000, img + 0x1000, 0x2000));
	CHECK_EQ(session_erase_block(&f.s, 0xFDF0), RET_SUCC);
	CHECK_EQ(session_rsp(&f.s)[2], 1); /* this block holds the flash password */
	/* Beyond the last block: rejected (the original erased block 0) */
	CHECK_EQ(session_erase_block(&f.s, 0x20000), RET_ADDR_OUT_OF_RANGE);
	CHECK(!memcmp(f.t->flash, img, 0x800));
	teardown(&f);
}

void test_proto_flash_fill(void)
{
	struct fixture f;
	setup(&f, "newid128k", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t img[0x2000];
	fill_random(img, sizeof(img), 9);
	CHECK_EQ(session_write(&f.s, SPACE_CODE, 0, img, sizeof(img)), RET_SUCC);
	/* Fill 0x0900..0x18FF with 0xA5: blocks 1..3 touched, partly. */
	uint8_t p[14];
	put_be16(p, RES_CODE_FLASH_NEAR);
	put_be32(p + 2, 0x0900);
	put_be32(p + 6, 0x18FF);
	put_be16(p + 10, 2);
	p[12] = 0xA5;
	p[13] = 0;
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_FILL, p, sizeof(p)), RET_SUCC);
	CHECK_EQ(session_cmd(&f.s, CMD_GET_MEM_FILL_STATE, NULL, 0), RET_SUCC);
	CHECK_EQ(session_rsp(&f.s)[2], 1);
	CHECK_EQ(session_cmd(&f.s, CMD_SYNC_MEM_FILL_STATE, NULL, 0), RET_SUCC);
	CHECK_EQ(be32(session_rsp(&f.s) + 2), 0x1FFF); /* end of the last block */
	int bad = 0;
	for (int i = 0; i < 0x2000; i++) {
		uint8_t want = (i >= 0x900 && i <= 0x18FF) ? 0xA5 : img[i];
		if (f.t->flash[i] != want)
			bad++;
	}
	CHECK_EQ(bad, 0);
	CHECK_EQ(f.t->n_block_erase, 3);
	/* Word fill */
	put_be32(p + 2, 0x2000);
	put_be32(p + 6, 0x27FF);
	put_be16(p + 10, 1);
	put_be16(p + 12, 0x1234);
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_FILL, p, sizeof(p)), RET_SUCC);
	CHECK_EQ(f.t->flash[0x2000], 0x34);
	CHECK_EQ(f.t->flash[0x27FF], 0x12);
	teardown(&f);
}

void test_proto_data_flash(void)
{
	struct fixture f;
	setup(&f, "newid128k", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	const uint8_t d[5] = { 1, 2, 3, 4, 5 };
	f.t->flash[0x30000] = 0x12; /* the neighbour byte must survive */
	f.t->flash[0x30006] = 0x34;
	CHECK_EQ(session_write(&f.s, SPACE_DATA_FLASH, 0x30001, d, 5), RET_SUCC);
	CHECK_EQ(f.t->flash[0x30000], 0x12);
	CHECK(!memcmp(f.t->flash + 0x30001, d, 5));
	CHECK_EQ(f.t->flash[0x30006], 0x34);
	uint8_t back[5];
	CHECK_EQ(session_read(&f.s, SPACE_DATA_FLASH, 0x30001, back, 5), RET_SUCC);
	CHECK(!memcmp(back, d, 5));
	/* Fill */
	uint8_t p[14];
	put_be16(p, RES_DATA_FLASH_FAR);
	put_be32(p + 2, 0x30101);
	put_be32(p + 6, 0x30204);
	put_be16(p + 10, 2);
	p[12] = 0x5A;
	p[13] = 0;
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_FILL, p, sizeof(p)), RET_SUCC);
	CHECK_EQ(f.t->flash[0x30100], 0xFF);
	CHECK_EQ(f.t->flash[0x30101], 0x5A);
	CHECK_EQ(f.t->flash[0x30204], 0x5A);
	CHECK_EQ(f.t->flash[0x30205], 0xFF);
	CHECK_EQ(session_cmd(&f.s, CMD_SYNC_MEM_FILL_STATE, NULL, 0), RET_SUCC);
	CHECK_EQ(be32(session_rsp(&f.s) + 2), 0x30204);
	teardown(&f);
}

void test_proto_data_memory(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t d[64], back[64];
	fill_random(d, sizeof(d), 5);
	CHECK_EQ(session_write(&f.s, SPACE_DATA, 0xE001, d, 63), RET_SUCC);
	for (int i = 0; i < 63; i++)
		CHECK_EQ(sim_dmem_read(f.t, 0, (uint16_t)(0xE001 + i)), d[i]);
	CHECK_EQ(session_read(&f.s, SPACE_DATA, 0xE001, back, 63), RET_SUCC);
	CHECK(!memcmp(back, d, 63));
	/* Word mode write + read (the original looped forever here) */
	uint8_t p[11 + 8];
	put_be16(p, RES_DATA_MEMORY);
	put_be32(p + 2, 0xE100);
	p[6] = 1;
	put_be16(p + 7, 4);
	memcpy(p + 9, d, 8);
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_WRITE, p, 9 + 8), RET_SUCC);
	CHECK_EQ(sim_dmem_read(f.t, 0, 0xE107), d[7]);
	uint8_t q[9];
	put_be16(q, RES_DATA_MEMORY);
	put_be32(q + 2, 0xE100);
	put_be16(q + 6, 4);
	q[8] = 1;
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_READ, q, sizeof(q)), RET_SUCC);
	CHECK(!memcmp(session_rsp(&f.s) + 4, d, 8));
	/* The FCON register is shadowed while the target is halted. */
	uint8_t v = 0x77;
	CHECK_EQ(session_write(&f.s, SPACE_DATA, 0xF003, &v, 1), RET_SUCC);
	CHECK_EQ(f.u.fcon_backup, 0x77);
	CHECK_EQ(session_read(&f.s, SPACE_DATA, 0xF003, back, 1), RET_SUCC);
	CHECK_EQ(back[0], 0x77);
	/* Data memory fill */
	uint8_t fp[14];
	put_be16(fp, RES_DATA_MEMORY);
	put_be32(fp + 2, 0xE200);
	put_be32(fp + 6, 0xE3FF);
	put_be16(fp + 10, 2);
	fp[12] = 0xC3;
	fp[13] = 0;
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_FILL, fp, sizeof(fp)), RET_SUCC);
	CHECK_EQ(sim_dmem_read(f.t, 0, 0xE200), 0xC3);
	CHECK_EQ(sim_dmem_read(f.t, 0, 0xE3FF), 0xC3);
	CHECK_EQ(sim_dmem_read(f.t, 0, 0xE400), 0);
	teardown(&f);
}

void test_proto_rom_window(void)
{
	/* Data memory reads in the ROM window come from code flash. */
	struct fixture f;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	for (int i = 0; i < 0x20; i++)
		f.t->flash[0x3FF0 + i] = (uint8_t)i; /* only 0x3FF0..0x3FFF is flash */
	sim_dmem_write(f.t, 0, 0x4000, 0xEE);
	uint8_t back[0x11];
	CHECK_EQ(session_read(&f.s, SPACE_DATA, 0x3FF0, back, 0x11), RET_SUCC);
	for (int i = 0; i < 0x10; i++)
		CHECK_EQ(back[i], i);
	CHECK_EQ(back[0x10], 0xEE);
	teardown(&f);
}

void test_proto_cpu_registers(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	static const unsigned regs[] = { RES_R0, RES_R1, RES_R2, RES_R9, RES_R15, RES_SP, RES_ELR1, RES_ECSR2,
					 RES_EPSW1, RES_CR0 + 3, RES_DSR, RES_EA, RES_PSW };
	static const unsigned vals[] = { 0x11, 0x22, 0x33, 0x99, 0xFF, 0x8E40, 0x1234, 0x5, 0xC3, 0x7A, 0x02, 0xBEEF,
					 0x40 };
	const unsigned n = sizeof(regs) / sizeof(regs[0]);
	uint8_t p[2 + 6 * 16];
	put_be16(p, n);
	for (unsigned i = 0; i < n; i++) {
		put_be16(p + 2 + 6 * i, regs[i]);
		put_be32(p + 4 + 6 * i, vals[i]);
	}
	CHECK_EQ(session_cmd(&f.s, CMD_SET_CPU_REGISTER, p, 2 + 6 * n), RET_SUCC);
	CHECK_EQ(f.t->r[9], 0x99);
	CHECK_EQ(f.t->sp, 0x8E40);
	CHECK_EQ(f.t->elr[1], 0x1234);
	CHECK_EQ(f.t->ecsr[2], 5);
	CHECK_EQ(f.t->epsw[1], 0xC3);
	CHECK_EQ(f.t->cr[3], 0x7A);
	CHECK_EQ(f.t->psw, 3); /* ELEVEL restored to 3 */
	uint8_t q[2 + 2 * 16];
	put_be16(q, n);
	for (unsigned i = 0; i < n; i++)
		put_be16(q + 2 + 2 * i, regs[i]);
	CHECK_EQ(session_cmd(&f.s, CMD_GET_CPU_REGISTER, q, 2 + 2 * n), RET_SUCC);
	const uint8_t *r = session_rsp(&f.s);
	CHECK_EQ(be16(r + 2), n);
	for (unsigned i = 0; i < n; i++) {
		CHECK_EQ(be16(r + 4 + 6 * i), regs[i]);
		CHECK_EQ(be32(r + 6 + 6 * i), vals[i]);
	}
	/* PSW flag bits */
	uint8_t z[2 + 2];
	put_be16(z, 1);
	put_be16(z + 2, RES_PSW_Z);
	CHECK_EQ(session_cmd(&f.s, CMD_GET_CPU_REGISTER, z, sizeof(z)), RET_SUCC);
	CHECK_EQ(be32(session_rsp(&f.s) + 6), 1); /* 0x40 has Z set */
	teardown(&f);
}

static unsigned sync_state(struct fixture *f, unsigned *available, unsigned *source)
{
	unsigned rc = session_cmd(&f->s, CMD_SYNC_TARGET_STATE, NULL, 0);
	*available = session_rsp(&f->s)[2];
	*source = be32(session_rsp(&f->s) + 11);
	return rc;
}

void test_proto_run_break_step(void)
{
	struct fixture f;
	unsigned avail, src;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t pc[4];
	put_be32(pc, 0x0400);
	CHECK_EQ(session_cmd(&f.s, CMD_SET_PC, pc, 4), RET_SUCC);
	CHECK_EQ(session_cmd(&f.s, CMD_GET_PC, NULL, 0), RET_SUCC);
	CHECK_EQ(be32(session_rsp(&f.s) + 2), 0x0400);

	uint8_t start[60] = { 0 };
	CHECK_EQ(session_cmd(&f.s, CMD_START_EMULATION, start, sizeof(start)), RET_SUCC);
	CHECK(f.t->running);
	CHECK_EQ(f.u.state, STATE_BUSY);
	CHECK_EQ(session_cmd(&f.s, CMD_GET_PC, NULL, 0), RET_BUSY);
	CHECK_EQ(sync_state(&f, &avail, &src), RET_SUCC);
	CHECK_EQ(avail, 0);
	/* Emulation time advances in 79 us ticks while running */
	f.t->vtime_us += 79 * 100;
	uease_poll(&f.u);
	f.t->vtime_us += 79 * 100;
	uease_poll(&f.u);
	CHECK(f.u.emulation_time >= 100);

	CHECK_EQ(session_cmd(&f.s, CMD_RAISE_NMICE, NULL, 0), RET_SUCC);
	CHECK(!f.t->running);
	CHECK_EQ(sync_state(&f, &avail, &src), RET_SUCC);
	CHECK_EQ(avail, 1);
	CHECK_EQ(src, 0x80); /* forced break */
	CHECK_EQ(f.u.state, STATE_TARGET_IDLE);
	CHECK_EQ(session_cmd(&f.s, CMD_RAISE_NMICE, NULL, 0), RET_NOT_BUSY);

	CHECK_EQ(session_cmd(&f.s, CMD_STEP_INTO, NULL, 0), RET_SUCC);
	CHECK_EQ(sync_state(&f, &avail, &src), RET_SUCC);
	CHECK_EQ(avail, 1);
	CHECK_EQ(src, 0x40); /* step */
	CHECK_EQ(session_cmd(&f.s, CMD_GET_PC, NULL, 0), RET_SUCC);
	CHECK_EQ(be32(session_rsp(&f.s) + 2), 0x0402);

	/* Step over a 2-word BL: breakpoint after it */
	f.t->flash[0x0402] = 0x01;
	f.t->flash[0x0403] = 0xF0; /* 0xF001 */
	CHECK_EQ(session_cmd(&f.s, CMD_STEP_OVER, NULL, 0), RET_SUCC);
	CHECK_EQ(sync_state(&f, &avail, &src), RET_SUCC);
	CHECK_EQ(session_cmd(&f.s, CMD_GET_PC, NULL, 0), RET_SUCC);
	CHECK_EQ(be32(session_rsp(&f.s) + 2), 0x0406);
	teardown(&f);
}

void test_proto_breakpoints(void)
{
	struct fixture f;
	unsigned avail, src;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t bp[16] = { 0 };
	put_be16(bp, 1);
	put_be32(bp + 2, 0x1234);
	CHECK_EQ(session_cmd(&f.s, CMD_SET_PC_BREAKPOINT, bp, sizeof(bp)), RET_TARGET_INFO_ERROR);
	uint8_t ti[9] = { 0 };
	put_be16(ti + 2, 0x3FFF);
	put_be32(ti + 4, 0x3DF0);
	ti[8] = 2;
	CHECK_EQ(session_cmd(&f.s, CMD_SET_TARGET_INFO, ti, sizeof(ti)), RET_SUCC);
	CHECK_EQ(session_cmd(&f.s, CMD_SET_PC_BREAKPOINT, bp, sizeof(bp)), RET_SUCC);
	CHECK_EQ(f.t->regs[0x10], 0x1234);
	CHECK_EQ(f.t->brk_ctrl & 2, 2);
	uint8_t start[60] = { 0 };
	CHECK_EQ(session_cmd(&f.s, CMD_START_EMULATION, start, sizeof(start)), RET_SUCC);
	CHECK_EQ(sync_state(&f, &avail, &src), RET_SUCC);
	CHECK_EQ(avail, 1);
	CHECK_EQ(src, 4); /* PC breakpoint */
	CHECK_EQ(session_cmd(&f.s, CMD_GET_PC, NULL, 0), RET_SUCC);
	CHECK_EQ(be32(session_rsp(&f.s) + 2), 0x1234);
	/* Too many breakpoints are clipped */
	put_be16(bp, 5);
	CHECK_EQ(session_cmd(&f.s, CMD_SET_PC_BREAKPOINT, bp, sizeof(bp)), RET_TOO_MANY_HW_BREAKPOINTS);
	CHECK_EQ(be16(session_rsp(&f.s) + 2), 2); /* set as many as there are */
	uint8_t clr[8] = { 0 };
	put_be16(clr, 1);
	put_be32(clr + 2, 0x1234);
	CHECK_EQ(session_cmd(&f.s, CMD_CLEAR_PC_BREAKPOINT, clr, sizeof(clr)), RET_SUCC);
	CHECK_EQ(f.t->brk_ctrl & 2, 0);
	teardown(&f);
}

void test_proto_password(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	static const uint16_t pwd[10] = { 0x1111, 0x2222, 0x3333, 0x4444, 0x5555,
					  0x6666, 0x7777, 0x8888, 0x9999, 0xAAAA };
	memcpy(f.t->password, pwd, sizeof(pwd));
	sim_target_hw_reset(f.t);
	CHECK(f.t->locked);
	CHECK_EQ(connect(&f), RET_SUCC);
	CHECK(f.s.locked);
	/* Locked: flash reads return no data */
	uint8_t b[4];
	CHECK_EQ(session_read(&f.s, SPACE_CODE, 0, b, 4), RET_SUCC);
	CHECK_EQ(b[0], 0);
	/* The protocol takes the words in an order of its own: the last two
	 * become the first two registers, the rest follow in reverse. */
	uint16_t words[10] = { pwd[9], pwd[8], pwd[7], pwd[6], pwd[5], pwd[4], pwd[3], pwd[2], pwd[0], pwd[1] };
	teardown(&f);
	setup(&f, "ml610411", false);
	memcpy(f.t->password, pwd, sizeof(pwd));
	sim_target_hw_reset(f.t);
	struct connect_opts o = { .hw_reset = true, .password = words, .password_words = 10 };
	CHECK_EQ(session_connect(&f.s, &o), RET_SUCC);
	CHECK(!f.s.locked);
	teardown(&f);
}

void test_proto_chip_erase_unlocks(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	memset(f.t->password, 0x12, sizeof(f.t->password));
	sim_target_hw_reset(f.t);
	CHECK_EQ(connect(&f), RET_SUCC);
	CHECK(f.s.locked);
	memset(f.t->flash, 0, 0x4000);
	CHECK_EQ(session_chip_erase(&f.s), RET_SUCC);
	CHECK_EQ(f.t->n_chip_erase, 1);
	CHECK(!f.t->locked);
	CHECK_EQ(f.t->flash[0], 0xFF);
	CHECK_EQ(f.t->flash[0x3FFF], 0xFF);
	teardown(&f);
}

void test_proto_flash_timeout(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	f.t->stuck_busy = true;
	uint8_t d[4] = { 1, 2, 3, 4 };
	CHECK_EQ(session_write(&f.s, SPACE_CODE, 0x100, d, 4), RET_FLASH_TIMEOUT);
	CHECK(!f.t->vpp);         /* cleaned up after the failure */
	CHECK_EQ(f.t->fclk & 1, 0);
	CHECK_EQ(f.t->fmode, 0);
	CHECK_EQ(session_erase_block(&f.s, 0), RET_FLASH_TIMEOUT);
	f.t->stuck_busy = false;
	/* Verify failure: program a non-erased location */
	memset(f.t->flash + 0x200, 0x00, 4);
	CHECK_EQ(session_write(&f.s, SPACE_CODE, 0x200, d, 4), RET_FLASH_VERIFY_FAILURE);
	teardown(&f);
}

void test_proto_limits(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t q[9];
	put_be16(q, RES_CODE_FLASH_NEAR);
	put_be32(q + 2, 0);
	put_be16(q + 6, UEASE_READ_MAX + 1);
	q[8] = 2;
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_READ, q, sizeof(q)), RET_PARAM_TOO_LARGE);
	put_be16(q + 6, UEASE_READ_MAX);
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_READ, q, sizeof(q)), RET_SUCC);
	put_be16(q, RES_CODE_FLASH_NEAR);
	put_be32(q + 2, 0xFFF0);
	put_be16(q + 6, 0x20);
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_READ, q, sizeof(q)), RET_ADDR_OUT_OF_RANGE);
	put_be16(q, 0x1234);
	put_be32(q + 2, 0);
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_READ, q, sizeof(q)), RET_INVALID_RES_NUMBER);
	q[8] = 3;
	CHECK_EQ(session_cmd(&f.s, CMD_MEMORY_READ, q, sizeof(q)), RET_INVALID_PARAM);
	CHECK_EQ(session_cmd(&f.s, 0x7777, NULL, 0), RET_INVALID_COMMAND);
	teardown(&f);
}

void test_proto_disconnect_run(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	CHECK(!f.t->running);
	CHECK_EQ(session_disconnect(&f.s, true), RET_SUCC);
	CHECK(f.t->running);
	CHECK_EQ(f.t->brk_ctrl, 0);
	CHECK_EQ(f.u.state, STATE_DEVICE_IDLE);
	/* and connect again */
	CHECK_EQ(connect(&f), RET_SUCC);
	CHECK_EQ(session_disconnect(&f.s, false), RET_SUCC);
	CHECK(!f.t->running);
	teardown(&f);
}

void test_proto_reboot_and_bus_reset(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t m = 2;
	CHECK_EQ(session_cmd(&f.s, CMD_RESET_CONNECTION, &m, 1), RET_TARGET_NOT_CONNECTED);
	CHECK_EQ(f.u.state, STATE_DEVICE_IDLE); /* session_cmd performed the reboot */
	CHECK_EQ(f.u.conn, TRG_NOT_CONNECTED);
	CHECK_EQ(connect(&f), RET_SUCC);
	uease_bus_reset(&f.u);
	CHECK_EQ(f.u.state, STATE_DEVICE_IDLE);
	CHECK_EQ(f.u.info.block_size, 0);
	teardown(&f);
}

void test_proto_reset_connection_mode0(void)
{
	struct fixture f;
	setup(&f, "ml610411", false);
	CHECK_EQ(connect(&f), RET_SUCC);
	uint8_t m = 0;
	unsigned before = f.t->n_hw_resets;
	CHECK_EQ(session_cmd(&f.s, CMD_RESET_CONNECTION, &m, 1), RET_TARGET_NOT_CONNECTED);
	CHECK_EQ(f.t->n_hw_resets, before + 1);
	CHECK(f.u.target_reset_flag);
	/* InitConnection after mode 0 resets the target through the debug unit */
	CHECK_EQ(session_cmd(&f.s, CMD_INIT_CONNECTION, NULL, 0), RET_SUCC);
	CHECK_EQ(session_rsp(&f.s)[2], 3);
	CHECK(!f.t->running);
	teardown(&f);
}
