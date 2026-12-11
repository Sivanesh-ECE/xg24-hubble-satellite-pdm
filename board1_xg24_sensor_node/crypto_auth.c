#include "crypto_auth.h"
#include <string.h>

static psa_key_id_t signing_key_id = 0;
static uint8_t prev_chain_hash[CRYPTO_HASH_BYTES] = {0}; // H_0 = 0^32

psa_status_t crypto_auth_init(uint8_t pubkey_out[CRYPTO_PUBKEY_BYTES])
{
  psa_status_t status = psa_crypto_init();
  if (status != PSA_SUCCESS) {
    return status;
  }

  psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attr, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&attr, 256);
  psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_VERIFY_HASH);
  psa_set_key_algorithm(&attr, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
  psa_set_key_lifetime(&attr, PSA_KEY_LIFETIME_VOLATILE);

  status = psa_generate_key(&attr, &signing_key_id);
  psa_reset_key_attributes(&attr);
  if (status != PSA_SUCCESS) {
    return status;
  }

  size_t pub_len = 0;
  status = psa_export_public_key(signing_key_id, pubkey_out, CRYPTO_PUBKEY_BYTES, &pub_len);
  if (status != PSA_SUCCESS || pub_len != CRYPTO_PUBKEY_BYTES) {
    return (status != PSA_SUCCESS) ? status : PSA_ERROR_CORRUPTION_DETECTED;
  }

  memset(prev_chain_hash, 0, sizeof(prev_chain_hash));
  return PSA_SUCCESS;
}

psa_status_t crypto_auth_chain_and_sign(const uint8_t *payload,
                                        size_t payload_len,
                                        uint8_t hash_out[CRYPTO_HASH_BYTES],
                                        uint8_t sig_out[CRYPTO_SIG_BYTES])
{
  psa_hash_operation_t hash_op = PSA_HASH_OPERATION_INIT;
  size_t hash_len = 0;
  size_t sig_len = 0;

  // 1. Compute H_n = SHA256(payload_n || H_{n-1})
  psa_status_t status = psa_hash_setup(&hash_op, PSA_ALG_SHA_256);
  if (status != PSA_SUCCESS) return status;

  status = psa_hash_update(&hash_op, payload, payload_len);
  if (status != PSA_SUCCESS) { psa_hash_abort(&hash_op); return status; }

  status = psa_hash_update(&hash_op, prev_chain_hash, CRYPTO_HASH_BYTES);
  if (status != PSA_SUCCESS) { psa_hash_abort(&hash_op); return status; }

  status = psa_hash_finish(&hash_op, hash_out, CRYPTO_HASH_BYTES, &hash_len);
  if (status != PSA_SUCCESS || hash_len != CRYPTO_HASH_BYTES) {
    return (status != PSA_SUCCESS) ? status : PSA_ERROR_CORRUPTION_DETECTED;
  }

  // 2. Sign H_n with hardware-accelerated ECDSA P-256 (outputs 64-byte raw r||s)
  status = psa_sign_hash(signing_key_id,
                         PSA_ALG_ECDSA(PSA_ALG_SHA_256),
                         hash_out,
                         CRYPTO_HASH_BYTES,
                         sig_out,
                         CRYPTO_SIG_BYTES,
                         &sig_len);
  if (status != PSA_SUCCESS || sig_len != CRYPTO_SIG_BYTES) {
    return (status != PSA_SUCCESS) ? status : PSA_ERROR_CORRUPTION_DETECTED;
  }

  // 3. Advance chain state only after signing succeeds
  memcpy(prev_chain_hash, hash_out, CRYPTO_HASH_BYTES);
  return PSA_SUCCESS;
}
