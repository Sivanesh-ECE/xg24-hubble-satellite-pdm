#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

#include "em_device.h"
#include "em_cmu.h"
#include "em_gpio.h"
#include "sl_board_control.h"
#include "sl_imu.h"
#include "sl_mic.h"
#include "sl_si70xx.h"
#include "sl_i2cspm_instances.h"
#include "sl_sleeptimer.h"
#include "sl_iostream.h"
#include "sl_iostream_handles.h"

#include "crypto_auth.h"
#include "pdm_tflm_mvp.h"
#include "pdm_alert.h"

/* ============================================================================
 * 1. Configuration, Thresholds & Mode Switches
 * ========================================================================== */
#define PDM_LIVE_INFERENCE_MODE   1
#define PDM_CAPTURE_FEATURES_MODE 0   // 0 = live alerts, 1 = CSV feature capture
#define CALIB_WINDOWS             20  // 20 x ~256 ms = ~5.1 s boot calibration
#define SPINUP_GRACE_WINDOWS      8   // 8 x ~256 ms = ~2.0 s motor spin-up grace

/* Manual Si7021 thermal blockage thresholds */
#define TEMP_DELTA_FAULT_X100     300   // +3.00 C above calibrated baseline
#define TEMP_ABS_FAULT_X100       4500  // 45.00 C absolute ceiling

/* Desk / Fan-OFF idle guard fallback (auto-updated during 5s boot calibration) */
#define FAN_IDLE_VIB_MG           130.0f
#define CALIB_IDLE_MARGIN_MG      120.0f
#define FAN_IDLE_AUD_RMS          0.0040f  // ~1/3 of spinning fan audio RMS

/* Inter-board Gateway UART TX (PB00 -> Board 2 PA7/EXP13, 115200 8N1) */
#define GW_UART_TX_PORT           gpioPortB
#define GW_UART_TX_PIN            0U
#define GW_UART_BAUDRATE          115200U

/* 12-byte inter-board UART frame: [0xAA][0x55][9-byte alert][XOR checksum] */
#ifndef PDM_UART_SYNC_0
#define PDM_UART_SYNC_0           0xAAU
#endif
#ifndef PDM_UART_SYNC_1
#define PDM_UART_SYNC_1           0x55U
#endif
#ifndef PDM_UART_FRAME_LEN
#define PDM_UART_FRAME_LEN        12U
#endif

#define IMU_SAMPLE_RATE_HZ        500
#define IMU_WINDOW_SAMPLES        256
#define AUDIO_SAMPLE_RATE_HZ      16000
#define AUDIO_WINDOW_SAMPLES      4096
#define MIC_N_CHANNELS            2
#define MIC_DMA_FRAMES            256
#define FRAME_SYNC_WORD           0xAA55CC33UL
#define UART_TX_CHUNK_BYTES       64
#define TEMP_UPDATE_FRAME_DIV     4

typedef struct __attribute__((packed)) {
  uint32_t sync;
  uint32_t seq_id;
  uint16_t imu_samples;
  uint16_t audio_samples;

  int16_t  accel_mg[IMU_WINDOW_SAMPLES][3];
  int16_t  gyro_mdps[IMU_WINDOW_SAMPLES][3];
  int16_t  audio_pcm[AUDIO_WINDOW_SAMPLES];
  int16_t  temp_c_x100;
  int16_t  delta_t_x100;
  int16_t  dt_dt_x1000;
  uint16_t dropped_ticks;

  uint8_t  chain_hash[CRYPTO_HASH_BYTES];
  uint8_t  ecdsa_sig[CRYPTO_SIG_BYTES];
  uint8_t  pubkey[CRYPTO_PUBKEY_BYTES];
  uint8_t  auth_status;
  uint16_t sign_time_us;
} multimodal_packet_t;

_Static_assert(offsetof(multimodal_packet_t, chain_hash) == 11284,
               "Payload byte layout must match 11284 bytes");
_Static_assert(sizeof(multimodal_packet_t) == 11448,
               "Signed packet size must match 11448 bytes");
_Static_assert(sizeof(pdm_alert_9b_t) == 9,
               "pdm_alert_9b_t must be exactly 9 bytes");

/* ============================================================================
 * 2. Module State
 * ========================================================================== */
#if PDM_LIVE_INFERENCE_MODE
static multimodal_packet_t pkt_buf[1];
static pdm_persistence_t   g_persist;
static bool                g_tflm_ready = false;

#if !PDM_CAPTURE_FEATURES_MODE
static uint32_t g_gw_bit_cycles    = 677U;
static uint8_t  g_calib_count      = 0;
static bool     g_calib_done       = false;
static float    g_calib_sum_vib_mg = 0.0f;
static float    g_calib_sum_aud_sq = 0.0f;
static float    g_calib_idle_vib_mg = FAN_IDLE_VIB_MG;
static float    g_calib_amb_aud_sq = 0.0f;
static uint8_t  g_spinup_ignore    = 0;

static const char *kFaultLabels[4] = {
  "NORMAL", "AE_ANOMALY", "IDLE_FAN_OFF", "THERMAL_ALERT"
};
#endif
#else
static multimodal_packet_t pkt_buf[2];
static volatile bool       tx_pending = false;
static uint8_t             tx_buf_idx = 0;
static uint16_t            tx_byte_offset = 0;
#endif

static uint8_t active_buf = 0;

static int16_t mic_dma_buf[2 * MIC_DMA_FRAMES * MIC_N_CHANNELS];
static int16_t audio_ring[AUDIO_WINDOW_SAMPLES];
static volatile uint16_t audio_ring_idx = 0;

static sl_sleeptimer_timer_handle_t imu_timer;
static volatile bool     sample_due = false;
static volatile uint16_t missed_ticks = 0;
static uint16_t write_idx = 0;
static uint32_t frame_counter = 0;

typedef struct {
  bool    imu_ready;
  bool    si7021_ready;
  bool    si7021_conv_active;
  bool    mic_ready;
  bool    crypto_ready;
  int32_t baseline_temp_mc;
  int32_t prev_temp_mc;
  int16_t temp_x100;
  int16_t delta_t_x100;
  int16_t dt_dt_x1000;
  uint8_t temp_frame_div;
  uint8_t pubkey[CRYPTO_PUBKEY_BYTES];
} node_state_t;

static node_state_t node = {
  .baseline_temp_mc = 25000,
  .prev_temp_mc     = 25000,
  .temp_x100        = 2500,
};

/* ============================================================================
 * 3. VCOM & Cycle-Accurate PB00 Gateway UART TX Helpers
 * ========================================================================== */
static void vcom_print(const char *fmt, ...)
{
  char buf[240];
  va_list args;
  va_start(args, fmt);
  int n = vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  if (n > 0) {
    size_t len = (n < (int)sizeof(buf)) ? (size_t)n : (sizeof(buf) - 1U);
    sl_iostream_write(sl_iostream_vcom_handle, buf, len);
  }
}

#if PDM_LIVE_INFERENCE_MODE && !PDM_CAPTURE_FEATURES_MODE
static void gw_tx_init_pb00(void)
{
  /* Detach EUSART1 TX only if still routed to PB00 (leaves IMU PC3 untouched) */
  uint32_t txr = GPIO->EUSARTROUTE[1].TXROUTE;
  uint32_t tx_port = (txr & _GPIO_EUSART_TXROUTE_PORT_MASK) >> _GPIO_EUSART_TXROUTE_PORT_SHIFT;
  uint32_t tx_pin  = (txr & _GPIO_EUSART_TXROUTE_PIN_MASK) >> _GPIO_EUSART_TXROUTE_PIN_SHIFT;
  if ((tx_port == (uint32_t)GW_UART_TX_PORT) && (tx_pin == GW_UART_TX_PIN)) {
    GPIO->EUSARTROUTE[1].ROUTEEN &= ~GPIO_EUSART_ROUTEEN_TXPEN;
  }

  CMU_ClockEnable(cmuClock_GPIO, true);
  GPIO_PinModeSet(GW_UART_TX_PORT, GW_UART_TX_PIN, gpioModePushPull, 1); /* UART idle HIGH */

  /* Enable Cortex-M33 DWT hardware cycle counter (supports CMSIS v5 & v6) */
#if defined(DCB) && defined(DCB_DEMCR_TRCENA_Msk)
  DCB->DEMCR |= DCB_DEMCR_TRCENA_Msk;
#elif defined(CoreDebug) && defined(CoreDebug_DEMCR_TRCENA_Msk)
  CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
#endif
  DWT->CYCCNT = 0U;
  DWT->CTRL  |= DWT_CTRL_CYCCNTENA_Msk;

  uint32_t cpu_hz = CMU_ClockFreqGet(cmuClock_CORE);
  g_gw_bit_cycles = (cpu_hz + (GW_UART_BAUDRATE / 2U)) / GW_UART_BAUDRATE;
}

static void gw_tx_byte_pb00(uint8_t byte)
{
  uint32_t bit_cyc = g_gw_bit_cycles;
  uint32_t primask = __get_PRIMASK();
  __disable_irq(); /* ~91 us/byte; safe for 1 ms IMU tick and 16 ms I2S DMA */

  uint32_t t0 = DWT->CYCCNT;
  uint32_t target = bit_cyc;

  /* Start bit (LOW) */
  GPIO_PinOutClear(GW_UART_TX_PORT, GW_UART_TX_PIN);
  while ((uint32_t)(DWT->CYCCNT - t0) < target) {}

  /* 8 data bits (LSB first) */
  for (uint8_t b = 0U; b < 8U; b++) {
    if ((byte >> b) & 1U) {
      GPIO_PinOutSet(GW_UART_TX_PORT, GW_UART_TX_PIN);
    } else {
      GPIO_PinOutClear(GW_UART_TX_PORT, GW_UART_TX_PIN);
    }
    target += bit_cyc;
    while ((uint32_t)(DWT->CYCCNT - t0) < target) {}
  }

  /* Stop bit (HIGH) + 0.5-bit inter-byte guard */
  GPIO_PinOutSet(GW_UART_TX_PORT, GW_UART_TX_PIN);
  target += bit_cyc + (bit_cyc >> 1);
  while ((uint32_t)(DWT->CYCCNT - t0) < target) {}

  __set_PRIMASK(primask);
}

static void pdm_send_to_gateway(const pdm_alert_9b_t *alert)
{
  if (alert == NULL) {
    return;
  }

  uint8_t frame[PDM_UART_FRAME_LEN];
  const uint8_t *payload = (const uint8_t *)alert;
  uint8_t x = 0U;

  frame[0] = PDM_UART_SYNC_0;
  frame[1] = PDM_UART_SYNC_1;
  for (size_t i = 0; i < sizeof(pdm_alert_9b_t); i++) {
    frame[2U + i] = payload[i];
    x ^= payload[i];
  }
  frame[11] = x;

  for (size_t i = 0; i < sizeof(frame); i++) {
    gw_tx_byte_pb00(frame[i]);
  }
}
#endif

/* ============================================================================
 * 4. Interrupt Callbacks
 * ========================================================================== */
static void mic_buffer_ready_cb(const void *buffer, uint32_t n_frames)
{
  const int16_t *samples = (const int16_t *)buffer;
  uint16_t idx = audio_ring_idx;

  for (uint32_t i = 0; i < n_frames; i++) {
    int16_t left  = samples[i * 2];
    int16_t right = samples[i * 2 + 1];
    audio_ring[idx] = (left != -1) ? left : right;
    idx = (idx + 1U) & (AUDIO_WINDOW_SAMPLES - 1U);
  }
  audio_ring_idx = idx;
}

static void imu_timer_cb(sl_sleeptimer_timer_handle_t *handle, void *data)
{
  (void)handle;
  (void)data;
  if (sample_due) {
    missed_ticks++;
  }
  sample_due = true;
}

/* ============================================================================
 * 5. Hardware Initialization
 * ========================================================================== */
static void board_enable_sensor_rails(void)
{
  sl_board_enable_sensor(SL_BOARD_SENSOR_IMU);
  sl_board_enable_sensor(SL_BOARD_SENSOR_MICROPHONE);
  sl_board_enable_sensor(SL_BOARD_SENSOR_RHT);

  CMU_ClockEnable(cmuClock_GPIO, true);
  GPIO_PinModeSet(gpioPortC, 8, gpioModePushPull, 1);
  GPIO_PinModeSet(gpioPortC, 9, gpioModePushPull, 1);
  sl_sleeptimer_delay_millisecond(100);
}

static void enforce_brd2601b_mic_pins(void)
{
  GPIO_PinModeSet(gpioPortD, 3, gpioModePushPull, 0);
  GPIO_PinModeSet(gpioPortD, 4, gpioModeInput, 0);
  GPIO_PinModeSet(gpioPortD, 5, gpioModePushPull, 0);

  GPIO->USARTROUTE[0].ROUTEEN  = 0;
  GPIO->USARTROUTE[0].CLKROUTE = ((uint32_t)gpioPortD << _GPIO_USART_CLKROUTE_PORT_SHIFT)
                                 | (3U << _GPIO_USART_CLKROUTE_PIN_SHIFT);
  GPIO->USARTROUTE[0].RXROUTE  = ((uint32_t)gpioPortD << _GPIO_USART_RXROUTE_PORT_SHIFT)
                                 | (4U << _GPIO_USART_RXROUTE_PIN_SHIFT);
  GPIO->USARTROUTE[0].CSROUTE  = ((uint32_t)gpioPortD << _GPIO_USART_CSROUTE_PORT_SHIFT)
                                 | (5U << _GPIO_USART_CSROUTE_PIN_SHIFT);
  GPIO->USARTROUTE[0].ROUTEEN  = GPIO_USART_ROUTEEN_CLKPEN
                                 | GPIO_USART_ROUTEEN_RXPEN
                                 | GPIO_USART_ROUTEEN_CSPEN;
}

static void init_imu(void)
{
  if (sl_imu_init() == SL_STATUS_OK) {
    sl_imu_configure(IMU_SAMPLE_RATE_HZ);
    sl_imu_calibrate_gyro();
    node.imu_ready = true;
  }
}

static void init_si7021(void)
{
  if (sl_si70xx_init(sl_i2cspm_sensor, SI7021_ADDR) == SL_STATUS_OK) {
    uint32_t rh = 0;
    int32_t t_mc = 0;
    if (sl_si70xx_measure_rh_and_temp(sl_i2cspm_sensor, SI7021_ADDR, &rh, &t_mc) == SL_STATUS_OK) {
      node.baseline_temp_mc = t_mc;
      node.prev_temp_mc     = t_mc;
      node.temp_x100        = (int16_t)(t_mc / 10);
      node.si7021_ready     = true;
    }
  }
}

static void init_microphone(void)
{
  if (sl_mic_init(AUDIO_SAMPLE_RATE_HZ, MIC_N_CHANNELS) == SL_STATUS_OK) {
    enforce_brd2601b_mic_pins();
    if (sl_mic_start_streaming(mic_dma_buf, MIC_DMA_FRAMES, mic_buffer_ready_cb) == SL_STATUS_OK) {
      node.mic_ready = true;
    }
  }
}

static void init_crypto(void)
{
  if (crypto_auth_init(node.pubkey) == PSA_SUCCESS) {
    node.crypto_ready = true;
  }
}

/* ============================================================================
 * 6. Sampling, Feature Extraction & Inference Pipeline
 * ========================================================================== */
static void sample_imu_into_frame(multimodal_packet_t *pkt, uint16_t idx)
{
  int16_t acc[3] = {0};
  int16_t gyr[3] = {0};

  if (node.imu_ready) {
    sl_imu_update();
    sl_imu_get_acceleration(acc);
    sl_imu_get_gyro(gyr);
  }

  pkt->accel_mg[idx][0]  = acc[0];
  pkt->accel_mg[idx][1]  = acc[1];
  pkt->accel_mg[idx][2]  = acc[2];
  pkt->gyro_mdps[idx][0] = gyr[0];
  pkt->gyro_mdps[idx][1] = gyr[1];
  pkt->gyro_mdps[idx][2] = gyr[2];
}

static void copy_latest_audio_window(multimodal_packet_t *pkt)
{
  uint16_t ring_pos = audio_ring_idx;
  uint16_t tail = AUDIO_WINDOW_SAMPLES - ring_pos;
  uint8_t *dst = (uint8_t *)pkt + offsetof(multimodal_packet_t, audio_pcm);

  memcpy(dst, &audio_ring[ring_pos], tail * sizeof(int16_t));
  if (ring_pos > 0U) {
    memcpy(dst + (tail * sizeof(int16_t)), audio_ring, ring_pos * sizeof(int16_t));
  }
}

static void update_si7021_split_phase(void)
{
  if (!node.si7021_ready) {
    return;
  }

  node.temp_frame_div++;
  if (node.temp_frame_div == (TEMP_UPDATE_FRAME_DIV - 1U) && !node.si7021_conv_active) {
    if (sl_si70xx_start_no_hold_measure_rh_and_temp(sl_i2cspm_sensor, SI7021_ADDR) == SL_STATUS_OK) {
      node.si7021_conv_active = true;
    }
  } else if (node.temp_frame_div >= TEMP_UPDATE_FRAME_DIV) {
    node.temp_frame_div = 0;
    if (node.si7021_conv_active) {
      uint32_t rh = 0;
      int32_t t_mc = 0;
      if (sl_si70xx_read_rh_and_temp(sl_i2cspm_sensor, SI7021_ADDR, &rh, &t_mc) == SL_STATUS_OK) {
        node.temp_x100    = (int16_t)(t_mc / 10);
        node.delta_t_x100 = (int16_t)((t_mc - node.baseline_temp_mc) / 10);
        node.dt_dt_x1000  = (int16_t)(((t_mc - node.prev_temp_mc) * 1000) / 1024);
        node.prev_temp_mc = t_mc;
      }
      node.si7021_conv_active = false;
    }
  }
}

#if PDM_LIVE_INFERENCE_MODE

/* Exact C parity with train_ae_from_csv.py */
static void extract_features_14(const multimodal_packet_t *pkt,
                                float feat[PDM_AE_NUM_FEATURES],
                                float *out_ac_vib_mg,
                                uint16_t *out_rms_mg)
{
  float sum[6] = {0};
  float min_v[6];
  float max_v[6];
  float sum_sq_acc_mg = 0.0f;

  for (int i = 0; i < IMU_WINDOW_SAMPLES; i++) {
    float v[6];
    v[0] = (float)pkt->accel_mg[i][0] / 1000.0f;  // g
    v[1] = (float)pkt->accel_mg[i][1] / 1000.0f;
    v[2] = (float)pkt->accel_mg[i][2] / 1000.0f;
    v[3] = (float)pkt->gyro_mdps[i][0] / 10.0f;   // deg/s
    v[4] = (float)pkt->gyro_mdps[i][1] / 10.0f;
    v[5] = (float)pkt->gyro_mdps[i][2] / 10.0f;

    float ax_mg = (float)pkt->accel_mg[i][0];
    float ay_mg = (float)pkt->accel_mg[i][1];
    float az_mg = (float)pkt->accel_mg[i][2];
    sum_sq_acc_mg += (ax_mg * ax_mg + ay_mg * ay_mg + az_mg * az_mg);

    for (int c = 0; c < 6; c++) {
      sum[c] += v[c];
      if (i == 0) {
        min_v[c] = v[c];
        max_v[c] = v[c];
      } else {
        if (v[c] < min_v[c]) min_v[c] = v[c];
        if (v[c] > max_v[c]) max_v[c] = v[c];
      }
    }
  }

  float mean[6];
  float var[6] = {0};
  for (int c = 0; c < 6; c++) {
    mean[c] = sum[c] / (float)IMU_WINDOW_SAMPLES;
  }

  for (int i = 0; i < IMU_WINDOW_SAMPLES; i++) {
    float v[6];
    v[0] = (float)pkt->accel_mg[i][0] / 1000.0f;
    v[1] = (float)pkt->accel_mg[i][1] / 1000.0f;
    v[2] = (float)pkt->accel_mg[i][2] / 1000.0f;
    v[3] = (float)pkt->gyro_mdps[i][0] / 10.0f;
    v[4] = (float)pkt->gyro_mdps[i][1] / 10.0f;
    v[5] = (float)pkt->gyro_mdps[i][2] / 10.0f;
    for (int c = 0; c < 6; c++) {
      float d = v[c] - mean[c];
      var[c] += d * d;
    }
  }

  for (int c = 0; c < 6; c++) {
    feat[c]     = sqrtf(var[c] / (float)IMU_WINDOW_SAMPLES);  // 0..5: std
    feat[c + 6] = max_v[c] - min_v[c];                        // 6..11: peak-to-peak
  }

  /* AC vibration RMS in mg (gravity removed via std) */
  *out_ac_vib_mg = sqrtf(feat[0] * feat[0] + feat[1] * feat[1] + feat[2] * feat[2]) * 1000.0f;
  *out_rms_mg    = (uint16_t)sqrtf(sum_sq_acc_mg / (float)IMU_WINDOW_SAMPLES);

  /* 12: Audio RMS energy, 13: Audio Zero-Crossing Rate */
  float aud_sq = 0.0f;
  int zc = 0;
  int prev_s = (pkt->audio_pcm[0] >= 0) ? 1 : 0;

  for (int i = 0; i < AUDIO_WINDOW_SAMPLES; i++) {
    float a = (float)pkt->audio_pcm[i] / 32768.0f;
    aud_sq += a * a;
    if (i > 0) {
      int cur_s = (pkt->audio_pcm[i] >= 0) ? 1 : 0;
      if (cur_s != prev_s) {
        zc++;
      }
      prev_s = cur_s;
    }
  }

  feat[12] = sqrtf((aud_sq / (float)AUDIO_WINDOW_SAMPLES) + 1e-12f);
  feat[13] = (float)zc / (float)(AUDIO_WINDOW_SAMPLES - 1);
}

static void run_live_inference_and_alert(multimodal_packet_t *pkt)
{
  copy_latest_audio_window(pkt);
  update_si7021_split_phase();

  pkt->temp_c_x100   = node.temp_x100;
  pkt->delta_t_x100  = node.delta_t_x100;
  pkt->dt_dt_x1000   = node.dt_dt_x1000;
  pkt->dropped_ticks = missed_ticks;
  missed_ticks       = 0;
  write_idx          = 0;
  frame_counter++;

  if (!g_tflm_ready) {
    return;
  }

  float feat[PDM_AE_NUM_FEATURES];
  float ac_vib_mg = 0.0f;
  uint16_t rms_mg = 0;
  extract_features_14(pkt, feat, &ac_vib_mg, &rms_mg);

#if PDM_CAPTURE_FEATURES_MODE
  vcom_print("FEAT,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld,%ld\r\n",
             (long)lrintf(feat[0]  * 100000.0f), (long)lrintf(feat[1]  * 100000.0f),
             (long)lrintf(feat[2]  * 100000.0f), (long)lrintf(feat[3]  * 100000.0f),
             (long)lrintf(feat[4]  * 100000.0f), (long)lrintf(feat[5]  * 100000.0f),
             (long)lrintf(feat[6]  * 100000.0f), (long)lrintf(feat[7]  * 100000.0f),
             (long)lrintf(feat[8]  * 100000.0f), (long)lrintf(feat[9]  * 100000.0f),
             (long)lrintf(feat[10] * 100000.0f), (long)lrintf(feat[11] * 100000.0f),
             (long)lrintf(feat[12] * 100000.0f), (long)lrintf(feat[13] * 100000.0f),
             (long)lrintf(ac_vib_mg * 10.0f));
  return;
#else
  /* 5-second startup ambient calibration (keep fan OFF during boot) */
  if (!g_calib_done) {
    g_calib_sum_vib_mg += ac_vib_mg;
    g_calib_sum_aud_sq += (feat[12] * feat[12]);
    g_calib_count++;

    if ((g_calib_count % 4U) == 0U || g_calib_count == CALIB_WINDOWS) {
      int sec = (int)(g_calib_count / 4U);
      int t_w = pkt->temp_c_x100 / 100;
      int t_f = abs((int)pkt->temp_c_x100) % 100;
      vcom_print("[CALIB %d/5s] Keep fan OFF... | VibAC=%3umg | T=%d.%02dC\r\n",
                 sec, (unsigned int)ac_vib_mg, t_w, t_f);
    }

    if (g_calib_count >= CALIB_WINDOWS) {
      float mean_vib = g_calib_sum_vib_mg / (float)CALIB_WINDOWS;
      g_calib_idle_vib_mg = mean_vib + CALIB_IDLE_MARGIN_MG;
      g_calib_amb_aud_sq  = g_calib_sum_aud_sq / (float)CALIB_WINDOWS;

      /* Re-anchor temperature baseline after 5s sensor warm-up */
      node.baseline_temp_mc = (int32_t)node.temp_x100 * 10;
      node.prev_temp_mc     = node.baseline_temp_mc;
      node.delta_t_x100     = 0;
      pdm_persistence_init(&g_persist);
      g_spinup_ignore = 0;
      g_calib_done = true;

      float amb_rms = sqrtf(g_calib_amb_aud_sq);
      int rms_e4 = (int)lrintf(amb_rms * 10000.0f);
      int t_w = node.temp_x100 / 100;
      int t_f = abs((int)node.temp_x100) % 100;
      vcom_print("[CALIB DONE] IdleVibThresh=%umg | AmbAudioRMS=%d.%04d | BaseT=%d.%02dC -> Starting Autoencoder!\r\n",
                 (unsigned int)g_calib_idle_vib_mg,
                 rms_e4 / 10000, rms_e4 % 10000,
                 t_w, t_f);
    }
    return;
  }

  /* Subtract calibrated ambient room audio power before Autoencoder */
  float clean_aud_sq = (feat[12] * feat[12]) - g_calib_amb_aud_sq;
  if (clean_aud_sq < 1e-12f) {
    clean_aud_sq = 1e-12f;
  }
  feat[12] = sqrtf(clean_aud_sq);

  pdm_ae_result_t res;
  if (!pdm_tflm_run_ae(feat, &res)) {
    return;
  }

  /* Combine Autoencoder (Audio+IMU) + Manual Si7021 Temperature + Idle & Spin-Up Guards */
  bool thermal_fault = (pkt->delta_t_x100 >= TEMP_DELTA_FAULT_X100) ||
                       (pkt->temp_c_x100  >= TEMP_ABS_FAULT_X100);
  bool fan_idle = (ac_vib_mg < g_calib_idle_vib_mg) || (feat[12] < FAN_IDLE_AUD_RMS);

  if (fan_idle) {
    g_spinup_ignore = SPINUP_GRACE_WINDOWS;
  } else if (g_spinup_ignore > 0U) {
    g_spinup_ignore--;
  }

  uint8_t fault_cls = 0;
  uint8_t score = res.anomaly_score;

  if (thermal_fault) {
    fault_cls = 3;
    score = 100;
  } else if (fan_idle) {
    fault_cls = 2;
    score = 0;
  } else if (g_spinup_ignore > 0U) {
    fault_cls = 0;
    score = 0;
  } else if (res.is_anomaly) {
    fault_cls = 1;
  }

  pdm_alert_9b_t alert;
  pdm_persistence_update(&g_persist,
                         (fault_cls == 2) ? 0 : fault_cls,
                         score,
                         (uint16_t)ac_vib_mg,
                         pkt->temp_c_x100,
                         &alert);

  /* Forward 9-byte alert to Board 2 (BRD4187C) over PB00 115200 8N1 */
  pdm_alert_9b_t gw_alert = alert;
  if (alert.status == 0 && fan_idle) {
    gw_alert.fault_class = 2U;
  }
  pdm_send_to_gateway(&gw_alert);

  int  t_w     = alert.temp_c_x100 / 100;
  int  t_f     = abs((int)alert.temp_c_x100) % 100;
  char dt_sign = (pkt->delta_t_x100 < 0) ? '-' : '+';
  int  dt_abs  = abs((int)pkt->delta_t_x100);
  int  dt_w    = dt_abs / 100;
  int  dt_f    = dt_abs % 100;
  int  mse_i   = (int)res.mse;
  int  mse_f   = (int)((res.mse - (float)mse_i) * 1000.0f);
  if (mse_f < 0) mse_f = 0;

  const char *label = kFaultLabels[alert.fault_class];
  if (alert.status == 0) {
    if (fan_idle) {
      label = kFaultLabels[2];
    } else if (g_spinup_ignore > 0U) {
      label = "FAN_SPINUP";
    }
  }

  const uint8_t *raw9 = (const uint8_t *)&gw_alert;

  vcom_print("[ALERT #%03u] %-15s | %-13s | MSE=%d.%03d | Score=%3u%% | P=%u/6 | "
             "VibAC=%3umg | T=%d.%02dC(dT=%c%d.%02d) | MVP=%luus | HEX=%02X%02X%02X%02X%02X%02X%02X%02X%02X\r\n",
             alert.seq_num,
             alert.status ? "NEEDS_ATTENTION" : "OK",
             label,
             mse_i, mse_f,
             alert.anomaly_score,
             alert.persist_count,
             (unsigned int)ac_vib_mg,
             t_w, t_f, dt_sign, dt_w, dt_f,
             (unsigned long)res.inference_us,
             raw9[0], raw9[1], raw9[2], raw9[3], raw9[4],
             raw9[5], raw9[6], raw9[7], raw9[8]);
#endif
}

#else

static void sign_frame(multimodal_packet_t *pkt)
{
  memcpy(pkt->pubkey, node.pubkey, CRYPTO_PUBKEY_BYTES);

  if (!node.crypto_ready) {
    memset(pkt->chain_hash, 0, CRYPTO_HASH_BYTES);
    memset(pkt->ecdsa_sig, 0, CRYPTO_SIG_BYTES);
    pkt->auth_status  = 2U;
    pkt->sign_time_us = 0U;
    return;
  }

  uint32_t t0 = sl_sleeptimer_get_tick_count();
  psa_status_t st = crypto_auth_chain_and_sign(
      (const uint8_t *)pkt,
      offsetof(multimodal_packet_t, chain_hash),
      pkt->chain_hash,
      pkt->ecdsa_sig);
  uint32_t t1 = sl_sleeptimer_get_tick_count();

  uint32_t freq = sl_sleeptimer_get_timer_frequency();
  uint32_t dt_us = (freq > 0U)
                   ? (uint32_t)(((uint64_t)(t1 - t0) * 1000000ULL) / freq)
                   : 0U;

  pkt->sign_time_us = (dt_us > 65535U) ? 65535U : (uint16_t)dt_us;
  pkt->auth_status  = (st == PSA_SUCCESS) ? 0U : 1U;
}

static void finalize_and_queue_frame(multimodal_packet_t *pkt)
{
  copy_latest_audio_window(pkt);
  update_si7021_split_phase();

  pkt->sync          = FRAME_SYNC_WORD;
  pkt->imu_samples   = IMU_WINDOW_SAMPLES;
  pkt->audio_samples = AUDIO_WINDOW_SAMPLES;
  pkt->temp_c_x100   = node.temp_x100;
  pkt->delta_t_x100  = node.delta_t_x100;
  pkt->dt_dt_x1000   = node.dt_dt_x1000;
  pkt->dropped_ticks = missed_ticks;
  missed_ticks       = 0;
  write_idx          = 0;

  if (!tx_pending) {
    pkt->seq_id = frame_counter++;
    sign_frame(pkt);

    tx_buf_idx     = active_buf;
    tx_byte_offset = 0;
    tx_pending     = true;
    active_buf    ^= 1U;
  }
}

static void pump_uart_tx(void)
{
  if (!tx_pending) {
    return;
  }

  const uint8_t *raw = (const uint8_t *)&pkt_buf[tx_buf_idx];
  uint16_t remaining = (uint16_t)(sizeof(multimodal_packet_t) - tx_byte_offset);
  uint16_t chunk = (remaining > UART_TX_CHUNK_BYTES) ? UART_TX_CHUNK_BYTES : remaining;

  sl_iostream_write(sl_iostream_vcom_handle, raw + tx_byte_offset, chunk);
  tx_byte_offset = (uint16_t)(tx_byte_offset + chunk);

  if (tx_byte_offset >= sizeof(multimodal_packet_t)) {
    tx_pending = false;
  }
}

#endif

/* ============================================================================
 * 7. Simplicity Studio Entry Points
 * ========================================================================== */
void app_init(void)
{
  board_enable_sensor_rails();

  init_imu();
  init_si7021();
  init_microphone();
  init_crypto();

#if PDM_LIVE_INFERENCE_MODE
  vcom_print("\r\n[PDM] XG24 Autoencoder Boot | IMU=%u | MIC=%u | SI7021=%u\r\n",
             node.imu_ready, node.mic_ready, node.si7021_ready);
  pdm_persistence_init(&g_persist);
  g_tflm_ready = pdm_tflm_init();
  vcom_print("[PDM] TFLM+MVP AE Init: %s\r\n", g_tflm_ready ? "OK" : "FAIL");
#if !PDM_CAPTURE_FEATURES_MODE
  gw_tx_init_pb00();
  vcom_print("[PDM] Gateway UART TX: PB00 115200 8N1 (DWT bit_cyc=%lu)\r\n",
             (unsigned long)g_gw_bit_cycles);
#endif
#endif

  uint32_t ticks_1ms = sl_sleeptimer_ms_to_tick(1);
  sl_sleeptimer_start_periodic_timer(&imu_timer, ticks_1ms, imu_timer_cb, NULL, 0, 0);
}

void app_process_action(void)
{
  if (sample_due) {
    sample_due = false;

    multimodal_packet_t *cur = &pkt_buf[active_buf];
    sample_imu_into_frame(cur, write_idx++);

    if (write_idx >= IMU_WINDOW_SAMPLES) {
#if PDM_LIVE_INFERENCE_MODE
      run_live_inference_and_alert(cur);
#else
      finalize_and_queue_frame(cur);
#endif
    }
  }

#if !PDM_LIVE_INFERENCE_MODE
  pump_uart_tx();
#endif
}
