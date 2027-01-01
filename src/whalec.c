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
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
extern char **environ;
#define EXE ""
#endif

#define PATH_CAP 4096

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

static int build(char *c, const char *prefix, char *cc, const char *lib,
                 const char *bin, const char *target)
{
    char output[PATH_CAP], driver[PATH_CAP], runtime[PATH_CAP], engine[PATH_CAP];
    if (target) {
        char *args[] = {driver, "-nostdlib", "-r", "-o", output, c, NULL};
        int n = snprintf(driver, sizeof(driver), "%swhale-tcc-%s" EXE, bin, target);
        if (n < 0 || n >= PATH_CAP || !path_join(output, prefix, ".o"))
            return -1;
        return invoke(args);
    }
    if (cc) {
        char *args[] = {cc, "-std=c11", "-O2", "-ffp-contract=off", "-DWHALE_AOT_MAIN",
                        c, runtime, engine, "-o", output,
#ifdef _WIN32
                        "-static", "-Wl,--stack,8388608", "-lpthread",
#else
                        "-lm", "-lpthread", "-ldl",
#endif
                        NULL};
        if (!path_join(runtime, lib, "/libwhalejs-aot.a") ||
            !path_join(engine, lib, "/libwhalejs.a") || !path_join(output, prefix, EXE))
            return -1;
        return invoke(args);
    }
    return 0;
}

static int usage(void)
{
    fputs("usage: whalec input.js|input.ts -o prefix [--bridge file.cjs]\n"
          "       [--cc gcc [--libdir dir] | --target x86_64|arm64|i386-pe]\n"
          "Always emits prefix.c and prefix.h. --cc links an executable.\n"
          "--target links a relocatable object with the bundled TinyCC.\n", stderr);
    return 2;
}

int main(int argc, char **argv)
{
    const char *input = NULL, *prefix = NULL, *lib = NULL, *target = NULL, *bridge = NULL;
    char *cc = NULL;
    char sdk_lib[PATH_CAP];
    char c[PATH_CAP], h[PATH_CAP], bin[PATH_CAP], tool[PATH_CAP];
    JSWhaleTSResult ts = {0};
    JSRuntime *rt;
    JSContext *ctx;
    JSValue code = JS_UNDEFINED;
    uint8_t *js = NULL;
    FILE *cf = NULL, *hf = NULL;
    size_t size = 0;
    int rc = 1, native;
    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (arg[0] != '-') {
            if (input) return usage();
            input = arg;
        } else if (++i >= argc || !*argv[i]) {
            return usage();
        } else if (!strcmp(arg, "-o")) prefix = argv[i];
        else if (!strcmp(arg, "--cc")) cc = argv[i];
        else if (!strcmp(arg, "--libdir")) lib = argv[i];
        else if (!strcmp(arg, "--target")) target = argv[i];
        else if (!strcmp(arg, "--bridge")) bridge = argv[i];
        else return usage();
    }
    if (!input || !prefix || *prefix == '-' || *prefix == '@' ||
        (target && (cc || (strcmp(target, "arm64") && strcmp(target, "x86_64") &&
                            strcmp(target, "i386-pe")))) ||
        !binary_dir(bin, argv[0]) || !path_join(c, prefix, ".c") ||
        !path_join(h, prefix, ".h") || !strcmp(c, input) || !strcmp(h, input) ||
        (cc && !strcmp(input, prefix)))
        return usage();
    if (cc && !lib) {
        if (!path_join(tool, bin, "libwhalejs-aot.a") ||
            !path_join(sdk_lib, bin, "../lib"))
            return usage();
        lib = readable(tool) ? bin : sdk_lib;
    }
    if (!bridge && path_join(tool, bin, "whale_ts.cjs") && readable(tool))
        bridge = tool;
    rt = JS_NewRuntime();
    if (!rt)
        return 1;
    ctx = JS_NewContext(rt);
    if (!ctx) {
        JS_FreeRuntime(rt);
        return 1;
    }
    const char *ext = strrchr(input, '.');
    if (ext && (!strcmp(ext, ".ts") || !strcmp(ext, ".tsx"))) {
        if (JS_WhaleTSCompileFile(ctx, input, bridge, &ts) < 0)
            goto fail;
    } else {
        js = js_load_file(ctx, &size, input);
        if (!js) {
            perror(input);
            goto done;
        }
    }
    code = JS_Eval(ctx, ts.js ? ts.js : (const char *)js, ts.js ? ts.len : size,
                   input, JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(code) || JS_WhaleApplyTypeHints(ctx, code, ts.hints, ts.count) < 0)
        goto fail;
    if (!(cf = fopen(c, "wb")) || !(hf = fopen(h, "wb"))) {
        perror(prefix);
        goto done;
    }
    native = JS_WhaleAOTEmit(ctx, code, cf, hf);
    if (native < 0)
        goto fail;
    int cerror = fclose(cf);
    cf = NULL;
    int herror = fclose(hf);
    hf = NULL;
    if (cerror || herror || build(c, prefix, cc, lib, bin, target)) {
        fprintf(stderr, "whalec: output or compiler failure for %s\n", prefix);
        goto done;
    }
    printf("whalec: %d native, %zu type signatures\n", native, ts.count);
    rc = 0;
    goto done;
fail:
    js_std_dump_error(ctx);
done:
    if (cf) fclose(cf);
    if (hf) fclose(hf);
    JS_FreeValue(ctx, code);
    JS_WhaleTSFree(ctx, &ts);
    js_free(ctx, js);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    return rc;
}
