#include "agent.h"
#include "context.h"
#include "json.h"
#include "oauth.h"
#include "provider.h"
#include "screen.h"
#include "session.h"
#include "settings.h"
#include "str.h"
#include "tools.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

int main(void) {
    test_strbuf();
    test_json();
    test_model_resolution();
    test_sse_decoders();
    test_tools_and_extensions();
    test_settings_auth_and_screen();
    test_oauth_and_pi_auth_compat();
    test_latency_fixes();

    printf("Tests: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
