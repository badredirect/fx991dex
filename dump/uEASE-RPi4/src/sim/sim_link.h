#ifndef UEASE_SIM_LINK_H
#define UEASE_SIM_LINK_H

#include "../bitbang.h"
#include "../link.h"
#include "sim_target.h"

/* Pin-level wire model statistics (simpins backend). */
struct sim_wire_stats {
	unsigned protocol_errors; /* host not driving TEST while the target samples it */
	unsigned contention;      /* host and target driving TEST at the same time */
	unsigned resets;          /* RESET_N low pulses long enough to reset the target */
	uint64_t max_low_ns;      /* longest clock-low phase inside a transaction */
	unsigned transactions;
};

/* Register-level simulator link (no wire model). */
ssio_link *sim_link_open(sim_target *t);

/* Bit-bang engine driving a pin-level wire model of the target. */
ssio_link *simpins_link_open(sim_target *t, const struct bb_timing *timing);
const struct sim_wire_stats *simpins_stats(ssio_link *l);

sim_target *sim_link_target(ssio_link *l);

#endif
