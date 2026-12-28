#ifndef PI_OAUTH_H
#define PI_OAUTH_H

#include "settings.h"
#include "str.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct PiOAuthProviderInfo {
    const char *id;
    const char *label;
    const char *flow_hint;
    bool needs_manual_code;
} PiOAuthProviderInfo;

typedef struct PiOAuthCallbacks {
    void (*on_status)(const char *msg, void *userdata);
    void (*on_url)(const char *url, const char *user_code, void *userdata);
    /* Return false to abort the login flow cleanly. */
    bool (*on_poll_tick)(void *userdata);
    /* Optional manual input callback (e.g. paste redirect URL or code#state).
     * Return true with out_buf populated, or false to cancel. */
    bool (*on_manual_input)(const char *prompt, char *out_buf, size_t cap, void *userdata);
    void *userdata;
} PiOAuthCallbacks;

const PiOAuthProviderInfo *pi_oauth_providers(size_t *out_count);
bool pi_oauth_supports_provider(const char *provider);

/* Run interactive OAuth/device-code login and persist to ~/.pi/agent/auth.json */
bool pi_oauth_login(const char *provider, const PiOAuthCallbacks *cbs, StrBuf *err_buf);

/* Auto-refresh OAuth credential when expired (or within 60s of expiry).
 * Persists refreshed token back to ~/.pi/agent/auth.json on success. */
bool pi_oauth_ensure_fresh(const char *provider, PiCredential *cred, StrBuf *err_buf);

/* Pure helpers exposed for unit testing */
void pi_sha256(const uint8_t *data, size_t len, uint8_t out[32]);
char *pi_base64url_encode(const uint8_t *data, size_t len);
uint8_t *pi_base64url_decode(const char *s, size_t *out_len);
void pi_oauth_parse_callback_input(const char *input, char **code_out, char **state_out);
char *pi_oauth_extract_copilot_base_url(const char *token);
char *pi_oauth_extract_jwt_account_id(const char *jwt);
char *pi_oauth_create_dpop_proof(
    const char *jwk_x,
    const char *jwk_y,
    const char *jwk_d,
    const char *htm,
    const char *htu,
    const char *jti,
    const char *nonce,
    int64_t iat_sec
);

#endif /* PI_OAUTH_H */
