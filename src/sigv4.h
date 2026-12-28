#ifndef PI_SIGV4_H
#define PI_SIGV4_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void pi_hex_lower(const uint8_t *in, size_t len, char *out);
void pi_hmac_sha256(const uint8_t *key, size_t key_len, const uint8_t *data, size_t data_len, uint8_t out[32]);

typedef struct PiSigV4Input {
    const char *method;          /* e.g. "POST" */
    const char *host;            /* e.g. "bedrock-runtime.us-east-1.amazonaws.com" */
    const char *canonical_uri;   /* e.g. "/model/.../converse" */
    const char *canonical_query; /* e.g. "" */
    const char *service;         /* e.g. "bedrock" */
    const char *region;          /* e.g. "us-east-1" */
    const char *access_key;
    const char *secret_key;
    const char *session_token;   /* optional */
    const char *amz_date;        /* "YYYYMMDDTHHMMSSZ" (NULL = current UTC) */
    const char *content_type;    /* e.g. "application/json" (optional) */
    const char *payload;
    size_t payload_len;
} PiSigV4Input;

typedef struct PiSigV4Output {
    char amz_date[32];
    char payload_sha256[65];
    char authorization[512];
} PiSigV4Output;

bool pi_sigv4_sign(const PiSigV4Input *in, PiSigV4Output *out);

#endif /* PI_SIGV4_H */
