#include "codemode.h"
#include "context.h"
#include "pi_version.h"
#include "json.h"
#include "packages.h"
#include "quickjs.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

/* ---------- Persistent Codemode Key-Value Store ---------- */

void pi_cm_store_init(PiCodeModeStore *st) {
    memset(st, 0, sizeof(*st));
}

void pi_cm_store_free(PiCodeModeStore *st) {
    if (!st) return;
    for (size_t i = 0; i < st->count; i++) {
        free(st->keys[i]);
        free(st->vals[i]);
    }
    free(st->keys);
    free(st->vals);
    memset(st, 0, sizeof(*st));
}

const char *pi_cm_store_get(const PiCodeModeStore *st, const char *key) {
    if (!st || !key) return NULL;
    for (size_t i = 0; i < st->count; i++) {
        if (strcmp(st->keys[i], key) == 0) return st->vals[i];
    }
    return NULL;
}

void pi_cm_store_set(PiCodeModeStore *st, const char *key, const char *json_val) {
    if (!st || !key) return;
    if (!json_val) {
        for (size_t i = 0; i < st->count; i++) {
            if (strcmp(st->keys[i], key) == 0) {
                free(st->keys[i]);
                free(st->vals[i]);
                st->count--;
                if (i < st->count) {
                    st->keys[i] = st->keys[st->count];
                    st->vals[i] = st->vals[st->count];
                }
                return;
            }
        }
        return;
    }
    for (size_t i = 0; i < st->count; i++) {
        if (strcmp(st->keys[i], key) == 0) {
            free(st->vals[i]);
            st->vals[i] = pi_strdup(json_val);
            return;
        }
    }
    if (st->count == st->cap) {
        size_t ncap = st->cap ? st->cap * 2 : 16;
        char **nk = (char **)realloc(st->keys, ncap * sizeof(char *));
        char **nv = (char **)realloc(st->vals, ncap * sizeof(char *));
        if (!nk || !nv) return;
        st->keys = nk;
        st->vals = nv;
        st->cap = ncap;
    }
    st->keys[st->count] = pi_strdup(key);
    st->vals[st->count] = pi_strdup(json_val);
    st->count++;
}

/* ---------- Sandbox Execution Context ---------- */

typedef struct CmExecCtx {
    PiCodeModeHost *host;
    StrBuf out;
    int64_t deadline_ms;
    bool timed_out;
    bool aborted;
} CmExecCtx;

static int cm_interrupt_handler(JSContext *ctx, void *opaque) {
    (void)ctx;
    CmExecCtx *ec = (CmExecCtx *)opaque;
    if (ec->host && ec->host->abort_flag && *ec->host->abort_flag) {
        ec->aborted = true;
        return 1;
    }
    if (ec->deadline_ms > 0 && pi_now_ms() >= ec->deadline_ms) {
        ec->timed_out = true;
        return 1;
    }
    return 0;
}

static char *js_val_to_cstr(JSContext *ctx, JSValueConst v) {
    if (JS_IsString(v)) {
        size_t len = 0;
        const char *s = JS_ToCStringLen(ctx, &len, v);
        if (!s) return pi_strdup("");
        char *r = pi_strndup(s, len);
        JS_FreeCString(ctx, s);
        return r;
    }
    if (JS_IsUndefined(v)) return pi_strdup("undefined");
    if (JS_IsNull(v)) return pi_strdup("null");
    if (JS_IsObject(v)) {
        JSValue jv = JS_JSONStringify(ctx, v, JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(jv) && JS_IsString(jv)) {
            size_t len = 0;
            const char *s = JS_ToCStringLen(ctx, &len, jv);
            char *r = s ? pi_strndup(s, len) : pi_strdup("[object]");
            if (s) JS_FreeCString(ctx, s);
            JS_FreeValue(ctx, jv);
            return r;
        }
        JS_FreeValue(ctx, jv);
    }
    const char *s = JS_ToCString(ctx, v);
    if (!s) return pi_strdup("");
    char *r = pi_strdup(s);
    JS_FreeCString(ctx, s);
    return r;
}

static char *format_exception(JSContext *ctx) {
    JSValue exc = JS_GetException(ctx);
    StrBuf sb;
    sb_init(&sb);
    const char *msg = JS_ToCString(ctx, exc);
    if (msg) {
        sb_puts(&sb, msg);
        JS_FreeCString(ctx, msg);
    } else {
        sb_puts(&sb, "JavaScript exception");
    }
    JSValue stack = JS_GetPropertyStr(ctx, exc, "stack");
    if (JS_IsString(stack)) {
        const char *ss = JS_ToCString(ctx, stack);
        if (ss && ss[0]) {
            sb_putc(&sb, '\n');
            sb_puts(&sb, ss);
        }
        if (ss) JS_FreeCString(ctx, ss);
    }
    JS_FreeValue(ctx, stack);
    JS_FreeValue(ctx, exc);
    return sb_take(&sb);
}

static JSValue cm_log_common(JSContext *ctx, int argc, JSValueConst *argv) {
    CmExecCtx *ec = (CmExecCtx *)JS_GetContextOpaque(ctx);
    if (!ec) return JS_UNDEFINED;
    if (ec->out.len < 256 * 1024) {
        for (int i = 0; i < argc; i++) {
            if (i > 0) sb_putc(&ec->out, ' ');
            char *s = js_val_to_cstr(ctx, argv[i]);
            sb_puts(&ec->out, s);
            free(s);
        }
        sb_putc(&ec->out, '\n');
    }
    return JS_UNDEFINED;
}

static JSValue js_cm_console_log(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    return cm_log_common(ctx, argc, argv);
}

static JSValue js_cm_text(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    return cm_log_common(ctx, argc, argv);
}

static JSValue js_cm_store(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    CmExecCtx *ec = (CmExecCtx *)JS_GetContextOpaque(ctx);
    if (!ec || !ec->host || !ec->host->store || argc < 1) return JS_UNDEFINED;
    const char *key = JS_ToCString(ctx, argv[0]);
    if (!key) return JS_EXCEPTION;
    if (argc < 2 || JS_IsUndefined(argv[1])) {
        pi_cm_store_set(ec->host->store, key, NULL);
    } else {
        JSValue jv = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(jv) && JS_IsString(jv)) {
            const char *js = JS_ToCString(ctx, jv);
            if (js) {
                pi_cm_store_set(ec->host->store, key, js);
                JS_FreeCString(ctx, js);
            }
        }
        JS_FreeValue(ctx, jv);
    }
    JS_FreeCString(ctx, key);
    return JS_UNDEFINED;
}

static JSValue js_cm_load(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    CmExecCtx *ec = (CmExecCtx *)JS_GetContextOpaque(ctx);
    if (!ec || !ec->host || !ec->host->store || argc < 1) return JS_UNDEFINED;
    const char *key = JS_ToCString(ctx, argv[0]);
    if (!key) return JS_EXCEPTION;
    const char *raw = pi_cm_store_get(ec->host->store, key);
    JS_FreeCString(ctx, key);
    if (!raw) return JS_UNDEFINED;
    JSValue parsed = JS_ParseJSON(ctx, raw, strlen(raw), "<store>");
    if (JS_IsException(parsed)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return JS_NewString(ctx, raw);
    }
    return parsed;
}

static JSValue js_cm_api(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    CmExecCtx *ec = (CmExecCtx *)JS_GetContextOpaque(ctx);
    JSValue arr = JS_NewArray(ctx);
    if (!ec || !ec->host) return arr;
    uint32_t out_i = 0;
    for (size_t i = 0; i < ec->host->tool_count; i++) {
        const PiToolDef *td = &ec->host->tools[i];
        if (!td->name || strcmp(td->name, "codemode") == 0) continue;
        JSValue item = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, item, "name", JS_NewString(ctx, td->name));
        JS_SetPropertyStr(ctx, item, "description", JS_NewString(ctx, td->description ? td->description : ""));
        JS_SetPropertyUint32(ctx, arr, out_i++, item);
    }
    return arr;
}

static JSValue make_resolved_or_rejected(JSContext *ctx, bool reject, JSValue val) {
    JSValue funcs[2];
    JSValue prom = JS_NewPromiseCapability(ctx, funcs);
    if (JS_IsException(prom)) {
        JS_FreeValue(ctx, val);
        return prom;
    }
    JSValue arg = val;
    JSValue rc = JS_Call(ctx, reject ? funcs[1] : funcs[0], JS_UNDEFINED, 1, &arg);
    JS_FreeValue(ctx, rc);
    JS_FreeValue(ctx, val);
    JS_FreeValue(ctx, funcs[0]);
    JS_FreeValue(ctx, funcs[1]);
    return prom;
}

static JSValue js_cm_tool_call(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *func_data) {
    (void)this_val; (void)magic;
    CmExecCtx *ec = (CmExecCtx *)JS_GetContextOpaque(ctx);
    if (!ec || !ec->host || !ec->host->call_tool) {
        return make_resolved_or_rejected(ctx, true, JS_NewString(ctx, "tool host unavailable"));
    }
    const char *tname = JS_ToCString(ctx, func_data[0]);
    if (!tname) {
        return make_resolved_or_rejected(ctx, true, JS_NewString(ctx, "invalid tool name"));
    }

    char *args_json = NULL;
    if (argc >= 1 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
        if (JS_IsString(argv[0])) {
            args_json = js_val_to_cstr(ctx, argv[0]);
        } else {
            JSValue jv = JS_JSONStringify(ctx, argv[0], JS_UNDEFINED, JS_UNDEFINED);
            if (!JS_IsException(jv) && JS_IsString(jv)) {
                size_t len = 0;
                const char *s = JS_ToCStringLen(ctx, &len, jv);
                args_json = s ? pi_strndup(s, len) : pi_strdup("{}");
                if (s) JS_FreeCString(ctx, s);
            } else {
                args_json = pi_strdup("{}");
            }
            JS_FreeValue(ctx, jv);
        }
    } else {
        args_json = pi_strdup("{}");
    }

    bool is_err = false;
    char *res = ec->host->call_tool(tname, args_json, ec->host->tool_userdata, &is_err);
    free(args_json);
    JS_FreeCString(ctx, tname);

    const char *rstr = res ? res : "";
    if (is_err) {
        JSValue ev = JS_NewString(ctx, rstr);
        free(res);
        return make_resolved_or_rejected(ctx, true, ev);
    }

    /* Parse JSON responses as objects when applicable; otherwise return plain string */
    JSValue val = JS_UNDEFINED;
    const char *p = rstr;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    if (*p == '{' || *p == '[') {
        JSValue parsed = JS_ParseJSON(ctx, rstr, strlen(rstr), "<tool>");
        if (!JS_IsException(parsed)) {
            val = parsed;
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
            val = JS_NewString(ctx, rstr);
        }
    } else {
        val = JS_NewString(ctx, rstr);
    }
    free(res);
    return make_resolved_or_rejected(ctx, false, val);
}

static char *parse_codemode_options(const char *code, int *timeout_ms_inout) {
    if (!code) return pi_strdup("");
    const char *p = code;
    while (*p == ' ' || *p == '\t') p++;
    if (pi_starts_with(p, "// @options:")) {
        const char *json_start = p + strlen("// @options:");
        const char *nl = strchr(json_start, '\n');
        char *jline = nl ? pi_strndup(json_start, (size_t)(nl - json_start)) : pi_strdup(json_start);
        char jerr[128];
        JsonVal *opt = json_parse(jline, jerr, sizeof(jerr));
        if (opt) {
            int t = (int)json_get_num(opt, "timeout_ms", (double)*timeout_ms_inout);
            if (t >= 50 && t <= 300000) *timeout_ms_inout = t;
            json_free(opt);
        }
        free(jline);
        return nl ? pi_strdup(nl) : pi_strdup("");
    }
    return pi_strdup(code);
}

char *pi_codemode_exec(const char *args_json, PiCodeModeHost *host, bool *is_error) {
    if (is_error) *is_error = false;
    int timeout_ms = 30000;
    char *raw_code = NULL;

    const char *in = args_json ? args_json : "";
    while (*in == ' ' || *in == '\t' || *in == '\n' || *in == '\r') in++;
    if (in[0] == '{') {
        char jerr[128];
        JsonVal *args = json_parse(in, jerr, sizeof(jerr));
        if (!args) {
            if (is_error) *is_error = true;
            return pi_strdup(jerr);
        }
        const char *c = json_get_str(args, "code", NULL);
        if (!c || !c[0]) {
            json_free(args);
            if (is_error) *is_error = true;
            return pi_strdup("codemode requires non-empty 'code'");
        }
        int t = (int)json_get_num(args, "timeout_ms", 30000);
        if (t >= 50 && t <= 300000) timeout_ms = t;
        raw_code = pi_strdup(c);
        json_free(args);
    } else if (in[0]) {
        raw_code = pi_strdup(in);
    } else {
        if (is_error) *is_error = true;
        return pi_strdup("codemode requires non-empty JavaScript code");
    }

    char *code = parse_codemode_options(raw_code, &timeout_ms);
    free(raw_code);

    CmExecCtx ec;
    memset(&ec, 0, sizeof(ec));
    ec.host = host;
    sb_init(&ec.out);
    ec.deadline_ms = pi_now_ms() + timeout_ms;

    JSRuntime *rt = JS_NewRuntime();
    if (!rt) {
        free(code);
        sb_free(&ec.out);
        if (is_error) *is_error = true;
        return pi_strdup("failed to initialize QuickJS runtime");
    }
    JS_SetMemoryLimit(rt, 256ULL * 1024ULL * 1024ULL);
    JS_SetMaxStackSize(rt, 1024ULL * 1024ULL);
    JS_SetInterruptHandler(rt, cm_interrupt_handler, &ec);

    JSContext *ctx = JS_NewContext(rt);
    if (!ctx) {
        JS_FreeRuntime(rt);
        free(code);
        sb_free(&ec.out);
        if (is_error) *is_error = true;
        return pi_strdup("failed to initialize QuickJS context");
    }
    JS_SetContextOpaque(ctx, &ec);

    JSValue global = JS_GetGlobalObject(ctx);

    JSValue console_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, console_obj, "log", JS_NewCFunction(ctx, js_cm_console_log, "log", 1));
    JS_SetPropertyStr(ctx, global, "console", console_obj);

    JS_SetPropertyStr(ctx, global, "text", JS_NewCFunction(ctx, js_cm_text, "text", 1));
    JS_SetPropertyStr(ctx, global, "store", JS_NewCFunction(ctx, js_cm_store, "store", 2));
    JS_SetPropertyStr(ctx, global, "load", JS_NewCFunction(ctx, js_cm_load, "load", 1));
    JS_SetPropertyStr(ctx, global, "api", JS_NewCFunction(ctx, js_cm_api, "api", 0));

    JSValue tools_obj = JS_NewObject(ctx);
    if (host && host->tools) {
        for (size_t i = 0; i < host->tool_count; i++) {
            const PiToolDef *td = &host->tools[i];
            if (!td->name || strcmp(td->name, "codemode") == 0) continue;
            JSValue name_val = JS_NewString(ctx, td->name);
            JSValue fn = JS_NewCFunctionData(ctx, js_cm_tool_call, 1, 0, 1, &name_val);
            JS_FreeValue(ctx, name_val);
            JS_SetPropertyStr(ctx, tools_obj, td->name, fn);
        }
    }
    JS_SetPropertyStr(ctx, global, "tools", tools_obj);
    JS_FreeValue(ctx, global);

    StrBuf wrapped;
    sb_init(&wrapped);
    sb_puts(&wrapped, "(async () => {\n");
    sb_puts(&wrapped, code);
    sb_puts(&wrapped, "\n})()");
    free(code);

    JSValue val = JS_Eval(ctx, wrapped.data, wrapped.len, "<codemode>", JS_EVAL_TYPE_GLOBAL);
    sb_free(&wrapped);

    char *err_text = NULL;
    char *ret_text = NULL;

    if (JS_IsException(val)) {
        err_text = format_exception(ctx);
        JS_FreeValue(ctx, val);
    } else {
        /* Drain pending microtasks until promise settles or interrupted */
        JSContext *jctx = NULL;
        for (;;) {
            if (ec.aborted || ec.timed_out) break;
            if (ec.deadline_ms > 0 && pi_now_ms() >= ec.deadline_ms) {
                ec.timed_out = true;
                break;
            }
            int jr = JS_ExecutePendingJob(rt, &jctx);
            if (jr < 0) {
                err_text = format_exception(jctx ? jctx : ctx);
                break;
            }
            if (jr == 0) break;
        }

        if (!err_text && !ec.aborted && !ec.timed_out) {
            JSPromiseStateEnum pst = JS_PromiseState(ctx, val);
            if (pst == JS_PROMISE_REJECTED) {
                JSValue reason = JS_PromiseResult(ctx, val);
                err_text = js_val_to_cstr(ctx, reason);
                JS_FreeValue(ctx, reason);
            } else if (pst == JS_PROMISE_FULFILLED) {
                JSValue res = JS_PromiseResult(ctx, val);
                if (!JS_IsUndefined(res)) ret_text = js_val_to_cstr(ctx, res);
                JS_FreeValue(ctx, res);
            } else if (pst == JS_PROMISE_PENDING) {
                err_text = pi_strdup("codemode promise remained pending");
            }
        }
        JS_FreeValue(ctx, val);
    }

    StrBuf final_out;
    sb_init(&final_out);
    if (ec.out.len > 0) {
        sb_putn(&final_out, ec.out.data, ec.out.len);
    }
    if (ec.aborted) {
        if (is_error) *is_error = true;
        sb_puts(&final_out, "[codemode aborted]");
    } else if (ec.timed_out) {
        if (is_error) *is_error = true;
        sb_printf(&final_out, "[codemode timed out after %d ms]", timeout_ms);
    } else if (err_text) {
        if (is_error) *is_error = true;
        sb_puts(&final_out, err_text);
    } else if (ret_text) {
        sb_puts(&final_out, ret_text);
    } else if (final_out.len == 0) {
        sb_puts(&final_out, "undefined");
    }

    free(err_text);
    free(ret_text);
    sb_free(&ec.out);

    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);

    const size_t max_out = 64 * 1024;
    if (final_out.len > max_out) {
        final_out.data[max_out] = '\0';
        final_out.len = max_out;
        sb_puts(&final_out, "\n... (truncated)");
    }
    return sb_take(&final_out);
}

/* ---------- Plain JS Extensions (lazy-loaded only when .js files exist) ---------- */

void pi_js_ext_init(PiJsExtRuntime *jrt) {
    memset(jrt, 0, sizeof(*jrt));
}

void pi_js_ext_set_host(PiJsExtRuntime *jrt, const PiJsExtHost *host) {
    if (!jrt) return;
    if (host) {
        jrt->host = *host;
        jrt->has_host = true;
    } else {
        memset(&jrt->host, 0, sizeof(jrt->host));
        jrt->has_host = false;
    }
}

void pi_js_ext_free(PiJsExtRuntime *jrt) {
    if (!jrt) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSRuntime *rt = (JSRuntime *)jrt->rt;
    for (size_t i = 0; i < jrt->tool_count; i++) {
        free(jrt->tools[i].name);
        free(jrt->tools[i].description);
        free(jrt->tools[i].params_schema);
        if (ctx && jrt->tools[i].js_fn_opaque) {
            JSValue *fn = (JSValue *)jrt->tools[i].js_fn_opaque;
            JS_FreeValue(ctx, *fn);
            free(fn);
        }
    }
    free(jrt->tools);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        free(jrt->hooks[i].event);
        if (ctx && jrt->hooks[i].js_fn_opaque) {
            JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
            JS_FreeValue(ctx, *fn);
            free(fn);
        }
    }
    free(jrt->hooks);
    for (size_t i = 0; i < jrt->cmd_count; i++) {
        free(jrt->commands[i].name);
        free(jrt->commands[i].description);
        if (ctx && jrt->commands[i].js_fn_opaque) {
            JSValue *fn = (JSValue *)jrt->commands[i].js_fn_opaque;
            JS_FreeValue(ctx, *fn);
            free(fn);
        }
    }
    free(jrt->commands);
    for (size_t i = 0; i < jrt->rpc_cmd_count; i++) {
        free(jrt->rpc_commands[i].name);
        free(jrt->rpc_commands[i].description);
        if (ctx && jrt->rpc_commands[i].js_fn_opaque) {
            JSValue *fn = (JSValue *)jrt->rpc_commands[i].js_fn_opaque;
            JS_FreeValue(ctx, *fn);
            free(fn);
        }
    }
    free(jrt->rpc_commands);
    for (size_t i = 0; i < jrt->ui_widget_count; i++) {
        for (size_t j = 0; j < jrt->ui_widgets[i].line_count; j++) {
            free(jrt->ui_widgets[i].lines[j]);
        }
        free(jrt->ui_widgets[i].lines);
    }
    free(jrt->ui_overlay_text);
    if (ctx) JS_FreeContext(ctx);
    if (rt) JS_FreeRuntime(rt);
    memset(jrt, 0, sizeof(*jrt));
}

static JSValue js_ext_ui_notify(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !jrt->has_host || !jrt->host.notify) return JS_UNDEFINED;
    char *msg = js_val_to_cstr(ctx, argv[0]);
    char *lvl = (argc >= 2 && JS_IsString(argv[1])) ? js_val_to_cstr(ctx, argv[1]) : pi_strdup("info");
    jrt->host.notify(lvl, msg, jrt->host.userdata);
    free(msg);
    free(lvl);
    return JS_UNDEFINED;
}

static JSValue js_ext_ui_confirm(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !jrt->has_host || !jrt->host.confirm) return JS_FALSE;
    char *title = js_val_to_cstr(ctx, argv[0]);
    char *question = (argc >= 2) ? js_val_to_cstr(ctx, argv[1]) : pi_strdup(title);
    bool ok = jrt->host.confirm(title, question, jrt->host.userdata);
    free(title);
    free(question);
    return JS_NewBool(ctx, ok ? 1 : 0);
}

static char *js_ext_call_ask_json(PiJsExtRuntime *jrt, const char *req_json) {
    if (!jrt || !jrt->has_host || !jrt->host.ask) return NULL;
    pi_js_ext_fire_lifecycle_event(jrt, "ui_prompt_start", "ask");
    char *res = jrt->host.ask(req_json, jrt->host.userdata);
    pi_js_ext_fire_lifecycle_event(jrt, "ui_prompt_end", "ask");
    return res;
}

static JSValue js_ext_ui_select(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 2 || !JS_IsArray(argv[1])) return JS_NULL;
    char *title = js_val_to_cstr(ctx, argv[0]);
    StrBuf q; sb_init(&q);
    sb_puts(&q, "{\"title\":");
    json_write_escaped(&q, title);
    sb_puts(&q, ",\"question\":");
    json_write_escaped(&q, title);
    sb_puts(&q, ",\"options\":[");
    JSValue jlen = JS_GetPropertyStr(ctx, argv[1], "length");
    uint32_t len = 0;
    (void)JS_ToUint32(ctx, &len, jlen);
    JS_FreeValue(ctx, jlen);
    for (uint32_t i = 0; i < len; i++) {
        if (i > 0) sb_putc(&q, ',');
        JSValue it = JS_GetPropertyUint32(ctx, argv[1], i);
        char *s = js_val_to_cstr(ctx, it);
        json_write_escaped(&q, s ? s : "");
        free(s);
        JS_FreeValue(ctx, it);
    }
    sb_puts(&q, "]}");
    free(title);

    char *res = js_ext_call_ask_json(jrt, q.data);
    sb_free(&q);
    if (!res) return JS_NULL;
    char jerr[128];
    JsonVal *rv = json_parse(res, jerr, sizeof(jerr));
    free(res);
    if (!rv) return JS_NULL;
    if (json_get_bool(rv, "cancelled", false)) {
        json_free(rv);
        return JS_NULL;
    }
    const char *ans = json_get_str(rv, "answer", NULL);
    JSValue out = ans ? JS_NewString(ctx, ans) : JS_NULL;
    json_free(rv);
    return out;
}

static JSValue js_ext_ui_input(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1) return JS_NULL;
    char *title = js_val_to_cstr(ctx, argv[0]);
    char *ph = (argc >= 2 && JS_IsString(argv[1])) ? js_val_to_cstr(ctx, argv[1]) : NULL;
    StrBuf q; sb_init(&q);
    sb_puts(&q, "{\"title\":");
    json_write_escaped(&q, title);
    sb_puts(&q, ",\"question\":");
    json_write_escaped(&q, title);
    if (ph && ph[0]) {
        sb_puts(&q, ",\"default\":");
        json_write_escaped(&q, ph);
    }
    sb_putc(&q, '}');
    free(title);
    free(ph);

    char *res = js_ext_call_ask_json(jrt, q.data);
    sb_free(&q);
    if (!res) return JS_NULL;
    char jerr[128];
    JsonVal *rv = json_parse(res, jerr, sizeof(jerr));
    free(res);
    if (!rv) return JS_NULL;
    if (json_get_bool(rv, "cancelled", false)) {
        json_free(rv);
        return JS_NULL;
    }
    const char *ans = json_get_str(rv, "answer", NULL);
    JSValue out = ans ? JS_NewString(ctx, ans) : JS_NULL;
    json_free(rv);
    return out;
}

static void js_ext_free_widget_lines(PiJsUiWidget *w) {
    for (size_t i = 0; i < w->line_count; i++) free(w->lines[i]);
    free(w->lines);
    w->lines = NULL;
    w->line_count = 0;
}

static void js_ext_emit_ui_change(PiJsExtRuntime *jrt, const char *kind, const char *key, const char *payload_json) {
    if (jrt && jrt->has_host && jrt->host.on_ui_change) {
        jrt->host.on_ui_change(kind, key ? key : "", payload_json ? payload_json : "{}", jrt->host.userdata);
    }
}

static char *sanitize_ui_text(const char *s) {
    StrBuf sb;
    sb_init(&sb);
    const unsigned char *p = (const unsigned char *)(s ? s : "");
    while (*p) {
        if (*p == 0x1b) {
            p++;
            if (*p == '[') {
                p++;
                while (*p && !(*p >= 0x40 && *p <= 0x7e)) p++;
                if (*p) p++;
            } else if (*p == ']') {
                p++;
                while (*p) {
                    if (*p == 0x07) { p++; break; }
                    if (*p == 0x1b && p[1] == '\\') { p += 2; break; }
                    p++;
                }
            }
            continue;
        }
        if (*p == '\t' || *p == '\n' || *p == '\r') {
            sb_putc(&sb, ' ');
            p++;
            continue;
        }
        if (*p < 0x20 || *p == 0x7f) {
            p++;
            continue;
        }
        sb_putc(&sb, (char)*p++);
    }
    return sb_take(&sb);
}

static JSValue js_ext_ui_set_status(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !JS_IsString(argv[0])) return JS_UNDEFINED;
    char *raw_key = js_val_to_cstr(ctx, argv[0]);
    char *key = sanitize_ui_text(raw_key);
    free(raw_key);
    if (!key || !key[0]) { free(key); return JS_UNDEFINED; }
    bool clear = (argc < 2 || JS_IsUndefined(argv[1]) || JS_IsNull(argv[1]));
    char *text = NULL;
    if (!clear) {
        char *raw_text = js_val_to_cstr(ctx, argv[1]);
        text = sanitize_ui_text(raw_text);
        free(raw_text);
    }
    if (clear || !text || !text[0]) {
        for (size_t i = 0; i < jrt->ui_status_count; i++) {
            if (strcmp(jrt->ui_statuses[i].key, key) == 0) {
                if (i + 1 < jrt->ui_status_count) {
                    memmove(&jrt->ui_statuses[i], &jrt->ui_statuses[i + 1], (jrt->ui_status_count - i - 1) * sizeof(PiJsUiStatus));
                }
                jrt->ui_status_count--;
                break;
            }
        }
        StrBuf p; sb_init(&p);
        sb_puts(&p, "{\"key\":"); json_write_escaped(&p, key); sb_puts(&p, ",\"text\":null}");
        js_ext_emit_ui_change(jrt, "status", key, p.data);
        sb_free(&p);
        free(key); free(text);
        return JS_UNDEFINED;
    }

    size_t idx = jrt->ui_status_count;
    for (size_t i = 0; i < jrt->ui_status_count; i++) {
        if (strcmp(jrt->ui_statuses[i].key, key) == 0) { idx = i; break; }
    }
    if (idx == jrt->ui_status_count) {
        if (jrt->ui_status_count >= PI_JS_MAX_UI_STATUS) {
            memmove(&jrt->ui_statuses[0], &jrt->ui_statuses[1], (PI_JS_MAX_UI_STATUS - 1) * sizeof(PiJsUiStatus));
            idx = PI_JS_MAX_UI_STATUS - 1;
        } else {
            jrt->ui_status_count++;
        }
    }
    snprintf(jrt->ui_statuses[idx].key, sizeof(jrt->ui_statuses[idx].key), "%s", key);
    snprintf(jrt->ui_statuses[idx].text, sizeof(jrt->ui_statuses[idx].text), "%s", text);
    StrBuf p; sb_init(&p);
    sb_puts(&p, "{\"key\":"); json_write_escaped(&p, jrt->ui_statuses[idx].key);
    sb_puts(&p, ",\"text\":"); json_write_escaped(&p, jrt->ui_statuses[idx].text);
    sb_putc(&p, '}');
    js_ext_emit_ui_change(jrt, "status", jrt->ui_statuses[idx].key, p.data);
    sb_free(&p);
    free(key); free(text);
    return JS_UNDEFINED;
}

static size_t js_val_to_widget_lines(JSContext *ctx, JSValueConst val, char ***out_lines) {
    *out_lines = NULL;
    char **lines = NULL;
    size_t n = 0;
    if (JS_IsArray(val)) {
        JSValue jlen = JS_GetPropertyStr(ctx, val, "length");
        uint32_t alen = 0;
        (void)JS_ToUint32(ctx, &alen, jlen);
        JS_FreeValue(ctx, jlen);
        if (alen > PI_JS_MAX_WIDGET_LINES) alen = PI_JS_MAX_WIDGET_LINES;
        if (alen > 0) {
            lines = (char **)calloc(alen, sizeof(char *));
            if (lines) {
                for (uint32_t i = 0; i < alen; i++) {
                    JSValue it = JS_GetPropertyUint32(ctx, val, i);
                    char *raw = js_val_to_cstr(ctx, it);
                    lines[n++] = sanitize_ui_text(raw);
                    free(raw);
                    JS_FreeValue(ctx, it);
                }
            }
        }
    } else if (JS_IsString(val)) {
        char *s = js_val_to_cstr(ctx, val);
        if (s && s[0]) {
            lines = (char **)calloc(PI_JS_MAX_WIDGET_LINES, sizeof(char *));
            if (lines) {
                char *p = s;
                while (*p && n < PI_JS_MAX_WIDGET_LINES) {
                    char *nl = strchr(p, '\n');
                    if (nl) *nl = '\0';
                    lines[n++] = sanitize_ui_text(p);
                    if (!nl) break;
                    p = nl + 1;
                }
            }
        }
        free(s);
    }
    *out_lines = lines;
    return n;
}

static JSValue js_ext_ui_set_widget(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !JS_IsString(argv[0])) return JS_UNDEFINED;
    char *key = js_val_to_cstr(ctx, argv[0]);
    if (!key || !key[0]) { free(key); return JS_UNDEFINED; }

    char placement[24] = "aboveEditor";
    if (argc >= 3 && JS_IsObject(argv[2])) {
        JSValue jp = JS_GetPropertyStr(ctx, argv[2], "placement");
        if (JS_IsString(jp)) {
            char *ps = js_val_to_cstr(ctx, jp);
            if (ps && strcmp(ps, "belowEditor") == 0) snprintf(placement, sizeof(placement), "belowEditor");
            free(ps);
        }
        JS_FreeValue(ctx, jp);
    }

    if (argc < 2 || JS_IsUndefined(argv[1]) || JS_IsNull(argv[1])) {
        for (size_t i = 0; i < jrt->ui_widget_count; i++) {
            if (strcmp(jrt->ui_widgets[i].key, key) == 0) {
                js_ext_free_widget_lines(&jrt->ui_widgets[i]);
                if (i + 1 < jrt->ui_widget_count) {
                    memmove(&jrt->ui_widgets[i], &jrt->ui_widgets[i + 1], (jrt->ui_widget_count - i - 1) * sizeof(PiJsUiWidget));
                }
                jrt->ui_widget_count--;
                break;
            }
        }
        StrBuf p; sb_init(&p);
        sb_puts(&p, "{\"key\":"); json_write_escaped(&p, key);
        sb_puts(&p, ",\"placement\":"); json_write_escaped(&p, placement);
        sb_puts(&p, ",\"lines\":[]}");
        js_ext_emit_ui_change(jrt, "widget", key, p.data);
        sb_free(&p);
        free(key);
        return JS_UNDEFINED;
    }

    char **lines = NULL;
    size_t lcount = 0;
    if (JS_IsFunction(ctx, argv[1])) {
        JSValue tui_stub = JS_NewObject(ctx);
        JSValue theme_stub = JS_NewObject(ctx);
        JSValue args2[2] = { tui_stub, theme_stub };
        JSValue comp = JS_Call(ctx, argv[1], JS_UNDEFINED, 2, args2);
        JS_FreeValue(ctx, tui_stub);
        JS_FreeValue(ctx, theme_stub);
        if (JS_IsException(comp)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        } else if (JS_IsObject(comp)) {
            JSValue rfn = JS_GetPropertyStr(ctx, comp, "render");
            if (JS_IsFunction(ctx, rfn)) {
                JSValue wval = JS_NewInt32(ctx, 80);
                JSValue rendered = JS_Call(ctx, rfn, comp, 1, &wval);
                JS_FreeValue(ctx, wval);
                if (JS_IsException(rendered)) {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                } else {
                    lcount = js_val_to_widget_lines(ctx, rendered, &lines);
                }
                JS_FreeValue(ctx, rendered);
            }
            JS_FreeValue(ctx, rfn);
        }
        JS_FreeValue(ctx, comp);
    } else {
        lcount = js_val_to_widget_lines(ctx, argv[1], &lines);
    }

    size_t idx = jrt->ui_widget_count;
    for (size_t i = 0; i < jrt->ui_widget_count; i++) {
        if (strcmp(jrt->ui_widgets[i].key, key) == 0) { idx = i; break; }
    }
    if (idx == jrt->ui_widget_count) {
        if (jrt->ui_widget_count >= PI_JS_MAX_UI_WIDGET) {
            js_ext_free_widget_lines(&jrt->ui_widgets[0]);
            memmove(&jrt->ui_widgets[0], &jrt->ui_widgets[1], (PI_JS_MAX_UI_WIDGET - 1) * sizeof(PiJsUiWidget));
            idx = PI_JS_MAX_UI_WIDGET - 1;
        } else {
            jrt->ui_widget_count++;
        }
    } else {
        js_ext_free_widget_lines(&jrt->ui_widgets[idx]);
    }
    snprintf(jrt->ui_widgets[idx].key, sizeof(jrt->ui_widgets[idx].key), "%s", key);
    snprintf(jrt->ui_widgets[idx].placement, sizeof(jrt->ui_widgets[idx].placement), "%s", placement);
    jrt->ui_widgets[idx].lines = lines;
    jrt->ui_widgets[idx].line_count = lcount;

    StrBuf p; sb_init(&p);
    sb_puts(&p, "{\"key\":"); json_write_escaped(&p, jrt->ui_widgets[idx].key);
    sb_puts(&p, ",\"placement\":"); json_write_escaped(&p, jrt->ui_widgets[idx].placement);
    sb_puts(&p, ",\"lines\":[");
    for (size_t i = 0; i < lcount; i++) {
        if (i > 0) sb_putc(&p, ',');
        json_write_escaped(&p, lines[i] ? lines[i] : "");
    }
    sb_puts(&p, "]}");
    js_ext_emit_ui_change(jrt, "widget", jrt->ui_widgets[idx].key, p.data);
    sb_free(&p);
    free(key);
    return JS_UNDEFINED;
}

static JSValue js_ext_ui_set_title(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt) return JS_UNDEFINED;
    if (argc < 1 || JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
        jrt->ui_title[0] = '\0';
    } else {
        char *raw_t = js_val_to_cstr(ctx, argv[0]);
        char *t = sanitize_ui_text(raw_t);
        free(raw_t);
        snprintf(jrt->ui_title, sizeof(jrt->ui_title), "%s", t ? t : "");
        free(t);
    }
    StrBuf p; sb_init(&p);
    sb_puts(&p, "{\"title\":"); json_write_escaped(&p, jrt->ui_title); sb_putc(&p, '}');
    js_ext_emit_ui_change(jrt, "title", "", p.data);
    sb_free(&p);
    return JS_UNDEFINED;
}

static JSValue js_ext_ui_set_working_message(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt) return JS_UNDEFINED;
    if (argc < 1 || JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
        jrt->ui_working_msg[0] = '\0';
    } else {
        char *raw_m = js_val_to_cstr(ctx, argv[0]);
        char *m = sanitize_ui_text(raw_m);
        free(raw_m);
        snprintf(jrt->ui_working_msg, sizeof(jrt->ui_working_msg), "%s", m ? m : "");
        free(m);
    }
    StrBuf p; sb_init(&p);
    sb_puts(&p, "{\"message\":"); json_write_escaped(&p, jrt->ui_working_msg); sb_putc(&p, '}');
    js_ext_emit_ui_change(jrt, "working_message", "", p.data);
    sb_free(&p);
    return JS_UNDEFINED;
}

static JSValue js_ext_custom_done(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *func_data) {
    (void)this_val; (void)magic;
    JS_SetPropertyStr(ctx, func_data[0], "called", JS_TRUE);
    if (argc >= 1) {
        JS_SetPropertyStr(ctx, func_data[0], "value", JS_DupValue(ctx, argv[0]));
    } else {
        JS_SetPropertyStr(ctx, func_data[0], "value", JS_UNDEFINED);
    }
    return JS_UNDEFINED;
}

static JSValue js_ext_ui_custom(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1) return JS_UNDEFINED;

    if (JS_IsFunction(ctx, argv[0])) {
        JSValue state = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, state, "called", JS_FALSE);
        JS_SetPropertyStr(ctx, state, "value", JS_UNDEFINED);
        JSValue done_fn = JS_NewCFunctionData(ctx, js_ext_custom_done, 1, 0, 1, &state);
        JSValue tui_stub = JS_NewObject(ctx);
        JSValue theme_stub = JS_NewObject(ctx);
        JSValue kb_stub = JS_NewObject(ctx);
        JSValue args4[4] = { tui_stub, theme_stub, kb_stub, done_fn };
        JSValue comp = JS_Call(ctx, argv[0], JS_UNDEFINED, 4, args4);
        JS_FreeValue(ctx, tui_stub);
        JS_FreeValue(ctx, theme_stub);
        JS_FreeValue(ctx, kb_stub);
        JS_FreeValue(ctx, done_fn);

        if (JS_IsException(comp)) {
            JSValue ex = JS_GetException(ctx);
            JS_FreeValue(ctx, ex);
            JS_FreeValue(ctx, state);
            return JS_UNDEFINED;
        }
        JSValue jcalled = JS_GetPropertyStr(ctx, state, "called");
        bool called = (JS_ToBool(ctx, jcalled) == 1);
        JS_FreeValue(ctx, jcalled);
        if (called) {
            JSValue val = JS_GetPropertyStr(ctx, state, "value");
            JS_FreeValue(ctx, comp);
            JS_FreeValue(ctx, state);
            return val;
        }
        JS_FreeValue(ctx, state);

        char *overlay_out = NULL;
        if (JS_IsObject(comp)) {
            JSValue rfn = JS_GetPropertyStr(ctx, comp, "render");
            if (JS_IsFunction(ctx, rfn)) {
                JSValue wval = JS_NewInt32(ctx, 80);
                JSValue rendered = JS_Call(ctx, rfn, comp, 1, &wval);
                JS_FreeValue(ctx, wval);
                if (!JS_IsException(rendered)) {
                    char **lines = NULL;
                    size_t ln = js_val_to_widget_lines(ctx, rendered, &lines);
                    StrBuf sb; sb_init(&sb);
                    for (size_t i = 0; i < ln; i++) {
                        if (i > 0) sb_putc(&sb, '\n');
                        sb_puts(&sb, lines[i] ? lines[i] : "");
                        free(lines[i]);
                    }
                    free(lines);
                    overlay_out = sb_take(&sb);
                } else {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                }
                JS_FreeValue(ctx, rendered);
            }
            JS_FreeValue(ctx, rfn);
        }
        JS_FreeValue(ctx, comp);
        snprintf(jrt->ui_overlay_title, sizeof(jrt->ui_overlay_title), "overlay");
        free(jrt->ui_overlay_text);
        jrt->ui_overlay_text = overlay_out ? pi_strdup(overlay_out) : pi_strdup("");
        StrBuf p; sb_init(&p);
        sb_puts(&p, "{\"title\":\"overlay\",\"text\":");
        json_write_escaped(&p, jrt->ui_overlay_text);
        sb_putc(&p, '}');
        js_ext_emit_ui_change(jrt, "overlay", "overlay", p.data);
        sb_free(&p);
        JSValue ret = JS_NewString(ctx, overlay_out ? overlay_out : "");
        free(overlay_out);
        return ret;
    }

    if (JS_IsObject(argv[0])) {
        JSValue jopts = JS_GetPropertyStr(ctx, argv[0], "options");
        if (JS_IsArray(jopts)) {
            JSValue jtitle = JS_GetPropertyStr(ctx, argv[0], "title");
            JSValue a2[2] = { JS_IsString(jtitle) ? jtitle : JS_NewString(ctx, "Select"), jopts };
            JSValue sel_res = js_ext_ui_select(ctx, JS_UNDEFINED, 2, a2);
            if (!JS_IsString(jtitle)) JS_FreeValue(ctx, a2[0]);
            JS_FreeValue(ctx, jtitle);
            JS_FreeValue(ctx, jopts);
            return sel_res;
        }
        JS_FreeValue(ctx, jopts);

        JSValue jtitle = JS_GetPropertyStr(ctx, argv[0], "title");
        char *title = JS_IsString(jtitle) ? js_val_to_cstr(ctx, jtitle) : pi_strdup("overlay");
        JS_FreeValue(ctx, jtitle);
        JSValue jlines = JS_GetPropertyStr(ctx, argv[0], "lines");
        char **lines = NULL;
        size_t ln = js_val_to_widget_lines(ctx, jlines, &lines);
        JS_FreeValue(ctx, jlines);
        StrBuf sb; sb_init(&sb);
        for (size_t i = 0; i < ln; i++) {
            if (i > 0) sb_putc(&sb, '\n');
            sb_puts(&sb, lines[i] ? lines[i] : "");
            free(lines[i]);
        }
        free(lines);
        snprintf(jrt->ui_overlay_title, sizeof(jrt->ui_overlay_title), "%s", title ? title : "overlay");
        free(jrt->ui_overlay_text);
        jrt->ui_overlay_text = sb_take(&sb);
        StrBuf p; sb_init(&p);
        sb_puts(&p, "{\"title\":"); json_write_escaped(&p, jrt->ui_overlay_title);
        sb_puts(&p, ",\"text\":"); json_write_escaped(&p, jrt->ui_overlay_text);
        sb_putc(&p, '}');
        js_ext_emit_ui_change(jrt, "overlay", jrt->ui_overlay_title, p.data);
        sb_free(&p);
        free(title);
        return JS_NewString(ctx, jrt->ui_overlay_text);
    }
    return JS_UNDEFINED;
}

static JSValue build_js_ext_ctx(JSContext *ctx, PiJsExtRuntime *jrt) {
    JSValue c = JS_NewObject(ctx);
    const char *cwd = (jrt && jrt->has_host && jrt->host.get_cwd) ? jrt->host.get_cwd(jrt->host.userdata) : "";
    const char *model = (jrt && jrt->has_host && jrt->host.get_model) ? jrt->host.get_model(jrt->host.userdata) : "";
    const char *prov = (jrt && jrt->has_host && jrt->host.get_provider) ? jrt->host.get_provider(jrt->host.userdata) : "";
    const char *sid = (jrt && jrt->has_host && jrt->host.get_session_id) ? jrt->host.get_session_id(jrt->host.userdata) : "";
    JS_SetPropertyStr(ctx, c, "cwd", JS_NewString(ctx, cwd ? cwd : ""));
    JS_SetPropertyStr(ctx, c, "model", JS_NewString(ctx, model ? model : ""));
    JS_SetPropertyStr(ctx, c, "provider", JS_NewString(ctx, prov ? prov : ""));
    JS_SetPropertyStr(ctx, c, "sessionId", JS_NewString(ctx, sid ? sid : ""));
    JSValue ui = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ui, "notify", JS_NewCFunction(ctx, js_ext_ui_notify, "notify", 2));
    JS_SetPropertyStr(ctx, ui, "confirm", JS_NewCFunction(ctx, js_ext_ui_confirm, "confirm", 2));
    JS_SetPropertyStr(ctx, ui, "select", JS_NewCFunction(ctx, js_ext_ui_select, "select", 2));
    JS_SetPropertyStr(ctx, ui, "input", JS_NewCFunction(ctx, js_ext_ui_input, "input", 2));
    JS_SetPropertyStr(ctx, ui, "setStatus", JS_NewCFunction(ctx, js_ext_ui_set_status, "setStatus", 2));
    JS_SetPropertyStr(ctx, ui, "setWidget", JS_NewCFunction(ctx, js_ext_ui_set_widget, "setWidget", 3));
    JS_SetPropertyStr(ctx, ui, "setTitle", JS_NewCFunction(ctx, js_ext_ui_set_title, "setTitle", 1));
    JS_SetPropertyStr(ctx, ui, "setWorkingMessage", JS_NewCFunction(ctx, js_ext_ui_set_working_message, "setWorkingMessage", 1));
    JS_SetPropertyStr(ctx, ui, "custom", JS_NewCFunction(ctx, js_ext_ui_custom, "custom", 2));
    JS_SetPropertyStr(ctx, c, "ui", ui);
    return c;
}

static JSValue js_ext_register_tool(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !JS_IsObject(argv[0])) return JS_UNDEFINED;

    JSValue jname = JS_GetPropertyStr(ctx, argv[0], "name");
    JSValue jdesc = JS_GetPropertyStr(ctx, argv[0], "description");
    JSValue jparams = JS_GetPropertyStr(ctx, argv[0], "parameters");
    JSValue jro = JS_GetPropertyStr(ctx, argv[0], "readonly");
    JSValue jexec = JS_GetPropertyStr(ctx, argv[0], "execute");

    if (!JS_IsString(jname) || !JS_IsFunction(ctx, jexec)) {
        JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc);
        JS_FreeValue(ctx, jparams); JS_FreeValue(ctx, jro); JS_FreeValue(ctx, jexec);
        return JS_ThrowTypeError(ctx, "registerTool requires string name and execute function");
    }

    if (jrt->tool_count == jrt->tool_cap) {
        size_t ncap = jrt->tool_cap ? jrt->tool_cap * 2 : 8;
        PiJsToolEntry *nt = (PiJsToolEntry *)realloc(jrt->tools, ncap * sizeof(PiJsToolEntry));
        if (!nt) {
            JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc);
            JS_FreeValue(ctx, jparams); JS_FreeValue(ctx, jro); JS_FreeValue(ctx, jexec);
            return JS_EXCEPTION;
        }
        jrt->tools = nt;
        jrt->tool_cap = ncap;
    }

    PiJsToolEntry *ent = &jrt->tools[jrt->tool_count++];
    ent->name = js_val_to_cstr(ctx, jname);
    ent->description = JS_IsString(jdesc) ? js_val_to_cstr(ctx, jdesc) : pi_strdup("JS extension tool");
    ent->is_readonly = (JS_ToBool(ctx, jro) == 1);
    if (JS_IsObject(jparams) || JS_IsString(jparams)) {
        ent->params_schema = js_val_to_cstr(ctx, jparams);
    } else {
        ent->params_schema = pi_strdup("{\"type\":\"object\",\"properties\":{}}");
    }
    JSValue *fn_box = (JSValue *)malloc(sizeof(JSValue));
    *fn_box = JS_DupValue(ctx, jexec);
    ent->js_fn_opaque = fn_box;

    JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc);
    JS_FreeValue(ctx, jparams); JS_FreeValue(ctx, jro); JS_FreeValue(ctx, jexec);
    return JS_UNDEFINED;
}

static JSValue js_ext_unsub_hook(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *func_data) {
    (void)this_val; (void)argc; (void)argv; (void)magic;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    int32_t idx = -1;
    if (jrt && JS_ToInt32(ctx, &idx, func_data[0]) == 0 && idx >= 0 && (size_t)idx < jrt->hook_count) {
        jrt->hooks[idx].active = false;
    }
    return JS_UNDEFINED;
}

static JSValue js_ext_on(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 2 || !JS_IsString(argv[0]) || !JS_IsFunction(ctx, argv[1])) return JS_UNDEFINED;
    if (jrt->hook_count == jrt->hook_cap) {
        size_t ncap = jrt->hook_cap ? jrt->hook_cap * 2 : 8;
        PiJsHookEntry *nh = (PiJsHookEntry *)realloc(jrt->hooks, ncap * sizeof(PiJsHookEntry));
        if (!nh) return JS_EXCEPTION;
        jrt->hooks = nh;
        jrt->hook_cap = ncap;
    }
    size_t idx = jrt->hook_count++;
    PiJsHookEntry *he = &jrt->hooks[idx];
    he->event = js_val_to_cstr(ctx, argv[0]);
    he->active = true;
    JSValue *fn_box = (JSValue *)malloc(sizeof(JSValue));
    *fn_box = JS_DupValue(ctx, argv[1]);
    he->js_fn_opaque = fn_box;

    JSValue idx_val = JS_NewInt32(ctx, (int32_t)idx);
    JSValue unsub = JS_NewCFunctionData(ctx, js_ext_unsub_hook, 0, 0, 1, &idx_val);
    JS_FreeValue(ctx, idx_val);
    return unsub;
}

static JSValue js_ext_register_command(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1) return JS_UNDEFINED;

    JSValue jname = JS_UNDEFINED;
    JSValue jdesc = JS_UNDEFINED;
    JSValue jexec = JS_UNDEFINED;

    if (argc >= 2 && JS_IsString(argv[0]) && JS_IsObject(argv[1])) {
        /* Upstream 2-arg form: pi.registerCommand("name", { description, handler }) */
        jname = JS_DupValue(ctx, argv[0]);
        jdesc = JS_GetPropertyStr(ctx, argv[1], "description");
        jexec = JS_GetPropertyStr(ctx, argv[1], "handler");
        if (!JS_IsFunction(ctx, jexec)) {
            JS_FreeValue(ctx, jexec);
            jexec = JS_GetPropertyStr(ctx, argv[1], "execute");
        }
    } else if (JS_IsObject(argv[0])) {
        /* Legacy 1-arg form: pi.registerCommand({ name, description, execute }) */
        jname = JS_GetPropertyStr(ctx, argv[0], "name");
        jdesc = JS_GetPropertyStr(ctx, argv[0], "description");
        jexec = JS_GetPropertyStr(ctx, argv[0], "execute");
        if (!JS_IsFunction(ctx, jexec)) {
            JS_FreeValue(ctx, jexec);
            jexec = JS_GetPropertyStr(ctx, argv[0], "handler");
        }
    }

    if (!JS_IsString(jname) || !JS_IsFunction(ctx, jexec)) {
        JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc); JS_FreeValue(ctx, jexec);
        return JS_ThrowTypeError(ctx, "registerCommand requires string name and handler/execute function");
    }
    if (jrt->cmd_count == jrt->cmd_cap) {
        size_t ncap = jrt->cmd_cap ? jrt->cmd_cap * 2 : 8;
        PiJsCmdEntry *nc = (PiJsCmdEntry *)realloc(jrt->commands, ncap * sizeof(PiJsCmdEntry));
        if (!nc) {
            JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc); JS_FreeValue(ctx, jexec);
            return JS_EXCEPTION;
        }
        jrt->commands = nc;
        jrt->cmd_cap = ncap;
    }
    PiJsCmdEntry *ce = &jrt->commands[jrt->cmd_count++];
    ce->name = js_val_to_cstr(ctx, jname);
    ce->description = JS_IsString(jdesc) ? js_val_to_cstr(ctx, jdesc) : pi_strdup("JS extension command");
    JSValue *fn_box = (JSValue *)malloc(sizeof(JSValue));
    *fn_box = JS_DupValue(ctx, jexec);
    ce->js_fn_opaque = fn_box;
    JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc); JS_FreeValue(ctx, jexec);
    return JS_UNDEFINED;
}

static JSValue js_ext_register_rpc_command(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1) return JS_UNDEFINED;

    JSValue jname = JS_UNDEFINED;
    JSValue jdesc = JS_UNDEFINED;
    JSValue jexec = JS_UNDEFINED;

    if (argc >= 2 && JS_IsString(argv[0]) && JS_IsFunction(ctx, argv[1])) {
        jname = JS_DupValue(ctx, argv[0]);
        jexec = JS_DupValue(ctx, argv[1]);
    } else if (argc >= 2 && JS_IsString(argv[0]) && JS_IsObject(argv[1])) {
        jname = JS_DupValue(ctx, argv[0]);
        jdesc = JS_GetPropertyStr(ctx, argv[1], "description");
        jexec = JS_GetPropertyStr(ctx, argv[1], "handler");
        if (!JS_IsFunction(ctx, jexec)) {
            JS_FreeValue(ctx, jexec);
            jexec = JS_GetPropertyStr(ctx, argv[1], "execute");
        }
    } else if (JS_IsObject(argv[0])) {
        jname = JS_GetPropertyStr(ctx, argv[0], "name");
        jdesc = JS_GetPropertyStr(ctx, argv[0], "description");
        jexec = JS_GetPropertyStr(ctx, argv[0], "execute");
        if (!JS_IsFunction(ctx, jexec)) {
            JS_FreeValue(ctx, jexec);
            jexec = JS_GetPropertyStr(ctx, argv[0], "handler");
        }
    }

    if (!JS_IsString(jname) || !JS_IsFunction(ctx, jexec)) {
        JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc); JS_FreeValue(ctx, jexec);
        return JS_ThrowTypeError(ctx, "registerRpcCommand requires string name and function handler");
    }
    if (jrt->rpc_cmd_count == jrt->rpc_cmd_cap) {
        size_t ncap = jrt->rpc_cmd_cap ? jrt->rpc_cmd_cap * 2 : 8;
        PiJsRpcCmdEntry *nr = (PiJsRpcCmdEntry *)realloc(jrt->rpc_commands, ncap * sizeof(PiJsRpcCmdEntry));
        if (!nr) {
            JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc); JS_FreeValue(ctx, jexec);
            return JS_EXCEPTION;
        }
        jrt->rpc_commands = nr;
        jrt->rpc_cmd_cap = ncap;
    }
    PiJsRpcCmdEntry *re = &jrt->rpc_commands[jrt->rpc_cmd_count++];
    re->name = js_val_to_cstr(ctx, jname);
    re->description = JS_IsString(jdesc) ? js_val_to_cstr(ctx, jdesc) : pi_strdup("JS RPC command");
    JSValue *fn_box = (JSValue *)malloc(sizeof(JSValue));
    *fn_box = JS_DupValue(ctx, jexec);
    re->js_fn_opaque = fn_box;
    JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc); JS_FreeValue(ctx, jexec);
    return JS_UNDEFINED;
}

static JSValue js_ext_append_entry(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    if (!jrt->has_host || !jrt->host.append_custom_entry) return JS_FALSE;
    char *ctype = js_val_to_cstr(ctx, argv[0]);
    char *data_json = NULL;
    if (argc >= 2 && !JS_IsUndefined(argv[1])) {
        JSValue jstr = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
        if (!JS_IsException(jstr) && JS_IsString(jstr)) {
            data_json = js_val_to_cstr(ctx, jstr);
        } else if (JS_IsException(jstr)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        JS_FreeValue(ctx, jstr);
    }
    bool ok = jrt->host.append_custom_entry(ctype, data_json ? data_json : "null", jrt->host.userdata);
    free(ctype);
    free(data_json);
    return JS_NewBool(ctx, ok ? 1 : 0);
}

static JSValue js_ext_set_session_name(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !JS_IsString(argv[0])) return JS_UNDEFINED;
    if (jrt->has_host && jrt->host.set_session_name) {
        char *nm = js_val_to_cstr(ctx, argv[0]);
        jrt->host.set_session_name(nm, jrt->host.userdata);
        free(nm);
    }
    return JS_UNDEFINED;
}

static JSValue js_ext_get_session_name(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || !jrt->has_host || !jrt->host.get_session_name) return JS_UNDEFINED;
    const char *nm = jrt->host.get_session_name(jrt->host.userdata);
    return (nm && nm[0]) ? JS_NewString(ctx, nm) : JS_UNDEFINED;
}

static JSValue js_ext_get_thinking(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || !jrt->has_host || !jrt->host.get_thinking) return JS_NewString(ctx, "off");
    const char *lvl = jrt->host.get_thinking(jrt->host.userdata);
    return JS_NewString(ctx, lvl ? lvl : "off");
}

static JSValue js_ext_set_thinking(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !JS_IsString(argv[0])) return JS_FALSE;
    if (!jrt->has_host || !jrt->host.set_thinking) return JS_FALSE;
    char *lvl = js_val_to_cstr(ctx, argv[0]);
    bool ok = jrt->host.set_thinking(lvl, jrt->host.userdata);
    free(lvl);
    return JS_NewBool(ctx, ok ? 1 : 0);
}

static JSValue js_ext_exec(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(ctx, "pi.exec requires command string");
    }
    char *cmd = js_val_to_cstr(ctx, argv[0]);
    bool has_args_arr = (argc >= 2 && JS_IsArray(argv[1]));
    JSValue opts = JS_UNDEFINED;
    if (has_args_arr && argc >= 3 && JS_IsObject(argv[2])) opts = argv[2];
    else if (!has_args_arr && argc >= 2 && JS_IsObject(argv[1])) opts = argv[1];

    int timeout_ms = 30000;
    const char *run_cwd = (jrt->has_host && jrt->host.get_cwd) ? jrt->host.get_cwd(jrt->host.userdata) : NULL;
    char *cwd_owned = NULL;
    if (JS_IsObject(opts)) {
        JSValue jt = JS_GetPropertyStr(ctx, opts, "timeout");
        int32_t tv = 0;
        if (JS_IsNumber(jt) && JS_ToInt32(ctx, &tv, jt) == 0 && tv > 0) timeout_ms = tv;
        JS_FreeValue(ctx, jt);
        JSValue jc = JS_GetPropertyStr(ctx, opts, "cwd");
        if (JS_IsString(jc)) {
            cwd_owned = js_val_to_cstr(ctx, jc);
            run_cwd = cwd_owned;
        }
        JS_FreeValue(ctx, jc);
    }
    if (timeout_ms < 100) timeout_ms = 100;
    if (timeout_ms > 120000) timeout_ms = 120000;

    char **exec_argv = NULL;
    size_t exec_argc = 0;
    if (has_args_arr) {
        JSValue jlen = JS_GetPropertyStr(ctx, argv[1], "length");
        uint32_t alen = 0;
        (void)JS_ToUint32(ctx, &alen, jlen);
        JS_FreeValue(ctx, jlen);
        exec_argv = (char **)calloc((size_t)alen + 2, sizeof(char *));
        exec_argv[exec_argc++] = pi_strdup(cmd);
        for (uint32_t i = 0; i < alen; i++) {
            JSValue it = JS_GetPropertyUint32(ctx, argv[1], i);
            exec_argv[exec_argc++] = js_val_to_cstr(ctx, it);
            JS_FreeValue(ctx, it);
        }
        exec_argv[exec_argc] = NULL;
    } else {
        exec_argv = (char **)calloc(4, sizeof(char *));
        exec_argv[0] = pi_strdup("/bin/sh");
        exec_argv[1] = pi_strdup("-c");
        exec_argv[2] = pi_strdup(cmd);
        exec_argv[3] = NULL;
        exec_argc = 3;
    }
    free(cmd);

    int out_p[2], err_p[2];
    if (pipe(out_p) != 0) {
        for (size_t i = 0; i < exec_argc; i++) free(exec_argv[i]);
        free(exec_argv); free(cwd_owned);
        return JS_ThrowInternalError(ctx, "pipe failed");
    }
    if (pipe(err_p) != 0) {
        close(out_p[0]); close(out_p[1]);
        for (size_t i = 0; i < exec_argc; i++) free(exec_argv[i]);
        free(exec_argv); free(cwd_owned);
        return JS_ThrowInternalError(ctx, "pipe failed");
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(out_p[0]); close(out_p[1]); close(err_p[0]); close(err_p[1]);
        for (size_t i = 0; i < exec_argc; i++) free(exec_argv[i]);
        free(exec_argv); free(cwd_owned);
        return JS_ThrowInternalError(ctx, "fork failed");
    }
    if (pid == 0) {
        if (setsid() < 0) (void)setpgid(0, 0);
        if (run_cwd && run_cwd[0]) { if (chdir(run_cwd) != 0) _exit(127); }
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { (void)dup2(dn, STDIN_FILENO); close(dn); }
        (void)dup2(out_p[1], STDOUT_FILENO);
        (void)dup2(err_p[1], STDERR_FILENO);
        close(out_p[0]); close(out_p[1]); close(err_p[0]); close(err_p[1]);
        execvp(exec_argv[0], exec_argv);
        fprintf(stderr, "execvp(%s) failed: %s\n", exec_argv[0], strerror(errno));
        _exit(127);
    }
    close(out_p[1]); close(err_p[1]);
    (void)fcntl(out_p[0], F_SETFL, fcntl(out_p[0], F_GETFL, 0) | O_NONBLOCK);
    (void)fcntl(err_p[0], F_SETFL, fcntl(err_p[0], F_GETFL, 0) | O_NONBLOCK);

    const size_t cap_max = 256 * 1024;
    StrBuf sb_out, sb_err;
    sb_init(&sb_out); sb_init(&sb_err);
    bool eof_out = false, eof_err = false, reaped = false, killed = false;
    int status = 0;
    int64_t deadline = pi_now_ms() + timeout_ms;
    char buf[4096];

    while (!eof_out || !eof_err || !reaped) {
        if (!eof_out) {
            for (;;) {
                ssize_t n = read(out_p[0], buf, sizeof(buf));
                if (n > 0) {
                    if (sb_out.len < cap_max) {
                        size_t take = (size_t)n;
                        if (sb_out.len + take > cap_max) take = cap_max - sb_out.len;
                        sb_putn(&sb_out, buf, take);
                    }
                } else if (n == 0) { eof_out = true; break; }
                else if (errno != EINTR) break;
            }
        }
        if (!eof_err) {
            for (;;) {
                ssize_t n = read(err_p[0], buf, sizeof(buf));
                if (n > 0) {
                    if (sb_err.len < cap_max) {
                        size_t take = (size_t)n;
                        if (sb_err.len + take > cap_max) take = cap_max - sb_err.len;
                        sb_putn(&sb_err, buf, take);
                    }
                } else if (n == 0) { eof_err = true; break; }
                else if (errno != EINTR) break;
            }
        }
        if (!reaped) {
            pid_t wp = waitpid(pid, &status, WNOHANG);
            if (wp == pid) { reaped = true; continue; }
            else if (wp < 0 && errno != EINTR) { reaped = true; break; }
        }
        if (pi_now_ms() >= deadline) {
            killed = true;
            if (kill(-pid, SIGKILL) != 0 && errno == ESRCH) (void)kill(pid, SIGKILL);
            int64_t end_ms = pi_now_ms() + 1000;
            while (pi_now_ms() < end_ms) {
                if (waitpid(pid, &status, WNOHANG) != 0) break;
                struct pollfd pf = { .fd = -1, .events = 0, .revents = 0 };
                (void)poll(&pf, 0, 20);
            }
            reaped = true;
            break;
        }
        struct pollfd pfds[2];
        int nf = 0;
        if (!eof_out) { pfds[nf].fd = out_p[0]; pfds[nf].events = POLLIN; pfds[nf].revents = 0; nf++; }
        if (!eof_err) { pfds[nf].fd = err_p[0]; pfds[nf].events = POLLIN; pfds[nf].revents = 0; nf++; }
        (void)poll(pfds, (nfds_t)nf, 25);
    }

    close(out_p[0]); close(err_p[0]);
    for (size_t i = 0; i < exec_argc; i++) free(exec_argv[i]);
    free(exec_argv);
    free(cwd_owned);

    int exit_code = killed ? 124 : (WIFEXITED(status) ? WEXITSTATUS(status) : (WIFSIGNALED(status) ? 128 + WTERMSIG(status) : -1));
    JSValue res = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, res, "code", JS_NewInt32(ctx, exit_code));
    JS_SetPropertyStr(ctx, res, "stdout", JS_NewString(ctx, sb_out.data ? sb_out.data : ""));
    JS_SetPropertyStr(ctx, res, "stderr", JS_NewString(ctx, sb_err.data ? sb_err.data : ""));
    JS_SetPropertyStr(ctx, res, "killed", JS_NewBool(ctx, killed ? 1 : 0));
    sb_free(&sb_out);
    sb_free(&sb_err);
    return res;
}

static JSValue js_ext_get_commands(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (jrt && jrt->has_host && jrt->host.list_commands_json) {
        char *j = jrt->host.list_commands_json(jrt->host.userdata);
        if (j) {
            JSValue v = JS_ParseJSON(ctx, j, strlen(j), "<commands>");
            free(j);
            if (!JS_IsException(v)) return v;
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
    JSValue arr = JS_NewArray(ctx);
    if (jrt) {
        for (size_t i = 0; i < jrt->cmd_count; i++) {
            JSValue o = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, o, "name", JS_NewString(ctx, jrt->commands[i].name ? jrt->commands[i].name : ""));
            JS_SetPropertyStr(ctx, o, "description", JS_NewString(ctx, jrt->commands[i].description ? jrt->commands[i].description : ""));
            JS_SetPropertyStr(ctx, o, "source", JS_NewString(ctx, "extension"));
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, o);
        }
    }
    return arr;
}

static JSValue js_ext_get_all_tools(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (jrt && jrt->has_host && jrt->host.list_tools_json) {
        char *j = jrt->host.list_tools_json(jrt->host.userdata);
        if (j) {
            JSValue v = JS_ParseJSON(ctx, j, strlen(j), "<tools>");
            free(j);
            if (!JS_IsException(v)) return v;
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
    JSValue arr = JS_NewArray(ctx);
    if (jrt) {
        for (size_t i = 0; i < jrt->tool_count; i++) {
            JSValue o = JS_NewObject(ctx);
            JS_SetPropertyStr(ctx, o, "name", JS_NewString(ctx, jrt->tools[i].name ? jrt->tools[i].name : ""));
            JS_SetPropertyStr(ctx, o, "description", JS_NewString(ctx, jrt->tools[i].description ? jrt->tools[i].description : ""));
            JS_SetPropertyUint32(ctx, arr, (uint32_t)i, o);
        }
    }
    return arr;
}

static JSValue js_ext_notify(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !jrt->has_host || !jrt->host.notify) return JS_UNDEFINED;
    char *level = (argc >= 2) ? js_val_to_cstr(ctx, argv[0]) : pi_strdup("info");
    char *msg = (argc >= 2) ? js_val_to_cstr(ctx, argv[1]) : js_val_to_cstr(ctx, argv[0]);
    jrt->host.notify(level, msg, jrt->host.userdata);
    free(level);
    free(msg);
    return JS_UNDEFINED;
}

static JSValue js_ext_get_usage(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    int64_t in_tok = 0, out_tok = 0, cache_read = 0, cache_write = 0;
    if (jrt && jrt->has_host && jrt->host.get_usage) {
        jrt->host.get_usage(&in_tok, &out_tok, &cache_read, &cache_write, jrt->host.userdata);
    }
    JSValue obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, obj, "inputTokens", JS_NewInt64(ctx, in_tok));
    JS_SetPropertyStr(ctx, obj, "outputTokens", JS_NewInt64(ctx, out_tok));
    JS_SetPropertyStr(ctx, obj, "cacheReadTokens", JS_NewInt64(ctx, cache_read));
    JS_SetPropertyStr(ctx, obj, "cacheWriteTokens", JS_NewInt64(ctx, cache_write));
    JS_SetPropertyStr(ctx, obj, "totalTokens", JS_NewInt64(ctx, in_tok + out_tok + cache_read + cache_write));
    return obj;
}

static JSValue js_ext_get_env(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 1 || !JS_IsString(argv[0])) return JS_UNDEFINED;
    char *name = js_val_to_cstr(ctx, argv[0]);
    if (!name || !name[0]) { free(name); return JS_UNDEFINED; }
    const char *val = getenv(name);
    free(name);
    if (!val) return JS_UNDEFINED;
    return JS_NewString(ctx, val);
}

static JSValue js_ext_call_tool(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (argc < 1 || !JS_IsString(argv[0])) {
        return JS_ThrowTypeError(ctx, "pi.callTool requires tool name string");
    }
    char *name = js_val_to_cstr(ctx, argv[0]);
    char *args_json = NULL;
    if (argc >= 2 && !JS_IsUndefined(argv[1]) && !JS_IsNull(argv[1])) {
        if (JS_IsString(argv[1])) {
            args_json = js_val_to_cstr(ctx, argv[1]);
        } else {
            JSValue jv = JS_JSONStringify(ctx, argv[1], JS_UNDEFINED, JS_UNDEFINED);
            if (!JS_IsException(jv) && JS_IsString(jv)) {
                args_json = js_val_to_cstr(ctx, jv);
            } else {
                if (JS_IsException(jv)) JS_FreeValue(ctx, JS_GetException(ctx));
                args_json = pi_strdup("{}");
            }
            JS_FreeValue(ctx, jv);
        }
    } else {
        args_json = pi_strdup("{}");
    }

    JSValue out = JS_NewObject(ctx);
    if (!jrt || !jrt->has_host || !jrt->host.call_tool) {
        JS_SetPropertyStr(ctx, out, "text", JS_NewString(ctx, "callTool unavailable"));
        JS_SetPropertyStr(ctx, out, "isError", JS_NewBool(ctx, 1));
        free(name);
        free(args_json);
        return out;
    }

    bool is_err = false;
    char *res = jrt->host.call_tool(name, args_json ? args_json : "{}", &is_err, jrt->host.userdata);
    JS_SetPropertyStr(ctx, out, "text", JS_NewString(ctx, res ? res : ""));
    JS_SetPropertyStr(ctx, out, "isError", JS_NewBool(ctx, is_err ? 1 : 0));
    free(res);
    free(name);
    free(args_json);
    return out;
}

static bool ensure_js_ext_vm(PiJsExtRuntime *jrt) {
    if (jrt->rt && jrt->ctx) return true;
    JSRuntime *rt = JS_NewRuntime();
    if (!rt) return false;
    JS_SetMemoryLimit(rt, 64ULL * 1024ULL * 1024ULL);
    JSContext *ctx = JS_NewContext(rt);
    if (!ctx) { JS_FreeRuntime(rt); return false; }
    JS_SetContextOpaque(ctx, jrt);

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue pi_obj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, pi_obj, "version", JS_NewString(ctx, PI_VERSION));
    JS_SetPropertyStr(ctx, pi_obj, "registerTool", JS_NewCFunction(ctx, js_ext_register_tool, "registerTool", 1));
    JS_SetPropertyStr(ctx, pi_obj, "registerCommand", JS_NewCFunction(ctx, js_ext_register_command, "registerCommand", 2));
    JS_SetPropertyStr(ctx, pi_obj, "registerRpcCommand", JS_NewCFunction(ctx, js_ext_register_rpc_command, "registerRpcCommand", 2));
    JS_SetPropertyStr(ctx, pi_obj, "on", JS_NewCFunction(ctx, js_ext_on, "on", 2));
    JS_SetPropertyStr(ctx, pi_obj, "appendEntry", JS_NewCFunction(ctx, js_ext_append_entry, "appendEntry", 2));
    JS_SetPropertyStr(ctx, pi_obj, "setSessionName", JS_NewCFunction(ctx, js_ext_set_session_name, "setSessionName", 1));
    JS_SetPropertyStr(ctx, pi_obj, "getSessionName", JS_NewCFunction(ctx, js_ext_get_session_name, "getSessionName", 0));
    JS_SetPropertyStr(ctx, pi_obj, "getThinkingLevel", JS_NewCFunction(ctx, js_ext_get_thinking, "getThinkingLevel", 0));
    JS_SetPropertyStr(ctx, pi_obj, "setThinkingLevel", JS_NewCFunction(ctx, js_ext_set_thinking, "setThinkingLevel", 1));
    JS_SetPropertyStr(ctx, pi_obj, "notify", JS_NewCFunction(ctx, js_ext_notify, "notify", 2));
    JS_SetPropertyStr(ctx, pi_obj, "exec", JS_NewCFunction(ctx, js_ext_exec, "exec", 3));
    JS_SetPropertyStr(ctx, pi_obj, "getCommands", JS_NewCFunction(ctx, js_ext_get_commands, "getCommands", 0));
    JS_SetPropertyStr(ctx, pi_obj, "getAllTools", JS_NewCFunction(ctx, js_ext_get_all_tools, "getAllTools", 0));
    JS_SetPropertyStr(ctx, pi_obj, "getUsage", JS_NewCFunction(ctx, js_ext_get_usage, "getUsage", 0));
    JS_SetPropertyStr(ctx, pi_obj, "getEnv", JS_NewCFunction(ctx, js_ext_get_env, "getEnv", 1));
    JS_SetPropertyStr(ctx, pi_obj, "callTool", JS_NewCFunction(ctx, js_ext_call_tool, "callTool", 2));
    JS_SetPropertyStr(ctx, global, "pi", pi_obj);
    JS_FreeValue(ctx, global);

    jrt->rt = rt;
    jrt->ctx = ctx;
    return true;
}

/* Rewrite leading/statement-start `export default ` so upstream factory extensions run in QuickJS script wrapper. */
static char *wrap_js_extension_source(const char *src, size_t len) {
    StrBuf rewritten;
    sb_init(&rewritten);
    bool at_stmt_start = true;
    for (size_t i = 0; i < len; ) {
        if (at_stmt_start) {
            if (src[i] == ' ' || src[i] == '\t' || src[i] == '\r' || src[i] == '\n') {
                sb_putc(&rewritten, src[i++]);
                continue;
            }
            if (len - i >= 15 && strncmp(src + i, "export default ", 15) == 0) {
                sb_puts(&rewritten, "module.exports = ");
                i += 15;
                at_stmt_start = false;
                continue;
            }
            if (len - i >= 2 && src[i] == '/' && src[i + 1] == '/') {
                while (i < len && src[i] != '\n') sb_putc(&rewritten, src[i++]);
                continue;
            }
        }
        char c = src[i++];
        sb_putc(&rewritten, c);
        if (c == '\n' || c == ';') at_stmt_start = true;
        else if (c != ' ' && c != '\t' && c != '\r') at_stmt_start = false;
    }

    StrBuf out;
    sb_init(&out);
    sb_puts(&out, "(function(module, exports, pi){\n");
    sb_putn(&out, rewritten.data ? rewritten.data : "", rewritten.len);
    sb_puts(&out, "\n})");
    sb_free(&rewritten);
    return sb_take(&out);
}

static void collect_js_dir(const char *dir, char ***files, size_t *count, size_t *cap) {
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (!pi_ends_with(ent->d_name, ".js")) continue;
        if (*count == *cap) {
            size_t ncap = *cap ? (*cap) * 2 : 8;
            char **nf = (char **)realloc(*files, ncap * sizeof(char *));
            if (!nf) break;
            *files = nf;
            *cap = ncap;
        }
        (*files)[(*count)++] = pi_path_join(dir, ent->d_name);
    }
    closedir(d);
}

void pi_js_ext_load_dirs(
    PiJsExtRuntime *jrt,
    const char *cwd,
    const char *const *extra_files,
    size_t extra_count
) {
    pi_js_ext_load_dirs_ex(jrt, cwd, extra_files, extra_count, false);
}

void pi_js_ext_load_dirs_ex(
    PiJsExtRuntime *jrt,
    const char *cwd,
    const char *const *extra_files,
    size_t extra_count,
    bool no_extensions
) {
    if (!jrt) return;
    char **files = NULL;
    size_t count = 0, cap = 0;

    if (!no_extensions) {
        char *home = pi_home_dir();
        char *gdir1 = pi_path_join(home, ".pi/agent/extensions");
        char *gdir2 = pi_path_join(home, ".pi/js-extensions");
        collect_js_dir(gdir1, &files, &count, &cap);
        collect_js_dir(gdir2, &files, &count, &cap);
        free(gdir1);
        free(gdir2);
        free(home);

        size_t pn = 0;
        char **pdirs = pi_packages_dirs(cwd, &pn);
        for (size_t i = 0; i < pn; i++) {
            char *pj1 = pi_path_join(pdirs[i], "js-extensions");
            char *pj2 = pi_path_join(pdirs[i], "extensions");
            collect_js_dir(pj1, &files, &count, &cap);
            collect_js_dir(pj2, &files, &count, &cap);
            free(pj1);
            free(pj2);
        }
        pi_packages_free_dirs(pdirs, pn);

        if (cwd && cwd[0]) {
            char *ldir1 = pi_path_join(cwd, ".pi/extensions");
            char *ldir2 = pi_path_join(cwd, ".pi/js-extensions");
            collect_js_dir(ldir1, &files, &count, &cap);
            collect_js_dir(ldir2, &files, &count, &cap);
            free(ldir1);
            free(ldir2);
        }
    }

    for (size_t i = 0; i < extra_count; i++) {
        if (!extra_files[i]) continue;
        /* Ignore built-in extension tokens like "builtin:codemode" (already compiled in). */
        if (pi_starts_with(extra_files[i], "builtin:")) continue;
        if (!pi_ends_with(extra_files[i], ".js")) continue;
        if (count == cap) {
            size_t ncap = cap ? cap * 2 : 8;
            char **nf = (char **)realloc(files, ncap * sizeof(char *));
            if (!nf) break;
            files = nf;
            cap = ncap;
        }
        files[count++] = pi_path_resolve(cwd, extra_files[i]);
    }

    /* Zero overhead when no JS extension files exist */
    if (count == 0) {
        free(files);
        return;
    }

    if (!ensure_js_ext_vm(jrt)) {
        for (size_t i = 0; i < count; i++) free(files[i]);
        free(files);
        return;
    }

    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue pi_obj = JS_GetPropertyStr(ctx, global, "pi");
    JS_FreeValue(ctx, global);

    for (size_t i = 0; i < count; i++) {
        size_t len = 0;
        char *src = pi_read_file(files[i], &len);
        if (src) {
            char *wrapped = wrap_js_extension_source(src, len);
            free(src);
            JSValue factory = JS_Eval(ctx, wrapped, strlen(wrapped), files[i], JS_EVAL_TYPE_GLOBAL);
            free(wrapped);
            if (JS_IsException(factory)) {
                char *e = format_exception(ctx);
                fprintf(stderr, "js-ext %s: %s\n", files[i], e);
                free(e);
            } else if (JS_IsFunction(ctx, factory)) {
                JSValue mod = JS_NewObject(ctx);
                JSValue exps = JS_NewObject(ctx);
                JS_SetPropertyStr(ctx, mod, "exports", JS_DupValue(ctx, exps));
                JSValue argv_f[3] = { mod, exps, pi_obj };
                JSValue call_res = JS_Call(ctx, factory, JS_UNDEFINED, 3, argv_f);
                if (JS_IsException(call_res)) {
                    char *e = format_exception(ctx);
                    fprintf(stderr, "js-ext %s: %s\n", files[i], e);
                    free(e);
                } else {
                    JSValue exported = JS_GetPropertyStr(ctx, mod, "exports");
                    if (JS_IsFunction(ctx, exported)) {
                        JSValue init_res = JS_Call(ctx, exported, JS_UNDEFINED, 1, &pi_obj);
                        if (JS_IsException(init_res)) {
                            char *e = format_exception(ctx);
                            fprintf(stderr, "js-ext %s init: %s\n", files[i], e);
                            free(e);
                        }
                        JS_FreeValue(ctx, init_res);
                    }
                    JS_FreeValue(ctx, exported);
                    jrt->loaded_files++;
                }
                JS_FreeValue(ctx, call_res);
                JS_FreeValue(ctx, exps);
                JS_FreeValue(ctx, mod);
            }
            JS_FreeValue(ctx, factory);
        }
        free(files[i]);
    }
    JS_FreeValue(ctx, pi_obj);
    free(files);
}

bool pi_js_ext_has_tool(const PiJsExtRuntime *jrt, const char *tool_name) {
    if (!jrt || !tool_name) return false;
    for (size_t i = 0; i < jrt->tool_count; i++) {
        if (jrt->tools[i].name && strcmp(jrt->tools[i].name, tool_name) == 0) return true;
    }
    return false;
}

bool pi_js_ext_tool_is_readonly(const PiJsExtRuntime *jrt, const char *tool_name) {
    if (!jrt || !tool_name) return false;
    for (size_t i = 0; i < jrt->tool_count; i++) {
        if (jrt->tools[i].name && strcmp(jrt->tools[i].name, tool_name) == 0) {
            return jrt->tools[i].is_readonly;
        }
    }
    return false;
}

bool pi_js_ext_has_rpc_command(const PiJsExtRuntime *jrt, const char *name) {
    if (!jrt || !name) return false;
    for (size_t i = 0; i < jrt->rpc_cmd_count; i++) {
        if (jrt->rpc_commands[i].name && strcmp(jrt->rpc_commands[i].name, name) == 0) return true;
    }
    return false;
}

static char *extract_tool_content_result(JSContext *ctx, JSValue res, bool *is_error) {
    if (JS_IsObject(res)) {
        JSValue jerr = JS_GetPropertyStr(ctx, res, "isError");
        if (JS_ToBool(ctx, jerr) == 1 && is_error) *is_error = true;
        JS_FreeValue(ctx, jerr);

        JSValue jcontent = JS_GetPropertyStr(ctx, res, "content");
        if (JS_IsArray(jcontent)) {
            JSValue jlen = JS_GetPropertyStr(ctx, jcontent, "length");
            int64_t len = 0;
            JS_ToInt64(ctx, &len, jlen);
            JS_FreeValue(ctx, jlen);
            StrBuf sb;
            sb_init(&sb);
            for (int64_t k = 0; k < len; k++) {
                JSValue item = JS_GetPropertyUint32(ctx, jcontent, (uint32_t)k);
                JSValue jtype = JS_GetPropertyStr(ctx, item, "type");
                char *itype = JS_IsString(jtype) ? js_val_to_cstr(ctx, jtype) : NULL;
                JS_FreeValue(ctx, jtype);

                if (itype && strcmp(itype, "image") == 0) {
                    JSValue jmime = JS_GetPropertyStr(ctx, item, "mimeType");
                    char *mime = JS_IsString(jmime) ? js_val_to_cstr(ctx, jmime) : NULL;
                    JS_FreeValue(ctx, jmime);
                    if (!mime || !mime[0]) {
                        free(mime);
                        JSValue jmime2 = JS_GetPropertyStr(ctx, item, "mime_type");
                        mime = JS_IsString(jmime2) ? js_val_to_cstr(ctx, jmime2) : NULL;
                        JS_FreeValue(ctx, jmime2);
                    }

                    JSValue jdata = JS_GetPropertyStr(ctx, item, "data");
                    char *b64 = JS_IsString(jdata) ? js_val_to_cstr(ctx, jdata) : NULL;
                    JS_FreeValue(ctx, jdata);

                    JSValue jpath = JS_GetPropertyStr(ctx, item, "path");
                    char *fpath = JS_IsString(jpath) ? js_val_to_cstr(ctx, jpath) : NULL;
                    JS_FreeValue(ctx, jpath);

                    if (b64 && b64[0]) {
                        const char *use_mime = (mime && mime[0]) ? mime : "image/png";
                        char img_path[1024];
                        if (pi_tool_save_image_b64(use_mime, b64, img_path, sizeof(img_path))) {
                            if (sb.len > 0) sb_putc(&sb, '\n');
                            sb_printf(&sb, "[pi-image:%s:%s]", use_mime, img_path);
                        }
                    } else if (fpath && fpath[0]) {
                        const char *inferred = pi_image_mime_for_path(fpath);
                        const char *use_mime = (mime && mime[0]) ? mime : (inferred ? inferred : "image/png");
                        if (sb.len > 0) sb_putc(&sb, '\n');
                        sb_printf(&sb, "[pi-image:%s:%s]", use_mime, fpath);
                    }
                    free(mime);
                    free(b64);
                    free(fpath);
                } else {
                    JSValue txt = JS_GetPropertyStr(ctx, item, "text");
                    if (JS_IsString(txt)) {
                        char *s = js_val_to_cstr(ctx, txt);
                        if (sb.len > 0) sb_putc(&sb, '\n');
                        sb_puts(&sb, s);
                        free(s);
                    }
                    JS_FreeValue(ctx, txt);
                }
                free(itype);
                JS_FreeValue(ctx, item);
            }
            JS_FreeValue(ctx, jcontent);
            if (sb.len > 0) return sb_take(&sb);
            sb_free(&sb);
        } else {
            JS_FreeValue(ctx, jcontent);
        }
    }
    return js_val_to_cstr(ctx, res);
}

char *pi_js_ext_exec_rpc_command(PiJsExtRuntime *jrt, const char *name, const char *params_json, bool *is_error) {
    if (is_error) *is_error = false;
    if (!jrt || !jrt->ctx || !name) {
        if (is_error) *is_error = true;
        return pi_strdup("JS extension runtime unavailable");
    }
    for (size_t i = 0; i < jrt->rpc_cmd_count; i++) {
        if (jrt->rpc_commands[i].name && strcmp(jrt->rpc_commands[i].name, name) == 0) {
            JSContext *ctx = (JSContext *)jrt->ctx;
            JSValue *fn = (JSValue *)jrt->rpc_commands[i].js_fn_opaque;
            const char *pj = (params_json && params_json[0]) ? params_json : "{}";
            JSValue arg = JS_ParseJSON(ctx, pj, strlen(pj), "<rpc>");
            if (JS_IsException(arg)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                arg = JS_NewObject(ctx);
            }
            JSValue ectx = build_js_ext_ctx(ctx, jrt);
            JSValue argv_c[2] = { arg, ectx };
            JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv_c);
            JS_FreeValue(ctx, arg);
            JS_FreeValue(ctx, ectx);
            if (JS_IsException(res)) {
                if (is_error) *is_error = true;
                char *e = format_exception(ctx);
                JS_FreeValue(ctx, res);
                return e;
            }
            char *out = JS_IsUndefined(res) ? pi_strdup("null") : js_val_to_cstr(ctx, res);
            JS_FreeValue(ctx, res);
            return out;
        }
    }
    if (is_error) *is_error = true;
    return pi_strdup("unknown JS RPC command");
}

static JSValue js_ext_tool_on_update(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *func_data) {
    (void)this_val; (void)magic;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1) return JS_UNDEFINED;
    char *cid = js_val_to_cstr(ctx, func_data[0]);
    char *tname = js_val_to_cstr(ctx, func_data[1]);
    bool dummy_err = false;
    char *partial = extract_tool_content_result(ctx, argv[0], &dummy_err);
    pi_js_ext_fire_tool_execution_update(jrt, cid, tname, partial);
    free(cid);
    free(tname);
    free(partial);
    return JS_UNDEFINED;
}

char *pi_js_ext_exec_tool(
    PiJsExtRuntime *jrt,
    const char *tool_name,
    const char *args_json,
    bool *is_error
) {
    if (is_error) *is_error = false;
    if (!jrt || !jrt->ctx || !tool_name) {
        if (is_error) *is_error = true;
        return pi_strdup("JS extension runtime unavailable");
    }
    for (size_t i = 0; i < jrt->tool_count; i++) {
        if (jrt->tools[i].name && strcmp(jrt->tools[i].name, tool_name) == 0) {
            JSContext *ctx = (JSContext *)jrt->ctx;
            JSValue *fn = (JSValue *)jrt->tools[i].js_fn_opaque;
            const char *aj = (args_json && args_json[0]) ? args_json : "{}";
            JSValue arg = JS_ParseJSON(ctx, aj, strlen(aj), "<args>");
            if (JS_IsException(arg)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                arg = JS_NewObject(ctx);
            }
            JSValue jlen = JS_GetPropertyStr(ctx, *fn, "length");
            int32_t arity = 1;
            JS_ToInt32(ctx, &arity, jlen);
            JS_FreeValue(ctx, jlen);

            JSValue res;
            if (arity >= 2) {
                /* Upstream signature: execute(toolCallId, params, signal, onUpdate, ctx) */
                char *cid = pi_rand_id();
                JSValue ectx = build_js_ext_ctx(ctx, jrt);
                JSValue cid_val = JS_NewString(ctx, cid);
                JSValue tname_val = JS_NewString(ctx, tool_name);
                JSValue upd_data[2] = { cid_val, tname_val };
                JSValue on_update = JS_NewCFunctionData(ctx, js_ext_tool_on_update, 1, 0, 2, upd_data);
                JSValue argv5[5] = { cid_val, arg, JS_NULL, on_update, ectx };
                free(cid);
                res = JS_Call(ctx, *fn, JS_UNDEFINED, 5, argv5);
                JS_FreeValue(ctx, cid_val);
                JS_FreeValue(ctx, tname_val);
                JS_FreeValue(ctx, on_update);
                JS_FreeValue(ctx, ectx);
            } else {
                res = JS_Call(ctx, *fn, JS_UNDEFINED, 1, &arg);
            }
            JS_FreeValue(ctx, arg);
            if (JS_IsException(res)) {
                if (is_error) *is_error = true;
                char *e = format_exception(ctx);
                JS_FreeValue(ctx, res);
                return e;
            }
            char *out = extract_tool_content_result(ctx, res, is_error);
            JS_FreeValue(ctx, res);
            return out;
        }
    }
    if (is_error) *is_error = true;
    return pi_strdup("unknown JS extension tool");
}

static bool apply_hook_result(JSContext *ctx, JSValue res, char **block_reason_out, StrBuf *inject_out, char **sys_override_out) {
    if (JS_IsException(res)) {
        char *e = format_exception(ctx);
        fprintf(stderr, "js-ext hook error: %s\n", e);
        free(e);
        return true;
    }
    if (!JS_IsObject(res)) return true;
    JSValue jblk = JS_GetPropertyStr(ctx, res, "block");
    bool blocked = JS_ToBool(ctx, jblk) == 1;
    JS_FreeValue(ctx, jblk);
    JSValue jinj = JS_GetPropertyStr(ctx, res, "inject");
    if (JS_IsString(jinj) && inject_out) {
        char *s = js_val_to_cstr(ctx, jinj);
        if (s && s[0]) {
            if (inject_out->len > 0) sb_putc(inject_out, '\n');
            sb_puts(inject_out, s);
        }
        free(s);
    }
    JS_FreeValue(ctx, jinj);

    /* Upstream before_agent_start support: { systemPrompt, message: { content } } */
    JSValue jsys = JS_GetPropertyStr(ctx, res, "systemPrompt");
    if (JS_IsString(jsys) && sys_override_out) {
        free(*sys_override_out);
        *sys_override_out = js_val_to_cstr(ctx, jsys);
    }
    JS_FreeValue(ctx, jsys);

    JSValue jmsg = JS_GetPropertyStr(ctx, res, "message");
    if (JS_IsObject(jmsg) && inject_out) {
        JSValue jc = JS_GetPropertyStr(ctx, jmsg, "content");
        if (JS_IsString(jc)) {
            char *s = js_val_to_cstr(ctx, jc);
            if (s && s[0]) {
                if (inject_out->len > 0) sb_putc(inject_out, '\n');
                sb_puts(inject_out, s);
            }
            free(s);
        }
        JS_FreeValue(ctx, jc);
    }
    JS_FreeValue(ctx, jmsg);

    if (blocked) {
        JSValue jrsn = JS_GetPropertyStr(ctx, res, "reason");
        if (block_reason_out) {
            *block_reason_out = JS_IsString(jrsn) ? js_val_to_cstr(ctx, jrsn) : pi_strdup("blocked by JS extension");
        }
        JS_FreeValue(ctx, jrsn);
        return false;
    }
    return true;
}

static void fire_simple_event(PiJsExtRuntime *jrt, const char *event_name, JSValue ev) {
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event) continue;
        if (strcmp(jrt->hooks[i].event, event_name) != 0) continue;
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext %s error: %s\n", event_name, e);
            free(e);
        }
        JS_FreeValue(ctx, res);
    }
    JS_FreeValue(ctx, ectx);
}

void pi_js_ext_fire_session_start(PiJsExtRuntime *jrt) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "session_start"));
    fire_simple_event(jrt, "session_start", ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_session_shutdown(PiJsExtRuntime *jrt) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "session_shutdown"));
    fire_simple_event(jrt, "session_shutdown", ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_agent_start(PiJsExtRuntime *jrt, const char *prompt) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "agent_start"));
    JS_SetPropertyStr(ctx, ev, "prompt", JS_NewString(ctx, prompt ? prompt : ""));
    fire_simple_event(jrt, "agent_start", ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_turn_start(PiJsExtRuntime *jrt, int turn) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "turn_start"));
    JS_SetPropertyStr(ctx, ev, "turnIndex", JS_NewInt32(ctx, turn));
    fire_simple_event(jrt, "turn_start", ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_turn_end(PiJsExtRuntime *jrt, int turn, const char *stop_reason) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "turn_end"));
    JS_SetPropertyStr(ctx, ev, "turnIndex", JS_NewInt32(ctx, turn));
    JS_SetPropertyStr(ctx, ev, "stopReason", JS_NewString(ctx, stop_reason ? stop_reason : "stop"));
    fire_simple_event(jrt, "turn_end", ev);
    JS_FreeValue(ctx, ev);
}

bool pi_js_ext_fire_before_turn(PiJsExtRuntime *jrt, const char *prompt, char **block_reason_out, StrBuf *inject_out, char **sys_override_out) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return true;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event) continue;
        bool is_bas = (strcmp(jrt->hooks[i].event, "before_agent_start") == 0);
        bool is_bt = (strcmp(jrt->hooks[i].event, "before_turn") == 0);
        if (!is_bas && !is_bt) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, jrt->hooks[i].event));
        JS_SetPropertyStr(ctx, ev, "prompt", JS_NewString(ctx, prompt ? prompt : ""));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        bool keep = apply_hook_result(ctx, res, block_reason_out, inject_out, sys_override_out);
        JS_FreeValue(ctx, res);
        if (!keep) {
            JS_FreeValue(ctx, ectx);
            return false;
        }
    }
    JS_FreeValue(ctx, ectx);
    return true;
}

bool pi_js_ext_fire_tool_call(PiJsExtRuntime *jrt, const char *tool_name, const char *args_json, char **block_reason_out, StrBuf *inject_out) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return true;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "tool_call") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "tool_call"));
        JS_SetPropertyStr(ctx, ev, "toolName", JS_NewString(ctx, tool_name ? tool_name : ""));
        JS_SetPropertyStr(ctx, ev, "name", JS_NewString(ctx, tool_name ? tool_name : ""));
        const char *aj = (args_json && args_json[0]) ? args_json : "{}";
        JSValue parsed = JS_ParseJSON(ctx, aj, strlen(aj), "<args>");
        if (JS_IsException(parsed)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            parsed = JS_NewObject(ctx);
        }
        JS_SetPropertyStr(ctx, ev, "input", JS_DupValue(ctx, parsed));
        JS_SetPropertyStr(ctx, ev, "args", parsed);
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        bool keep = apply_hook_result(ctx, res, block_reason_out, inject_out, NULL);
        JS_FreeValue(ctx, res);
        if (!keep) {
            JS_FreeValue(ctx, ectx);
            return false;
        }
    }
    JS_FreeValue(ctx, ectx);
    return true;
}

void pi_js_ext_fire_tool_result(PiJsExtRuntime *jrt, const char *tool_name, char **result_inout, bool *is_error_inout) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "tool_result") != 0) continue;
        const char *cur_res = (result_inout && *result_inout) ? *result_inout : "";
        bool cur_err = (is_error_inout && *is_error_inout);
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "tool_result"));
        JS_SetPropertyStr(ctx, ev, "toolName", JS_NewString(ctx, tool_name ? tool_name : ""));
        JS_SetPropertyStr(ctx, ev, "result", JS_NewString(ctx, cur_res));
        JS_SetPropertyStr(ctx, ev, "isError", JS_NewBool(ctx, cur_err ? 1 : 0));
        JSValue content_arr = JS_NewArray(ctx);
        JSValue c0 = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, c0, "type", JS_NewString(ctx, "text"));
        JS_SetPropertyStr(ctx, c0, "text", JS_NewString(ctx, cur_res));
        JS_SetPropertyUint32(ctx, content_arr, 0, c0);
        JS_SetPropertyStr(ctx, ev, "content", content_arr);

        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext tool_result error: %s\n", e);
            free(e);
        } else if (JS_IsObject(res)) {
            JSValue jerr = JS_GetPropertyStr(ctx, res, "isError");
            if (JS_IsBool(jerr) && is_error_inout) {
                *is_error_inout = (JS_ToBool(ctx, jerr) == 1);
            }
            JS_FreeValue(ctx, jerr);

            JSValue jres = JS_GetPropertyStr(ctx, res, "result");
            if (JS_IsString(jres) && result_inout) {
                char *nr = js_val_to_cstr(ctx, jres);
                free(*result_inout);
                *result_inout = nr;
            } else {
                JSValue jc = JS_GetPropertyStr(ctx, res, "content");
                if (JS_IsArray(jc) && result_inout) {
                    bool tmp_err = false;
                    char *nr = extract_tool_content_result(ctx, res, &tmp_err);
                    free(*result_inout);
                    *result_inout = nr;
                }
                JS_FreeValue(ctx, jc);
            }
            JS_FreeValue(ctx, jres);
        }
        JS_FreeValue(ctx, res);
    }
    JS_FreeValue(ctx, ectx);
}

void pi_js_ext_fire_assistant_done(PiJsExtRuntime *jrt, const char *text) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "text", JS_NewString(ctx, text ? text : ""));
    fire_simple_event(jrt, "agent_end", ev);
    fire_simple_event(jrt, "assistant_done", ev);
    JS_FreeValue(ctx, ev);
}

bool pi_js_ext_fire_input(PiJsExtRuntime *jrt, const char *text, char **transformed_out, bool *handled_out) {
    if (transformed_out) *transformed_out = NULL;
    if (handled_out) *handled_out = false;
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return true;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    char *cur = pi_strdup(text ? text : "");
    bool changed = false;

    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "input") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "input"));
        JS_SetPropertyStr(ctx, ev, "text", JS_NewString(ctx, cur));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext input error: %s\n", e);
            free(e);
            JS_FreeValue(ctx, res);
            continue;
        }
        if (JS_IsObject(res)) {
            JSValue jact = JS_GetPropertyStr(ctx, res, "action");
            const char *act = JS_IsString(jact) ? JS_ToCString(ctx, jact) : NULL;
            if (act && strcmp(act, "handled") == 0) {
                if (handled_out) *handled_out = true;
                JS_FreeCString(ctx, act);
                JS_FreeValue(ctx, jact);
                JS_FreeValue(ctx, res);
                JS_FreeValue(ctx, ectx);
                free(cur);
                return true;
            }
            if (act && strcmp(act, "transform") == 0) {
                JSValue jt = JS_GetPropertyStr(ctx, res, "text");
                if (JS_IsString(jt)) {
                    free(cur);
                    cur = js_val_to_cstr(ctx, jt);
                    changed = true;
                }
                JS_FreeValue(ctx, jt);
            }
            if (act) JS_FreeCString(ctx, act);
            JS_FreeValue(ctx, jact);
        }
        JS_FreeValue(ctx, res);
    }
    JS_FreeValue(ctx, ectx);
    if (changed && transformed_out) *transformed_out = cur;
    else free(cur);
    return true;
}

void pi_js_ext_fire_message_event(PiJsExtRuntime *jrt, const char *event_name, const char *role, const char *text) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0 || !event_name) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, event_name));
    JSValue msg = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, msg, "role", JS_NewString(ctx, role ? role : "assistant"));
    JS_SetPropertyStr(ctx, msg, "text", JS_NewString(ctx, text ? text : ""));
    JS_SetPropertyStr(ctx, ev, "message", msg);
    if (strcmp(event_name, "message_start") == 0) fire_simple_event(jrt, "message_start", ev);
    else if (strcmp(event_name, "message_update") == 0) fire_simple_event(jrt, "message_update", ev);
    else if (strcmp(event_name, "message_end") == 0) fire_simple_event(jrt, "message_end", ev);
    else fire_simple_event(jrt, event_name, ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_tool_exec_event(PiJsExtRuntime *jrt, const char *event_name, const char *tool_name, const char *args_or_res, bool is_error) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0 || !event_name) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, event_name));
    JS_SetPropertyStr(ctx, ev, "toolName", JS_NewString(ctx, tool_name ? tool_name : ""));
    JS_SetPropertyStr(ctx, ev, "isError", JS_NewBool(ctx, is_error ? 1 : 0));
    if (args_or_res) {
        JS_SetPropertyStr(ctx, ev, strcmp(event_name, "tool_execution_start") == 0 ? "args" : "result", JS_NewString(ctx, args_or_res));
    }
    if (strcmp(event_name, "tool_execution_start") == 0) fire_simple_event(jrt, "tool_execution_start", ev);
    else if (strcmp(event_name, "tool_execution_end") == 0) fire_simple_event(jrt, "tool_execution_end", ev);
    else fire_simple_event(jrt, event_name, ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_context(PiJsExtRuntime *jrt, size_t msg_count, StrBuf *inject_out) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "context") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "context"));
        JS_SetPropertyStr(ctx, ev, "messageCount", JS_NewInt32(ctx, (int32_t)msg_count));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext context error: %s\n", e);
            free(e);
        } else if (JS_IsObject(res) && inject_out) {
            JSValue jn = JS_GetPropertyStr(ctx, res, "inject");
            if (JS_IsString(jn)) {
                char *s = js_val_to_cstr(ctx, jn);
                if (s && s[0]) {
                    if (inject_out->len > 0) sb_putc(inject_out, '\n');
                    sb_puts(inject_out, s);
                }
                free(s);
            }
            JS_FreeValue(ctx, jn);
        }
        JS_FreeValue(ctx, res);
    }
    JS_FreeValue(ctx, ectx);
}

void pi_js_ext_fire_model_select(PiJsExtRuntime *jrt, const char *prov, const char *model, const char *prev_prov, const char *prev_model) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "model_select"));
    JS_SetPropertyStr(ctx, ev, "provider", JS_NewString(ctx, prov ? prov : ""));
    JS_SetPropertyStr(ctx, ev, "model", JS_NewString(ctx, model ? model : ""));
    JS_SetPropertyStr(ctx, ev, "previousProvider", JS_NewString(ctx, prev_prov ? prev_prov : ""));
    JS_SetPropertyStr(ctx, ev, "previousModel", JS_NewString(ctx, prev_model ? prev_model : ""));
    fire_simple_event(jrt, "model_select", ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_thinking_select(PiJsExtRuntime *jrt, const char *level, const char *prev_level) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "thinking_level_select"));
    JS_SetPropertyStr(ctx, ev, "level", JS_NewString(ctx, level ? level : "off"));
    JS_SetPropertyStr(ctx, ev, "previousLevel", JS_NewString(ctx, prev_level ? prev_level : "off"));
    fire_simple_event(jrt, "thinking_level_select", ev);
    JS_FreeValue(ctx, ev);
}

bool pi_js_ext_fire_session_before(PiJsExtRuntime *jrt, const char *event_name, const char *detail) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0 || !event_name) return true;
    const char *match_ev = event_name;
    if (strcmp(event_name, "session_before_tree") == 0) match_ev = "session_before_tree";
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, match_ev) != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, event_name));
        JS_SetPropertyStr(ctx, ev, "detail", JS_NewString(ctx, detail ? detail : ""));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext %s error: %s\n", event_name, e);
            free(e);
            JS_FreeValue(ctx, res);
            continue;
        }
        if (JS_IsObject(res)) {
            JSValue jcan = JS_GetPropertyStr(ctx, res, "cancel");
            bool cancel = (JS_ToBool(ctx, jcan) == 1);
            JS_FreeValue(ctx, jcan);
            if (cancel) {
                JS_FreeValue(ctx, res);
                JS_FreeValue(ctx, ectx);
                return false;
            }
        }
        JS_FreeValue(ctx, res);
    }
    JS_FreeValue(ctx, ectx);
    return true;
}

void pi_js_ext_fire_session_event(PiJsExtRuntime *jrt, const char *event_name, const char *detail) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0 || !event_name) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, event_name));
    JS_SetPropertyStr(ctx, ev, "detail", JS_NewString(ctx, detail ? detail : ""));
    if (strcmp(event_name, "session_compact") == 0) fire_simple_event(jrt, "session_compact", ev);
    else if (strcmp(event_name, "session_compact_failed") == 0) fire_simple_event(jrt, "session_compact_failed", ev);
    else if (strcmp(event_name, "session_info_changed") == 0) fire_simple_event(jrt, "session_info_changed", ev);
    else if (strcmp(event_name, "session_before_compact") == 0) fire_simple_event(jrt, "session_before_compact", ev);
    else if (strcmp(event_name, "session_before_fork") == 0) fire_simple_event(jrt, "session_before_fork", ev);
    else if (strcmp(event_name, "session_before_switch") == 0) fire_simple_event(jrt, "session_before_switch", ev);
    else if (strcmp(event_name, "session_before_tree") == 0) fire_simple_event(jrt, "session_before_tree", ev);
    else if (strcmp(event_name, "session_tree") == 0) fire_simple_event(jrt, "session_tree", ev);
    else if (strcmp(event_name, "user_bash") == 0) fire_simple_event(jrt, "user_bash", ev);
    else fire_simple_event(jrt, event_name, ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_context_with_system(PiJsExtRuntime *jrt, size_t msg_count, const char *sys_prompt, char **sys_override_out) {
    if (sys_override_out) *sys_override_out = NULL;
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "context_with_system") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "context_with_system"));
        JS_SetPropertyStr(ctx, ev, "messageCount", JS_NewInt32(ctx, (int32_t)msg_count));
        JS_SetPropertyStr(ctx, ev, "systemPrompt", JS_NewString(ctx, sys_prompt ? sys_prompt : ""));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext context_with_system error: %s\n", e);
            free(e);
        } else if (JS_IsObject(res) && sys_override_out) {
            JSValue js = JS_GetPropertyStr(ctx, res, "systemPrompt");
            if (JS_IsString(js)) {
                free(*sys_override_out);
                *sys_override_out = js_val_to_cstr(ctx, js);
            }
            JS_FreeValue(ctx, js);
        }
        JS_FreeValue(ctx, res);
    }
    JS_FreeValue(ctx, ectx);
}

void pi_js_ext_fire_provider_event(PiJsExtRuntime *jrt, const char *event_name, const char *provider, const char *model, bool ok) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0 || !event_name) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, event_name));
    JS_SetPropertyStr(ctx, ev, "provider", JS_NewString(ctx, provider ? provider : ""));
    JS_SetPropertyStr(ctx, ev, "model", JS_NewString(ctx, model ? model : ""));
    JS_SetPropertyStr(ctx, ev, "ok", JS_NewBool(ctx, ok ? 1 : 0));
    if (strcmp(event_name, "before_provider_request") == 0) fire_simple_event(jrt, "before_provider_request", ev);
    else if (strcmp(event_name, "after_provider_response") == 0) fire_simple_event(jrt, "after_provider_response", ev);
    else fire_simple_event(jrt, event_name, ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_lifecycle_event(PiJsExtRuntime *jrt, const char *event_name, const char *detail) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0 || !event_name) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, event_name));
    JS_SetPropertyStr(ctx, ev, "detail", JS_NewString(ctx, detail ? detail : ""));
    if (strcmp(event_name, "agent_before_settle") == 0) fire_simple_event(jrt, "agent_before_settle", ev);
    else if (strcmp(event_name, "agent_settled") == 0) fire_simple_event(jrt, "agent_settled", ev);
    else if (strcmp(event_name, "ui_prompt_start") == 0) fire_simple_event(jrt, "ui_prompt_start", ev);
    else if (strcmp(event_name, "ui_prompt_end") == 0) fire_simple_event(jrt, "ui_prompt_end", ev);
    else if (strcmp(event_name, "resources_discover") == 0) fire_simple_event(jrt, "resources_discover", ev);
    else if (strcmp(event_name, "mcp_servers_change") == 0) fire_simple_event(jrt, "mcp_servers_change", ev);
    else fire_simple_event(jrt, event_name, ev);
    JS_FreeValue(ctx, ev);
}

bool pi_js_ext_fire_before_settle(PiJsExtRuntime *jrt, const char *stop_reason, const char *assistant_text, char **nudge_out) {
    if (nudge_out) *nudge_out = NULL;
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return true;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "agent_before_settle") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "agent_before_settle"));
        JS_SetPropertyStr(ctx, ev, "detail", JS_NewString(ctx, stop_reason ? stop_reason : "stop"));
        JS_SetPropertyStr(ctx, ev, "stopReason", JS_NewString(ctx, stop_reason ? stop_reason : "stop"));
        JS_SetPropertyStr(ctx, ev, "text", JS_NewString(ctx, assistant_text ? assistant_text : ""));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext agent_before_settle error: %s\n", e);
            free(e);
            JS_FreeValue(ctx, res);
            continue;
        }
        if (JS_IsObject(res)) {
            JSValue jblk = JS_GetPropertyStr(ctx, res, "block");
            bool blocked = (JS_ToBool(ctx, jblk) == 1);
            JS_FreeValue(ctx, jblk);

            JSValue jcont = JS_GetPropertyStr(ctx, res, "continue");
            bool want_cont = (JS_ToBool(ctx, jcont) == 1);
            JS_FreeValue(ctx, jcont);

            char *msg = NULL;
            JSValue jnudge = JS_GetPropertyStr(ctx, res, "nudge");
            if (JS_IsString(jnudge)) msg = js_val_to_cstr(ctx, jnudge);
            JS_FreeValue(ctx, jnudge);

            if (!msg || !msg[0]) {
                free(msg); msg = NULL;
                JSValue jrsn = JS_GetPropertyStr(ctx, res, "reason");
                if (JS_IsString(jrsn)) msg = js_val_to_cstr(ctx, jrsn);
                JS_FreeValue(ctx, jrsn);
            }
            if ((!msg || !msg[0]) && want_cont) {
                free(msg); msg = NULL;
                JSValue jmsg = JS_GetPropertyStr(ctx, res, "message");
                if (JS_IsString(jmsg)) msg = js_val_to_cstr(ctx, jmsg);
                JS_FreeValue(ctx, jmsg);
            }

            if (blocked || want_cont || (msg && msg[0])) {
                if (nudge_out) {
                    *nudge_out = (msg && msg[0]) ? msg : pi_strdup("blocked by extension");
                    if (*nudge_out != msg) free(msg);
                } else {
                    free(msg);
                }
                JS_FreeValue(ctx, res);
                JS_FreeValue(ctx, ectx);
                return false;
            }
            free(msg);
        }
        JS_FreeValue(ctx, res);
    }
    JS_FreeValue(ctx, ectx);
    return true;
}

bool pi_js_ext_fire_project_trust(PiJsExtRuntime *jrt, const char *cwd, bool default_trusted) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return default_trusted;
    bool trusted = default_trusted;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "project_trust") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "project_trust"));
        JS_SetPropertyStr(ctx, ev, "cwd", JS_NewString(ctx, cwd ? cwd : ""));
        JS_SetPropertyStr(ctx, ev, "trusted", JS_NewBool(ctx, trusted ? 1 : 0));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext project_trust error: %s\n", e);
            free(e);
        } else if (JS_IsObject(res)) {
            JSValue jt = JS_GetPropertyStr(ctx, res, "trusted");
            if (JS_IsBool(jt)) trusted = (JS_ToBool(ctx, jt) == 1);
            JS_FreeValue(ctx, jt);
        }
        JS_FreeValue(ctx, res);
    }
    JS_FreeValue(ctx, ectx);
    return trusted;
}

bool pi_js_ext_has_listener(const PiJsExtRuntime *jrt, const char *event_name) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0 || !event_name) return false;
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (jrt->hooks[i].active && jrt->hooks[i].event && strcmp(jrt->hooks[i].event, event_name) == 0) {
            return true;
        }
    }
    return false;
}

static char *sanitize_header_part(const char *s) {
    StrBuf sb; sb_init(&sb);
    for (const char *p = s ? s : ""; *p; p++) {
        if (*p == '\r' || *p == '\n') continue;
        sb_putc(&sb, *p);
    }
    return sb_take(&sb);
}

static bool is_blocked_ext_header(const char *name) {
    static const char *const kBlocked[] = {
        "host", "content-length", "transfer-encoding", "connection",
        "authorization", "x-api-key", "x-goog-api-key", "api-key",
        "proxy-authorization", "cookie", NULL
    };
    if (!name || !name[0]) return true;
    for (int i = 0; kBlocked[i]; i++) {
        if (pi_strcasecmp(name, kBlocked[i]) == 0) return true;
    }
    return false;
}

static void collect_headers_from_js_obj(JSContext *ctx, JSValueConst obj, char ***hdrs, size_t *count) {
    if (!JS_IsObject(obj)) return;
    JSPropertyEnum *tab = NULL;
    uint32_t len = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &len, obj, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) return;
    for (uint32_t i = 0; i < len && *count < 16; i++) {
        const char *k = JS_AtomToCString(ctx, tab[i].atom);
        JSValue v = JS_GetProperty(ctx, obj, tab[i].atom);
        if (k && k[0] && (JS_IsString(v) || JS_IsNumber(v) || JS_IsBool(v))) {
            char *sk = sanitize_header_part(k);
            char *rawv = js_val_to_cstr(ctx, v);
            char *sv = sanitize_header_part(rawv);
            free(rawv);
            if (sk[0] && !strchr(sk, ':') && !is_blocked_ext_header(sk)) {
                StrBuf line; sb_init(&line);
                sb_printf(&line, "%s: %s", sk, sv);
                char **nh = (char **)realloc(*hdrs, (*count + 1) * sizeof(char *));
                if (nh) {
                    *hdrs = nh;
                    (*hdrs)[(*count)++] = sb_take(&line);
                } else {
                    sb_free(&line);
                }
            }
            free(sk);
            free(sv);
        }
        JS_FreeValue(ctx, v);
        if (k) JS_FreeCString(ctx, k);
    }
    for (uint32_t i = 0; i < len; i++) JS_FreeAtom(ctx, tab[i].atom);
    js_free(ctx, tab);
}

void pi_js_ext_fire_before_provider_headers(PiJsExtRuntime *jrt, const char *provider, const char *model, char ***extra_hdrs_out, size_t *extra_count_out) {
    if (extra_hdrs_out) *extra_hdrs_out = NULL;
    if (extra_count_out) *extra_count_out = 0;
    if (!pi_js_ext_has_listener(jrt, "before_provider_headers")) return;

    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    JSValue hdrs_obj = JS_NewObject(ctx);
    char **hdrs = NULL;
    size_t count = 0;

    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "before_provider_headers") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "before_provider_headers"));
        JS_SetPropertyStr(ctx, ev, "provider", JS_NewString(ctx, provider ? provider : ""));
        JS_SetPropertyStr(ctx, ev, "model", JS_NewString(ctx, model ? model : ""));
        JS_SetPropertyStr(ctx, ev, "headers", JS_DupValue(ctx, hdrs_obj));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext before_provider_headers error: %s\n", e);
            free(e);
        } else if (JS_IsObject(res)) {
            JSValue rh = JS_GetPropertyStr(ctx, res, "headers");
            if (JS_IsObject(rh)) {
                collect_headers_from_js_obj(ctx, rh, &hdrs, &count);
            }
            JS_FreeValue(ctx, rh);
        }
        JS_FreeValue(ctx, res);
    }
    collect_headers_from_js_obj(ctx, hdrs_obj, &hdrs, &count);
    JS_FreeValue(ctx, hdrs_obj);
    JS_FreeValue(ctx, ectx);

    if (extra_hdrs_out) *extra_hdrs_out = hdrs;
    else {
        for (size_t i = 0; i < count; i++) free(hdrs[i]);
        free(hdrs);
    }
    if (extra_count_out) *extra_count_out = count;
}

bool pi_js_ext_fire_cache_warming_decision(PiJsExtRuntime *jrt, const char *provider, const char *model, size_t msg_count, bool default_warm) {
    if (!pi_js_ext_has_listener(jrt, "cache_warming_decision")) return default_warm;
    bool warm = default_warm;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ectx = build_js_ext_ctx(ctx, jrt);
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].active || !jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "cache_warming_decision") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "cache_warming_decision"));
        JS_SetPropertyStr(ctx, ev, "provider", JS_NewString(ctx, provider ? provider : ""));
        JS_SetPropertyStr(ctx, ev, "model", JS_NewString(ctx, model ? model : ""));
        JS_SetPropertyStr(ctx, ev, "messageCount", JS_NewInt32(ctx, (int32_t)msg_count));
        JS_SetPropertyStr(ctx, ev, "shouldWarm", JS_NewBool(ctx, warm ? 1 : 0));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue argv2[2] = { ev, ectx };
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext cache_warming_decision error: %s\n", e);
            free(e);
        } else if (JS_IsObject(res)) {
            JSValue jw = JS_GetPropertyStr(ctx, res, "warm");
            if (JS_IsBool(jw)) warm = (JS_ToBool(ctx, jw) == 1);
            JS_FreeValue(ctx, jw);
            JSValue jcan = JS_GetPropertyStr(ctx, res, "cancel");
            if (JS_IsBool(jcan) && JS_ToBool(ctx, jcan) == 1) warm = false;
            JS_FreeValue(ctx, jcan);
            JSValue jact = JS_GetPropertyStr(ctx, res, "action");
            if (JS_IsString(jact)) {
                const char *a = JS_ToCString(ctx, jact);
                if (a && strcmp(a, "skip") == 0) warm = false;
                else if (a && strcmp(a, "warm") == 0) warm = true;
                if (a) JS_FreeCString(ctx, a);
            }
            JS_FreeValue(ctx, jact);
        }
        JS_FreeValue(ctx, res);
    }
    JS_FreeValue(ctx, ectx);
    return warm;
}

void pi_js_ext_fire_provider_stream_event(PiJsExtRuntime *jrt, const char *provider, const char *model, const char *sse_event, const char *data_json) {
    if (!pi_js_ext_has_listener(jrt, "provider_stream_event")) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "provider_stream_event"));
    JS_SetPropertyStr(ctx, ev, "provider", JS_NewString(ctx, provider ? provider : ""));
    JS_SetPropertyStr(ctx, ev, "model", JS_NewString(ctx, model ? model : ""));
    JS_SetPropertyStr(ctx, ev, "event", JS_NewString(ctx, sse_event ? sse_event : ""));
    const char *dj = data_json ? data_json : "";
    JSValue parsed = (dj[0] == '{' || dj[0] == '[') ? JS_ParseJSON(ctx, dj, strlen(dj), "<sse>") : JS_EXCEPTION;
    if (JS_IsException(parsed)) {
        if (dj[0] == '{' || dj[0] == '[') JS_FreeValue(ctx, JS_GetException(ctx));
        parsed = JS_NewString(ctx, dj);
    }
    JS_SetPropertyStr(ctx, ev, "data", parsed);
    fire_simple_event(jrt, "provider_stream_event", ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_fire_tool_execution_update(PiJsExtRuntime *jrt, const char *tool_call_id, const char *tool_name, const char *partial_text) {
    if (!pi_js_ext_has_listener(jrt, "tool_execution_update")) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    JSValue ev = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ev, "type", JS_NewString(ctx, "tool_execution_update"));
    JS_SetPropertyStr(ctx, ev, "toolCallId", JS_NewString(ctx, tool_call_id ? tool_call_id : ""));
    JS_SetPropertyStr(ctx, ev, "toolName", JS_NewString(ctx, tool_name ? tool_name : ""));
    JSValue pr = JS_NewObject(ctx);
    JSValue arr = JS_NewArray(ctx);
    JSValue c0 = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, c0, "type", JS_NewString(ctx, "text"));
    JS_SetPropertyStr(ctx, c0, "text", JS_NewString(ctx, partial_text ? partial_text : ""));
    JS_SetPropertyUint32(ctx, arr, 0, c0);
    JS_SetPropertyStr(ctx, pr, "content", arr);
    JS_SetPropertyStr(ctx, ev, "partialResult", pr);
    fire_simple_event(jrt, "tool_execution_update", ev);
    JS_FreeValue(ctx, ev);
}

void pi_js_ext_format_status_bar(const PiJsExtRuntime *jrt, StrBuf *out) {
    if (!jrt || !out || jrt->ui_status_count == 0) return;
    for (size_t i = 0; i < jrt->ui_status_count; i++) {
        if (out->len > 0) sb_puts(out, " | ");
        sb_puts(out, jrt->ui_statuses[i].text);
    }
}

size_t pi_js_ext_collect_widget_lines(const PiJsExtRuntime *jrt, const char *placement, const char **out_lines, size_t max_lines) {
    if (!jrt || !out_lines || max_lines == 0) return 0;
    const char *want = (placement && placement[0]) ? placement : "aboveEditor";
    size_t n = 0;
    for (size_t i = 0; i < jrt->ui_widget_count && n < max_lines; i++) {
        const char *pl = jrt->ui_widgets[i].placement[0] ? jrt->ui_widgets[i].placement : "aboveEditor";
        if (strcmp(pl, want) != 0) continue;
        for (size_t j = 0; j < jrt->ui_widgets[i].line_count && n < max_lines; j++) {
            out_lines[n++] = jrt->ui_widgets[i].lines[j] ? jrt->ui_widgets[i].lines[j] : "";
        }
    }
    return n;
}

char *pi_js_ext_get_ui_snapshot_json(const PiJsExtRuntime *jrt) {
    StrBuf sb; sb_init(&sb);
    sb_puts(&sb, "{\"statuses\":{");
    if (jrt) {
        for (size_t i = 0; i < jrt->ui_status_count; i++) {
            if (i > 0) sb_putc(&sb, ',');
            json_write_escaped(&sb, jrt->ui_statuses[i].key);
            sb_putc(&sb, ':');
            json_write_escaped(&sb, jrt->ui_statuses[i].text);
        }
    }
    sb_puts(&sb, "},\"widgets\":[");
    if (jrt) {
        for (size_t i = 0; i < jrt->ui_widget_count; i++) {
            if (i > 0) sb_putc(&sb, ',');
            sb_puts(&sb, "{\"key\":");
            json_write_escaped(&sb, jrt->ui_widgets[i].key);
            sb_puts(&sb, ",\"placement\":");
            json_write_escaped(&sb, jrt->ui_widgets[i].placement);
            sb_puts(&sb, ",\"lines\":[");
            for (size_t j = 0; j < jrt->ui_widgets[i].line_count; j++) {
                if (j > 0) sb_putc(&sb, ',');
                json_write_escaped(&sb, jrt->ui_widgets[i].lines[j] ? jrt->ui_widgets[i].lines[j] : "");
            }
            sb_puts(&sb, "]}");
        }
    }
    sb_puts(&sb, "],\"title\":");
    json_write_escaped(&sb, (jrt && jrt->ui_title[0]) ? jrt->ui_title : "");
    sb_puts(&sb, ",\"working_message\":");
    json_write_escaped(&sb, (jrt && jrt->ui_working_msg[0]) ? jrt->ui_working_msg : "");
    sb_puts(&sb, ",\"overlay\":{\"title\":");
    json_write_escaped(&sb, (jrt && jrt->ui_overlay_title[0]) ? jrt->ui_overlay_title : "");
    sb_puts(&sb, ",\"text\":");
    json_write_escaped(&sb, (jrt && jrt->ui_overlay_text) ? jrt->ui_overlay_text : "");
    sb_puts(&sb, "}}");
    return sb_take(&sb);
}

char *pi_js_ext_run_command(PiJsExtRuntime *jrt, const char *name, const char *args, bool *found_out, bool *is_error_out) {
    if (found_out) *found_out = false;
    if (is_error_out) *is_error_out = false;
    if (!jrt || !jrt->ctx || !name) return NULL;
    for (size_t i = 0; i < jrt->cmd_count; i++) {
        if (jrt->commands[i].name && strcmp(jrt->commands[i].name, name) == 0) {
            if (found_out) *found_out = true;
            JSContext *ctx = (JSContext *)jrt->ctx;
            JSValue *fn = (JSValue *)jrt->commands[i].js_fn_opaque;
            JSValue arg = JS_NewString(ctx, args ? args : "");
            JSValue ectx = build_js_ext_ctx(ctx, jrt);
            JSValue argv2[2] = { arg, ectx };
            JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 2, argv2);
            JS_FreeValue(ctx, arg);
            JS_FreeValue(ctx, ectx);
            if (JS_IsException(res)) {
                if (is_error_out) *is_error_out = true;
                char *e = format_exception(ctx);
                JS_FreeValue(ctx, res);
                return e;
            }
            if (JS_IsUndefined(res)) { JS_FreeValue(ctx, res); return pi_strdup(""); }
            char *out = js_val_to_cstr(ctx, res);
            JS_FreeValue(ctx, res);
            return out;
        }
    }
    return NULL;
}
