#ifndef PDM_ALERT_H
#define PDM_ALERT_H

#include <stdint.h>
#include <stdbool.h>

typedef struct __attribute__((packed)) {
  uint8_t  status;         // 0 = OK, 1 = NEEDS_ATTENTION
  uint8_t  fault_class;    // 0 = Normal, 1 = Imbalance, 2 = Bearing, 3 = Thermal
  uint8_t  anomaly_score;  // 0..100
  uint8_t  persist_count;  // Fault windows in last 6 (0..6)
  uint16_t rms_accel_mg;   // RMS vibration in milli-g
  int16_t  temp_c_x100;    // Si7021 temperature * 100
  uint8_t  seq_num;        // Rolling packet counter (0..255)
} pdm_alert_9b_t;

typedef struct {
  uint8_t  history[6];
  uint8_t  idx;
  uint8_t  blanking_remaining;
  uint8_t  healthy_streak;
  uint8_t  current_status;
  uint8_t  seq_num;
} pdm_persistence_t;

static inline void pdm_persistence_init(pdm_persistence_t *st) {
  for (int i = 0; i < 6; i++) st->history[i] = 0;
  st->idx = 0;
  st->blanking_remaining = 4;
  st->healthy_streak = 0;
  st->current_status = 0;
  st->seq_num = 0;
}

static inline void pdm_persistence_update(pdm_persistence_t *st,
                                          uint8_t fault_class,
                                          uint8_t anomaly_score,
                                          uint16_t rms_accel_mg,
                                          int16_t temp_c_x100,
                                          pdm_alert_9b_t *out_pkt) {
  uint8_t is_fault = (anomaly_score >= 50) ? 1 : 0;

  if (st->blanking_remaining > 0) {
    st->blanking_remaining--;
    is_fault = 0;
  }

  st->history[st->idx] = is_fault;
  st->idx = (st->idx + 1) % 6;

  uint8_t count = 0;
  for (int i = 0; i < 6; i++) count += st->history[i];

  if (st->current_status == 0) {
    if (count >= 4) {
      st->current_status = 1;
      st->healthy_streak = 0;
    }
  } else {
    if (!is_fault) {
      st->healthy_streak++;
      if (st->healthy_streak >= 6) {
        st->current_status = 0;
      }
    } else {
      st->healthy_streak = 0;
    }
  }

  out_pkt->status        = st->current_status;
  out_pkt->fault_class   = (st->current_status == 0) ? 0 : fault_class;
  out_pkt->anomaly_score = anomaly_score;
  out_pkt->persist_count = count;
  out_pkt->rms_accel_mg  = rms_accel_mg;
  out_pkt->temp_c_x100   = temp_c_x100;
  out_pkt->seq_num       = st->seq_num++;
}

#endif // PDM_ALERT_H
