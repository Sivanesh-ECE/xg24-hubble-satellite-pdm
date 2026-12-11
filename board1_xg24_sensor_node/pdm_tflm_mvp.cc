#include "pdm_tflm_mvp.h"
#include "sl_sleeptimer.h"

#include "tensorflow/lite/micro/micro_interpreter.h"
#include "tensorflow/lite/micro/micro_mutable_op_resolver.h"
#include "tensorflow/lite/schema/schema_generated.h"

#include <math.h>
#include <stdint.h>

extern "C" {
  extern const unsigned char g_pdm_model_data[];
  extern const unsigned int  g_pdm_model_data_len;
  extern const float         g_ae_feat_mean[PDM_AE_NUM_FEATURES];
  extern const float         g_ae_feat_std[PDM_AE_NUM_FEATURES];
  extern const float         g_ae_mse_threshold;
}

// 8 KB 16-byte aligned Tensor Arena (plenty for 4.77 KB Dense Autoencoder)
static constexpr int kTensorArenaSize = 8 * 1024;
alignas(16) static uint8_t g_tensor_arena[kTensorArenaSize];

// Safety margin above validation max (0.3075) while far below faults (11.2+)
static constexpr float kThresholdMargin = 10.0f;

static const tflite::Model *g_model = nullptr;
static tflite::MicroInterpreter *g_interpreter = nullptr;
static TfLiteTensor *g_in  = nullptr;
static TfLiteTensor *g_out = nullptr;

static inline int8_t quantize_f32_to_i8(float val, float scale, int32_t zp) {
  int32_t q = (int32_t)lrintf(val / scale) + zp;
  if (q < -128) q = -128;
  if (q > 127)  q = 127;
  return (int8_t)q;
}

extern "C" bool pdm_tflm_init(void) {
  g_model = tflite::GetModel(g_pdm_model_data);
  if (g_model->version() != TFLITE_SCHEMA_VERSION) {
    return false;
  }

  static tflite::MicroMutableOpResolver<6> resolver;
  resolver.AddFullyConnected();
  resolver.AddQuantize();
  resolver.AddDequantize();
  resolver.AddReshape();

  static tflite::MicroInterpreter static_interpreter(
      g_model, resolver, g_tensor_arena, kTensorArenaSize);
  g_interpreter = &static_interpreter;

  if (g_interpreter->AllocateTensors() != kTfLiteOk) {
    return false;
  }

  g_in  = g_interpreter->input(0);
  g_out = g_interpreter->output(0);
  return (g_in && g_out && g_in->bytes == PDM_AE_NUM_FEATURES && g_out->bytes == PDM_AE_NUM_FEATURES);
}

extern "C" bool pdm_tflm_run_ae(const float feat_14[PDM_AE_NUM_FEATURES],
                                pdm_ae_result_t *out) {
  if (!g_interpreter || !feat_14 || !out) {
    return false;
  }

  float x_norm[PDM_AE_NUM_FEATURES];
  float s_in = g_in->params.scale;
  int32_t z_in = g_in->params.zero_point;
  int8_t *p_in = g_in->data.int8;

  // 1. Standardize with training Normal mean/std and clip to [-8, 8]
  for (int i = 0; i < PDM_AE_NUM_FEATURES; i++) {
    float v = (feat_14[i] - g_ae_feat_mean[i]) / g_ae_feat_std[i];
    if (v < -8.0f) v = -8.0f;
    if (v >  8.0f) v =  8.0f;
    x_norm[i] = v;
    p_in[i] = quantize_f32_to_i8(v, s_in, z_in);
  }

  // 2. Run MVP-accelerated inference & measure latency
  uint32_t t0 = sl_sleeptimer_get_tick_count();
  if (g_interpreter->Invoke() != kTfLiteOk) {
    return false;
  }
  uint32_t dt_ticks = sl_sleeptimer_get_tick_count() - t0;
  uint32_t freq = sl_sleeptimer_get_timer_frequency();
  out->inference_us = (freq > 0U)
                      ? (uint32_t)(((uint64_t)dt_ticks * 1000000ULL) / freq)
                      : 0U;

  // 3. Dequantize reconstruction & compute MSE
  float s_out = g_out->params.scale;
  int32_t z_out = g_out->params.zero_point;
  const int8_t *p_out = g_out->data.int8;

  float mse = 0.0f;
  for (int i = 0; i < PDM_AE_NUM_FEATURES; i++) {
    float rec = ((int32_t)p_out[i] - z_out) * s_out;
    float d = x_norm[i] - rec;
    mse += d * d;
  }
  mse /= (float)PDM_AE_NUM_FEATURES;

  float thresh = g_ae_mse_threshold * kThresholdMargin;
  int score = (int)lrintf((mse / thresh) * 50.0f);
  if (score < 0)   score = 0;
  if (score > 100) score = 100;

  out->mse           = mse;
  out->threshold     = thresh;
  out->anomaly_score = (uint8_t)score;
  out->is_anomaly    = (mse >= thresh) ? 1U : 0U;
  return true;
}
