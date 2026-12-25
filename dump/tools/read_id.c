/* Read all accessible OCD registers from a locked LAPIS chip.
 * Build it with the Makefile in this directory (`make read_id`). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "rpi_link.h"
#include "bitbang.h"

struct rpi_gpio g;
char err[200];

static void p_clk(void *c, int level) {
    struct rpi_gpio *gp = c;
    gp->reg[level ? 7 : 10] = (1u << 5);
    if (!level) (void)gp->reg[13];
}
static void p_dout(void *c, int level) {
    struct rpi_gpio *gp = c;
    gp->reg[level ? 7 : 10] = (1u << 13);
}
static void p_ddir(void *c, int out) {
    rpi_gpio_fsel((struct rpi_gpio *)c, 13, out ? 1 : 0);
}
static int p_din(void *c) {
    return (((struct rpi_gpio *)c)->reg[13] >> 13) & 1;
}
static void p_delay(void *c, unsigned ns) {
    (void)c;
    for (volatile unsigned i = 0; i < ns / 13; i++);
}

static void hw_reset(void) {
    rpi_gpio_write(&g, 5, 0);
    usleep(10000);
    rpi_gpio_write(&g, 5, 1);
    usleep(1000);
}

int main(int argc, char **argv) {
    unsigned low_ns = 80, high_ns = 80;
    if (argc > 1) low_ns = atoi(argv[1]);
    if (argc > 2) high_ns = atoi(argv[2]);

    if (rpi_gpio_open(&g, err, sizeof(err))) {
        fprintf(stderr, "gpio: %s\n", err);
        return 1;
    }

    rpi_gpio_output(&g, 5, 1);
    rpi_gpio_pull(&g, 13, 2);
    rpi_gpio_output(&g, 13, 0);
    usleep(1000);

    struct bb_pins pins = { p_clk, p_dout, p_ddir, p_din, p_delay, NULL };
    struct bb_timing timing = { low_ns, high_ns };

    hw_reset();

    // Read all standard OCD registers 0x00-0x6F
    printf("OCD register dump (locked chip):\n");
    printf("      ");
    for (int c = 0; c < 16; c++) printf(" %02X ", c);
    printf("\n");
    printf("      ");
    for (int c = 0; c < 16; c++) printf("----");
    printf("\n");

    for (int r = 0; r <= 0x6F; r++) {
        if (r % 16 == 0) printf("0x%02X: ", r);
        uint16_t v = bb_reg_read(&pins, &g, &timing, r);
        printf(" %04X", v);
        if (r % 16 == 15) printf("\n");
    }
    printf("\n");

    // Also try password input registers
    printf("\nPassword input register test:\n");
    // Write test pattern to password registers and read back
    uint8_t pw_regs[] = {0x44, 0x45, 0x46, 0x47, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F};
    printf("Before write:\n");
    for (int i = 0; i < 10; i++) {
        uint16_t v = bb_reg_read(&pins, &g, &timing, pw_regs[i]);
        printf("  reg 0x%02X = 0x%04X\n", pw_regs[i], v);
    }

    // Write all-ones (default password)
    for (int i = 0; i < 10; i++)
        bb_reg_write(&pins, &g, &timing, pw_regs[i], 0xFFFF);

    printf("After writing 0xFFFF:\n");
    for (int i = 0; i < 10; i++) {
        uint16_t v = bb_reg_read(&pins, &g, &timing, pw_regs[i]);
        printf("  reg 0x%02X = 0x%04X\n", pw_regs[i], v);
    }

    // Read lock state again
    uint16_t lock = bb_reg_read(&pins, &g, &timing, 0x48);
    printf("\nLock reg 0x48 after password attempt: 0x%04X %s\n",
           lock, lock ? "(still locked)" : "(UNLOCKED!)");

    // Clean up
    rpi_gpio_fsel(&g, 13, 0);
    rpi_gpio_write(&g, 5, 1);
    rpi_gpio_fsel(&g, 5, 0);
    rpi_gpio_pull(&g, 5, 1);
    rpi_gpio_close(&g);
    return 0;
}