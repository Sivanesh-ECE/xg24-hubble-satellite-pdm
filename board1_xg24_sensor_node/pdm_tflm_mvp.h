#ifndef PDM_TFLM_MVP_H
#define PDM_TFLM_MVP_H

#include <stdint.h>
#include <stdbool.h>
#include "pdm_alert.h"

#ifdef __cplusplus
extern "C" {
#endif

#define PDM_AE_NUM_FEATURES 14

typedef struct {
  float    mse;              // Reconstruction Mean Squared Error
  float    threshold;        // Active anomaly threshold
  uint8_t  anomaly_score;    // 0..100 (>= 50 triggers fault bit)
  uint8_t  is_anomaly;       // 1 if mse >= threshold, else 0
  uint32_t inference_us;     // Measured MVP inference time (us)
} pdm_ae_result_t;

bool pdm_tflm_init(void);

bool pdm_tflm_run_ae(const float feat_14[PDM_AE_NUM_FEATURES],
                     pdm_ae_result_t *out);

#ifdef __cplusplus
}
#endif

#endif // PDM_TFLM_MVP_H
