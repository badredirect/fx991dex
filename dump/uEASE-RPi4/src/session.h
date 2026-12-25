/*
 * Host-side use of the uEASE protocol engine, in-process: what the official
 * LAPIS tools would send over USB, the command line tool sends straight into
 * uease_handle_packet(). This keeps a single implementation of the target
 * access logic for both front ends.
 */
#ifndef UEASE_SESSION_H
#define UEASE_SESSION_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "uease.h"

enum mem_space {
	SPACE_CODE,       /* code flash: RES_CODE_FLASH_NEAR/FAR */
	SPACE_DATA_FLASH, /* RES_DATA_FLASH_NEAR/FAR */
	SPACE_DATA,       /* data memory: RES_DATA_MEMORY */
};

struct session {
	uease *u;
	uint8_t next_id;
	uint8_t tx[UEASE_PKT_MAX];
	uint8_t rx[UEASE_HDR_SIZE + UEASE_RSP_MAX];
	size_t rx_len;
	unsigned last_rc;
	FILE *log;     /* progress and diagnostics, may be NULL */
	bool progress; /* print a progress bar for long operations */

	/* Filled by session_connect() */
	bool connected;
	bool locked;
	bool new_id_format;
	struct target_id id;
};

/* Send a command. `params` is the payload after the 2-byte command id.
 * Returns the response's return code. */
unsigned session_cmd(struct session *s, unsigned cmd, const uint8_t *params, size_t n);
/* Response payload of the last command (starts with the return code). */
const uint8_t *session_rsp(struct session *s);
size_t session_rsp_len(struct session *s);

struct connect_opts {
	bool hw_reset;        /* reset the target through RESET_N before connecting */
	int id_format;        /* 0 auto, 1 old (4 words), 2 new (8 words) */
	const uint16_t *password;
	unsigned password_words;
};

/* Connect, halt the target, identify it. Returns 0 or a uEASE return code. */
unsigned session_connect(struct session *s, const struct connect_opts *o);
/* Leave the target: run=true restarts it from its reset vector and
 * releases the debug unit, run=false leaves it halted. */
unsigned session_disconnect(struct session *s, bool run);

unsigned session_read(struct session *s, enum mem_space sp, uint32_t addr, uint8_t *buf, uint32_t len);
/* Program flash (code or data flash); the area must have been erased. */
unsigned session_write(struct session *s, enum mem_space sp, uint32_t addr, const uint8_t *buf, uint32_t len);
unsigned session_erase_block(struct session *s, uint32_t addr);
unsigned session_chip_erase(struct session *s);

/* Code flash size in bytes from the target ID. */
uint32_t session_flash_size(struct session *s);
const target_info *session_info(struct session *s);

#endif
