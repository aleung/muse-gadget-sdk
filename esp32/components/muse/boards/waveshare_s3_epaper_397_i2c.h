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

#ifdef __cplusplus
}
#endif
