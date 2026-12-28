#ifndef PI_ECDSA_P256_H
#define PI_ECDSA_P256_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Pure-C NIST P-256 (secp256r1) ECDSA with RFC 6979 deterministic nonce.
 * Zero external dependencies — outputs raw 64-byte big-endian R || S as required
 * by JWS ES256 and RFC 9449 DPoP proofs. */

bool pi_p256_pubkey(const uint8_t priv[32], uint8_t pub_x[32], uint8_t pub_y[32]);
bool pi_p256_keygen(uint8_t priv[32], uint8_t pub_x[32], uint8_t pub_y[32]);
bool pi_p256_sign_hash(const uint8_t priv[32], const uint8_t hash[32], uint8_t sig_rs[64]);
bool pi_p256_verify_hash(const uint8_t pub_x[32], const uint8_t pub_y[32], const uint8_t hash[32], const uint8_t sig_rs[64]);

#endif /* PI_ECDSA_P256_H */
