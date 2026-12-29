#pragma once

#include <stdint.h>

/*
 * Pure AXP2101 VBAT ADC -> millivolt conversion (host-testable, no IDF).
 *
 * AXP2101 Datasheet V1.4 (X-Powers), §6.10 Table 6-5 and §6.13.2.30-31:
 * the low-speed 14-bit SAR ADC reads VBAT at 1 mV per LSB (0000H = 0 mV,
 * 1FFFH = 8.191 V). The 14 bits are split across REG 0x34 (vbat_h,
 * vbat[13:8] in bits 5:0) and REG 0x35 (vbat_l, vbat[7:0]); the top two
 * bits of 0x34 (bits 7:6) are the ch_dbg_en[1:0] debug field and must be
 * masked. The same 1 mV/LSB is used by Apache NuttX
 * drivers/power/battery/axp2101.c and M5Unified AXP2101_Class.inl
 * (getBatteryVoltage = raw / 1000.0f volts). The common 1.25 mV/LSB figure
 * applies to the AXP192, NOT the AXP2101.
 */
uint16_t bsp_power_vbat_raw_to_mv(uint8_t hi, uint8_t lo);
