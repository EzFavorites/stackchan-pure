/*
 * Pure AXP2101 battery-voltage ADC conversion (host-testable, no IDF).
 *
 * Formula basis — AXP2101 Datasheet V1.4 (X-Powers), §6.10 Table 6-5 and
 * §6.13.2.30-31:
 *   the low-speed 14-bit SAR ADC reads VBAT as a 14-bit value at 1 mV per
 *   LSB (0000H = 0 mV, 1FFFH = 8.191 V). The 14 bits are split across
 *   REG 0x34 (vbat_h, vbat[13:8] in bits 5:0) and REG 0x35 (vbat_l,
 *   vbat[7:0]). The top two bits of 0x34 (bits 7:6) are the debug
 *   channel-select field (ch_dbg_en[1:0]) and must be masked off.
 *
 * The same 1 mV/LSB is used by Apache NuttX drivers/power/battery/axp2101.c
 * ("ADC results are 14 bits, 1 mV per LSB for the voltage channels") and by
 * M5Unified AXP2101_Class.inl (getBatteryVoltage = raw / 1000.0f volts).
 * The common 1.25 mV/LSB figure applies to the AXP192, NOT the AXP2101.
 */

#include <stdint.h>

#include "bsp_power_vbat.h"

#define AXP2101_VBAT_HIGH_MASK 0x3Fu /* REG 0x34 bits 5:0 = vbat[13:8] */
#define AXP2101_VBAT_LSB_MV    1u    /* datasheet §6.10: 1 mV per LSB */

uint16_t bsp_power_vbat_raw_to_mv(uint8_t hi, uint8_t lo)
{
    uint16_t raw =
        (uint16_t)(((uint16_t)(hi & AXP2101_VBAT_HIGH_MASK) << 8) | lo);
    return (uint16_t)(raw * AXP2101_VBAT_LSB_MV);
}
