#include "codemode.h"
#include "json.h"
#include "packages.h"
#include "quickjs.h"

#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    if (ctx) JS_FreeContext(ctx);
    if (rt) JS_FreeRuntime(rt);
    memset(jrt, 0, sizeof(*jrt));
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
    JS_SetPropertyStr(ctx, pi_obj, "version", JS_NewString(ctx, "0.1.0"));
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
        if (!extra_files[i] || !pi_ends_with(extra_files[i], ".js")) continue;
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
                JSValue txt = JS_GetPropertyStr(ctx, item, "text");
                if (JS_IsString(txt)) {
                    char *s = js_val_to_cstr(ctx, txt);
                    if (sb.len > 0) sb_putc(&sb, '\n');
                    sb_puts(&sb, s);
                    free(s);
                }
                JS_FreeValue(ctx, txt);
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
                JSValue argv5[5] = { JS_NewString(ctx, cid), arg, JS_NULL, JS_NULL, ectx };
                free(cid);
                res = JS_Call(ctx, *fn, JS_UNDEFINED, 5, argv5);
                JS_FreeValue(ctx, argv5[0]);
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
