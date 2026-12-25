/* Register math of the Raspberry Pi GPIO layer, on a fake register file. */
#include <string.h>

#include "../src/rpi/gpio.h"
#include "test.h"

static uint32_t fake[64];

static struct rpi_gpio fake_gpio(bool bcm2711)
{
	memset(fake, 0, sizeof(fake));
	struct rpi_gpio g = { .reg = fake, .fd = -1, .bcm2711 = bcm2711 };
	return g;
}

void test_rpi_gpio_fsel(void)
{
	struct rpi_gpio g = fake_gpio(true);
	for (int pin = 0; pin <= GPIO_MAX_PIN; pin++) {
		rpi_gpio_fsel(&g, pin, GPIO_FSEL_OUT);
		CHECK_EQ(rpi_gpio_get_fsel(&g, pin), GPIO_FSEL_OUT);
	}
	/* GPFSEL1 bits 0-2 = GPIO10, 3-5 = GPIO11 */
	rpi_gpio_fsel(&g, 10, GPIO_FSEL_ALT0);
	rpi_gpio_fsel(&g, 11, GPIO_FSEL_IN);
	CHECK_EQ(fake[1] & 0x3F, 0x04);
	CHECK_EQ(rpi_gpio_get_fsel(&g, 12), GPIO_FSEL_OUT); /* neighbours untouched */
	CHECK_EQ(rpi_gpio_get_fsel(&g, 9), GPIO_FSEL_OUT);
}

void test_rpi_gpio_setclr(void)
{
	struct rpi_gpio g = fake_gpio(true);
	rpi_gpio_write(&g, 11, 1);
	CHECK_EQ(fake[GPSET0], 1u << 11);
	rpi_gpio_write(&g, 25, 0);
	CHECK_EQ(fake[GPCLR0], 1u << 25);
	fake[GPLEV0] = 1u << 10;
	CHECK_EQ(rpi_gpio_read(&g, 10), 1);
	CHECK_EQ(rpi_gpio_read(&g, 11), 0);
}

void test_rpi_gpio_pull_bcm2711(void)
{
	struct rpi_gpio g = fake_gpio(true);
	rpi_gpio_pull(&g, 10, GPIO_PULL_DOWN); /* REG0 bits 20-21 */
	CHECK_EQ(fake[0xE4 / 4], 2u << 20);
	rpi_gpio_pull(&g, 17, GPIO_PULL_UP);   /* REG1 bits 2-3 */
	CHECK_EQ(fake[0xE8 / 4], 1u << 2);
	rpi_gpio_pull(&g, 10, GPIO_PULL_NONE);
	CHECK_EQ(fake[0xE4 / 4], 0);
}
