/* Offline driver. All compiler paths and file names are separate argv
   entries, never interpolated into a shell command. */
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "quickjs-libc.h"
#include "whale_aot.h"
#include "whale_ts.h"
#ifdef _WIN32
#include <process.h>
#include <windows.h>
#define EXE ".exe"
#else
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
extern char **environ;
#define EXE ""
#endif

#define PATH_CAP 4096

#if (defined(_WIN32) || defined(__linux__)) && defined(__x86_64__)
#define HOST_TARGET "x86_64"
#elif (defined(_WIN32) || defined(__linux__)) && defined(__aarch64__)
#define HOST_TARGET "arm64"
#else
#define HOST_TARGET ""
#endif

static int invoke(char **args)
{
#ifdef _WIN32
    /* The Windows CRT concatenates argv without quoting it. None of these
       arguments is a directory, so a trailing backslash is never required. */
    char *quoted[24] = {0};
    int rc = -1, n = 0;
    for (; args[n]; n++) {
        size_t len = strlen(args[n]);
        if (n >= 23 || !len || args[n][len-1] == '\\' || strchr(args[n], '"'))
            goto done;
        quoted[n] = malloc(len + 3);
        if (!quoted[n])
            goto done;
        snprintf(quoted[n], len+3, "\"%s\"", args[n]);
    }
    rc = (int)_spawnvp(_P_WAIT, args[0], (const char *const *)quoted);
done:
    for (int i = 0; i < n; i++)
        free(quoted[i]);
    return rc;
#else
    pid_t pid;
    int status;
    if (posix_spawnp(&pid, args[0], NULL, NULL, args, environ))
        return -1;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
}

static int path_join(char *dest, const char *a, const char *b)
{
    int n = snprintf(dest, PATH_CAP, "%s%s", a, b);
    return n >= 0 && n < PATH_CAP;
}

/* Locate companion tools even when whalec was found through PATH. */
static int binary_dir(char *bin, const char *arg0)
{
    char *base;
#ifdef _WIN32
    DWORD len = GetModuleFileNameA(NULL, bin, PATH_CAP);
    if (!len || len >= PATH_CAP)
        return 0;
#elif defined(__APPLE__)
    uint32_t size = PATH_CAP;
    if (_NSGetExecutablePath(bin, &size))
        return 0;
#elif defined(__linux__)
    ssize_t len = readlink("/proc/self/exe", bin, PATH_CAP);
    if (len > 0 && len < PATH_CAP)
        bin[len] = '\0';
    else if (!path_join(bin, arg0, ""))
        return 0;
#else
    if (!path_join(bin, arg0, ""))
        return 0;
#endif
    (void)arg0;
    base = strrchr(bin, '/');
#ifdef _WIN32
    char *win = strrchr(bin, '\\');
    if (win && (!base || win > base))
        base = win;
#endif
    if (!base)
        return 0;
    base[1] = '\0';
    return 1;
}

static int readable(const char *name)
{
    FILE *f = fopen(name, "rb");
    if (!f)
        return 0;
    fclose(f);
    return 1;
}

/* Compare existing files before opening any output for truncation. Paths
   may use different separators, relative components or hard links. */
#ifdef _WIN32
static int file_info(const char *path, BY_HANDLE_FILE_INFORMATION *info)
{
    HANDLE h = CreateFileA(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE)
        return 0;
    int ok = GetFileInformationByHandle(h, info);
    CloseHandle(h);
    return ok;
}
#endif

static int same_file(const char *a, const char *b)
{
    if (!b)
        return 0;
#ifdef _WIN32
    BY_HANDLE_FILE_INFORMATION x, y;
    return file_info(b, &y) && file_info(a, &x) &&
           x.dwVolumeSerialNumber == y.dwVolumeSerialNumber &&
           x.nFileIndexHigh == y.nFileIndexHigh && x.nFileIndexLow == y.nFileIndexLow;
#else
    struct stat x, y;
    return !stat(b, &y) && !stat(a, &x) && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
#endif
}

static int build(char *c, const char *prefix, char *cc, const char *lib,
                 const char *bin, const char *target, char *executable)
{
    char output[PATH_CAP], driver[PATH_CAP], runtime[PATH_CAP];
    if (target) {
        char *args[] = {driver, "-DWHALE_AOT_NO_MAIN=1", "-nostdlib", "-r", "-o", output, c, NULL};
        int n = snprintf(driver, sizeof(driver), "%swhale-tcc-%s" EXE, bin, target);
        if (n < 0 || n >= PATH_CAP || !path_join(output, prefix, ".o"))
            return -1;
        if (invoke(args))
            return -1;
    }
    if (!executable)
        return 0;
    if (cc) {
        char *args[] = {cc, "-std=c11", "-O2", "-ffp-contract=off",
                        c, runtime, "-o", executable,
#ifdef _WIN32
                        "-static", "-Wl,--stack,8388608", "-lpthread",
#else
                        "-lm", "-lpthread", "-ldl",
#endif
                        NULL};
        if (!path_join(runtime, lib, "/libwhalejs-aot.a"))
            return -1;
        return invoke(args);
    }
    char *args[] = {driver, c, executable, NULL};
    if (!path_join(driver, bin, "whale-link" EXE))
        return -1;
    return invoke(args);
}

/* Compile-only module loader. Reserve an index before recursively compiling
   dependencies so that the entry stays at index zero. QuickJS supplies the
   module cache, cycle handling and relative specifier resolution. */
typedef struct {
    const char *bridge;
    const char *c, *h, *object;
    char *output;
    JSValue *units;
    unsigned count, capacity;
    size_t signatures, locals;
    int simple; /* 0 auto, 1 built-in only, -1 external */
} Graph;

static int compile_typescript(JSContext *ctx, Graph *graph, const char *path,
                              JSWhaleTSResult *ts)
{
    if (graph->simple >= 0) {
        if (JS_WhaleTSCompileSimpleFile(ctx, path, ts) == 0) {
            if (ts->implicit_any_count)
                fprintf(stderr, "%s: warning: %zu unannotated parameter(s) default to any\n",
                        path, ts->implicit_any_count);
            return 0;
        }
        if (graph->simple)
            return -1;
        /* Unsupported syntax may need TypeScript's transformer. A type
           failure or an I/O error must not be hidden by another compiler. */
        JSValue err = JS_GetException(ctx);
        JSValue name = JS_GetPropertyStr(ctx, err, "name");
        const char *kind = JS_ToCString(ctx, name);
        int syntax = kind && !strcmp(kind, "SyntaxError");
        JS_FreeCString(ctx, kind);
        JS_FreeValue(ctx, name);
        if (!syntax) {
            JS_Throw(ctx, err);
            return -1;
        }
        JS_FreeValue(ctx, err);
    }
    return JS_WhaleTSCompileFile(ctx, path, graph->bridge, ts);
}

static int extension(const char *name, const char *ext)
{
    const char *dot = strrchr(name, '.');
    return dot && !strcmp(dot, ext);
}

static int compile_unit(JSContext *ctx, Graph *graph, const char *name, int module)
{
    const char *path = name;
    char ts_path[PATH_CAP];
    JSWhaleTSResult ts = {0};
    uint8_t *data = NULL;
    JSValue code = JS_UNDEFINED;
    size_t length = 0;
    int rc = -1;
    if (graph->count == graph->capacity) {
        unsigned cap = graph->capacity ? 2 * graph->capacity : 8;
        JSValue *units;
        if (cap <= graph->capacity || SIZE_MAX / cap < sizeof(*units)) {
            JS_ThrowOutOfMemory(ctx);
            return -1;
        }
        units = js_realloc(ctx, graph->units, cap * sizeof(*units));
        if (!units)
            return -1;
        graph->units = units;
        graph->capacity = cap;
    }
    unsigned index = graph->count++;
    graph->units[index] = JS_UNDEFINED;

    /* TypeScript can rewrite './part.ts' to './part.js'. Keep the emitted
       module ID for linking even when the source on disk is a .ts file. */
    if (index && extension(name, ".js") && !readable(name) &&
        path_join(ts_path, name, "")) {
        ts_path[strlen(name) - 2] = 't';
        if (readable(ts_path))
            path = ts_path;
    }
    if (same_file(path, graph->c) || same_file(path, graph->h) ||
        same_file(path, graph->object) || same_file(path, graph->output)) {
        JS_ThrowTypeError(ctx, "output would overwrite input '%s'", path);
        goto done;
    }
    if (extension(path, ".ts") || extension(path, ".tsx") || extension(path, ".mts")) {
        if (compile_typescript(ctx, graph, path, &ts) < 0)
            goto done;
        length = ts.len;
    } else {
        data = js_load_file(ctx, &length, path);
        if (!data) {
            JS_ThrowReferenceError(ctx, "cannot read '%s'", path);
            goto done;
        }
    }
    const char *source = ts.js ? ts.js : (const char *)data;
    if (extension(path, ".mjs") || extension(path, ".mts"))
        module = 1;
    for (;;) {
        int type = module ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL;
        code = ts.js ? JS_WhaleTSCompileBytecode(ctx, &ts, name, type)
                     : JS_Eval(ctx, source, length, name, type | JS_EVAL_FLAG_COMPILE_ONLY);
        /* Preserve script semantics when possible. Reparse only if the
           input needs module syntax. Neither pass executes any code. */
        if (module || !JS_IsException(code) || !JS_DetectModule(source, length))
            break;
        JS_FreeValue(ctx, JS_GetException(ctx));
        module = 1;
    }
    if (JS_IsException(code))
        goto done;
    graph->signatures += ts.count;
    graph->locals += ts.local_count;
    graph->units[index] = code;
    code = JS_UNDEFINED;
    rc = 0;
done:
    JS_FreeValue(ctx, code);
    JS_WhaleTSFree(ctx, &ts);
    js_free(ctx, data);
    return rc;
}

static JSModuleDef *compile_import(JSContext *ctx, const char *name, void *opaque)
{
    Graph *graph = opaque;
    unsigned index = graph->count;
    if (compile_unit(ctx, graph, name, 1) < 0)
        return NULL;
    return JS_VALUE_GET_PTR(graph->units[index]);
}

static int include_module(JSContext *ctx, Graph *graph, const char *name)
{
    JSAtom wanted = JS_NewAtom(ctx, name);
    if (!wanted)
        return -1;
    for (unsigned i = 0; i < graph->count; i++) {
        if (JS_IsModule(graph->units[i])) {
            JSAtom found = JS_GetModuleName(ctx, JS_VALUE_GET_PTR(graph->units[i]));
            JS_FreeAtom(ctx, found);
            if (found == wanted) {
                JS_FreeAtom(ctx, wanted);
                return 0;
            }
        }
    }
    JS_FreeAtom(ctx, wanted);
    return compile_unit(ctx, graph, name, 1);
}

static int usage(void)
{
    fputs("usage: whalec [--module] entry.js|entry.ts [extra-module ...] [-o prefix]\n"
          "       [--ts auto|simple|external] [--bridge file.cjs]\n"
          "       [--emit-c | --cc gcc [--libdir dir] | --target x86_64|arm64|i386-pe [--emit-obj]]\n"
          "Static imports are embedded automatically. List dynamic modules explicitly.\n"
          "Emit C, a header and a host executable by default. --cc selects a system compiler.\n"
          "--target also emits an object. Foreign targets only emit objects.\n", stderr);
    return 2;
}

int main(int argc, char **argv)
{
    const char *prefix = NULL, *lib = NULL, *target = NULL;
    char *cc = NULL;
    char c[PATH_CAP], h[PATH_CAP], out[PATH_CAP], bin[PATH_CAP], tool[PATH_CAP], sdk_lib[PATH_CAP];
    char stem[PATH_CAP], object[PATH_CAP];
    Graph graph = {0};
    JSWhaleAOTStats stats;
    JSRuntime *rt;
    JSContext *ctx;
    FILE *cf = NULL, *hf = NULL;
    int inputs = 0, module = 0, emit_c = 0, emit_obj = 0, rc = 1;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (arg[0] != '-') {
            char *name = argv[i];
#ifdef _WIN32
            for (char *p = name; *p; p++)
                if (*p == '\\') *p = '/';
#endif
            while (name[0] == '.' && name[1] == '/')
                name += 2;
            if (!*name)
                return usage();
            argv[++inputs] = name;
        } else if (!strcmp(arg, "--module")) {
            module = 1;
        } else if (!strcmp(arg, "--emit-c")) {
            emit_c = 1;
        } else if (!strcmp(arg, "--emit-obj")) {
            emit_obj = 1;
        } else if (++i >= argc || !*argv[i]) {
            return usage();
        } else if (!strcmp(arg, "-o")) prefix = argv[i];
        else if (!strcmp(arg, "--cc")) cc = argv[i];
        else if (!strcmp(arg, "--libdir")) lib = argv[i];
        else if (!strcmp(arg, "--target")) target = argv[i];
        else if (!strcmp(arg, "--bridge")) graph.bridge = argv[i];
        else if (!strcmp(arg, "--ts") && !strcmp(argv[i], "simple")) graph.simple = 1;
        else if (!strcmp(arg, "--ts") && !strcmp(argv[i], "external")) graph.simple = -1;
        else if (!strcmp(arg, "--ts") && !strcmp(argv[i], "auto")) graph.simple = 0;
        else return usage();
    }
    if (!inputs || (emit_c && (target || cc || emit_obj)) || (emit_obj && !target))
        return usage();
    if (!prefix) {
        if (!path_join(stem, argv[1], ""))
            return usage();
        char *base = strrchr(stem, '/');
        base = base ? base + 1 : stem;
        char *dot = strrchr(base, '.');
        if (dot && dot != base)
            *dot = 0;
        else if (!path_join(stem, argv[1], "-out"))
            return usage();
        prefix = stem;
    }
#ifdef _WIN32
    else if (extension(prefix, ".exe")) {
        if (!path_join(stem, prefix, ""))
            return usage();
        stem[strlen(stem) - 4] = 0;
        prefix = stem;
    }
#endif
    if (!*prefix || *prefix == '-' || *prefix == '@' ||
        (graph.simple > 0 && graph.bridge) ||
        (target && (cc || (strcmp(target, "arm64") && strcmp(target, "x86_64") &&
                            strcmp(target, "i386-pe")))) ||
        !binary_dir(bin, argv[0]) || !path_join(c, prefix, ".c") ||
        !path_join(h, prefix, ".h"))
        return usage();
    graph.c = c;
    graph.h = h;
    if (target) {
        if (!path_join(object, prefix, ".o"))
            return usage();
        graph.object = object;
    }
    if (!emit_c && !emit_obj && (!target || !strcmp(target, HOST_TARGET))) {
        if (!*HOST_TARGET && !cc)
            cc = "gcc";
        if (!path_join(out, prefix, EXE))
            return usage();
        graph.output = out;
    }
    if (graph.bridge)
        graph.simple = -1;
    if (cc && !lib) {
        if (!path_join(tool, bin, "libwhalejs-aot.a") ||
            !path_join(sdk_lib, bin, "../lib"))
            return usage();
        lib = readable(tool) ? bin : sdk_lib;
    }
    if (graph.simple <= 0 && !graph.bridge && path_join(tool, bin, "whale_ts.cjs") && readable(tool))
        graph.bridge = tool;
    rt = JS_NewRuntime();
    if (!rt)
        return 1;
    JS_SetModuleLoaderFunc(rt, NULL, compile_import, &graph);
    ctx = JS_NewContext(rt);
    if (!ctx) {
        JS_FreeRuntime(rt);
        return 1;
    }
    if (compile_unit(ctx, &graph, argv[1], module) < 0)
        goto fail;
    for (int i = 2; i <= inputs; i++)
        if (include_module(ctx, &graph, argv[i]) < 0)
            goto fail;
    if (!(cf = fopen(c, "wb")) || !(hf = fopen(h, "wb"))) {
        perror(prefix);
        goto done;
    }
    if (JS_WhaleAOTEmitProgram(ctx, graph.units, graph.count, cf, hf, &stats) < 0)
        goto fail;
    int cerror = fclose(cf);
    cf = NULL;
    int herror = fclose(hf);
    hf = NULL;
    if (cerror || herror || build(c, prefix, cc, lib, bin, target, graph.output)) {
        fprintf(stderr, "whalec: output or compiler failure for %s\n", prefix);
        goto done;
    }
    printf("whalec: %u native, %zu type signatures, %u conservative, %u interpreted, "
           "%u units, %zu variable hints\n", stats.numeric, graph.signatures,
           stats.conservative, stats.interpreted, stats.units, graph.locals);
    rc = 0;
    goto done;
fail:
    js_std_dump_error(ctx);
done:
    if (cf) fclose(cf);
    if (hf) fclose(hf);
    for (unsigned i = 0; i < graph.count; i++)
        JS_FreeValue(ctx, graph.units[i]);
    js_free(ctx, graph.units);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return rc;
}
