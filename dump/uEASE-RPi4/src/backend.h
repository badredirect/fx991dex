/*
 * Backend selection shared by the command line tool and the USB gadget:
 * which SSIO link to open (gpio, spi, sim, simpins) and its options.
 */
#ifndef UEASE_BACKEND_H
#define UEASE_BACKEND_H

#include <getopt.h>
#include <stdbool.h>
#include <stdio.h>

#include "link.h"
#include "rpi/rpi_link.h"
#include "sim/sim_target.h"

struct backend {
	const char *name; /* gpio, spi, sim, simpins */
	struct rpi_link_cfg rpi;
	const char *sim_model;
	const char *sim_flash; /* load at open (if present), save at close */
	sim_target *sim;
	ssio_link *link;
};

/* getopt_long option codes 0x200.. and the long options to splice into a
 * program's option table. */
enum {
	BO_BACKEND = 'b',
	BO_RESET_PIN = 0x200, BO_TEST_PIN, BO_VPP_PIN, BO_VPP_LOW, BO_LED_PIN, BO_LED_LOW, BO_CLK_LOW, BO_CLK_HIGH,
	BO_NO_RT, BO_CPU, BO_SPI_DEV, BO_SPI_HZ, BO_SIM_MODEL, BO_SIM_FLASH,
};
#define BACKEND_LONG_OPTIONS                                                  \
	{ "backend", required_argument, 0, BO_BACKEND },                      \
	{ "reset-pin", required_argument, 0, BO_RESET_PIN },                  \
	{ "test-pin", required_argument, 0, BO_TEST_PIN },                    \
	{ "vpp-pin", required_argument, 0, BO_VPP_PIN },                      \
	{ "vpp-active-low", no_argument, 0, BO_VPP_LOW },                     \
	{ "led-pin", required_argument, 0, BO_LED_PIN },                      \
	{ "led-active-low", no_argument, 0, BO_LED_LOW },                     \
	{ "clk-low-ns", required_argument, 0, BO_CLK_LOW },                   \
	{ "clk-high-ns", required_argument, 0, BO_CLK_HIGH },                 \
	{ "no-rt", no_argument, 0, BO_NO_RT },                                \
	{ "cpu", required_argument, 0, BO_CPU },                              \
	{ "spi-dev", required_argument, 0, BO_SPI_DEV },                      \
	{ "spi-hz", required_argument, 0, BO_SPI_HZ },                        \
	{ "sim-model", required_argument, 0, BO_SIM_MODEL },                  \
	{ "sim-flash", required_argument, 0, BO_SIM_FLASH }
#define BACKEND_SHORT_OPTIONS "b:"

extern const char backend_usage[];

void backend_defaults(struct backend *b);
/* Handle option `c`. Returns 1 if handled, 0 if not a backend option,
 * -1 on an invalid value (message printed). */
int backend_option(struct backend *b, int c, const char *arg);
/* Open the link; prints an error and returns NULL on failure. */
ssio_link *backend_open(struct backend *b);
void backend_close(struct backend *b);

bool parse_u32(const char *s, uint32_t *out); /* decimal, 0x.., optional k suffix */

#endif
