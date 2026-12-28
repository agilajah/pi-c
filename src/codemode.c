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
    if (ctx) JS_FreeContext(ctx);
    if (rt) JS_FreeRuntime(rt);
    memset(jrt, 0, sizeof(*jrt));
}

static JSValue js_ext_register_tool(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !JS_IsObject(argv[0])) return JS_UNDEFINED;

    JSValue jname = JS_GetPropertyStr(ctx, argv[0], "name");
    JSValue jdesc = JS_GetPropertyStr(ctx, argv[0], "description");
    JSValue jparams = JS_GetPropertyStr(ctx, argv[0], "parameters");
    JSValue jexec = JS_GetPropertyStr(ctx, argv[0], "execute");

    if (!JS_IsString(jname) || !JS_IsFunction(ctx, jexec)) {
        JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc);
        JS_FreeValue(ctx, jparams); JS_FreeValue(ctx, jexec);
        return JS_ThrowTypeError(ctx, "registerTool requires string name and execute function");
    }

    if (jrt->tool_count == jrt->tool_cap) {
        size_t ncap = jrt->tool_cap ? jrt->tool_cap * 2 : 8;
        PiJsToolEntry *nt = (PiJsToolEntry *)realloc(jrt->tools, ncap * sizeof(PiJsToolEntry));
        if (!nt) {
            JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc);
            JS_FreeValue(ctx, jparams); JS_FreeValue(ctx, jexec);
            return JS_EXCEPTION;
        }
        jrt->tools = nt;
        jrt->tool_cap = ncap;
    }

    PiJsToolEntry *ent = &jrt->tools[jrt->tool_count++];
    ent->name = js_val_to_cstr(ctx, jname);
    ent->description = JS_IsString(jdesc) ? js_val_to_cstr(ctx, jdesc) : pi_strdup("JS extension tool");
    if (JS_IsObject(jparams)) {
        ent->params_schema = js_val_to_cstr(ctx, jparams);
    } else if (JS_IsString(jparams)) {
        ent->params_schema = js_val_to_cstr(ctx, jparams);
    } else {
        ent->params_schema = pi_strdup("{\"type\":\"object\",\"properties\":{}}");
    }
    JSValue *fn_box = (JSValue *)malloc(sizeof(JSValue));
    *fn_box = JS_DupValue(ctx, jexec);
    ent->js_fn_opaque = fn_box;

    JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc);
    JS_FreeValue(ctx, jparams); JS_FreeValue(ctx, jexec);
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
    PiJsHookEntry *he = &jrt->hooks[jrt->hook_count++];
    he->event = js_val_to_cstr(ctx, argv[0]);
    JSValue *fn_box = (JSValue *)malloc(sizeof(JSValue));
    *fn_box = JS_DupValue(ctx, argv[1]);
    he->js_fn_opaque = fn_box;
    return JS_UNDEFINED;
}

static JSValue js_ext_register_command(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    PiJsExtRuntime *jrt = (PiJsExtRuntime *)JS_GetContextOpaque(ctx);
    if (!jrt || argc < 1 || !JS_IsObject(argv[0])) return JS_UNDEFINED;
    JSValue jname = JS_GetPropertyStr(ctx, argv[0], "name");
    JSValue jdesc = JS_GetPropertyStr(ctx, argv[0], "description");
    JSValue jexec = JS_GetPropertyStr(ctx, argv[0], "execute");
    if (!JS_IsString(jname) || !JS_IsFunction(ctx, jexec)) {
        JS_FreeValue(ctx, jname); JS_FreeValue(ctx, jdesc); JS_FreeValue(ctx, jexec);
        return JS_ThrowTypeError(ctx, "registerCommand requires string name and execute function");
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
    JS_SetPropertyStr(ctx, pi_obj, "registerTool", JS_NewCFunction(ctx, js_ext_register_tool, "registerTool", 1));
    JS_SetPropertyStr(ctx, pi_obj, "registerCommand", JS_NewCFunction(ctx, js_ext_register_command, "registerCommand", 1));
    JS_SetPropertyStr(ctx, pi_obj, "on", JS_NewCFunction(ctx, js_ext_on, "on", 2));
    JS_SetPropertyStr(ctx, global, "pi", pi_obj);
    JS_FreeValue(ctx, global);

    jrt->rt = rt;
    jrt->ctx = ctx;
    return true;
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
        char *gdir = pi_path_join(home, ".pi/js-extensions");
        collect_js_dir(gdir, &files, &count, &cap);
        free(gdir);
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
            char *ldir = pi_path_join(cwd, ".pi/js-extensions");
            collect_js_dir(ldir, &files, &count, &cap);
            free(ldir);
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
    for (size_t i = 0; i < count; i++) {
        size_t len = 0;
        char *src = pi_read_file(files[i], &len);
        if (src) {
            JSValue v = JS_Eval(ctx, src, len, files[i], JS_EVAL_TYPE_GLOBAL);
            if (JS_IsException(v)) {
                char *e = format_exception(ctx);
                fprintf(stderr, "js-ext %s: %s\n", files[i], e);
                free(e);
            } else {
                jrt->loaded_files++;
            }
            JS_FreeValue(ctx, v);
            free(src);
        }
        free(files[i]);
    }
    free(files);
}

bool pi_js_ext_has_tool(const PiJsExtRuntime *jrt, const char *tool_name) {
    if (!jrt || !tool_name) return false;
    for (size_t i = 0; i < jrt->tool_count; i++) {
        if (jrt->tools[i].name && strcmp(jrt->tools[i].name, tool_name) == 0) return true;
    }
    return false;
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
            JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
            if (JS_IsException(res)) {
                if (is_error) *is_error = true;
                char *e = format_exception(ctx);
                JS_FreeValue(ctx, res);
                return e;
            }
            char *out = js_val_to_cstr(ctx, res);
            JS_FreeValue(ctx, res);
            return out;
        }
    }
    if (is_error) *is_error = true;
    return pi_strdup("unknown JS extension tool");
}

static bool apply_hook_result(JSContext *ctx, JSValue res, char **block_reason_out, StrBuf *inject_out) {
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

bool pi_js_ext_fire_before_turn(PiJsExtRuntime *jrt, const char *prompt, char **block_reason_out, StrBuf *inject_out) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return true;
    JSContext *ctx = (JSContext *)jrt->ctx;
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "before_turn") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "prompt", JS_NewString(ctx, prompt ? prompt : ""));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 1, &ev);
        JS_FreeValue(ctx, ev);
        bool keep = apply_hook_result(ctx, res, block_reason_out, inject_out);
        JS_FreeValue(ctx, res);
        if (!keep) return false;
    }
    return true;
}

bool pi_js_ext_fire_tool_call(PiJsExtRuntime *jrt, const char *tool_name, const char *args_json, char **block_reason_out, StrBuf *inject_out) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return true;
    JSContext *ctx = (JSContext *)jrt->ctx;
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "tool_call") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "toolName", JS_NewString(ctx, tool_name ? tool_name : ""));
        JS_SetPropertyStr(ctx, ev, "name", JS_NewString(ctx, tool_name ? tool_name : ""));
        const char *aj = (args_json && args_json[0]) ? args_json : "{}";
        JSValue parsed = JS_ParseJSON(ctx, aj, strlen(aj), "<args>");
        if (JS_IsException(parsed)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            parsed = JS_NewObject(ctx);
        }
        JS_SetPropertyStr(ctx, ev, "args", parsed);
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 1, &ev);
        JS_FreeValue(ctx, ev);
        bool keep = apply_hook_result(ctx, res, block_reason_out, inject_out);
        JS_FreeValue(ctx, res);
        if (!keep) return false;
    }
    return true;
}

void pi_js_ext_fire_tool_result(PiJsExtRuntime *jrt, const char *tool_name, const char *result_text, bool is_error) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "tool_result") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "toolName", JS_NewString(ctx, tool_name ? tool_name : ""));
        JS_SetPropertyStr(ctx, ev, "result", JS_NewString(ctx, result_text ? result_text : ""));
        JS_SetPropertyStr(ctx, ev, "isError", JS_NewBool(ctx, is_error ? 1 : 0));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 1, &ev);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext tool_result error: %s\n", e);
            free(e);
        }
        JS_FreeValue(ctx, res);
    }
}

void pi_js_ext_fire_assistant_done(PiJsExtRuntime *jrt, const char *text) {
    if (!jrt || !jrt->ctx || jrt->hook_count == 0) return;
    JSContext *ctx = (JSContext *)jrt->ctx;
    for (size_t i = 0; i < jrt->hook_count; i++) {
        if (!jrt->hooks[i].event || strcmp(jrt->hooks[i].event, "assistant_done") != 0) continue;
        JSValue ev = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, ev, "text", JS_NewString(ctx, text ? text : ""));
        JSValue *fn = (JSValue *)jrt->hooks[i].js_fn_opaque;
        JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 1, &ev);
        JS_FreeValue(ctx, ev);
        if (JS_IsException(res)) {
            char *e = format_exception(ctx);
            fprintf(stderr, "js-ext assistant_done error: %s\n", e);
            free(e);
        }
        JS_FreeValue(ctx, res);
    }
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
            JSValue res = JS_Call(ctx, *fn, JS_UNDEFINED, 1, &arg);
            JS_FreeValue(ctx, arg);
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
