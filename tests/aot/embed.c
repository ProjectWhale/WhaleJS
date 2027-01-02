/* Public SDK only. Return a complete program on stdout, with no file paths
   or compiler processes available to this application. */
#include "whale_aot.h"
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int main(void)
{
    const char js[] = "function add(x,y){return x+y} console.log(add(20,22),add(7,'x'));";
    JSRuntime *rt = JS_NewRuntime();
    JSContext *ctx = rt ? JS_NewContext(rt) : NULL;
    if (!ctx) {
        if (rt)
            JS_FreeRuntime(rt);
        return 1;
    }
    JSValue code = JS_Eval(ctx, js, sizeof(js) - 1, "embed.js",
                           JS_EVAL_TYPE_GLOBAL | JS_EVAL_FLAG_COMPILE_ONLY);
    char *body = NULL, *header = NULL;
    unsigned char *image = NULL;
    size_t size = 0;
    int error = JS_IsException(code) ||
                JS_WhaleAOTEmitBuffer(ctx, &code, 1, &body, &header, NULL) < 0 ||
                JS_WhaleAOTBuild(body, NULL, &image, &size) != 0;
    JS_FreeValue(ctx, code);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    free(body);
    free(header);
#ifdef _WIN32
    if (_setmode(_fileno(stdout), _O_BINARY) == -1)
        error = 1;
#endif
    if (!error && (!size || fwrite(image, 1, size, stdout) != size || fflush(stdout)))
        error = 1;
    free(image);
    return error;
}
