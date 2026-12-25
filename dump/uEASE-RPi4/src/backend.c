#include "backend.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "sim/sim_link.h"

const char backend_usage[] =
	"  -b, --backend B       gpio (default), spi, sim, simpins\n"
	"      --reset-pin N     BCM GPIO of RESET_N (default 11)\n"
	"      --test-pin N      BCM GPIO of TEST (default 10)\n"
	"      --vpp-pin N       BCM GPIO switching VPP, -1 = none (default 25)\n"
	"      --vpp-active-low  VPP control is active low\n"
	"      --led-pin N       activity LED, -1 = none (default)\n"
	"      --led-active-low  LED is active low\n"
	"      --clk-low-ns N    gpio: minimum clock low time (default 100)\n"
	"      --clk-high-ns N   gpio: minimum clock high time (default 100)\n"
	"      --no-rt           gpio: no real-time scheduling\n"
	"      --cpu N           gpio: CPU to run on (default: the last one)\n"
	"      --spi-dev PATH    spi: device (default /dev/spidev0.0)\n"
	"      --spi-hz N        spi: clock (default 3000000)\n"
	"      --sim-model M     sim: ml610411 (default) or newid128k\n"
	"      --sim-flash FILE  sim: keep the simulated flash in FILE\n";

bool parse_u32(const char *s, uint32_t *out)
{
	char *end;
	errno = 0;
	if (*s == '-')
		return false;
	unsigned long long v = strtoull(s, &end, 0);
	if (end == s || errno)
		return false;
	if (*end == 'k' || *end == 'K') {
		v *= 1024;
		end++;
	}
	if (*end || v > 0xFFFFFFFFull)
		return false;
	*out = (uint32_t)v;
	return true;
}

static bool parse_pin(const char *s, int *out, bool optional)
{
	char *end;
	errno = 0;
	long v = strtol(s, &end, 0);
	if (end == s || *end || errno || v > 57 || v < (optional ? -1 : 0))
		return false;
	*out = (int)v;
	return true;
}

void backend_defaults(struct backend *b)
{
	memset(b, 0, sizeof(*b));
	b->name = "gpio";
	rpi_link_cfg_default(&b->rpi);
	b->sim_model = "ml610411";
}

static int bad(const char *what, const char *arg)
{
	fprintf(stderr, "invalid value for %s: '%s'\n", what, arg);
	return -1;
}

int backend_option(struct backend *b, int c, const char *arg)
{
	uint32_t u;
	switch (c) {
	case BO_BACKEND:
		if (strcmp(arg, "gpio") && strcmp(arg, "spi") && strcmp(arg, "sim") && strcmp(arg, "simpins"))
			return bad("--backend (gpio, spi, sim, simpins)", arg);
		b->name = arg;
		return 1;
	case BO_RESET_PIN: return parse_pin(arg, &b->rpi.pin_reset, false) ? 1 : bad("--reset-pin", arg);
	case BO_TEST_PIN: return parse_pin(arg, &b->rpi.pin_test, false) ? 1 : bad("--test-pin", arg);
	case BO_VPP_PIN: return parse_pin(arg, &b->rpi.pin_vpp, true) ? 1 : bad("--vpp-pin", arg);
	case BO_LED_PIN: return parse_pin(arg, &b->rpi.pin_led, true) ? 1 : bad("--led-pin", arg);
	case BO_VPP_LOW: b->rpi.vpp_active_low = true; return 1;
	case BO_LED_LOW: b->rpi.led_active_low = true; return 1;
	case BO_CLK_LOW:
		if (!parse_u32(arg, &u) || u > 1000000)
			return bad("--clk-low-ns", arg);
		b->rpi.timing.low_ns = u;
		return 1;
	case BO_CLK_HIGH:
		if (!parse_u32(arg, &u) || u > 1000000)
			return bad("--clk-high-ns", arg);
		b->rpi.timing.high_ns = u;
		return 1;
	case BO_NO_RT: b->rpi.realtime = false; return 1;
	case BO_CPU:
		if (!parse_u32(arg, &u) || u > 1023)
			return bad("--cpu", arg);
		b->rpi.cpu = (int)u;
		return 1;
	case BO_SPI_DEV: b->rpi.spi_dev = arg; return 1;
	case BO_SPI_HZ:
		if (!parse_u32(arg, &u) || u < 1000)
			return bad("--spi-hz", arg);
		b->rpi.spi_hz = u;
		return 1;
	case BO_SIM_MODEL:
		if (!sim_model_find(arg))
			return bad("--sim-model (ml610411, newid128k)", arg);
		b->sim_model = arg;
		return 1;
	case BO_SIM_FLASH: b->sim_flash = arg; return 1;
	default: return 0;
	}
}

ssio_link *backend_open(struct backend *b)
{
	char err[256] = "";
	if (!strcmp(b->name, "sim") || !strcmp(b->name, "simpins")) {
		b->sim = sim_target_new(sim_model_find(b->sim_model));
		if (!b->sim) {
			fprintf(stderr, "out of memory\n");
			return NULL;
		}
		if (b->sim_flash && access(b->sim_flash, F_OK) == 0 && sim_target_load_flash(b->sim, b->sim_flash)) {
			fprintf(stderr, "cannot load %s\n", b->sim_flash);
			backend_close(b);
			return NULL;
		}
		b->link = !strcmp(b->name, "sim") ? sim_link_open(b->sim) : simpins_link_open(b->sim, &b->rpi.timing);
	} else if (!strcmp(b->name, "gpio")) {
		b->link = gpio_link_open(&b->rpi, err, sizeof(err));
	} else {
		b->link = spi_link_open(&b->rpi, err, sizeof(err));
	}
	if (!b->link)
		fprintf(stderr, "%s backend: %s\n", b->name, err[0] ? err : "cannot open");
	return b->link;
}

void backend_close(struct backend *b)
{
	if (b->link) {
		ssio_close(b->link);
		b->link = NULL;
	}
	if (b->sim) {
		if (b->sim_flash && sim_target_save_flash(b->sim, b->sim_flash))
			fprintf(stderr, "cannot save %s\n", b->sim_flash);
		sim_target_free(b->sim);
		b->sim = NULL;
	}
}
