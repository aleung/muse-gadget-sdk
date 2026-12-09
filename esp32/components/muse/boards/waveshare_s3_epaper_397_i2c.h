/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The Waveshare ESP32-S3-ePaper-3.97's single I2C bus (SDA GPIO41,
 * SCL GPIO42): the AXP2101 PMIC, PCF85063 RTC, SHTC3 and QMI8658 IMU share
 * it. One i2c_master bus owns it — FreeInk's TwoWire shim
 * (board_waveshare_s3_epaper_397_wire.cpp) creates it, and the board file
 * reaches the PMIC through these helpers so the two never open the bus
 * twice. Each call is one whole transaction, serialised against Wire
 * transactions on the same mutex. */
bool ws397_i2c_transmit(uint8_t addr, const uint8_t *data, size_t len);
bool ws397_i2c_transmit_receive(uint8_t addr, const uint8_t *w, size_t wlen,
                                uint8_t *r, size_t rlen);
bool ws397_i2c_receive(uint8_t addr, uint8_t *r, size_t rlen);

/* Stage 3.23: outcome of the bit-banged bus recovery board init runs
 * before the I2C driver exists (board_waveshare_s3_epaper_397.c):
 * 0xFF = not run; bit0 = SDA was held low; bit1 = a 9-clock recovery
 * was attempted; bit2 = SDA read high again afterwards.
 * muse_boot_diag_early() reads it later in the same boot and folds
 * it into the recorded bus byte — RAM is the right channel here:
 * producer and consumer are minutes apart inside one boot, and the
 * durable record is the NVS bus byte early() writes from it. */
extern uint8_t ws397_bus_pre_recovery;

#ifdef __cplusplus
}
#endif
