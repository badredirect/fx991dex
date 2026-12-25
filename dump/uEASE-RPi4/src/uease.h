/*
 * uEASE debugger protocol engine.
 *
 * A port of the command processor of the RP2040 uEASE firmware (which
 * reimplements LAPIS uEASE firmware v3.21) to a hardware independent form:
 * all global state lives in `struct uease`, the target is reached through an
 * ssio_link, and packets are passed in and out as byte buffers. It is used by
 * the USB gadget (talking to the official LAPIS tools) and, in-process, by the
 * command line tool.
 *
 * Packet format (all header fields little endian):
 *   0  u32 magic   "CHRM" (0x4D524843) host->device, "CHPM" (0x4D504843) device->host
 *   4  u8  1
 *   5  u8  packet id (echoed in the response)
 *   6  u48 1 << 40
 *   12 u32 payload size
 *   16 payload: u16 command (big endian), parameters (big endian)
 * Response payload: u16 return code (big endian), data.
 */
#ifndef UEASE_UEASE_H
#define UEASE_UEASE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "link.h"

#define UEASE_HDR_SIZE      16
#define UEASE_MAX_PAYLOAD   0x800
#define UEASE_RSP_MAX       0x630
#define UEASE_PKT_MAX       (UEASE_HDR_SIZE + UEASE_MAX_PAYLOAD)
#define UEASE_MAGIC_CMD     0x4D524843u
#define UEASE_MAGIC_RSP     0x4D504843u
/* Largest data block a MemoryRead response can carry. */
#define UEASE_READ_MAX      (UEASE_RSP_MAX - 4)
/* Largest data block a MemoryWrite request can carry. */
#define UEASE_WRITE_MAX     (UEASE_MAX_PAYLOAD - 11)

/* The firmware's SysTick period: emulation time is counted in these units. */
#define UEASE_TICK_US       79

typedef enum {
	STATE_FAILURE          = 0,
	STATE_ILLEGAL_VDD      = 1,
	STATE_DEVICE_IDLE      = 2,
	STATE_CONNECTION_ERROR = 3,
	STATE_TARGET_IDLE      = 4,
	STATE_BUSY             = 5,
} GLOBAL_STATE;

typedef enum {
	TRG_NOT_CONNECTED   = 0,
	TRG_CONNECTION_INIT = 1,
	TRG_CONNECTED       = -1,
} CONNECTION_STATE;

typedef enum {
	RES_DATA_FLASH_NEAR = 0x3001,
	RES_DATA_MEMORY     = 0x3011,
	RES_DATA_FLASH_FAR  = 0x3021,
	RES_CODE_FLASH_NEAR = 0x3027,
	RES_CODE_FLASH_FAR  = 0x302B,
	RES_R0 = 0x3100, RES_R1, RES_R2, RES_R3, RES_R4, RES_R5, RES_R6, RES_R7,
	RES_R8, RES_R9, RES_R10, RES_R11, RES_R12, RES_R13, RES_R14, RES_R15,
	RES_LR    = 0x3500, RES_ELR1 = 0x3501, RES_ELR2 = 0x3502, RES_ELR3 = 0x3503,
	RES_CSR   = 0x3505, RES_LCSR = 0x3506, RES_ECSR1 = 0x3507, RES_ECSR2 = 0x3508, RES_ECSR3 = 0x3509,
	RES_DSR   = 0x350B, RES_SP = 0x350D, RES_EA = 0x350E,
	RES_PSW   = 0x3600, RES_EPSW1 = 0x3602, RES_EPSW2 = 0x3603, RES_EPSW3 = 0x3604,
	RES_PSW_C = 0x3606, RES_PSW_Z, RES_PSW_S, RES_PSW_OV, RES_PSW_MIE, RES_PSW_HC, RES_PSW_ELEVEL,
	RES_EPSW1_C = 0x360D, RES_EPSW1_Z, RES_EPSW1_S, RES_EPSW1_OV, RES_EPSW1_MIE, RES_EPSW1_HC, RES_EPSW1_ELEVEL,
	RES_EPSW2_C = 0x3614, RES_EPSW2_Z, RES_EPSW2_S, RES_EPSW2_OV, RES_EPSW2_MIE, RES_EPSW2_HC, RES_EPSW2_ELEVEL,
	RES_EPSW3_C = 0x361B, RES_EPSW3_Z, RES_EPSW3_S, RES_EPSW3_OV, RES_EPSW3_MIE, RES_EPSW3_HC, RES_EPSW3_ELEVEL,
	RES_CR0 = 0x3700, RES_CR15 = 0x370F,
	RES_ICE_TYPE         = 0x3F00,
	RES_TRG_NAME         = 0x3F01,
	RES_FIRMWARE_VERSION = 0x3F02,
	RES_HARDWARE_VERSION = 0x3F03,
	RES_OCD_ID           = 0x3F07,
	RES_TRG_ID           = 0x3F09,
	RES_ERROR            = 0x7FFF,
} RESOURCE_NUMBER;

typedef enum {
	RET_SUCC                    = 0,
	RET_TARGET_NOT_CONNECTED    = 1,
	RET_INVALID_PARAM           = 0x6000,
	RET_ADDR_OUT_OF_RANGE       = 0x6001,
	RET_INVALID_RES_NUMBER      = 0x6002,
	RET_PARAM_TOO_LARGE         = 0x6003,
	RET_TOO_MANY_HW_BREAKPOINTS = 0x6011,
	RET_FLASH_VERIFY_FAILURE    = 0x6100,
	RET_BUSY                    = 0x6200,
	RET_NOT_BUSY                = 0x6201,
	RET_TIMEOUT                 = 0x6300,
	RET_RESET_FAILURE           = 0x6302,
	RET_FLASH_TIMEOUT           = 0x6303,
	RET_ERROR                   = 0x6304,
	RET_ILLEGAL_FLASH_VDD       = 0x6305,
	RET_CONNECTION_ERROR        = 0x6307,
	RET_ILLEGAL_VPP             = 0x6308,
	RET_ILLEGAL_VDD             = 0x6309,
	RET_TARGET_INFO_ERROR       = 0x630A,
	RET_TRG_NOT_IN_EMULATION    = 0x630B,
	RET_UNSUPPORTED_TARGET      = 0x630C,
	RET_ISP_VERIFY_FAILURE      = 0x630D,
	RET_INVALID_COMMAND         = 0x6FFF,
} RETCODE;

typedef enum {
	DATA_MODEL_NEAR = 0,
	DATA_MODEL_FAR  = 1,
} DATA_MODEL;

/* Command ids */
enum {
	CMD_START_EMULATION      = 0x0100,
	CMD_STEP_INTO            = 0x0120,
	CMD_STEP_OVER            = 0x0122,
	CMD_RAISE_NMICE          = 0x0140,
	CMD_SYNC_TARGET_STATE    = 0x0150,
	CMD_SYNC_EMULATION_STATE = 0x0152,
	CMD_SET_PC_BREAKPOINT    = 0x0300,
	CMD_CLEAR_PC_BREAKPOINT  = 0x0302,
	CMD_GET_NMICE_SOURCE     = 0x0320,
	CMD_MEMORY_WRITE         = 0x0500,
	CMD_MEMORY_FILL          = 0x0502,
	CMD_GET_MEM_FILL_STATE   = 0x0504,
	CMD_SYNC_MEM_FILL_STATE  = 0x0506,
	CMD_MEMORY_READ          = 0x0510,
	CMD_SET_PC               = 0x0530,
	CMD_GET_PC               = 0x0532,
	CMD_SET_CPU_REGISTER     = 0x0540,
	CMD_GET_CPU_REGISTER     = 0x0542,
	CMD_RESET_AND_BREAK      = 0x0700,
	CMD_RESET_CONNECTION     = 0x0706,
	CMD_UNINIT_CONNECTION    = 0x0708,
	CMD_GET_INFO             = 0x0A00,
	CMD_SET_DATA_MODEL       = 0x0A01,
	CMD_PARSE_OLD_TARGET_ID  = 0x0A03,
	CMD_SET_TARGET_INFO      = 0x0A04,
	CMD_PARSE_NEW_TARGET_ID  = 0x0A05,
	CMD_INIT_CONNECTION      = 0x00FD,
	CMD_INITIALIZE_FLASH     = 0x1210,
	CMD_FLASH_BLOCK_ERASE    = 0x1212,
	CMD_INPUT_PASSWORD       = 0x1230,
	CMD_SYNC_LOCK_STATE      = 0x1232,
	CMD_UPDATE_FIRMWARE      = 0x1400,
};

/* Decoded target ID words (regs 0x40-0x43, 0x50-0x53). */
struct target_id {
	uint16_t w[8];
	unsigned revision, model;
	unsigned rom_read, rom_program, category, id_version;
	unsigned core_rev;
	unsigned near_l, far_l, near_h, far_h;
	unsigned block_size_code;
	bool internal_clock, internal_vpp, memory_model, locked_init_disabled;
	unsigned flash_characteristics;
	unsigned rom_window_end;
	unsigned sector_size, mask_option_size_code, test_area_size_code;
	unsigned copro_id, extra_info;
	bool extra_flag;
};
void target_id_decode(struct target_id *id);

typedef struct {
	uint32_t start, end;
} code_block;

#define UEASE_MAX_BLOCKS 0x100

typedef struct {
	uint16_t rom_window_start;
	uint16_t rom_window_end;
	bool rom_read_enabled;
	bool locked_flash_init_disabled;
	bool memory_model;
	uint8_t flash_characteristics;
	uint32_t block_size;
	uint16_t block_num_far;
	uint16_t block_num_near;
	uint8_t core_rev;
	char name[16];
	uint16_t breakpoint_num;
	uint32_t flash_pwd_addr;
	uint32_t mask_option_addr;
	uint32_t test_area_addr;
	uint16_t mask_option_size;
	uint16_t test_area_size;
	code_block blocks[UEASE_MAX_BLOCKS];
} target_info;

struct uease_options {
	bool test_area_write;          /* FLASH_ENABLE_TEST_AREA_WRITE */
	bool write_verify;             /* FLASH_ENABLE_WRITE_VERIFY */
	bool fill_mask_option_on_init; /* FLASH_FILL_MASK_OPTION_ON_INIT */
	unsigned password_input_max;   /* PASSWORD_INPUT_CNT_MAX */
	unsigned prog_timeout_us;      /* per flash word */
	unsigned erase_timeout_us;
	unsigned exec_timeout_us;      /* per executed instruction pair */
	unsigned hw_reset_ms;          /* RESET_N low time of a hardware reset */
};

typedef struct uease {
	ssio_link *link;
	struct uease_options opt;

	GLOBAL_STATE state;
	CONNECTION_STATE conn;
	uint16_t ocd_id;
	uint16_t password_input_cnt;
	uint16_t nmice_flag;
	uint16_t nmice_control;
	uint16_t mem_fill_retcode;
	uint32_t mem_fill_end_addr;
	uint32_t emulation_time;
	bool target_running;
	bool target_reset_flag;
	bool target_available;
	bool mem_fill_available;

	uint16_t fcon_addr;
	uint16_t l2hbit, h2lbit;
	DATA_MODEL data_model;
	uint32_t dsr_addr;

	uint16_t er0_backup, ea_backup;
	uint8_t dsr_backup, psw_backup, fcon_backup;

	struct target_id id;
	target_info info;
	uint8_t info_state;

	uint16_t password_buf[10];
	uint8_t fill_buf[0x4000];

	uint8_t pending_id;
	uint8_t rx[UEASE_PKT_MAX]; /* last received packet */
	uint8_t rsp[UEASE_RSP_MAX];
	uint32_t rsp_size;

	bool reboot_requested; /* ResetConnection mode 2 */
	uint64_t tick_last_us;
	int verbose;
} uease;

void uease_default_options(struct uease_options *o);
/* Initialise all state (power-on). The link must stay valid. */
void uease_init(uease *u, ssio_link *link, const struct uease_options *opt);
/* The USB host reset the bus (or deconfigured the device). */
void uease_bus_reset(uease *u);
/*
 * Process one command packet `pkt` of `len` bytes. Writes the response packet
 * to `tx` (room for UEASE_HDR_SIZE + UEASE_RSP_MAX bytes) and returns its
 * length. If u->reboot_requested is set afterwards, send the response and
 * then call uease_reboot().
 */
size_t uease_handle_packet(uease *u, const uint8_t *pkt, size_t len, uint8_t *tx);
void uease_reboot(uease *u);
/* Background work of the firmware main loop; call often while idle. */
void uease_poll(uease *u);

const char *uease_cmd_name(unsigned cmd);
const char *uease_ret_name(unsigned ret);

/* Big-endian helpers used by the protocol and its clients. */
static inline uint16_t be16(const uint8_t *p) { return (uint16_t)((p[0] << 8) | p[1]); }
static inline uint32_t be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static inline void put_be16(uint8_t *p, unsigned v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static inline uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

#endif
