/* Tests of the bit-bang engine against the pin-level wire model. */
#include "../src/sim/sim_link.h"
#include "test.h"

static ssio_link *open_pins(sim_target **tp)
{
	sim_target *t = sim_target_new(sim_model_find("ml610411"));
	*tp = t;
	return simpins_link_open(t, NULL);
}

void test_simpins_roundtrip(void)
{
	sim_target *t;
	ssio_link *l = open_pins(&t);

	/* OCD is disabled after power-up until the 0xAAFE key is written. */
	CHECK_EQ(ssio_read(l, 0x00), 0);
	ssio_write(l, 0x00, 0xAAFE);
	CHECK_EQ(ssio_read(l, 0x00) & 0xFF80, 0x480);

	/* Registers without behaviour store the written value. */
	static const uint16_t pats[] = { 0x0000, 0xFFFF, 0xA5A5, 0x5A5A, 0x8001, 0x1234 };
	for (uint8_t reg = 0x10; reg < 0x20; reg++) {
		if (reg == 0x16 || reg == 0x1F)
			continue; /* read-only counters */
		for (size_t i = 0; i < sizeof(pats) / sizeof(pats[0]); i++) {
			uint16_t v = (uint16_t)(pats[i] ^ (reg * 0x0101));
			ssio_write(l, reg, v);
			CHECK_EQ(ssio_read(l, reg), v);
			CHECK_EQ(t->regs[reg], v);
		}
	}
	/* ID registers come back MSB-first intact. */
	CHECK_EQ(ssio_read(l, 0x40), 0x4110);
	CHECK_EQ(ssio_read(l, 0x43), 0x1F18);

	ssio_close(l);
	sim_target_free(t);
}

void test_simpins_wire_clean(void)
{
	sim_target *t;
	ssio_link *l = open_pins(&t);
	ssio_write(l, 0x00, 0xAAFE);
	for (int i = 0; i < 2000; i++) {
		ssio_write(l, 0x12, (uint16_t)i);
		(void)ssio_read(l, 0x12);
	}
	const struct sim_wire_stats *st = simpins_stats(l);
	CHECK_EQ(st->protocol_errors, 0);
	CHECK_EQ(st->contention, 0);
	CHECK_EQ(st->resets, 0);
	CHECK_EQ(st->transactions, 4001);
	CHECK(st->max_low_ns < 1000); /* the clock never stays low long */
	ssio_close(l);
	sim_target_free(t);
}

void test_simpins_hw_reset(void)
{
	sim_target *t;
	ssio_link *l = open_pins(&t);
	ssio_write(l, 0x00, 0xAAFE);
	CHECK(t->ocd_enabled);
	ssio_hw_reset(l, 100);
	CHECK_EQ(simpins_stats(l)->resets, 1);
	CHECK(!t->ocd_enabled);
	CHECK_EQ(t->n_hw_resets, 1);
	/* The link keeps working after the reset. */
	ssio_write(l, 0x00, 0xAAFE);
	CHECK_EQ(ssio_read(l, 0x00) & 0xFF80, 0x480);
	CHECK_EQ(simpins_stats(l)->protocol_errors, 0);
	ssio_close(l);
	sim_target_free(t);
}

void test_sim_vs_simpins_equivalent(void)
{
	/* The same access sequence on both links gives the same results. */
	sim_target *a = sim_target_new(sim_model_find("newid128k"));
	sim_target *b = sim_target_new(sim_model_find("newid128k"));
	ssio_link *la = sim_link_open(a);
	ssio_link *lb = simpins_link_open(b, NULL);
	ssio_write(la, 0, 0xAAFE);
	ssio_write(lb, 0, 0xAAFE);
	for (uint8_t reg = 0x40; reg < 0x54; reg++)
		CHECK_EQ(ssio_read(la, reg), ssio_read(lb, reg));
	ssio_close(la);
	ssio_close(lb);
	sim_target_free(a);
	sim_target_free(b);
}
