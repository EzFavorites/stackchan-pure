/* Host-side test for bsp_power_vbat_raw_to_mv — the pure AXP2101 VBAT
 * ADC -> millivolt conversion.
 *
 * Basis (AXP2101 Datasheet V1.4 §6.10, §6.13.2.30-31): the low-speed
 * 14-bit SAR ADC reads VBAT at 1 mV/LSB. The 14 bits are split across
 * REG 0x34[5:0] (vbat[13:8]) and REG 0x35[7:0] (vbat[7:0]); the top two
 * bits of 0x34 (ch_dbg_en[1:0]) must be masked. Table 6-5's 0x1FFF =
 * 8.191 V row is the practical single-cell ceiling — the register itself
 * is 14 bits (full-scale 0x3FFF = 16383 mV), exactly how M5Unified
 * readRegister14 and Apache NuttX axp2101_getadc (0x3F high mask) read it.
 * Covers zero, full-scale, typical 3.7/4.2 V cells, and the debug mask. */
#include <stdint.h>
#include <stdio.h>

#include "bsp_power_vbat.h"

static int failures;

static void check(uint16_t got, uint16_t want, const char *what)
{
    if (got != want) {
        ++failures;
        printf("  FAIL: %s (got %u, want %u)\n", what, (unsigned)got,
               (unsigned)want);
    }
}

int main(void)
{
    /* Zero: 0x0000 -> 0 mV. */
    check(bsp_power_vbat_raw_to_mv(0x00, 0x00), 0, "zero");

    /* Full-scale 14-bit: 0x3F/0xFF -> 0x3FFF = 16383 mV. */
    check(bsp_power_vbat_raw_to_mv(0x3F, 0xFF), 16383, "full-scale 14-bit");

    /* Datasheet Table 6-5 ceiling: 0x1FFF -> 8191 mV (8.191 V). */
    check(bsp_power_vbat_raw_to_mv(0x1F, 0xFF), 8191, "0x1FFF ceiling");

    /* Typical single-cell voltages (1 mV/LSB). */
    /* 3.7 V = 3700 -> raw 0x0E74: hi=0x0E, lo=0x74. */
    check(bsp_power_vbat_raw_to_mv(0x0E, 0x74), 3700, "3.7 V");
    /* 4.2 V = 4200 -> raw 0x1068: hi=0x10, lo=0x68. */
    check(bsp_power_vbat_raw_to_mv(0x10, 0x68), 4200, "4.2 V");

    /* Low-byte overflow rolls into the high byte (0x0FFF -> 4095). */
    check(bsp_power_vbat_raw_to_mv(0x0F, 0xFF), 4095, "low-byte rollover");

    /* ch_dbg_en debug field in 0x34 bits 7:6 must be masked: a value with
     * the debug bits set still converts to the same voltage. */
    check(bsp_power_vbat_raw_to_mv(0x8E, 0x74), 3700,
          "debug-channel mask (3.7 V)");
    check(bsp_power_vbat_raw_to_mv(0xC0, 0x00), 0, "debug-channel mask zero");
    check(bsp_power_vbat_raw_to_mv(0xFF, 0xFF), 16383,
          "debug-channel mask full-scale");

    /* Bit 5 of the high byte is part of vbat[13:8] and stays counted. */
    check(bsp_power_vbat_raw_to_mv(0x20, 0x00), 8192, "high bit 5");
    /* Only bit 6 (0x40) is outside the 14-bit field. */
    check(bsp_power_vbat_raw_to_mv(0x40, 0x00), 0, "0x34 bit 6 ignored");

    if (failures == 0) {
        printf("bsp_power_vbat: all %d checks passed\n", 13);
        return 0;
    }
    fprintf(stderr, "bsp_power_vbat: %d failure(s)\n", failures);
    return 1;
}
