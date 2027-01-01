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
    char offload[32];
    bool expand_tools;
    bool show_thinking;
    int thinking_budgets[6];
    bool show_hardware_cursor;
    bool clear_on_shrink;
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
    PiAuthStatus source;
} PiCredential;

void pi_settings_defaults(PiSettings *st);
bool pi_settings_load(PiSettings *st);
void pi_settings_load_for_cwd(PiSettings *st, const char *cwd, bool force_trust, bool force_untrust);
bool pi_settings_save(const PiSettings *st);
int pi_settings_thinking_budget(int level);
void pi_settings_set_active_budgets(const int budgets[6]);
bool pi_settings_is_project_trusted(const char *cwd);
bool pi_settings_set_project_trusted(const char *cwd, bool trusted);
bool pi_settings_show_hardware_cursor(void);
bool pi_settings_clear_on_shrink(void);

void pi_settings_set_agent_dir(const char *dir);
char *pi_settings_agent_dir(void);
void pi_settings_set_session_dir(const char *dir);
char *pi_settings_session_dir(void);
void pi_settings_set_offline(bool offline);
bool pi_settings_is_offline(void);

void pi_cred_free(PiCredential *c);
void pi_auth_invalidate_cache(void);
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
bool pi_auth_remove_key(const char *provider);
PiAuthStatus pi_auth_status(const char *provider, const char *override_key);
const char *pi_auth_status_label(PiAuthStatus status);
int64_t pi_epoch_ms(void);

#endif /* PI_SETTINGS_H */
