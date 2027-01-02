/* The offline compilers are separate archive members. A generated program
   using only JS_WhaleAOTRunProgram never pulls in the embedded image. */
#include "whale_aot.h"
#include "tcc/whale_tcc_object.h"
#include <stdlib.h>
#include <string.h>
#ifdef WHALE_BUNDLED
#include "whale_link.h"
#include "whale_runtime.inc"
#endif

int JS_WhaleAOTBuild(const char *source, const char *target,
                     unsigned char **image, size_t *size)
{
    if (!image || !size)
        return -1;
    *image = NULL;
    *size = 0;
    if (!source || !*source)
        return -1;
    if (target) {
        if (!strcmp(target, "x86_64"))
            return JS_WhaleTccObjectX86_64(source, image, size);
        if (!strcmp(target, "arm64"))
            return JS_WhaleTccObjectARM64(source, image, size);
        if (!strcmp(target, "i386-pe"))
            return JS_WhaleTccObjectI386PE(source, image, size);
        return -1;
    }
#ifdef WHALE_BUNDLED
    unsigned char *bytes = calloc(1, WHALE_IMAGE_SIZE);
    if (!bytes)
        return -1;
    copy_runtime(bytes);
    WhaleLinkData *data = (WhaleLinkData *)(bytes + WHALE_DATA_OFFSET);
    if (JS_WhaleLinkImage(source, symbols, WHALE_TEXT_ADDRESS, WHALE_DATA_ADDRESS,
                          bytes + WHALE_TEXT_OFFSET, data)) {
        free(bytes);
        return -1;
    }
    data->ready = 1;
    *image = bytes;
    *size = WHALE_IMAGE_SIZE;
    return 0;
#else
    return -1;
#endif
}
