#ifndef PI_SETTINGS_H
#define PI_SETTINGS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct PiSettings {
    char default_provider[64];
    char default_model[128];
    char default_thinking[16];
    char theme[64];
    char google_ai_ultra_client_id[160];
    char google_ai_ultra_client_secret[160];
    bool expand_tools;
    bool show_thinking;
} PiSettings;

typedef enum PiAuthStatus {
    PI_AUTH_NONE = 0,
    PI_AUTH_ENV,
    PI_AUTH_FILE,
    PI_AUTH_OAUTH,
    PI_AUTH_OVERRIDE
} PiAuthStatus;

typedef enum PiCredType {
    PI_CRED_NONE = 0,
    PI_CRED_API_KEY,
    PI_CRED_OAUTH
} PiCredType;

typedef struct PiCredential {
    PiCredType type;
    char *token;          /* API key OR OAuth access token */
    char *refresh_token;  /* OAuth refresh token (nullable) */
    int64_t expires_ms;   /* OAuth expiry epoch ms (0 if unknown) */
    char *account_id;     /* Optional accountId (e.g. openai-codex) */
    char *enterprise_url; /* Optional enterpriseUrl (github-copilot) */
    char *dpop_x;         /* Optional RFC 9449 DPoP P-256 JWK fields (google-ai-ultra) */
    char *dpop_y;
    char *dpop_d;
    char *dpop_nonce;
    PiAuthStatus source;
} PiCredential;

void pi_settings_defaults(PiSettings *st);
bool pi_settings_load(PiSettings *st);
bool pi_settings_save(const PiSettings *st);

void pi_settings_set_agent_dir(const char *dir);
char *pi_settings_agent_dir(void);
void pi_settings_set_session_dir(const char *dir);
char *pi_settings_session_dir(void);
void pi_settings_set_offline(bool offline);
bool pi_settings_is_offline(void);

void pi_cred_free(PiCredential *c);
bool pi_auth_get_credential(const char *provider, const char *override_key, PiCredential *out);
bool pi_auth_set_key(const char *provider, const char *api_key);
bool pi_auth_set_oauth(
    const char *provider,
    const char *access_token,
    const char *refresh_token,
    int64_t expires_ms,
    const char *account_id,
    const char *enterprise_url
);
bool pi_auth_set_oauth_dpop(
    const char *provider,
    const char *access_token,
    const char *refresh_token,
    int64_t expires_ms,
    const char *dpop_x,
    const char *dpop_y,
    const char *dpop_d,
    const char *dpop_nonce
);
bool pi_auth_remove_key(const char *provider);
PiAuthStatus pi_auth_status(const char *provider, const char *override_key);
const char *pi_auth_status_label(PiAuthStatus status);
int64_t pi_epoch_ms(void);

#endif /* PI_SETTINGS_H */
