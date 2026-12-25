#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "rpi_link.h"

void rpi_link_cfg_default(struct rpi_link_cfg *c)
{
	memset(c, 0, sizeof(*c));
	c->pin_reset = 11;
	c->pin_test = 10;
	c->pin_vpp = 25;
	c->pin_led = -1;
	/* About 3 MHz, close to the 3.76 MHz of the RP2040 firmware. The GPIO
	 * register accesses add to these. */
	c->timing.low_ns = 100;
	c->timing.high_ns = 100;
	c->realtime = true;
	c->cpu = -1;
	c->spi_dev = "/dev/spidev0.0";
	c->spi_hz = 3000000;
}

int rpi_check_pin(int pin, bool optional, const char *what, char *err, size_t errlen)
{
	if (optional && pin < 0)
		return 0;
	if (pin < 0 || pin > GPIO_MAX_PIN) {
		snprintf(err, errlen, "invalid GPIO %d for %s (use 0..%d)", pin, what, GPIO_MAX_PIN);
		return -1;
	}
	return 0;
}

void rpi_aux_init(struct rpi_aux *a, struct rpi_gpio *g, const struct rpi_link_cfg *c)
{
	a->g = g;
	a->pin_vpp = c->pin_vpp;
	a->pin_led = c->pin_led;
	a->vpp_active_low = c->vpp_active_low;
	a->led_active_low = c->led_active_low;
	if (a->pin_vpp >= 0)
		rpi_gpio_output(g, a->pin_vpp, a->vpp_active_low);
	if (a->pin_led >= 0)
		rpi_gpio_output(g, a->pin_led, a->led_active_low);
}

void rpi_aux_vpp(struct rpi_aux *a, bool on)
{
	if (a->pin_vpp >= 0)
		rpi_gpio_write(a->g, a->pin_vpp, on != a->vpp_active_low);
}

void rpi_aux_led(struct rpi_aux *a, bool on)
{
	if (a->pin_led >= 0)
		rpi_gpio_write(a->g, a->pin_led, on != a->led_active_low);
}

bool rpi_realtime_setup(int cpu)
{
	long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
	if (cpu < 0)
		cpu = ncpu > 1 ? (int)ncpu - 1 : 0;
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET(cpu, &set);
	if (sched_setaffinity(0, sizeof(set), &set) != 0) {
		fprintf(stderr, "warning: cannot pin to CPU %d: %s\n", cpu, strerror(errno));
	}
	if (mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
		fprintf(stderr, "warning: mlockall failed: %s\n", strerror(errno));
	}
	struct sched_param sp = { .sched_priority = 80 };
	if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0) {
		fprintf(stderr, "warning: cannot enable SCHED_FIFO (%s); run as root for reliable clock timing\n",
			strerror(errno));
		return false;
	}
	return true;
}
