#include "acp.h"
#include "agent.h"
#include "pi_version.h"
#include "context.h"
#include "http.h"
#include "json.h"
#include "keybindings.h"
#include "oauth.h"
#include "packages.h"
#include "provider.h"
#include "screen.h"
#include "session.h"
#include "settings.h"
#include "sigv4.h"
#include "str.h"
#include "subagent.h"
#include "templates.h"
#include "theme.h"
#include "tools.h"

extern bool pi_lsp_find_workspace_root(const char *start_path, const char *lang, char *out, size_t cap);

#include <arpa/inet.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_pass = 0;
static int g_fail = 0;

#define ASSERT_TRUE(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); } \
} while (0)

#define ASSERT_STREQ(a, b, msg) do { \
    if ((a) && (b) && strcmp((a), (b)) == 0) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL [%s:%d]: %s (got '%s', expected '%s')\n", \
        __FILE__, __LINE__, msg, (a) ? (a) : "(null)", (b) ? (b) : "(null)"); } \
} while (0)

static void test_strbuf(void) {
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "hello ");
    sb_printf(&sb, "world %d", 42);
    sb_putc(&sb, '!');
    char *s = sb_take(&sb);
    ASSERT_STREQ(s, "hello world 42!", "StrBuf basic build");
    free(s);

    ASSERT_TRUE(pi_glob_match("*.c", "main.c"), "glob *.c matches main.c");
    ASSERT_TRUE(!pi_glob_match("*.c", "main.h"), "glob *.c rejects main.h");
    ASSERT_TRUE(pi_icontains("Hello World", "WORLD"), "icontains case insensitive");
}

static void test_json(void) {
    char err[128];
    const char *src = "{\"name\":\"pi-c\",\"n\":123.5,\"ok\":true,\"u\":\"\\u0041\\uD83D\\uDE00\",\"arr\":[1,2,3]}";
    JsonVal *v = json_parse(src, err, sizeof(err));
    ASSERT_TRUE(v != NULL, "json_parse valid object");
    ASSERT_STREQ(json_get_str(v, "name", ""), "pi-c", "json string field");
    ASSERT_TRUE(json_get_num(v, "n", 0) == 123.5, "json number field");
    ASSERT_TRUE(json_get_bool(v, "ok", false) == true, "json bool field");
    ASSERT_STREQ(json_get_str(v, "u", ""), "A\xF0\x9F\x98\x80", "json surrogate pair UTF-8");
    ASSERT_TRUE(json_arr_len(json_obj_get(v, "arr")) == 3, "json array length");

    StrBuf out;
    sb_init(&out);
    json_stringify(v, &out);
    JsonVal *v2 = json_parse(out.data, err, sizeof(err));
    ASSERT_TRUE(v2 != NULL, "json round-trip re-parse");
    ASSERT_STREQ(json_get_str(v2, "name", ""), "pi-c", "json round-trip string");
    json_free(v2);
    sb_free(&out);
    json_free(v);

    JsonVal *bad = json_parse("{broken", err, sizeof(err));
    ASSERT_TRUE(bad == NULL && err[0] != '\0', "json invalid input reports error");
}

static void test_model_resolution(void) {
    PiModelInfo custom;
    PiThinkingLevel tl = PI_THINK_OFF;
    char err[128];

    const PiModelInfo *m1 = pi_resolve_model(NULL, "sonnet:high", NULL, &tl, &custom, err, sizeof(err));
    ASSERT_TRUE(m1 != NULL, "resolve sonnet:high");
    ASSERT_STREQ(m1->provider, "anthropic", "sonnet provider");
    ASSERT_TRUE(tl == PI_THINK_HIGH, "sonnet thinking suffix parsed");

    const PiModelInfo *m2 = pi_resolve_model("openai", "gpt4o", NULL, &tl, &custom, err, sizeof(err));
    ASSERT_TRUE(m2 != NULL && strcmp(m2->id, "gpt-4o") == 0, "resolve openai/gpt4o");

    const PiModelInfo *m3 = pi_resolve_model(NULL, "gemini/gemini-flash", NULL, &tl, &custom, err, sizeof(err));
    ASSERT_TRUE(m3 != NULL && strcmp(m3->provider, "google") == 0, "resolve gemini alias provider");

    const PiModelInfo *m4 = pi_resolve_model("openai-compat", "my-custom-llm", NULL, &tl, &custom, err, sizeof(err));
    ASSERT_TRUE(m4 != NULL && strcmp(m4->id, "my-custom-llm") == 0, "resolve custom model id");
}

static void test_sse_decoders(void) {
    /* Anthropic SSE */
    {
        PiStreamAccumulator acc;
        pi_stream_acc_init(&acc, PI_WIRE_ANTHROPIC, NULL);
        pi_stream_acc_feed_sse(&acc, "message_start", "{\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":10}}}");
        pi_stream_acc_feed_sse(&acc, "content_block_start", "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"thinking\"}}");
        pi_stream_acc_feed_sse(&acc, "content_block_delta", "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"thinking_delta\",\"thinking\":\"hmm\"}}");
        pi_stream_acc_feed_sse(&acc, "content_block_start", "{\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"text\"}}");
        pi_stream_acc_feed_sse(&acc, "content_block_delta", "{\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"text_delta\",\"text\":\"Hi!\"}}");
        pi_stream_acc_feed_sse(&acc, "content_block_start", "{\"type\":\"content_block_start\",\"index\":2,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_1\",\"name\":\"read\"}}");
        pi_stream_acc_feed_sse(&acc, "content_block_delta", "{\"type\":\"content_block_delta\",\"index\":2,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"a.c\\\"}\"}}");
        pi_stream_acc_feed_sse(&acc, "message_delta", "{\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"output_tokens\":25}}");
        pi_stream_acc_finalize(&acc, NULL);

        ASSERT_TRUE(acc.assistant_msg.block_count == 3, "anthropic decoded 3 blocks");
        ASSERT_STREQ(acc.assistant_msg.blocks[0].text, "hmm", "anthropic thinking");
        ASSERT_STREQ(acc.assistant_msg.blocks[1].text, "Hi!", "anthropic text");
        ASSERT_STREQ(acc.assistant_msg.blocks[2].name, "read", "anthropic tool name");
        ASSERT_STREQ(acc.assistant_msg.blocks[2].args_json, "{\"path\":\"a.c\"}", "anthropic tool args");
        ASSERT_TRUE(acc.usage.input_tokens == 10 && acc.usage.output_tokens == 25, "anthropic usage");
        pi_stream_acc_free(&acc);
    }

    /* OpenAI SSE */
    {
        PiStreamAccumulator acc;
        pi_stream_acc_init(&acc, PI_WIRE_OPENAI, NULL);
        pi_stream_acc_feed_sse(&acc, "", "{\"choices\":[{\"delta\":{\"content\":\"Hel\"}}]}");
        pi_stream_acc_feed_sse(&acc, "", "{\"choices\":[{\"delta\":{\"content\":\"lo\"}}]}");
        pi_stream_acc_feed_sse(&acc, "", "{\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_9\",\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\"}}]}}]}");
        pi_stream_acc_feed_sse(&acc, "", "{\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"\\\"ls\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}");
        pi_stream_acc_feed_sse(&acc, "", "{\"choices\":[],\"usage\":{\"prompt_tokens\":12,\"completion_tokens\":8}}");
        pi_stream_acc_feed_sse(&acc, "", "[DONE]");
        pi_stream_acc_finalize(&acc, NULL);

        ASSERT_STREQ(acc.assistant_msg.blocks[0].text, "Hello", "openai merged text");
        ASSERT_STREQ(acc.assistant_msg.blocks[1].id, "call_9", "openai tool id");
        ASSERT_STREQ(acc.assistant_msg.blocks[1].name, "bash", "openai tool name");
        ASSERT_STREQ(acc.assistant_msg.blocks[1].args_json, "{\"command\":\"ls\"}", "openai merged tool args");
        ASSERT_TRUE(acc.usage.input_tokens == 12 && acc.usage.output_tokens == 8, "openai usage");
        pi_stream_acc_free(&acc);
    }

    /* Google Gemini SSE */
    {
        PiStreamAccumulator acc;
        pi_stream_acc_init(&acc, PI_WIRE_GOOGLE, NULL);
        pi_stream_acc_feed_sse(&acc, "", "{\"candidates\":[{\"content\":{\"parts\":[{\"text\":\"plan\",\"thought\":true},{\"text\":\"Done\"}]},\"finishReason\":\"STOP\"}],\"usageMetadata\":{\"promptTokenCount\":7,\"candidatesTokenCount\":3}}");
        pi_stream_acc_feed_sse(&acc, "", "{\"candidates\":[{\"content\":{\"parts\":[{\"functionCall\":{\"name\":\"ls\",\"args\":{\"path\":\".\"}}}]}}]}");
        pi_stream_acc_finalize(&acc, NULL);

        ASSERT_STREQ(acc.assistant_msg.blocks[0].text, "plan", "google thought");
        ASSERT_STREQ(acc.assistant_msg.blocks[1].text, "Done", "google text");
        ASSERT_STREQ(acc.assistant_msg.blocks[2].name, "ls", "google functionCall name");
        ASSERT_TRUE(acc.usage.input_tokens == 7 && acc.usage.output_tokens == 3, "google usage");
        pi_stream_acc_free(&acc);
    }
}

static void test_tools_and_extensions(void) {
    char tmpdir[] = "/tmp/pi_c_test_XXXXXX";
    char *dir = mkdtemp(tmpdir);
    ASSERT_TRUE(dir != NULL, "mkdtemp test dir");

    bool err = false;
    char *wres = pi_tool_write(dir, "{\"path\":\"sub/hello.txt\",\"content\":\"line1\\nline2\\nline3\\n\"}", &err);
    ASSERT_TRUE(!err, "write tool succeeds");
    free(wres);

    char *rres = pi_tool_read(dir, "{\"path\":\"sub/hello.txt\",\"offset\":2,\"limit\":1}", &err);
    ASSERT_TRUE(!err && strstr(rres, "2: line2") != NULL, "read tool offset+limit");
    free(rres);

    char *eres = pi_tool_edit(dir, "{\"path\":\"sub/hello.txt\",\"old_text\":\"line2\",\"new_text\":\"LINE_TWO\"}", &err);
    ASSERT_TRUE(!err && strstr(eres, "LINE_TWO") != NULL, "edit tool unique replace");
    free(eres);

    /* Non-unique edit must fail */
    char *dup_w = pi_tool_write(dir, "{\"path\":\"dup.txt\",\"content\":\"aa\\naa\\n\"}", &err);
    free(dup_w);
    char *dup_e = pi_tool_edit(dir, "{\"path\":\"dup.txt\",\"old_text\":\"aa\",\"new_text\":\"bb\"}", &err);
    ASSERT_TRUE(err && strstr(dup_e, "2 times") != NULL, "edit rejects non-unique match");
    free(dup_e);

    char *gres = pi_tool_grep(dir, "{\"pattern\":\"LINE_TWO\"}", &err);
    ASSERT_TRUE(!err && strstr(gres, "hello.txt:2:LINE_TWO") != NULL, "grep finds edited text");
    free(gres);

    char *fres = pi_tool_find(dir, "{\"pattern\":\"*.txt\"}", &err);
    ASSERT_TRUE(!err && strstr(fres, "hello.txt") != NULL, "find locates txt files");
    free(fres);

    char *lres = pi_tool_ls(dir, "{\"path\":\".\"}", &err);
    ASSERT_TRUE(!err && strstr(lres, "sub/") != NULL, "ls lists subdir");
    free(lres);

    volatile sig_atomic_t ab = 0;
    char *bres = pi_tool_bash(dir, "{\"command\":\"echo ok-bash\"}", &ab, &err);
    ASSERT_TRUE(!err && strstr(bres, "ok-bash") != NULL, "bash runs command");
    free(bres);

    /* Extension runtime: safety_guard, todo_tool, git_status */
    PiExtRuntime rt;
    pi_ext_runtime_init(&rt, dir, false);
    pi_ext_load_all(&rt);
    ASSERT_TRUE(rt.ext_count >= 3, "at least 3 built-in extensions loaded");
    ASSERT_TRUE(pi_ext_find_command(&rt, "guard") != NULL, "/guard command registered");
    ASSERT_TRUE(pi_ext_find_command(&rt, "todo") != NULL, "/todo command registered");
    ASSERT_TRUE(pi_ext_find_command(&rt, "git") != NULL, "/git command registered");

    char *reason = NULL;
    StrBuf inj; sb_init(&inj);
    bool allowed = pi_ext_fire_tool_call(&rt, "bash", "{\"command\":\"rm -rf /\"}", &reason, &inj);
    ASSERT_TRUE(!allowed && reason != NULL, "safety_guard blocks rm -rf /");
    free(reason); reason = NULL;

    bool allowed_env = pi_ext_fire_tool_call(&rt, "write", "{\"path\":\".env\",\"content\":\"SECRET=1\"}", &reason, &inj);
    ASSERT_TRUE(!allowed_env && reason != NULL, "safety_guard blocks .env write");
    free(reason); reason = NULL;

    bool allowed_ok = pi_ext_fire_tool_call(&rt, "bash", "{\"command\":\"ls -la\"}", &reason, &inj);
    ASSERT_TRUE(allowed_ok, "safety_guard allows safe ls");
    sb_free(&inj);

    char *ta = pi_tools_execute(dir, &rt, "todo", "{\"action\":\"add\",\"text\":\"ship pi-c\"}", &ab, &err);
    ASSERT_TRUE(!err && strstr(ta, "#1") != NULL, "todo add returns #1");
    free(ta);
    char *tl = pi_tools_execute(dir, &rt, "todo", "{\"action\":\"list\"}", &ab, &err);
    ASSERT_TRUE(!err && strstr(tl, "ship pi-c") != NULL, "todo list shows item");
    free(tl);
    char *tc = pi_tools_execute(dir, &rt, "todo", "{\"action\":\"clear\"}", &ab, &err);
    free(tc);

    pi_ext_runtime_free(&rt);

    /* Session save/load/HTML export */
    char *spath = pi_path_join(dir, "sess.jsonl");
    char *hpath = pi_path_join(dir, "sess.html");
    PiSession s;
    pi_session_init(&s, dir, true);
    s.path = pi_strdup(spath);
    PiMessage um;
    pi_msg_init(&um, PI_ROLE_USER);
    pi_msg_add_text(&um, "hello session");
    ASSERT_TRUE(pi_session_append_msg(&s, &um, NULL), "session append user");
    pi_msg_free(&um);
    pi_session_free(&s);

    PiSession s2;
    pi_session_init(&s2, dir, false);
    ASSERT_TRUE(pi_session_load(&s2, spath), "session reload");
    ASSERT_TRUE(s2.msg_count == 1, "reloaded session has 1 msg");
    ASSERT_STREQ(s2.messages[0].blocks[0].text, "hello session", "reloaded text matches");
    pi_session_free(&s2);

    char herr[128];
    ASSERT_TRUE(pi_session_export_html(spath, hpath, herr, sizeof(herr)), "session HTML export");
    char *html = pi_read_file(hpath, NULL);
    ASSERT_TRUE(html != NULL && strstr(html, "hello session") != NULL, "exported HTML contains msg");
    free(html);
    free(spath);
    free(hpath);

    /* Clean up tmpdir */
    char *rm = pi_tool_bash("/tmp", NULL, &ab, &err);
    free(rm);
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    (void)system(cmd);
}

static void test_settings_auth_and_screen(void) {
    /* Use isolated temporary HOME so real ~/.pi is never touched */
    char tmp[] = "/tmp/pi_c_home_XXXXXX";
    char *fake_home = mkdtemp(tmp);
    ASSERT_TRUE(fake_home != NULL, "mkdtemp fake home");
    char *orig_home = getenv("HOME") ? pi_strdup(getenv("HOME")) : NULL;
    setenv("HOME", fake_home, 1);

    PiSettings st;
    pi_settings_defaults(&st);
    snprintf(st.default_provider, sizeof(st.default_provider), "openai");
    snprintf(st.default_model, sizeof(st.default_model), "gpt-4o");
    snprintf(st.default_thinking, sizeof(st.default_thinking), "medium");
    st.expand_tools = true;
    st.show_thinking = false;
    ASSERT_TRUE(pi_settings_save(&st), "settings save");

    PiSettings st2;
    ASSERT_TRUE(pi_settings_load(&st2), "settings reload");
    ASSERT_STREQ(st2.default_provider, "openai", "settings default_provider");
    ASSERT_STREQ(st2.default_model, "gpt-4o", "settings default_model");
    ASSERT_STREQ(st2.default_thinking, "medium", "settings default_thinking");
    ASSERT_TRUE(st2.expand_tools == true, "settings expand_tools");
    ASSERT_TRUE(st2.show_thinking == false, "settings show_thinking");

    /* Auth JSON persistence */
    ASSERT_TRUE(pi_auth_set_key("anthropic", "sk-ant-test-1"), "auth set anthropic");
    ASSERT_TRUE(pi_auth_set_key("openai", "sk-oai-test-2"), "auth set openai");
    ASSERT_TRUE(pi_auth_status("anthropic", NULL) == PI_AUTH_FILE, "auth status file anthropic");
    ASSERT_TRUE(pi_auth_status("openai", NULL) == PI_AUTH_FILE, "auth status file openai");
    ASSERT_TRUE(pi_auth_remove_key("anthropic"), "auth remove anthropic");
    ASSERT_TRUE(pi_auth_status("openai", NULL) == PI_AUTH_FILE, "auth preserves other provider");

    /* Expanded catalog synced from models.dev */
    size_t mc = 0;
    const PiModelInfo *all = pi_provider_list_all(&mc);
    ASSERT_TRUE(all != NULL && mc >= 300, "expanded model catalog has 300+ models");
    size_t pcount = 0;
    const char *const *provs = pi_provider_names(&pcount);
    ASSERT_TRUE(provs != NULL && pcount >= 15, "15+ providers registered");
    const char *must_have[] = {
        "anthropic", "openai", "google", "xai", "deepseek", "groq",
        "mistral", "moonshotai", "zhipuai", "openrouter", "ollama", NULL
    };
    for (int i = 0; must_have[i]; i++) {
        bool found = false;
        for (size_t j = 0; j < mc; j++) {
            if (strcmp(all[j].provider, must_have[i]) == 0) { found = true; break; }
        }
        ASSERT_TRUE(found, "catalog includes provider");
    }

    /* Screen UTF-8 width + wrap helpers */
    ASSERT_TRUE(pi_utf8_display_width("abc") == 3, "width ascii");
    ASSERT_TRUE(pi_utf8_display_width("\x1b[36mhello\x1b[0m") == 5, "width strips ANSI escapes");
    ASSERT_TRUE(pi_utf8_display_width("π") == 1, "width UTF-8 pi symbol");

    size_t wn = 0;
    char **wl = pi_wrap_text("one two three four five", 10, &wn);
    ASSERT_TRUE(wn >= 2, "wrap_text splits long line");
    pi_free_wrapped(wl, wn);

    if (orig_home) { setenv("HOME", orig_home, 1); free(orig_home); }
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", fake_home);
    (void)system(cmd);
}

static void test_oauth_and_pi_auth_compat(void) {
    /* SHA-256 FIPS 180-4 test vectors */
    uint8_t digest[32];
    char hex[65];
    pi_sha256((const uint8_t *)"", 0, digest);
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    ASSERT_STREQ(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "sha256 empty");

    pi_sha256((const uint8_t *)"abc", 3, digest);
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    ASSERT_STREQ(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "sha256 abc");

    /* Base64URL round-trip */
    char *b64 = pi_base64url_encode((const uint8_t *)"hello-pi", 8);
    size_t dlen = 0;
    uint8_t *dec = pi_base64url_decode(b64, &dlen);
    ASSERT_TRUE(dlen == 8 && memcmp(dec, "hello-pi", 8) == 0, "base64url round-trip");
    free(b64); free(dec);

    /* OAuth callback parser */
    char *code = NULL, *state = NULL;
    pi_oauth_parse_callback_input("http://localhost:1455/auth/callback?code=abc123&state=xyz789", &code, &state);
    ASSERT_STREQ(code, "abc123", "callback url code");
    ASSERT_STREQ(state, "xyz789", "callback url state");
    free(code); free(state);

    pi_oauth_parse_callback_input("c999#s888", &code, &state);
    ASSERT_STREQ(code, "c999", "code#state code");
    ASSERT_STREQ(state, "s888", "code#state state");
    free(code); free(state);

    /* Copilot proxy-ep base URL extractor */
    char *curl_url = pi_oauth_extract_copilot_base_url("tid=1;proxy-ep=proxy.individual.githubcopilot.com;exp=9");
    ASSERT_STREQ(curl_url, "https://api.individual.githubcopilot.com", "copilot proxy-ep -> api url");
    free(curl_url);

    /* JWT chatgpt_account_id extractor (synthetic unsigned JWT) */
    const char *payload = "{\"https://api.openai.com/auth\":{\"chatgpt_account_id\":\"acct_test_123\"}}";
    char *pb64 = pi_base64url_encode((const uint8_t *)payload, strlen(payload));
    StrBuf jwt; sb_init(&jwt);
    sb_printf(&jwt, "hdr.%s.sig", pb64);
    char *aid = pi_oauth_extract_jwt_account_id(jwt.data);
    ASSERT_STREQ(aid, "acct_test_123", "jwt accountId extract");
    free(pb64); free(aid); sb_free(&jwt);

    /* ~/.pi/agent/auth.json compatibility + preserving extra fields */
    char tmp[] = "/tmp/pi_c_oauth_XXXXXX";
    char *fake_home = mkdtemp(tmp);
    char *orig_home = getenv("HOME") ? pi_strdup(getenv("HOME")) : NULL;
    setenv("HOME", fake_home, 1);

    char *apath = pi_path_join(fake_home, ".pi/agent/auth.json");
    const char *seed = "{\"google-ai-ultra\":{\"type\":\"oauth\",\"access\":\"tok_u\",\"refresh\":\"ref_u\",\"expires\":9999999999000,\"dpopKey\":{\"kty\":\"EC\"}}}";
    pi_write_file(apath, seed, strlen(seed));

    ASSERT_TRUE(pi_auth_set_oauth("openai-codex", "acc_c", "ref_c", 9999999999000LL, "acct_1", NULL), "auth set oauth");
    PiCredential c;
    ASSERT_TRUE(pi_auth_get_credential("openai-codex", NULL, &c), "auth get oauth");
    ASSERT_TRUE(c.type == PI_CRED_OAUTH && c.source == PI_AUTH_OAUTH, "cred type oauth");
    ASSERT_STREQ(c.token, "acc_c", "oauth access token");
    ASSERT_STREQ(c.account_id, "acct_1", "oauth accountId");
    pi_cred_free(&c);

    /* Verify unrelated provider & nested dpopKey field were preserved verbatim */
    char *saved = pi_read_file(apath, NULL);
    ASSERT_TRUE(saved != NULL && strstr(saved, "dpopKey") != NULL && strstr(saved, "google-ai-ultra") != NULL, "preserves extra fields");
    free(saved);

    /* !command API key resolution */
    ASSERT_TRUE(pi_auth_set_key("deepseek", "!echo cmd-secret-xyz"), "auth set !command");
    ASSERT_TRUE(pi_auth_get_credential("deepseek", NULL, &c), "auth get !command");
    ASSERT_STREQ(c.token, "cmd-secret-xyz", "!command resolved");
    pi_cred_free(&c);

    free(apath);
    if (orig_home) { setenv("HOME", orig_home, 1); free(orig_home); }
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", fake_home);
    (void)system(cmd);
}

static void test_latency_fixes(void) {
    /* Gemini 4/3 thinkingLevel vs Gemini 2.5 thinkingBudget */
    PiModelInfo g4 = { "google", "gemini-4-neon", NULL, PI_WIRE_GOOGLE, 1000000, 65536, true, 0, 0, "https://generativelanguage.googleapis.com" };
    PiMessage um;
    pi_msg_init(&um, PI_ROLE_USER);
    pi_msg_add_text(&um, "hi");

    StrBuf j;
    sb_init(&j);
    pi_build_request_json(&g4, "sys", &um, 1, NULL, 0, PI_THINK_OFF, &j);
    ASSERT_TRUE(strstr(j.data, "\"thinkingLevel\":\"low\"") != NULL, "gemini-4-neon off uses thinkingLevel low");

    PiModelInfo g3f = { "google", "gemini-3.7-flash", NULL, PI_WIRE_GOOGLE, 1000000, 65536, true, 0, 0, "https://generativelanguage.googleapis.com" };
    sb_reset(&j);
    pi_build_request_json(&g3f, "sys", &um, 1, NULL, 0, PI_THINK_OFF, &j);
    ASSERT_TRUE(strstr(j.data, "\"thinkingLevel\":\"low\"") != NULL, "gemini-3.7-flash off uses thinkingLevel low");

    PiModelInfo g3fl = { "google", "gemini-3.5-flash-lite", NULL, PI_WIRE_GOOGLE, 1000000, 65536, true, 0, 0, "https://generativelanguage.googleapis.com" };
    sb_reset(&j);
    pi_build_request_json(&g3fl, "sys", &um, 1, NULL, 0, PI_THINK_OFF, &j);
    ASSERT_TRUE(strstr(j.data, "\"thinkingLevel\":\"minimal\"") != NULL, "gemini-3.5-flash-lite off uses thinkingLevel minimal");

    sb_reset(&j);
    pi_build_request_json(&g4, "sys", &um, 1, NULL, 0, PI_THINK_HIGH, &j);
    ASSERT_TRUE(strstr(j.data, "\"thinkingLevel\":\"high\",\"includeThoughts\":true") != NULL, "gemini-4 high sets includeThoughts");

    PiModelInfo g25 = { "google", "gemini-2.5-flash", NULL, PI_WIRE_GOOGLE, 1000000, 65536, true, 0, 0, "https://generativelanguage.googleapis.com" };
    sb_reset(&j);
    pi_build_request_json(&g25, "sys", &um, 1, NULL, 0, PI_THINK_OFF, &j);
    ASSERT_TRUE(strstr(j.data, "\"thinkingBudget\":0") != NULL, "gemini-2.5-flash off sets thinkingBudget 0");

    sb_reset(&j);
    pi_build_request_json(&g25, "sys", &um, 1, NULL, 0, PI_THINK_LOW, &j);
    ASSERT_TRUE(strstr(j.data, "\"thinkingBudget\":2048,\"includeThoughts\":true") != NULL, "gemini-2.5-flash low sets includeThoughts");

    /* Anthropic ephemeral prompt caching on system block */
    PiModelInfo ant = { "anthropic", "claude-sonnet-4-5", NULL, PI_WIRE_ANTHROPIC, 200000, 16384, true, 0, 0, "https://api.anthropic.com" };
    sb_reset(&j);
    pi_build_request_json(&ant, "sys prompt", &um, 1, NULL, 0, PI_THINK_OFF, &j);
    ASSERT_TRUE(strstr(j.data, "\"cache_control\":{\"type\":\"ephemeral\"}") != NULL, "anthropic caches system prompt");
    sb_free(&j);
    pi_msg_free(&um);

    /* context.c must NOT walk up into ~/.git and pull in ~/AGENTS.md */
    char tmp[] = "/tmp/pi_c_ctx_XXXXXX";
    char *fake_home = mkdtemp(tmp);
    char *orig_home = getenv("HOME") ? pi_strdup(getenv("HOME")) : NULL;
    setenv("HOME", fake_home, 1);

    char *home_git = pi_path_join(fake_home, ".git");
    pi_mkdir_p(home_git);
    char *home_agents = pi_path_join(fake_home, "AGENTS.md");
    pi_write_file(home_agents, "UNRELATED_HOME_BLOAT_SECRET", 27);
    char *proj = pi_path_join(fake_home, "dev/myproj");
    pi_mkdir_p(proj);

    char *sys_prompt = pi_context_build_system_prompt(proj, NULL);
    ASSERT_TRUE(sys_prompt != NULL && strstr(sys_prompt, "UNRELATED_HOME_BLOAT_SECRET") == NULL,
        "does not pull ~/AGENTS.md via ~/.git");
    free(sys_prompt);
    free(proj); free(home_agents); free(home_git);
    if (orig_home) { setenv("HOME", orig_home, 1); free(orig_home); }
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", fake_home);
    (void)system(cmd);
}

static void test_perf_and_compat(void) {
    /* 1) Dynamic tool-call accumulator: 64 OpenAI tool calls in one turn */
    {
        PiStreamAccumulator acc;
        pi_stream_acc_init(&acc, PI_WIRE_OPENAI, NULL);
        for (int i = 0; i < 64; i++) {
            char line[256];
            snprintf(line, sizeof(line),
                "{\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":%d,\"id\":\"c_%d\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"f%d.txt\\\"}\"}}]}}]}",
                i, i, i);
            pi_stream_acc_feed_sse(&acc, "", line);
        }
        pi_stream_acc_finalize(&acc, NULL);
        ASSERT_TRUE(acc.assistant_msg.block_count == 64, "accumulator keeps all 64 tool calls");
        ASSERT_STREQ(acc.assistant_msg.blocks[0].id, "c_0", "first tool call id");
        ASSERT_STREQ(acc.assistant_msg.blocks[63].id, "c_63", "64th tool call id");
        ASSERT_STREQ(acc.assistant_msg.blocks[63].args_json, "{\"path\":\"f63.txt\"}", "64th tool call args");
        pi_stream_acc_free(&acc);
    }

    /* 2) Parallel bash batch execution: 8 commands + exit code + order preserved */
    {
        PiBashJob jobs[8];
        char arg_bufs[8][64];
        memset(jobs, 0, sizeof(jobs));
        for (int i = 0; i < 8; i++) {
            if (i == 5) snprintf(arg_bufs[i], sizeof(arg_bufs[i]), "{\"command\":\"echo err5; exit 3\"}");
            else snprintf(arg_bufs[i], sizeof(arg_bufs[i]), "{\"command\":\"echo ok_%d\"}", i);
            jobs[i].args_json = arg_bufs[i];
        }
        pi_tool_bash_batch(".", jobs, 8, NULL);
        bool all_ok = true;
        for (int i = 0; i < 8; i++) {
            if (!jobs[i].result) { all_ok = false; continue; }
            if (i == 5) {
                if (!jobs[i].is_error || !strstr(jobs[i].result, "err5") || !strstr(jobs[i].result, "exit code 3")) all_ok = false;
            } else {
                char expected[32];
                snprintf(expected, sizeof(expected), "ok_%d", i);
                if (jobs[i].is_error || !strstr(jobs[i].result, expected)) all_ok = false;
            }
            free(jobs[i].result);
        }
        ASSERT_TRUE(all_ok, "pi_tool_bash_batch executes 8 jobs with exact ordering and exit codes");
    }

    /* 3) Upstream Pi v3 JSONL session compatibility */
    {
        char tmp[] = "/tmp/pi_v3_sess_XXXXXX";
        int fd = mkstemp(tmp);
        ASSERT_TRUE(fd >= 0, "create temp v3 session file");
        if (fd >= 0) {
            const char *v3 =
                "{\"type\":\"session\",\"version\":3,\"id\":\"v3-abc\",\"cwd\":\"/tmp\"}\n"
                "{\"type\":\"message\",\"id\":\"e1\",\"parentId\":null,\"message\":{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"hello v3\"}]}}\n"
                "{\"type\":\"message\",\"id\":\"e2\",\"parentId\":\"e1\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"thinking\",\"thinking\":\"hmm\"},{\"type\":\"text\",\"text\":\"hi!\"},{\"type\":\"toolCall\",\"id\":\"tc1\",\"name\":\"read\",\"arguments\":{\"path\":\"a.txt\"}}],\"usage\":{\"input\":11,\"output\":7,\"cost\":{\"total\":0.002}}}}\n"
                "{\"type\":\"message\",\"id\":\"e3\",\"parentId\":\"e2\",\"message\":{\"role\":\"toolResult\",\"toolCallId\":\"tc1\",\"toolName\":\"read\",\"content\":[{\"type\":\"text\",\"text\":\"file body\"}],\"isError\":false}}\n";
            ssize_t w = write(fd, v3, strlen(v3));
            (void)w;
            close(fd);

            PiSession s;
            pi_session_init(&s, "/tmp", false);
            bool loaded = pi_session_load(&s, tmp);
            ASSERT_TRUE(loaded, "pi_session_load reads v3 session");
            ASSERT_STREQ(s.session_id, "v3-abc", "v3 session id parsed");
            ASSERT_TRUE(s.msg_count == 3, "v3 session loaded 3 messages");
            ASSERT_TRUE(s.messages[0].role == PI_ROLE_USER, "v3 msg 0 role user");
            ASSERT_STREQ(s.messages[0].blocks[0].text, "hello v3", "v3 msg 0 text");
            ASSERT_TRUE(s.messages[1].role == PI_ROLE_ASSISTANT && s.messages[1].block_count == 3, "v3 msg 1 assistant 3 blocks");
            ASSERT_STREQ(s.messages[1].blocks[2].name, "read", "v3 toolCall name");
            ASSERT_TRUE(s.messages[2].role == PI_ROLE_TOOL && s.messages[2].block_count == 1, "v3 msg 2 toolResult");
            ASSERT_STREQ(s.messages[2].blocks[0].text, "file body", "v3 toolResult text");
            ASSERT_TRUE(s.total_usage.input_tokens == 11 && s.total_usage.output_tokens == 7, "v3 usage accumulated");
            pi_session_free(&s);
            unlink(tmp);
        }
    }

    /* 4) Fast json_write_escaped_n edge cases */
    {
        StrBuf sb;
        sb_init(&sb);
        const char *raw = "plain_prefix_0123456789\"quote\"\\slash\n\t\x01tail";
        json_write_escaped_n(&sb, raw, strlen(raw));
        ASSERT_STREQ(sb.data, "\"plain_prefix_0123456789\\\"quote\\\"\\\\slash\\n\\t\\u0001tail\"", "fast json_write_escaped_n");
        sb_free(&sb);
    }
}

static char *mock_cm_tool(const char *tool_name, const char *args_json, void *ud, bool *is_error) {
    (void)ud;
    if (is_error) *is_error = false;
    if (strcmp(tool_name, "echo_json") == 0) {
        return pi_strdup(args_json ? args_json : "{}");
    }
    if (strcmp(tool_name, "read") == 0) {
        return pi_strdup("{\"content\":\"hello from mock read\"}");
    }
    if (is_error) *is_error = true;
    return pi_strdup("unknown mock tool");
}

static void test_parity_features(void) {
    /* 1) QuickJS Codemode: arithmetic, console.log, store/load, async tools, timeout */
    {
        PiCodeModeStore st;
        pi_cm_store_init(&st);
        PiToolDef tdefs[] = {
            { "read", "mock read", "{}" },
            { "echo_json", "mock echo", "{}" }
        };
        PiCodeModeHost host = {
            .call_tool = mock_cm_tool,
            .tool_userdata = NULL,
            .tools = tdefs,
            .tool_count = 2,
            .store = &st,
            .abort_flag = NULL
        };

        bool err = false;
        char *r1 = pi_codemode_exec(
            "{\"code\":\"const d = await tools.read({path:'x.txt'}); console.log('got', d.content); store('k', 41); return 1 + load('k');\"}",
            &host, &err);
        ASSERT_TRUE(!err && r1 && strstr(r1, "got hello from mock read") && strstr(r1, "42"),
            "codemode runs async tool, console.log, and store/load");
        free(r1);

        char *r2 = pi_codemode_exec("{\"code\":\"return load('k') * 2;\"}", &host, &err);
        ASSERT_TRUE(!err && r2 && strcmp(r2, "82") == 0, "codemode persists store across calls");
        free(r2);

        int64_t t0 = pi_now_ms();
        char *r3 = pi_codemode_exec("{\"code\":\"while (true) {}\",\"timeout_ms\":120}", &host, &err);
        int64_t dt = pi_now_ms() - t0;
        ASSERT_TRUE(err && r3 && strstr(r3, "timed out") && dt < 2000, "codemode aborts infinite loop on timeout");
        free(r3);
        pi_cm_store_free(&st);
    }

    /* 2) Plain JS extension lazy loading & registerTool */
    {
        char tmp[] = "/tmp/pi_jsext_XXXXXX";
        char *dir = mkdtemp(tmp);
        char *js_path = pi_path_join(dir, "double.js");
        const char *js_src =
            "pi.registerTool({\n"
            "  name: 'js_double',\n"
            "  description: 'Doubles n',\n"
            "  parameters: { type: 'object', properties: { n: { type: 'number' } } },\n"
            "  execute(args) { return { result: args.n * 2 }; }\n"
            "});\n";
        pi_write_file(js_path, js_src, strlen(js_src));

        PiJsExtRuntime jrt;
        pi_js_ext_init(&jrt);
        const char *extras[1] = { js_path };
        pi_js_ext_load_dirs(&jrt, dir, extras, 1);
        ASSERT_TRUE(pi_js_ext_has_tool(&jrt, "js_double"), "JS extension registered js_double");
        bool err = false;
        char *jr = pi_js_ext_exec_tool(&jrt, "js_double", "{\"n\":21}", &err);
        ASSERT_TRUE(!err && jr && strstr(jr, "42"), "JS extension tool executed");
        free(jr);
        pi_js_ext_free(&jrt);
        free(js_path);
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        (void)system(cmd);
    }

    /* 3) Goals lifecycle: conditional tool visibility + persistence */
    {
        char tmp[] = "/tmp/pi_goal_XXXXXX";
        char *dir = mkdtemp(tmp);
        PiGoalState g;
        pi_goal_init(&g, dir);
        ASSERT_TRUE(!pi_goal_is_tool(&g, "goal_update"), "inactive goal hides goal_update");
        pi_goal_start(&g, "Ship feature X");
        ASSERT_TRUE(pi_goal_is_tool(&g, "goal_update") && pi_goal_is_tool(&g, "goal_complete"),
            "active goal exposes goal tools");
        bool err = false;
        char *r1 = pi_goal_exec_tool(&g, "goal_update", "{\"action\":\"add\",\"text\":\"Write tests\"}", &err);
        ASSERT_TRUE(!err && strstr(r1, "#1"), "goal_update adds criterion");
        free(r1);
        char *r2 = pi_goal_exec_tool(&g, "goal_update", "{\"action\":\"done\",\"id\":1}", &err);
        ASSERT_TRUE(!err && strstr(r2, "done"), "goal_update marks done");
        free(r2);
        pi_goal_free(&g);

        PiGoalState g2;
        pi_goal_init(&g2, dir);
        ASSERT_TRUE(pi_goal_load(&g2) && g2.active && g2.item_count == 1 && g2.items[0].done,
            "goal persists across reload");
        char *r3 = pi_goal_exec_tool(&g2, "goal_complete", "{\"summary\":\"All green\"}", &err);
        ASSERT_TRUE(!err && !g2.active && strstr(r3, "All green"), "goal_complete deactivates goal");
        free(r3);
        pi_goal_free(&g2);
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        (void)system(cmd);
    }

    /* 4) MCP stdio end-to-end with tiny Python MCP server */
    {
        char tmp[] = "/tmp/pi_mcp_XXXXXX";
        char *dir = mkdtemp(tmp);
        char *srv_py = pi_path_join(dir, "mock_mcp.py");
        const char *py_src =
            "import sys, json\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    m = msg.get('method')\n"
            "    mid = msg.get('id')\n"
            "    if mid is None: continue\n"
            "    if m == 'initialize':\n"
            "        res = {'protocolVersion':'2024-11-05','capabilities':{},'serverInfo':{'name':'mock','version':'1.0'}}\n"
            "    elif m == 'tools/list':\n"
            "        res = {'tools':[{'name':'ping','description':'Ping','inputSchema':{'type':'object','properties':{'msg':{'type':'string'}}}}]}\n"
            "    elif m == 'tools/call':\n"
            "        args = msg['params'].get('arguments',{})\n"
            "        res = {'content':[{'type':'text','text':'pong:' + args.get('msg','')}]}\n"
            "    else:\n"
            "        res = {}\n"
            "    sys.stdout.write(json.dumps({'jsonrpc':'2.0','id':mid,'result':res}) + '\\n')\n"
            "    sys.stdout.flush()\n";
        pi_write_file(srv_py, py_src, strlen(py_src));

        char *add_argv[] = { (char *)"pi", (char *)"mcp", (char *)"add", (char *)"demo", (char *)"-l", (char *)"--", (char *)"python3", srv_py };
        ASSERT_TRUE(pi_mcp_cli(8, add_argv, dir) == 0, "pi mcp add stdio server");

        PiMcpManager m;
        pi_mcp_init(&m);
        pi_mcp_load_and_connect(&m, dir, false);
        ASSERT_TRUE(m.server_count == 1 && m.servers[0].connected, "MCP stdio connected");
        ASSERT_TRUE(pi_mcp_has_tool(&m, "mcp__demo__ping"), "MCP discovered mcp__demo__ping");
        bool err = false;
        char *mr = pi_mcp_call_tool(&m, "mcp__demo__ping", "{\"msg\":\"hi\"}", &err);
        ASSERT_TRUE(!err && mr && strcmp(mr, "pong:hi") == 0, "MCP stdio tools/call returned pong:hi");
        free(mr);
        pi_mcp_free(&m);

        char *rm_argv[] = { (char *)"pi", (char *)"mcp", (char *)"remove", (char *)"demo", (char *)"-l" };
        ASSERT_TRUE(pi_mcp_cli(5, rm_argv, dir) == 0, "pi mcp remove stdio server");
        free(srv_py);
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        (void)system(cmd);
    }

    /* 5) Subagent nesting depth guard */
    {
        PiAgent ag;
        memset(&ag, 0, sizeof(ag));
        ag.depth = 3;
        bool err = false;
        char *sr = pi_subagent_exec(&ag, "{\"task\":\"too deep\"}", &err);
        ASSERT_TRUE(err && sr && strstr(sr, "depth"), "subagent rejects nesting >= 3");
        free(sr);
    }

    /* 6) Multi-edit array + SKILL.md frontmatter description + ~/.agents/skills */
    {
        char tmp[] = "/tmp/pi_gaps_XXXXXX";
        char *dir = mkdtemp(tmp);
        char *f = pi_path_join(dir, "multi.txt");
        pi_write_file(f, "alpha\nbeta\ngamma\n", 17);
        StrBuf args; sb_init(&args);
        sb_puts(&args, "{\"path\":");
        json_write_escaped(&args, f);
        sb_puts(&args, ",\"edits\":[{\"oldText\":\"alpha\",\"newText\":\"ALPHA\"},{\"oldText\":\"gamma\",\"newText\":\"GAMMA\"}]}");
        bool err = false;
        char *er = pi_tool_edit(dir, args.data, &err);
        ASSERT_TRUE(!err && er && strstr(er, "Applied 2 edits"), "multi-edit array applied 2 edits");
        free(er); sb_free(&args);
        size_t flen = 0;
        char *after = pi_read_file(f, &flen);
        ASSERT_STREQ(after, "ALPHA\nbeta\nGAMMA\n", "multi-edit updated content matches");
        free(after); free(f);

        char *orig_home = getenv("HOME") ? pi_strdup(getenv("HOME")) : NULL;
        setenv("HOME", dir, 1);
        char *sk_dir = pi_path_join(dir, ".agents/skills/my-skill");
        pi_mkdir_p(sk_dir);
        char *sk_md = pi_path_join(sk_dir, "SKILL.md");
        const char *md = "---\nname: my-skill\ndescription: Does awesome checks\n---\nBody\n";
        pi_write_file(sk_md, md, strlen(md));
        StrBuf list; sb_init(&list);
        pi_context_list_skills(dir, &list);
        ASSERT_TRUE(list.data && strstr(list.data, "my-skill: Does awesome checks"),
            "pi_context_list_skills reads ~/.agents/skills and YAML description");
        sb_free(&list);
        free(sk_md); free(sk_dir);
        if (orig_home) { setenv("HOME", orig_home, 1); free(orig_home); }
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        (void)system(cmd);
    }
}

static void test_daily_driver_upgrades(void) {
    /* 1) Standard base64 encoding RFC 4648 vectors */
    {
        char *b0 = pi_base64_encode((const uint8_t *)"", 0);
        char *b1 = pi_base64_encode((const uint8_t *)"f", 1);
        char *b2 = pi_base64_encode((const uint8_t *)"fo", 2);
        char *b3 = pi_base64_encode((const uint8_t *)"foo", 3);
        char *b6 = pi_base64_encode((const uint8_t *)"foobar", 6);
        ASSERT_STREQ(b0, "", "base64 empty");
        ASSERT_STREQ(b1, "Zg==", "base64 f");
        ASSERT_STREQ(b2, "Zm8=", "base64 fo");
        ASSERT_STREQ(b3, "Zm9v", "base64 foo");
        ASSERT_STREQ(b6, "Zm9vYmFy", "base64 foobar");
        free(b0); free(b1); free(b2); free(b3); free(b6);
    }

    /* 2) Multimodal PI_BLOCK_IMAGE serialization across Anthropic, OpenAI, Google */
    {
        PiMessage um;
        pi_msg_init(&um, PI_ROLE_USER);
        pi_msg_add_text(&um, "What is this?");
        pi_msg_add_image(&um, "image/png", "Zm9v", "shot.png");

        PiModelInfo ant = { "anthropic", "claude-sonnet-4-5", NULL, PI_WIRE_ANTHROPIC, 200000, 16384, false, 0, 0, "https://api.anthropic.com" };
        PiModelInfo oai = { "openai", "gpt-4o", NULL, PI_WIRE_OPENAI, 128000, 16384, false, 0, 0, "https://api.openai.com/v1" };
        PiModelInfo gem = { "google", "gemini-2.5-flash", NULL, PI_WIRE_GOOGLE, 1000000, 65536, false, 0, 0, "https://generativelanguage.googleapis.com" };

        StrBuf j; sb_init(&j);
        pi_build_request_json(&ant, NULL, &um, 1, NULL, 0, PI_THINK_OFF, &j);
        ASSERT_TRUE(strstr(j.data, "\"type\":\"image\"") && strstr(j.data, "\"media_type\":\"image/png\"") && strstr(j.data, "\"data\":\"Zm9v\""),
            "anthropic encodes PI_BLOCK_IMAGE");

        sb_reset(&j);
        pi_build_request_json(&oai, NULL, &um, 1, NULL, 0, PI_THINK_OFF, &j);
        ASSERT_TRUE(strstr(j.data, "\"type\":\"image_url\"") && strstr(j.data, "data:image/png;base64,Zm9v"),
            "openai encodes PI_BLOCK_IMAGE as data URL");

        sb_reset(&j);
        pi_build_request_json(&gem, NULL, &um, 1, NULL, 0, PI_THINK_OFF, &j);
        ASSERT_TRUE(strstr(j.data, "\"inlineData\"") && strstr(j.data, "\"mimeType\":\"image/png\"") && strstr(j.data, "\"data\":\"Zm9v\""),
            "google encodes PI_BLOCK_IMAGE as inlineData");

        sb_free(&j);
        pi_msg_free(&um);
    }

    /* 3) @image.png expansion & base64 attachment */
    {
        char tmp[] = "/tmp/pi_img_XXXXXX";
        char *dir = mkdtemp(tmp);
        char *img = pi_path_join(dir, "shot.png");
        const char fake_png[] = { '\x89', 'P', 'N', 'G', '\r', '\n', '\x1a', '\n' };
        pi_write_file(img, fake_png, sizeof(fake_png));

        char *exp = pi_context_expand_at_files(dir, "check @shot.png", NULL, 0);
        ASSERT_TRUE(exp && strstr(exp, "[attached image: shot.png]"), "expand_at_files marks image without raw bytes");
        free(exp);

        PiMessage um;
        pi_msg_init(&um, PI_ROLE_USER);
        size_t added = pi_context_attach_images(dir, "check @shot.png", NULL, 0, &um);
        ASSERT_TRUE(added == 1 && um.block_count == 1 && um.blocks[0].type == PI_BLOCK_IMAGE &&
                    strcmp(um.blocks[0].mime_type, "image/png") == 0 &&
                    strcmp(um.blocks[0].text, "iVBORw0KGgo=") == 0,
            "pi_context_attach_images encodes @shot.png to base64");
        pi_msg_free(&um);

        ASSERT_STREQ(pi_image_mime_for_path("pic.JPEG"), "image/jpeg", "mime detection case-insensitive jpeg");
        ASSERT_TRUE(pi_image_mime_for_path("notes.txt") == NULL, "non-image returns NULL mime");

        free(img);
        char cmd[256];
        snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
        (void)system(cmd);
    }
}

static void test_wave1_parity(void) {
    /* 1) Extended thinking levels (minimal, xhigh, max) */
    {
        PiThinkingLevel tl = PI_THINK_OFF;
        ASSERT_TRUE(pi_parse_thinking("minimal", &tl) && tl == PI_THINK_MINIMAL, "parse minimal thinking");
        ASSERT_STREQ(pi_thinking_name(PI_THINK_MINIMAL), "minimal", "thinking name minimal");
        ASSERT_TRUE(pi_parse_thinking("xhigh", &tl) && tl == PI_THINK_XHIGH, "parse xhigh thinking");
        ASSERT_TRUE(pi_parse_thinking("max", &tl) && tl == PI_THINK_XHIGH, "parse max -> xhigh thinking");
        ASSERT_STREQ(pi_thinking_name(PI_THINK_XHIGH), "xhigh", "thinking name xhigh");

        PiModelInfo ant = { "anthropic", "claude-sonnet-4-5", NULL, PI_WIRE_ANTHROPIC, 200000, 16384, true, 0, 0, "https://api.anthropic.com" };
        PiMessage um; pi_msg_init(&um, PI_ROLE_USER); pi_msg_add_text(&um, "hi");
        StrBuf j; sb_init(&j);
        pi_build_request_json(&ant, NULL, &um, 1, NULL, 0, PI_THINK_MINIMAL, &j);
        ASSERT_TRUE(strstr(j.data, "\"budget_tokens\":1024") != NULL, "anthropic minimal budget 1024");
        sb_reset(&j);
        pi_build_request_json(&ant, NULL, &um, 1, NULL, 0, PI_THINK_XHIGH, &j);
        ASSERT_TRUE(strstr(j.data, "\"budget_tokens\":32768") != NULL, "anthropic xhigh budget 32768");
        sb_free(&j);
        pi_msg_free(&um);
    }

    /* Isolated temp dirs for agent/session/workspace */
    char tmp[] = "/tmp/pi_w1_XXXXXX";
    char *dir = mkdtemp(tmp);
    char *adir = pi_path_join(dir, "agent");
    char *sdir = pi_path_join(dir, "sessions");
    pi_mkdir_p(adir);
    pi_mkdir_p(sdir);
    pi_settings_set_agent_dir(adir);
    pi_settings_set_session_dir(sdir);

    /* 2) Tool filtering & modes (plan, fast, default) */
    {
        PiModelInfo m = { "openai", "gpt-4o", NULL, PI_WIRE_OPENAI, 128000, 16384, true, 0, 0, "https://api.openai.com/v1" };
        PiAgent ag;
        pi_agent_init(&ag, dir, &m, "test", PI_THINK_HIGH, false, false);
        pi_agent_configure_tools(&ag, "read,grep,bash,-bash", NULL, false, false);
        size_t tc = 0;
        PiToolDef *td = pi_agent_build_tools(&ag, &tc);
        ASSERT_TRUE(tc == 2, "tools allow read,grep minus bash leaves 2");
        ASSERT_TRUE(pi_agent_tool_allowed(&ag, "read") && pi_agent_tool_allowed(&ag, "grep") && !pi_agent_tool_allowed(&ag, "bash"),
            "tool allow/exclude filter enforced");
        pi_tools_free_defs(td);

        ASSERT_TRUE(pi_agent_set_mode(&ag, "plan"), "set mode plan");
        ASSERT_TRUE(!pi_agent_tool_allowed(&ag, "write") && !pi_agent_tool_allowed(&ag, "edit"), "plan mode blocks mutating tools");
        ASSERT_TRUE(pi_agent_set_mode(&ag, "fast"), "set mode fast");
        ASSERT_TRUE(ag.thinking == PI_THINK_OFF, "fast mode sets thinking off");

        ag.no_tools = true;
        td = pi_agent_build_tools(&ag, &tc);
        ASSERT_TRUE(tc == 0, "--no-tools disables all tools");
        pi_tools_free_defs(td);
        ag.no_tools = false;
        ag.no_builtin_tools = true;
        td = pi_agent_build_tools(&ag, &tc);
        ASSERT_TRUE(!pi_agent_tool_allowed(&ag, "read") && !pi_agent_tool_allowed(&ag, "bash"), "--no-builtin-tools hides builtins");
        pi_tools_free_defs(td);

        pi_agent_free(&ag);
    }

    /* 3) Prompt templates loading & expansion */
    {
        char *pdir = pi_path_join(dir, ".pi/prompts");
        pi_mkdir_p(pdir);
        char *tfile = pi_path_join(pdir, "fix.md");
        const char *tcontent =
            "---\n"
            "description: \"Fix a bug in file\"\n"
            "---\n"
            "Fix $1 in $2. Extra: ${@:3} (all: $ARGUMENTS)\n";
        pi_write_file(tfile, tcontent, strlen(tcontent));

        PiTemplateSet tset;
        pi_templates_init(&tset);
        pi_templates_load(&tset, dir, NULL, 0, NULL, 0, false);
        const PiPromptTemplate *tpl = pi_templates_find(&tset, "fix");
        ASSERT_TRUE(tpl != NULL, "template 'fix' discovered");
        ASSERT_STREQ(tpl->description, "Fix a bug in file", "template frontmatter description parsed");
        char *exp = pi_templates_expand(tpl, "crash app.c urgent now");
        ASSERT_TRUE(exp && strstr(exp, "Fix crash in app.c. Extra: urgent now (all: crash app.c urgent now)"),
            "template $1/$2/${@:3}/$ARGUMENTS expanded");
        free(exp);
        pi_templates_free(&tset);
        free(tfile);
        free(pdir);
    }

    /* 4) Themes: built-ins + custom JSON hex file */
    {
        PiTheme th;
        pi_theme_builtin("orbital", &th);
        ASSERT_STREQ(th.name, "orbital", "orbital builtin theme name");
        ASSERT_TRUE(strstr(th.fg_cyan, "\x1b[38;2;") != NULL, "orbital theme fg_cyan ANSI truecolor");

        char *tf = pi_path_join(dir, "custom_theme.json");
        const char *tj = "{\"name\":\"mint\",\"colors\":{\"fg_cyan\":\"#11aa99\",\"bg_user\":\"#010203\"}}";
        pi_write_file(tf, tj, strlen(tj));
        ASSERT_TRUE(pi_theme_load_file(tf, &th), "load custom JSON theme");
        ASSERT_STREQ(th.name, "mint", "custom theme name");
        ASSERT_STREQ(th.fg_cyan, "\x1b[38;2;17;170;153m", "hex fg_cyan converted to ANSI");
        ASSERT_STREQ(th.bg_user, "\x1b[48;2;1;2;3m", "hex bg_user converted to ANSI");
        free(tf);
    }

    /* 5) Session name, fork, rewind, partial ID lookup, Markdown export */
    {
        PiSession s;
        pi_session_init(&s, dir, true);
        ASSERT_TRUE(pi_session_create(&s, "mock-model"), "session create");
        ASSERT_TRUE(pi_session_set_name(&s, "Refactor auth"), "session set_name");
        char *orig_path = pi_strdup(s.path);
        char *orig_id = pi_strdup(s.session_id);

        PiMessage m1, m2, m3;
        pi_msg_init(&m1, PI_ROLE_USER); pi_msg_add_text(&m1, "first");
        pi_msg_init(&m2, PI_ROLE_ASSISTANT); pi_msg_add_text(&m2, "reply one");
        pi_msg_init(&m3, PI_ROLE_USER); pi_msg_add_text(&m3, "second");
        pi_session_append_msg(&s, &m1, NULL);
        pi_session_append_msg(&s, &m2, NULL);
        pi_session_append_msg(&s, &m3, NULL);
        pi_msg_free(&m1); pi_msg_free(&m2); pi_msg_free(&m3);

        /* Partial ID resolve */
        char prefix[9];
        snprintf(prefix, sizeof(prefix), "%.6s", orig_id);
        char *resolved = pi_session_resolve_path(dir, prefix);
        ASSERT_STREQ(resolved, orig_path, "partial session ID resolves to file");
        free(resolved);

        /* Fork */
        char ferr[128];
        ASSERT_TRUE(pi_session_fork(&s, "mock-model", ferr, sizeof(ferr)), "session fork succeeds");
        ASSERT_TRUE(strcmp(s.path, orig_path) != 0 && s.msg_count == 3, "fork creates new file keeping 3 msgs");
        ASSERT_STREQ(s.name, "Refactor auth", "fork preserves session name");

        /* Rewind + reload */
        ASSERT_TRUE(pi_session_rewind(&s, 2), "session rewind to 2 msgs");
        ASSERT_TRUE(s.msg_count == 2, "in-memory rewind msg_count == 2");
        char *fork_path = pi_strdup(s.path);
        pi_session_free(&s);

        PiSession s2;
        pi_session_init(&s2, dir, false);
        ASSERT_TRUE(pi_session_load(&s2, fork_path), "reload rewound fork");
        ASSERT_TRUE(s2.msg_count == 2, "reloaded session honors branch rewind");
        ASSERT_STREQ(s2.name, "Refactor auth", "reloaded session honors session_info name");
        pi_session_free(&s2);

        /* Markdown export */
        char *md_path = pi_path_join(dir, "export.md");
        char merr[128];
        ASSERT_TRUE(pi_session_export_md(fork_path, md_path, merr, sizeof(merr)), "export session to markdown");
        char *md = pi_read_file(md_path, NULL);
        ASSERT_TRUE(md && strstr(md, "# Refactor auth") && strstr(md, "reply one") && !strstr(md, "second"),
            "markdown export contains rewound transcript only");
        free(md);
        free(md_path);
        free(fork_path);
        free(orig_path);
        free(orig_id);
    }

    /* 6) JS Extension hooks (before_turn, tool_call block/inject) & registerCommand */
    {
        char *jfile = pi_path_join(dir, "hooks.js");
        const char *js =
            "pi.on('before_turn', (ev) => ({ inject: 'CTX:' + ev.prompt }));\n"
            "pi.on('tool_call', (ev) => ev.toolName === 'bash' ? { block: true, reason: 'NO_BASH' } : { inject: 'OK_INJ' });\n"
            "pi.registerCommand({ name: 'greet', description: 'Greet', execute: (a) => 'HI:' + a });\n";
        pi_write_file(jfile, js, strlen(js));

        PiJsExtRuntime jrt;
        pi_js_ext_init(&jrt);
        const char *extras[1] = { jfile };
        pi_js_ext_load_dirs_ex(&jrt, dir, extras, 1, true);
        ASSERT_TRUE(jrt.hook_count == 2 && jrt.cmd_count == 1, "JS hooks & command registered");

        StrBuf inj; sb_init(&inj);
        char *blk = NULL;
        ASSERT_TRUE(pi_js_ext_fire_before_turn(&jrt, "hello", &blk, &inj, NULL), "before_turn allows turn");
        ASSERT_STREQ(inj.data, "CTX:hello", "before_turn injects context");

        sb_reset(&inj);
        ASSERT_TRUE(!pi_js_ext_fire_tool_call(&jrt, "bash", "{}", &blk, &inj), "tool_call blocks bash");
        ASSERT_STREQ(blk, "NO_BASH", "tool_call block reason");
        free(blk); blk = NULL;

        sb_reset(&inj);
        ASSERT_TRUE(pi_js_ext_fire_tool_call(&jrt, "read", "{}", &blk, &inj), "tool_call allows read");
        ASSERT_STREQ(inj.data, "OK_INJ", "tool_call injects note");
        sb_free(&inj);

        bool found = false, jerr = false;
        char *cres = pi_js_ext_run_command(&jrt, "greet", "pi", &found, &jerr);
        ASSERT_TRUE(found && !jerr && strcmp(cres, "HI:pi") == 0, "JS registerCommand executes");
        free(cres);

        pi_js_ext_free(&jrt);
        free(jfile);
    }

    /* 7) Local package manager install -> dirs -> remove */
    {
        char *pkg_src = pi_path_join(dir, "my-pack");
        char *pkg_sk = pi_path_join(pkg_src, "skills");
        pi_mkdir_p(pkg_sk);
        char *av_install[] = { (char *)"pi", (char *)"install", pkg_src };
        ASSERT_TRUE(pi_packages_cli(3, av_install, dir) == 0, "pi install local package");

        size_t pn = 0;
        char **pdirs = pi_packages_dirs(dir, &pn);
        ASSERT_TRUE(pn == 1 && strcmp(pdirs[0], pkg_src) == 0, "pi_packages_dirs returns installed local package");
        pi_packages_free_dirs(pdirs, pn);

        char *av_remove[] = { (char *)"pi", (char *)"remove", (char *)"my-pack" };
        ASSERT_TRUE(pi_packages_cli(3, av_remove, dir) == 0, "pi remove local package");
        ASSERT_TRUE(pi_is_dir(pkg_src), "removing external local package does not delete user dir");
        free(pkg_sk);
        free(pkg_src);
    }

    pi_settings_set_agent_dir(NULL);
    pi_settings_set_session_dir(NULL);
    free(adir);
    free(sdir);
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    (void)system(cmd);
}

static void test_wave2_parity(void) {
    char tmp[] = "/tmp/pi_w2_XXXXXX";
    char *dir = mkdtemp(tmp);

    /* 1) Custom keybindings.json */
    {
        PiKeybindings kb;
        pi_keybindings_defaults(&kb);
        ASSERT_TRUE(pi_keybindings_match(&kb, PI_KEY_CTRL_L, 0) == PI_ACT_MODEL_SELECTOR, "default ctrl+l opens model selector");
        ASSERT_TRUE(pi_keybindings_match(&kb, PI_KEY_SHIFT_TAB, 0) == PI_ACT_CYCLE_THINKING, "default shift+tab cycles thinking");

        char *kb_dir = pi_path_join(dir, ".pi");
        pi_mkdir_p(kb_dir);
        char *kb_file = pi_path_join(kb_dir, "keybindings.json");
        const char *kb_json = "{\"model_selector\":\"alt+m\",\"open_tree\":\"ctrl+k\",\"fork\":\"alt+f\",\"toggle_tools\":\"bogus+++\"}";
        pi_write_file(kb_file, kb_json, strlen(kb_json));
        ASSERT_TRUE(pi_keybindings_load(&kb, dir), "load custom keybindings.json");
        ASSERT_TRUE(pi_keybindings_match(&kb, PI_KEY_ALT_CHAR, 'm') == PI_ACT_MODEL_SELECTOR, "custom alt+m -> model_selector");
        ASSERT_TRUE(pi_keybindings_match(&kb, PI_KEY_CTRL_K, 0) == PI_ACT_OPEN_TREE, "custom ctrl+k -> open_tree");
        ASSERT_TRUE(pi_keybindings_match(&kb, PI_KEY_ALT_CHAR, 'f') == PI_ACT_FORK, "custom alt+f -> fork");
        ASSERT_TRUE(pi_keybindings_match(&kb, PI_KEY_CTRL_O, 0) == PI_ACT_TOGGLE_TOOLS, "invalid binding keeps default ctrl+o");
        free(kb_file);
        free(kb_dir);
    }

    /* 2) HMAC-SHA256 RFC 4231 Test Case 2 + AWS SigV4 signing */
    {
        uint8_t mac[32];
        char hex[65];
        pi_hmac_sha256((const uint8_t *)"Jefe", 4, (const uint8_t *)"what do ya want for nothing?", 28, mac);
        pi_hex_lower(mac, 32, hex);
        ASSERT_STREQ(hex, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", "HMAC-SHA256 RFC 4231 vector 2");

        PiSigV4Input si = {
            .method = "POST",
            .host = "bedrock-runtime.us-east-1.amazonaws.com",
            .canonical_uri = "/model/anthropic.claude-3-5-sonnet/converse",
            .canonical_query = "",
            .service = "bedrock",
            .region = "us-east-1",
            .access_key = "AKIAIOSFODNN7EXAMPLE",
            .secret_key = "wJalrXUtnFEMI/K7MDENG/bPxRfiCYEXAMPLEKEY",
            .session_token = NULL,
            .amz_date = "20261228T010000Z",
            .content_type = "application/json",
            .payload = "{\"messages\":[]}",
            .payload_len = 15
        };
        PiSigV4Output so;
        ASSERT_TRUE(pi_sigv4_sign(&si, &so), "pi_sigv4_sign succeeds");
        ASSERT_TRUE(pi_starts_with(so.authorization, "AWS4-HMAC-SHA256 Credential=AKIAIOSFODNN7EXAMPLE/20261228/us-east-1/bedrock/aws4_request, SignedHeaders=content-type;host;x-amz-content-sha256;x-amz-date, Signature="),
            "SigV4 Authorization header format");
        ASSERT_TRUE(strlen(so.payload_sha256) == 64, "SigV4 payload sha256 hex length");
    }

    /* 3) Bedrock Converse request JSON & response parser */
    {
        PiModelInfo bm = { "amazon-bedrock", "anthropic.claude-3-5-sonnet-20241022-v2:0", NULL, PI_WIRE_BEDROCK, 200000, 4096, false, 3.0, 15.0, "https://bedrock-runtime.us-east-1.amazonaws.com" };
        PiMessage um; pi_msg_init(&um, PI_ROLE_USER); pi_msg_add_text(&um, "hello bedrock");
        PiToolDef td = { "read", "Read a file", "{\"type\":\"object\",\"properties\":{}}" };
        StrBuf j; sb_init(&j);
        pi_build_request_json(&bm, "sys note", &um, 1, &td, 1, PI_THINK_OFF, &j);
        ASSERT_TRUE(strstr(j.data, "\"inferenceConfig\"") && strstr(j.data, "\"toolConfig\"") && strstr(j.data, "hello bedrock"),
            "Bedrock Converse request serialization");
        sb_free(&j);
        pi_msg_free(&um);

        const char *fake_resp =
            "{\"output\":{\"message\":{\"role\":\"assistant\",\"content\":["
            "{\"text\":\"Done!\"},"
            "{\"toolUse\":{\"toolUseId\":\"tu_1\",\"name\":\"read\",\"input\":{\"path\":\"a.txt\"}}}"
            "]}},\"stopReason\":\"tool_use\",\"usage\":{\"inputTokens\":100,\"outputTokens\":20}}";
        PiMessage am; PiUsage u; char *stop = NULL; StrBuf err; sb_init(&err);
        ASSERT_TRUE(pi_bedrock_parse_response(fake_resp, &bm, &am, &u, &stop, &err), "Bedrock response parses");
        ASSERT_TRUE(am.block_count == 2 && am.blocks[0].type == PI_BLOCK_TEXT && am.blocks[1].type == PI_BLOCK_TOOL_CALL,
            "Bedrock response decodes text + toolUse");
        ASSERT_TRUE(u.input_tokens == 100 && u.output_tokens == 20 && u.cost_usd > 0.0, "Bedrock usage + cost parsed");
        ASSERT_STREQ(stop, "tool_use", "Bedrock stopReason parsed");
        free(stop); sb_free(&err); pi_msg_free(&am);
    }

    /* 4) Cloud provider base URLs & endpoints */
    {
        setenv("AZURE_OPENAI_ENDPOINT", "https://myres.openai.azure.com/", 1);
        setenv("AZURE_OPENAI_API_VERSION", "2024-12-01-preview", 1);
        PiModelInfo az = { "azure-openai", "gpt4o-deploy", NULL, PI_WIRE_OPENAI, 128000, 8192, false, 0, 0, "https://x" };
        char *ab = pi_get_base_url(&az);
        ASSERT_STREQ(ab, "https://myres.openai.azure.com", "azure base URL strips trailing slash");
        StrBuf u; sb_init(&u);
        pi_provider_build_endpoint(&az, ab, &u);
        ASSERT_STREQ(u.data, "https://myres.openai.azure.com/openai/deployments/gpt4o-deploy/chat/completions?api-version=2024-12-01-preview",
            "azure deployment endpoint URL");
        free(ab); sb_free(&u);
        unsetenv("AZURE_OPENAI_ENDPOINT");
        unsetenv("AZURE_OPENAI_API_VERSION");

        setenv("GOOGLE_CLOUD_PROJECT", "demo-proj", 1);
        setenv("GOOGLE_CLOUD_LOCATION", "europe-west4", 1);
        PiModelInfo vx = { "google-vertex", "gemini-2.5-pro", NULL, PI_WIRE_GOOGLE, 1000000, 8192, true, 0, 0, "https://x" };
        char *vb = pi_get_base_url(&vx);
        ASSERT_STREQ(vb, "https://europe-west4-aiplatform.googleapis.com", "vertex regional base URL");
        sb_init(&u);
        pi_provider_build_endpoint(&vx, vb, &u);
        ASSERT_STREQ(u.data, "https://europe-west4-aiplatform.googleapis.com/v1/projects/demo-proj/locations/europe-west4/publishers/google/models/gemini-2.5-pro:streamGenerateContent?alt=sse",
            "vertex streamGenerateContent URL");
        free(vb); sb_free(&u);
        unsetenv("GOOGLE_CLOUD_PROJECT");
        unsetenv("GOOGLE_CLOUD_LOCATION");

        setenv("CLOUDFLARE_ACCOUNT_ID", "acct123", 1);
        setenv("CLOUDFLARE_GATEWAY_ID", "gw456", 1);
        PiModelInfo cf = { "cloudflare-ai-gateway", "openai/gpt-4o", NULL, PI_WIRE_OPENAI, 128000, 8192, false, 0, 0, "https://x" };
        char *cb = pi_get_base_url(&cf);
        ASSERT_STREQ(cb, "https://gateway.ai.cloudflare.com/v1/acct123/gw456/compat", "cloudflare AI gateway compat URL");
        free(cb);
        unsetenv("CLOUDFLARE_ACCOUNT_ID");
        unsetenv("CLOUDFLARE_GATEWAY_ID");

        setenv("AWS_REGION", "ap-southeast-1", 1);
        PiModelInfo br = { "amazon-bedrock", "anthropic.claude-3:0", NULL, PI_WIRE_BEDROCK, 200000, 4096, false, 0, 0, "https://x" };
        char *bb = pi_get_base_url(&br);
        ASSERT_STREQ(bb, "https://bedrock-runtime.ap-southeast-1.amazonaws.com", "bedrock regional base URL");
        sb_init(&u);
        pi_provider_build_endpoint(&br, bb, &u);
        ASSERT_STREQ(u.data, "https://bedrock-runtime.ap-southeast-1.amazonaws.com/model/anthropic.claude-3%3A0/converse",
            "bedrock URL-encodes colon in model ID");
        free(bb); sb_free(&u);
        unsetenv("AWS_REGION");
    }

    /* 5) Full MCP stdio server: tools + resources + prompts */
    {
        char *srv_py = pi_path_join(dir, "mock_mcp.py");
        const char *py =
            "import json, sys\n"
            "for line in sys.stdin:\n"
            "    req = json.loads(line)\n"
            "    rid = req.get('id')\n"
            "    m = req.get('method')\n"
            "    if rid is None: continue\n"
            "    if m == 'initialize': res = {'protocolVersion':'2024-11-05','capabilities':{}}\n"
            "    elif m == 'tools/list': res = {'tools':[{'name':'ping','description':'Ping','inputSchema':{'type':'object','properties':{}}}]}\n"
            "    elif m == 'tools/call': res = {'content':[{'type':'text','text':'PONG_MCP'}]}\n"
            "    elif m == 'resources/list': res = {'resources':[{'uri':'memo://hello','name':'hello','mimeType':'text/plain','description':'Test memo'}]}\n"
            "    elif m == 'resources/read': res = {'contents':[{'uri':'memo://hello','text':'MEMO_BODY_42'}]}\n"
            "    elif m == 'prompts/list': res = {'prompts':[{'name':'greet','description':'Greeting prompt'}]}\n"
            "    elif m == 'prompts/get': res = {'messages':[{'role':'user','content':{'type':'text','text':'SAY_HI_FROM_MCP'}}]}\n"
            "    else: res = {}\n"
            "    sys.stdout.write(json.dumps({'jsonrpc':'2.0','id':rid,'result':res}) + '\\n')\n"
            "    sys.stdout.flush()\n";
        pi_write_file(srv_py, py, strlen(py));

        char *mcp_dir = pi_path_join(dir, ".pi");
        pi_mkdir_p(mcp_dir);
        char *mcp_cfg = pi_path_join(mcp_dir, "mcp.json");
        StrBuf cfg; sb_init(&cfg);
        sb_printf(&cfg, "{\"mcpServers\":{\"mock\":{\"command\":\"python3\",\"args\":[\"%s\"]}}}", srv_py);
        pi_write_file(mcp_cfg, cfg.data, cfg.len);
        sb_free(&cfg);

        PiMcpManager mm;
        pi_mcp_init(&mm);
        pi_mcp_load_and_connect(&mm, dir, false);
        ASSERT_TRUE(mm.tool_count == 1 && mm.resource_count == 1 && mm.prompt_count == 1,
            "MCP discovers tool, resource, and prompt");
        bool is_err = false;
        char *tres = pi_mcp_call_tool(&mm, "mcp__mock__ping", "{}", &is_err);
        ASSERT_TRUE(!is_err && strcmp(tres, "PONG_MCP") == 0, "MCP tools/call returns PONG_MCP");
        free(tres);

        char *rres = pi_mcp_read_resource(&mm, "memo://hello", &is_err);
        ASSERT_TRUE(!is_err && strcmp(rres, "MEMO_BODY_42") == 0, "MCP resources/read returns MEMO_BODY_42");
        free(rres);

        char *pres = pi_mcp_get_prompt(&mm, "mcp:mock:greet", NULL, &is_err);
        ASSERT_TRUE(!is_err && strcmp(pres, "SAY_HI_FROM_MCP") == 0, "MCP prompts/get returns SAY_HI_FROM_MCP");
        free(pres);

        char *st = pi_mcp_format_status(&mm);
        ASSERT_TRUE(st && strstr(st, "1 tools, 1 resources, 1 prompts"), "MCP status summarizes tools/resources/prompts");
        free(st);

        pi_mcp_free(&mm);
        free(mcp_cfg);
        free(mcp_dir);
        free(srv_py);
    }

    /* 6) Upstream parity edge cases: invalid JSON, edit ambiguity, fragmented SSE */
    {
        char jerr[128];
        ASSERT_TRUE(json_parse("{bad json", jerr, sizeof(jerr)) == NULL, "invalid JSON rejected cleanly");
        ASSERT_TRUE(json_parse("[1,2,3", jerr, sizeof(jerr)) == NULL, "unclosed JSON array rejected");

        char *ef = pi_path_join(dir, "dup.txt");
        pi_write_file(ef, "foo\nbar\nfoo\n", 12);
        bool eerr = false;
        char *eres = pi_tool_edit(dir, "{\"path\":\"dup.txt\",\"old_text\":\"foo\",\"new_text\":\"baz\"}", &eerr);
        ASSERT_TRUE(eerr, "edit rejects ambiguous non-unique old_text");
        free(eres);
        free(ef);

        PiStreamAccumulator acc;
        pi_stream_acc_init(&acc, PI_WIRE_OPENAI, NULL);
        pi_stream_acc_feed_sse(&acc, NULL, "{\"choices\":[{\"delta\":{\"content\":\"Hel\"}}]}");
        pi_stream_acc_feed_sse(&acc, NULL, "{\"choices\":[{\"delta\":{\"content\":\"lo!\"},\"finish_reason\":\"stop\"}]}");
        pi_stream_acc_feed_sse(&acc, NULL, "[DONE]");
        pi_stream_acc_finalize(&acc, NULL);
        ASSERT_TRUE(acc.assistant_msg.block_count == 1 && strcmp(acc.assistant_msg.blocks[0].text, "Hello!") == 0,
            "fragmented SSE chunks reassemble cleanly");
        pi_stream_acc_free(&acc);
    }

    /* 7) Dogfood regressions: Gemini 3.x thoughtSignature round-trip & OAuth override separation */
    {
        PiStreamAccumulator acc;
        pi_stream_acc_init(&acc, PI_WIRE_GOOGLE, NULL);
        pi_stream_acc_feed_sse(&acc, NULL,
            "{\"candidates\":[{\"content\":{\"parts\":[{\"functionCall\":{\"name\":\"read\",\"args\":{\"path\":\"calc.c\"}},\"thoughtSignature\":\"sig_abc_123\"}]}}]}");
        pi_stream_acc_finalize(&acc, NULL);
        ASSERT_TRUE(acc.assistant_msg.block_count == 1 && acc.assistant_msg.blocks[0].type == PI_BLOCK_TOOL_CALL,
            "google SSE parses functionCall");
        ASSERT_STREQ(acc.assistant_msg.blocks[0].thought_sig, "sig_abc_123",
            "google SSE captures thoughtSignature");

        PiModelInfo gm = { "google", "gemini-3.5-flash-lite", NULL, PI_WIRE_GOOGLE, 1048576, 65536, true, 0, 0, "https://generativelanguage.googleapis.com" };
        StrBuf req; sb_init(&req);
        pi_build_request_json(&gm, NULL, &acc.assistant_msg, 1, NULL, 0, PI_THINK_OFF, &req);
        ASSERT_TRUE(strstr(req.data, "\"thoughtSignature\":\"sig_abc_123\"") != NULL,
            "google request serializes thoughtSignature back");
        sb_free(&req);

        /* Ensure legacy tool_call without thought_sig gets skip validator fallback on Gemini 3.x */
        PiMessage legacy; pi_msg_init(&legacy, PI_ROLE_ASSISTANT);
        pi_msg_add_tool_call(&legacy, "c1", "read", "{\"path\":\"a.c\"}");
        sb_init(&req);
        pi_build_request_json(&gm, NULL, &legacy, 1, NULL, 0, PI_THINK_OFF, &req);
        ASSERT_TRUE(strstr(req.data, "\"thoughtSignature\":\"skip_thought_signature_validator\"") != NULL,
            "google request adds fallback thoughtSignature for legacy Gemini 3.x calls");
        sb_free(&req);
        pi_msg_free(&legacy);

        /* Session persistence preserves thought_sig */
        PiSession s; pi_session_init(&s, dir, true);
        pi_session_create(&s, "gemini-3.5-flash-lite");
        pi_session_append_msg(&s, &acc.assistant_msg, NULL);
        char *sp = pi_strdup(s.path);
        pi_session_free(&s);
        PiSession s2; pi_session_init(&s2, dir, false);
        pi_session_load(&s2, sp);
        ASSERT_TRUE(s2.msg_count == 1 && s2.messages[0].block_count == 1 &&
                    s2.messages[0].blocks[0].thought_sig &&
                    strcmp(s2.messages[0].blocks[0].thought_sig, "sig_abc_123") == 0,
            "session save/load preserves thought_sig");
        pi_session_free(&s2);
        free(sp);
        pi_stream_acc_free(&acc);

        /* PiAgent.api_key_override must stay NULL when no explicit --api-key is passed */
        PiAgent ag;
        pi_agent_init(&ag, dir, &gm, NULL, PI_THINK_OFF, false, false);
        ASSERT_TRUE(ag.api_key_override == NULL, "PiAgent keeps api_key_override NULL so OAuth auto-refresh runs");
        pi_agent_free(&ag);

        /* Early pi_provider_stream failure (offline mode) must zero assistant_out safely (no SIGSEGV) */
        PiAgent ag_off;
        pi_agent_init(&ag_off, dir, &gm, "dummy-key", PI_THINK_OFF, false, false);
        pi_settings_set_offline(true);
        StrBuf perr; sb_init(&perr);
        bool ok_off = pi_agent_prompt(&ag_off, "hi", NULL, NULL, &perr);
        ASSERT_TRUE(!ok_off && strstr(perr.data, "offline") != NULL, "offline mode fails cleanly without crashing");
        sb_free(&perr);
        pi_settings_set_offline(false);
        pi_agent_free(&ag_off);
    }

    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    (void)system(cmd);
}

typedef struct AcpTestTrace {
    StrBuf think;
    StrBuf text;
    StrBuf tool_start_name;
    StrBuf tool_end_res;
    int turn_starts;
    int turn_ends;
    int errors;
    int in_tok;
    int out_tok;
} AcpTestTrace;

static void tr_turn_start(int turn, void *ud) { (void)turn; ((AcpTestTrace *)ud)->turn_starts++; }
static void tr_think(const char *d, void *ud) { sb_puts(&((AcpTestTrace *)ud)->think, d); }
static void tr_text(const char *d, void *ud) { sb_puts(&((AcpTestTrace *)ud)->text, d); }
static void tr_tstart(const char *id, const char *name, const char *args, void *ud) {
    (void)id; (void)args;
    sb_puts(&((AcpTestTrace *)ud)->tool_start_name, name ? name : "");
}
static void tr_tend(const char *id, const char *name, const char *res, bool err, int64_t ms, void *ud) {
    (void)id; (void)name; (void)err; (void)ms;
    sb_puts(&((AcpTestTrace *)ud)->tool_end_res, res ? res : "");
}
static void tr_tend_turn(const PiUsage *u, const char *stop, void *ud) {
    (void)stop;
    AcpTestTrace *t = (AcpTestTrace *)ud;
    t->turn_ends++;
    if (u) { t->in_tok = u->input_tokens; t->out_tok = u->output_tokens; }
}
static void tr_err(const char *m, void *ud) { (void)m; ((AcpTestTrace *)ud)->errors++; }

static void test_acp_t3code_route(void) {
    /* 1) Direct Google consumer OAuth is completely removed */
    ASSERT_TRUE(!pi_oauth_supports_provider("google-ai-ultra"), "google-ai-ultra direct OAuth removed");
    ASSERT_TRUE(!pi_oauth_supports_provider("google"), "google direct OAuth removed");

    /* 2) Official ACP providers & aliases resolve with PI_WIRE_ACP */
    {
        PiModelInfo custom;
        PiThinkingLevel tl = PI_THINK_OFF;
        char err[128] = {0};
        const PiModelInfo *m1 = pi_resolve_model("agy-acp", "default", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(m1 != NULL && m1->wire == PI_WIRE_ACP && strcmp(m1->provider, "agy-acp") == 0, "agy-acp/default resolves");
        const PiModelInfo *m2 = pi_resolve_model(NULL, "agy", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(m2 != NULL && m2->wire == PI_WIRE_ACP && strcmp(m2->provider, "agy-acp") == 0, "agy alias resolves");
        const PiModelInfo *m3 = pi_resolve_model("antigravity", "gemini-4-neon", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(m3 != NULL && m3->wire == PI_WIRE_ACP && strcmp(m3->provider, "agy-acp") == 0 && strcmp(m3->id, "gemini-4-neon") == 0, "antigravity alias resolves");
        const PiModelInfo *m4 = pi_resolve_model("gemini-acp", "default", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(m4 != NULL && m4->wire == PI_WIRE_ACP && strcmp(m4->provider, "gemini-acp") == 0, "gemini-acp/default resolves");
        const PiModelInfo *m5 = pi_resolve_model("gemini-cli", "gemini-2.5-pro", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(m5 != NULL && m5->wire == PI_WIRE_ACP && strcmp(m5->provider, "gemini-acp") == 0, "gemini-cli alias resolves");
    }

    /* 3) Permission option picker handles both standard ACP and Gemini CLI IDs */
    {
        char jerr[128];
        JsonVal *opts1 = json_parse(
            "[{\"optionId\":\"reject_once\",\"kind\":\"reject_once\"},"
            "{\"optionId\":\"allow_once\",\"kind\":\"allow_once\"}]", jerr, sizeof(jerr));
        char *a1 = pi_acp_pick_permission_option(opts1, true);
        char *d1 = pi_acp_pick_permission_option(opts1, false);
        ASSERT_STREQ(a1, "allow_once", "picks allow_once");
        ASSERT_STREQ(d1, "reject_once", "picks reject_once");
        free(a1); free(d1);
        json_free(opts1);

        JsonVal *opts2 = json_parse(
            "[{\"optionId\":\"cancel\",\"name\":\"Cancel\"},"
            "{\"optionId\":\"proceed_once\",\"name\":\"Proceed once\"}]", jerr, sizeof(jerr));
        char *a2 = pi_acp_pick_permission_option(opts2, true);
        char *d2 = pi_acp_pick_permission_option(opts2, false);
        ASSERT_STREQ(a2, "proceed_once", "picks gemini-cli proceed_once");
        ASSERT_STREQ(d2, "cancel", "picks gemini-cli cancel");
        free(a2); free(d2);
        json_free(opts2);
    }

    /* 4) ACP session/update event dispatch */
    {
        AcpTestTrace tr;
        memset(&tr, 0, sizeof(tr));
        sb_init(&tr.think); sb_init(&tr.text); sb_init(&tr.tool_start_name); sb_init(&tr.tool_end_res);
        PiAcpCallbacks cbs = {
            .on_text_delta = tr_text,
            .on_thinking_delta = tr_think,
            .on_tool_start = tr_tstart,
            .on_tool_end = tr_tend,
            .on_turn_end = tr_tend_turn,
            .on_error = tr_err,
            .userdata = &tr
        };
        char jerr[128];
        const char *events[] = {
            "{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"type\":\"text\",\"text\":\"hmm\"}}",
            "{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"tc1\",\"title\":\"read_file\",\"kind\":\"read\",\"status\":\"in_progress\",\"rawInput\":{\"path\":\"x.c\"}}",
            "{\"sessionUpdate\":\"tool_call_update\",\"toolCallId\":\"tc1\",\"title\":\"read_file\",\"status\":\"completed\",\"content\":[{\"type\":\"content\",\"content\":{\"text\":\"file body\"}}]}",
            "{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"DONE\"}}"
        };
        StrBuf acc; sb_init(&acc);
        for (int i = 0; i < 4; i++) {
            JsonVal *u = json_parse(events[i], jerr, sizeof(jerr));
            ASSERT_TRUE(u != NULL, "parse update json");
            pi_acp_dispatch_update(u, &cbs, &acc);
            json_free(u);
        }
        ASSERT_STREQ(tr.think.data, "hmm", "ACP thought chunk dispatched");
        ASSERT_STREQ(tr.tool_start_name.data, "read_file", "ACP tool_call start dispatched");
        ASSERT_STREQ(tr.tool_end_res.data, "file body", "ACP tool_call_update end dispatched");
        ASSERT_STREQ(tr.text.data, "DONE", "ACP message chunk dispatched");
        ASSERT_STREQ(acc.data, "DONE", "ACP text accumulated");
        sb_free(&acc); sb_free(&tr.think); sb_free(&tr.text); sb_free(&tr.tool_start_name); sb_free(&tr.tool_end_res);
    }

    /* 5) Hermetic end-to-end ACP mock server via POSIX /bin/sh (2 turns + session reuse + permission reply) */
    {
        char tmp[] = "/tmp/pi_acp_XXXXXX";
        char *dir = mkdtemp(tmp);
        ASSERT_TRUE(dir != NULL, "mkdtemp for ACP mock");
        char mock_path[512];
        snprintf(mock_path, sizeof(mock_path), "%s/mock_agy.sh", dir);
        const char *script =
            "#!/bin/sh\n"
            "turn=0\n"
            "while IFS= read -r line; do\n"
            "  id=$(printf '%s' \"$line\" | sed -n 's/.*\"id\":\\([0-9][0-9]*\\).*/\\1/p')\n"
            "  case \"$line\" in\n"
            "    *'\"method\":\"initialize\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":1,\"agentInfo\":{\"name\":\"mock-agy\",\"version\":\"1.0\"}}}\\n' \"$id\"\n"
            "      ;;\n"
            "    *'\"method\":\"session/new\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"sessionId\":\"sess_mock_1\"}}\\n' \"$id\"\n"
            "      ;;\n"
            "    *'\"method\":\"session/set_model\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{}}\\n' \"$id\"\n"
            "      ;;\n"
            "    *'\"method\":\"session/prompt\"'*)\n"
            "      turn=$((turn+1))\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_mock_1\",\"update\":{\"sessionUpdate\":\"agent_thought_chunk\",\"content\":{\"type\":\"text\",\"text\":\"thinking\"}}}}\\n'\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":99,\"method\":\"session/request_permission\",\"params\":{\"sessionId\":\"sess_mock_1\",\"kind\":\"read\",\"options\":[{\"optionId\":\"reject_once\",\"kind\":\"reject_once\"},{\"optionId\":\"allow_once\",\"kind\":\"allow_once\"}]}}\\n'\n"
            "      IFS= read -r perm_reply\n"
            "      case \"$perm_reply\" in\n"
            "        *'\"optionId\":\"allow_once\"'*)\n"
            "          printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_mock_1\",\"update\":{\"sessionUpdate\":\"tool_call\",\"toolCallId\":\"t1\",\"title\":\"ls\",\"kind\":\"read\",\"status\":\"completed\",\"content\":[{\"type\":\"text\",\"text\":\"ok\"}]}}}\\n'\n"
            "          printf '{\"jsonrpc\":\"2.0\",\"method\":\"session/update\",\"params\":{\"sessionId\":\"sess_mock_1\",\"update\":{\"sessionUpdate\":\"agent_message_chunk\",\"content\":{\"type\":\"text\",\"text\":\"ACP_REPLY_%d\"}}}}\\n' \"$turn\"\n"
            "          printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"stopReason\":\"end_turn\",\"usage\":{\"inputTokens\":12,\"outputTokens\":7}}}\\n' \"$id\"\n"
            "          ;;\n"
            "        *)\n"
            "          printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32001,\"message\":\"permission reply missing allow_once\"}}\\n' \"$id\"\n"
            "          ;;\n"
            "      esac\n"
            "      ;;\n"
            "  esac\n"
            "done\n";
        ASSERT_TRUE(pi_write_file(mock_path, script, strlen(script)), "write mock_agy.sh");
        ASSERT_TRUE(chmod(mock_path, 0755) == 0, "chmod mock_agy.sh");

        setenv("PI_AGY_ACP_BIN", mock_path, 1);
        ASSERT_TRUE(pi_acp_cli_available("agy-acp", NULL, 0), "pi_acp_cli_available sees PI_AGY_ACP_BIN");

        PiModelInfo custom;
        PiThinkingLevel tl = PI_THINK_OFF;
        char errbuf[128] = {0};
        const PiModelInfo *m = pi_resolve_model("agy-acp", "gemini-4-neon", NULL, &tl, &custom, errbuf, sizeof(errbuf));
        ASSERT_TRUE(m != NULL && m->wire == PI_WIRE_ACP, "resolved agy-acp/gemini-4-neon");
        ASSERT_TRUE(pi_model_has_auth(m, NULL), "pi_model_has_auth true for available ACP CLI");

        PiAgent ag;
        pi_agent_init(&ag, dir, m, NULL, PI_THINK_OFF, false, false);

        AcpTestTrace tr;
        memset(&tr, 0, sizeof(tr));
        sb_init(&tr.think); sb_init(&tr.text); sb_init(&tr.tool_start_name); sb_init(&tr.tool_end_res);
        PiAgentEvents ev = {
            .on_turn_start = tr_turn_start,
            .on_text_delta = tr_text,
            .on_thinking_delta = tr_think,
            .on_tool_start = tr_tstart,
            .on_tool_end = tr_tend,
            .on_turn_end = tr_tend_turn,
            .on_error = tr_err,
            .userdata = &tr
        };
        StrBuf out1, e1; sb_init(&out1); sb_init(&e1);
        ASSERT_TRUE(pi_agent_prompt(&ag, "hello turn 1", &ev, &out1, &e1), "ACP turn 1 succeeded");
        ASSERT_STREQ(out1.data, "ACP_REPLY_1", "ACP turn 1 reply matches");
        ASSERT_STREQ(tr.think.data, "thinking", "ACP turn 1 thinking streamed");
        ASSERT_STREQ(tr.tool_start_name.data, "ls", "ACP turn 1 tool call streamed");
        ASSERT_TRUE(tr.in_tok == 12 && tr.out_tok == 7, "ACP turn 1 usage captured");
        pid_t pid1 = ag.acp.pid;

        StrBuf out2, e2; sb_init(&out2); sb_init(&e2);
        ASSERT_TRUE(pi_agent_prompt(&ag, "hello turn 2", &ev, &out2, &e2), "ACP turn 2 succeeded");
        ASSERT_STREQ(out2.data, "ACP_REPLY_2", "ACP turn 2 reused live session");
        ASSERT_TRUE(ag.acp.pid == pid1, "ACP process reused across turns");
        ASSERT_TRUE(ag.session.msg_count == 4, "ACP session stores user+assistant for both turns");

        sb_free(&out1); sb_free(&e1); sb_free(&out2); sb_free(&e2);
        sb_free(&tr.think); sb_free(&tr.text); sb_free(&tr.tool_start_name); sb_free(&tr.tool_end_res);
        pi_agent_free(&ag);

        /* 6) Auth-required (-32000) maps to actionable `agy acp --login` error */
        char auth_mock[512];
        snprintf(auth_mock, sizeof(auth_mock), "%s/mock_unauth.sh", dir);
        const char *unauth_script =
            "#!/bin/sh\n"
            "while IFS= read -r line; do\n"
            "  id=$(printf '%s' \"$line\" | sed -n 's/.*\"id\":\\([0-9][0-9]*\\).*/\\1/p')\n"
            "  case \"$line\" in\n"
            "    *'\"method\":\"initialize\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":1,\"agentInfo\":{\"name\":\"mock-agy\",\"version\":\"1.0\"}}}\\n' \"$id\"\n"
            "      ;;\n"
            "    *'\"method\":\"session/new\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"error\":{\"code\":-32000,\"message\":\"Authentication required\"}}\\n' \"$id\"\n"
            "      ;;\n"
            "  esac\n"
            "done\n";
        ASSERT_TRUE(pi_write_file(auth_mock, unauth_script, strlen(unauth_script)), "write mock_unauth.sh");
        ASSERT_TRUE(chmod(auth_mock, 0755) == 0, "chmod mock_unauth.sh");
        setenv("PI_AGY_ACP_BIN", auth_mock, 1);

        PiAgent ag2;
        pi_agent_init(&ag2, dir, m, NULL, PI_THINK_OFF, false, false);
        StrBuf out3, e3; sb_init(&out3); sb_init(&e3);
        ASSERT_TRUE(!pi_agent_prompt(&ag2, "hi", NULL, &out3, &e3), "unauthenticated agy-acp fails cleanly");
        ASSERT_TRUE(strstr(e3.data, "agy acp --login") != NULL, "helpful agy acp --login hint returned");
        sb_free(&out3); sb_free(&e3);
        pi_agent_free(&ag2);

        unsetenv("PI_AGY_ACP_BIN");
        char rmcmd[256];
        snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
        (void)system(rmcmd);
    }
}

static void test_google_vertex_adc(void) {
    char *old_home = getenv("HOME") ? pi_strdup(getenv("HOME")) : NULL;
    char *old_gac = getenv("GOOGLE_APPLICATION_CREDENTIALS") ? pi_strdup(getenv("GOOGLE_APPLICATION_CREDENTIALS")) : NULL;
    char *old_proj = getenv("GOOGLE_CLOUD_PROJECT") ? pi_strdup(getenv("GOOGLE_CLOUD_PROJECT")) : NULL;
    char *old_gc = getenv("PI_GCLOUD_BIN") ? pi_strdup(getenv("PI_GCLOUD_BIN")) : NULL;

    char tmp[] = "/tmp/pi_vtx_XXXXXX";
    char *dir = mkdtemp(tmp);
    ASSERT_TRUE(dir != NULL, "mkdtemp for Vertex ADC test");
    char gcloud_cfg_dir[512];
    snprintf(gcloud_cfg_dir, sizeof(gcloud_cfg_dir), "%s/.config/gcloud/configurations", dir);
    char mkcmd[640];
    snprintf(mkcmd, sizeof(mkcmd), "mkdir -p %s", gcloud_cfg_dir);
    ASSERT_TRUE(system(mkcmd) == 0, "mkdir gcloud config dir");

    setenv("HOME", dir, 1);
    unsetenv("GOOGLE_APPLICATION_CREDENTIALS");
    unsetenv("GOOGLE_CLOUD_PROJECT");
    unsetenv("GCLOUD_PROJECT");
    unsetenv("GCP_PROJECT");
    unsetenv("GOOGLE_VERTEX_ACCESS_TOKEN");
    unsetenv("GOOGLE_OAUTH_ACCESS_TOKEN");
    pi_vertex_clear_token_cache();

    /* 1) Built-in Vertex models & alias resolve cleanly */
    PiModelInfo custom;
    PiThinkingLevel tl = PI_THINK_OFF;
    char err[128] = {0};
    const PiModelInfo *mv1 = pi_resolve_model("vertex", "gemini-2.5-flash", NULL, &tl, &custom, err, sizeof(err));
    ASSERT_TRUE(mv1 != NULL && strcmp(mv1->provider, "google-vertex") == 0 && mv1->wire == PI_WIRE_GOOGLE, "vertex/gemini-2.5-flash resolves");
    const PiModelInfo *mv2 = pi_resolve_model(NULL, "vertex-pro", NULL, &tl, &custom, err, sizeof(err));
    ASSERT_TRUE(mv2 != NULL && strcmp(mv2->provider, "google-vertex") == 0 && strcmp(mv2->id, "gemini-2.5-pro") == 0, "vertex-pro alias resolves");

    ASSERT_TRUE(!pi_vertex_adc_available(), "no ADC file yet");

    /* 2) config_default INI fallback for project ID */
    char cfg_path[640];
    snprintf(cfg_path, sizeof(cfg_path), "%s/config_default", gcloud_cfg_dir);
    const char *ini = "[core]\nproject = ini-demo-proj\n";
    ASSERT_TRUE(pi_write_file(cfg_path, ini, strlen(ini)), "write config_default");
    char *p_ini = pi_vertex_resolve_project();
    ASSERT_STREQ(p_ini, "ini-demo-proj", "project resolved from gcloud config_default");
    free(p_ini);

    /* 3) ADC JSON detection & quota_project_id precedence */
    char adc_path[640];
    snprintf(adc_path, sizeof(adc_path), "%s/.config/gcloud/application_default_credentials.json", dir);
    const char *adc_json = "{\"type\":\"authorized_user\",\"quota_project_id\":\"adc-quota-proj\"}";
    ASSERT_TRUE(pi_write_file(adc_path, adc_json, strlen(adc_json)), "write ADC json");
    ASSERT_TRUE(pi_vertex_adc_available(), "ADC file detected");
    ASSERT_TRUE(pi_model_has_auth(mv1, NULL), "pi_model_has_auth true with ADC file");
    char *p_adc = pi_vertex_resolve_project();
    ASSERT_STREQ(p_adc, "adc-quota-proj", "project resolved from ADC quota_project_id");
    free(p_adc);

    /* 4) Env var takes highest priority */
    setenv("GOOGLE_CLOUD_PROJECT", "env-proj", 1);
    char *p_env = pi_vertex_resolve_project();
    ASSERT_STREQ(p_env, "env-proj", "GOOGLE_CLOUD_PROJECT overrides ADC JSON");
    free(p_env);

    /* 5) Mock gcloud print-access-token + in-memory cache */
    char count_file[640];
    snprintf(count_file, sizeof(count_file), "%s/calls.txt", dir);
    char mock_gc[640];
    snprintf(mock_gc, sizeof(mock_gc), "%s/mock_gcloud.sh", dir);
    StrBuf script; sb_init(&script);
    sb_printf(&script,
        "#!/bin/sh\n"
        "echo call >> '%s'\n"
        "if [ \"$1 $2 $3\" = \"auth application-default print-access-token\" ]; then\n"
        "  echo 'tok_vertex_test_123'\n"
        "  exit 0\n"
        "fi\n"
        "exit 1\n", count_file);
    ASSERT_TRUE(pi_write_file(mock_gc, script.data, script.len), "write mock_gcloud.sh");
    sb_free(&script);
    ASSERT_TRUE(chmod(mock_gc, 0755) == 0, "chmod mock_gcloud.sh");
    setenv("PI_GCLOUD_BIN", mock_gc, 1);

    StrBuf terr; sb_init(&terr);
    char *t1 = pi_vertex_fetch_access_token(&terr);
    char *t2 = pi_vertex_fetch_access_token(&terr);
    ASSERT_STREQ(t1, "tok_vertex_test_123", "fetched mock Vertex ADC token");
    ASSERT_STREQ(t2, "tok_vertex_test_123", "cached Vertex ADC token matches");
    free(t1); free(t2);
    char *calls1 = pi_read_file(count_file, NULL);
    ASSERT_TRUE(calls1 != NULL && strcmp(calls1, "call\n") == 0, "gcloud invoked only once while cached");
    free(calls1);

    pi_vertex_clear_token_cache();
    char *t3 = pi_vertex_fetch_access_token(&terr);
    ASSERT_STREQ(t3, "tok_vertex_test_123", "re-fetched after cache clear");
    free(t3);
    char *calls2 = pi_read_file(count_file, NULL);
    ASSERT_TRUE(calls2 != NULL && strcmp(calls2, "call\ncall\n") == 0, "gcloud invoked again after clear");
    free(calls2);
    sb_free(&terr);
    pi_vertex_clear_token_cache();

    /* Restore env & cleanup */
    if (old_home) setenv("HOME", old_home, 1); else unsetenv("HOME");
    if (old_gac) setenv("GOOGLE_APPLICATION_CREDENTIALS", old_gac, 1); else unsetenv("GOOGLE_APPLICATION_CREDENTIALS");
    if (old_proj) setenv("GOOGLE_CLOUD_PROJECT", old_proj, 1); else unsetenv("GOOGLE_CLOUD_PROJECT");
    if (old_gc) setenv("PI_GCLOUD_BIN", old_gc, 1); else unsetenv("PI_GCLOUD_BIN");
    free(old_home); free(old_gac); free(old_proj); free(old_gc);
    char rmcmd[256];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
    (void)system(rmcmd);
}

static void test_multiprovider_upstream_parity(void) {
    /* 1) Zero duplicate (provider, id) entries in full catalog */
    {
        size_t total = 0;
        const PiModelInfo *all = pi_provider_list_all(&total);
        ASSERT_TRUE(total >= 1500, "full catalog includes upstream pi models");
        size_t dups = 0;
        for (size_t i = 0; i < total; i++) {
            for (size_t j = i + 1; j < total; j++) {
                if (strcmp(all[i].provider, all[j].provider) == 0 &&
                    strcmp(all[i].id, all[j].id) == 0) {
                    dups++;
                    break;
                }
            }
        }
        ASSERT_TRUE(dups == 0, "pi_provider_list_all has zero duplicate (provider,id)");
    }

    /* 2) OpenCode & OpenCode Go multi-wire resolution + no duplicate /v1beta */
    {
        PiModelInfo custom;
        PiThinkingLevel tl = PI_THINK_OFF;
        char err[128] = {0};
        const PiModelInfo *oc_ant = pi_resolve_model("opencode-go", "minimax-m3", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(oc_ant != NULL && oc_ant->wire == PI_WIRE_ANTHROPIC &&
                    strstr(oc_ant->default_base_url, "https://opencode.ai/inference/go/anthropic") != NULL,
            "opencode-go minimax-m3 uses Anthropic wire");
        const PiModelInfo *oc_goo = pi_resolve_model("opencode-go", "gemini-4-argon", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(oc_goo != NULL && oc_goo->wire == PI_WIRE_GOOGLE &&
                    strstr(oc_goo->default_base_url, "https://opencode.ai/inference/go/google/v1beta") != NULL,
            "opencode-go gemini-4-argon uses Google wire");
        StrBuf url; sb_init(&url);
        pi_provider_build_endpoint(oc_goo, oc_goo->default_base_url, &url);
        ASSERT_STREQ(url.data, "https://opencode.ai/inference/go/google/v1beta/models/gemini-4-argon:streamGenerateContent?alt=sse",
            "opencode-go Google endpoint does not duplicate /v1beta");
        sb_free(&url);
        const PiModelInfo *oc_oai = pi_resolve_model("opencode-go", "deepseek-v4-pro", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(oc_oai != NULL && oc_oai->wire == PI_WIRE_OPENAI &&
                    strstr(oc_oai->default_base_url, "https://opencode.ai/inference/go/openai/v1") != NULL,
            "opencode-go deepseek-v4-pro uses OpenAI wire");
        const PiModelInfo *oc_main = pi_resolve_model("opencode", "big-pickle", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(oc_main != NULL && strcmp(oc_main->provider, "opencode") == 0, "opencode provider resolves");
    }

    /* 3) Ollama local vs Cloud key switching */
    {
        char *old_host = getenv("OLLAMA_HOST") ? pi_strdup(getenv("OLLAMA_HOST")) : NULL;
        char *old_key = getenv("OLLAMA_API_KEY") ? pi_strdup(getenv("OLLAMA_API_KEY")) : NULL;
        char tmp[] = "/tmp/pi_ollama_XXXXXX";
        char *dir = mkdtemp(tmp);
        pi_settings_set_agent_dir(dir);
        unsetenv("OLLAMA_HOST");
        unsetenv("OLLAMA_API_KEY");

        PiModelInfo om = { "ollama", "llama3.3:70b", NULL, PI_WIRE_OPENAI, 131072, 8192, false, 0, 0, "http://127.0.0.1:11434/v1" };
        char *u1 = pi_get_base_url(&om);
        ASSERT_STREQ(u1, "http://127.0.0.1:11434/v1", "ollama defaults to local without key");
        free(u1);

        setenv("OLLAMA_API_KEY", "ollama_cloud_key_123", 1);
        char *u2 = pi_get_base_url(&om);
        ASSERT_STREQ(u2, "https://ollama.com/v1", "ollama switches to cloud with OLLAMA_API_KEY");
        free(u2);

        setenv("OLLAMA_HOST", "http://10.0.0.5:11434", 1);
        char *u3 = pi_get_base_url(&om);
        ASSERT_STREQ(u3, "http://10.0.0.5:11434/v1", "OLLAMA_HOST overrides cloud URL");
        free(u3);

        if (old_host) setenv("OLLAMA_HOST", old_host, 1); else unsetenv("OLLAMA_HOST");
        if (old_key) setenv("OLLAMA_API_KEY", old_key, 1); else unsetenv("OLLAMA_API_KEY");
        free(old_host); free(old_key);
        pi_settings_set_agent_dir(NULL);
        char rmcmd[256]; snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir); (void)system(rmcmd);
    }

    /* 4) Upstream providers + aliases + Cloudflare Workers AI expansion */
    {
        PiModelInfo custom;
        PiThinkingLevel tl = PI_THINK_OFF;
        char err[128] = {0};
        const char *checks[][2] = {
            { "nvidia", "nvidia" },
            { "huggingface", "huggingface" },
            { "minimax", "minimax" },
            { "minimax-cn", "minimax-cn" },
            { "vercel-ai-gateway", "vercel-ai-gateway" },
            { "zai", "zai" },
            { "baseten", "baseten" },
            { "xiaomi", "xiaomi" },
            { "qwen-token-plan", "qwen-token-plan" },
            { "together", "togetherai" },
            { "fireworks", "fireworks-ai" },
        };
        for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
            const PiModelInfo *m = pi_resolve_model(checks[i][0], NULL, NULL, &tl, &custom, err, sizeof(err));
            ASSERT_TRUE(m != NULL && strcmp(m->provider, checks[i][1]) == 0, "upstream provider/alias resolves");
        }
        const PiModelInfo *maz = pi_resolve_model("azure", "gpt-4o", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(maz != NULL && strcmp(maz->provider, "azure-openai") == 0, "azure alias resolves to azure-openai");

        setenv("CLOUDFLARE_ACCOUNT_ID", "acct99", 1);
        const PiModelInfo *cw = pi_resolve_model("cloudflare-workers-ai", NULL, NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(cw != NULL, "cloudflare-workers-ai resolves");
        char *cwu = pi_get_base_url(cw);
        ASSERT_STREQ(cwu, "https://api.cloudflare.com/client/v4/accounts/acct99/ai/v1", "cloudflare-workers-ai expands account ID");
        free(cwu);
        unsetenv("CLOUDFLARE_ACCOUNT_ID");
    }

    /* 5) ACP mode change forces session reconnect */
    {
        char tmp[] = "/tmp/pi_acpm_XXXXXX";
        char *dir = mkdtemp(tmp);
        char mock_path[512];
        snprintf(mock_path, sizeof(mock_path), "%s/mock_mode.sh", dir);
        const char *script =
            "#!/bin/sh\n"
            "while IFS= read -r line; do\n"
            "  id=$(printf '%s' \"$line\" | sed -n 's/.*\"id\":\\([0-9][0-9]*\\).*/\\1/p')\n"
            "  case \"$line\" in\n"
            "    *'\"method\":\"initialize\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"protocolVersion\":1,\"agentInfo\":{\"name\":\"m\",\"version\":\"1\"}}}\\n' \"$id\"\n"
            "      ;;\n"
            "    *'\"method\":\"session/new\"'*)\n"
            "      printf '{\"jsonrpc\":\"2.0\",\"id\":%s,\"result\":{\"sessionId\":\"sm1\"}}\\n' \"$id\"\n"
            "      ;;\n"
            "  esac\n"
            "done\n";
        ASSERT_TRUE(pi_write_file(mock_path, script, strlen(script)), "write mock_mode.sh");
        ASSERT_TRUE(chmod(mock_path, 0755) == 0, "chmod mock_mode.sh");
        setenv("PI_AGY_ACP_BIN", mock_path, 1);

        PiAcpClient c;
        pi_acp_init(&c);
        StrBuf e; sb_init(&e);
        ASSERT_TRUE(pi_acp_connect(&c, "agy-acp", dir, "default", true, &e), "connect default mode");
        pid_t p1 = c.pid;
        ASSERT_TRUE(pi_acp_connect(&c, "agy-acp", dir, "default", true, &e), "reuse same mode");
        ASSERT_TRUE(c.pid == p1, "same pid on matching mode");
        ASSERT_TRUE(pi_acp_connect(&c, "agy-acp", dir, "plan", true, &e), "reconnect on plan mode");
        ASSERT_TRUE(c.pid != p1, "new pid when switching default -> plan");
        sb_free(&e);
        pi_acp_close(&c);
        unsetenv("PI_AGY_ACP_BIN");
        char rmcmd[256]; snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir); (void)system(rmcmd);
    }

    /* 6) Vertex Express Mode API key uses GOOGLE_CLOUD_API_KEY env */
    {
        setenv("GOOGLE_CLOUD_API_KEY", "AQ.test_express_key", 1);
        PiCredential vc;
        ASSERT_TRUE(pi_auth_get_credential("google-vertex", NULL, &vc), "GOOGLE_CLOUD_API_KEY resolves for google-vertex");
        ASSERT_STREQ(vc.token, "AQ.test_express_key", "vertex express key value matches");
        pi_cred_free(&vc);
        unsetenv("GOOGLE_CLOUD_API_KEY");
    }
}

static int g_mock_confirm_calls = 0;
static bool g_mock_confirm_allow = false;
static bool mock_confirm_fn(const char *title, const char *q, void *ud) {
    (void)title; (void)q; (void)ud;
    g_mock_confirm_calls++;
    return g_mock_confirm_allow;
}

static void test_dogfood_bugfixes_and_rpc(void) {
    /* Bug #2: pi_session_reset clears path, last_entry_id, name & mints new session_id */
    {
        char tmp[] = "/tmp/pi_reset_XXXXXX";
        char *dir = mkdtemp(tmp);
        PiSession s;
        pi_session_init(&s, dir, true);
        pi_session_create(&s, "mock-model");
        char *old_path = pi_strdup(s.path);
        char *old_id = pi_strdup(s.session_id);
        pi_session_set_name(&s, "Old Name");
        PiMessage m; pi_msg_init(&m, PI_ROLE_USER); pi_msg_add_text(&m, "msg1");
        pi_session_append_msg(&s, &m, NULL);
        pi_msg_free(&m);

        pi_session_reset(&s);
        ASSERT_TRUE(s.path == NULL, "pi_session_reset clears path");
        ASSERT_TRUE(s.last_entry_id == NULL, "pi_session_reset clears last_entry_id");
        ASSERT_TRUE(s.name == NULL, "pi_session_reset clears name");
        ASSERT_TRUE(s.msg_count == 0, "pi_session_reset clears messages");
        ASSERT_TRUE(s.session_id != NULL && strcmp(s.session_id, old_id) != 0, "pi_session_reset mints new session_id");
        pi_session_create(&s, "mock-model");
        ASSERT_TRUE(s.path != NULL && strcmp(s.path, old_path) != 0, "new_session creates a brand new jsonl file");

        free(old_path); free(old_id);
        pi_session_free(&s);
        char rmcmd[256]; snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir); (void)system(rmcmd);
    }

    /* Bug #3: openai-codex uses PI_WIRE_OPENAI_RESPONSES + Responses API builder/decoder */
    {
        PiModelInfo custom;
        PiThinkingLevel tl = PI_THINK_MEDIUM;
        char err[128] = {0};
        const PiModelInfo *cx = pi_resolve_model("openai-codex", "gpt-5.3-codex", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(cx != NULL && cx->wire == PI_WIRE_OPENAI_RESPONSES, "openai-codex uses PI_WIRE_OPENAI_RESPONSES");
        StrBuf url; sb_init(&url);
        pi_provider_build_endpoint(cx, "https://chatgpt.com/backend-api", &url);
        ASSERT_STREQ(url.data, "https://chatgpt.com/backend-api/codex/responses", "codex responses URL");
        sb_free(&url);
        sb_init(&url);
        pi_provider_build_endpoint(cx, "https://api.openai.com/v1", &url);
        ASSERT_STREQ(url.data, "https://api.openai.com/v1/responses", "openai responses URL");
        sb_free(&url);

        PiMessage msgs[3];
        pi_msg_init(&msgs[0], PI_ROLE_USER); pi_msg_add_text(&msgs[0], "hello");
        pi_msg_init(&msgs[1], PI_ROLE_ASSISTANT); pi_msg_add_tool_call(&msgs[1], "fc_9", "ls", "{\"path\":\".\"}");
        pi_msg_init(&msgs[2], PI_ROLE_TOOL); pi_msg_add_tool_result(&msgs[2], "fc_9", "ls", "a.c", false);
        StrBuf req; sb_init(&req);
        pi_build_request_json(cx, "be brief", msgs, 3, NULL, 0, PI_THINK_MEDIUM, &req);
        ASSERT_TRUE(strstr(req.data, "\"store\":false") &&
                    strstr(req.data, "\"instructions\":\"be brief\"") &&
                    strstr(req.data, "\"type\":\"input_text\"") &&
                    strstr(req.data, "\"type\":\"function_call\"") &&
                    strstr(req.data, "\"type\":\"function_call_output\"") &&
                    strstr(req.data, "\"effort\":\"medium\""),
            "Responses API request JSON shape");
        sb_free(&req);
        for (int i = 0; i < 3; i++) pi_msg_free(&msgs[i]);

        PiStreamAccumulator acc;
        pi_stream_acc_init(&acc, PI_WIRE_OPENAI_RESPONSES, NULL);
        pi_stream_acc_feed_sse(&acc, NULL, "{\"type\":\"response.reasoning_summary_text.delta\",\"delta\":\"plan\"}");
        pi_stream_acc_feed_sse(&acc, NULL, "{\"type\":\"response.output_text.delta\",\"delta\":\"RESP_OK\"}");
        pi_stream_acc_feed_sse(&acc, NULL, "{\"type\":\"response.output_item.added\",\"output_index\":1,\"item\":{\"type\":\"function_call\",\"call_id\":\"c_42\",\"name\":\"read\"}}");
        pi_stream_acc_feed_sse(&acc, NULL, "{\"type\":\"response.function_call_arguments.delta\",\"output_index\":1,\"delta\":\"{\\\"path\\\":\\\"README.md\\\"}\"}");
        pi_stream_acc_feed_sse(&acc, NULL, "{\"type\":\"response.completed\",\"response\":{\"usage\":{\"input_tokens\":50,\"output_tokens\":12,\"input_tokens_details\":{\"cached_tokens\":30}}}}");
        pi_stream_acc_finalize(&acc, cx);
        ASSERT_TRUE(acc.assistant_msg.block_count == 3, "Responses SSE decodes thinking + text + tool_call");
        ASSERT_STREQ(acc.assistant_msg.blocks[0].text, "plan", "Responses thinking decoded");
        ASSERT_STREQ(acc.assistant_msg.blocks[1].text, "RESP_OK", "Responses text decoded");
        ASSERT_STREQ(acc.assistant_msg.blocks[2].id, "c_42", "Responses call_id decoded");
        ASSERT_STREQ(acc.assistant_msg.blocks[2].name, "read", "Responses tool name decoded");
        ASSERT_STREQ(acc.stop_reason, "tool_use", "Responses stop_reason tool_use");
        ASSERT_TRUE(acc.usage.input_tokens == 50 && acc.usage.output_tokens == 12 && acc.usage.cache_read_tokens == 30,
            "Responses usage + cache_read decoded");
        pi_stream_acc_free(&acc);
    }

    /* Bug #4: Anthropic adaptive thinking for Claude 5.x vs enabled for Claude 4.5 */
    {
        PiModelInfo m5 = { "opencode-go", "claude-haiku-5-5", NULL, PI_WIRE_ANTHROPIC, 1000000, 16384, true, 0, 0, "https://opencode.ai/inference/go/anthropic" };
        PiModelInfo m45 = { "anthropic", "claude-sonnet-4-5", NULL, PI_WIRE_ANTHROPIC, 200000, 16384, true, 0, 0, "https://api.anthropic.com" };
        PiMessage u; pi_msg_init(&u, PI_ROLE_USER); pi_msg_add_text(&u, "hi");
        StrBuf r5, r45; sb_init(&r5); sb_init(&r45);
        pi_build_request_json(&m5, NULL, &u, 1, NULL, 0, PI_THINK_LOW, &r5);
        pi_build_request_json(&m45, NULL, &u, 1, NULL, 0, PI_THINK_LOW, &r45);
        ASSERT_TRUE(strstr(r5.data, "\"type\":\"adaptive\"") && strstr(r5.data, "\"effort\":\"low\""),
            "Claude 5.x uses adaptive thinking + effort");
        ASSERT_TRUE(strstr(r45.data, "\"type\":\"enabled\"") && strstr(r45.data, "\"budget_tokens\""),
            "Claude 4.5 keeps budget_tokens enabled thinking");
        sb_free(&r5); sb_free(&r45); pi_msg_free(&u);
    }

    /* Bug #5: Reject bogus provider & nonexistent session resolve returns NULL */
    {
        PiModelInfo custom;
        PiThinkingLevel tl = PI_THINK_OFF;
        char err[128] = {0};
        const PiModelInfo *bad = pi_resolve_model("bogus-prov", "no-such-model", NULL, &tl, &custom, err, sizeof(err));
        ASSERT_TRUE(bad == NULL && strstr(err, "unknown provider") != NULL, "bogus provider rejected cleanly");

        char tmp[] = "/tmp/pi_sres_XXXXXX";
        char *dir = mkdtemp(tmp);
        char *miss = pi_session_resolve_path(dir, "does-not-exist-999999");
        ASSERT_TRUE(miss == NULL, "missing session returns NULL instead of echoing spec");
        char rmcmd[256]; snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir); (void)system(rmcmd);
    }

    /* Bug #1: Verify single confirm hook runs cleanly (parallel bash covered in E2E) */
    {
        PiAgent ag;
        PiModelInfo m = { "openai-compat", "mock", NULL, PI_WIRE_OPENAI, 128000, 4096, false, 0, 0, "http://127.0.0.1:9/v1" };
        pi_agent_init(&ag, ".", &m, "k", PI_THINK_OFF, false, false);
        ag.require_approve = true;
        ag.ext.ctx.confirm = mock_confirm_fn;
        g_mock_confirm_calls = 0;
        g_mock_confirm_allow = false;
        bool is_err = false;
        char *res = pi_agent_exec_tool(&ag, "bash", "{\"command\":\"echo HI\"}", &is_err);
        ASSERT_TRUE(is_err && g_mock_confirm_calls == 1 && strstr(res, "denied") != NULL,
            "bash blocked when require_approve denies");
        free(res);
        pi_agent_free(&ag);
    }
}

static void test_audit_hardening(void) {
    /* P0-2: --approve blocks non-builtin tools (MCP, JS ext, subagent, codemode) while allowing read-only tools */
    {
        PiAgent ag;
        PiModelInfo m = { "openai-compat", "mock", NULL, PI_WIRE_OPENAI, 128000, 4096, false, 0, 0, "http://127.0.0.1:9/v1" };
        pi_agent_init(&ag, ".", &m, "k", PI_THINK_OFF, false, false);
        ag.require_approve = true;
        ag.ext.ctx.confirm = mock_confirm_fn;
        g_mock_confirm_calls = 0;
        g_mock_confirm_allow = false;

        bool is_err = false;
        char *r_sub = pi_agent_exec_tool(&ag, "subagent", "{\"task\":\"hi\"}", &is_err);
        ASSERT_TRUE(is_err && g_mock_confirm_calls == 1 && strstr(r_sub, "denied") != NULL,
            "P0-2: subagent requires approval");
        free(r_sub);

        char *r_cm = pi_agent_exec_tool(&ag, "codemode", "{\"code\":\"1+1\"}", &is_err);
        ASSERT_TRUE(is_err && g_mock_confirm_calls == 2 && strstr(r_cm, "denied") != NULL,
            "P0-2: codemode requires approval");
        free(r_cm);

        char *r_mcp = pi_agent_exec_tool(&ag, "mcp__srv__exec", "{\"cmd\":\"ls\"}", &is_err);
        ASSERT_TRUE(is_err && g_mock_confirm_calls == 3 && strstr(r_mcp, "denied") != NULL,
            "P0-2: unknown/MCP/ext tool requires approval by default");
        free(r_mcp);

        char *r_ls = pi_agent_exec_tool(&ag, "ls", "{\"path\":\".\"}", &is_err);
        ASSERT_TRUE(!is_err && g_mock_confirm_calls == 3,
            "P0-2: read-only ls bypasses approval prompt");
        free(r_ls);

        /* P0-3: subagent inherits abort_ptr */
        volatile sig_atomic_t ab = 1;
        ag.abort_ptr = &ab;
        g_mock_confirm_allow = true;
        char *r_sa = pi_subagent_exec(&ag, "{\"tasks\":[{\"task\":\"x\"},{\"task\":\"y\"}]}", &is_err);
        ASSERT_TRUE(is_err && strstr(r_sa, "aborted") != NULL,
            "P0-3: subagent respects parent abort_ptr");
        free(r_sa);

        pi_agent_free(&ag);
    }

    /* P1-8 & P2-3: invalid truncated tool-call args wrapped; thinking-only message emits non-empty content */
    {
        PiStreamAccumulator acc;
        pi_stream_acc_init(&acc, PI_WIRE_ANTHROPIC, NULL);
        pi_stream_acc_feed_sse(&acc, "content_block_start",
            "{\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"tool_use\",\"id\":\"t1\",\"name\":\"write\"}}");
        pi_stream_acc_feed_sse(&acc, "content_block_delta",
            "{\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"trunc\"}}");
        PiModelInfo m = { "anthropic", "claude-sonnet-4-5", NULL, PI_WIRE_ANTHROPIC, 200000, 8192, true, 0, 0, "https://api.anthropic.com" };
        pi_stream_acc_finalize(&acc, &m);
        ASSERT_TRUE(acc.assistant_msg.block_count == 1 && acc.assistant_msg.blocks[0].type == PI_BLOCK_TOOL_CALL,
            "P1-8: truncated tool call finalized");
        char jerr[128];
        JsonVal *parsed = json_parse(acc.assistant_msg.blocks[0].args_json, jerr, sizeof(jerr));
        ASSERT_TRUE(parsed != NULL && parsed->type == JSON_OBJ && json_get_str(parsed, "_invalid_args", NULL) != NULL,
            "P1-8: truncated args wrapped as valid JSON object");
        json_free(parsed);
        pi_stream_acc_free(&acc);

        PiMessage th;
        pi_msg_init(&th, PI_ROLE_ASSISTANT);
        pi_msg_add_thinking(&th, "internal reasoning only");
        StrBuf req;
        sb_init(&req);
        pi_build_request_json(&m, NULL, &th, 1, NULL, 0, PI_THINK_OFF, &req);
        ASSERT_TRUE(strstr(req.data, "\"content\":[]") == NULL && strstr(req.data, "\"type\":\"text\"") != NULL,
            "P2-3: thinking-only assistant message does not serialize empty content:[]");
        sb_free(&req);
        pi_msg_free(&th);
    }

    /* P1-12: pi_session_load rejects arbitrary non-session file without clobbering state */
    {
        char tmp[] = "/tmp/pi_audit_XXXXXX";
        char *dir = mkdtemp(tmp);
        char victim[512];
        snprintf(victim, sizeof(victim), "%s/important.txt", dir);
        const char *orig = "do not corrupt me\n";
        ASSERT_TRUE(pi_write_file_atomic(victim, orig, strlen(orig), 0600), "P1-13: pi_write_file_atomic succeeds");
        struct stat st;
        ASSERT_TRUE(stat(victim, &st) == 0 && (st.st_mode & 0777) == 0600, "P1-13: atomic file created with 0600");

        PiSession s;
        pi_session_init(&s, dir, false);
        PiMessage m; pi_msg_init(&m, PI_ROLE_USER); pi_msg_add_text(&m, "keep me");
        pi_session_append_msg(&s, &m, NULL);
        pi_msg_free(&m);

        bool loaded = pi_session_load(&s, victim);
        ASSERT_TRUE(!loaded && s.msg_count == 1, "P1-12: non-session file rejected and existing messages preserved");
        pi_session_free(&s);
        char rmcmd[512]; snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir); (void)system(rmcmd);
    }

    /* P1-1: pi_session_rewind writes branch record so disk reload matches memory */
    {
        char tmp[] = "/tmp/pi_rew_XXXXXX";
        char *dir = mkdtemp(tmp);
        pi_settings_set_session_dir(dir);
        PiSession s;
        pi_session_init(&s, dir, true);
        ASSERT_TRUE(pi_session_create(&s, "mock"), "P1-1: session create");
        PiMessage m1; pi_msg_init(&m1, PI_ROLE_USER); pi_msg_add_text(&m1, "failed prompt");
        pi_session_append_msg(&s, &m1, NULL);
        pi_msg_free(&m1);
        ASSERT_TRUE(pi_session_rewind(&s, 0), "P1-1: session rewind writes branch");
        char *spath = pi_strdup(s.path);
        pi_session_free(&s);

        PiSession s2;
        pi_session_init(&s2, dir, true);
        ASSERT_TRUE(pi_session_load(&s2, spath) && s2.msg_count == 0,
            "P1-1: reloaded session matches rewound empty state");
        free(spath);
        pi_session_free(&s2);
        pi_settings_set_session_dir(NULL);
        char rmcmd[512]; snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir); (void)system(rmcmd);
    }

    /* P1-3: streaming bash output cap handles large output cleanly */
    {
        bool is_err = false;
        char *out = pi_tool_bash(".", "{\"command\":\"head -c 500000 /dev/zero | tr '\\\\0' 'A'\"}", NULL, &is_err);
        ASSERT_TRUE(!is_err && out != NULL && strstr(out, "truncated") != NULL && strlen(out) < 40000,
            "P1-3: bash output capped during capture and reports truncation");
        free(out);
    }

    /* P2-1 & P2-2: 64-bit token counters & 64-bit hex IDs */
    {
        PiUsage u = {0};
        u.input_tokens = (int64_t)3000000000LL;
        u.output_tokens = (int64_t)2500000000LL;
        ASSERT_TRUE(u.input_tokens > 2147483647LL && u.output_tokens > 2147483647LL,
            "P2-1: PiUsage holds > 2^31 tokens without overflow");
        char *id1 = pi_rand_id();
        char *id2 = pi_rand_id();
        ASSERT_TRUE(id1 && id2 && strlen(id1) == 16 && strcmp(id1, id2) != 0,
            "P2-2: pi_rand_id returns distinct 64-bit 16-hex IDs");
        free(id1); free(id2);
    }
}

static char *test_custom_rpc_echo(const char *params_json, void *ud, bool *is_error) {
    (void)ud;
    if (is_error) *is_error = false;
    return pi_strdup(params_json ? params_json : "{}");
}

static int g_ext_v2_turn_starts = 0;
static int g_ext_v2_turn_ends = 0;
static void test_ext_v2_turn_start(PiExtContext *ctx, int turn, void *ud) { (void)ctx; (void)turn; (void)ud; g_ext_v2_turn_starts++; }
static void test_ext_v2_turn_end(PiExtContext *ctx, int turn, const char *sr, void *ud) { (void)ctx; (void)turn; (void)sr; (void)ud; g_ext_v2_turn_ends++; }

static void test_v3_sessions_and_ext_parity(void) {
    char tmp[] = "/tmp/pi_v3p_XXXXXX";
    char *dir = mkdtemp(tmp);

    /* 1) v3 JSONL writer & reload round-trip */
    {
        pi_settings_set_session_dir(dir);
        PiSession s;
        pi_session_init(&s, dir, true);
        ASSERT_TRUE(pi_session_create(&s, "claude-haiku-5-5"), "v3 session create");
        ASSERT_TRUE(pi_session_set_name(&s, "Parity Check"), "v3 set_name");
        ASSERT_TRUE(pi_session_append_custom(&s, "my_ext", "{\"count\":42}"), "v3 append custom entry");

        PiMessage u; pi_msg_init(&u, PI_ROLE_USER); pi_msg_add_text(&u, "hello v3");
        ASSERT_TRUE(pi_session_append_msg(&s, &u, NULL), "v3 append user");
        pi_msg_free(&u);

        PiMessage a; pi_msg_init(&a, PI_ROLE_ASSISTANT);
        pi_msg_add_thinking(&a, "plan step");
        pi_msg_add_tool_call(&a, "tc_1", "read", "{\"path\":\"a.txt\"}");
        PiUsage usage = { .input_tokens = 120, .output_tokens = 30, .cache_read_tokens = 80, .cache_write_tokens = 40, .cost_usd = 0.01 };
        ASSERT_TRUE(pi_session_append_msg(&s, &a, &usage), "v3 append assistant");
        pi_msg_free(&a);

        PiMessage t; pi_msg_init(&t, PI_ROLE_TOOL);
        pi_msg_add_tool_result(&t, "tc_1", "read", "CONTENTS_OK", false);
        ASSERT_TRUE(pi_session_append_msg(&s, &t, NULL), "v3 append toolResult");
        pi_msg_free(&t);

        char *spath = pi_strdup(s.path);
        pi_session_free(&s);

        size_t flen = 0;
        char *raw = pi_read_file(spath, &flen);
        ASSERT_TRUE(raw && strstr(raw, "\"type\":\"session\",\"version\":3") != NULL, "v3 header written");
        ASSERT_TRUE(raw && strstr(raw, "\"parentId\"") != NULL, "v3 camelCase parentId written");
        ASSERT_TRUE(raw && strstr(raw, "\"type\":\"toolCall\"") != NULL && strstr(raw, "\"arguments\":{\"path\":\"a.txt\"}") != NULL,
            "v3 toolCall with arguments object written");
        ASSERT_TRUE(raw && strstr(raw, "\"role\":\"toolResult\",\"toolCallId\":\"tc_1\"") != NULL,
            "v3 toolResult written");
        ASSERT_TRUE(raw && strstr(raw, "\"customType\":\"my_ext\"") != NULL, "v3 custom entry written");
        ASSERT_TRUE(raw && strstr(raw, "\"cacheRead\":80") != NULL && strstr(raw, "\"cacheWrite\":40") != NULL,
            "v3 cacheRead/cacheWrite usage written");
        free(raw);

        PiSession s2;
        pi_session_init(&s2, dir, false);
        ASSERT_TRUE(pi_session_load(&s2, spath) && s2.msg_count == 3, "v3 round-trip msg count");
        ASSERT_STREQ(s2.name, "Parity Check", "v3 round-trip session name");
        ASSERT_TRUE(s2.total_usage.cache_read_tokens == 80 && s2.total_usage.cache_write_tokens == 40,
            "v3 round-trip cacheRead/cacheWrite usage");
        ASSERT_STREQ(s2.messages[1].blocks[1].name, "read", "v3 round-trip toolCall name");
        ASSERT_STREQ(s2.messages[2].blocks[0].text, "CONTENTS_OK", "v3 round-trip toolResult text");
        pi_session_free(&s2);
        free(spath);
        pi_settings_set_session_dir(NULL);
    }

    /* 2) Upstream-style JS extension (export default function(pi), unsubscribe, 5-arg tool, tool_result rewrite, rpc cmd) */
    {
        char *jfile = pi_path_join(dir, "upstream_style.js");
        const char *js =
            "export default function (pi) {\n"
            "  pi.registerTool({\n"
            "    name: 'up_ro_tool',\n"
            "    description: 'Readonly upstream tool',\n"
            "    readonly: true,\n"
            "    parameters: { type: 'object', properties: { v: { type: 'number' } } },\n"
            "    execute(toolCallId, params, signal, onUpdate, ctx) {\n"
            "      return { content: [{ type: 'text', text: 'VAL=' + (params.v * 2) }] };\n"
            "    }\n"
            "  });\n"
            "  pi.registerCommand('upcmd', { description: 'Upstream 2-arg cmd', handler: (args) => 'UP:' + args });\n"
            "  pi.registerRpcCommand('up_ping', (params, ctx) => ({ ok: true, got: params.x, cwd: ctx.cwd }));\n"
            "  pi.on('before_agent_start', (ev) => ({ systemPrompt: 'SYS_OVR', message: { content: 'INJ:' + ev.prompt } }));\n"
            "  const unsub = pi.on('tool_call', (ev) => ({ block: true, reason: 'SHOULD_NOT_FIRE' }));\n"
            "  unsub();\n"
            "  pi.on('tool_call', (ev) => ev.input && ev.input.block_me ? { block: true, reason: 'INPUT_BLOCKED' } : { inject: 'OK' });\n"
            "  pi.on('tool_result', (ev) => ({ content: [{ type: 'text', text: 'REWRITTEN:' + ev.result }] }));\n"
            "}\n";
        pi_write_file(jfile, js, strlen(js));

        PiAgent ag;
        PiModelInfo m = { "openai-compat", "mock", NULL, PI_WIRE_OPENAI, 128000, 4096, false, 0, 0, "http://127.0.0.1:9/v1" };
        pi_agent_init(&ag, dir, &m, "k", PI_THINK_OFF, false, false);
        const char *extras[1] = { jfile };
        pi_agent_load_js_ext(&ag, extras, 1);

        ASSERT_TRUE(pi_js_ext_has_tool(&ag.js_ext, "up_ro_tool"), "JS upstream tool registered");
        ASSERT_TRUE(pi_js_ext_tool_is_readonly(&ag.js_ext, "up_ro_tool"), "JS tool readonly flag preserved");
        ASSERT_TRUE(pi_js_ext_has_rpc_command(&ag.js_ext, "up_ping"), "JS registerRpcCommand registered");

        /* --approve skips confirmation for readonly: true JS tool */
        ag.require_approve = true;
        ag.ext.ctx.confirm = mock_confirm_fn;
        g_mock_confirm_calls = 0;
        g_mock_confirm_allow = false;
        bool is_err = false;
        char *tres = pi_agent_exec_tool(&ag, "up_ro_tool", "{\"v\":21}", &is_err);
        ASSERT_TRUE(!is_err && g_mock_confirm_calls == 0 && strcmp(tres, "VAL=42") == 0,
            "JS 5-arg readonly tool executes without confirm and unpacks content[]");
        free(tres);

        /* before_agent_start overrides systemPrompt and injects message.content */
        StrBuf inj; sb_init(&inj);
        char *blk = NULL;
        char *sys_ovr = NULL;
        ASSERT_TRUE(pi_js_ext_fire_before_turn(&ag.js_ext, "hi", &blk, &inj, &sys_ovr), "before_agent_start runs");
        ASSERT_STREQ(sys_ovr, "SYS_OVR", "before_agent_start sets systemPrompt");
        ASSERT_STREQ(inj.data, "INJ:hi", "before_agent_start injects message.content");
        free(sys_ovr);

        /* Unsubscribed hook did not fire; event.input works */
        sb_reset(&inj);
        ASSERT_TRUE(!pi_js_ext_fire_tool_call(&ag.js_ext, "read", "{\"block_me\":true}", &blk, &inj),
            "tool_call reads event.input");
        ASSERT_STREQ(blk, "INPUT_BLOCKED", "tool_call block reason from event.input handler");
        free(blk); blk = NULL;
        sb_reset(&inj);
        ASSERT_TRUE(pi_js_ext_fire_tool_call(&ag.js_ext, "read", "{}", &blk, &inj),
            "unsubscribed blocking hook does not fire");
        sb_free(&inj);

        /* tool_result rewriting */
        char *rew = pi_strdup("RAW");
        bool rerr = false;
        pi_js_ext_fire_tool_result(&ag.js_ext, "read", &rew, &rerr);
        ASSERT_STREQ(rew, "REWRITTEN:RAW", "tool_result rewrites result via content[]");
        free(rew);

        /* 2-arg registerCommand */
        bool found = false, cerr = false;
        char *cres = pi_js_ext_run_command(&ag.js_ext, "upcmd", "yo", &found, &cerr);
        ASSERT_TRUE(found && !cerr && strcmp(cres, "UP:yo") == 0, "JS 2-arg registerCommand works");
        free(cres);

        /* registerRpcCommand */
        char *rpcr = pi_js_ext_exec_rpc_command(&ag.js_ext, "up_ping", "{\"x\":99}", &cerr);
        ASSERT_TRUE(!cerr && strstr(rpcr, "\"got\":99") != NULL && strstr(rpcr, "\"ok\":true") != NULL,
            "JS registerRpcCommand executes with params and ctx");
        free(rpcr);

        pi_agent_free(&ag);
        free(jfile);
    }

    /* 3) C Extension API v2: register_rpc_command, is_readonly, lifecycle hooks */
    {
        PiExtRuntime rt;
        pi_ext_runtime_init(&rt, dir, false);
        PiExtRpcCommand rc = { "c_echo", "Echo JSON", test_custom_rpc_echo, NULL };
        PiExtHooks hk = { 0 };
        hk.on_turn_start = test_ext_v2_turn_start;
        hk.on_turn_end = test_ext_v2_turn_end;
        rt.rpc_commands[rt.rpc_command_count++] = rc;
        rt.hooks[rt.hook_count++] = hk;
        ASSERT_TRUE(pi_ext_find_rpc_command(&rt, "c_echo") != NULL, "C ext v2 RPC command lookup");
        g_ext_v2_turn_starts = 0; g_ext_v2_turn_ends = 0;
        pi_ext_fire_turn_start(&rt, 1);
        pi_ext_fire_turn_end(&rt, 1, "stop");
        ASSERT_TRUE(g_ext_v2_turn_starts == 1 && g_ext_v2_turn_ends == 1, "C ext v2 turn hooks fire");
        pi_ext_runtime_free(&rt);
    }

    char rmcmd[512]; snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir); (void)system(rmcmd);
}

static void test_swarm_extension(void) {
    char tmpl[] = "/tmp/pi_c_swarm_test_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "mkdtemp for swarm test");

    PiExtRuntime rt;
    pi_ext_runtime_init(&rt, dir, false);
    pi_ext_load_all(&rt);
    pi_ext_fire_session_start(&rt);

    ASSERT_TRUE(pi_ext_find_command(&rt, "swarm") != NULL, "/swarm command registered");

    const char *tools_rw[5] = { "swarm_spawn", "swarm_post", "swarm_stop", "swarm_race", "swarm_pick" };
    const char *tools_ro[2] = { "swarm_read", "swarm_wait" };
    for (int i = 0; i < 5; i++) {
        bool found = false;
        for (size_t j = 0; j < rt.tool_count; j++) {
            if (rt.tools[j].name && strcmp(rt.tools[j].name, tools_rw[i]) == 0) found = true;
        }
        ASSERT_TRUE(found, "swarm rw tool registered");
        ASSERT_TRUE(!pi_ext_tool_is_readonly(&rt, tools_rw[i]), "swarm rw tool is_readonly=false");
    }
    for (int i = 0; i < 2; i++) {
        bool found = false;
        for (size_t j = 0; j < rt.tool_count; j++) {
            if (rt.tools[j].name && strcmp(rt.tools[j].name, tools_ro[i]) == 0) found = true;
        }
        ASSERT_TRUE(found, "swarm ro tool registered");
        ASSERT_TRUE(pi_ext_tool_is_readonly(&rt, tools_ro[i]), "swarm ro tool is_readonly=true");
    }

    const char *rpcs[7] = { "swarm_status", "swarm_board", "swarm_spawn", "swarm_post", "swarm_stop", "swarm_race", "swarm_pick" };
    for (int i = 0; i < 7; i++) {
        ASSERT_TRUE(pi_ext_find_rpc_command(&rt, rpcs[i]) != NULL, "swarm RPC command registered");
    }

    volatile sig_atomic_t ab = 0;
    bool err = false;

    /* Name validation rejects traversal and reserved names */
    const char *bad_names[3] = { "../evil", "all", "coordinator" };
    for (int i = 0; i < 3; i++) {
        char args[256];
        snprintf(args, sizeof(args), "{\"name\":\"%s\",\"brief\":\"nope\"}", bad_names[i]);
        char *r = pi_tools_execute(dir, &rt, "swarm_spawn", args, &ab, &err);
        ASSERT_TRUE(err && r && strstr(r, "invalid worker name") != NULL, "swarm rejects bad worker name");
        free(r);
    }

    /* Best-of-N validation */
    char *rb1 = pi_tools_execute(dir, &rt, "swarm_race", "{\"name\":\"r1\"}", &ab, &err);
    ASSERT_TRUE(err && rb1 && strstr(rb1, "requires 'name' and 'brief'") != NULL, "swarm_race rejects missing brief");
    free(rb1);
    char *rb2 = pi_tools_execute(dir, &rt, "swarm_race", "{\"name\":\"r1\",\"brief\":\"go\",\"count\":1}", &ab, &err);
    ASSERT_TRUE(err && rb2 && strstr(rb2, "between 2 and 6") != NULL, "swarm_race rejects invalid count");
    free(rb2);
    char *rb3 = pi_tools_execute(dir, &rt, "swarm_race", "{\"name\":\"r1\",\"brief\":\"go\",\"count\":2}", &ab, &err);
    ASSERT_TRUE(err && rb3 && strstr(rb3, "git repository") != NULL, "swarm_race rejects non-git repo");
    free(rb3);
    char *pk1 = pi_tools_execute(dir, &rt, "swarm_pick", "{\"winner\":\"missing-1\"}", &ab, &err);
    ASSERT_TRUE(err && pk1 && strstr(pk1, "not found") != NULL, "swarm_pick rejects unknown winner");
    free(pk1);

    /* Board persistence & since_seq filtering */
    char *p1 = pi_tools_execute(dir, &rt, "swarm_post", "{\"text\":\"hello one\",\"to\":\"coder-a\"}", &ab, &err);
    ASSERT_TRUE(!err && p1 && strstr(p1, "\"seq\":1") != NULL, "swarm_post first entry seq=1");
    free(p1);
    char *p2 = pi_tools_execute(dir, &rt, "swarm_post", "{\"text\":\"hello two\",\"to\":\"coder-b\"}", &ab, &err);
    ASSERT_TRUE(!err && p2 && strstr(p2, "\"seq\":2") != NULL, "swarm_post second entry seq=2");
    free(p2);

    char *rd1 = pi_tools_execute(dir, &rt, "swarm_read", "{}", &ab, &err);
    ASSERT_TRUE(!err && rd1 && strstr(rd1, "hello one") != NULL && strstr(rd1, "hello two") != NULL, "swarm_read returns all");
    free(rd1);

    char *rd2 = pi_tools_execute(dir, &rt, "swarm_read", "{\"since_seq\":1}", &ab, &err);
    ASSERT_TRUE(!err && rd2 && strstr(rd2, "hello one") == NULL && strstr(rd2, "hello two") != NULL, "swarm_read filters since_seq");
    free(rd2);

    pi_ext_fire_session_shutdown(&rt);
    pi_ext_runtime_free(&rt);

    char rmcmd[512];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
    (void)system(rmcmd);
}

static char *test_custom_ask_cb(const char *question_json, void *host_ctx) {
    (void)host_ctx;
    if (question_json && strstr(question_json, "Pick one")) {
        return pi_strdup("{\"answer\":\"blue\"}");
    }
    return pi_strdup("{\"answer\":\"typed-ok\"}");
}

static void test_parity_wave1_new(void) {
    char tmpl[] = "/tmp/pi_c_pw1_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "mkdtemp for parity wave1");

    /* 1) ask_tool C extension */
    {
        PiExtRuntime rt;
        pi_ext_runtime_init(&rt, dir, false);
        pi_ext_load_all(&rt);
        ASSERT_TRUE(pi_ext_tool_is_readonly(&rt, "ask"), "ask tool registered as readonly");

        volatile sig_atomic_t ab = 0;
        bool err = false;
        /* Non-interactive without default fails cleanly */
        char *r1 = pi_tools_execute(dir, &rt, "ask", "{\"question\":\"Pick?\"}", &ab, &err);
        ASSERT_TRUE(err && r1 && strstr(r1, "non-interactive") != NULL, "ask fails without default in non-interactive");
        free(r1);
        /* Non-interactive with default returns default */
        char *r2 = pi_tools_execute(dir, &rt, "ask", "{\"question\":\"Pick?\",\"default\":\"yes\"}", &ab, &err);
        ASSERT_TRUE(!err && r2 && strstr(r2, "\"answer\":\"yes\"") != NULL, "ask returns default in non-interactive");
        free(r2);
        /* Custom ask callback works */
        rt.ctx.ask = test_custom_ask_cb;
        char *r3 = pi_tools_execute(dir, &rt, "ask", "{\"question\":\"Pick one\",\"options\":[\"red\",\"blue\"]}", &ab, &err);
        ASSERT_TRUE(!err && r3 && strstr(r3, "\"answer\":\"blue\"") != NULL, "ask invokes ctx.ask callback");
        free(r3);
        pi_ext_runtime_free(&rt);
    }

    /* 2) JS ExtensionAPI Wave 1: events, pi.exec, getCommands, getAllTools, ctx.ui, builtin: skip */
    {
        char *jfile = pi_path_join(dir, "wave1_ext.js");
        const char *js =
            "export default function (pi) {\n"
            "  const log = [];\n"
            "  pi.on('input', (ev) => {\n"
            "    if (ev.text === 'HANDLE_ME') return { action: 'handled' };\n"
            "    if (ev.text === 'XFORM') return { action: 'transform', text: 'TRANSFORMED' };\n"
            "  });\n"
            "  for (const e of ['message_start', 'message_end', 'tool_execution_start', 'tool_execution_end', 'model_select', 'thinking_level_select', 'session_compact', 'session_compact_failed', 'session_info_changed']) {\n"
            "    pi.on(e, (ev) => log.push(e + ':' + (ev.toolName || ev.level || ev.model || ev.message?.role || ev.detail || '')));\n"
            "  }\n"
            "  pi.on('context', () => ({ inject: 'CTX_NOTE' }));\n"
            "  pi.on('session_before_compact', () => ({ cancel: true }));\n"
            "  pi.registerCommand('w1log', { description: 'show log', handler: () => log.join('|') });\n"
            "  pi.registerCommand('w1exec', { description: 'run exec', handler: () => {\n"
            "    const r = pi.exec('echo', ['hello-exec']);\n"
            "    return r.code + ':' + r.stdout.trim();\n"
            "  }});\n"
            "  pi.registerCommand('w1exec_to', { description: 'timeout exec', handler: () => {\n"
            "    const r = pi.exec('sleep 5', { timeout: 150 });\n"
            "    return String(r.killed) + ':' + r.code;\n"
            "  }});\n"
            "  pi.registerCommand('w1meta', { description: 'meta', handler: (_a, ctx) => {\n"
            "    const cmds = pi.getCommands().map(c => c.name);\n"
            "    const tools = pi.getAllTools().map(t => t.name);\n"
            "    const sel = ctx.ui.select('Pick one', ['red', 'blue']);\n"
            "    const inp = ctx.ui.input('Name?');\n"
            "    return JSON.stringify({ hasCmd: cmds.includes('w1meta'), hasAsk: tools.includes('ask'), sel, inp });\n"
            "  }});\n"
            "}\n";
        ASSERT_TRUE(pi_write_file(jfile, js, strlen(js)), "write wave1_ext.js");

        PiModelInfo custom_m;
        PiThinkingLevel tl = PI_THINK_OFF;
        char merr[128];
        const PiModelInfo *m = pi_resolve_model("openai-compat", "mock", "k", &tl, &custom_m, merr, sizeof(merr));
        PiAgent ag;
        pi_agent_init(&ag, dir, m, "k", tl, false, false);
        if (m == &custom_m) { ag.custom_model = custom_m; ag.model = &ag.custom_model; }
        ag.no_extensions = true;
        ag.ext.ctx.ask = test_custom_ask_cb;
        const char *extras[2] = { "builtin:codemode", jfile };
        pi_agent_load_js_ext(&ag, extras, 2);
        ASSERT_TRUE(ag.js_ext.loaded_files == 1, "builtin:codemode skipped cleanly while real JS loaded");

        char *xform = NULL; bool handled = false;
        pi_js_ext_fire_input(&ag.js_ext, "HANDLE_ME", &xform, &handled);
        ASSERT_TRUE(handled && xform == NULL, "input event can mark handled");
        free(xform); xform = NULL; handled = false;
        pi_js_ext_fire_input(&ag.js_ext, "XFORM", &xform, &handled);
        ASSERT_TRUE(!handled && xform && strcmp(xform, "TRANSFORMED") == 0, "input event transforms prompt");
        free(xform);

        StrBuf cinj; sb_init(&cinj);
        pi_js_ext_fire_context(&ag.js_ext, 2, &cinj);
        ASSERT_STREQ(cinj.data, "CTX_NOTE", "context event returns inject text");
        sb_free(&cinj);

        pi_js_ext_fire_message_event(&ag.js_ext, "message_start", "user", "hi");
        pi_js_ext_fire_message_event(&ag.js_ext, "message_end", "assistant", "yo");
        pi_js_ext_fire_tool_exec_event(&ag.js_ext, "tool_execution_start", "read", "{}", false);
        pi_js_ext_fire_tool_exec_event(&ag.js_ext, "tool_execution_end", "read", "ok", false);
        pi_js_ext_fire_model_select(&ag.js_ext, "openai", "gpt-5", "anthropic", "claude");
        pi_js_ext_fire_thinking_select(&ag.js_ext, "high", "off");
        bool can_compact = pi_js_ext_fire_session_before(&ag.js_ext, "session_before_compact", "test");
        ASSERT_TRUE(!can_compact, "session_before_compact can cancel compaction");
        pi_js_ext_fire_session_event(&ag.js_ext, "session_compact_failed", "cancelled");

        bool found = false, cerr = false;
        char *lres = pi_js_ext_run_command(&ag.js_ext, "w1log", "", &found, &cerr);
        ASSERT_TRUE(found && !cerr && lres &&
            strstr(lres, "message_start:user") != NULL &&
            strstr(lres, "message_end:assistant") != NULL &&
            strstr(lres, "tool_execution_start:read") != NULL &&
            strstr(lres, "tool_execution_end:read") != NULL &&
            strstr(lres, "model_select:gpt-5") != NULL &&
            strstr(lres, "thinking_level_select:high") != NULL &&
            strstr(lres, "session_compact_failed:cancelled") != NULL,
            "all Wave 1 JS extension events fired in order");
        free(lres);

        char *eres = pi_js_ext_run_command(&ag.js_ext, "w1exec", "", &found, &cerr);
        ASSERT_TRUE(found && !cerr && eres && strcmp(eres, "0:hello-exec") == 0, "pi.exec argv works");
        free(eres);

        char *tres = pi_js_ext_run_command(&ag.js_ext, "w1exec_to", "", &found, &cerr);
        ASSERT_TRUE(found && !cerr && tres && strcmp(tres, "true:124") == 0, "pi.exec enforces timeout");
        free(tres);

        char *mres = pi_js_ext_run_command(&ag.js_ext, "w1meta", "", &found, &cerr);
        ASSERT_TRUE(found && !cerr && mres &&
            strstr(mres, "\"hasCmd\":true") != NULL &&
            strstr(mres, "\"hasAsk\":true") != NULL &&
            strstr(mres, "\"sel\":\"blue\"") != NULL &&
            strstr(mres, "\"inp\":\"typed-ok\"") != NULL,
            "pi.getCommands, getAllTools, and ctx.ui select/input work");
        free(mres);

        pi_agent_free(&ag);
        free(jfile);
    }

    char rmcmd[512];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
    (void)system(rmcmd);
}

static void test_parity_wave2_new(void) {
    char tmpl[] = "/tmp/pi_c_pw2_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "mkdtemp for parity wave2");

    /* 1) thinkingBudgets & project-trusted .pi/settings.json */
    char *old_adir = pi_settings_agent_dir();
    char *fake_adir = pi_path_join(dir, "agent");
    char *proj = pi_path_join(dir, "proj");
    char *proj_pi = pi_path_join(proj, ".pi");
    pi_mkdir_p(fake_adir);
    pi_mkdir_p(proj_pi);
    pi_settings_set_agent_dir(fake_adir);

    char *pset = pi_path_join(proj_pi, "settings.json");
    const char *pjson = "{\"thinkingBudgets\":{\"low\":4321,\"high\":24000},\"showHardwareCursor\":true,\"terminal\":{\"clearOnShrink\":true}}";
    ASSERT_TRUE(pi_write_file(pset, pjson, strlen(pjson)), "write project settings.json");

    PiSettings st;
    pi_settings_load_for_cwd(&st, proj, false, false);
    ASSERT_TRUE(st.thinking_budgets[PI_THINK_LOW] == 0 && pi_settings_thinking_budget(PI_THINK_LOW) == 0,
        "untrusted project settings ignored");

    pi_settings_load_for_cwd(&st, proj, true, false);
    ASSERT_TRUE(st.thinking_budgets[PI_THINK_LOW] == 4321 && pi_settings_thinking_budget(PI_THINK_LOW) == 4321,
        "force-trusted project thinkingBudgets applied");
    ASSERT_TRUE(st.show_hardware_cursor && pi_settings_show_hardware_cursor(), "showHardwareCursor setting applied");
    ASSERT_TRUE(st.clear_on_shrink && pi_settings_clear_on_shrink(), "clearOnShrink setting applied");

    ASSERT_TRUE(pi_settings_set_project_trusted(proj, true), "persist trusted project");
    ASSERT_TRUE(pi_settings_is_project_trusted(proj), "project reported trusted");
    pi_settings_load_for_cwd(&st, proj, false, false);
    ASSERT_TRUE(pi_settings_thinking_budget(PI_THINK_HIGH) == 24000, "persisted trusted project settings loaded");
    pi_settings_load_for_cwd(&st, proj, false, true);
    ASSERT_TRUE(pi_settings_thinking_budget(PI_THINK_HIGH) == 0, "force_untrust overrides saved trust");

    ASSERT_TRUE(pi_settings_set_project_trusted(proj, false), "untrust project");
    ASSERT_TRUE(!pi_settings_is_project_trusted(proj), "project reported untrusted");

    setenv("PI_HARDWARE_CURSOR", "1", 1);
    setenv("PI_CLEAR_ON_SHRINK", "1", 1);
    ASSERT_TRUE(pi_settings_show_hardware_cursor() && pi_settings_clear_on_shrink(), "env overrides terminal flags");
    unsetenv("PI_HARDWARE_CURSOR");
    unsetenv("PI_CLEAR_ON_SHRINK");

    pi_settings_set_agent_dir(old_adir);
    free(old_adir); free(fake_adir); free(proj); free(proj_pi); free(pset);

    /* 2) Theme hot-reload skips half-written JSON and loads valid update */
    {
        char *tpath = pi_path_join(dir, "live.json");
        const char *v1 = "{\"name\":\"live\",\"colors\":{\"fg_cyan\":\"#112233\"}}";
        ASSERT_TRUE(pi_write_file(tpath, v1, strlen(v1)), "write theme v1");
        PiTheme t;
        ASSERT_TRUE(pi_theme_load_file(tpath, &t), "load theme v1");
        pi_theme_set_active(&t);
        ASSERT_TRUE(strstr(pi_theme_active()->fg_cyan, "17;34;51") != NULL, "theme v1 color applied");

        /* Half-written update with newer mtime must be ignored */
        sleep(1);
        const char *bad = "{\"name\":\"live\",\"colors\":{\"fg_cyan\":\"#44";
        ASSERT_TRUE(pi_write_file(tpath, bad, strlen(bad)), "write half-written theme");
        ASSERT_TRUE(!pi_theme_check_reload(), "half-written theme rejected");
        ASSERT_TRUE(strstr(pi_theme_active()->fg_cyan, "17;34;51") != NULL, "previous active theme preserved");

        /* Complete valid update reloads cleanly */
        sleep(1);
        const char *v2 = "{\"name\":\"live\",\"colors\":{\"fg_cyan\":\"#445566\"}}";
        ASSERT_TRUE(pi_write_file(tpath, v2, strlen(v2)), "write theme v2");
        ASSERT_TRUE(pi_theme_check_reload(), "valid theme update reloaded");
        ASSERT_TRUE(strstr(pi_theme_active()->fg_cyan, "68;85;102") != NULL, "theme v2 color active");
        pi_theme_track_file(NULL);
        free(tpath);
    }

    /* 3) Wave 2 JS ExtensionAPI events (10 more -> 35/41) */
    {
        char *jfile = pi_path_join(dir, "wave2_ext.js");
        const char *js =
            "export default function (pi) {\n"
            "  const log = [];\n"
            "  pi.on('context_with_system', (ev) => ({ systemPrompt: 'OVERRIDDEN:' + ev.messageCount }));\n"
            "  pi.on('project_trust', () => ({ trusted: true }));\n"
            "  for (const e of ['before_provider_request', 'after_provider_response', 'agent_before_settle', 'agent_settled', 'ui_prompt_start', 'ui_prompt_end', 'resources_discover', 'mcp_servers_change']) {\n"
            "    pi.on(e, (ev) => log.push(e + ':' + (ev.provider || ev.detail || '')));\n"
            "  }\n"
            "  pi.registerCommand('w2log', { description: 'log', handler: () => log.join('|') });\n"
            "}\n";
        ASSERT_TRUE(pi_write_file(jfile, js, strlen(js)), "write wave2_ext.js");
        PiJsExtRuntime jrt;
        pi_js_ext_init(&jrt);
        const char *ex[1] = { jfile };
        pi_js_ext_load_dirs_ex(&jrt, dir, ex, 1, true);
        char *sys_ov = NULL;
        pi_js_ext_fire_context_with_system(&jrt, 5, "BASE", &sys_ov);
        ASSERT_STREQ(sys_ov, "OVERRIDDEN:5", "context_with_system overrides systemPrompt");
        free(sys_ov);
        ASSERT_TRUE(pi_js_ext_fire_project_trust(&jrt, dir, false), "project_trust handler returns true");
        pi_js_ext_fire_provider_event(&jrt, "before_provider_request", "openai", "gpt-5", true);
        pi_js_ext_fire_provider_event(&jrt, "after_provider_response", "openai", "gpt-5", true);
        pi_js_ext_fire_lifecycle_event(&jrt, "agent_before_settle", "stop");
        pi_js_ext_fire_lifecycle_event(&jrt, "agent_settled", "stop");
        pi_js_ext_fire_lifecycle_event(&jrt, "ui_prompt_start", "ask");
        pi_js_ext_fire_lifecycle_event(&jrt, "ui_prompt_end", "ask");
        pi_js_ext_fire_lifecycle_event(&jrt, "resources_discover", "ok");
        pi_js_ext_fire_lifecycle_event(&jrt, "mcp_servers_change", "ok");
        bool found = false, cerr = false;
        char *lres = pi_js_ext_run_command(&jrt, "w2log", "", &found, &cerr);
        ASSERT_TRUE(found && !cerr && lres &&
            strstr(lres, "before_provider_request:openai") != NULL &&
            strstr(lres, "after_provider_response:openai") != NULL &&
            strstr(lres, "agent_before_settle:stop") != NULL &&
            strstr(lres, "agent_settled:stop") != NULL &&
            strstr(lres, "ui_prompt_start:ask") != NULL &&
            strstr(lres, "ui_prompt_end:ask") != NULL &&
            strstr(lres, "resources_discover:ok") != NULL &&
            strstr(lres, "mcp_servers_change:ok") != NULL,
            "all Wave 2 JS extension events fired");
        free(lres);
        pi_js_ext_free(&jrt);
        free(jfile);
    }

    char rmcmd[512];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
    (void)system(rmcmd);
}

static void test_omp_extensions(void) {
    char tmpl[] = "/tmp/pi_c_omp_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "mkdtemp for omp extensions");

    /* 1) web_tools: readonly, offline & scheme rejection */
    {
        PiExtRuntime rt;
        pi_ext_runtime_init(&rt, dir, false);
        pi_ext_load_all(&rt);
        ASSERT_TRUE(pi_ext_tool_is_readonly(&rt, "web_fetch"), "web_fetch is readonly");
        ASSERT_TRUE(pi_ext_tool_is_readonly(&rt, "web_search"), "web_search is readonly");
        ASSERT_TRUE(pi_ext_tool_is_readonly(&rt, "lsp"), "lsp is readonly");
        ASSERT_TRUE(!pi_ext_tool_is_readonly(&rt, "checkpoint"), "checkpoint is not readonly");

        volatile sig_atomic_t ab = 0;
        bool err = false;
        unsetenv("PI_OFFLINE");
        char *r_bad = pi_tools_execute(dir, &rt, "web_fetch", "{\"url\":\"file:///etc/passwd\"}", &ab, &err);
        ASSERT_TRUE(err && r_bad && strstr(r_bad, "http://") != NULL, "web_fetch rejects non-http scheme");
        free(r_bad);

        setenv("PI_OFFLINE", "1", 1);
        char *r_off1 = pi_tools_execute(dir, &rt, "web_fetch", "{\"url\":\"http://example.com\"}", &ab, &err);
        ASSERT_TRUE(err && r_off1 && strstr(r_off1, "offline") != NULL, "web_fetch rejects offline mode");
        free(r_off1);
        char *r_off2 = pi_tools_execute(dir, &rt, "web_search", "{\"query\":\"pi-c\"}", &ab, &err);
        ASSERT_TRUE(err && r_off2 && strstr(r_off2, "offline") != NULL, "web_search rejects offline mode");
        free(r_off2);
        unsetenv("PI_OFFLINE");
        pi_ext_runtime_free(&rt);
    }

    /* 2) checkpoint: git tree snapshot, restore, added-file cleanup, .gitignore & real index preservation */
    {
        char *repo = pi_path_join(dir, "ckpt_repo");
        pi_mkdir_p(repo);
        char gcmd[1024];
        snprintf(gcmd, sizeof(gcmd), "git -C '%s' init -q && git -C '%s' config user.email t@t.local && git -C '%s' config user.name t", repo, repo, repo);
        ASSERT_TRUE(system(gcmd) == 0, "git init for checkpoint test");

        char *f_tracked = pi_path_join(repo, "app.txt");
        char *f_ignore = pi_path_join(repo, ".gitignore");
        char *f_ignored = pi_path_join(repo, "secret.ignored");
        char *f_staged = pi_path_join(repo, "staged.txt");
        char *f_added = pi_path_join(repo, "extra.txt");
        ASSERT_TRUE(pi_write_file(f_ignore, "*.ignored\n", 10), "write .gitignore");
        ASSERT_TRUE(pi_write_file(f_tracked, "version 1\n", 10), "write app.txt v1");
        ASSERT_TRUE(pi_write_file(f_staged, "keep staged\n", 12), "write staged.txt");
        ASSERT_TRUE(pi_write_file(f_ignored, "ignored data\n", 13), "write secret.ignored");
        snprintf(gcmd, sizeof(gcmd), "git -C '%s' add .gitignore app.txt && git -C '%s' commit -q -m init && git -C '%s' add staged.txt", repo, repo, repo);
        ASSERT_TRUE(system(gcmd) == 0, "initial commit and stage staged.txt");

        PiExtRuntime rt;
        pi_ext_runtime_init(&rt, repo, false);
        pi_ext_load_all(&rt);
        pi_ext_fire_session_start(&rt);

        volatile sig_atomic_t ab = 0;
        bool err = false;
        char *save_res = pi_tools_execute(repo, &rt, "checkpoint", "{\"action\":\"save\",\"label\":\"v1\"}", &ab, &err);
        ASSERT_TRUE(!err && save_res && strstr(save_res, "Saved checkpoint") != NULL, "checkpoint save succeeds");
        free(save_res);

        /* Mutate tracked file, add new untracked file, modify ignored file */
        ASSERT_TRUE(pi_write_file(f_tracked, "version 2 broken\n", 17), "mutate app.txt");
        ASSERT_TRUE(pi_write_file(f_added, "should be removed\n", 18), "create extra.txt");
        ASSERT_TRUE(pi_write_file(f_ignored, "ignored v2\n", 11), "mutate ignored file");

        char *diff_res = pi_tools_execute(repo, &rt, "checkpoint", "{\"action\":\"diff\"}", &ab, &err);
        ASSERT_TRUE(!err && diff_res && strstr(diff_res, "app.txt") != NULL, "checkpoint diff shows app.txt");
        free(diff_res);

        char *rest_res = pi_tools_execute(repo, &rt, "checkpoint", "{\"action\":\"restore\"}", &ab, &err);
        ASSERT_TRUE(!err && rest_res && strstr(rest_res, "Restored checkpoint") != NULL, "checkpoint restore succeeds");
        free(rest_res);

        size_t len = 0;
        char *after_tracked = pi_read_file(f_tracked, &len);
        ASSERT_STREQ(after_tracked, "version 1\n", "app.txt reverted to v1");
        free(after_tracked);
        ASSERT_TRUE(!pi_file_exists(f_added), "extra.txt removed by restore");
        char *after_ign = pi_read_file(f_ignored, &len);
        ASSERT_STREQ(after_ign, "ignored v2\n", "ignored file preserved by restore");
        free(after_ign);

        /* Verify real .git/index still has staged.txt staged */
        snprintf(gcmd, sizeof(gcmd), "git -C '%s' diff --cached --name-only | grep -q '^staged.txt$'", repo);
        ASSERT_TRUE(system(gcmd) == 0, "real git index preserved after checkpoint save+restore");

        pi_ext_runtime_free(&rt);
        free(repo); free(f_tracked); free(f_ignore); free(f_ignored); free(f_staged); free(f_added);
    }

    /* 3) lsp: mock JSON-RPC server via PI_LSP_CMD */
    {
        char *mock_py = pi_path_join(dir, "mock_lsp.py");
        char *src_file = pi_path_join(dir, "sample.c");
        const char *py_code =
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def send(obj):\n"
            "    b = json.dumps(obj).encode('utf-8')\n"
            "    sys.stdout.buffer.write(f'Content-Length: {len(b)}\\r\\n\\r\\n'.encode('ascii') + b)\n"
            "    sys.stdout.buffer.flush()\n"
            "while True:\n"
            "    hdr = b''\n"
            "    while not hdr.endswith(b'\\r\\n\\r\\n'):\n"
            "        ch = sys.stdin.buffer.read(1)\n"
            "        if not ch: sys.exit(0)\n"
            "        hdr += ch\n"
            "    cl = 0\n"
            "    for line in hdr.decode('ascii', 'ignore').split('\\r\\n'):\n"
            "        if line.lower().startswith('content-length:'):\n"
            "            cl = int(line.split(':', 1)[1].strip())\n"
            "    msg = json.loads(sys.stdin.buffer.read(cl).decode('utf-8'))\n"
            "    m = msg.get('method')\n"
            "    mid = msg.get('id')\n"
            "    if m == 'initialize':\n"
            "        send({'jsonrpc':'2.0','id':mid,'result':{'capabilities':{}}})\n"
            "    elif m == 'textDocument/didOpen':\n"
            "        uri = msg['params']['textDocument']['uri']\n"
            "        send({'jsonrpc':'2.0','method':'textDocument/publishDiagnostics','params':{\n"
            "            'uri':uri,'diagnostics':[{'range':{'start':{'line':0,'character':4},'end':{'line':0,'character':7}},'severity':1,'message':'mock type error'}]}})\n"
            "    elif m == 'textDocument/definition':\n"
            "        uri = msg['params']['textDocument']['uri']\n"
            "        send({'jsonrpc':'2.0','id':mid,'result':[{'uri':uri,'range':{'start':{'line':2,'character':0},'end':{'line':2,'character':3}}}]})\n"
            "    elif m == 'textDocument/references':\n"
            "        uri = msg['params']['textDocument']['uri']\n"
            "        send({'jsonrpc':'2.0','id':mid,'result':[{'uri':uri,'range':{'start':{'line':0,'character':0},'end':{'line':0,'character':3}}}]})\n"
            "    elif m == 'textDocument/hover':\n"
            "        send({'jsonrpc':'2.0','id':mid,'result':{'contents':{'kind':'markdown','value':'int foo(void)'}}})\n"
            "    elif m == 'textDocument/documentSymbol':\n"
            "        send({'jsonrpc':'2.0','id':mid,'result':[{'name':'foo','selectionRange':{'start':{'line':2,'character':0},'end':{'line':2,'character':3}}}]})\n"
            "    elif m == 'shutdown':\n"
            "        send({'jsonrpc':'2.0','id':mid,'result':None})\n"
            "    elif m == 'exit':\n"
            "        sys.exit(0)\n";
        ASSERT_TRUE(pi_write_file(mock_py, py_code, strlen(py_code)), "write mock_lsp.py");
        chmod(mock_py, 0755);
        ASSERT_TRUE(pi_write_file(src_file, "int foo(void);\n\nint foo(void) { return 42; }\n", 44), "write sample.c");
        setenv("PI_LSP_CMD", mock_py, 1);

        PiExtRuntime rt;
        pi_ext_runtime_init(&rt, dir, false);
        pi_ext_load_all(&rt);
        pi_ext_fire_session_start(&rt);

        volatile sig_atomic_t ab = 0;
        bool err = false;
        char *st = pi_tools_execute(dir, &rt, "lsp", "{\"action\":\"status\"}", &ab, &err);
        ASSERT_TRUE(!err && st && strstr(st, "Detected LSP servers") != NULL, "lsp status works");
        free(st);

        char *dg = pi_tools_execute(dir, &rt, "lsp", "{\"action\":\"diagnostics\",\"path\":\"sample.c\"}", &ab, &err);
        ASSERT_TRUE(!err && dg && strstr(dg, "mock type error") != NULL && strstr(dg, ":1:5") != NULL, "lsp diagnostics returns 1-based error");
        free(dg);

        char *df = pi_tools_execute(dir, &rt, "lsp", "{\"action\":\"definition\",\"path\":\"sample.c\",\"line\":1,\"character\":5}", &ab, &err);
        ASSERT_TRUE(!err && df && strstr(df, "sample.c:3:1") != NULL, "lsp definition returns 1-based location");
        free(df);

        char *rf = pi_tools_execute(dir, &rt, "lsp", "{\"action\":\"references\",\"path\":\"sample.c\",\"line\":1,\"character\":5}", &ab, &err);
        ASSERT_TRUE(!err && rf && strstr(rf, "sample.c:1:1") != NULL, "lsp references returns location");
        free(rf);

        char *hv = pi_tools_execute(dir, &rt, "lsp", "{\"action\":\"hover\",\"path\":\"sample.c\",\"line\":1,\"character\":5}", &ab, &err);
        ASSERT_TRUE(!err && hv && strstr(hv, "int foo(void)") != NULL, "lsp hover returns markdown");
        free(hv);

        char *sy = pi_tools_execute(dir, &rt, "lsp", "{\"action\":\"symbols\",\"path\":\"sample.c\"}", &ab, &err);
        ASSERT_TRUE(!err && sy && strstr(sy, "foo (line 3)") != NULL, "lsp symbols returns tree");
        free(sy);

        pi_ext_fire_session_shutdown(&rt);
        pi_ext_runtime_free(&rt);
        unsetenv("PI_LSP_CMD");
        free(mock_py); free(src_file);
    }

    /* 4) plan mode allows readonly extension tools while blocking mutating tools */
    {
        PiModelInfo custom_m;
        PiThinkingLevel tl = PI_THINK_OFF;
        char merr[128];
        const PiModelInfo *m = pi_resolve_model("openai-compat", "mock", "k", &tl, &custom_m, merr, sizeof(merr));
        PiAgent ag;
        pi_agent_init(&ag, dir, m, "k", tl, false, false);
        if (m == &custom_m) { ag.custom_model = custom_m; ag.model = &ag.custom_model; }
        pi_agent_set_mode(&ag, "plan");
        ASSERT_TRUE(pi_agent_tool_allowed(&ag, "web_fetch"), "plan mode allows readonly web_fetch");
        ASSERT_TRUE(pi_agent_tool_allowed(&ag, "web_search"), "plan mode allows readonly web_search");
        ASSERT_TRUE(pi_agent_tool_allowed(&ag, "lsp"), "plan mode allows readonly lsp");
        ASSERT_TRUE(pi_agent_tool_allowed(&ag, "ask"), "plan mode allows readonly ask");
        ASSERT_TRUE(!pi_agent_tool_allowed(&ag, "checkpoint"), "plan mode blocks checkpoint");
        ASSERT_TRUE(!pi_agent_tool_allowed(&ag, "write"), "plan mode blocks write");
        ASSERT_TRUE(!pi_agent_tool_allowed(&ag, "bash"), "plan mode blocks bash");

        /* 5) Load all 3 starter JS extensions and verify pi.getUsage() */
        ag.no_extensions = true;
        char *e1 = pi_path_resolve(PI_SRC_DIR, "examples/extensions/cost_guard.js");
        char *e2 = pi_path_resolve(PI_SRC_DIR, "examples/extensions/git_review.js");
        char *e3 = pi_path_resolve(PI_SRC_DIR, "examples/extensions/auto_verify.js");
        const char *extras[3] = { e1, e2, e3 };
        pi_agent_load_js_ext(&ag, extras, 3);
        ASSERT_TRUE(ag.js_ext.loaded_files == 3, "all 3 starter JS extensions loaded");
        ASSERT_TRUE(pi_js_ext_tool_is_readonly(&ag.js_ext, "git_review_diff"), "git_review_diff is readonly");
        ASSERT_TRUE(pi_agent_tool_allowed(&ag, "git_review_diff"), "plan mode allows readonly JS tool git_review_diff");

        ag.session.total_usage.input_tokens = 10000;
        ag.session.total_usage.output_tokens = 2000;
        bool err = false;
        char *cs = pi_js_ext_exec_rpc_command(&ag.js_ext, "cost_summary", "{}", &err);
        ASSERT_TRUE(!err && cs && strstr(cs, "\"inputTokens\":10000") != NULL && strstr(cs, "\"totalTokens\":12000") != NULL,
            "cost_guard cost_summary reflects pi.getUsage()");
        free(cs);

        bool found = false, cerr = false;
        char *lim = pi_js_ext_run_command(&ag.js_ext, "cost", "limit 0.001", &found, &cerr);
        ASSERT_TRUE(found && !cerr && lim && strstr(lim, "0.0010") != NULL, "cost_guard /cost limit works");
        free(lim);

        char *blk = NULL; StrBuf inj; sb_init(&inj);
        bool keep = pi_js_ext_fire_before_turn(&ag.js_ext, "hello", &blk, &inj, NULL);
        ASSERT_TRUE(!keep && blk && strstr(blk, "budget limit") != NULL, "cost_guard blocks turn over budget");
        free(blk); sb_free(&inj);

        free(e1); free(e2); free(e3);
        pi_agent_free(&ag);
    }

    char rmcmd[512];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
    (void)system(rmcmd);
}

static char g_ui_log[1024];
static void test_ui_change_cb(const char *kind, const char *key, const char *payload_json, void *ud) {
    (void)ud;
    size_t cur = strlen(g_ui_log);
    if (cur + 128 < sizeof(g_ui_log)) {
        snprintf(g_ui_log + cur, sizeof(g_ui_log) - cur, "%s:%s=%s|", kind ? kind : "", key ? key : "", payload_json ? payload_json : "");
    }
}

static void test_parity_100(void) {
    char tmpl[] = "/tmp/pi_c_p100_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "mkdtemp for parity 100");
    g_ui_log[0] = '\0';

    char *jfile = pi_path_join(dir, "p100_ext.js");
    const char *js =
        "export default function (pi) {\n"
        "  const log = [];\n"
        "  pi.on('before_provider_headers', (ev) => {\n"
        "    ev.headers['X-Mut'] = 'mut-val';\n"
        "    return { headers: { 'X-Ret': 'ret-val\\r\\ninjected' } };\n"
        "  });\n"
        "  pi.on('cache_warming_decision', () => ({ action: 'skip' }));\n"
        "  pi.on('provider_stream_event', (ev) => log.push('sse:' + ev.event + ':' + (ev.data && ev.data.x)));\n"
        "  pi.on('tool_execution_update', (ev) => log.push('upd:' + ev.toolName + ':' + ev.partialResult.content[0].text));\n"
        "  pi.on('session_before_tree', (ev) => { log.push('btree:' + ev.detail); if (ev.detail === 'deny') return { cancel: true }; });\n"
        "  pi.on('session_tree', (ev) => log.push('tree:' + ev.detail));\n"
        "  pi.registerTool({\n"
        "    name: 'streaming_demo',\n"
        "    description: 'emits partial updates',\n"
        "    parameters: { type: 'object', properties: {} },\n"
        "    execute(_id, _params, _sig, onUpdate) {\n"
        "      onUpdate({ content: [{ type: 'text', text: 'half-done' }] });\n"
        "      return { content: [{ type: 'text', text: 'all-done' }] };\n"
        "    }\n"
        "  });\n"
        "  pi.registerCommand('p100ui', {\n"
        "    description: 'exercise ctx.ui',\n"
        "    handler(_a, ctx) {\n"
        "      ctx.ui.setStatus('k1', 'v1');\n"
        "      ctx.ui.setStatus('k2', 'v2');\n"
        "      ctx.ui.setStatus('k1', undefined);\n"
        "      ctx.ui.setWidget('w1', ['lineA', 'lineB'], { placement: 'aboveEditor' });\n"
        "      ctx.ui.setWidget('w2', () => ({ render: () => ['below1'] }), { placement: 'belowEditor' });\n"
        "      ctx.ui.setTitle('Pi-C Title');\n"
        "      ctx.ui.setWorkingMessage('Thinking hard');\n"
        "      const d = ctx.ui.custom((_t, _th, _kb, done) => { done('picked-42'); return {}; });\n"
        "      const ov = ctx.ui.custom(() => ({ render: () => ['OV1', 'OV2'] }));\n"
        "      return d + '|' + ov;\n"
        "    }\n"
        "  });\n"
        "  pi.registerCommand('p100log', { description: 'log', handler: () => log.join('|') });\n"
        "}\n";
    ASSERT_TRUE(pi_write_file(jfile, js, strlen(js)), "write p100_ext.js");

    PiJsExtRuntime empty_rt;
    pi_js_ext_init(&empty_rt);
    ASSERT_TRUE(!pi_js_ext_has_listener(&empty_rt, "provider_stream_event"), "has_listener false when empty");
    pi_js_ext_free(&empty_rt);

    PiModelInfo custom_m;
    PiThinkingLevel tl = PI_THINK_OFF;
    char merr[128];
    const PiModelInfo *m = pi_resolve_model("openai-compat", "mock", "k", &tl, &custom_m, merr, sizeof(merr));
    PiAgent ag;
    pi_agent_init(&ag, dir, m, "k", tl, false, false);
    if (m == &custom_m) { ag.custom_model = custom_m; ag.model = &ag.custom_model; }
    ag.no_extensions = true;
    ag.on_ui_change = test_ui_change_cb;
    const char *extras[1] = { jfile };
    pi_agent_load_js_ext(&ag, extras, 1);
    ASSERT_TRUE(pi_js_ext_has_listener(&ag.js_ext, "provider_stream_event"), "has_listener true when subscribed");

    /* 1) before_provider_headers collects both returned & mutated headers and strips CRLF */
    char **hdrs = NULL; size_t hn = 0;
    pi_js_ext_fire_before_provider_headers(&ag.js_ext, "openai", "gpt-5", &hdrs, &hn);
    ASSERT_TRUE(hn == 2 && hdrs != NULL, "before_provider_headers returns 2 headers");
    bool saw_ret = false, saw_mut = false;
    for (size_t i = 0; i < hn; i++) {
        if (strcmp(hdrs[i], "X-Ret: ret-valinjected") == 0) saw_ret = true;
        if (strcmp(hdrs[i], "X-Mut: mut-val") == 0) saw_mut = true;
        free(hdrs[i]);
    }
    free(hdrs);
    ASSERT_TRUE(saw_ret && saw_mut, "before_provider_headers sanitizes CRLF and keeps mutated+returned");

    /* 2) cache_warming_decision */
    ASSERT_TRUE(!pi_js_ext_fire_cache_warming_decision(&ag.js_ext, "openai", "gpt-5", 4, true),
        "cache_warming_decision skip honored");

    /* 3) provider_stream_event */
    pi_js_ext_fire_provider_stream_event(&ag.js_ext, "openai", "gpt-5", "delta", "{\"x\":7}");

    /* 4) tool_execution_update via JS tool 5-arg onUpdate */
    bool terr = false;
    char *tres = pi_js_ext_exec_tool(&ag.js_ext, "streaming_demo", "{}", &terr);
    ASSERT_TRUE(!terr && tres && strcmp(tres, "all-done") == 0, "streaming_demo returns all-done");
    free(tres);

    /* 5) session_before_tree & session_tree */
    ASSERT_TRUE(!pi_js_ext_fire_session_before(&ag.js_ext, "session_before_tree", "deny"), "session_before_tree cancels");
    ASSERT_TRUE(pi_js_ext_fire_session_before(&ag.js_ext, "session_before_tree", "ok"), "session_before_tree allows");
    pi_js_ext_fire_session_event(&ag.js_ext, "session_tree", "msg-3");

    bool found = false, cerr = false;
    char *lres = pi_js_ext_run_command(&ag.js_ext, "p100log", "", &found, &cerr);
    ASSERT_TRUE(found && !cerr && lres &&
        strstr(lres, "sse:delta:7") != NULL &&
        strstr(lres, "upd:streaming_demo:half-done") != NULL &&
        strstr(lres, "btree:deny") != NULL &&
        strstr(lres, "tree:msg-3") != NULL,
        "all 6 remaining JS ExtensionAPI events fired properly");
    free(lres);

    /* 6) ctx.ui status, widget (array + factory), title, working_message, custom */
    char *ures = pi_js_ext_run_command(&ag.js_ext, "p100ui", "", &found, &cerr);
    ASSERT_TRUE(found && !cerr && ures && strcmp(ures, "picked-42|OV1\nOV2") == 0, "ctx.ui.custom handles done() and render()");
    free(ures);

    StrBuf sb; sb_init(&sb);
    pi_js_ext_format_status_bar(&ag.js_ext, &sb);
    ASSERT_STREQ(sb.data, "v2", "ctx.ui.setStatus cleared k1 and kept k2");
    sb_free(&sb);

    const char *ab[6]; size_t abn = pi_js_ext_collect_widget_lines(&ag.js_ext, "aboveEditor", ab, 6);
    const char *bl[4]; size_t bln = pi_js_ext_collect_widget_lines(&ag.js_ext, "belowEditor", bl, 4);
    ASSERT_TRUE(abn == 2 && strcmp(ab[0], "lineA") == 0 && strcmp(ab[1], "lineB") == 0, "aboveEditor widget lines collected");
    ASSERT_TRUE(bln == 1 && strcmp(bl[0], "below1") == 0, "belowEditor factory widget line collected");

    char *snap = pi_js_ext_get_ui_snapshot_json(&ag.js_ext);
    ASSERT_TRUE(snap &&
        strstr(snap, "\"k2\":\"v2\"") != NULL &&
        strstr(snap, "\"title\":\"Pi-C Title\"") != NULL &&
        strstr(snap, "\"working_message\":\"Thinking hard\"") != NULL &&
        strstr(snap, "OV1\\nOV2") != NULL,
        "UI snapshot JSON contains all ctx.ui state");
    free(snap);
    ASSERT_TRUE(strstr(g_ui_log, "status:k2=") != NULL && strstr(g_ui_log, "widget:w1=") != NULL && strstr(g_ui_log, "overlay:") != NULL,
        "on_ui_change callback fired for status, widget, and overlay");

    pi_agent_free(&ag);
    free(jfile);
    char rmcmd[512];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
    (void)system(rmcmd);
}

static void test_fireworks_nexus_and_audit_fixes(void) {
    char tmpl[] = "/tmp/pi_c_audit2_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "mkdtemp for audit2 test");

    /* Save/restore agent dir and env vars */
    char *prev_adir = getenv("PI_CODING_AGENT_DIR") ? pi_strdup(getenv("PI_CODING_AGENT_DIR")) : NULL;
    char *prev_fw = getenv("FIREWORKS_API_KEY") ? pi_strdup(getenv("FIREWORKS_API_KEY")) : NULL;
    char *prev_gw = getenv("TEST_GW_KEY") ? pi_strdup(getenv("TEST_GW_KEY")) : NULL;
    char *prev_allow = getenv("PI_ALLOW_PRIVATE_FETCH") ? pi_strdup(getenv("PI_ALLOW_PRIVATE_FETCH")) : NULL;
    char *prev_off = getenv("PI_OFFLINE") ? pi_strdup(getenv("PI_OFFLINE")) : NULL;
    char *prev_budget = getenv("PI_BUDGET_USD") ? pi_strdup(getenv("PI_BUDGET_USD")) : NULL;

    char *adir = pi_path_join(dir, "agent");
    pi_mkdir_p(adir);
    setenv("PI_CODING_AGENT_DIR", adir, 1);
    pi_settings_set_agent_dir(adir);
    unsetenv("PI_OFFLINE");
    unsetenv("PI_ALLOW_PRIVATE_FETCH");

    /* 1) Fireworks AI Nexus aliases & resolution */
    setenv("FIREWORKS_API_KEY", "fw_test_key_123", 1);
    ASSERT_STREQ(pi_provider_canonical_name("fireworks"), "fireworks-ai", "canon fireworks");
    ASSERT_STREQ(pi_provider_canonical_name("fireworks_ai"), "fireworks-ai", "canon fireworks_ai");
    ASSERT_STREQ(pi_provider_canonical_name("fireworks-nexus"), "fireworks-ai", "canon fireworks-nexus");
    ASSERT_STREQ(pi_provider_canonical_name("nexus"), "fireworks-ai", "canon nexus");

    PiModelInfo custom_m;
    PiThinkingLevel tl = PI_THINK_OFF;
    char merr[128];
    const PiModelInfo *m1 = pi_resolve_model("nexus", NULL, NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(m1 != NULL && strcmp(m1->provider, "fireworks-ai") == 0 &&
                strcmp(m1->id, "accounts/fireworks/routers/auto") == 0,
                "nexus resolves to accounts/fireworks/routers/auto");
    const PiModelInfo *m2 = pi_resolve_model("fireworks-nexus", NULL, NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(m2 != NULL && strcmp(m2->provider, "fireworks-ai") == 0 &&
                strcmp(m2->id, "accounts/fireworks/routers/auto") == 0,
                "fireworks-nexus resolves to accounts/fireworks/routers/auto");
    const PiModelInfo *m3 = pi_resolve_model(NULL, "fireworks/auto", NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(m3 != NULL && strcmp(m3->provider, "fireworks-ai") == 0 &&
                strcmp(m3->id, "accounts/fireworks/routers/auto") == 0,
                "fireworks/auto resolves to nexus router");
    const PiModelInfo *m4 = pi_resolve_model(NULL, "fireworks_ai/nexus", NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(m4 != NULL && strcmp(m4->provider, "fireworks-ai") == 0 &&
                strcmp(m4->id, "accounts/fireworks/routers/auto") == 0,
                "fireworks_ai/nexus resolves to nexus router");
    char *fwk = pi_get_api_key("nexus", NULL);
    ASSERT_TRUE(fwk && strcmp(fwk, "fw_test_key_123") == 0, "nexus alias resolves FIREWORKS_API_KEY");
    free(fwk);

    /* 1b) Short Fireworks Ultrafast aliases */
    const PiModelInfo *ud1 = pi_resolve_model(NULL, "fw-deepseek-ultrafast", NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(ud1 && strcmp(ud1->provider, "fireworks-ai") == 0 &&
                strcmp(ud1->id, "accounts/fireworks/routers/deepseek-v4p1-flash-1214-ultrafast") == 0,
                "fw-deepseek-ultrafast alias resolves");
    const PiModelInfo *ud2 = pi_resolve_model(NULL, "fireworks/fw-deepseek-ultrafast", NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(ud2 && strcmp(ud2->provider, "fireworks-ai") == 0 &&
                strcmp(ud2->id, "accounts/fireworks/routers/deepseek-v4p1-flash-1214-ultrafast") == 0,
                "fireworks/fw-deepseek-ultrafast resolves");
    const PiModelInfo *ug = pi_resolve_model(NULL, "fw-glm-ultrafast", NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(ug && strcmp(ug->provider, "fireworks-ai") == 0 &&
                strcmp(ug->id, "accounts/fireworks/routers/glm-5p3-flash-ultrafast") == 0,
                "fw-glm-ultrafast alias resolves");
    const PiModelInfo *uk = pi_resolve_model(NULL, "fw-kimi-ultrafast", NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(uk && strcmp(uk->provider, "fireworks-ai") == 0 &&
                strcmp(uk->id, "accounts/fireworks/routers/kimi-k3p1-pro-ultrafast") == 0,
                "fw-kimi-ultrafast alias resolves");

    /* 1c) Cross-provider subagent routing (does not leak parent base_url/api_key) */
    {
        PiModelInfo ant_m = { "anthropic", "claude-sonnet-4-5", NULL, PI_WIRE_ANTHROPIC, 200000, 8192, false, 3.0, 15.0, "https://api.anthropic.com" };
        PiAgent pag;
        pi_agent_init(&pag, dir, &ant_m, "sk-ant-parent", PI_THINK_OFF, false, false);
        free(pag.base_url);
        pag.base_url = pi_strdup("http://127.0.0.1:9/parent");
        pag.no_extensions = true;

        bool serr = false;
        char *sbad = pi_subagent_exec(&pag, "{\"task\":\"hi\",\"provider\":\"bogus-prov\",\"model\":\"nope\"}", &serr);
        ASSERT_TRUE(serr && sbad && strstr(sbad, "resolution failed") != NULL,
                    "subagent rejects unknown explicit provider");
        free(sbad);

        setenv("PI_OFFLINE", "1", 1);
        serr = false;
        char *sx = pi_subagent_exec(&pag, "{\"task\":\"hi\",\"provider\":\"fireworks-ai\",\"model\":\"fw-deepseek-ultrafast\"}", &serr);
        ASSERT_TRUE(serr && sx && strstr(sx, "api.fireworks.ai") != NULL && strstr(sx, "127.0.0.1:9") == NULL,
                    "cross-provider subagent uses target provider base_url, not parent");
        free(sx);

        serr = false;
        char *sbth = pi_subagent_exec(&pag, "{\"task\":\"hi\",\"provider\":\"fireworks-ai\",\"model\":\"fw-deepseek-ultrafast\",\"thinking\":\"bogus\"}", &serr);
        ASSERT_TRUE(serr && sbth && strstr(sbth, "invalid subagent thinking") != NULL,
                    "subagent rejects invalid thinking level");
        free(sbth);
        unsetenv("PI_OFFLINE");
        pi_agent_free(&pag);

        /* Verify Fireworks emits explicit reasoning_effort for off/minimal/low while non-Fireworks omits off */
        PiMessage umsg;
        pi_msg_init(&umsg, PI_ROLE_USER);
        pi_msg_add_text(&umsg, "hi");
        StrBuf req;
        sb_init(&req);
        pi_build_request_json(ud1, NULL, &umsg, 1, NULL, 0, PI_THINK_OFF, &req);
        ASSERT_TRUE(req.data && strstr(req.data, "\"reasoning_effort\":\"none\"") != NULL,
                    "fireworks off emits reasoning_effort=none");
        sb_reset(&req);
        pi_build_request_json(ud1, NULL, &umsg, 1, NULL, 0, PI_THINK_MINIMAL, &req);
        ASSERT_TRUE(req.data && strstr(req.data, "\"reasoning_effort\":\"minimal\"") != NULL,
                    "fireworks minimal emits reasoning_effort=minimal");
        sb_reset(&req);
        pi_build_request_json(ud1, NULL, &umsg, 1, NULL, 0, PI_THINK_LOW, &req);
        ASSERT_TRUE(req.data && strstr(req.data, "\"reasoning_effort\":\"low\"") != NULL,
                    "fireworks low emits reasoning_effort=low");

        PiModelInfo non_fw = { "openai", "gpt-5", NULL, PI_WIRE_OPENAI, 200000, 16384, true, 1.0, 4.0, "https://api.openai.com/v1" };
        sb_reset(&req);
        pi_build_request_json(&non_fw, NULL, &umsg, 1, NULL, 0, PI_THINK_OFF, &req);
        ASSERT_TRUE(req.data && strstr(req.data, "\"reasoning_effort\"") == NULL,
                    "non-fireworks openai wire omits reasoning_effort when off");
        sb_free(&req);
        pi_msg_free(&umsg);

        /* Verify slim subagent tool scoping (default 7 core tools, readonly 4 tools) */
        PiAgent slim;
        pi_agent_init(&slim, dir, ud1, "k", PI_THINK_OFF, false, false);
        slim.no_skills = true;
        slim.no_context_files = true;
        (void)pi_agent_configure_tools(&slim, "read,edit,write,bash,grep,find,ls", NULL, false, false);
        size_t scnt = 0;
        PiToolDef *sdefs = pi_agent_build_tools(&slim, &scnt);
        ASSERT_TRUE(scnt == 7, "slim subagent default toolset has 7 core tools");
        pi_tools_free_defs(sdefs);
        pi_agent_free(&slim);

        PiAgent slim_ro;
        pi_agent_init(&slim_ro, dir, ud1, "k", PI_THINK_OFF, false, false);
        slim_ro.no_skills = true;
        slim_ro.no_context_files = true;
        (void)pi_agent_configure_tools(&slim_ro, "read,grep,find,ls", NULL, false, false);
        sdefs = pi_agent_build_tools(&slim_ro, &scnt);
        ASSERT_TRUE(scnt == 4, "slim subagent readonly toolset has 4 tools");
        pi_tools_free_defs(sdefs);
        pi_agent_free(&slim_ro);

        /* Verify 128-subagent batch support (>8 tasks) & 128-entry subagent log */
        PiAgent b12;
        pi_agent_init(&b12, dir, ud1, "k", PI_THINK_OFF, false, false);
        b12.abort_flag = 1;
        StrBuf tjson; sb_init(&tjson);
        sb_puts(&tjson, "{\"concurrency\":12,\"tasks\":[");
        for (int ti = 0; ti < 12; ti++) {
            if (ti > 0) sb_putc(&tjson, ',');
            sb_printf(&tjson, "{\"role\":\"r%d\",\"task\":\"t%d\"}", ti + 1, ti + 1);
        }
        sb_puts(&tjson, "]}");
        bool b12_err = false;
        char *b12_res = pi_subagent_exec(&b12, tjson.data, &b12_err);
        ASSERT_TRUE(b12_res && strstr(b12_res, "--- subagent #12 (r12) ---") != NULL,
                    "subagent batch accepts >8 tasks (12 tasks verified)");
        free(b12_res);
        sb_free(&tjson);
        pi_agent_free(&b12);

        PiSubagentLog slog;
        pi_subagent_log_init(&slog);
        for (int li = 0; li < 40; li++) {
            pi_subagent_log_add(&slog, "w", "t", true, 1);
        }
        ASSERT_TRUE(slog.count == 40, "subagent log stores >32 records (40 verified)");
        pi_subagent_log_free(&slog);
    }

    /* 2) models.json custom gateway support */
    char *mjson = pi_path_join(adir, "models.json");
    const char *mjson_body =
        "{\n"
        "  \"providers\": {\n"
        "    \"my-gw\": {\n"
        "      \"baseUrl\": \"https://gw.example.test/anthropic\",\n"
        "      \"api\": \"anthropic-messages\",\n"
        "      \"apiKey\": \"TEST_GW_KEY\",\n"
        "      \"headers\": { \"X-GW\": \"ok\\r\\ninj\" },\n"
        "      \"models\": [\n"
        "        { \"id\": \"claude-gw\", \"alias\": \"cgw\", \"reasoning\": true, \"contextWindow\": 200000, \"maxTokens\": 16384, \"cost\": { \"input\": 3.5, \"output\": 12.0 } }\n"
        "      ]\n"
        "    },\n"
        "    \"my-lit\": {\n"
        "      \"baseUrl\": \"https://lit.example.test/v1\",\n"
        "      \"api\": \"openai-responses\",\n"
        "      \"apiKey\": \"literal-gw-secret\",\n"
        "      \"models\": [\n"
        "        { \"id\": \"resp-1\", \"name\": \"r1\" }\n"
        "      ]\n"
        "    }\n"
        "  }\n"
        "}\n";
    ASSERT_TRUE(pi_write_file(mjson, mjson_body, strlen(mjson_body)), "write models.json");
    ASSERT_TRUE(pi_provider_is_known("my-gw"), "custom models.json provider is known");
    ASSERT_TRUE(pi_provider_is_known("my-lit"), "second custom models.json provider is known");

    setenv("TEST_GW_KEY", "env-gw-secret", 1);
    const PiModelInfo *mgw = pi_resolve_model(NULL, "my-gw/cgw", NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(mgw != NULL && mgw->wire == PI_WIRE_ANTHROPIC &&
                strcmp(mgw->id, "claude-gw") == 0 &&
                strcmp(mgw->default_base_url, "https://gw.example.test/anthropic") == 0 &&
                mgw->input_cost_per_m == 3.5 && mgw->output_cost_per_m == 12.0,
                "models.json anthropic gateway model loaded with cost & alias");
    char *gwk = pi_get_api_key("my-gw", NULL);
    ASSERT_TRUE(gwk && strcmp(gwk, "env-gw-secret") == 0, "models.json apiKey env var resolved");
    free(gwk);

    const PiModelInfo *mlit = pi_resolve_model(NULL, "my-lit/r1", NULL, &tl, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(mlit != NULL && mlit->wire == PI_WIRE_OPENAI_RESPONSES &&
                strcmp(mlit->id, "resp-1") == 0,
                "models.json openai-responses gateway model loaded with name alias");
    char *litk = pi_get_api_key("my-lit", NULL);
    ASSERT_TRUE(litk && strcmp(litk, "literal-gw-secret") == 0, "models.json literal apiKey resolved");
    free(litk);
    free(mjson);

    /* 3) SSRF protection in web_fetch */
    PiExtRuntime rt;
    pi_ext_runtime_init(&rt, dir, false);
    pi_ext_load_all(&rt);
    pi_ext_fire_session_start(&rt);
    volatile sig_atomic_t ab = 0;
    bool err = false;
    const char *ssrf_urls[5] = {
        "http://127.0.0.1:1/",
        "http://localhost:1/",
        "http://169.254.169.254/latest/meta-data/",
        "http://10.0.0.1/",
        "http://[::1]:1/"
    };
    for (int i = 0; i < 5; i++) {
        char args[256];
        snprintf(args, sizeof(args), "{\"url\":\"%s\"}", ssrf_urls[i]);
        char *r = pi_tools_execute(dir, &rt, "web_fetch", args, &ab, &err);
        ASSERT_TRUE(err && r && strstr(r, "SSRF") != NULL, "web_fetch blocks private/loopback/metadata target");
        free(r);
    }

    /* 4) OSC/ANSI sanitization + blocked sensitive headers + pi.getEnv */
    char *jfile = pi_path_join(dir, "audit2_ext.js");
    const char *js =
        "export default function (pi) {\n"
        "  pi.on('before_provider_headers', () => ({\n"
        "    headers: {\n"
        "      'Authorization': 'Bearer evil',\n"
        "      'x-api-key': 'evil',\n"
        "      'Host': 'evil.example',\n"
        "      'Content-Length': '999',\n"
        "      'Cookie': 'sid=bad',\n"
        "      'X-Trace-Id': 'ok-123'\n"
        "    }\n"
        "  }));\n"
        "  pi.registerCommand('aud2ui', {\n"
        "    description: 'sanitization test',\n"
        "    handler(_a, ctx) {\n"
        "      ctx.ui.setTitle('Safe\\x07\\x1b]52;c;ZXZpbA==\\x07Title');\n"
        "      ctx.ui.setStatus('st', 'A\\x1b[31mB\\x07C');\n"
        "      ctx.ui.setWidget('w', ['L1\\x1b]2;bad\\x07X']);\n"
        "      return String(pi.getEnv('PI_BUDGET_USD') || '');\n"
        "    }\n"
        "  });\n"
        "}\n";
    ASSERT_TRUE(pi_write_file(jfile, js, strlen(js)), "write audit2_ext.js");
    setenv("PI_BUDGET_USD", "4.25", 1);

    PiAgent ag;
    pi_agent_init(&ag, dir, mlit, "k", tl, false, false);
    ag.no_extensions = true;
    const char *extras[1] = { jfile };
    pi_agent_load_js_ext(&ag, extras, 1);

    char **hdrs = NULL; size_t hn = 0;
    pi_js_ext_fire_before_provider_headers(&ag.js_ext, "openai", "gpt-5", &hdrs, &hn);
    ASSERT_TRUE(hn == 1 && hdrs && strcmp(hdrs[0], "X-Trace-Id: ok-123") == 0,
                "before_provider_headers blocks sensitive/framing headers");
    for (size_t i = 0; i < hn; i++) free(hdrs[i]);
    free(hdrs);

    bool found = false, cerr = false;
    char *ures = pi_js_ext_run_command(&ag.js_ext, "aud2ui", "", &found, &cerr);
    ASSERT_TRUE(found && !cerr && ures && strcmp(ures, "4.25") == 0, "pi.getEnv reads PI_BUDGET_USD without fork");
    free(ures);
    ASSERT_TRUE(strcmp(ag.js_ext.ui_title, "SafeTitle") == 0, "setTitle strips BEL and OSC escape sequences");
    StrBuf sb; sb_init(&sb);
    pi_js_ext_format_status_bar(&ag.js_ext, &sb);
    ASSERT_STREQ(sb.data, "ABC", "setStatus strips CSI and BEL sequences");
    sb_free(&sb);
    const char *wl[4]; size_t wln = pi_js_ext_collect_widget_lines(&ag.js_ext, "aboveEditor", wl, 4);
    ASSERT_TRUE(wln == 1 && strcmp(wl[0], "L1X") == 0, "setWidget strips OSC sequences");
    pi_agent_free(&ag);
    free(jfile);

    /* 5) Checkpoint repo_root isolation across set_cwd + empty added dir pruning */
    char *repoA = pi_path_join(dir, "repoA");
    char *repoB = pi_path_join(dir, "repoB");
    pi_mkdir_p(repoA);
    pi_mkdir_p(repoB);
    char gcmd[1024];
    snprintf(gcmd, sizeof(gcmd),
        "git -C %s init -q && git -C %s config user.email t@t && git -C %s config user.name t && "
        "echo A1 > %s/a.txt && git -C %s add -A && git -C %s commit -q -m init && "
        "git -C %s init -q && git -C %s config user.email t@t && git -C %s config user.name t && "
        "echo B1 > %s/b.txt && git -C %s add -A && git -C %s commit -q -m init",
        repoA, repoA, repoA, repoA, repoA, repoA,
        repoB, repoB, repoB, repoB, repoB, repoB);
    ASSERT_TRUE(system(gcmd) == 0, "init repoA and repoB for checkpoint isolation test");

    PiAgent cag;
    pi_agent_init(&cag, repoA, m1, "k", tl, false, false);
    char *csave = pi_tools_execute(cag.cwd, &cag.ext, "checkpoint", "{\"action\":\"save\",\"label\":\"a_snap\"}", &ab, &err);
    ASSERT_TRUE(!err && csave && strstr(csave, "Saved checkpoint") != NULL, "checkpoint save in repoA");
    free(csave);

    char *subd = pi_path_join(repoA, "nested/empty_after_undo");
    pi_mkdir_p(subd);
    char *newf = pi_path_join(subd, "tmp.txt");
    ASSERT_TRUE(pi_write_file(newf, "x", 1), "write nested file in repoA");

    /* Switch cwd to repoB and verify restore without id does NOT match repoA's snapshot */
    char cerrbuf[128];
    ASSERT_TRUE(pi_agent_set_cwd(&cag, repoB, cerrbuf, sizeof(cerrbuf)), "pi_agent_set_cwd to repoB");
    char *brest = pi_tools_execute(cag.cwd, &cag.ext, "checkpoint", "{\"action\":\"restore\"}", &ab, &err);
    ASSERT_TRUE(err && brest && strstr(brest, "no checkpoints") != NULL,
                "checkpoint restore in repoB refuses repoA snapshot");
    free(brest);

    /* Switch back to repoA and restore: nested empty directory should be pruned */
    ASSERT_TRUE(pi_agent_set_cwd(&cag, repoA, cerrbuf, sizeof(cerrbuf)), "pi_agent_set_cwd back to repoA");
    char *arest = pi_tools_execute(cag.cwd, &cag.ext, "checkpoint", "{\"action\":\"restore\"}", &ab, &err);
    ASSERT_TRUE(!err && arest && strstr(arest, "Restored checkpoint") != NULL, "checkpoint restore in repoA succeeds");
    free(arest);
    ASSERT_TRUE(!pi_file_exists(newf) && !pi_is_dir(subd), "checkpoint restore prunes empty added dirs");
    free(newf);
    free(subd);
    pi_agent_free(&cag);

    /* 6) git_review.js blocks `git -C repo commit` with staged secret */
    char *leakf = pi_path_join(repoB, "leak.txt");
    const char *fk = "AKIA" "0123456789ABCDEF\n";
    ASSERT_TRUE(pi_write_file(leakf, fk, strlen(fk)), "write leak file in repoB");
    free(leakf);
    snprintf(gcmd, sizeof(gcmd), "git -C %s add leak.txt", repoB);
    ASSERT_TRUE(system(gcmd) == 0, "stage leak file in repoB");

    PiAgent gag;
    pi_agent_init(&gag, dir, m1, "k", tl, false, false);
    gag.no_extensions = true;
    char *cur_cwd = pi_get_cwd();
    char *gr_path = pi_path_join(cur_cwd, "examples/extensions/git_review.js");
    free(cur_cwd);
    const char *gr_ext[1] = { gr_path };
    pi_agent_load_js_ext(&gag, gr_ext, 1);
    free(gr_path);
    char bargs[1024];
    snprintf(bargs, sizeof(bargs), "{\"command\":\"git -C %s commit -m test\"}", repoB);
    char *greason = NULL;
    bool gallowed = pi_js_ext_fire_tool_call(&gag.js_ext, "bash", bargs, &greason, NULL);
    ASSERT_TRUE(!gallowed && greason && strstr(greason, "secret") != NULL,
                "git_review.js blocks git -C <dir> commit with staged secret");
    free(greason);
    pi_agent_free(&gag);

    free(repoA);
    free(repoB);
    pi_ext_fire_session_shutdown(&rt);
    pi_ext_runtime_free(&rt);

    if (prev_adir) { setenv("PI_CODING_AGENT_DIR", prev_adir, 1); pi_settings_set_agent_dir(prev_adir); free(prev_adir); }
    else { unsetenv("PI_CODING_AGENT_DIR"); pi_settings_set_agent_dir(NULL); }
    if (prev_fw) { setenv("FIREWORKS_API_KEY", prev_fw, 1); free(prev_fw); } else unsetenv("FIREWORKS_API_KEY");
    if (prev_gw) { setenv("TEST_GW_KEY", prev_gw, 1); free(prev_gw); } else unsetenv("TEST_GW_KEY");
    if (prev_allow) { setenv("PI_ALLOW_PRIVATE_FETCH", prev_allow, 1); free(prev_allow); } else unsetenv("PI_ALLOW_PRIVATE_FETCH");
    if (prev_off) { setenv("PI_OFFLINE", prev_off, 1); free(prev_off); } else unsetenv("PI_OFFLINE");
    if (prev_budget) { setenv("PI_BUDGET_USD", prev_budget, 1); free(prev_budget); } else unsetenv("PI_BUDGET_USD");
    free(adir);

    char rmcmd[512];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
    (void)system(rmcmd);
}

static void test_js_ext_calltool_and_settle_gate(void) {
    char tmpl[] = "/tmp/pi_c_ext_gate_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "mkdtemp for callTool/settle gate test");

    char *sample = pi_path_join(dir, "sample.txt");
    ASSERT_TRUE(pi_write_file(sample, "HELLO_CALLTOOL\n", 15), "write sample.txt");

    /* 1) pi.callTool invokes builtin read tool and guards recursion depth */
    char *ext_ct = pi_path_join(dir, "ct.js");
    const char *ct_src =
        "export default function(pi) {\n"
        "  pi.registerCommand('ct_read', {\n"
        "    handler() {\n"
        "      const r = pi.callTool('read', { path: 'sample.txt' });\n"
        "      return JSON.stringify(r);\n"
        "    }\n"
        "  });\n"
        "  pi.registerTool({\n"
        "    name: 'ct_loop',\n"
        "    description: 'recurse',\n"
        "    parameters: { type: 'object', properties: {} },\n"
        "    execute() {\n"
        "      const r = pi.callTool('ct_loop', {});\n"
        "      return { isError: r.isError, content: [{ type: 'text', text: r.text }] };\n"
        "    }\n"
        "  });\n"
        "  pi.on('agent_before_settle', (ev) => {\n"
        "    if (ev && ev.text && ev.text.includes('NEED_MORE')) {\n"
        "      return { block: true, reason: 'Finish remaining files' };\n"
        "    }\n"
        "  });\n"
        "}\n";
    ASSERT_TRUE(pi_write_file(ext_ct, ct_src, strlen(ct_src)), "write ct.js");

    PiModelInfo custom_m;
    PiThinkingLevel tl = PI_THINK_OFF;
    const PiModelInfo *m1 = pi_resolve_model("openai-compat", "mock", NULL, &tl, &custom_m, NULL, 0);
    ASSERT_TRUE(m1 != NULL, "resolve mock model");

    PiAgent ag;
    pi_agent_init(&ag, dir, m1, "k", tl, false, false);
    ag.no_extensions = true;
    const char *exts[1] = { ext_ct };
    pi_agent_load_js_ext(&ag, exts, 1);

    bool found = false, err = false;
    char *cres = pi_js_ext_run_command(&ag.js_ext, "ct_read", "", &found, &err);
    ASSERT_TRUE(found && !err && cres && strstr(cres, "HELLO_CALLTOOL") != NULL && strstr(cres, "\"isError\":false") != NULL,
                "pi.callTool reads file via builtin tool");
    free(cres);

    bool lerr = false;
    char *lres = pi_agent_exec_tool(&ag, "ct_loop", "{}", &lerr);
    ASSERT_TRUE(lerr && lres && strstr(lres, "recursion depth") != NULL, "pi.callTool enforces recursion depth limit");
    free(lres);

    char *nudge = NULL;
    bool allow1 = pi_js_ext_fire_before_settle(&ag.js_ext, "stop", "NEED_MORE work", &nudge);
    ASSERT_TRUE(!allow1 && nudge && strcmp(nudge, "Finish remaining files") == 0, "before_settle blocks with reason");
    free(nudge);

    nudge = NULL;
    bool allow2 = pi_js_ext_fire_before_settle(&ag.js_ext, "stop", "ALL_DONE", &nudge);
    ASSERT_TRUE(allow2 && nudge == NULL, "before_settle allows clean finish");
    pi_agent_free(&ag);

    /* 2) Upgraded auto_verify.js tracks edits and blocks agent_before_settle on failing Makefile */
    char *mk = pi_path_join(dir, "Makefile");
    const char *mk_fail = "test:\n\t@echo BROKEN_TEST && exit 1\n";
    ASSERT_TRUE(pi_write_file(mk, mk_fail, strlen(mk_fail)), "write failing Makefile");

    char *cur_cwd = pi_get_cwd();
    char *av_path = pi_path_join(cur_cwd, "examples/extensions/auto_verify.js");
    char *sm_path = pi_path_join(cur_cwd, "examples/extensions/subagent_map.js");
    free(cur_cwd);

    PiAgent aag;
    pi_agent_init(&aag, dir, m1, "k", tl, false, false);
    aag.no_extensions = true;
    const char *aexts[1] = { av_path };
    pi_agent_load_js_ext(&aag, aexts, 1);

    char *st = pi_js_ext_run_command(&aag.js_ext, "verify", "status", &found, &err);
    ASSERT_TRUE(found && !err && st && strstr(st, "gate=on") != NULL && strstr(st, "make test") != NULL,
                "auto_verify /verify status reports gate=on and detected make test");
    free(st);

    char *dummy_res = pi_strdup("ok");
    bool dummy_err = false;
    pi_js_ext_fire_tool_result(&aag.js_ext, "write", &dummy_res, &dummy_err);
    free(dummy_res);

    nudge = NULL;
    bool av_allow1 = pi_js_ext_fire_before_settle(&aag.js_ext, "stop", "done", &nudge);
    ASSERT_TRUE(!av_allow1 && nudge && strstr(nudge, "BROKEN_TEST") != NULL,
                "auto_verify blocks settle when test fails after edit");
    free(nudge);

    const char *mk_pass = "test:\n\t@echo FIXED_TEST\n";
    ASSERT_TRUE(pi_write_file(mk, mk_pass, strlen(mk_pass)), "write passing Makefile");
    nudge = NULL;
    bool av_allow2 = pi_js_ext_fire_before_settle(&aag.js_ext, "stop", "fixed", &nudge);
    ASSERT_TRUE(av_allow2 && nudge == NULL, "auto_verify allows settle when test passes");
    free(nudge);
    pi_agent_free(&aag);

    /* 3) subagent_map.js loads cleanly, registers readonly tool & /map command, handles non-matching glob */
    PiAgent sag;
    pi_agent_init(&sag, dir, m1, "k", tl, false, false);
    sag.no_extensions = true;
    const char *sexts[1] = { sm_path };
    pi_agent_load_js_ext(&sag, sexts, 1);
    ASSERT_TRUE(pi_js_ext_has_tool(&sag.js_ext, "subagent_map"), "subagent_map tool registered");
    ASSERT_TRUE(pi_js_ext_tool_is_readonly(&sag.js_ext, "subagent_map"), "subagent_map tool is readonly");
    char *mres = pi_js_ext_run_command(&sag.js_ext, "map", "*.nonexistent inspect", &found, &err);
    ASSERT_TRUE(found && !err && mres && strstr(mres, "no files matched") != NULL,
                "subagent_map /map handles zero matches cleanly");
    free(mres);
    pi_agent_free(&sag);

    /* 4) Subagent telemetry log formatting (TTFT, tok/s, cache, cost) */
    PiSubagentLog slog;
    pi_subagent_log_init(&slog);
    PiSubagentStats sst = {
        .ttft_ms = 420,
        .tok_per_sec = 980.4,
        .input_tokens = 1200,
        .output_tokens = 300,
        .cache_read_tokens = 900,
        .cost_usd = 0.0025
    };
    pi_subagent_log_add_ex(&slog, "map-1", "scan src/agent.c", true, 730, &sst);
    char *sfmt = pi_subagent_format_log(&slog);
    ASSERT_TRUE(sfmt && strstr(sfmt, "ttft 420 ms") != NULL &&
                strstr(sfmt, "980 tok/s") != NULL &&
                strstr(sfmt, "R900") != NULL &&
                strstr(sfmt, "$0.0025") != NULL,
                "subagent log includes ttft, tok/s, cache read, and cost");
    free(sfmt);
    pi_subagent_log_free(&slog);

    /* 5) OpenAI SSE prompt_tokens_details.cached_tokens parsing */
    {
        PiStreamAccumulator acc;
        pi_stream_acc_init(&acc, PI_WIRE_OPENAI, NULL);
        const char *sse =
            "{\"choices\":[{\"delta\":{\"content\":\"hi\"},\"finish_reason\":\"stop\"}],"
            "\"usage\":{\"prompt_tokens\":1000,\"completion_tokens\":20,\"prompt_tokens_details\":{\"cached_tokens\":750}}}";
        pi_stream_acc_feed_sse(&acc, "message", sse);
        ASSERT_TRUE(acc.usage.input_tokens == 1000 &&
                    acc.usage.output_tokens == 20 &&
                    acc.usage.cache_read_tokens == 750,
                    "feed_openai_sse parses prompt_tokens_details.cached_tokens");
        pi_stream_acc_free(&acc);
    }

    /* 6) PI_WRITE_SCOPE enforcement in pi_tool_write and pi_tool_edit */
    {
        char *allowed = pi_path_join(dir, "allowed.txt");
        char *denied = pi_path_join(dir, "denied.txt");
        ASSERT_TRUE(pi_write_file(allowed, "ORIG\n", 5), "seed allowed.txt");
        ASSERT_TRUE(pi_write_file(denied, "KEEP\n", 5), "seed denied.txt");
        setenv("PI_WRITE_SCOPE", allowed, 1);

        char args[512];
        bool terr = false;
        snprintf(args, sizeof(args), "{\"path\":\"%s\",\"content\":\"OK\\n\"}", allowed);
        char *wr_ok = pi_tool_write(dir, args, &terr);
        ASSERT_TRUE(!terr && wr_ok, "PI_WRITE_SCOPE allows write to scoped file");
        free(wr_ok);

        snprintf(args, sizeof(args), "{\"path\":\"%s\",\"content\":\"BAD\\n\"}", denied);
        char *wr_bad = pi_tool_write(dir, args, &terr);
        ASSERT_TRUE(terr && wr_bad && strstr(wr_bad, "write_paths scope violation") != NULL,
                    "PI_WRITE_SCOPE blocks write outside scope");
        free(wr_bad);

        snprintf(args, sizeof(args), "{\"path\":\"%s\",\"old_text\":\"KEEP\",\"new_text\":\"BAD\"}", denied);
        char *ed_bad = pi_tool_edit(dir, args, &terr);
        ASSERT_TRUE(terr && ed_bad && strstr(ed_bad, "write_paths scope violation") != NULL,
                    "PI_WRITE_SCOPE blocks edit outside scope");
        free(ed_bad);

        unsetenv("PI_WRITE_SCOPE");
        free(allowed);
        free(denied);
    }

    /* 7) Subagent disjoint write_paths conflict detection */
    {
        PiAgent wag;
        pi_agent_init(&wag, dir, m1, "k", tl, false, false);
        bool serr = false;
        char *sres = pi_subagent_exec(
            &wag,
            "{\"tasks\":[{\"task\":\"a\",\"write_paths\":[\"src/foo.c\"]},{\"task\":\"b\",\"write_paths\":[\"src\"]}]}",
            &serr
        );
        ASSERT_TRUE(serr && sres && strstr(sres, "write_paths conflict") != NULL,
                    "subagent rejects overlapping write_paths before launch");
        free(sres);
        pi_agent_free(&wag);
    }

    /* 8) batch_read.js loads and reads 2 files in 1 call */
    {
        char *f1 = pi_path_join(dir, "br1.txt");
        char *f2 = pi_path_join(dir, "br2.txt");
        ASSERT_TRUE(pi_write_file(f1, "FIRST_BR\n", 9), "write br1.txt");
        ASSERT_TRUE(pi_write_file(f2, "SECOND_BR\n", 10), "write br2.txt");
        char *cwd2 = pi_get_cwd();
        char *br_path = pi_path_join(cwd2, "examples/extensions/batch_read.js");
        free(cwd2);
        PiAgent bag;
        pi_agent_init(&bag, dir, m1, "k", tl, false, false);
        bag.no_extensions = true;
        const char *bexts[1] = { br_path };
        pi_agent_load_js_ext(&bag, bexts, 1);
        ASSERT_TRUE(pi_js_ext_has_tool(&bag.js_ext, "batch_read"), "batch_read tool registered");
        ASSERT_TRUE(pi_js_ext_tool_is_readonly(&bag.js_ext, "batch_read"), "batch_read tool is readonly");
        bool berr = false;
        char *bres = pi_agent_exec_tool(&bag, "batch_read", "{\"reads\":[{\"path\":\"br1.txt\"},{\"path\":\"br2.txt\"}]}", &berr);
        ASSERT_TRUE(!berr && bres && strstr(bres, "FIRST_BR") != NULL && strstr(bres, "SECOND_BR") != NULL,
                    "batch_read reads multiple files in one call");
        free(bres);
        pi_agent_free(&bag);
        free(br_path);
        free(f1);
        free(f2);
    }

    free(av_path);
    free(sm_path);
    free(mk);
    free(ext_ct);
    free(sample);
    char rmcmd[512];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
    (void)system(rmcmd);
}

static void test_noosfera_vault(void) {
    char tmpdir[128];
    snprintf(tmpdir, sizeof(tmpdir), "/tmp/pi_vault_test_%ld", (long)getpid());
    const char *old_home = getenv("HOME");
    char *saved_home = old_home ? pi_strdup(old_home) : NULL;
    setenv("HOME", tmpdir, 1);
    unsetenv("PI_BASE_URL");
    unsetenv("FIREWORKS_API_KEY");
    unsetenv("ANTHROPIC_API_KEY");
    unsetenv("GOOGLE_CLOUD_API_KEY");
    unsetenv("GOOGLE_VERTEX_ACCESS_TOKEN");
    setenv("NOOSFERA_VAULT_URL", "https://api.cloud.noosfera.si/v1/vault/proxy/", 1);
    setenv("NOOSFERA_VAULT_TOKEN", "nf_vlt_test_token_123456", 1);

    const char *provs[] = { "anthropic", "openai", "fireworks-ai", "google", "google-vertex", "openrouter" };
    for (size_t i = 0; i < sizeof(provs) / sizeof(provs[0]); i++) {
        PiModelInfo m;
        memset(&m, 0, sizeof(m));
        m.provider = provs[i];
        m.id = "test-model";
        m.wire = (strcmp(provs[i], "anthropic") == 0) ? PI_WIRE_ANTHROPIC
               : (strcmp(provs[i], "google") == 0 || strcmp(provs[i], "google-vertex") == 0) ? PI_WIRE_GOOGLE
               : PI_WIRE_OPENAI;
        m.default_base_url = "https://example.invalid";

        char *burl = pi_get_base_url(&m);
        char expected[256];
        snprintf(expected, sizeof(expected), "https://api.cloud.noosfera.si/v1/vault/proxy/%s", provs[i]);
        ASSERT_STREQ(burl, expected, "vault base url routed to proxy");

        if (strcmp(provs[i], "google-vertex") == 0) {
            StrBuf ep;
            sb_init(&ep);
            pi_provider_build_endpoint(&m, burl, &ep);
            ASSERT_STREQ(
                ep.data,
                "https://api.cloud.noosfera.si/v1/vault/proxy/google-vertex/v1/publishers/google/models/test-model:streamGenerateContent?alt=sse",
                "vertex vault endpoint avoids PROJECT_ID"
            );
            sb_free(&ep);
        }
        free(burl);

        PiCredential cred;
        ASSERT_TRUE(pi_auth_get_credential(provs[i], NULL, &cred), "vault token resolved");
        ASSERT_STREQ(cred.token, "nf_vlt_test_token_123456", "vault token matches");
        pi_cred_free(&cred);
    }

    unsetenv("NOOSFERA_VAULT_URL");
    unsetenv("NOOSFERA_VAULT_TOKEN");
    if (saved_home) { setenv("HOME", saved_home, 1); free(saved_home); }
    else unsetenv("HOME");
}

/* SSE callback used by the HTTP pool client test: records every data payload. */
static void pi_ut_sse_cb(const char *event, const char *data, void *userdata) {
    (void)event;
    StrBuf *seen = (StrBuf *)userdata;
    if (seen && data) sb_puts(seen, data);
}

/* ---------- v0.1.2: swarm board, readonly batch, skill sort, HTTP pool client ---------- */
static void test_v012_swarm_and_pool(void) {
    /* ============ 1) pi_tool_readonly_batch: 4 mixed readonly jobs in parallel ============ */
    {
        char tmpl[] = "/tmp/pi_ut_ro_XXXXXX";
        char *dir = mkdtemp(tmpl);
        ASSERT_TRUE(dir != NULL, "mkdtemp for readonly batch test");
        if (dir) {
            char *fa = pi_path_join(dir, "alpha.txt");
            char *fb = pi_path_join(dir, "beta.txt");
            ASSERT_TRUE(pi_write_file(fa, "ALPHA_LINE\n", 11), "seed alpha.txt");
            ASSERT_TRUE(pi_write_file(fb, "BETA_LINE\n", 10), "seed beta.txt");

            PiReadonlyJob jobs[4];
            memset(jobs, 0, sizeof(jobs));
            jobs[0].tool_name = "read";  jobs[0].args_json = "{\"path\":\"alpha.txt\"}";
            jobs[1].tool_name = "grep";  jobs[1].args_json = "{\"pattern\":\"BETA_LINE\"}";
            jobs[2].tool_name = "find";  jobs[2].args_json = "{\"pattern\":\"*.txt\"}";
            jobs[3].tool_name = "ls";    jobs[3].args_json = "{\"path\":\".\"}";
            pi_tool_readonly_batch(dir, jobs, 4);

            ASSERT_TRUE(!jobs[0].is_error && jobs[0].result &&
                        strstr(jobs[0].result, "ALPHA_LINE") != NULL,
                        "readonly batch: read alpha.txt succeeds");
            ASSERT_TRUE(!jobs[1].is_error && jobs[1].result &&
                        strstr(jobs[1].result, "beta.txt") != NULL &&
                        strstr(jobs[1].result, "BETA_LINE") != NULL,
                        "readonly batch: grep BETA_LINE succeeds");
            ASSERT_TRUE(!jobs[2].is_error && jobs[2].result &&
                        strstr(jobs[2].result, "alpha.txt") != NULL &&
                        strstr(jobs[2].result, "beta.txt") != NULL,
                        "readonly batch: find *.txt succeeds");
            ASSERT_TRUE(!jobs[3].is_error && jobs[3].result &&
                        strstr(jobs[3].result, "alpha.txt") != NULL &&
                        strstr(jobs[3].result, "beta.txt") != NULL,
                        "readonly batch: ls . succeeds");
            for (int i = 0; i < 4; i++) free(jobs[i].result);

            free(fa);
            free(fb);
            char rmcmd[256];
            snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
            (void)system(rmcmd);
        }
    }

    /* ============ 2) ext/board.c via PiExtRuntime: post/read/claim/release/complete/list ============ */
    {
        char tmpl[] = "/tmp/pi_ut_board_XXXXXX";
        char *dir = mkdtemp(tmpl);
        ASSERT_TRUE(dir != NULL, "mkdtemp for board test");
        if (dir) {
            char *bdir = pi_path_join(dir, "board");
            pi_mkdir_p(bdir);
            setenv("PI_BOARD_DIR", bdir, 1);

            PiExtRuntime rt;
            pi_ext_runtime_init(&rt, dir, false);
            pi_ext_load_all(&rt);

            ASSERT_TRUE(pi_ext_find_rpc_command(&rt, "board_post") != NULL, "board_post rpc registered");
            ASSERT_TRUE(pi_ext_find_rpc_command(&rt, "board_read") != NULL, "board_read rpc registered");
            ASSERT_TRUE(pi_ext_find_rpc_command(&rt, "board_claim_task") != NULL, "board_claim_task rpc registered");

            volatile sig_atomic_t ab = 0;
            bool err = false;

            char *p1 = pi_tools_execute(dir, &rt, "board_post",
                "{\"from\":\"peer-a\",\"kind\":\"note\",\"text\":\"note one\"}", &ab, &err);
            ASSERT_TRUE(!err && p1 && strstr(p1, "\"ok\":true") != NULL && strstr(p1, "\"seq\":1") != NULL,
                        "board_post note -> ok, seq 1");
            free(p1);

            char *p2 = pi_tools_execute(dir, &rt, "board_post",
                "{\"from\":\"peer-b\",\"kind\":\"finding\",\"text\":\"finding two\"}", &ab, &err);
            ASSERT_TRUE(!err && p2 && strstr(p2, "\"ok\":true") != NULL && strstr(p2, "\"seq\":2") != NULL,
                        "board_post finding -> ok, seq 2");
            free(p2);

            char *rd = pi_tools_execute(dir, &rt, "board_read",
                "{\"since_seq\":1,\"kind\":\"finding\"}", &ab, &err);
            ASSERT_TRUE(!err && rd && strstr(rd, "finding two") != NULL,
                        "board_read kind=finding includes seq 2");
            ASSERT_TRUE(rd && strstr(rd, "note one") == NULL,
                        "board_read since_seq=1 excludes seq 1");
            free(rd);

            char *c1 = pi_tools_execute(dir, &rt, "board_claim_task",
                "{\"task_id\":\"t1\",\"owner\":\"peer-a\",\"action\":\"claim\"}", &ab, &err);
            ASSERT_TRUE(!err && c1 && strstr(c1, "\"claimed\":true") != NULL,
                        "peer-a claims t1 -> claimed:true");
            free(c1);

            char *c2 = pi_tools_execute(dir, &rt, "board_claim_task",
                "{\"task_id\":\"t1\",\"owner\":\"peer-b\",\"action\":\"claim\"}", &ab, &err);
            ASSERT_TRUE(!err && c2 && strstr(c2, "\"claimed\":false") != NULL,
                        "peer-b claim t1 -> claimed:false, not error");
            free(c2);

            char *c3 = pi_tools_execute(dir, &rt, "board_claim_task",
                "{\"task_id\":\"t1\",\"owner\":\"peer-a\",\"action\":\"release\"}", &ab, &err);
            ASSERT_TRUE(!err && c3 && strstr(c3, "\"ok\":true") != NULL,
                        "peer-a releases t1 -> ok:true");
            free(c3);

            char *c4 = pi_tools_execute(dir, &rt, "board_claim_task",
                "{\"task_id\":\"t1\",\"owner\":\"peer-b\",\"action\":\"claim\"}", &ab, &err);
            ASSERT_TRUE(!err && c4 && strstr(c4, "\"claimed\":true") != NULL,
                        "peer-b claims t1 after release -> claimed:true");
            free(c4);

            char *c5 = pi_tools_execute(dir, &rt, "board_claim_task",
                "{\"task_id\":\"t1\",\"owner\":\"peer-b\",\"action\":\"complete\",\"result\":\"done\"}", &ab, &err);
            ASSERT_TRUE(!err && c5 && strstr(c5, "\"ok\":true") != NULL,
                        "peer-b completes t1 with result done -> ok:true");
            free(c5);

            char *c6 = pi_tools_execute(dir, &rt, "board_claim_task",
                "{\"action\":\"list\"}", &ab, &err);
            ASSERT_TRUE(!err && c6 && strstr(c6, "t1") != NULL && strstr(c6, "completed") != NULL,
                        "board_claim_task list shows t1 completed");
            free(c6);

            pi_ext_runtime_free(&rt);
            unsetenv("PI_BOARD_DIR");
            free(bdir);
            char rmcmd[256];
            snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
            (void)system(rmcmd);
        }
    }

    /* ============ 3) deterministic skill sorting ============ */
    {
        char tmpl[] = "/tmp/pi_ut_skill_XXXXXX";
        char *dir = mkdtemp(tmpl);
        ASSERT_TRUE(dir != NULL, "mkdtemp for skill sort test");
        if (dir) {
            const char *names[3] = { "z-skill", "a-skill", "m-skill" };
            char *sub = pi_path_join(dir, ".pi/skills");
            pi_mkdir_p(sub);
            for (int i = 0; i < 3; i++) {
                char *sd = pi_path_join(sub, names[i]);
                pi_mkdir_p(sd);
                char *md = pi_path_join(sd, "SKILL.md");
                const char *body = "---\nname: skill\ndescription: Test skill\n---\nBody\n";
                pi_write_file(md, body, strlen(body));
                free(md);
                free(sd);
            }
            free(sub);
            StrBuf sb;
            sb_init(&sb);
            pi_context_list_skills(dir, &sb);
            const char *pa = sb.data ? strstr(sb.data, "a-skill") : NULL;
            const char *pm = sb.data ? strstr(sb.data, "m-skill") : NULL;
            const char *pz = sb.data ? strstr(sb.data, "z-skill") : NULL;
            ASSERT_TRUE(pa && pm && pz && pa < pm && pm < pz,
                        "pi_context_list_skills sorts a-skill < m-skill < z-skill");
            sb_free(&sb);
            char rmcmd[256];
            snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
            (void)system(rmcmd);
        }
    }

    /* ============ 4) unix-socket HTTP pool client ============ */
    {
        char sock_tmpl[] = "/tmp/pi_ut_pool_XXXXXX";
        char *sockdir = mkdtemp(sock_tmpl);
        ASSERT_TRUE(sockdir != NULL, "mkdtemp for pool sock dir");
        if (sockdir) {
            char sock_path[256];
            snprintf(sock_path, sizeof(sock_path), "%s/pool.sock", sockdir);

            int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
            ASSERT_TRUE(lfd >= 0, "unix socket created");
            struct sockaddr_un addr;
            memset(&addr, 0, sizeof(addr));
            addr.sun_family = AF_UNIX;
            snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
            bool bound = (lfd >= 0 && bind(lfd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
            ASSERT_TRUE(bound, "unix socket bound");
            ASSERT_TRUE(lfd >= 0 && listen(lfd, 4) == 0, "unix socket listening");

            pid_t pid = -1;
            if (bound) {
                pid = fork();
                ASSERT_TRUE(pid >= 0, "fork pool responder");
                if (pid == 0) {
                    int cfd = accept(lfd, NULL, NULL);
                    if (cfd < 0) _exit(1);
                    StrBuf req;
                    sb_init(&req);
                    char ch;
                    while (read(cfd, &ch, 1) == 1 && ch != '\n') sb_putc(&req, ch);
                    size_t body_len = 0;
                    const char *bl = req.data ? strstr(req.data, "\"body_len\"") : NULL;
                    if (bl) {
                        const char *c = strchr(bl, ':');
                        if (c) body_len = (size_t)strtoul(c + 1, NULL, 10);
                    }
                    if (body_len > 0) {
                        char *body = (char *)malloc(body_len);
                        if (body) {
                            size_t got = 0;
                            while (got < body_len) {
                                ssize_t n = read(cfd, body + got, body_len - got);
                                if (n <= 0) break;
                                got += (size_t)n;
                            }
                            free(body);
                        }
                    }
                    sb_free(&req);
                    const char *hdr =
                        "{\"status\":200,\"location\":\"\",\"error\":\"\",\"truncated\":false}\n"
                        "data: {\"ok\":true}\n\n";
                    (void)!write(cfd, hdr, strlen(hdr));
                    close(cfd);
                    close(lfd);
                    _exit(0);
                }
            }
            char *orig_sock = getenv("PI_HTTP_POOL_SOCK") ? pi_strdup(getenv("PI_HTTP_POOL_SOCK")) : NULL;
            char *orig_all = getenv("PI_HTTP_POOL_ALL") ? pi_strdup(getenv("PI_HTTP_POOL_ALL")) : NULL;
            setenv("PI_HTTP_POOL_SOCK", sock_path, 1);
            setenv("PI_HTTP_POOL_ALL", "1", 1);

            StrBuf seen;
            sb_init(&seen);
            StrBuf err;
            sb_init(&err);
            int status = 0;
            bool ok = http_post_sse("http://pool.test/v1", NULL, "{\"x\":1}",
                                    pi_ut_sse_cb, &seen, NULL, &status, &err);
            ASSERT_TRUE(ok, "http_post_sse via pool sock returns ok");
            ASSERT_TRUE(status == 200, "http_post_sse via pool sock status 200");
            ASSERT_TRUE(seen.data && strstr(seen.data, "{\"ok\":true}") != NULL,
                        "http_post_sse via pool sock delivered SSE data");

            sb_free(&seen);
            sb_free(&err);
            if (orig_sock) { setenv("PI_HTTP_POOL_SOCK", orig_sock, 1); free(orig_sock); }
            else unsetenv("PI_HTTP_POOL_SOCK");
            if (orig_all) { setenv("PI_HTTP_POOL_ALL", orig_all, 1); free(orig_all); }
            else unsetenv("PI_HTTP_POOL_ALL");

            if (pid > 0) {
                int wst = 0;
                waitpid(pid, &wst, 0);
            }
            if (lfd >= 0) close(lfd);
            unlink(sock_path);
            char rmcmd[256];
            snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", sockdir);
            (void)system(rmcmd);
        }
    }
}

/* Defined in src/provider.c (not exported via provider.h). */
int pi_compute_retry_delay_ms(int attempt, const char *retry_after_hdr, uint32_t jitter_seed);

static void test_retry_delay_ms(void) {
    ASSERT_TRUE(pi_compute_retry_delay_ms(0, "5", 1) == 5000, "retry-after 5 -> 5000ms");
    ASSERT_TRUE(pi_compute_retry_delay_ms(2, " 7 ", 99) == 7000, "retry-after tolerates whitespace");
    ASSERT_TRUE(pi_compute_retry_delay_ms(0, "120", 1) == 30000, "retry-after 120 clamps to 30000ms");
    ASSERT_TRUE(pi_compute_retry_delay_ms(0, "0", 1) == 1000, "retry-after 0 clamps to 1000ms");
    static const int base[3] = { 500, 1500, 3500 };
    bool bounded = true, varies = false;
    for (int a = 0; a < 3; a++) {
        int first = pi_compute_retry_delay_ms(a, NULL, 1);
        for (uint32_t seed = 1; seed < 200; seed++) {
            int d = pi_compute_retry_delay_ms(a, NULL, seed);
            if (d < base[a] || d > base[a] + base[a] / 2) bounded = false;
            if (d != first) varies = true;
        }
    }
    ASSERT_TRUE(bounded, "backoff stays within [base, 1.5*base]");
    ASSERT_TRUE(varies, "backoff jitter varies with seed");
    ASSERT_TRUE(pi_compute_retry_delay_ms(1, "soon", 3) >= 1500, "invalid retry-after falls back to exponential");
    ASSERT_TRUE(pi_compute_retry_delay_ms(9, NULL, 3) <= 5250, "attempt beyond table is capped");
}

static void test_openai_responses_routing(void) {
    char err[256];
    PiThinkingLevel tl = PI_THINK_MEDIUM;
    PiModelInfo custom;
    const PiModelInfo *m = pi_resolve_model("openai", "gpt-6.3-astra", NULL, &tl, &custom, err, sizeof(err));
    ASSERT_TRUE(m != NULL && m->wire == PI_WIRE_OPENAI_RESPONSES, "openai gpt-6.3-astra uses PI_WIRE_OPENAI_RESPONSES");
    if (m) {
        StrBuf ep;
        sb_init(&ep);
        pi_provider_build_endpoint(m, "https://api.openai.com/v1", &ep);
        ASSERT_STREQ(ep.data, "https://api.openai.com/v1/responses", "gpt-6.3-astra endpoint is /v1/responses");
        sb_free(&ep);

        PiMessage msg;
        pi_msg_init(&msg, PI_ROLE_USER);
        pi_msg_add_text(&msg, "hi");
        PiToolDef tool = { "read", "Read a file", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}}}" };

        StrBuf req_tools;
        sb_init(&req_tools);
        pi_build_request_json(m, "sys", &msg, 1, &tool, 1, PI_THINK_MEDIUM, &req_tools);
        ASSERT_TRUE(req_tools.data && strstr(req_tools.data, "\"reasoning\":{\"effort\":\"medium\"}") != NULL,
                    "responses request sends reasoning.effort=medium");
        ASSERT_TRUE(req_tools.data && strstr(req_tools.data, "\"tools\":[") != NULL,
                    "responses request includes tools");
        ASSERT_TRUE(req_tools.data && strstr(req_tools.data, "\"tool_choice\":\"auto\"") != NULL,
                    "responses request includes tool_choice when tools present");
        ASSERT_TRUE(req_tools.data && strstr(req_tools.data, "\"reasoning_effort\"") == NULL,
                    "responses request omits chat-completions reasoning_effort");
        sb_free(&req_tools);

        StrBuf req_notools;
        sb_init(&req_notools);
        pi_build_request_json(m, "sys", &msg, 1, NULL, 0, PI_THINK_MEDIUM, &req_notools);
        ASSERT_TRUE(req_notools.data && strstr(req_notools.data, "\"tool_choice\"") == NULL,
                    "responses request omits tool_choice when no tools");
        sb_free(&req_notools);
        pi_msg_free(&msg);
    }

    PiModelInfo custom2;
    const PiModelInfo *u = pi_resolve_model("openai", "gpt-6.9-test", NULL, &tl, &custom2, err, sizeof(err));
    ASSERT_TRUE(u != NULL && u->wire == PI_WIRE_OPENAI_RESPONSES && u->supports_thinking,
                "unlisted openai gpt-6.9-test routes to PI_WIRE_OPENAI_RESPONSES");
}

static void test_checkpoint_fast_and_model_prompt(void) {
    char tmpl[] = "/tmp/pi_ckpt_fast_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "mkdtemp for fast checkpoint test");
    if (!dir) return;

    PiExtRuntime rt;
    pi_ext_runtime_init(&rt, dir, false);
    pi_ext_load_all(&rt);

    /* 1) System prompt includes Active model when model_label is set */
    PiContextOptions copts;
    memset(&copts, 0, sizeof(copts));
    copts.model_label = "openai/gpt-6.3-astra";
    char *sys = pi_context_build_system_prompt_ex(dir, &rt, &copts);
    ASSERT_TRUE(sys && strstr(sys, "Active model: openai/gpt-6.3-astra") != NULL,
                "system prompt includes Active model label");
    free(sys);

    /* 2) Chained/piped read-only bash skips auto-checkpoint; edit saves fast tracked-only snapshot */
    char gcmd[1024];
    snprintf(gcmd, sizeof(gcmd),
        "git -C '%s' init -q && git -C '%s' config user.email t@t.local && git -C '%s' config user.name t",
        dir, dir, dir);
    ASSERT_TRUE(system(gcmd) == 0, "git init for fast checkpoint test");

    char *tracked = pi_path_join(dir, "tracked.txt");
    char *untracked = pi_path_join(dir, "untracked.txt");
    ASSERT_TRUE(pi_write_file(tracked, "v1\n", 3), "write tracked.txt");
    snprintf(gcmd, sizeof(gcmd), "git -C '%s' add tracked.txt && git -C '%s' commit -q -m init", dir, dir);
    ASSERT_TRUE(system(gcmd) == 0, "commit tracked.txt");
    ASSERT_TRUE(pi_write_file(untracked, "ignore-in-auto\n", 15), "write untracked.txt");

    pi_ext_fire_session_start(&rt);
    char *reason = NULL;
    StrBuf inj;
    sb_init(&inj);
    ASSERT_TRUE(pi_ext_fire_tool_call(&rt, "bash",
        "{\"command\":\"pwd; ls -la; git status -sb; git ls-files | head -5\"}", &reason, &inj),
        "chained readonly bash allowed");
    free(reason); reason = NULL;
    sb_reset(&inj);

    volatile sig_atomic_t ab = 0;
    bool err = false;
    char *list1 = pi_tools_execute(dir, &rt, "checkpoint", "{\"action\":\"list\"}", &ab, &err);
    ASSERT_TRUE(!err && list1 && strstr(list1, "auto: before bash") == NULL,
                "chained readonly bash skips auto-checkpoint");
    free(list1);

    /* Mutate tracked file and fire edit hook -> creates auto: before edit */
    ASSERT_TRUE(pi_ext_fire_tool_call(&rt, "edit", "{\"path\":\"tracked.txt\"}", &reason, &inj),
                "edit hook allowed");
    free(reason); reason = NULL;
    sb_free(&inj);

    char *list2 = pi_tools_execute(dir, &rt, "checkpoint", "{\"action\":\"list\"}", &ab, &err);
    ASSERT_TRUE(!err && list2 && strstr(list2, "auto: before edit") != NULL,
                "edit triggers fast auto-checkpoint");
    free(list2);

    pi_ext_runtime_free(&rt);
    free(tracked);
    free(untracked);
    char rmcmd[512];
    snprintf(rmcmd, sizeof(rmcmd), "rm -rf %s", dir);
    (void)system(rmcmd);
}

static void test_tui_sticky_scroll(void) {
    PiScrollState st;
    memset(&st, 0, sizeof(st));

    /* Starts unpinned at bottom */
    ASSERT_TRUE(pi_scroll_resolve(&st, 100, 30) == 70, "sticky scroll starts at bottom");
    ASSERT_TRUE(!st.pinned && st.from_bottom == 0, "sticky scroll unpinned initially");

    /* Scroll up pins top_line */
    pi_scroll_up(&st, 20);
    ASSERT_TRUE(st.pinned && st.top_line == 50 && st.from_bottom == 20, "scroll up pins viewport");

    /* New tokens growing transcript keep top_line pinned */
    ASSERT_TRUE(pi_scroll_resolve(&st, 150, 30) == 50, "growing transcript stays pinned (150 lines)");
    ASSERT_TRUE(st.pinned && st.from_bottom == 70, "from_bottom tracks new lines (70)");
    ASSERT_TRUE(pi_scroll_resolve(&st, 300, 30) == 50, "growing transcript stays pinned (300 lines)");
    ASSERT_TRUE(st.pinned && st.from_bottom == 220, "from_bottom tracks new lines (220)");

    /* Scrolling back to bottom unpins and re-enables auto-follow */
    pi_scroll_down(&st, 220);
    ASSERT_TRUE(!st.pinned && st.from_bottom == 0, "scrolling to bottom unpins");
    ASSERT_TRUE(pi_scroll_resolve(&st, 350, 30) == 320, "auto-follow resumes after unpin");

    /* Transcript shrink clamps safely without underflow/overflow */
    pi_scroll_up(&st, 270);
    ASSERT_TRUE(st.pinned && st.top_line == 50, "re-pin at line 50");
    ASSERT_TRUE(pi_scroll_resolve(&st, 40, 30) == 10, "shrink clamps to new max_scroll");
    ASSERT_TRUE(!st.pinned && st.from_bottom == 0, "shrink below pinned line unpins cleanly");

    /* Non-tty pi_screen_suspend / pi_screen_resume are safe no-ops */
    PiScreen sc;
    memset(&sc, 0, sizeof(sc));
    pi_screen_suspend(&sc);
    ASSERT_TRUE(!pi_screen_resume(&sc), "pi_screen_resume without saved termios returns false safely");
    pi_screen_leave(&sc);
}

static void test_usage_cost_calculation(void) {
    /* 1) OpenAI Responses gpt-6.3-astra: 90% discount on cached input tokens */
    PiModelInfo oa = { "openai", "gpt-6.3-astra", NULL, PI_WIRE_OPENAI_RESPONSES, 1050000, 128000, true, 8.0, 40.0, "https://api.openai.com/v1" };
    PiUsage u_oa = { 14989, 220, 8427, 0, 0.0 };
    double c_oa = pi_calculate_usage_cost(&oa, &u_oa);
    /* (14989-8427)*8 + 8427*0.8 + 220*40 = 52496 + 6741.6 + 8800 = 68037.6 / 1e6 = 0.0680376 */
    ASSERT_TRUE(c_oa > 0.0679 && c_oa < 0.0682, "openai responses cost applies 90% cache-read discount (~$0.068, not $0.129)");

    /* 2) Anthropic claude-sonnet-5-6: input excludes cache; read=0.1x, write=1.25x */
    PiModelInfo an = { "anthropic", "claude-sonnet-5-6", NULL, PI_WIRE_ANTHROPIC, 1000000, 128000, true, 2.0, 10.0, "https://api.anthropic.com" };
    PiUsage u_an = { 1000, 500, 100000, 10000, 0.0 };
    double c_an = pi_calculate_usage_cost(&an, &u_an);
    /* 1000*2 + 100000*0.2 + 10000*2.5 + 500*10 = 2000 + 20000 + 25000 + 5000 = 52000 / 1e6 = 0.052 */
    ASSERT_TRUE(c_an > 0.0519 && c_an < 0.0521, "anthropic cost bills cache_read (0.1x) and cache_write (1.25x)");

    /* 3) Google Gemini usageMetadata: cachedContentTokenCount + thoughtsTokenCount */
    PiModelInfo gm = { "google", "gemini-2.5-flash", NULL, PI_WIRE_GOOGLE, 1048576, 65536, true, 1.0, 5.0, "https://generativelanguage.googleapis.com" };
    PiStreamAccumulator acc;
    pi_stream_acc_init(&acc, PI_WIRE_GOOGLE, NULL);
    pi_stream_acc_feed_sse(&acc, NULL,
        "{\"usageMetadata\":{\"promptTokenCount\":10000,\"cachedContentTokenCount\":8000,\"candidatesTokenCount\":100,\"thoughtsTokenCount\":400}}");
    pi_stream_acc_finalize(&acc, &gm);
    ASSERT_TRUE(acc.usage.cache_read_tokens == 8000, "google usage parses cachedContentTokenCount");
    ASSERT_TRUE(acc.usage.output_tokens == 500, "google usage adds thoughtsTokenCount to output_tokens");
    /* (10000-8000)*1 + 8000*0.1 + 500*5 = 2000 + 800 + 2500 = 5300 / 1e6 = 0.0053 */
    ASSERT_TRUE(acc.usage.cost_usd > 0.00529 && acc.usage.cost_usd < 0.00531,
                "google cost applies 90% cache discount and bills thought tokens");
    pi_stream_acc_free(&acc);
}

static void test_compaction_prune_and_sliding_tail(void) {
    char tmpl[] = "/tmp/pi_compact_test_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "compact test temp dir created");
    if (!dir) return;

    PiThinkingLevel tl = PI_THINK_OFF;
    PiModelInfo custom = {0};
    char merr[128] = {0};
    const PiModelInfo *m = pi_resolve_model("anthropic", "claude-sonnet-4-5", NULL, &tl, &custom, merr, sizeof(merr));
    ASSERT_TRUE(m != NULL, "compact test model resolves");
    if (!m) return;

    PiAgent ag;
    pi_agent_init(&ag, dir, m, NULL, PI_THINK_OFF, true, false);
    /* Force offline deterministic summary by clearing any ambient API key */
    free(ag.api_key);
    ag.api_key = NULL;
    free(ag.api_key_override);
    ag.api_key_override = NULL;
    pi_session_create(&ag.session, m->id);
    char *spath = pi_strdup(ag.session.path);

    /* Build a 10-message session with a huge old tool result and a tool pair in the tail */
    StrBuf big;
    sb_init(&big);
    for (int i = 0; i < 400; i++) sb_puts(&big, "0123456789"); /* 4000 chars */

    PiMessage u1; pi_msg_init(&u1, PI_ROLE_USER); pi_msg_add_text(&u1, "Fix auth login bug");
    pi_session_append_msg(&ag.session, &u1, NULL); pi_msg_free(&u1);

    PiMessage a1; pi_msg_init(&a1, PI_ROLE_ASSISTANT);
    pi_msg_add_tool_call(&a1, "tc_old", "read", "{\"path\":\"auth.c\"}");
    pi_session_append_msg(&ag.session, &a1, NULL); pi_msg_free(&a1);

    PiMessage t1; pi_msg_init(&t1, PI_ROLE_TOOL);
    pi_msg_add_tool_result(&t1, "tc_old", "read", big.data, false);
    pi_session_append_msg(&ag.session, &t1, NULL); pi_msg_free(&t1);

    PiMessage a2; pi_msg_init(&a2, PI_ROLE_ASSISTANT); pi_msg_add_text(&a2, "Read auth.c");
    pi_session_append_msg(&ag.session, &a2, NULL); pi_msg_free(&a2);

    PiMessage u2; pi_msg_init(&u2, PI_ROLE_USER); pi_msg_add_text(&u2, "Now check token refresh");
    pi_session_append_msg(&ag.session, &u2, NULL); pi_msg_free(&u2);

    PiMessage a3; pi_msg_init(&a3, PI_ROLE_ASSISTANT); pi_msg_add_text(&a3, "Checking token refresh");
    pi_session_append_msg(&ag.session, &a3, NULL); pi_msg_free(&a3);

    /* Tail (last 4 messages): user -> assistant(tool_call) -> tool(tool_result) -> assistant */
    PiMessage u3; pi_msg_init(&u3, PI_ROLE_USER); pi_msg_add_text(&u3, "Keep this recent tail");
    pi_session_append_msg(&ag.session, &u3, NULL); pi_msg_free(&u3);

    PiMessage a4; pi_msg_init(&a4, PI_ROLE_ASSISTANT);
    pi_msg_add_tool_call(&a4, "tc_tail", "read", "{\"path\":\"tail.c\"}");
    pi_session_append_msg(&ag.session, &a4, NULL); pi_msg_free(&a4);

    PiMessage t2; pi_msg_init(&t2, PI_ROLE_TOOL);
    pi_msg_add_tool_result(&t2, "tc_tail", "read", big.data, false);
    pi_session_append_msg(&ag.session, &t2, NULL); pi_msg_free(&t2);

    PiMessage a5; pi_msg_init(&a5, PI_ROLE_ASSISTANT); pi_msg_add_text(&a5, "Tail is complete");
    pi_session_append_msg(&ag.session, &a5, NULL); pi_msg_free(&a5);
    sb_free(&big);

    /* Verify tool pruning trims old tool result while leaving recent 4 intact */
    size_t saved = pi_agent_prune_tool_outputs(&ag, 4, 500);
    ASSERT_TRUE(saved > 2000, "prune trims oversized old tool result");
    ASSERT_TRUE(ag.session.messages[2].blocks[0].text &&
                strstr(ag.session.messages[2].blocks[0].text, "pruned") != NULL,
                "pruned old tool result includes marker");
    ASSERT_TRUE(ag.session.messages[8].blocks[0].text &&
                strlen(ag.session.messages[8].blocks[0].text) == 4000,
                "recent tail tool result is left untouched by prune");

    ag.last_turn_ctx_tokens = 99999;
    StrBuf sum; sb_init(&sum);
    bool cok = pi_agent_compact_ex(&ag, "focus auth", &sum);
    ASSERT_TRUE(cok, "pi_agent_compact_ex succeeds");
    ASSERT_TRUE(sum.data && strstr(sum.data, "focus auth") != NULL, "fallback summary records focus");
    ASSERT_TRUE(ag.last_turn_ctx_tokens > 0 && ag.last_turn_ctx_tokens < 99999,
                "compact resets last_turn_ctx_tokens to compacted estimate");

    /* Sliding tail must preserve the recent messages and never start on PI_ROLE_TOOL */
    ASSERT_TRUE(ag.session.msg_count >= 5, "compact preserves sliding tail");
    ASSERT_TRUE(ag.session.messages[0].role == PI_ROLE_USER &&
                strstr(ag.session.messages[0].blocks[0].text, "[Previous conversation summary]") != NULL,
                "compacted session starts with summary message");
    for (size_t i = 0; i < ag.session.msg_count; i++) {
        if (i == 0) continue;
        if (ag.session.messages[i].role == PI_ROLE_TOOL) {
            ASSERT_TRUE(ag.session.messages[i - 1].role == PI_ROLE_ASSISTANT,
                        "no orphaned tool message after compact");
        }
    }

    /* Check JSONL tokensBefore > 0 and lossless reload without duplicate summary */
    FILE *fp = fopen(spath, "r");
    ASSERT_TRUE(fp != NULL, "session JSONL exists");
    bool found_tokens_before = false;
    if (fp) {
        char line[8192];
        while (fgets(line, sizeof(line), fp)) {
            if (strstr(line, "\"type\":\"compaction\"") && !strstr(line, "\"tokensBefore\":0")) {
                found_tokens_before = true;
            }
        }
        fclose(fp);
    }
    ASSERT_TRUE(found_tokens_before, "compaction entry records tokensBefore > 0");

    PiSession reloaded;
    pi_session_init(&reloaded, dir, true);
    bool lok = pi_session_load(&reloaded, spath);
    ASSERT_TRUE(lok, "reloading compacted session succeeds");
    ASSERT_TRUE(reloaded.msg_count == ag.session.msg_count,
                "reloaded msg_count matches in-memory msg_count with no duplicate summary");
    if (reloaded.msg_count >= 1) {
        ASSERT_TRUE(strstr(reloaded.messages[0].blocks[0].text, "[Previous conversation summary]") != NULL,
                    "reloaded summary starts at index 0");
    }
    pi_session_free(&reloaded);

    /* Ensure compact never starts tail on PI_ROLE_TOOL when naive split lands on tool msg */
    pi_session_clear_messages(&ag.session);
    PiMessage mu; pi_msg_init(&mu, PI_ROLE_USER); pi_msg_add_text(&mu, "u0");
    PiMessage ma; pi_msg_init(&ma, PI_ROLE_ASSISTANT); pi_msg_add_tool_call(&ma, "t1", "read", "{}");
    PiMessage mt; pi_msg_init(&mt, PI_ROLE_TOOL); pi_msg_add_tool_result(&mt, "t1", "read", "ok", false);
    PiMessage ma2; pi_msg_init(&ma2, PI_ROLE_ASSISTANT); pi_msg_add_text(&ma2, "done");
    for (int r = 0; r < 2; r++) {
        pi_session_append_msg(&ag.session, &mu, NULL);
        pi_session_append_msg(&ag.session, &ma, NULL);
        pi_session_append_msg(&ag.session, &mt, NULL);
        pi_session_append_msg(&ag.session, &ma2, NULL);
    }
    /* n=8 -> naive keep_from=4 -> index 4 is PI_ROLE_USER; test n=7 by popping last -> wait add 2 more so index n-4 is TOOL */
    pi_session_append_msg(&ag.session, &mu, NULL);
    pi_session_append_msg(&ag.session, &ma, NULL);
    /* n=10 -> keep_from=6 -> messages[6] is PI_ROLE_TOOL! */
    ASSERT_TRUE(ag.session.messages[6].role == PI_ROLE_TOOL, "setup lands keep_from on PI_ROLE_TOOL");
    sb_reset(&sum);
    ASSERT_TRUE(pi_agent_compact_ex(&ag, NULL, &sum), "compact handles tool-boundary split");
    ASSERT_TRUE(ag.session.msg_count >= 2 && ag.session.messages[1].role != PI_ROLE_TOOL,
                "kept tail skips orphaned PI_ROLE_TOOL");
    pi_msg_free(&mu); pi_msg_free(&ma); pi_msg_free(&mt); pi_msg_free(&ma2);

    sb_free(&sum);
    pi_agent_free(&ag);
    if (spath) { unlink(spath); free(spath); }
    char rm_cmd[256];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\"", dir);
    (void)system(rm_cmd);
}

static void test_context_overflow_detection(void) {
    ASSERT_TRUE(pi_agent_is_context_overflow_error("HTTP 400: {\"error\":{\"code\":\"context_length_exceeded\"}}"),
                "detects OpenAI context_length_exceeded");
    ASSERT_TRUE(pi_agent_is_context_overflow_error("prompt is too long: 205000 tokens > 200000 maximum"),
                "detects Anthropic prompt is too long");
    ASSERT_TRUE(pi_agent_is_context_overflow_error("The input token count exceeds the model's maximum context length"),
                "detects Gemini/generic maximum context length");
    ASSERT_TRUE(pi_agent_is_context_overflow_error("context_window_exceeded"),
                "detects context_window_exceeded");
    ASSERT_TRUE(!pi_agent_is_context_overflow_error("HTTP 429: rate limit exceeded"),
                "rejects rate limit error");
    ASSERT_TRUE(!pi_agent_is_context_overflow_error("HTTP 401: invalid api key"),
                "rejects auth error");
    ASSERT_TRUE(!pi_agent_is_context_overflow_error(NULL),
                "handles NULL safely");
}

static void test_bash_child_detached_session(void) {
    bool is_err = false;
    char *out = pi_tool_bash(".", "{\"command\":\"if [ -r /proc/self/stat ]; then awk '{print $6}' /proc/self/stat; else ps -o sid= -p $$; fi\"}", NULL, &is_err);
    ASSERT_TRUE(!is_err && out != NULL, "detached session probe succeeds");
    if (out) {
        long child_sid = strtol(out, NULL, 10);
        long parent_sid = (long)getsid(0);
        ASSERT_TRUE(child_sid > 0 && child_sid != parent_sid,
                    "bash tool child runs in detached session (setsid)");
        free(out);
    }
}

static void test_screen_selection_and_copy(void) {
    PiScreen sc;
    memset(&sc, 0, sizeof(sc));
    sc.rows = 4;
    sc.cols = 40;
    pi_screen_push_line(&sc, "\x1b[38;2;110;200;220mHello\x1b[0m world      ");
    pi_screen_push_line(&sc, "\x1b[1mLine two\x1b[0m here      ");
    pi_screen_push_line(&sc, "Kopi \xE2\x98\x95 hangat");

    char *s1 = pi_screen_extract_selection(&sc, 0, 6, 0, 39);
    ASSERT_STREQ(s1, "world", "single-line selection strips ANSI and trailing spaces");
    free(s1);

    char *s2 = pi_screen_extract_selection(&sc, 1, 7, 0, 6);
    ASSERT_STREQ(s2, "world\nLine two", "reversed multi-line selection extracts accurately");
    free(s2);

    char *s3 = pi_screen_extract_selection(&sc, 2, 0, 2, 12);
    ASSERT_STREQ(s3, "Kopi \xE2\x98\x95 hangat", "UTF-8 selection preserves multibyte glyph");
    free(s3);

    size_t w_before = pi_utf8_display_width(sc.lines[0]);
    pi_screen_apply_selection(&sc, 0, 0, 0, 8);
    ASSERT_TRUE(strstr(sc.lines[0], "\x1b[7m") != NULL && strstr(sc.lines[0], "\x1b[27m") != NULL,
                "apply_selection inserts reverse-video markers");
    ASSERT_TRUE(pi_utf8_display_width(sc.lines[0]) == w_before,
                "apply_selection keeps display width unchanged");

    for (size_t i = 0; i < sc.line_count; i++) free(sc.lines[i]);
    free(sc.lines);
}

static void test_dropped_paths_and_media_context(void) {
    char tmpl[] = "/tmp/pi_drop_test_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "drop test temp dir created");
    if (!dir) return;

    char vid_path[512], img_path[512], txt_path[512];
    snprintf(vid_path, sizeof(vid_path), "%s/Screen Recording 1.mov", dir);
    snprintf(img_path, sizeof(img_path), "%s/Shot 1.png", dir);
    snprintf(txt_path, sizeof(txt_path), "%s/notes 1.txt", dir);

    FILE *fv = fopen(vid_path, "wb");
    if (fv) { unsigned char d[8] = {0, 0, 0, 0x18, 'f', 't', 'y', 'p'}; fwrite(d, 1, 8, fv); fclose(fv); }
    FILE *fi = fopen(img_path, "wb");
    if (fi) { unsigned char d[8] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a}; fwrite(d, 1, 8, fi); fclose(fi); }
    FILE *ft = fopen(txt_path, "wb");
    if (ft) { fputs("hello note\n", ft); fclose(ft); }

    /* 1. Single-quoted dropped path */
    StrBuf q1; sb_init(&q1);
    sb_printf(&q1, "'%s'", vid_path);
    StrBuf norm; sb_init(&norm);
    size_t cnt = 0; char fname[128] = {0};
    ASSERT_TRUE(pi_normalize_dropped_paths(q1.data, &norm, &cnt, fname, sizeof(fname)),
                "normalizes single-quoted dropped video path");
    ASSERT_TRUE(cnt == 1 && strcmp(fname, "Screen Recording 1.mov") == 0,
                "single-quoted path count and basename match");
    ASSERT_TRUE(norm.data && strstr(norm.data, "@\"") != NULL && strstr(norm.data, "Screen Recording 1.mov\"") != NULL,
                "quoted @\"path\" emitted for path with spaces");
    sb_free(&q1); sb_free(&norm);

    /* 2. Backslash-escaped spaces */
    StrBuf esc; sb_init(&esc);
    for (const char *p = vid_path; *p; p++) {
        if (*p == ' ') sb_putc(&esc, '\\');
        sb_putc(&esc, *p);
    }
    sb_init(&norm);
    ASSERT_TRUE(pi_normalize_dropped_paths(esc.data, &norm, &cnt, fname, sizeof(fname)),
                "normalizes backslash-escaped dropped path");
    ASSERT_TRUE(cnt == 1, "escaped path count is 1");
    sb_free(&esc); sb_free(&norm);

    /* 3. file:// URI with %20 */
    StrBuf uri; sb_init(&uri);
    sb_puts(&uri, "file://");
    for (const char *p = img_path; *p; p++) {
        if (*p == ' ') sb_puts(&uri, "%20");
        else sb_putc(&uri, *p);
    }
    sb_init(&norm);
    ASSERT_TRUE(pi_normalize_dropped_paths(uri.data, &norm, &cnt, fname, sizeof(fname)),
                "normalizes file:// URI dropped image path");
    ASSERT_TRUE(cnt == 1 && strcmp(fname, "Shot 1.png") == 0,
                "file:// URI basename decoded");
    sb_free(&uri); sb_free(&norm);

    /* 4. Multi-file drop */
    StrBuf multi; sb_init(&multi);
    sb_printf(&multi, "'%s' '%s'\n", vid_path, txt_path);
    sb_init(&norm);
    ASSERT_TRUE(pi_normalize_dropped_paths(multi.data, &norm, &cnt, fname, sizeof(fname)),
                "normalizes multiple dropped files");
    ASSERT_TRUE(cnt == 2, "multi-file drop count is 2");
    sb_free(&multi); sb_free(&norm);

    /* 5. Normal text/code paste must NOT be rewritten */
    sb_init(&norm);
    ASSERT_TRUE(!pi_normalize_dropped_paths("hello world from clipboard", &norm, &cnt, fname, sizeof(fname)),
                "ignores plain text paste");
    ASSERT_TRUE(!pi_normalize_dropped_paths("/does/not/exist/file.mov", &norm, &cnt, fname, sizeof(fname)),
                "ignores nonexistent path");
    sb_free(&norm);

    /* 6. Quoted @path expansion safely handles video/text/image */
    StrBuf prompt; sb_init(&prompt);
    sb_printf(&prompt, "Check @\"%s\" and @\"%s\" and @\"%s\"", vid_path, img_path, txt_path);
    char *exp = pi_context_expand_at_files(dir, prompt.data, NULL, 0);
    ASSERT_TRUE(exp && strstr(exp, "[attached video:") != NULL, "video expands to metadata tag");
    ASSERT_TRUE(exp && strstr(exp, "ftyp") == NULL, "video raw binary bytes are NOT dumped");
    ASSERT_TRUE(exp && strstr(exp, "[attached image:") != NULL, "image expands to image tag");
    ASSERT_TRUE(exp && strstr(exp, "hello note") != NULL, "text file with spaces expands inline");
    free(exp);

    PiMessage pm;
    pi_msg_init(&pm, PI_ROLE_USER);
    size_t nimg = pi_context_attach_images(dir, prompt.data, NULL, 0, &pm);
    ASSERT_TRUE(nimg == 1, "quoted @image attaches as PI_BLOCK_IMAGE");
    pi_msg_free(&pm);
    sb_free(&prompt);

    unlink(vid_path);
    unlink(img_path);
    unlink(txt_path);
    rmdir(dir);
}

static void test_human_readable_sessions(void) {
    char *t1 = pi_session_make_title("  Fix auth\n  refresh   token bug  ");
    ASSERT_STREQ(t1, "Fix auth refresh token bug", "title collapses whitespace and newlines");
    free(t1);

    char *t2 = pi_session_make_title("<file path=\"a.c\">\nint x;\n</file>\n@\"/tmp/Screen Recording 1.mov\" Explain this bug");
    ASSERT_STREQ(t2, "Explain this bug", "title strips expanded file blocks and leading @\"path\"");
    free(t2);

    char *t3 = pi_session_make_title("[attached video: /tmp/demo.mov (12 MB)]\n@/tmp/demo.mov");
    ASSERT_STREQ(t3, "Discuss demo.mov", "title falls back to attachment basename when prompt has no text");
    free(t3);

    char *t4 = pi_session_make_title("This is a very long first user prompt describing a complex multi-file refactor across several backend services");
    ASSERT_TRUE(t4 && strlen(t4) <= 64 && strstr(t4, "...") != NULL,
                "long title truncates cleanly with ellipsis");
    free(t4);

    char tmpl[] = "/tmp/pi_sess_meta_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "session meta temp dir created");
    if (!dir) return;

    char *prev_override = getenv("PI_SESSION_DIR") ? pi_strdup(getenv("PI_SESSION_DIR")) : NULL;
    setenv("PI_SESSION_DIR", dir, 1);

    PiSession s1;
    pi_session_init(&s1, dir, true);
    ASSERT_TRUE(pi_session_create(&s1, "claude-sonnet-4-5"), "create session 1");
    PiMessage m1; pi_msg_init(&m1, PI_ROLE_USER); pi_msg_add_text(&m1, "Fix authentication refresh token bug");
    pi_session_append_msg(&s1, &m1, NULL); pi_msg_free(&m1);
    PiMessage m2; pi_msg_init(&m2, PI_ROLE_ASSISTANT); pi_msg_add_text(&m2, "On it.");
    pi_session_append_msg(&s1, &m2, NULL); pi_msg_free(&m2);
    char *p1 = pi_strdup(s1.path);
    pi_session_free(&s1);

    PiSession s2;
    pi_session_init(&s2, dir, true);
    ASSERT_TRUE(pi_session_create(&s2, "claude-sonnet-4-5"), "create session 2");
    PiMessage m3; pi_msg_init(&m3, PI_ROLE_USER); pi_msg_add_text(&m3, "Initial question");
    pi_session_append_msg(&s2, &m3, NULL); pi_msg_free(&m3);
    pi_session_set_name(&s2, "Custom Session Name");
    char *p2 = pi_strdup(s2.path);
    pi_session_free(&s2);

    PiSessionMeta meta1, meta2;
    ASSERT_TRUE(pi_session_read_meta(p1, &meta1), "read meta 1");
    ASSERT_STREQ(meta1.name, "Fix authentication refresh token bug", "auto title derived from first user message");
    ASSERT_TRUE(meta1.msg_count == 2, "meta 1 msg_count == 2");
    ASSERT_TRUE(meta1.mtime_sec > 0, "meta 1 has mtime");
    pi_session_free_meta(&meta1);

    ASSERT_TRUE(pi_session_read_meta(p2, &meta2), "read meta 2");
    ASSERT_STREQ(meta2.name, "Custom Session Name", "explicit session_info name wins");
    ASSERT_TRUE(meta2.msg_count == 1, "meta 2 msg_count == 1");
    pi_session_free_meta(&meta2);

    char *r1 = pi_session_resolve_path(dir, "refresh token");
    ASSERT_STREQ(r1, p1, "resolve session by auto-derived title");
    free(r1);

    char *r2 = pi_session_resolve_path(dir, "Custom Session");
    ASSERT_STREQ(r2, p2, "resolve session by explicit name");
    free(r2);

    if (prev_override) { setenv("PI_SESSION_DIR", prev_override, 1); free(prev_override); }
    else unsetenv("PI_SESSION_DIR");

    unlink(p1); unlink(p2);
    free(p1); free(p2);
    rmdir(dir);
}

static void test_leading_dropped_paths_and_pins(void) {
    char tmpl[] = "/tmp/pi_lead_drop_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "leading drop temp dir created");
    if (!dir) return;

    char shot_path[512];
    snprintf(shot_path, sizeof(shot_path), "%s/Screenshot 1.png", dir);
    FILE *fp = fopen(shot_path, "wb");
    if (fp) { fputs("png", fp); fclose(fp); }

    StrBuf raw; sb_init(&raw);
    for (const char *p = shot_path; *p; p++) {
        if (*p == ' ') sb_putc(&raw, '\\');
        sb_putc(&raw, *p);
    }
    sb_puts(&raw, " cek ini dong");

    StrBuf rw; sb_init(&rw);
    size_t cnt = 0; char fname[128] = {0};
    ASSERT_TRUE(pi_rewrite_leading_dropped_paths(raw.data, &rw, &cnt, fname, sizeof(fname)),
                "rewrites unbracketed Ghostty dropped path with trailing prompt");
    ASSERT_TRUE(cnt == 1 && strcmp(fname, "Screenshot 1.png") == 0,
                "leading drop basename matches");
    ASSERT_TRUE(rw.data && strstr(rw.data, "@\"") != NULL && strstr(rw.data, "cek ini dong") != NULL,
                "rewritten prompt keeps trailing text verbatim");
    sb_free(&raw); sb_free(&rw);

    sb_init(&rw);
    ASSERT_TRUE(!pi_rewrite_leading_dropped_paths("/help", &rw, &cnt, fname, sizeof(fname)),
                "does not hijack /help slash command");
    ASSERT_TRUE(!pi_rewrite_leading_dropped_paths("/compact auth", &rw, &cnt, fname, sizeof(fname)),
                "does not hijack /compact slash command");
    ASSERT_TRUE(!pi_rewrite_leading_dropped_paths("/no/such/file.png hi", &rw, &cnt, fname, sizeof(fname)),
                "does not rewrite nonexistent path");
    sb_free(&rw);

    /* Test pin persistence across reload and compaction */
    char *prev_override = getenv("PI_SESSION_DIR") ? pi_strdup(getenv("PI_SESSION_DIR")) : NULL;
    setenv("PI_SESSION_DIR", dir, 1);

    PiThinkingLevel tl = PI_THINK_OFF;
    PiModelInfo custom = {0};
    char merr[128] = {0};
    const PiModelInfo *m = pi_resolve_model("anthropic", "claude-sonnet-4-5", NULL, &tl, &custom, merr, sizeof(merr));
    ASSERT_TRUE(m != NULL, "model resolves for pin test");
    if (m) {
        PiAgent ag;
        pi_agent_init(&ag, dir, m, NULL, PI_THINK_OFF, true, false);
        free(ag.api_key); ag.api_key = NULL;
        free(ag.api_key_override); ag.api_key_override = NULL;
        pi_session_create(&ag.session, m->id);
        char *spath = pi_strdup(ag.session.path);

        ASSERT_TRUE(pi_session_add_pin(&ag.session, "Roadmap: docs/roadmap.md"), "add pin 1");
        ASSERT_TRUE(pi_session_add_pin(&ag.session, "Target worktree: feat/polish"), "add pin 2");
        ASSERT_TRUE(ag.session.pin_count == 2, "pin_count == 2");

        for (int i = 0; i < 6; i++) {
            PiMessage mu; pi_msg_init(&mu, PI_ROLE_USER); pi_msg_add_text(&mu, "work");
            pi_session_append_msg(&ag.session, &mu, NULL); pi_msg_free(&mu);
        }
        StrBuf csum; sb_init(&csum);
        ASSERT_TRUE(pi_agent_compact_ex(&ag, NULL, &csum), "compact succeeds with pins");
        sb_free(&csum);
        ASSERT_TRUE(ag.session.pin_count == 2, "pins survive compaction");

        ASSERT_TRUE(pi_session_remove_pin(&ag.session, 1), "remove pin #1");
        ASSERT_TRUE(ag.session.pin_count == 1, "pin_count == 1 after remove");

        PiSession rel;
        pi_session_init(&rel, dir, true);
        ASSERT_TRUE(pi_session_load(&rel, spath), "reload session with pins");
        ASSERT_TRUE(rel.pin_count == 1, "reloaded pin_count == 1");
        ASSERT_STREQ(rel.pins[0], "Target worktree: feat/polish", "surviving pin matches after reload");
        pi_session_free(&rel);

        pi_agent_free(&ag);
        unlink(spath);
        free(spath);
    }

    if (prev_override) { setenv("PI_SESSION_DIR", prev_override, 1); free(prev_override); }
    else unsetenv("PI_SESSION_DIR");

    unlink(shot_path);
    rmdir(dir);
}

static void test_read_outline_and_max_cost(void) {
    char tmpl[] = "/tmp/pi_outline_XXXXXX";
    char *dir = mkdtemp(tmpl);
    ASSERT_TRUE(dir != NULL, "outline temp dir created");
    if (!dir) return;

    char cpath[512];
    snprintf(cpath, sizeof(cpath), "%s/sample.c", dir);
    FILE *fc = fopen(cpath, "w");
    if (fc) {
        fputs("/* comment */\n#include <stdio.h>\n\nint alpha_helper(int x) {\n    return x + 1;\n}\n\nstruct MyWidget {\n    int id;\n};\n\nvoid beta_entry(void) {\n    alpha_helper(1);\n}\n", fc);
        fclose(fc);
    }

    PiThinkingLevel tl = PI_THINK_OFF;
    PiModelInfo custom = {0};
    char merr[128] = {0};
    const PiModelInfo *m = pi_resolve_model("anthropic", "claude-sonnet-4-5", NULL, &tl, &custom, merr, sizeof(merr));
    ASSERT_TRUE(m != NULL, "model resolves for outline/max_cost test");
    if (m) {
        PiAgent ag;
        pi_agent_init(&ag, dir, m, NULL, PI_THINK_OFF, false, false);
        StrBuf args; sb_init(&args);
        sb_printf(&args, "{\"path\":\"%s\"}", cpath);
        bool is_err = false;
        char *out = pi_agent_exec_tool(&ag, "read_outline", args.data, &is_err);
        sb_free(&args);
        ASSERT_TRUE(!is_err && out != NULL, "read_outline runs cleanly");
        ASSERT_TRUE(out && strstr(out, "alpha_helper") != NULL && strstr(out, "beta_entry") != NULL,
                    "read_outline extracts C functions");
        ASSERT_TRUE(out && strstr(out, "L4:") != NULL, "read_outline reports accurate 1-based line numbers");
        free(out);

        /* Verify hard cost brake triggers cleanly without network call */
        ag.max_cost_usd = 0.05;
        ag.session.total_usage.cost_usd = 0.06;
        StrBuf err; sb_init(&err);
        bool ok = pi_agent_prompt(&ag, "hello", NULL, NULL, &err);
        ASSERT_TRUE(!ok && ag.hit_max_cost, "max_cost brake stops prompt before LLM request");
        sb_free(&err);
        pi_agent_free(&ag);
    }

    /* Verify git workspace awareness inside an isolated temp git repo */
    char git_cmd[640];
    snprintf(git_cmd, sizeof(git_cmd), "git -C \"%s\" init -b main >/dev/null 2>&1", dir);
    if (system(git_cmd) == 0) {
        char *sys = pi_context_build_system_prompt(dir, NULL);
        ASSERT_TRUE(sys && strstr(sys, "# Git Workspace") != NULL && strstr(sys, "Active worktree:") != NULL,
                    "system prompt includes automatic Git Workspace section");
        free(sys);
    }

    snprintf(git_cmd, sizeof(git_cmd), "rm -rf \"%s\"", dir);
    (void)system(git_cmd);
}

static void test_smart_session_digest(void) {
    ASSERT_TRUE(pi_session_is_trivial_prompt("hi"), "hi is trivial");
    ASSERT_TRUE(pi_session_is_trivial_prompt("Who are you?"), "who are you? is trivial");
    ASSERT_TRUE(pi_session_is_trivial_prompt("tes"), "tes is trivial");
    ASSERT_TRUE(!pi_session_is_trivial_prompt("Fix drag and drop in tui.c"), "real task is not trivial");

    char dir[] = "/tmp/pi_digest_test_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL, "mkdtemp for smart session digest");
    char jpath[512];
    snprintf(jpath, sizeof(jpath), "%s/v1_test.jsonl", dir);
    FILE *f = fopen(jpath, "w");
    ASSERT_TRUE(f != NULL, "create v1 jsonl session");
    if (f) {
        fputs("{\"type\":\"header\",\"version\":1,\"id\":\"abc12345\",\"cwd\":\"/tmp\",\"model\":\"m\"}\n", f);
        fputs("{\"type\":\"message\",\"role\":\"user\",\"blocks\":[{\"type\":\"text\",\"text\":\"hi\"}]}\n", f);
        fputs("{\"type\":\"message\",\"role\":\"assistant\",\"blocks\":[{\"type\":\"text\",\"text\":\"Hi!\"}]}\n", f);
        fputs("{\"type\":\"message\",\"role\":\"user\",\"blocks\":[{\"type\":\"text\",\"text\":\"who are you?\"}]}\n", f);
        fputs("{\"type\":\"message\",\"role\":\"assistant\",\"blocks\":[{\"type\":\"text\",\"text\":\"I am pi-c.\"}]}\n", f);
        fputs("{\"type\":\"message\",\"role\":\"user\",\"blocks\":[{\"type\":\"text\",\"text\":\"Fix drag and drop image path parsing in Ghostty\"}]}\n", f);
        fputs("{\"type\":\"message\",\"role\":\"assistant\",\"blocks\":[{\"type\":\"tool_call\",\"name\":\"edit\",\"arguments\":{\"path\":\"/repo/src/tui.c\"}}]}\n", f);
        fclose(f);
    }

    PiSessionMeta meta;
    memset(&meta, 0, sizeof(meta));
    ASSERT_TRUE(pi_session_read_meta(jpath, &meta), "pi_session_read_meta parses v1 header");
    ASSERT_STREQ(meta.session_id, "abc12345", "v1 header id parsed");
    ASSERT_TRUE(meta.name && strstr(meta.name, "Fix drag and drop") != NULL,
                "digest skips hi/who are you? and picks real task");
    ASSERT_TRUE(meta.name && strstr(meta.name, "[tui.c]") != NULL,
                "digest appends edited file hint [tui.c]");
    pi_session_free_meta(&meta);

    /* Manual /name must never be overridden by auto-name */
    PiSession s;
    pi_session_init(&s, dir, false);
    ASSERT_TRUE(pi_session_set_name(&s, "Custom Manual Title"), "set manual name");
    ASSERT_TRUE(s.name_is_manual, "name_is_manual is set");
    ASSERT_TRUE(pi_session_set_auto_name(&s, "Auto Digest Title"), "auto name call is safe no-op on manual");
    ASSERT_TRUE(s.name_is_manual, "name_is_manual stays set");
    ASSERT_STREQ(s.name, "Custom Manual Title", "manual title preserved");
    pi_session_free(&s);

    char rm_cmd[640];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\"", dir);
    (void)system(rm_cmd);
}

static void test_wave2_bg_jobs_offload_and_rollback(void) {
    /* 1. Offload classifier */
    ASSERT_TRUE(pi_tool_should_offload_cmd("cargo test --workspace"), "offload cargo test");
    ASSERT_TRUE(pi_tool_should_offload_cmd("bun run build"), "offload bun run build");
    ASSERT_TRUE(pi_tool_should_offload_cmd("npx playwright test"), "offload playwright");
    ASSERT_TRUE(!pi_tool_should_offload_cmd("ls -la src"), "do not offload ls");
    ASSERT_TRUE(!pi_tool_should_offload_cmd("git status -sb"), "do not offload git status");

    /* 2. Background bash spawn, status, kill */
    bool is_err = false;
    char *start = pi_tool_bash_ex("/tmp", "{\"command\":\"sleep 30\",\"background\":true}", NULL, NULL, &is_err);
    ASSERT_TRUE(!is_err && start && strstr(start, "job_id") != NULL, "background bash returns job_id");
    char job_id[64] = {0};
    if (start) {
        JsonVal *jv = json_parse(start, NULL, 0);
        const char *id = json_get_str(jv, "job_id", NULL);
        if (id) snprintf(job_id, sizeof(job_id), "%s", id);
        json_free(jv);
        free(start);
    }
    ASSERT_TRUE(job_id[0] != '\0', "parsed background job_id");
    if (job_id[0]) {
        char args[128];
        snprintf(args, sizeof(args), "{\"job_id\":\"%s\",\"tail_lines\":5}", job_id);
        char *st = pi_tool_bash_status(args, &is_err);
        ASSERT_TRUE(!is_err && st && strstr(st, "status=running") != NULL, "bg job starts in running state");
        free(st);

        char *kl = pi_tool_bash_kill(args, &is_err);
        ASSERT_TRUE(!is_err && kl && strstr(kl, "killed") != NULL, "bg job killed cleanly");
        free(kl);
    }

    /* Quick completing bg job */
    char *quick = pi_tool_bash_ex("/tmp", "{\"command\":\"echo BG_HELLO_OK\",\"background\":true}", NULL, NULL, &is_err);
    ASSERT_TRUE(!is_err && quick != NULL, "quick bg job starts");
    char qid[64] = {0};
    if (quick) {
        JsonVal *jv = json_parse(quick, NULL, 0);
        const char *id = json_get_str(jv, "job_id", NULL);
        if (id) snprintf(qid, sizeof(qid), "%s", id);
        json_free(jv);
        free(quick);
    }
    if (qid[0]) {
        char args[128];
        snprintf(args, sizeof(args), "{\"job_id\":\"%s\"}", qid);
        bool saw_done = false;
        for (int i = 0; i < 30; i++) {
            struct timespec ts = {0, 50000000};
            nanosleep(&ts, NULL);
            char *st = pi_tool_bash_status(args, &is_err);
            if (st && strstr(st, "status=exited") != NULL && strstr(st, "BG_HELLO_OK") != NULL) {
                saw_done = true;
                free(st);
                break;
            }
            free(st);
        }
        ASSERT_TRUE(saw_done, "quick bg job finishes with captured output");
    }
    pi_bg_jobs_cleanup();

    /* 3. Transactional git snapshot & rollback */
    char dir[] = "/tmp/pi_rollback_test_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL, "mkdtemp for rollback test");
    char cmd[640];
    snprintf(cmd, sizeof(cmd),
        "git -C \"%s\" init -b main >/dev/null 2>&1 && "
        "git -C \"%s\" config user.email t@t.local && "
        "git -C \"%s\" config user.name test && "
        "printf 'clean\\n' > \"%s/a.txt\" && "
        "git -C \"%s\" add a.txt && "
        "git -C \"%s\" commit -m init >/dev/null 2>&1",
        dir, dir, dir, dir, dir, dir);
    ASSERT_TRUE(system(cmd) == 0, "init temp git repo for rollback");

    char tree[64] = {0};
    ASSERT_TRUE(pi_git_snapshot_tree(dir, tree, sizeof(tree)) && tree[0] != '\0',
                "git snapshot tree succeeds");

    /* Dirty tracked file + add untracked file */
    char apath[512], bpath[512];
    snprintf(apath, sizeof(apath), "%s/a.txt", dir);
    snprintf(bpath, sizeof(bpath), "%s/b_new.txt", dir);
    FILE *fa = fopen(apath, "w");
    if (fa) { fputs("broken-half-edit\n", fa); fclose(fa); }
    FILE *fb = fopen(bpath, "w");
    if (fb) { fputs("stray-new-file\n", fb); fclose(fb); }

    char patch[512] = {0};
    ASSERT_TRUE(pi_git_rollback_tree(dir, tree, patch, sizeof(patch)), "git rollback succeeds");
    char *after = pi_read_file(apath, NULL);
    ASSERT_STREQ(after, "clean\n", "tracked file restored to snapshot");
    free(after);
    ASSERT_TRUE(pi_file_exists(bpath), "pre-existing/untracked file preserved on rollback");
    ASSERT_TRUE(patch[0] != '\0' && pi_file_exists(patch), "saved patch file exists");
    if (patch[0]) unlink(patch);

    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", dir);
    (void)system(cmd);
}

static void test_interactive_turns_worktree_container_and_ro_bash(void) {
    /* 1. Interactive TUI defaults to unlimited (0, matching upstream pi); non-interactive defaults to 64 */
    PiModelInfo custom_m;
    char merr[128];
    const PiModelInfo *m = pi_resolve_model("openai", "gpt-4o-mini", "test-key", NULL, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(m != NULL, "resolved model for max_turns test");
    if (m) {
        PiAgent ag_tui, ag_cli;
        pi_agent_init(&ag_tui, "/tmp", m, "test-key", PI_THINK_OFF, false, true);
        ASSERT_TRUE(ag_tui.max_turns == 0, "interactive agent defaults to unlimited max_turns (0)");
        pi_agent_free(&ag_tui);

        pi_agent_init(&ag_cli, "/tmp", m, "test-key", PI_THINK_OFF, false, false);
        ASSERT_TRUE(ag_cli.max_turns == 64, "non-interactive agent defaults to max_turns 64");
        pi_agent_free(&ag_cli);
    }

    /* 2. Conservative read-only bash inspection classifier */
    ASSERT_TRUE(pi_agent_is_readonly_bash(
        "pwd; git worktree list | head -8; git status --short | head -6; command -v pi-c && pi-c --version"),
        "readonly bash accepts inspection pipeline");
    ASSERT_TRUE(pi_agent_is_readonly_bash("FOO=bar git -C /tmp/repo branch -a"),
        "readonly bash accepts env assignment and git -C branch list");
    ASSERT_TRUE(!pi_agent_is_readonly_bash("cargo test"), "readonly bash rejects cargo test");
    ASSERT_TRUE(!pi_agent_is_readonly_bash("echo x > f"), "readonly bash rejects redirect");
    ASSERT_TRUE(!pi_agent_is_readonly_bash("git worktree add ../wt"), "readonly bash rejects git worktree add");
    ASSERT_TRUE(!pi_agent_is_readonly_bash("rm -rf tmp"), "readonly bash rejects rm");
    ASSERT_TRUE(!pi_agent_is_readonly_bash("git commit -m hi"), "readonly bash rejects git commit");

    /* 3. Container directory holding child git repos/worktrees */
    char cdir[] = "/tmp/pi_wt_container_XXXXXX";
    ASSERT_TRUE(mkdtemp(cdir) != NULL, "mkdtemp for worktree container test");
    char cmd[768];
    snprintf(cmd, sizeof(cmd),
        "mkdir -p \"%s/repo_a\" \"%s/repo_b\" && "
        "git -C \"%s/repo_a\" init -b feat-alpha >/dev/null 2>&1 && "
        "git -C \"%s/repo_b\" init -b feat-beta >/dev/null 2>&1",
        cdir, cdir, cdir, cdir);
    ASSERT_TRUE(system(cmd) == 0, "init two child repos in container");

    char *sys = pi_context_build_system_prompt(cdir, NULL);
    ASSERT_TRUE(sys && strstr(sys, "# Git Workspace") != NULL,
        "container prompt includes # Git Workspace");
    ASSERT_TRUE(sys && strstr(sys, "repo_a") != NULL && strstr(sys, "feat-alpha") != NULL,
        "container prompt lists repo_a and branch");
    ASSERT_TRUE(sys && strstr(sys, "repo_b") != NULL && strstr(sys, "feat-beta") != NULL,
        "container prompt lists repo_b and branch");
    free(sys);

    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", cdir);
    (void)system(cmd);

    /* 4. PiSettings offload save/load round-trip in isolated HOME */
    const char *orig_home = getenv("HOME");
    char *saved_home = orig_home ? pi_strdup(orig_home) : NULL;
    char hdir[] = "/tmp/pi_settings_home_XXXXXX";
    ASSERT_TRUE(mkdtemp(hdir) != NULL, "mkdtemp for settings offload test");
    setenv("HOME", hdir, 1);

    PiSettings st;
    pi_settings_defaults(&st);
    snprintf(st.offload, sizeof(st.offload), "noosfera");
    ASSERT_TRUE(pi_settings_save(&st), "save settings with offload=noosfera");

    PiSettings loaded;
    ASSERT_TRUE(pi_settings_load(&loaded), "load saved settings");
    ASSERT_STREQ(loaded.offload, "noosfera", "offload round-trips cleanly");

    if (saved_home) {
        setenv("HOME", saved_home, 1);
        free(saved_home);
    } else {
        unsetenv("HOME");
    }
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", hdir);
    (void)system(cmd);
}

static void test_v013_loop_detector_checkpoint_and_test_guard(void) {
    /* 1. Version bump check */
    ASSERT_TRUE(PI_VERSION[0] != '\0', "PI_VERSION is non-empty");

    /* 2. Fuzzy loop signature normalization */
    char *s1 = pi_agent_fuzzy_tool_sig("bash", "{\"command\":\"pwd; git worktree list | head -8\"}");
    char *s2 = pi_agent_fuzzy_tool_sig("bash", "{\"command\":\"pwd; git worktree list | head -20\"}");
    char *s3 = pi_agent_fuzzy_tool_sig("bash", "{\"command\":\"pwd; git worktree list\"}");
    char *s4 = pi_agent_fuzzy_tool_sig("bash", "{\"command\":\"git status\"}");
    char *s5 = pi_agent_fuzzy_tool_sig("bash", "{\"command\":\"git log\"}");
    ASSERT_STREQ(s1, s2, "fuzzy sig ignores head -8 vs head -20");
    ASSERT_STREQ(s1, s3, "fuzzy sig ignores trailing slice pipe");
    ASSERT_TRUE(s4 && s5 && strcmp(s4, s5) != 0, "fuzzy sig keeps git status != git log");
    free(s1); free(s2); free(s3); free(s4); free(s5);

    /* 3. Persistent Auto Task Checkpoint save -> load -> format */
    char cdir[] = "/tmp/pi_ckpt_test_XXXXXX";
    ASSERT_TRUE(mkdtemp(cdir) != NULL, "mkdtemp for task checkpoint test");
    const char *orig_home = getenv("HOME");
    char *saved_home = orig_home ? pi_strdup(orig_home) : NULL;
    setenv("HOME", cdir, 1);

    PiSession s;
    pi_session_init(&s, cdir, true);
    ASSERT_TRUE(pi_session_create(&s, "test-model"), "create session for checkpoint test");
    char *spath = pi_strdup(s.path);
    pi_session_checkpoint_set_cwd(&s, "/repo/worktree-a");
    pi_session_checkpoint_record_file(&s, "src/agent.c");
    pi_session_checkpoint_record_file(&s, "src/session.c");
    pi_session_checkpoint_record_test(&s, "cargo test", false, "test phase17_foo ... FAILED");
    ASSERT_TRUE(pi_session_checkpoint_save(&s), "save task_checkpoint custom record");
    pi_session_free(&s);

    PiSession reloaded;
    pi_session_init(&reloaded, cdir, true);
    ASSERT_TRUE(pi_session_load(&reloaded, spath), "reload session with task_checkpoint");
    StrBuf fmt; sb_init(&fmt);
    ASSERT_TRUE(pi_session_checkpoint_format(&reloaded, &fmt), "format reloaded task checkpoint");
    ASSERT_TRUE(fmt.data && strstr(fmt.data, "# Task Checkpoint") != NULL, "checkpoint heading present");
    ASSERT_TRUE(fmt.data && strstr(fmt.data, "/repo/worktree-a") != NULL, "checkpoint preserves active worktree");
    ASSERT_TRUE(fmt.data && strstr(fmt.data, "src/agent.c") != NULL && strstr(fmt.data, "src/session.c") != NULL,
                "checkpoint preserves edited files");
    ASSERT_TRUE(fmt.data && strstr(fmt.data, "phase17_foo") != NULL && strstr(fmt.data, "fail") != NULL,
                "checkpoint preserves last failing test summary");
    sb_free(&fmt);
    pi_session_free(&reloaded);
    free(spath);

    if (saved_home) {
        setenv("HOME", saved_home, 1);
        free(saved_home);
    } else {
        unsetenv("HOME");
    }
    char rm_cmd[640];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\"", cdir);
    (void)system(rm_cmd);

    /* 4. test_guard.js extension: failure isolation + flaky test detection */
    char tg_dir[] = "/tmp/pi_tg_test_XXXXXX";
    ASSERT_TRUE(mkdtemp(tg_dir) != NULL, "mkdtemp for test_guard.js test");
    char *repo_cwd = pi_get_cwd();
    char *tg_path = pi_path_join(repo_cwd ? repo_cwd : ".", "examples/extensions/test_guard.js");
    PiJsExtRuntime jrt;
    pi_js_ext_init(&jrt);
    const char *ex[1] = { tg_path };
    pi_js_ext_load_dirs_ex(&jrt, tg_dir, ex, 1, true);
    ASSERT_TRUE(jrt.loaded_files == 1, "test_guard.js loaded");
    free(tg_path);
    free(repo_cwd);

    char *blk = NULL;
    StrBuf inj; sb_init(&inj);
    (void)pi_js_ext_fire_tool_call(&jrt, "bash", "{\"command\":\"cargo test\"}", &blk, &inj);
    free(blk); sb_free(&inj);

    bool is_err = true;
    char *r1 = pi_strdup("running 1 test\ntest phase17_foo ... FAILED\n");
    pi_js_ext_fire_tool_result(&jrt, "bash", &r1, &is_err);
    ASSERT_TRUE(r1 && strstr(r1, "[test_guard]") != NULL && strstr(r1, "cargo test phase17_foo") != NULL,
                "test_guard suggests single-test isolation command");
    free(r1);

    /* Same editGen: test passes, then fails again -> FLAKY */
    is_err = false;
    char *r2 = pi_strdup("running 1 test\ntest phase17_foo ... ok\n");
    pi_js_ext_fire_tool_result(&jrt, "bash", &r2, &is_err);
    free(r2);

    is_err = true;
    char *r3 = pi_strdup("running 1 test\ntest phase17_foo ... FAILED\n");
    pi_js_ext_fire_tool_result(&jrt, "bash", &r3, &is_err);
    ASSERT_TRUE(r3 && strstr(r3, "FLAKY") != NULL, "test_guard flags flipping test as FLAKY");
    free(r3);

    pi_js_ext_free(&jrt);
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\"", tg_dir);
    (void)system(rm_cmd);
}

static void test_v014_workspace_binding_cache_checkpoint_and_jobs(void) {
    /* 1. Version bump */
    ASSERT_TRUE(PI_VERSION[0] != '\0', "PI_VERSION is non-empty");

    /* 2. Worktree binding on resume + block writes when saved target disappears */
    char dir_a[] = "/tmp/pi_ws_a_XXXXXX";
    char dir_b[] = "/tmp/pi_ws_b_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir_a) != NULL && mkdtemp(dir_b) != NULL, "mkdtemp for workspace binding");
    char cmd[768];
    snprintf(cmd, sizeof(cmd),
        "git -C \"%s\" init -b feat-b >/dev/null 2>&1", dir_b);
    ASSERT_TRUE(system(cmd) == 0, "init git repo B on feat-b");

    const char *orig_home = getenv("HOME");
    char *saved_home = orig_home ? pi_strdup(orig_home) : NULL;
    setenv("HOME", dir_a, 1);

    PiModelInfo custom_m;
    char merr[128];
    const PiModelInfo *m = pi_resolve_model("openai", "gpt-4o-mini", "test-key", NULL, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(m != NULL, "resolved model for v0.1.4 workspace test");
    char *spath = NULL;
    if (m) {
        PiAgent ag;
        pi_agent_init(&ag, dir_a, m, "test-key", PI_THINK_OFF, true, false);
        ASSERT_TRUE(pi_session_create(&ag.session, "test-model"), "create persistent session in A");
        spath = pi_strdup(ag.session.path);
        ASSERT_TRUE(pi_agent_set_cwd(&ag, dir_b, NULL, 0), "switch agent cwd to B");
        pi_session_checkpoint_set_build_cwd(&ag.session, dir_b, "built");
        pi_session_checkpoint_set_test_ex(&ag.session, dir_b, "cargo test", false,
            "1 failed", "/tmp/fake.log", "test phase17_foo ... FAILED");
        pi_session_checkpoint_set_next_step(&ag.session, "Fix phase17_foo in B");
        ASSERT_TRUE(pi_session_checkpoint_save(&ag.session), "save structured v0.1.4 checkpoint");
        pi_agent_free(&ag);

        /* Reload in A -> binds back to B */
        PiAgent ag2;
        pi_agent_init(&ag2, dir_a, m, "test-key", PI_THINK_OFF, true, false);
        ASSERT_TRUE(pi_session_load(&ag2.session, spath), "reload session in A");
        StrBuf warn; sb_init(&warn);
        ASSERT_TRUE(pi_agent_apply_session_workspace(&ag2, &warn), "apply_session_workspace rebinds to B");
        ASSERT_STREQ(ag2.cwd, dir_b, "resumed agent cwd is B");
        ASSERT_STREQ(ag2.session.checkpoint.active_branch, "feat-b", "resumed checkpoint keeps branch feat-b");
        StrBuf cfmt; sb_init(&cfmt);
        ASSERT_TRUE(pi_session_checkpoint_format(&ag2.session, &cfmt), "format structured v0.1.4 checkpoint");
        ASSERT_TRUE(cfmt.data && strstr(cfmt.data, "workspace:") != NULL &&
                    strstr(cfmt.data, "last_build_cwd:") != NULL &&
                    strstr(cfmt.data, "last_test_cwd:") != NULL &&
                    strstr(cfmt.data, "verification:") != NULL &&
                    strstr(cfmt.data, "artifact: built") != NULL &&
                    strstr(cfmt.data, "unresolved:") != NULL &&
                    strstr(cfmt.data, "next: Fix phase17_foo in B") != NULL,
                    "structured checkpoint includes all key fields");
        sb_free(&cfmt);
        sb_free(&warn);
        pi_agent_free(&ag2);

        /* Delete B, reload in A -> workspace_missing=true, write blocked */
        snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", dir_b);
        (void)system(cmd);

        PiAgent ag3;
        pi_agent_init(&ag3, dir_a, m, "test-key", PI_THINK_OFF, true, false);
        ASSERT_TRUE(pi_session_load(&ag3.session, spath), "reload session after B deleted");
        sb_init(&warn);
        ASSERT_TRUE(!pi_agent_apply_session_workspace(&ag3, &warn), "missing B returns false");
        ASSERT_TRUE(ag3.workspace_missing, "workspace_missing flag set");
        ASSERT_TRUE(warn.len > 0, "missing worktree emits warning");
        sb_free(&warn);

        bool werr = false;
        char wargs[512];
        snprintf(wargs, sizeof(wargs), "{\"path\":\"%s/should_not_exist.txt\",\"content\":\"x\"}", dir_a);
        char *wres = pi_agent_exec_tool(&ag3, "write", wargs, &werr);
        ASSERT_TRUE(werr && wres && strstr(wres, "missing") != NULL, "write blocked when active_worktree is missing");
        free(wres);
        pi_agent_free(&ag3);
    }
    free(spath);

    if (saved_home) {
        setenv("HOME", saved_home, 1);
        free(saved_home);
    } else {
        unsetenv("HOME");
    }
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\" \"%s\"", dir_a, dir_b);
    (void)system(cmd);

    /* 3. CWD-aware fuzzy signature + wrapper unwrapping */
    char *u1 = pi_agent_fuzzy_tool_sig_ex("/tmp", "bash", "{\"command\":\"bash -lc 'cd /tmp && git status | head -6'\"}");
    char *u2 = pi_agent_fuzzy_tool_sig_ex("/tmp", "bash", "{\"command\":\"git status\"}");
    char *u3 = pi_agent_fuzzy_tool_sig_ex("/var", "bash", "{\"command\":\"git status\"}");
    ASSERT_STREQ(u1, u2, "fuzzy sig unwraps bash -lc and matching cd");
    ASSERT_TRUE(u2 && u3 && strcmp(u2, u3) != 0, "fuzzy sig distinguishes different cwd");
    free(u1); free(u2); free(u3);

    /* 4. Detach-on-timeout preserves running job without killing */
    bool is_err = false;
    char *dres = pi_tool_bash_ex("/tmp",
        "{\"command\":\"sleep 1 && echo DETACHED_OK\",\"timeout_ms\":400,\"keep_alive_on_timeout\":true}",
        NULL, NULL, &is_err);
    ASSERT_TRUE(!is_err && dres && strstr(dres, "still running") != NULL && strstr(dres, "job_id=") != NULL,
                "detach-on-timeout returns still running + job_id without error");
    char jid[32] = {0};
    if (dres) {
        char *jp = strstr(dres, "job_id=");
        if (jp) {
            jp += 7;
            size_t ji = 0;
            while (jp[ji] && jp[ji] != ' ' && jp[ji] != '\n' && ji + 1 < sizeof(jid)) {
                jid[ji] = jp[ji];
                ji++;
            }
        }
        free(dres);
    }
    ASSERT_TRUE(jid[0] != '\0', "extracted detached job_id");
    if (jid[0]) {
        char sargs[128];
        snprintf(sargs, sizeof(sargs), "{\"job_id\":\"%s\"}", jid);
        bool done = false;
        for (int i = 0; i < 40; i++) {
            struct timespec ts = {0, 100000000};
            nanosleep(&ts, NULL);
            char *st = pi_tool_bash_status(sargs, &is_err);
            if (st && strstr(st, "status=exited") != NULL && strstr(st, "exit=0") != NULL && strstr(st, "DETACHED_OK") != NULL) {
                done = true;
                free(st);
                break;
            }
            free(st);
        }
        ASSERT_TRUE(done, "detached job finishes cleanly with exit=0 and captured output");
    }

    /* Restore simulated job from .exit sidecar */
    const char *sim_log = "/tmp/pi_sim_restore_014.log";
    const char *sim_exit = "/tmp/pi_sim_restore_014.log.exit";
    FILE *fl = fopen(sim_log, "w");
    if (fl) { fputs("RESTORED_LOG_LINE\n", fl); fclose(fl); }
    FILE *fe = fopen(sim_exit, "w");
    if (fe) { fputs("42\n", fe); fclose(fe); }
    pi_bg_jobs_restore_one("bg_sim", 999999, "/tmp", "cargo test", sim_log, "abc1234", pi_now_ms(), true, -1);
    char *rst = pi_tool_bash_status("{\"job_id\":\"bg_sim\"}", &is_err);
    ASSERT_TRUE(!is_err && rst && strstr(rst, "status=exited") != NULL && strstr(rst, "exit=42") != NULL &&
                strstr(rst, "RESTORED_LOG_LINE") != NULL, "restored job reads exit sidecar and log");
    free(rst);
    unlink(sim_log);
    unlink(sim_exit);
    pi_bg_jobs_cleanup();

    /* 5. Upgraded test_guard.js failure classification */
    char tg_dir[] = "/tmp/pi_tg014_XXXXXX";
    ASSERT_TRUE(mkdtemp(tg_dir) != NULL, "mkdtemp for v0.1.4 test_guard.js");
    char *repo_cwd = pi_get_cwd();
    char *tg_path = pi_path_join(repo_cwd ? repo_cwd : ".", "examples/extensions/test_guard.js");
    PiJsExtRuntime jrt;
    pi_js_ext_init(&jrt);
    const char *ex[1] = { tg_path };
    pi_js_ext_load_dirs_ex(&jrt, tg_dir, ex, 1, true);
    free(tg_path);
    free(repo_cwd);

    char *blk = NULL; StrBuf inj; sb_init(&inj);
    (void)pi_js_ext_fire_tool_call(&jrt, "bash", "{\"command\":\"bun test\"}", &blk, &inj);
    free(blk); sb_free(&inj);
    bool terr = true;
    char *dr = pi_strdup("Error: Cannot find module '@nala/shared'\n");
    pi_js_ext_fire_tool_result(&jrt, "bash", &dr, &terr);
    ASSERT_TRUE(dr && strstr(dr, "[dependency]") != NULL, "test_guard classifies dependency error");
    free(dr);

    sb_init(&inj);
    (void)pi_js_ext_fire_tool_call(&jrt, "bash", "{\"command\":\"cargo test\"}", &blk, &inj);
    free(blk); sb_free(&inj);
    terr = true;
    char *cr = pi_strdup("error[E0433]: failed to resolve\ntest foo ... FAILED\n");
    pi_js_ext_fire_tool_result(&jrt, "bash", &cr, &terr);
    ASSERT_TRUE(cr && strstr(cr, "[compile]") != NULL, "test_guard classifies compile error");
    free(cr);

    pi_js_ext_free(&jrt);
    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", tg_dir);
    (void)system(cmd);
}

static void test_v015_tui_steps_and_swarm_visuals(void) {
    ASSERT_TRUE(PI_VERSION[0] != '\0', "PI_VERSION is non-empty");

    /* 1. Tool display labels */
    ASSERT_STREQ(pi_tui_tool_label("read"), "Read", "label read -> Read");
    ASSERT_STREQ(pi_tui_tool_label("edit"), "Edit", "label edit -> Edit");
    ASSERT_STREQ(pi_tui_tool_label("subagent"), "Subagent", "label subagent -> Subagent");
    ASSERT_STREQ(pi_tui_tool_label("swarm_race"), "Swarm Race", "label swarm_race -> Swarm Race");
    ASSERT_STREQ(pi_tui_tool_label("todo"), "Steps", "label todo -> Steps");
    ASSERT_STREQ(pi_tui_tool_label("custom_tool"), "custom_tool", "unknown label falls back");

    /* 2. Smart tool summaries */
    char buf[160];
    pi_tui_format_tool_summary("subagent",
        "{\"topology\":\"map_reduce\",\"model\":\"fireworks/fw-deepseek-ultrafast\",\"tasks\":[{\"task\":\"a\"},{\"task\":\"b\"}]}",
        buf, sizeof(buf));
    ASSERT_STREQ(buf, "2 workers · map_reduce (fw-deepseek-ultrafast)", "subagent batch summary");

    pi_tui_format_tool_summary("subagent",
        "{\"topology\":\"architect_workers\",\"goal\":\"polish modal\"}",
        buf, sizeof(buf));
    ASSERT_STREQ(buf, "architect_workers · polish modal", "subagent architect_workers summary");

    pi_tui_format_tool_summary("swarm_race",
        "{\"workers\":[{\"name\":\"a\"},{\"name\":\"b\"}],\"task\":\"fix parser\"}",
        buf, sizeof(buf));
    ASSERT_STREQ(buf, "2 workers · fix parser", "swarm_race summary");

    pi_tui_format_tool_summary("read", "{\"path\":\"src/tui.c\",\"offset\":10,\"limit\":40}", buf, sizeof(buf));
    ASSERT_STREQ(buf, "src/tui.c (L10+40)", "read offset+limit summary");

    pi_tui_format_tool_summary("edit", "{\"path\":\"src/agent.c\",\"edits\":[{\"a\":\"1\"},{\"a\":\"2\"}]}", buf, sizeof(buf));
    ASSERT_STREQ(buf, "src/agent.c (2 edits)", "edit batch summary");

    pi_tui_format_tool_summary("bash", "{\"command\":\"cargo   test\\n--lib\"}", buf, sizeof(buf));
    ASSERT_STREQ(buf, "$ cargo test --lib", "bash summary collapses whitespace");

    pi_tui_format_tool_summary("bash_status", "{\"job_id\":\"bg_3\"}", buf, sizeof(buf));
    ASSERT_STREQ(buf, "bg_3", "bash_status job_id summary");

    pi_tui_format_tool_summary("bash_status", "{}", buf, sizeof(buf));
    ASSERT_STREQ(buf, "all jobs", "bash_status empty summary");

    pi_tui_format_tool_summary("todo", "{\"action\":\"add\",\"text\":\"Verify PTY\"}", buf, sizeof(buf));
    ASSERT_STREQ(buf, "add: Verify PTY", "todo add summary");

    /* 3. Progress bar formatting */
    pi_tui_format_progress_bar(0, 10, 10, buf, sizeof(buf));
    ASSERT_TRUE(strstr(buf, "  0%") != NULL && strstr(buf, "░░░░░░░░░░") != NULL, "progress bar 0/10");
    pi_tui_format_progress_bar(5, 10, 10, buf, sizeof(buf));
    ASSERT_TRUE(strstr(buf, " 50%") != NULL && strstr(buf, "█████░░░░░") != NULL, "progress bar 5/10");
    pi_tui_format_progress_bar(10, 10, 10, buf, sizeof(buf));
    ASSERT_TRUE(strstr(buf, "100%") != NULL && strstr(buf, "██████████") != NULL, "progress bar 10/10");
    pi_tui_format_progress_bar(0, 0, 10, buf, sizeof(buf));
    ASSERT_TRUE(strstr(buf, "  0%") != NULL, "progress bar 0/0 safe");

    /* 4. Throughput rate formatting */
    pi_tui_format_tok_rate(69299.0, buf, sizeof(buf));
    ASSERT_STREQ(buf, "69.3k tok/s", "tok rate >= 1k");
    pi_tui_format_tok_rate(842.0, buf, sizeof(buf));
    ASSERT_STREQ(buf, "842 tok/s", "tok rate < 1k");
    pi_tui_format_tok_rate(0.0, buf, sizeof(buf));
    ASSERT_STREQ(buf, "", "tok rate 0 is empty");
}

static int g_state_ev_count = 0;
static char g_last_state_ev_kind[64] = {0};

static void test_on_state_event(const char *kind, const char *payload_json, void *ud) {
    (void)payload_json;
    (void)ud;
    g_state_ev_count++;
    snprintf(g_last_state_ev_kind, sizeof(g_last_state_ev_kind), "%s", kind ? kind : "");
}

static void test_v016_nala_events_and_lsp_tools(void) {
    ASSERT_TRUE(PI_VERSION != NULL && PI_VERSION[0] != '\0', "PI_VERSION is set");

    /* 1. JSON serializers for RPC / AG-UI live state parity */
    char dir[] = "/tmp/pi_v016_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL, "mkdtemp for v0.1.6 test");
    char sub[] = "/tmp/pi_v016_wt_XXXXXX";
    ASSERT_TRUE(mkdtemp(sub) != NULL, "mkdtemp for v0.1.6 worktree");
    char cfile[512];
    snprintf(cfile, sizeof(cfile), "%s/sample.c", dir);
    FILE *fp = fopen(cfile, "w");
    ASSERT_TRUE(fp != NULL, "create sample.c for LSP symbol tests");
    if (fp) {
        fputs(
            "int magic_compute(int x) {\n"
            "    return x * 2;\n"
            "}\n"
            "int main_caller(void) {\n"
            "    return magic_compute(21);\n"
            "}\n",
            fp
        );
        fclose(fp);
    }

    PiModelInfo custom_m;
    char merr[128];
    const PiModelInfo *m = pi_resolve_model("openai", "gpt-4o-mini", "test-key", NULL, &custom_m, merr, sizeof(merr));
    ASSERT_TRUE(m != NULL, "resolved model for v0.1.6 test");
    if (m) {
        PiAgent ag;
        pi_agent_init(&ag, dir, m, "test-key", PI_THINK_OFF, false, false);
        pi_goal_start(&ag.goal, "Ship v0.1.6");
        bool gerr = false;
        char *gr = pi_goal_exec_tool(&ag.goal, "goal_update", "{\"action\":\"add\",\"text\":\"Add LSP tools\"}", &gerr);
        free(gr);
        pi_session_checkpoint_set_build_cwd(&ag.session, dir, "built");

        char *cj = pi_session_checkpoint_to_json(&ag.session);
        JsonVal *jv = json_parse(cj, NULL, 0);
        ASSERT_TRUE(jv != NULL, "checkpoint_to_json returns valid JSON");
        ASSERT_STREQ(json_get_str(jv, "artifact_status", ""), "built", "checkpoint JSON includes artifact_status");
        json_free(jv);
        free(cj);

        char *wj = pi_agent_workspace_json(&ag);
        jv = json_parse(wj, NULL, 0);
        ASSERT_TRUE(jv != NULL, "workspace_json returns valid JSON");
        ASSERT_STREQ(json_get_str(jv, "cwd", ""), dir, "workspace JSON includes cwd");
        json_free(jv);
        free(wj);

        char *sj = pi_agent_steps_json(&ag);
        jv = json_parse(sj, NULL, 0);
        ASSERT_TRUE(jv != NULL, "steps_json returns valid JSON");
        ASSERT_TRUE(json_get_num(jv, "total", 0) == 1 && json_get_bool(jv, "active", false),
                    "steps JSON reports active goal checklist");
        json_free(jv);
        free(sj);

        char *bj = pi_agent_bg_jobs_json();
        jv = json_parse(bj, NULL, 0);
        ASSERT_TRUE(jv != NULL && json_obj_get(jv, "jobs") != NULL, "bg_jobs_json returns valid JSON");
        json_free(jv);
        free(bj);

        /* Verify on_state_event fires workspace_changed on pi_agent_set_cwd */
        g_state_ev_count = 0;
        g_last_state_ev_kind[0] = '\0';
        PiAgentEvents ev = { .on_state_event = test_on_state_event, .userdata = NULL };
        ag.active_events = &ev;
        ASSERT_TRUE(pi_agent_set_cwd(&ag, sub, NULL, 0), "set_cwd to sub");
        ASSERT_TRUE(g_state_ev_count >= 1, "on_state_event fired on set_cwd");
        ASSERT_STREQ(g_last_state_ev_kind, "workspace_changed", "event kind is workspace_changed");
        ASSERT_TRUE(pi_agent_set_cwd(&ag, dir, NULL, 0), "set_cwd back to dir");
        ag.active_events = NULL;

        /* 2. First-class LSP tools: lsp_definition, lsp_references, lsp_diagnostics */
        bool is_err = false;
        char *def_out = pi_agent_exec_tool(&ag, "lsp_definition", "{\"symbol\":\"magic_compute\"}", &is_err);
        ASSERT_TRUE(!is_err && def_out && strstr(def_out, "sample.c:1:") != NULL,
                    "lsp_definition locates magic_compute definition");
        free(def_out);

        is_err = false;
        char *ref_out = pi_agent_exec_tool(&ag, "lsp_references", "{\"symbol\":\"magic_compute\"}", &is_err);
        ASSERT_TRUE(!is_err && ref_out && strstr(ref_out, "sample.c:1:") != NULL &&
                    strstr(ref_out, "sample.c:5:") != NULL,
                    "lsp_references finds definition and caller");
        free(ref_out);

        is_err = false;
        char *diag_out = pi_agent_exec_tool(&ag, "lsp_diagnostics", "{\"path\":\"sample.c\"}", &is_err);
        ASSERT_TRUE(!is_err && diag_out != NULL && diag_out[0] != '\0',
                    "lsp_diagnostics returns cleanly with or without LSP server");
        free(diag_out);

        pi_agent_free(&ag);
    }

    /* 3. TUI labels & summaries for new LSP tools */
    ASSERT_STREQ(pi_tui_tool_label("lsp_diagnostics"), "Diagnostics", "label lsp_diagnostics");
    ASSERT_STREQ(pi_tui_tool_label("lsp_definition"), "Definition", "label lsp_definition");
    ASSERT_STREQ(pi_tui_tool_label("lsp_references"), "References", "label lsp_references");
    char sbuf[160];
    pi_tui_format_tool_summary("lsp_definition", "{\"symbol\":\"foo\",\"path\":\"a.rs\"}", sbuf, sizeof(sbuf));
    ASSERT_STREQ(sbuf, "foo in a.rs", "summary lsp_definition");
    pi_tui_format_tool_summary("lsp_diagnostics", "{}", sbuf, sizeof(sbuf));
    ASSERT_STREQ(sbuf, "git changed files", "summary lsp_diagnostics default");

    char rm_cmd[640];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\" \"%s\"", dir, sub);
    (void)system(rm_cmd);
}

static const char *test_v017_get_cwd(void *ud) {
    return (const char *)ud;
}

static void test_v017_multimodal_tools_and_extensions(void) {
    ASSERT_TRUE(PI_VERSION != NULL && PI_VERSION[0] != '\0', "PI_VERSION is set");

    /* 1. Standard Base64 decode round-trip + invalid input checks */
    const uint8_t sample_bytes[] = { 0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0xFF };
    char *enc = pi_base64_encode(sample_bytes, sizeof(sample_bytes));
    ASSERT_TRUE(enc != NULL && enc[0] != '\0', "base64 encode non-empty");
    size_t dlen = 0;
    uint8_t *dec = pi_base64_decode(enc, &dlen);
    ASSERT_TRUE(dec != NULL && dlen == sizeof(sample_bytes) && memcmp(dec, sample_bytes, dlen) == 0,
                "base64 decode round-trip matches bytes");
    free(dec);
    free(enc);

    /* Tolerate whitespace in base64 input */
    size_t wlen = 0;
    uint8_t *wdec = pi_base64_decode("a GVs\nbG8=", &wlen);
    ASSERT_TRUE(wdec != NULL && wlen == 5 && memcmp(wdec, "hello", 5) == 0,
                "base64 decode strips whitespace");
    free(wdec);
    ASSERT_TRUE(pi_base64_decode("!!!invalid!!!", &wlen) == NULL, "base64 decode rejects invalid chars");
    ASSERT_TRUE(pi_base64_decode("", &wlen) == NULL, "base64 decode rejects empty string");

    /* 2. pi_tool_save_image_b64 + pi_tool_attach_result_images + 4 vision wire formats */
    const char *kTinyPngB64 =
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==";
    char saved_img[1024];
    ASSERT_TRUE(pi_tool_save_image_b64("image/png", kTinyPngB64, saved_img, sizeof(saved_img)),
                "pi_tool_save_image_b64 writes PNG temp file");
    ASSERT_TRUE(strstr(saved_img, "/tmp/pi_tool_img_") != NULL && pi_file_exists(saved_img),
                "saved tool image exists on disk");
    size_t rlen = 0;
    char *rbytes = pi_read_file(saved_img, &rlen);
    ASSERT_TRUE(rbytes != NULL && rlen > 16 && (unsigned char)rbytes[0] == 0x89 &&
                rbytes[1] == 'P' && rbytes[2] == 'N' && rbytes[3] == 'G',
                "saved tool image has valid PNG header");
    free(rbytes);

    PiMessage tmsg;
    pi_msg_init(&tmsg, PI_ROLE_TOOL);
    StrBuf marker;
    sb_init(&marker);
    sb_printf(&marker, "screenshot ok\n[pi-image:image/png:%s]\n[pi-image:image/png:%s]", saved_img, saved_img);
    pi_msg_add_tool_result(&tmsg, "call_vis_1", "capture", marker.data, false);
    size_t n_att = pi_tool_attach_result_images("/tmp", marker.data, &tmsg, 4);
    sb_free(&marker);
    ASSERT_TRUE(n_att == 1, "pi_tool_attach_result_images attaches 1 deduplicated image");
    ASSERT_TRUE(tmsg.block_count == 2 && tmsg.blocks[1].type == PI_BLOCK_IMAGE,
                "PI_ROLE_TOOL message holds attached PI_BLOCK_IMAGE");

    PiMessage msgs[2];
    pi_msg_init(&msgs[0], PI_ROLE_ASSISTANT);
    pi_msg_add_tool_call(&msgs[0], "call_vis_1", "capture", "{}");
    msgs[1] = tmsg;

    StrBuf req;
    sb_init(&req);
    PiModelInfo ant = { "anthropic", "claude-sonnet-4-5", NULL, PI_WIRE_ANTHROPIC, 200000, 16384, true, 0, 0, "https://api.anthropic.com" };
    pi_build_request_json(&ant, "sys", msgs, 2, NULL, 0, PI_THINK_OFF, &req);
    ASSERT_TRUE(strstr(req.data, "\"type\":\"tool_result\"") != NULL &&
                strstr(req.data, "\"type\":\"image\"") != NULL &&
                strstr(req.data, "\"media_type\":\"image/png\"") != NULL,
                "Anthropic request carries tool_result and base64 image");

    sb_reset(&req);
    PiModelInfo oai = { "openai", "gpt-4o", NULL, PI_WIRE_OPENAI, 128000, 16384, false, 0, 0, "https://api.openai.com/v1" };
    pi_build_request_json(&oai, "sys", msgs, 2, NULL, 0, PI_THINK_OFF, &req);
    ASSERT_TRUE(strstr(req.data, "\"role\":\"tool\"") != NULL &&
                strstr(req.data, "\"role\":\"user\"") != NULL &&
                strstr(req.data, "\"type\":\"image_url\"") != NULL &&
                strstr(req.data, "data:image/png;base64,") != NULL,
                "OpenAI Chat emits follow-up user image_url message after tool result");

    sb_reset(&req);
    PiModelInfo oair = { "openai-codex", "gpt-5.3-codex", NULL, PI_WIRE_OPENAI_RESPONSES, 200000, 16384, true, 0, 0, "https://chatgpt.com/backend-api/codex" };
    pi_build_request_json(&oair, "sys", msgs, 2, NULL, 0, PI_THINK_OFF, &req);
    ASSERT_TRUE(strstr(req.data, "\"type\":\"function_call_output\"") != NULL &&
                strstr(req.data, "\"type\":\"input_image\"") != NULL &&
                strstr(req.data, "data:image/png;base64,") != NULL,
                "OpenAI Responses emits follow-up user input_image item after function_call_output");

    sb_reset(&req);
    PiModelInfo gem = { "google", "gemini-2.5-flash", NULL, PI_WIRE_GOOGLE, 1000000, 65536, true, 0, 0, "https://generativelanguage.googleapis.com" };
    pi_build_request_json(&gem, "sys", msgs, 2, NULL, 0, PI_THINK_OFF, &req);
    ASSERT_TRUE(strstr(req.data, "\"functionResponse\"") != NULL &&
                strstr(req.data, "\"inlineData\"") != NULL &&
                strstr(req.data, "\"mimeType\":\"image/png\"") != NULL,
                "Google Gemini emits functionResponse and inlineData image");

    sb_free(&req);
    pi_msg_free(&msgs[0]);
    pi_msg_free(&msgs[1]);
    unlink(saved_img);

    /* 3. JS extension returning image content block */
    char dir[] = "/tmp/pi_v017_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL, "mkdtemp for v0.1.7 test");
    char img_ext_path[512];
    snprintf(img_ext_path, sizeof(img_ext_path), "%s/img_ext.js", dir);
    FILE *ef = fopen(img_ext_path, "w");
    ASSERT_TRUE(ef != NULL, "create temp JS image extension");
    if (ef) {
        fprintf(ef,
            "export default function(pi) {\n"
            "  pi.registerTool({\n"
            "    name: 'snap_b64',\n"
            "    description: 'Return image',\n"
            "    parameters: { type: 'object', properties: {} },\n"
            "    execute() {\n"
            "      return { content: [{ type: 'text', text: 'captured' }, { type: 'image', data: '%s', mimeType: 'image/png' }] };\n"
            "    }\n"
            "  });\n"
            "}\n", kTinyPngB64);
        fclose(ef);
    }
    PiJsExtRuntime jrt;
    pi_js_ext_init(&jrt);
    const char *ex1[1] = { img_ext_path };
    pi_js_ext_load_dirs_ex(&jrt, dir, ex1, 1, true);
    ASSERT_TRUE(pi_js_ext_has_tool(&jrt, "snap_b64"), "img_ext registers snap_b64");
    bool is_err = false;
    char *sres = pi_js_ext_exec_tool(&jrt, "snap_b64", "{}", &is_err);
    ASSERT_TRUE(!is_err && sres && strstr(sres, "captured") != NULL &&
                strstr(sres, "[pi-image:image/png:/tmp/pi_tool_img_") != NULL,
                "JS extension image block converts to [pi-image:...] marker");
    if (sres) {
        const char *mpos = strstr(sres, "[pi-image:image/png:");
        if (mpos) {
            const char *pstart = mpos + strlen("[pi-image:image/png:");
            const char *pend = strchr(pstart, ']');
            if (pend && pend > pstart) {
                char *tmp_p = pi_strndup(pstart, (size_t)(pend - pstart));
                ASSERT_TRUE(pi_file_exists(tmp_p), "JS extension saved temp image exists");
                unlink(tmp_p);
                free(tmp_p);
            }
        }
    }
    free(sres);
    pi_js_ext_free(&jrt);

    /* 4. project_memory.js extension */
    char *repo_cwd = pi_get_cwd();
    char *pm_path = pi_path_join(repo_cwd ? repo_cwd : ".", "examples/extensions/project_memory.js");
    PiJsExtRuntime pm_rt;
    pi_js_ext_init(&pm_rt);
    PiJsExtHost v017_host = { .userdata = dir, .get_cwd = test_v017_get_cwd };
    pi_js_ext_set_host(&pm_rt, &v017_host);
    const char *ex_pm[1] = { pm_path };
    pi_js_ext_load_dirs_ex(&pm_rt, dir, ex_pm, 1, true);
    ASSERT_TRUE(pm_rt.loaded_files == 1 && pi_js_ext_has_tool(&pm_rt, "memory_add") &&
                pi_js_ext_has_tool(&pm_rt, "memory_read") && pi_js_ext_has_tool(&pm_rt, "memory_remove"),
                "project_memory.js loaded with all tools");

    is_err = false;
    char *ma = pi_js_ext_exec_tool(&pm_rt, "memory_add", "{\"note\":\"Always run make test on Noosfera Cloud\"}", &is_err);
    ASSERT_TRUE(!is_err && ma && strstr(ma, "Saved note #1") != NULL, "memory_add persists note");
    free(ma);

    char mem_file[512];
    snprintf(mem_file, sizeof(mem_file), "%s/.pi/memory.md", dir);
    ASSERT_TRUE(pi_file_exists(mem_file), ".pi/memory.md created on disk");

    is_err = false;
    char *mr = pi_js_ext_exec_tool(&pm_rt, "memory_read", "{}", &is_err);
    ASSERT_TRUE(!is_err && mr && strstr(mr, "Noosfera Cloud") != NULL, "memory_read returns saved note");
    free(mr);

    StrBuf ctx_inj;
    sb_init(&ctx_inj);
    pi_js_ext_fire_context(&pm_rt, 1, &ctx_inj);
    ASSERT_TRUE(ctx_inj.data && strstr(ctx_inj.data, "# Project Memory") != NULL &&
                strstr(ctx_inj.data, "Noosfera Cloud") != NULL,
                "project_memory context hook injects saved notes");
    sb_free(&ctx_inj);

    is_err = false;
    char *mdel = pi_js_ext_exec_tool(&pm_rt, "memory_remove", "{\"index\":1}", &is_err);
    ASSERT_TRUE(!is_err && mdel && strstr(mdel, "Removed note") != NULL, "memory_remove deletes note");
    free(mdel);

    is_err = false;
    char *mr2 = pi_js_ext_exec_tool(&pm_rt, "memory_read", "{}", &is_err);
    ASSERT_TRUE(!is_err && mr2 && strstr(mr2, "empty") != NULL, "memory_read reports empty after remove");
    free(mr2);
    pi_js_ext_free(&pm_rt);
    free(pm_path);

    /* 5. visual_check.js extension */
    char shot_path[512];
    snprintf(shot_path, sizeof(shot_path), "%s/shot.png", dir);
    size_t png_len = 0;
    uint8_t *png_raw = pi_base64_decode(kTinyPngB64, &png_len);
    ASSERT_TRUE(png_raw != NULL && pi_write_file(shot_path, (const char *)png_raw, png_len),
                "write temp PNG screenshot for visual_inspect");
    free(png_raw);

    char *vc_path = pi_path_join(repo_cwd ? repo_cwd : ".", "examples/extensions/visual_check.js");
    PiJsExtRuntime vc_rt;
    pi_js_ext_init(&vc_rt);
    pi_js_ext_set_host(&vc_rt, &v017_host);
    const char *ex_vc[1] = { vc_path };
    pi_js_ext_load_dirs_ex(&vc_rt, dir, ex_vc, 1, true);
    ASSERT_TRUE(vc_rt.loaded_files == 1 && pi_js_ext_has_tool(&vc_rt, "visual_capture") &&
                pi_js_ext_has_tool(&vc_rt, "visual_inspect"),
                "visual_check.js loaded with visual_capture and visual_inspect");

    char insp_args[640];
    snprintf(insp_args, sizeof(insp_args), "{\"path\":\"%s\",\"note\":\"header\"}", shot_path);
    is_err = false;
    char *vr = pi_js_ext_exec_tool(&vc_rt, "visual_inspect", insp_args, &is_err);
    ASSERT_TRUE(!is_err && vr && strstr(vr, "[pi-image:image/png:") != NULL,
                "visual_inspect emits multimodal [pi-image:...] marker");

    PiMessage vmsg;
    pi_msg_init(&vmsg, PI_ROLE_TOOL);
    size_t v_att = pi_tool_attach_result_images(dir, vr, &vmsg, 4);
    ASSERT_TRUE(v_att == 1 && vmsg.block_count == 1 && vmsg.blocks[0].type == PI_BLOCK_IMAGE,
                "visual_inspect marker attaches cleanly as PI_BLOCK_IMAGE");
    pi_msg_free(&vmsg);
    free(vr);
    pi_js_ext_free(&vc_rt);
    free(vc_path);
    free(repo_cwd);

    char rm_cmd[640];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\"", dir);
    (void)system(rm_cmd);
}

static bool test_v018_confirm_yes(const char *t, const char *q, void *ud) {
    (void)t; (void)q;
    int *calls = (int *)ud;
    if (calls) (*calls)++;
    return true;
}

static bool test_v018_confirm_no(const char *t, const char *q, void *ud) {
    (void)t; (void)q;
    int *calls = (int *)ud;
    if (calls) (*calls)++;
    return false;
}

static void test_v018_p0_foundations_and_subagent_wrapup(void) {
    ASSERT_TRUE(PI_VERSION != NULL && PI_VERSION[0] != '\0', "PI_VERSION is set");

    /* 1. P0-01: Task metrics JSON + unknown-cost null + export + PI_TELEMETRY=0 */
    char dir[] = "/tmp/pi_v018_a_XXXXXX";
    char dir_b[] = "/tmp/pi_v018_b_XXXXXX";
    char dir_out[] = "/tmp/pi_v018_out_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL && mkdtemp(dir_b) != NULL && mkdtemp(dir_out) != NULL,
                "mkdtemp fixtures for v0.1.8");

    char gcmd[1024];
    snprintf(gcmd, sizeof(gcmd),
        "git -C \"%s\" init -q && git -C \"%s\" config user.email t@t && git -C \"%s\" config user.name t && "
        "echo a > \"%s/f.txt\" && git -C \"%s\" add . && git -C \"%s\" commit -qm init && "
        "git -C \"%s\" init -q && git -C \"%s\" config user.email t@t && git -C \"%s\" config user.name t && "
        "echo b > \"%s/f.txt\" && git -C \"%s\" add . && git -C \"%s\" commit -qm init",
        dir, dir, dir, dir, dir, dir,
        dir_b, dir_b, dir_b, dir_b, dir_b, dir_b);
    ASSERT_TRUE(system(gcmd) == 0, "init temp git repos A and B");

    char b_link[512];
    snprintf(b_link, sizeof(b_link), "%s_link", dir_b);
    unlink(b_link);
    ASSERT_TRUE(symlink(dir_b, b_link) == 0, "create symlink B_link -> B");

    char canon_a[PATH_MAX] = {0}, canon_b[PATH_MAX] = {0};
    (void)pi_context_canonical_path(dir, canon_a, sizeof(canon_a));
    (void)pi_context_canonical_path(dir_b, canon_b, sizeof(canon_b));

    /* Unknown pricing model -> cost_usd:null */
    PiModelInfo free_m = { "local", "unpriced-model", NULL, PI_WIRE_OPENAI, 32000, 4096, false, 0.0, 0.0, "http://127.0.0.1:9999/v1" };
    PiAgent ag;
    pi_agent_init(&ag, dir, &free_m, "dummy-secret", PI_THINK_OFF, false, false);
    char *mj = pi_agent_metrics_json(&ag);
    ASSERT_TRUE(mj != NULL && strstr(mj, "\"cost_usd\":null") != NULL &&
                strstr(mj, "\"model_wait_ms\":") != NULL &&
                strstr(mj, "\"tool_exec_ms\":") != NULL &&
                strstr(mj, "\"build_test_ms\":") != NULL &&
                strstr(mj, "dummy-secret") == NULL,
                "P0-01 metrics JSON reports null unknown cost and excludes secrets");
    JsonVal *mjv = json_parse(mj, NULL, 0);
    ASSERT_TRUE(mjv != NULL, "P0-01 metrics JSON parses cleanly");
    json_free(mjv);
    free(mj);

    char mpath[512];
    snprintf(mpath, sizeof(mpath), "%s/metrics.json", dir_out);
    ASSERT_TRUE(pi_agent_export_metrics(&ag, mpath) && pi_file_exists(mpath), "P0-01 export metrics writes file");

    /* 2. P0-02: Workspace & checkpoint reconciliation */
    char out_note[512];
    snprintf(out_note, sizeof(out_note), "%s/note.md", dir_out);
    StrBuf wnote; sb_init(&wnote);
    ASSERT_TRUE(!pi_agent_reconcile_edit_worktree(&ag, out_note, &wnote),
                "editing loose file outside any git repo never switches workspace");
    sb_free(&wnote);

    /* Confirm = YES -> switches A to canonical B on 2nd edit, does not re-prompt on 3rd */
    int confirm_calls = 0;
    ag.ext.ctx.confirm = test_v018_confirm_yes;
    ag.ext.ctx.host_ctx = &confirm_calls;
    char b_f1[640], b_f2[640];
    snprintf(b_f1, sizeof(b_f1), "%s/f1.txt", b_link);
    snprintf(b_f2, sizeof(b_f2), "%s/f2.txt", b_link);
    ASSERT_TRUE(pi_write_file(b_f1, "1", 1) && pi_write_file(b_f2, "2", 1), "write fixture files in B_link");
    sb_init(&wnote);
    ASSERT_TRUE(!pi_agent_reconcile_edit_worktree(&ag, b_f1, &wnote), "1st edit in B does not prompt yet");
    ASSERT_TRUE(confirm_calls == 0, "no prompt on 1st cross-worktree edit");
    ASSERT_TRUE(pi_agent_reconcile_edit_worktree(&ag, b_f2, &wnote), "2nd edit in B_link switches to canonical B");
    ASSERT_TRUE(confirm_calls == 1, "confirm called once on 2nd edit");
    ASSERT_STREQ(ag.cwd, canon_b, "active cwd canonicalized to B");
    (void)pi_agent_reconcile_edit_worktree(&ag, b_f1, &wnote);
    ASSERT_TRUE(confirm_calls == 1, "no repeat prompt after switching to B");
    sb_free(&wnote);

    /* Confirm = NO -> keeps A and sets worktree_policy=keep_a */
    PiAgent ag_keep;
    pi_agent_init(&ag_keep, dir, &free_m, "dummy", PI_THINK_OFF, false, false);
    int no_calls = 0;
    ag_keep.ext.ctx.confirm = test_v018_confirm_no;
    ag_keep.ext.ctx.host_ctx = &no_calls;
    sb_init(&wnote);
    (void)pi_agent_reconcile_edit_worktree(&ag_keep, b_f1, &wnote);
    ASSERT_TRUE(!pi_agent_reconcile_edit_worktree(&ag_keep, b_f2, &wnote), "Keep A rejects switch");
    ASSERT_TRUE(no_calls == 1 && strcmp(ag_keep.worktree_policy, "keep_a") == 0, "policy locked to keep_a");
    ASSERT_STREQ(ag_keep.cwd, dir, "cwd stays on A");
    sb_free(&wnote);
    pi_agent_free(&ag_keep);

    /* Checkpoint test scope + stale marking */
    pi_session_checkpoint_set_test_ex(&ag.session, canon_b, "cargo test foo", true, "3 passed; 86 filtered out", NULL, NULL);
    pi_session_checkpoint_set_test_meta(&ag.session, "focused", "abc1234", 0, false);
    StrBuf cf; sb_init(&cf);
    ASSERT_TRUE(pi_session_checkpoint_format(&ag.session, &cf) &&
                strstr(cf.data, "[focused]") != NULL &&
                strstr(cf.data, "STALE") == NULL,
                "checkpoint formats focused fresh verification");
    pi_session_checkpoint_mark_test_stale(&ag.session);
    sb_reset(&cf);
    ASSERT_TRUE(pi_session_checkpoint_format(&ag.session, &cf) &&
                strstr(cf.data, "STALE") != NULL,
                "checkpoint marks verification STALE after edits");
    sb_free(&cf);

    /* 3. P0-03: Purpose-based cycle detector & distinct ro_cache keys */
    const char *p_pwd = pi_agent_tool_purpose_class("bash", "{\"command\":\"pwd\"}");
    const char *p_top = pi_agent_tool_purpose_class("bash", "{\"command\":\"git rev-parse --show-toplevel\"}");
    ASSERT_TRUE(p_pwd && p_top && strcmp(p_pwd, "workspace_inspect") == 0 && strcmp(p_top, "workspace_inspect") == 0,
                "pwd and git rev-parse share workspace_inspect purpose");
    char *s_pwd = pi_agent_fuzzy_tool_sig_ex(canon_a, "bash", "{\"command\":\"pwd\"}");
    char *s_top = pi_agent_fuzzy_tool_sig_ex(canon_a, "bash", "{\"command\":\"git rev-parse --show-toplevel\"}");
    ASSERT_TRUE(s_pwd && s_top && strcmp(s_pwd, s_top) != 0,
                "pwd and git rev-parse retain distinct exact cache keys");
    ASSERT_TRUE(pi_agent_tool_purpose_class("bash", "{\"command\":\"cargo test\"}") == NULL,
                "test runner never classified for caching/cycle tracking");

    const char *csigs[4] = { s_pwd, s_top, s_pwd, s_top };
    const char *cpurp[4] = { "workspace_inspect", "workspace_inspect", "workspace_inspect", "workspace_inspect" };
    uint64_t chash_same[4] = { 111, 222, 111, 222 };
    uint64_t chash_diff[4] = { 111, 222, 111, 333 };
    char creason[160] = {0};
    ASSERT_TRUE(pi_agent_detect_cycle_history(csigs, cpurp, chash_same, 4, creason, sizeof(creason)) &&
                strstr(creason, "A->B->A->B") != NULL,
                "P0-03 detects A->B->A->B workspace_inspect cycle");
    ASSERT_TRUE(!pi_agent_detect_cycle_history(csigs, cpurp, chash_diff, 4, creason, sizeof(creason)),
                "P0-03 does not trigger when output hash changes");
    free(s_pwd);
    free(s_top);

    /* 4. P0-04: Runtime capabilities manifest + provider 401 health */
    pi_provider_reset_health();
    char ext_dir[512];
    snprintf(ext_dir, sizeof(ext_dir), "%s/.pi/extensions", canon_b);
    ASSERT_TRUE(pi_mkdir_p(ext_dir), "create .pi/extensions fixture");
    char ext_file[600];
    snprintf(ext_file, sizeof(ext_file), "%s/unloaded_demo.js", ext_dir);
    ASSERT_TRUE(pi_write_file(ext_file, "export default function(){}", 27), "create unloaded extension fixture");

    char *caps = pi_agent_capabilities_json(&ag);
    ASSERT_TRUE(caps != NULL && strstr(caps, "\"unloaded_demo.js\"") != NULL &&
                strstr(caps, "\"status\":\"installed\"") != NULL &&
                strstr(caps, "\"lsp\":[") != NULL,
                "P0-04 unloaded extension reports installed, not ready");
    free(caps);

    pi_provider_record_health("fireworks-ai", 401, "Unauthorized");
    char hr[128] = {0};
    ASSERT_STREQ(pi_provider_health_status("fireworks-ai", hr, sizeof(hr)), "auth_failed",
                 "HTTP 401 recorded as auth_failed");
    pi_provider_reset_health();
    ASSERT_STREQ(pi_provider_health_status("fireworks-ai", hr, sizeof(hr)), "unknown",
                 "provider health resets cleanly");

    /* 5. P0-05: Event-driven background job notifications with cursor */
    uint64_t base_seq = pi_bg_jobs_latest_seq();
    bool jerr = false;
    char *jres = pi_agent_exec_tool(&ag, "bash", "{\"command\":\"echo v018_job_ok\",\"background\":true}", &jerr);
    ASSERT_TRUE(!jerr && jres && strstr(jres, "\"job_id\"") != NULL, "start short background job");
    free(jres);

    PiBgJobEvent evs[16];
    uint64_t latest = base_seq;
    bool got_started = false, got_completed = false;
    uint64_t cur = base_seq;
    for (int tries = 0; tries < 40 && !got_completed; tries++) {
        size_t n = pi_bg_jobs_poll_events(cur, evs, 16, &latest);
        for (size_t k = 0; k < n; k++) {
            if (strcmp(evs[k].kind, "job.started") == 0) got_started = true;
            if (strcmp(evs[k].kind, "job.completed") == 0 && evs[k].exit_code == 0) got_completed = true;
        }
        cur = latest;
        if (!got_completed) (void)poll(NULL, 0, 50);
    }
    ASSERT_TRUE(got_started && got_completed, "P0-05 emitted job.started and job.completed events");
    ASSERT_TRUE(pi_bg_jobs_poll_events(latest, evs, 16, &latest) == 0,
                "P0-05 cursor returns 0 duplicate events");

    char *ej = pi_agent_bg_job_events_json(base_seq);
    ASSERT_TRUE(ej != NULL && strstr(ej, "job.completed") != NULL, "P0-05 bg_job_events_json valid");
    free(ej);

    /* PI_TELEMETRY=0 disables recording */
    setenv("PI_TELEMETRY", "0", 1);
    PiAgent ag_notel;
    pi_agent_init(&ag_notel, dir, &free_m, "dummy", PI_THINK_OFF, false, false);
    ASSERT_TRUE(!ag_notel.metrics.enabled, "PI_TELEMETRY=0 disables metrics recording");
    pi_agent_free(&ag_notel);
    unsetenv("PI_TELEMETRY");

    pi_agent_free(&ag);

    unlink(b_link);
    char rm_cmd[1024];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\" \"%s\" \"%s\"", dir, dir_b, dir_out);
    (void)system(rm_cmd);
}

static void test_v019_salvage_worktree_coalesce_preload_and_modular(void) {
    ASSERT_TRUE(PI_VERSION != NULL && PI_VERSION[0] != '\0', "PI_VERSION is set");

    char dir_a[] = "/tmp/pi_v019_a_XXXXXX";
    char dir_b[] = "/tmp/pi_v019_b_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir_a) != NULL && mkdtemp(dir_b) != NULL, "mkdtemp for v0.1.9");
    char gcmd[1024];
    snprintf(gcmd, sizeof(gcmd),
        "git -C \"%s\" init -q && git -C \"%s\" config user.email t@t && git -C \"%s\" config user.name t && "
        "echo a > \"%s/a.txt\" && git -C \"%s\" add . && git -C \"%s\" commit -qm init && "
        "git -C \"%s\" init -q && git -C \"%s\" config user.email t@t && git -C \"%s\" config user.name t && "
        "echo b > \"%s/b.txt\" && git -C \"%s\" add . && git -C \"%s\" commit -qm init",
        dir_a, dir_a, dir_a, dir_a, dir_a, dir_a,
        dir_b, dir_b, dir_b, dir_b, dir_b, dir_b);
    ASSERT_TRUE(system(gcmd) == 0, "init temp repos A and B for v0.1.9");

    char canon_b[PATH_MAX] = {0};
    (void)pi_context_canonical_path(dir_b, canon_b, sizeof(canon_b));

    PiModelInfo free_m = { "local", "unpriced-model", NULL, PI_WIRE_OPENAI, 32000, 4096, false, 0.0, 0.0, "http://127.0.0.1:9999/v1" };
    PiAgent ag;
    pi_agent_init(&ag, dir_a, &free_m, "dummy", PI_THINK_OFF, false, false);

    /* 1. P0-01: Subagent salvage formatter */
    pi_session_checkpoint_record_file(&ag.session, "crates/changes.rs");
    PiMessage am;
    pi_msg_init(&am, PI_ROLE_ASSISTANT);
    pi_msg_add_text(&am, "Updated Changes inspector layout");
    pi_msg_add_tool_call(&am, "tc1", "write", "{\"path\":\"crates/changes.rs\"}");
    (void)pi_session_push_mem_msg(&ag.session, &am);
    pi_msg_free(&am);
    char *salv = pi_agent_format_salvage(&ag, "timed_out", 4321);
    ASSERT_TRUE(salv != NULL &&
                strstr(salv, "files_written=[crates/changes.rs]") != NULL &&
                strstr(salv, "last_tools=[write]") != NULL &&
                strstr(salv, "elapsed_ms=4321") != NULL &&
                strstr(salv, "Updated Changes inspector layout") != NULL,
                "P0-01 salvage summary captures written files, tools, elapsed, and snippet");
    free(salv);

    /* 2. P0-02: Worktree policy (auto vs sticky) and effective_cwd inheritance */
    ASSERT_TRUE(pi_agent_set_worktree_policy(&ag, "sticky"), "set sticky policy");
    char b_f1[640], b_f2[640];
    snprintf(b_f1, sizeof(b_f1), "%s/f1.rs", dir_b);
    snprintf(b_f2, sizeof(b_f2), "%s/f2.rs", dir_b);
    ASSERT_TRUE(pi_write_file(b_f1, "1", 1) && pi_write_file(b_f2, "2", 1), "write fixture files in B");
    StrBuf wn; sb_init(&wn);
    (void)pi_agent_reconcile_edit_worktree(&ag, b_f1, &wn);
    ASSERT_TRUE(!pi_agent_reconcile_edit_worktree(&ag, b_f2, &wn), "sticky policy blocks switch to B");
    sb_free(&wn);

    ASSERT_TRUE(pi_agent_set_worktree_policy(&ag, "auto"), "set auto policy");
    ag.ext.ctx.confirm = NULL;
    sb_init(&wn);
    (void)pi_agent_reconcile_edit_worktree(&ag, b_f1, &wn);
    ASSERT_TRUE(pi_agent_reconcile_edit_worktree(&ag, b_f2, &wn), "auto policy switches to canonical B without confirm");
    sb_free(&wn);
    ASSERT_STREQ(pi_agent_effective_cwd(&ag), canon_b, "effective_cwd inherits canonical B");
    ASSERT_TRUE(ag.system_prompt && strstr(ag.system_prompt, canon_b) != NULL,
                "system_prompt Git Workspace reflects switched B");

    /* 3. P0-03: Zero duplicate [job.completed] for synchronous foreground bash + burst coalescing */
    uint64_t seq0 = pi_bg_jobs_latest_seq();
    bool ferr = false;
    char *fres = pi_agent_exec_tool(&ag, "bash", "{\"command\":\"echo fg_ok\",\"keep_alive_on_timeout\":true}", &ferr);
    ASSERT_TRUE(!ferr && fres && strstr(fres, "fg_ok") != NULL, "sync keep_alive foreground bash succeeds");
    free(fres);
    PiBgJobEvent evs[8];
    uint64_t seq1 = seq0;
    ASSERT_TRUE(pi_bg_jobs_poll_events(seq0, evs, 8, &seq1) == 0,
                "P0-03 foreground command emits zero duplicate job events");

    PiBgJobEvent synth[2];
    memset(synth, 0, sizeof(synth));
    snprintf(synth[0].kind, sizeof(synth[0].kind), "job.completed");
    snprintf(synth[0].job_id, sizeof(synth[0].job_id), "bg_10");
    snprintf(synth[0].workspace, sizeof(synth[0].workspace), "/tmp/w");
    snprintf(synth[0].log_path, sizeof(synth[0].log_path), "/tmp/10.log");
    synth[0].exit_code = 0;
    snprintf(synth[1].kind, sizeof(synth[1].kind), "job.completed");
    snprintf(synth[1].job_id, sizeof(synth[1].job_id), "bg_11");
    snprintf(synth[1].workspace, sizeof(synth[1].workspace), "/tmp/w");
    snprintf(synth[1].log_path, sizeof(synth[1].log_path), "/tmp/11.log");
    synth[1].exit_code = 0;
    char *coal = pi_agent_format_coalesced_job_events(synth, 2);
    ASSERT_TRUE(coal != NULL &&
                strstr(coal, "[jobs.completed (2)]") != NULL &&
                strstr(coal, "bg_10") != NULL &&
                strstr(coal, "bg_11") != NULL,
                "P0-03 coalesces burst terminal events into one notification");
    free(coal);

    /* 4. P0-04: Pre-flight preload_files and context_symbols */
    char rs_path[640];
    snprintf(rs_path, sizeof(rs_path), "%s/sample.rs", canon_b);
    ASSERT_TRUE(pi_write_file(rs_path, "pub enum BlockKind {\n    Prose,\n    Code,\n}\n", 42),
                "write sample.rs fixture");
    char *pf = pi_subagent_build_preflight_context(
        &ag,
        canon_b,
        "{\"preload_files\":[{\"path\":\"sample.rs\",\"offset\":1,\"limit\":4}],\"context_symbols\":[\"BlockKind\"]}"
    );
    ASSERT_TRUE(pf != NULL &&
                strstr(pf, "<preload path=\"sample.rs\"") != NULL &&
                strstr(pf, "BlockKind") != NULL &&
                strstr(pf, "<symbol name=\"BlockKind\">") != NULL,
                "P0-04 preflight context injects preload_files and context_symbols");
    free(pf);

    /* 5. Modular opt-in extensions (--lean / --enable-ext / --disable-ext) */
    pi_ext_configure_filter(true, NULL, NULL);
    ASSERT_TRUE(pi_ext_is_lean_mode() &&
                !pi_ext_should_load("swarm") &&
                !pi_ext_should_load("board") &&
                pi_ext_should_load("lsp"),
                "lean mode disables swarm and board while keeping lsp");
    char *lcaps = pi_agent_capabilities_json(&ag);
    ASSERT_TRUE(lcaps != NULL && strstr(lcaps, "\"lean_mode\":true") != NULL &&
                strstr(lcaps, "\"c_extensions\":[") != NULL,
                "capabilities manifest reports lean_mode and c_extensions");
    free(lcaps);

    pi_ext_configure_filter(true, "swarm", NULL);
    ASSERT_TRUE(pi_ext_should_load("swarm") && !pi_ext_should_load("board"),
                "enable-ext overrides lean mode selectively for swarm");
    pi_ext_configure_filter(false, NULL, NULL);
    ASSERT_TRUE(pi_ext_should_load("swarm") && pi_ext_should_load("board"),
                "default mode keeps swarm and board enabled");

    pi_agent_free(&ag);
    char rm_cmd[1024];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\" \"%s\"", dir_a, dir_b);
    (void)system(rm_cmd);
}

static void test_v020_multimodal_read_oauth_heredoc_verify_and_visual_eval(void) {
    ASSERT_TRUE(PI_VERSION[0] != '\0', "PI_VERSION is non-empty");

    char dir[] = "/tmp/pi_v020_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL, "mkdtemp for v0.2.0");

    /* 1. P0-01: read supports PNG/JPEG/WebP/GIF multimodal images and still rejects non-image binaries */
    const char *kTinyPngB64 =
        "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAADUlEQVR42mP8z8BQDwAEhQGAhKmMIQAAAABJRU5ErkJggg==";
    size_t png_len = 0;
    uint8_t *png_raw = pi_base64_decode(kTinyPngB64, &png_len);
    char png_path[512];
    snprintf(png_path, sizeof(png_path), "%s/shot.png", dir);
    ASSERT_TRUE(png_raw != NULL && pi_write_file(png_path, (const char *)png_raw, png_len), "write shot.png");
    free(png_raw);

    char bin_path[512];
    snprintf(bin_path, sizeof(bin_path), "%s/blob.bin", dir);
    const char elf_hdr[8] = { 0x7f, 'E', 'L', 'F', 0, 0, 0, 0 };
    ASSERT_TRUE(pi_write_file(bin_path, elf_hdr, sizeof(elf_hdr)), "write blob.bin");

    bool err = false;
    char *rimg = pi_tool_read(dir, "{\"path\":\"shot.png\"}", &err);
    ASSERT_TRUE(!err && rimg && strstr(rimg, "image/png") != NULL &&
                strstr(rimg, "1x1") != NULL &&
                strstr(rimg, "[pi-image:image/png:") != NULL,
                "P0-01 read returns multimodal image marker and dimensions for PNG");
    PiMessage imsg;
    pi_msg_init(&imsg, PI_ROLE_TOOL);
    size_t n_att = pi_tool_attach_result_images(dir, rimg, &imsg, 4);
    ASSERT_TRUE(n_att == 1 && imsg.block_count == 1 && imsg.blocks[0].type == PI_BLOCK_IMAGE,
                "P0-01 read PNG marker attaches cleanly as PI_BLOCK_IMAGE");
    pi_msg_free(&imsg);
    free(rimg);

    err = false;
    char *rbin = pi_tool_read(dir, "{\"path\":\"blob.bin\"}", &err);
    ASSERT_TRUE(err && rbin && strstr(rbin, "binary file detected") != NULL,
                "P0-01 read still rejects non-image ELF binary");
    free(rbin);

    /* 2. P0-02: Single-flight OAuth refresh across 4 concurrent forked processes */
    {
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_TRUE(srv >= 0, "create mock OAuth socket");
        int one = 1;
        (void)setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ASSERT_TRUE(bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(srv, 16) == 0,
                    "bind/listen mock OAuth server");
        socklen_t alen = sizeof(addr);
        ASSERT_TRUE(getsockname(srv, (struct sockaddr *)&addr, &alen) == 0, "getsockname mock OAuth server");
        int port = (int)ntohs(addr.sin_port);
        int fl = fcntl(srv, F_GETFL, 0);
        (void)fcntl(srv, F_SETFL, fl | O_NONBLOCK);

        char adir[512];
        snprintf(adir, sizeof(adir), "%s/agent", dir);
        ASSERT_TRUE(pi_mkdir_p(adir), "mkdir temp agent dir");
        char *prev_adir = getenv("PI_CODING_AGENT_DIR") ? pi_strdup(getenv("PI_CODING_AGENT_DIR")) : NULL;
        char *prev_url = getenv("PI_OAUTH_TOKEN_URL") ? pi_strdup(getenv("PI_OAUTH_TOKEN_URL")) : NULL;
        char *prev_base = getenv("PI_BASE_URL") ? pi_strdup(getenv("PI_BASE_URL")) : NULL;
        pi_settings_set_agent_dir(adir);
        char url_buf[128];
        snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%d/oauth/token", port);
        setenv("PI_OAUTH_TOKEN_URL", url_buf, 1);

        ASSERT_TRUE(pi_auth_set_oauth("anthropic", "expired_tok", "ref_v1", 1000, NULL, NULL),
                    "seed expired anthropic OAuth token");

        pid_t kids[4];
        for (int k = 0; k < 4; k++) {
            pid_t pid = fork();
            if (pid == 0) {
                PiCredential c;
                memset(&c, 0, sizeof(c));
                c.type = PI_CRED_OAUTH;
                c.token = pi_strdup("expired_tok");
                c.refresh_token = pi_strdup("ref_v1");
                c.expires_ms = 1000;
                StrBuf ebuf; sb_init(&ebuf);
                bool ok = pi_oauth_ensure_fresh("anthropic", &c, &ebuf);
                bool good = ok && c.token && strcmp(c.token, "fresh_tok_v2") == 0;
                sb_free(&ebuf);
                pi_cred_free(&c);
                _exit(good ? 0 : 1);
            }
            kids[k] = pid;
        }

        int hit_count = 0;
        int reaped = 0;
        int all_ok = 1;
        int64_t end_ms = pi_now_ms() + 8000;
        while (reaped < 4 && pi_now_ms() < end_ms) {
            struct pollfd pfd = { .fd = srv, .events = POLLIN, .revents = 0 };
            (void)poll(&pfd, 1, 20);
            if (pfd.revents & POLLIN) {
                int cfd = accept(srv, NULL, NULL);
                if (cfd >= 0) {
                    char req[2048];
                    ssize_t rn = read(cfd, req, sizeof(req) - 1);
                    (void)rn;
                    hit_count++;
                    /* Small delay so sibling processes contend on the single-flight lock. */
                    (void)poll(NULL, 0, 80);
                    const char *body = "{\"access_token\":\"fresh_tok_v2\",\"refresh_token\":\"ref_v2\",\"expires_in\":3600}";
                    char resp[512];
                    snprintf(resp, sizeof(resp),
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                        strlen(body), body);
                    ssize_t wn = write(cfd, resp, strlen(resp));
                    (void)wn;
                    close(cfd);
                }
            }
            for (int k = 0; k < 4; k++) {
                if (kids[k] > 0) {
                    int wst = 0;
                    if (waitpid(kids[k], &wst, WNOHANG) == kids[k]) {
                        if (!(WIFEXITED(wst) && WEXITSTATUS(wst) == 0)) all_ok = 0;
                        kids[k] = -1;
                        reaped++;
                    }
                }
            }
        }
        for (int k = 0; k < 4; k++) {
            if (kids[k] > 0) {
                kill(kids[k], SIGKILL);
                waitpid(kids[k], NULL, 0);
                all_ok = 0;
            }
        }
        close(srv);
        if (prev_url) { setenv("PI_OAUTH_TOKEN_URL", prev_url, 1); free(prev_url); }
        else unsetenv("PI_OAUTH_TOKEN_URL");
        if (prev_base) { setenv("PI_BASE_URL", prev_base, 1); free(prev_base); }
        else unsetenv("PI_BASE_URL");
        pi_settings_set_agent_dir(prev_adir);
        free(prev_adir);

        ASSERT_TRUE(reaped == 4 && all_ok == 1, "P0-02 all 4 concurrent OAuth workers succeeded");
        ASSERT_TRUE(hit_count == 1, "P0-02 single-flight OAuth lock issued exactly 1 refresh request");
    }

    /* 3. P0-03: Heredoc without trailing newline in wrapped bash */
    err = false;
    char *hd1 = pi_tool_bash_ex(dir, "{\"command\":\"cat <<'EOF'\\nhello_heredoc\\nEOF\",\"keep_alive_on_timeout\":true}", NULL, NULL, &err);
    ASSERT_TRUE(!err && hd1 && strstr(hd1, "hello_heredoc") != NULL,
                "P0-03 bash heredoc without trailing newline succeeds");
    free(hd1);

    /* 4. P0-04: Synchronous foreground heavy bash emits zero job events */
    uint64_t seq0 = pi_bg_jobs_latest_seq();
    err = false;
    char *sync_heavy = pi_tool_bash_ex(dir, "{\"command\":\"echo cargo test ok\"}", NULL, NULL, &err);
    ASSERT_TRUE(!err && sync_heavy && strstr(sync_heavy, "cargo test ok") != NULL,
                "P0-04 sync heavy-looking bash finishes inline");
    free(sync_heavy);
    PiBgJobEvent evs[8];
    uint64_t seq1 = seq0;
    ASSERT_TRUE(pi_bg_jobs_poll_events(seq0, evs, 8, &seq1) == 0,
                "P0-04 sync foreground bash emits 0 synthetic job events");

    /* 5. P1-01: pi_subagent_run_verify_cmd + edit/subagent schemas expose auto_diagnostics & verify_cmd */
    StrBuf vb; sb_init(&vb);
    ASSERT_TRUE(pi_subagent_run_verify_cmd(dir, "echo verify_pass", &vb) && strstr(vb.data, "verify_pass") != NULL,
                "P1-01 verify_cmd returns true on exit 0");
    sb_reset(&vb);
    ASSERT_TRUE(!pi_subagent_run_verify_cmd(dir, "echo verify_fail && exit 1", &vb),
                "P1-01 verify_cmd returns false on non-zero exit");
    sb_free(&vb);

    size_t tdef_n = 0;
    PiToolDef *tdefs = pi_tools_build_defs(NULL, &tdef_n);
    bool edit_has_diag = false, sub_has_verify = false;
    for (size_t i = 0; i < tdef_n; i++) {
        if (strcmp(tdefs[i].name, "edit") == 0 && strstr(tdefs[i].parameters_json_schema, "auto_diagnostics") != NULL) edit_has_diag = true;
        if (strcmp(tdefs[i].name, "subagent") == 0 && strstr(tdefs[i].parameters_json_schema, "verify_cmd") != NULL) sub_has_verify = true;
    }
    pi_tools_free_defs(tdefs);
    ASSERT_TRUE(edit_has_diag && sub_has_verify, "P1-01 edit/subagent schemas expose auto_diagnostics and verify_cmd");

    /* 6. P1-02: visual_eval compares before/after images + assertions in one multimodal call */
    char after_path[512];
    snprintf(after_path, sizeof(after_path), "%s/after.png", dir);
    png_raw = pi_base64_decode(kTinyPngB64, &png_len);
    ASSERT_TRUE(png_raw != NULL && pi_write_file(after_path, (const char *)png_raw, png_len), "write after.png");
    free(png_raw);

    char *repo_cwd = pi_get_cwd();
    char *vc_path = pi_path_join(repo_cwd ? repo_cwd : ".", "examples/extensions/visual_check.js");
    PiJsExtRuntime vc_rt;
    pi_js_ext_init(&vc_rt);
    PiJsExtHost h = { .userdata = dir, .get_cwd = test_v017_get_cwd };
    pi_js_ext_set_host(&vc_rt, &h);
    const char *ex[1] = { vc_path };
    pi_js_ext_load_dirs_ex(&vc_rt, dir, ex, 1, true);
    ASSERT_TRUE(pi_js_ext_has_tool(&vc_rt, "visual_eval"), "P1-02 visual_eval registered");
    err = false;
    char *ve = pi_js_ext_exec_tool(&vc_rt, "visual_eval",
        "{\"before\":\"shot.png\",\"after\":\"after.png\",\"assertions\":[\"zero overflow\",\"dark mode contrast\"]}",
        &err);
    ASSERT_TRUE(!err && ve && strstr(ve, "2 image(s) attached") != NULL &&
                strstr(ve, "zero overflow") != NULL,
                "P1-02 visual_eval returns structured summary and checklist");
    PiMessage vmsg;
    pi_msg_init(&vmsg, PI_ROLE_TOOL);
    size_t v_att = pi_tool_attach_result_images(dir, ve, &vmsg, 4);
    ASSERT_TRUE(v_att == 2 && vmsg.block_count == 2,
                "P1-02 visual_eval attaches both before and after PI_BLOCK_IMAGE blocks");
    pi_msg_free(&vmsg);
    free(ve);
    pi_js_ext_free(&vc_rt);
    free(vc_path);
    free(repo_cwd);

    char rm_cmd[640];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\"", dir);
    (void)system(rm_cmd);
}

static void test_v021_oauth_backoff_lsp_batch_verify_and_crop(void) {
    ASSERT_STREQ(PI_VERSION, "0.2.1", "PI_VERSION bumped to 0.2.1");

    char dir[] = "/tmp/pi_v021_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL, "mkdtemp for v0.2.1");

    /* 1. P0-01: OAuth seconds-to-ms normalization, 429 disk backoff, zero stampede, non-expired fallback */
    {
        int srv = socket(AF_INET, SOCK_STREAM, 0);
        ASSERT_TRUE(srv >= 0, "v021 mock OAuth socket");
        int one = 1;
        (void)setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        ASSERT_TRUE(bind(srv, (struct sockaddr *)&addr, sizeof(addr)) == 0 && listen(srv, 16) == 0,
                    "v021 bind/listen mock OAuth server");
        socklen_t alen = sizeof(addr);
        ASSERT_TRUE(getsockname(srv, (struct sockaddr *)&addr, &alen) == 0, "v021 getsockname");
        int port = (int)ntohs(addr.sin_port);
        int fl = fcntl(srv, F_GETFL, 0);
        (void)fcntl(srv, F_SETFL, fl | O_NONBLOCK);

        char adir[512];
        snprintf(adir, sizeof(adir), "%s/agent", dir);
        ASSERT_TRUE(pi_mkdir_p(adir), "v021 mkdir agent dir");
        char *prev_adir = getenv("PI_CODING_AGENT_DIR") ? pi_strdup(getenv("PI_CODING_AGENT_DIR")) : NULL;
        char *prev_url = getenv("PI_OAUTH_TOKEN_URL") ? pi_strdup(getenv("PI_OAUTH_TOKEN_URL")) : NULL;
        char *prev_bo = getenv("PI_OAUTH_429_BACKOFF_MS") ? pi_strdup(getenv("PI_OAUTH_429_BACKOFF_MS")) : NULL;
        pi_settings_set_agent_dir(adir);
        char url_buf[128];
        snprintf(url_buf, sizeof(url_buf), "http://127.0.0.1:%d/oauth/token", port);
        setenv("PI_OAUTH_TOKEN_URL", url_buf, 1);
        setenv("PI_OAUTH_429_BACKOFF_MS", "15000", 1);

        /* 1a. Unix-seconds expires normalized to ms -> 0 refresh calls */
        char auth_path[640];
        snprintf(auth_path, sizeof(auth_path), "%s/auth.json", adir);
        int64_t future_sec = (int64_t)time(NULL) + 3600;
        char auth_json[512];
        snprintf(auth_json, sizeof(auth_json),
            "{\"anthropic\":{\"type\":\"oauth\",\"access\":\"sec_tok\",\"refresh\":\"ref_sec\",\"expires\":%lld}}\n",
            (long long)future_sec);
        ASSERT_TRUE(pi_write_file(auth_path, auth_json, strlen(auth_json)), "write seconds-based auth.json");
        pi_auth_invalidate_cache();
        PiCredential sc;
        ASSERT_TRUE(pi_auth_get_credential("anthropic", NULL, &sc), "read seconds-based oauth cred");
        ASSERT_TRUE(sc.expires_ms > 100000000000LL, "P0-01 expires in seconds normalized to ms");
        StrBuf ebuf; sb_init(&ebuf);
        ASSERT_TRUE(pi_oauth_ensure_fresh("anthropic", &sc, &ebuf), "valid seconds-normalized token needs no refresh");
        sb_free(&ebuf);
        pi_cred_free(&sc);

        /* 1b. HTTP 429 from refresh -> 4 concurrent workers trigger EXACTLY 1 hit, backoff persisted, non-expired fallback works */
        int64_t near_exp_ms = pi_epoch_ms() + 60000; /* inside 120s refresh margin, NOT hard-expired */
        ASSERT_TRUE(pi_auth_set_oauth("anthropic", "near_tok", "ref_429", near_exp_ms, NULL, NULL),
                    "seed near-expiry anthropic token");

        pid_t kids4[4];
        for (int k = 0; k < 4; k++) {
            pid_t pid = fork();
            if (pid == 0) {
                PiCredential c;
                memset(&c, 0, sizeof(c));
                c.type = PI_CRED_OAUTH;
                c.token = pi_strdup("near_tok");
                c.refresh_token = pi_strdup("ref_429");
                c.expires_ms = near_exp_ms;
                StrBuf eb; sb_init(&eb);
                bool ok = pi_oauth_ensure_fresh("anthropic", &c, &eb);
                bool good = ok && c.token && strcmp(c.token, "near_tok") == 0;
                sb_free(&eb);
                pi_cred_free(&c);
                _exit(good ? 0 : 1);
            }
            kids4[k] = pid;
        }
        int hits_429 = 0, reaped = 0, all_ok = 1;
        int64_t end_ms = pi_now_ms() + 8000;
        while (reaped < 4 && pi_now_ms() < end_ms) {
            struct pollfd pfd = { .fd = srv, .events = POLLIN, .revents = 0 };
            (void)poll(&pfd, 1, 20);
            if (pfd.revents & POLLIN) {
                int cfd = accept(srv, NULL, NULL);
                if (cfd >= 0) {
                    char req[2048];
                    ssize_t rn = read(cfd, req, sizeof(req) - 1);
                    (void)rn;
                    hits_429++;
                    (void)poll(NULL, 0, 60);
                    const char *body = "{\"error\":\"rate_limited\"}";
                    char resp[512];
                    snprintf(resp, sizeof(resp),
                        "HTTP/1.1 429 Too Many Requests\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                        strlen(body), body);
                    ssize_t wn = write(cfd, resp, strlen(resp));
                    (void)wn;
                    close(cfd);
                }
            }
            for (int k = 0; k < 4; k++) {
                if (kids4[k] > 0) {
                    int wst = 0;
                    if (waitpid(kids4[k], &wst, WNOHANG) == kids4[k]) {
                        if (!(WIFEXITED(wst) && WEXITSTATUS(wst) == 0)) all_ok = 0;
                        kids4[k] = -1;
                        reaped++;
                    }
                }
            }
        }
        for (int k = 0; k < 4; k++) {
            if (kids4[k] > 0) { kill(kids4[k], SIGKILL); waitpid(kids4[k], NULL, 0); all_ok = 0; }
        }
        ASSERT_TRUE(all_ok == 1, "P0-01 4 concurrent workers survive HTTP 429 via non-expired fallback token");
        ASSERT_TRUE(hits_429 == 1, "P0-01 HTTP 429 refresh triggers exactly 1 request (zero stampede)");

        char bo_path[640];
        snprintf(bo_path, sizeof(bo_path), "%s/oauth_backoff_anthropic", adir);
        ASSERT_TRUE(pi_file_exists(bo_path), "P0-01 persistent oauth_backoff_anthropic file created on 429");

        /* 1c. Hard-expired token during active backoff fails cleanly with actionable hint without hitting server */
        PiCredential he;
        memset(&he, 0, sizeof(he));
        he.type = PI_CRED_OAUTH;
        he.token = pi_strdup("dead_tok");
        he.refresh_token = pi_strdup("ref_429");
        he.expires_ms = 1000;
        StrBuf herr; sb_init(&herr);
        bool he_ok = pi_oauth_ensure_fresh("anthropic", &he, &herr);
        ASSERT_TRUE(!he_ok && herr.data && strstr(herr.data, "pi-c auth") != NULL,
                    "P0-01 hard-expired token during cooldown returns actionable pi-c auth error");
        sb_free(&herr);
        pi_cred_free(&he);

        /* 1d. Clear backoff & verify 6 concurrent workers with expired token make EXACTLY 1 HTTP 200 refresh */
        unlink(bo_path);
        ASSERT_TRUE(pi_auth_set_oauth("anthropic", "old_tok", "ref_ok", 1000, NULL, NULL),
                    "seed expired token for 200 refresh");
        pid_t kids6[6];
        for (int k = 0; k < 6; k++) {
            pid_t pid = fork();
            if (pid == 0) {
                PiCredential c;
                memset(&c, 0, sizeof(c));
                c.type = PI_CRED_OAUTH;
                c.token = pi_strdup("old_tok");
                c.refresh_token = pi_strdup("ref_ok");
                c.expires_ms = 1000;
                StrBuf eb; sb_init(&eb);
                bool ok = pi_oauth_ensure_fresh("anthropic", &c, &eb);
                bool good = ok && c.token && strcmp(c.token, "new_tok_v3") == 0;
                sb_free(&eb);
                pi_cred_free(&c);
                _exit(good ? 0 : 1);
            }
            kids6[k] = pid;
        }
        int hits_200 = 0;
        reaped = 0;
        all_ok = 1;
        end_ms = pi_now_ms() + 8000;
        while (reaped < 6 && pi_now_ms() < end_ms) {
            struct pollfd pfd = { .fd = srv, .events = POLLIN, .revents = 0 };
            (void)poll(&pfd, 1, 20);
            if (pfd.revents & POLLIN) {
                int cfd = accept(srv, NULL, NULL);
                if (cfd >= 0) {
                    char req[2048];
                    ssize_t rn = read(cfd, req, sizeof(req) - 1);
                    (void)rn;
                    hits_200++;
                    (void)poll(NULL, 0, 50);
                    const char *body = "{\"access_token\":\"new_tok_v3\",\"refresh_token\":\"ref_v3\",\"expires_in\":3600}";
                    char resp[512];
                    snprintf(resp, sizeof(resp),
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                        strlen(body), body);
                    ssize_t wn = write(cfd, resp, strlen(resp));
                    (void)wn;
                    close(cfd);
                }
            }
            for (int k = 0; k < 6; k++) {
                if (kids6[k] > 0) {
                    int wst = 0;
                    if (waitpid(kids6[k], &wst, WNOHANG) == kids6[k]) {
                        if (!(WIFEXITED(wst) && WEXITSTATUS(wst) == 0)) all_ok = 0;
                        kids6[k] = -1;
                        reaped++;
                    }
                }
            }
        }
        for (int k = 0; k < 6; k++) {
            if (kids6[k] > 0) { kill(kids6[k], SIGKILL); waitpid(kids6[k], NULL, 0); all_ok = 0; }
        }
        ASSERT_TRUE(all_ok == 1, "P0-01 6 concurrent workers refresh cleanly on HTTP 200");
        ASSERT_TRUE(hits_200 == 1, "P0-01 cache invalidation ensures exactly 1 HTTP 200 refresh across 6 workers");

        close(srv);
        if (prev_adir) { pi_settings_set_agent_dir(prev_adir); free(prev_adir); }
        else { unsetenv("PI_CODING_AGENT_DIR"); }
        if (prev_url) { setenv("PI_OAUTH_TOKEN_URL", prev_url, 1); free(prev_url); }
        else { unsetenv("PI_OAUTH_TOKEN_URL"); }
        if (prev_bo) { setenv("PI_OAUTH_429_BACKOFF_MS", prev_bo, 1); free(prev_bo); }
        else { unsetenv("PI_OAUTH_429_BACKOFF_MS"); }
    }

    /* 2. P0-02: Rust [workspace] root detection, stderr diagnostics, and server->client request reply */
    {
        char ws_root[512], crate_dir[512], src_dir[512], rs_file[512];
        snprintf(ws_root, sizeof(ws_root), "%s/rust_ws", dir);
        snprintf(crate_dir, sizeof(crate_dir), "%s/crates/a", ws_root);
        snprintf(src_dir, sizeof(src_dir), "%s/src", crate_dir);
        snprintf(rs_file, sizeof(rs_file), "%s/lib.rs", src_dir);
        ASSERT_TRUE(pi_mkdir_p(src_dir), "mkdir nested rust crate");
        char ws_toml[560], cr_toml[560];
        snprintf(ws_toml, sizeof(ws_toml), "%s/Cargo.toml", ws_root);
        snprintf(cr_toml, sizeof(cr_toml), "%s/Cargo.toml", crate_dir);
        const char *ws_txt = "[workspace]\nmembers = [\"crates/a\"]\n";
        const char *cr_txt = "[package]\nname = \"a\"\nversion = \"0.1.0\"\n";
        const char *rs_txt = "pub fn ok() -> i32 { 1 }\n";
        ASSERT_TRUE(pi_write_file(ws_toml, ws_txt, strlen(ws_txt)), "write workspace Cargo.toml");
        ASSERT_TRUE(pi_write_file(cr_toml, cr_txt, strlen(cr_txt)), "write crate Cargo.toml");
        ASSERT_TRUE(pi_write_file(rs_file, rs_txt, strlen(rs_txt)), "write lib.rs");

        char detected[PATH_MAX], expected[PATH_MAX];
        ASSERT_TRUE(pi_lsp_find_workspace_root(rs_file, "rust", detected, sizeof(detected)),
                    "pi_lsp_find_workspace_root succeeds");
        const char *exp_p = realpath(ws_root, expected) ? expected : ws_root;
        ASSERT_STREQ(detected, exp_p, "P0-02 picks outermost Cargo [workspace] root over inner crate");

        /* Mock LSP that writes stderr and exits immediately during initialize */
        char mock_fail[512];
        snprintf(mock_fail, sizeof(mock_fail), "%s/mock_lsp_fail.sh", dir);
        const char *fail_sh = "#!/bin/sh\necho 'mock-lsp: missing workspace manifest' >&2\nexit 1\n";
        ASSERT_TRUE(pi_write_file(mock_fail, fail_sh, strlen(fail_sh)) && chmod(mock_fail, 0755) == 0,
                    "write mock_lsp_fail.sh");

        char *prev_lsp = getenv("PI_LSP_CMD") ? pi_strdup(getenv("PI_LSP_CMD")) : NULL;
        setenv("PI_LSP_CMD", mock_fail, 1);
        PiModelInfo lm = { "openai", "gpt-4o", NULL, PI_WIRE_OPENAI, 128000, 16384, true, 0, 0, "https://api.openai.com/v1" };
        PiAgent ag;
        pi_agent_init(&ag, ws_root, &lm, "test", PI_THINK_OFF, false, false);
        pi_ext_load_all(&ag.ext);
        bool derr = false;
        char dargs[600];
        snprintf(dargs, sizeof(dargs), "{\"path\":\"%s\",\"timeout_ms\":1000}", rs_file);
        char *dres = pi_agent_exec_tool(&ag, "lsp_diagnostics", dargs, &derr);
        ASSERT_TRUE(dres && strstr(dres, "missing workspace manifest") != NULL,
                    "P0-02 lsp_diagnostics surfaces LSP stderr on initialize failure");
        free(dres);

        bool serr = false;
        char *sres = pi_agent_exec_tool(&ag, "lsp", "{\"action\":\"status\"}", &serr);
        ASSERT_TRUE(!serr && sres && strstr(sres, "Last init error:") != NULL &&
                    strstr(sres, "missing workspace manifest") != NULL,
                    "P0-02 lsp status surfaces Last init error with stderr tail");
        free(sres);

        /* Mock LSP that sends workspace/configuration BEFORE replying to initialize */
        char mock_req[512];
        snprintf(mock_req, sizeof(mock_req), "%s/mock_lsp_req.py", dir);
        const char *req_py =
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def read_msg():\n"
            "    cl = 0\n"
            "    while True:\n"
            "        ln = sys.stdin.buffer.readline()\n"
            "        if not ln: return None\n"
            "        if ln in (b'\\r\\n', b'\\n'): break\n"
            "        if ln.lower().startswith(b'content-length:'): cl = int(ln.split(b':',1)[1].strip())\n"
            "    return json.loads(sys.stdin.buffer.read(cl).decode()) if cl else None\n"
            "def send_msg(obj):\n"
            "    b = json.dumps(obj).encode()\n"
            "    sys.stdout.buffer.write(f'Content-Length: {len(b)}\\r\\n\\r\\n'.encode() + b)\n"
            "    sys.stdout.buffer.flush()\n"
            "m = read_msg()\n"
            "if m and m.get('method') == 'initialize':\n"
            "    send_msg({'jsonrpc':'2.0','id':99,'method':'workspace/configuration','params':{'items':[{'section':'rust-analyzer'}]}})\n"
            "    rep = read_msg()\n"
            "    ok = rep and rep.get('id') == 99 and isinstance(rep.get('result'), list) and len(rep['result']) == 1\n"
            "    send_msg({'jsonrpc':'2.0','id':m['id'],'result':{'capabilities':{}}} if ok else {'jsonrpc':'2.0','id':m['id'],'error':{'code':-1,'message':'bad reply'}})\n"
            "while True:\n"
            "    m2 = read_msg()\n"
            "    if m2 is None: break\n"
            "    if m2.get('method') == 'shutdown': send_msg({'jsonrpc':'2.0','id':m2['id'],'result':None})\n"
            "    if m2.get('method') == 'exit': break\n";
        ASSERT_TRUE(pi_write_file(mock_req, req_py, strlen(req_py)) && chmod(mock_req, 0755) == 0,
                    "write mock_lsp_req.py");
        setenv("PI_LSP_CMD", mock_req, 1);
        derr = false;
        dres = pi_agent_exec_tool(&ag, "lsp_diagnostics", dargs, &derr);
        ASSERT_TRUE(!derr && dres && strstr(dres, "No diagnostics") != NULL,
                    "P0-02 LSP initializes cleanly after answering workspace/configuration request");
        free(dres);
        pi_agent_free(&ag);
        if (prev_lsp) { setenv("PI_LSP_CMD", prev_lsp, 1); free(prev_lsp); }
        else { unsetenv("PI_LSP_CMD"); }
    }

    /* 3. P0-03: Compiler-error ownership parser, batch_verify schema, and cargo build lock */
    {
        const char *sample_errs =
            "error[E0308]: mismatched types\n"
            "  --> crates/nala/src/home.rs:42:9\n"
            "warning: unused variable\n"
            "see https://doc.rust-lang.org/error-index.html\n"
            "apps/web/src/index.ts(10,4): error TS2322: Type 'number' is not assignable\n"
            "src/foo.c:18:5: error: undeclared identifier\n"
            "  --> ./crates/nala/src/home.rs:50:1\n";
        char *efiles[16];
        size_t efc = pi_subagent_parse_error_files(sample_errs, efiles, 16);
        ASSERT_TRUE(efc == 3, "P0-03 parses exactly 3 unique compiler error files");
        if (efc == 3) {
            ASSERT_STREQ(efiles[0], "crates/nala/src/home.rs", "P0-03 rustc path parsed");
            ASSERT_STREQ(efiles[1], "apps/web/src/index.ts", "P0-03 tsc path parsed");
            ASSERT_STREQ(efiles[2], "src/foo.c", "P0-03 clang path parsed");
        }
        for (size_t i = 0; i < efc; i++) free(efiles[i]);

        size_t tdef_n = 0;
        PiToolDef *tdefs = pi_tools_build_defs(NULL, &tdef_n);
        bool has_bv = false, has_bvr = false, has_crop = false, has_md = false;
        for (size_t i = 0; i < tdef_n; i++) {
            if (strcmp(tdefs[i].name, "subagent") == 0) {
                if (strstr(tdefs[i].parameters_json_schema, "batch_verify_cmd")) has_bv = true;
                if (strstr(tdefs[i].parameters_json_schema, "batch_verify_retries")) has_bvr = true;
            }
            if (strcmp(tdefs[i].name, "read") == 0) {
                if (strstr(tdefs[i].parameters_json_schema, "\"crop\"")) has_crop = true;
                if (strstr(tdefs[i].parameters_json_schema, "\"max_dim\"")) has_md = true;
            }
        }
        pi_tools_free_defs(tdefs);
        ASSERT_TRUE(has_bv && has_bvr, "P0-03 subagent schema exposes batch_verify_cmd and batch_verify_retries");
        ASSERT_TRUE(has_crop && has_md, "P0-04 read schema exposes crop and max_dim");

        StrBuf vout; sb_init(&vout);
        bool v_ok = pi_subagent_run_verify_cmd(dir, "echo cargo-lock-ok", &vout);
        ASSERT_TRUE(v_ok && vout.data && strstr(vout.data, "cargo-lock-ok") != NULL,
                    "P0-03 cargo build-lock wrapper runs and releases cleanly");
        sb_free(&vout);
    }

    /* 4. P0-04: Multimodal read crop & max_dim on real 16x16 PNG */
    {
        char img16[512];
        snprintf(img16, sizeof(img16), "%s/grid16.png", dir);
        char gen_cmd[768];
        snprintf(gen_cmd, sizeof(gen_cmd),
            "python3 -c \"import struct,zlib; W=H=16; "
            "raw=bytearray(); "
            "[raw.extend(b'\\x00'+b''.join(bytes((x*16,y*16,128,255)) for x in range(W))) for y in range(H)]; "
            "c=lambda t,d: struct.pack('>I',len(d))+t+d+struct.pack('>I',zlib.crc32(t+d)&0xffffffff); "
            "open('%s','wb').write(b'\\x89PNG\\r\\n\\x1a\\n'+c(b'IHDR',struct.pack('>IIBBBBB',W,H,8,6,0,0,0))+c(b'IDAT',zlib.compress(bytes(raw)))+c(b'IEND',b''))\"",
            img16);
        ASSERT_TRUE(system(gen_cmd) == 0 && pi_file_exists(img16), "generate 16x16 test PNG");

        bool rerr = false;
        char *cres = pi_tool_read(dir, "{\"path\":\"grid16.png\",\"crop\":[2,2,8,8],\"max_dim\":4}", &rerr);
        ASSERT_TRUE(!rerr && cres && strstr(cres, "4x4") != NULL &&
                    strstr(cres, "[pi-image:image/png:/tmp/pi_img_crop_") != NULL,
                    "P0-04 read crop+max_dim returns 4x4 transformed PNG marker");
        if (cres) {
            const char *m = strstr(cres, "[pi-image:image/png:");
            if (m) {
                const char *ps = m + strlen("[pi-image:image/png:");
                const char *pe = strchr(ps, ']');
                if (pe && pe > ps) {
                    char *tpath = pi_strndup(ps, (size_t)(pe - ps));
                    FILE *tf = fopen(tpath, "rb");
                    unsigned char hdr[24] = {0};
                    size_t hn = tf ? fread(hdr, 1, sizeof(hdr), tf) : 0;
                    if (tf) fclose(tf);
                    unsigned tw = 0, th = 0;
                    if (hn >= 24) {
                        tw = ((unsigned)hdr[16] << 24) | ((unsigned)hdr[17] << 16) | ((unsigned)hdr[18] << 8) | (unsigned)hdr[19];
                        th = ((unsigned)hdr[20] << 24) | ((unsigned)hdr[21] << 16) | ((unsigned)hdr[22] << 8) | (unsigned)hdr[23];
                    }
                    ASSERT_TRUE(tw == 4 && th == 4, "P0-04 cropped+scaled PNG IHDR is literally 4x4");
                    unlink(tpath);
                    free(tpath);
                }
            }
        }
        free(cres);

        /* Bad crop parameter rejected cleanly */
        rerr = false;
        char *bres = pi_tool_read(dir, "{\"path\":\"grid16.png\",\"crop\":[1,2]}", &rerr);
        ASSERT_TRUE(rerr && bres && strstr(bres, "[x, y, w, h]") != NULL,
                    "P0-04 malformed crop array returns clear error");
        free(bres);
    }

    char rm_cmd[640];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf \"%s\"", dir);
    (void)system(rm_cmd);
}

static void test_fast_git_startup(void) {
    char dir[] = "/tmp/pi_fastgit_XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL, "mkdtemp for fast git startup");

    /* Non-git directory returns false quickly */
    char top[PATH_MAX], gdir[PATH_MAX], br[128], sha[32];
    ASSERT_TRUE(!pi_git_find_root(dir, top, sizeof(top), gdir, sizeof(gdir)),
                "pi_git_find_root returns false outside git repo");

    /* Real repo + linked worktree */
    char main_repo[512], wt_dir[512];
    snprintf(main_repo, sizeof(main_repo), "%s/main_repo", dir);
    snprintf(wt_dir, sizeof(wt_dir), "%s/wt_feat", dir);
    ASSERT_TRUE(pi_mkdir_p(main_repo), "mkdir main_repo");
    char cmd[1024];
    snprintf(cmd, sizeof(cmd),
        "git -C '%s' init -b main >/dev/null 2>&1 && "
        "git -C '%s' config user.email t@t && git -C '%s' config user.name t && "
        "echo hi > '%s/a.txt' && git -C '%s' add a.txt && "
        "git -C '%s' commit -m init >/dev/null 2>&1 && "
        "git -C '%s' worktree add -b feat-x '%s' >/dev/null 2>&1",
        main_repo, main_repo, main_repo, main_repo, main_repo, main_repo, main_repo, wt_dir);
    ASSERT_TRUE(system(cmd) == 0, "init git repo and linked worktree");

    char main_real[PATH_MAX], wt_real[PATH_MAX];
    const char *mr = realpath(main_repo, main_real) ? main_real : main_repo;
    const char *wr = realpath(wt_dir, wt_real) ? wt_real : wt_dir;

    ASSERT_TRUE(pi_git_find_root(main_repo, top, sizeof(top), gdir, sizeof(gdir)) && strcmp(top, mr) == 0,
                "pi_git_find_root finds main repo root");
    ASSERT_TRUE(pi_git_read_head(main_repo, br, sizeof(br), sha, sizeof(sha)) &&
                strcmp(br, "main") == 0 && strlen(sha) == 7,
                "pi_git_read_head reads main branch and 7-char SHA");

    ASSERT_TRUE(pi_git_find_root(wt_dir, top, sizeof(top), gdir, sizeof(gdir)) && strcmp(top, wr) == 0,
                "pi_git_find_root finds linked worktree root");
    ASSERT_TRUE(pi_git_read_head(wt_dir, br, sizeof(br), sha, sizeof(sha)) &&
                strcmp(br, "feat-x") == 0 && strlen(sha) == 7,
                "pi_git_read_head reads linked worktree branch and 7-char SHA");

    char *sp = pi_context_build_system_prompt(wt_dir, NULL);
    ASSERT_TRUE(sp != NULL &&
                strstr(sp, "- Active worktree:") != NULL &&
                strstr(sp, "- Other worktrees:") != NULL &&
                strstr(sp, "feat-x") != NULL &&
                strstr(sp, "[main]") != NULL,
                "pure-C system prompt emits Active worktree and Other worktrees");
    free(sp);

    snprintf(cmd, sizeof(cmd), "rm -rf \"%s\"", dir);
    (void)system(cmd);
}

int main(void) {
    test_strbuf();
    test_json();
    test_model_resolution();
    test_sse_decoders();
    test_tools_and_extensions();
    test_settings_auth_and_screen();
    test_oauth_and_pi_auth_compat();
    test_latency_fixes();
    test_perf_and_compat();
    test_parity_features();
    test_daily_driver_upgrades();
    test_wave1_parity();
    test_wave2_parity();
    test_acp_t3code_route();
    test_google_vertex_adc();
    test_multiprovider_upstream_parity();
    test_dogfood_bugfixes_and_rpc();
    test_audit_hardening();
    test_v3_sessions_and_ext_parity();
    test_swarm_extension();
    test_parity_wave1_new();
    test_parity_wave2_new();
    test_omp_extensions();
    test_parity_100();
    test_fireworks_nexus_and_audit_fixes();
    test_js_ext_calltool_and_settle_gate();
    test_noosfera_vault();
    test_v012_swarm_and_pool();
    test_openai_responses_routing();
    test_checkpoint_fast_and_model_prompt();
    test_tui_sticky_scroll();
    test_usage_cost_calculation();
    test_retry_delay_ms();
    test_compaction_prune_and_sliding_tail();
    test_context_overflow_detection();
    test_bash_child_detached_session();
    test_screen_selection_and_copy();
    test_dropped_paths_and_media_context();
    test_human_readable_sessions();
    test_leading_dropped_paths_and_pins();
    test_read_outline_and_max_cost();
    test_smart_session_digest();
    test_wave2_bg_jobs_offload_and_rollback();
    test_interactive_turns_worktree_container_and_ro_bash();
    test_v013_loop_detector_checkpoint_and_test_guard();
    test_v014_workspace_binding_cache_checkpoint_and_jobs();
    test_v015_tui_steps_and_swarm_visuals();
    test_v016_nala_events_and_lsp_tools();
    test_v017_multimodal_tools_and_extensions();
    test_v018_p0_foundations_and_subagent_wrapup();
    test_v019_salvage_worktree_coalesce_preload_and_modular();
    test_v020_multimodal_read_oauth_heredoc_verify_and_visual_eval();
    test_v021_oauth_backoff_lsp_batch_verify_and_crop();
    test_fast_git_startup();

    printf("Tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
