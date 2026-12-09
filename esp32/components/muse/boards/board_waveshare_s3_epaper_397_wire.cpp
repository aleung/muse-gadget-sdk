/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 *
 * FreeInk's ESP-IDF shim declares Arduino's TwoWire but implements nothing:
 * its Wire.h says a device whose display path needs it — it names the
 * Waveshare 3.97 — "fails to link", and to "back TwoWire with
 * driver/i2c_master when an IDF consumer targets one of those boards".
 * This is that backing, for the one consumer so far: FreeInk's Axp2101.h,
 * which EpdBus uses to switch the e-paper rail (AXP2101 ALDO3) on the
 * Waveshare ESP32-S3-ePaper-3.97. Only the methods Axp2101.h calls are
 * implemented (begin, setTimeOut, beginTransmission, write, endTransmission,
 * requestFrom, read), with Arduino's transaction shape: a write sequence
 * ended with sendStop=false stays pending and the following requestFrom
 * completes it as a repeated-start transmit-receive.
 *
 * The bus is I2C_NUM_0 on the board's only I2C pins (SDA 41, SCL 42), shared
 * with the board file's own PMIC reads through the C helpers in
 * waveshare_s3_epaper_397_i2c.h. One mutex serialises whole transactions:
 * taken in beginTransmission (or a C helper), released when the transaction
 * completes (endTransmission with stop, or requestFrom). read() just walks
 * the receive buffer requestFrom filled.
 */
#include <Wire.h>

#include <cstring>

#include "driver/i2c_master.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "waveshare_s3_epaper_397_i2c.h"

/* Stage 3.23: the boot forensics' failure channel, reached through
 * a weak reference so this board layer does not depend on the diag
 * module (it binds when the fridge build includes it; the call site
 * checks for NULL). Declared at file scope: an extern "C" name
 * cannot live inside the anonymous namespace below. */
extern "C" __attribute__((weak)) void muse_boot_diag_fail(const char *code);

namespace {
const char *TAG = "ws397.wire";
constexpr int kDefaultSda = 41;
constexpr int kDefaultScl = 42;
constexpr uint32_t kDefaultHz = 400000;

i2c_master_bus_handle_t s_bus;
SemaphoreHandle_t s_lock;
uint32_t s_hz = kDefaultHz;
int s_timeout_ms = 100;

/* One device handle per 7-bit address; the PMIC is the only user so far. */
struct DevSlot {
    uint8_t addr;
    i2c_master_dev_handle_t dev;
};
DevSlot s_devs[4];

bool ensure_bus(int sda, int scl, uint32_t hz)
{
    if (!s_lock) s_lock = xSemaphoreCreateMutex();
    if (hz) s_hz = hz;
    if (s_bus) return true;
    if (i2c_master_get_bus_handle(I2C_NUM_0, &s_bus) == ESP_OK) return true;
    i2c_master_bus_config_t cfg = {};
    cfg.i2c_port = I2C_NUM_0;
    cfg.sda_io_num = (gpio_num_t)(sda >= 0 ? sda : kDefaultSda);
    cfg.scl_io_num = (gpio_num_t)(scl >= 0 ? scl : kDefaultScl);
    cfg.clk_source = I2C_CLK_SRC_DEFAULT;
    cfg.glitch_ignore_cnt = 7;
    cfg.flags.enable_internal_pullup = true;
    if (i2c_new_master_bus(&cfg, &s_bus) != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus create failed (SDA=%d SCL=%d)", cfg.sda_io_num, cfg.scl_io_num);
        s_bus = nullptr;
        return false;
    }
    return true;
}

i2c_master_dev_handle_t dev_for(uint8_t addr)
{
    for (auto &slot : s_devs) {
        if (slot.dev && slot.addr == addr) return slot.dev;
    }
    i2c_device_config_t cfg = {};
    cfg.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    cfg.device_address = addr;
    cfg.scl_speed_hz = s_hz;
    i2c_master_dev_handle_t dev = nullptr;
    if (i2c_master_bus_add_device(s_bus, &cfg, &dev) != ESP_OK) return nullptr;
    for (auto &slot : s_devs) {
        if (!slot.dev) {
            slot.addr = addr;
            slot.dev = dev;
            break;
        }
    }
    return dev;
}

/* The unlocked transfers; callers hold s_lock. */
bool ll_transmit(uint8_t addr, const uint8_t *data, size_t len)
{
    if (!s_bus && !ensure_bus(-1, -1, 0)) return false;
    i2c_master_dev_handle_t dev = dev_for(addr);
    return dev && i2c_master_transmit(dev, data, len, s_timeout_ms) == ESP_OK;
}

bool ll_transmit_receive(uint8_t addr, const uint8_t *w, size_t wlen, uint8_t *r, size_t rlen)
{
    if (!s_bus && !ensure_bus(-1, -1, 0)) return false;
    i2c_master_dev_handle_t dev = dev_for(addr);
    return dev && i2c_master_transmit_receive(dev, w, wlen, r, rlen, s_timeout_ms) == ESP_OK;
}

bool ll_receive(uint8_t addr, uint8_t *r, size_t rlen)
{
    if (!s_bus && !ensure_bus(-1, -1, 0)) return false;
    i2c_master_dev_handle_t dev = dev_for(addr);
    return dev && i2c_master_receive(dev, r, rlen, s_timeout_ms) == ESP_OK;
}

/* Stage 3.23: finite lock timeout. This mutex used to be taken with
 * portMAX_DELAY: a holder that never completes its transaction —
 * the Arduino pattern holds it across endTransmission(false) until
 * requestFrom — wedges every later bus user forever, which is one
 * of the unbounded waits the power-loss hang can be hiding behind
 * (every transaction itself times out at 100 ms, so a live holder
 * lets go in that order; 500 ms is generous headroom). On timeout:
 * reset the bus (a slave stuck mid-byte is the hardware half of the
 * same wedge), record the failure for the next boot's health, then
 * wait for the lock as before — the timeout is a tripwire and a
 * recovery attempt, not a new failure mode for callers. */
void lock()
{
    if (!s_lock) return;
    if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(500)) == pdTRUE) return;
    ESP_LOGE(TAG, "I2C lock held over 500 ms; resetting the bus");
    if (s_bus) i2c_master_bus_reset(s_bus);
    if (muse_boot_diag_fail) muse_boot_diag_fail("i2c_lock_timeout");
    xSemaphoreTake(s_lock, portMAX_DELAY);
}
void unlock() { if (s_lock) xSemaphoreGive(s_lock); }

/* The pending Arduino transaction. */
uint8_t s_tx_addr;
uint8_t s_tx[16];
size_t s_tx_len;
uint8_t s_rx[32];
size_t s_rx_len, s_rx_pos;
}  // namespace

TwoWire Wire;

bool TwoWire::begin(int sda, int scl, uint32_t frequency)
{
    return ensure_bus(sda, scl, frequency);
}

void TwoWire::setTimeOut(uint16_t timeoutMs)
{
    s_timeout_ms = timeoutMs;
}

void TwoWire::beginTransmission(uint8_t address)
{
    if (!s_lock) ensure_bus(-1, -1, 0);
    lock();
    s_tx_addr = address;
    s_tx_len = 0;
    s_rx_len = s_rx_pos = 0;
}

size_t TwoWire::write(uint8_t data)
{
    if (s_tx_len >= sizeof(s_tx)) return 0;
    s_tx[s_tx_len++] = data;
    return 1;
}

uint8_t TwoWire::endTransmission(bool sendStop)
{
    if (!sendStop) return 0;   /* stays pending (and locked) for requestFrom */
    bool ok = ll_transmit(s_tx_addr, s_tx, s_tx_len);
    s_tx_len = 0;
    unlock();
    return ok ? 0 : 2;
}

uint8_t TwoWire::requestFrom(uint8_t address, uint8_t quantity, uint8_t sendStop)
{
    (void)sendStop;
    if (quantity > sizeof(s_rx)) quantity = sizeof(s_rx);
    bool ok = s_tx_len ? ll_transmit_receive(address, s_tx, s_tx_len, s_rx, quantity)
                       : ll_receive(address, s_rx, quantity);
    s_tx_len = 0;
    s_rx_len = ok ? quantity : 0;
    s_rx_pos = 0;
    unlock();
    return ok ? quantity : 0;
}

int TwoWire::read()
{
    return s_rx_pos < s_rx_len ? s_rx[s_rx_pos++] : -1;
}

extern "C" bool ws397_i2c_transmit(uint8_t addr, const uint8_t *data, size_t len)
{
    if (!s_lock) ensure_bus(-1, -1, 0);
    lock();
    bool ok = ll_transmit(addr, data, len);
    unlock();
    return ok;
}

extern "C" bool ws397_i2c_transmit_receive(uint8_t addr, const uint8_t *w, size_t wlen,
                                           uint8_t *r, size_t rlen)
{
    if (!s_lock) ensure_bus(-1, -1, 0);
    lock();
    bool ok = ll_transmit_receive(addr, w, wlen, r, rlen);
    unlock();
    return ok;
}

extern "C" bool ws397_i2c_receive(uint8_t addr, uint8_t *r, size_t rlen)
{
    if (!s_lock) ensure_bus(-1, -1, 0);
    lock();
    bool ok = ll_receive(addr, r, rlen);
    unlock();
    return ok;
}
