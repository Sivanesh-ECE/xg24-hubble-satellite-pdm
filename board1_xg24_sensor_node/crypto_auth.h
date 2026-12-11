#ifndef CRYPTO_AUTH_H
#define CRYPTO_AUTH_H

#include <stdint.h>
#include <stddef.h>
#include "psa/crypto.h"

#define CRYPTO_HASH_BYTES    32
#define CRYPTO_SIG_BYTES     64
#define CRYPTO_PUBKEY_BYTES  65

psa_status_t crypto_auth_init(uint8_t pubkey_out[CRYPTO_PUBKEY_BYTES]);

psa_status_t crypto_auth_chain_and_sign(const uint8_t *payload,
                                        size_t payload_len,
                                        uint8_t hash_out[CRYPTO_HASH_BYTES],
                                        uint8_t sig_out[CRYPTO_SIG_BYTES]);

#endif // CRYPTO_AUTH_H
