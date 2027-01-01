/* TypeScript frontend. The built-in checker and the JSON reader work
   without an installed compiler. The full frontend uses tools/whale_ts.cjs. */
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
extern char **environ;
#endif
#include "whale_ts.h"

void JS_WhaleTSFree(JSContext *ctx, JSWhaleTSResult *out)
{
    JS_FreeCString(ctx, out->js);
    for (size_t i = 0; i < out->count; i++) {
        JS_FreeCString(ctx, out->hints[i].name);
        js_free(ctx, (void *)out->hints[i].args);
    }
    js_free(ctx, out->hints);
    *out = (JSWhaleTSResult){0};
}

/* Both source files and compiler output must be read to EOF. Never compile
   a partial program after an I/O error. Takes ownership of the stream. */
static char *ts_read_stream(JSContext *ctx, FILE *stream, const char *name, size_t *len)
{
    char *buf = NULL;
    size_t capacity = 4096;
    *len = 0;
    for (;;) {
        char *next = js_realloc(ctx, buf, capacity);
        if (!next)
            break;
        buf = next;
        *len += fread(buf + *len, 1, capacity - 1 - *len, stream);
        if (ferror(stream)) {
            JS_ThrowInternalError(ctx, "Cannot read %s", name);
            break;
        }
        if (feof(stream)) {
            buf[*len] = 0;
            fclose(stream);
            return buf;
        }
        if (capacity > SIZE_MAX / 2) {
            JS_ThrowOutOfMemory(ctx);
            break;
        }
        capacity *= 2;
    }
    fclose(stream);
    js_free(ctx, buf);
    return NULL;
}

#include "whale_ts_simple.inc"

/* Consume v. Do not coerce missing fields to "undefined" or silently truncate
   strings at a NUL when the engine later matches names. */
static const char *ts_string(JSContext *ctx, JSValue v, size_t *len)
{
    const char *str = JS_IsString(v) ? JS_ToCStringLen(ctx, len, v) : NULL;
    JS_FreeValue(ctx, v);
    if (str && memchr(str, 0, *len)) {
        JS_FreeCString(ctx, str);
        return NULL;
    }
    return str;
}

static int ts_args(JSContext *ctx, JSValueConst list, JSWhaleTypeHint *hint)
{
    static const struct { const char *name; JSWhaleType type; } types[] = {
        { "unknown", JS_WHALE_UNKNOWN }, { "number", JS_WHALE_NUMBER },
        { "string", JS_WHALE_STRING },   { "boolean", JS_WHALE_BOOLEAN },
        { "object", JS_WHALE_OBJECT },   { "bigint", JS_WHALE_BIGINT }
    };
    int64_t n;
    if (!JS_IsArray(list) || JS_GetLength(ctx, list, &n) < 0 ||
        n < 0 || n > INT_MAX || (uint64_t)n > SIZE_MAX / sizeof(JSWhaleType))
        return -1;
    if (!n)
        return 0;
    JSWhaleType *args = js_malloc(ctx, (size_t)n * sizeof(*args));
    if (!args)
        return -1;
    hint->args = args;
    hint->argc = (int)n;
    for (int i = 0; i < n; i++) {
        size_t len;
        const char *name = ts_string(ctx, JS_GetPropertyUint32(ctx, list, i), &len);
        if (!name)
            return -1;
        size_t k = 0;
        while (k < sizeof(types) / sizeof(*types) && strcmp(name, types[k].name))
            k++;
        JS_FreeCString(ctx, name);
        if (k == sizeof(types) / sizeof(*types))
            return -1;
        args[i] = types[k].type;
    }
    return 0;
}

static int ts_hint(JSContext *ctx, JSValueConst row, JSWhaleTypeHint *hint)
{
    if (!JS_IsObject(row) || JS_IsArray(row))
        return -1;
    size_t len;
    hint->name = ts_string(ctx, JS_GetPropertyStr(ctx, row, "name"), &len);
    if (!hint->name || !len)
        return -1;
    JSValue list = JS_GetPropertyStr(ctx, row, "args");
    int rc = ts_args(ctx, list, hint);
    JS_FreeValue(ctx, list);
    return rc;
}

static int ts_read_json(JSContext *ctx, const char *json, size_t len,
                        JSWhaleTSResult *out)
{
    JSValue doc = JS_ParseJSON(ctx, json, len, "<whale-ts>");
    JSValue hints = JS_UNDEFINED;
    int rc = -1;
    if (!JS_IsObject(doc) || JS_IsArray(doc))
        goto done;
    JSValue version = JS_GetPropertyStr(ctx, doc, "version");
    double v;
    int valid = JS_IsNumber(version) && JS_ToFloat64(ctx, &v, version) == 0 && v == 1;
    JS_FreeValue(ctx, version);
    if (!valid)
        goto done;
    out->js = ts_string(ctx, JS_GetPropertyStr(ctx, doc, "js"), &out->len);
    if (!out->js)
        goto done;
    hints = JS_GetPropertyStr(ctx, doc, "hints");
    int64_t n;
    if (!JS_IsArray(hints) || JS_GetLength(ctx, hints, &n) < 0 ||
        n < 0 || (uint64_t)n > SIZE_MAX / sizeof(*out->hints))
        goto done;
    if (n) {
        out->hints = js_mallocz(ctx, (size_t)n * sizeof(*out->hints));
        if (!out->hints)
            goto done;
    }
    for (uint32_t i = 0; i < n; i++) {
        JSValue row = JS_GetPropertyUint32(ctx, hints, i);
        out->count++; /* release this row on a partial read as well */
        int err = ts_hint(ctx, row, &out->hints[i]);
        JS_FreeValue(ctx, row);
        if (err)
            goto done;
    }
    rc = 0;
done:
    JS_FreeValue(ctx, hints);
    JS_FreeValue(ctx, doc);
    if (rc) {
        JS_WhaleTSFree(ctx, out);
        if (!JS_HasException(ctx))
            JS_ThrowTypeError(ctx, "Invalid WhaleJS TypeScript artifact (expected v1)");
    }
    return rc;
}

int JS_WhaleTSRead(JSContext *ctx, const char *json, size_t len, JSWhaleTSResult *out)
{
    *out = (JSWhaleTSResult){0};
    if (!json || len == SIZE_MAX || memchr(json, 0, len)) {
        JS_ThrowTypeError(ctx, "Invalid TypeScript JSON input");
        return -1;
    }
    /* JS_ParseJSON requires an extra NUL, even for a length-delimited input. */
    char *copy = js_strndup(ctx, json, len);
    if (!copy)
        return -1;
    int rc = ts_read_json(ctx, copy, len, out);
    js_free(ctx, copy);
    return rc;
}

/* Invoke the compiler directly. Paths come from callers and must never be
   interpreted by a shell. Capture diagnostics as well as successful output. */
#ifdef _WIN32
typedef HANDLE TSProcess;

static int ts_wait(TSProcess proc)
{
    DWORD code;
    int ok = WaitForSingleObject(proc, INFINITE) == WAIT_OBJECT_0 &&
             GetExitCodeProcess(proc, &code) && code == 0;
    CloseHandle(proc);
    return ok;
}

static FILE *ts_start(JSContext *ctx, const char *bridge, const char *path,
                      TSProcess *proc)
{
    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    STARTUPINFOEXW si = {0};
    PROCESS_INFORMATION pi = {0};
    SIZE_T bytes = 0;
    HANDLE rd = NULL, wr = NULL;
    FILE *stream = NULL;
    /* A Windows file path cannot contain a quote or end in a backslash.
       Reject both, so each quoted path always occupies a single argument. */
    if (strchr(bridge, '"') || strchr(path, '"') ||
        bridge[strlen(bridge)-1] == '\\' || path[strlen(path)-1] == '\\')
        return NULL;
    int nb = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bridge, -1, NULL, 0);
    int np = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, NULL, 0);
    if (!nb || !np || nb > 32767 || np > 32767 || nb + np + 20 > 32767)
        return NULL;
    wchar_t *cmd = js_malloc(ctx, (nb + np + 20) * sizeof(*cmd));
    if (!cmd)
        return NULL;
    wcscpy(cmd, L"node.exe -- \"");
    MultiByteToWideChar(CP_UTF8, 0, bridge, -1, cmd + wcslen(cmd), nb);
    wcscat(cmd, L"\" \"");
    MultiByteToWideChar(CP_UTF8, 0, path, -1, cmd + wcslen(cmd), np);
    wcscat(cmd, L"\"");
    if (!CreatePipe(&rd, &wr, &sa, 0))
        goto done;
    /* Restrict inheritance to this pipe. Otherwise concurrent compilers can
       inherit each other's write ends and delay EOF indefinitely. */
    InitializeProcThreadAttributeList(NULL, 1, 0, &bytes);
    si.lpAttributeList = js_malloc(ctx, bytes);
    if (!si.lpAttributeList || !InitializeProcThreadAttributeList(si.lpAttributeList, 1, 0, &bytes))
        goto done;
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = si.StartupInfo.hStdError = wr;
    if (UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                  &wr, sizeof(wr), NULL, NULL) &&
        CreateProcessW(NULL, cmd, NULL, NULL, TRUE,
                       EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW,
                       NULL, NULL, &si.StartupInfo, &pi)) {
        CloseHandle(pi.hThread);
        *proc = pi.hProcess;
        int fd = _open_osfhandle((intptr_t)rd, _O_RDONLY | _O_BINARY);
        if (fd >= 0) {
            rd = NULL;
            stream = _fdopen(fd, "rb");
            if (!stream)
                _close(fd);
        }
    }
    DeleteProcThreadAttributeList(si.lpAttributeList);
done:
    js_free(ctx, si.lpAttributeList);
    js_free(ctx, cmd);
    if (wr) CloseHandle(wr);
    if (rd) CloseHandle(rd);
    if (!stream && pi.hProcess) ts_wait(pi.hProcess);
    return stream;
}
#else
typedef pid_t TSProcess;

static int ts_wait(TSProcess proc)
{
    int status;
    while (waitpid(proc, &status, 0) < 0)
        if (errno != EINTR)
            return 0;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static FILE *ts_start(JSContext *ctx, const char *bridge, const char *path,
                      TSProcess *proc)
{
    (void)ctx;
    char *argv[] = { "node", "--", (char *)bridge, (char *)path, NULL };
    posix_spawn_file_actions_t actions;
    int fd[2];
    if (pipe(fd) < 0)
        return NULL;
    int err = posix_spawn_file_actions_init(&actions);
    if (!err) {
        err = posix_spawn_file_actions_addclose(&actions, fd[0]) ||
              posix_spawn_file_actions_adddup2(&actions, fd[1], STDOUT_FILENO) ||
              posix_spawn_file_actions_adddup2(&actions, fd[1], STDERR_FILENO) ||
              (fd[1] > STDERR_FILENO && posix_spawn_file_actions_addclose(&actions, fd[1])) ||
              posix_spawnp(proc, "node", &actions, NULL, argv, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(fd[1]);
    FILE *stream = err ? NULL : fdopen(fd[0], "r");
    if (!stream) {
        close(fd[0]);
        if (!err)
            ts_wait(*proc);
    }
    return stream;
}
#endif

int JS_WhaleTSCompileFile(JSContext *ctx, const char *path, const char *bridge,
                          JSWhaleTSResult *out)
{
    *out = (JSWhaleTSResult){0};
    if (!bridge)
        bridge = "tools/whale_ts.cjs";
    if (!path || !*path || !*bridge) {
        JS_ThrowTypeError(ctx, "Expected a TypeScript source and compiler path");
        return -1;
    }
    TSProcess proc;
    FILE *stream = ts_start(ctx, bridge, path, &proc);
    if (!stream) {
        if (!JS_HasException(ctx))
            JS_ThrowInternalError(ctx, "Cannot start the TypeScript compiler (node)");
        return -1;
    }
    size_t len;
    char *buf = ts_read_stream(ctx, stream, "TypeScript compiler output", &len);
    int rc = -1;
    int ok = ts_wait(proc);
    if (buf) {
        if (ok)
            rc = ts_read_json(ctx, buf, len, out);
        else
            JS_ThrowSyntaxError(ctx, "%s", len ? buf : "TypeScript compiler failed");
    }
    js_free(ctx, buf);
    return rc;
}
