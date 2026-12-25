#define _GNU_SOURCE
#include "gpio.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "../link.h"

#define GPPUD      (0x94 / 4)
#define GPPUDCLK0  (0x98 / 4)
#define GPIO_PUP_PDN_CNTRL_REG0 (0xE4 / 4)

/* Read /proc/device-tree/compatible (a list of NUL-separated strings). */
static bool dt_compatible(const char *what)
{
	char buf[512];
	int fd = open("/proc/device-tree/compatible", O_RDONLY);
	if (fd < 0)
		return false;
	ssize_t n = read(fd, buf, sizeof(buf) - 1);
	close(fd);
	if (n <= 0)
		return false;
	buf[n] = 0;
	for (ssize_t i = 0; i < n; i += (ssize_t)strlen(buf + i) + 1)
		if (strstr(buf + i, what))
			return true;
	return false;
}

int rpi_gpio_open(struct rpi_gpio *g, char *err, size_t errlen)
{
	memset(g, 0, sizeof(*g));
	g->fd = -1;
	if (dt_compatible("brcm,bcm2712")) {
		snprintf(err, errlen, "Raspberry Pi 5 (BCM2712/RP1) GPIO is not supported, use a Raspberry Pi 4");
		return -1;
	}
	g->bcm2711 = dt_compatible("brcm,bcm2711");
	g->fd = open("/dev/gpiomem", O_RDWR | O_SYNC | O_CLOEXEC);
	if (g->fd < 0) {
		snprintf(err, errlen, "cannot open /dev/gpiomem: %s (are you in the 'gpio' group?)", strerror(errno));
		return -1;
	}
	void *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, g->fd, 0);
	if (p == MAP_FAILED) {
		snprintf(err, errlen, "cannot map /dev/gpiomem: %s", strerror(errno));
		close(g->fd);
		g->fd = -1;
		return -1;
	}
	g->reg = p;
	return 0;
}

void rpi_gpio_close(struct rpi_gpio *g)
{
	if (g->reg)
		munmap((void *)g->reg, 4096);
	if (g->fd >= 0)
		close(g->fd);
	g->reg = NULL;
	g->fd = -1;
}

void rpi_gpio_fsel(struct rpi_gpio *g, int pin, unsigned fn)
{
	volatile uint32_t *r = &g->reg[pin / 10];
	unsigned sh = (unsigned)(pin % 10) * 3;
	*r = (*r & ~(7u << sh)) | ((fn & 7u) << sh);
}

unsigned rpi_gpio_get_fsel(struct rpi_gpio *g, int pin)
{
	return (g->reg[pin / 10] >> ((pin % 10) * 3)) & 7u;
}

void rpi_gpio_pull(struct rpi_gpio *g, int pin, unsigned pull)
{
	if (g->bcm2711) {
		/* 2 bits per pin: 0 none, 1 up, 2 down */
		volatile uint32_t *r = &g->reg[GPIO_PUP_PDN_CNTRL_REG0 + pin / 16];
		unsigned sh = (unsigned)(pin % 16) * 2;
		*r = (*r & ~(3u << sh)) | ((pull & 3u) << sh);
	} else {
		/* Legacy sequence: GPPUD 0 off, 1 down, 2 up, then clock it in. */
		unsigned v = pull == GPIO_PULL_UP ? 2 : pull == GPIO_PULL_DOWN ? 1 : 0;
		g->reg[GPPUD] = v;
		mono_spin_ns(10000);
		g->reg[GPPUDCLK0] = 1u << pin;
		mono_spin_ns(10000);
		g->reg[GPPUD] = 0;
		g->reg[GPPUDCLK0] = 0;
	}
}

void rpi_gpio_output(struct rpi_gpio *g, int pin, int level)
{
	rpi_gpio_write(g, pin, level);
	rpi_gpio_fsel(g, pin, GPIO_FSEL_OUT);
	rpi_gpio_write(g, pin, level);
}
