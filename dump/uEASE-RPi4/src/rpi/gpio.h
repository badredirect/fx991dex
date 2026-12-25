/*
 * Direct GPIO register access on Raspberry Pi (BCM2835/6/7 and BCM2711 /
 * Raspberry Pi 4) through /dev/gpiomem. Only header GPIOs 0..27 are used, so
 * every pin lives in bank 0 and one 32-bit SET/CLR/LEV register suffices.
 *
 * The Raspberry Pi 5 (BCM2712 + RP1) has a different GPIO block and is not
 * supported by this file.
 */
#ifndef UEASE_RPI_GPIO_H
#define UEASE_RPI_GPIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define GPIO_FSEL_IN   0
#define GPIO_FSEL_OUT  1
#define GPIO_FSEL_ALT0 4

#define GPIO_PULL_NONE 0
#define GPIO_PULL_UP   1
#define GPIO_PULL_DOWN 2

#define GPIO_MAX_PIN 27

/* Register word offsets */
#define GPSET0 (0x1C / 4)
#define GPCLR0 (0x28 / 4)
#define GPLEV0 (0x34 / 4)

struct rpi_gpio {
	volatile uint32_t *reg;
	int fd;
	bool bcm2711;
};

int rpi_gpio_open(struct rpi_gpio *g, char *err, size_t errlen);
void rpi_gpio_close(struct rpi_gpio *g);
void rpi_gpio_fsel(struct rpi_gpio *g, int pin, unsigned fn);
unsigned rpi_gpio_get_fsel(struct rpi_gpio *g, int pin);
void rpi_gpio_pull(struct rpi_gpio *g, int pin, unsigned pull);

static inline void rpi_gpio_write(struct rpi_gpio *g, int pin, int level)
{
	g->reg[level ? GPSET0 : GPCLR0] = 1u << pin;
}

static inline int rpi_gpio_read(struct rpi_gpio *g, int pin)
{
	return (int)((g->reg[GPLEV0] >> pin) & 1u);
}

/* Set a pin up as output at a given level without glitching. */
void rpi_gpio_output(struct rpi_gpio *g, int pin, int level);

#endif
