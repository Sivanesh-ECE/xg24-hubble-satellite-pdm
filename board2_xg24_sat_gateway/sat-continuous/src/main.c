/*
 * Copyright (c) 2026 Hubble Network, Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <hubble/hubble.h>
#include <hubble/sat/packet.h>

#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/hwinfo.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/base64.h>

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

LOG_MODULE_REGISTER(main, LOG_LEVEL_INF);

#define PDM_UART_SYNC_0     0xAAU
#define PDM_UART_SYNC_1     0x55U
#define PDM_PAYLOAD_LEN     9U

typedef struct __attribute__((packed)) {
uint8_t  status;         /* 0 = OK, 1 = NEEDS_ATTENTION */
uint8_t  fault_class;    /* 0 = NORMAL, 1 = AE_ANOMALY, 2 = IDLE_FAN_OFF, 3 = THERMAL_ALERT */
uint8_t  anomaly_score;  /* 0..100 % */
uint8_t  persist_count;  /* 0..6 */
uint16_t rms_accel_mg;   /* AC vibration RMS (mg), little-endian */
int16_t  temp_c_x100;    /* Temperature in 0.01 C, little-endian */
uint8_t  seq_num;        /* Rolling sequence number 0..255 */
} pdm_alert_9b_t;

BUILD_ASSERT(sizeof(pdm_alert_9b_t) == PDM_PAYLOAD_LEN,
     "pdm_alert_9b_t must be exactly 9 bytes");

static const char *const k_fault_names[4] = {
"NORMAL", "AE_ANOMALY", "IDLE_FAN_OFF", "THERMAL_ALERT"
};

/* Decoded master key (static storage required by Hubble SDK) */
static uint8_t master_key[CONFIG_HUBBLE_KEY_SIZE];

/* ISR-to-thread queue (zero CPU polling while idle) */
K_MSGQ_DEFINE(g_rx_msgq, sizeof(pdm_alert_9b_t), 4, 4);

/* Latest valid 9-byte alert queued for Hubble satellite uplink */
K_MUTEX_DEFINE(g_alert_lock);
static pdm_alert_9b_t g_latest_alert;
static volatile bool g_has_alert = false;
static volatile uint32_t g_rx_pkts = 0;
static volatile uint32_t g_rx_crc_err = 0;

/* UART RX parser state (accessed only inside UART ISR) */
static uint8_t g_rx_state = 0U;
static uint8_t g_rx_buf[PDM_PAYLOAD_LEN];
static uint8_t g_rx_idx = 0U;

static int master_key_provision(void)
{
const char *key = CONFIG_SAMPLE_HUBBLE_KEY;
size_t olen;
int err;

if (strlen(key) == 0) {
LOG_WRN("CONFIG_SAMPLE_HUBBLE_KEY not set; using an all-zero "
"placeholder key.");
return 0;
}

err = base64_decode(master_key, sizeof(master_key), &olen, key,
    strlen(key));
if (err != 0 || olen != sizeof(master_key)) {
LOG_ERR("Invalid CONFIG_SAMPLE_HUBBLE_KEY: expected base64 %u-byte key",
(unsigned int)sizeof(master_key));
return -EINVAL;
}

return 0;
}

static void uart_rx_isr(const struct device *dev, void *user_data)
{
ARG_UNUSED(user_data);

uart_irq_update(dev);

while (uart_irq_rx_ready(dev)) {
uint8_t chunk[16];
int n = uart_fifo_read(dev, chunk, sizeof(chunk));

for (int k = 0; k < n; k++) {
uint8_t b = chunk[k];

switch (g_rx_state) {
case 0U:
if (b == PDM_UART_SYNC_0) {
g_rx_state = 1U;
}
break;

case 1U:
if (b == PDM_UART_SYNC_1) {
g_rx_idx = 0U;
g_rx_state = 2U;
} else if (b != PDM_UART_SYNC_0) {
g_rx_state = 0U;
}
break;

case 2U:
g_rx_buf[g_rx_idx++] = b;
if (g_rx_idx >= PDM_PAYLOAD_LEN) {
g_rx_state = 3U;
}
break;

case 3U: {
uint8_t x = 0U;

for (size_t i = 0U; i < PDM_PAYLOAD_LEN; i++) {
x ^= g_rx_buf[i];
}
if (x == b) {
pdm_alert_9b_t pkt;

memcpy(&pkt, g_rx_buf, sizeof(pkt));
if (k_msgq_put(&g_rx_msgq, &pkt, K_NO_WAIT) != 0) {
k_msgq_purge(&g_rx_msgq);
(void)k_msgq_put(&g_rx_msgq, &pkt, K_NO_WAIT);
}
} else {
g_rx_crc_err++;
}
g_rx_state = 0U;
break;
}

default:
g_rx_state = 0U;
break;
}
}
}
}

static void uart_rx_thread_fn(void *p1, void *p2, void *p3)
{
ARG_UNUSED(p1);
ARG_UNUSED(p2);
ARG_UNUSED(p3);

const struct device *gw_uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_gw_uart));

if (!device_is_ready(gw_uart)) {
LOG_ERR("Gateway UART (EUSART1) not ready");
return;
}
	
uart_irq_callback_user_data_set(gw_uart, uart_rx_isr, NULL);
uart_irq_rx_enable(gw_uart);

LOG_INF("Gateway UART IRQ RX active on EUSART1 (115200 8N1, RX=PA7/EXP13)");

pdm_alert_9b_t alert;

while (true) {
k_msgq_get(&g_rx_msgq, &alert, K_FOREVER);

k_mutex_lock(&g_alert_lock, K_FOREVER);
g_latest_alert = alert;
g_has_alert = true;
g_rx_pkts++;
k_mutex_unlock(&g_alert_lock);

const char *cls = (alert.fault_class < 4U)
  ? k_fault_names[alert.fault_class]
  : "UNKNOWN";
int t_w = alert.temp_c_x100 / 100;
int t_f = abs((int)alert.temp_c_x100) % 100;

LOG_INF("UART RX #%03u | %s | %s | Score=%u%% | P=%u/6 | Vib=%umg | T=%d.%02dC | Total=%lu (CRCerr=%lu)",
alert.seq_num,
alert.status ? "NEEDS_ATTENTION" : "OK",
cls,
alert.anomaly_score,
alert.persist_count,
(unsigned int)alert.rms_accel_mg,
t_w, t_f,
(unsigned long)g_rx_pkts,
(unsigned long)g_rx_crc_err);
}
}

K_THREAD_DEFINE(uart_rx_tid, 1536, uart_rx_thread_fn, NULL, NULL, NULL,
K_PRIO_PREEMPT(5), 0, 0);

#ifdef CONFIG_SAMPLE_PROVIDE_SAT_BOARD_SUPPORT

int hubble_sat_board_init(void) { return 0; }
int hubble_sat_board_enable(void) { return 0; }
int hubble_sat_board_disable(void) { return 0; }
int hubble_sat_board_packet_send(const struct hubble_sat_packet_frames *packet)
{
ARG_UNUSED(packet);
return 0;
}

#endif /* CONFIG_SAMPLE_PROVIDE_SAT_BOARD_SUPPORT */

int main(void)
{
int err = 0;
struct hubble_sat_packet pkt;

uint32_t _rc = 0; if (hwinfo_get_reset_cause(&_rc) == 0) { LOG_INF("HW Reset Cause: 0x%08x", _rc); hwinfo_clear_reset_cause(); } LOG_INF("Hubble Satellite PDM Gateway starting on xg24_rb4187c (low-power IRQ RX)");

err = master_key_provision();
if (err != 0) {
goto end;
}

err = hubble_init(0, master_key);
if (err != 0) {
LOG_ERR("Failed to initialize Hubble Sat Network (%d)", err);
goto end;
}

LOG_INF("Hubble Sat Network initialized (alert=%ds, ok=%ds)",
CONFIG_SAMPLE_SAT_TX_INTERVAL_SECONDS,
CONFIG_SAMPLE_SAT_TX_INTERVAL_SECONDS * 2);

k_sleep(K_SECONDS(2));
	for (;;) {
pdm_alert_9b_t tx_payload = {0};
bool have_live = false;

k_mutex_lock(&g_alert_lock, K_FOREVER);
if (g_has_alert) {
tx_payload = g_latest_alert;
have_live = true;
}
k_mutex_unlock(&g_alert_lock);

if (have_live) {
err = hubble_sat_packet_get(&pkt,
    (const uint8_t *)&tx_payload,
    sizeof(tx_payload));
} else {
err = hubble_sat_packet_get(&pkt, NULL, 0);
}

if (err != 0) {
LOG_ERR("Failed to build Hubble Sat packet (%d)", err);
goto end;
}

err = hubble_sat_packet_send(&pkt, HUBBLE_SAT_RELIABILITY_NORMAL);
if (err != 0) {
LOG_ERR("Failed to transmit Hubble Sat packet (%d)", err);
goto end;
}

uint32_t sleep_s = (have_live && tx_payload.status)
   ? CONFIG_SAMPLE_SAT_TX_INTERVAL_SECONDS
   : (CONFIG_SAMPLE_SAT_TX_INTERVAL_SECONDS * 2U);

if (have_live) {
LOG_INF("SAT TX 9B alert (seq=%u, status=%u, class=%u, score=%u%%) | next=%us",
tx_payload.seq_num,
tx_payload.status,
tx_payload.fault_class,
tx_payload.anomaly_score,
sleep_s);
} else {
LOG_INF("SAT TX 0B heartbeat (waiting for Board 1 UART) | next=%us",
sleep_s);
}

k_sleep(K_SECONDS(sleep_s));
}

end:
return err;
}
