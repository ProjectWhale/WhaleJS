#include "whale_tcc_object.h"
#include "whale_tcc_private.inc"

int WHALE_TCC_OBJECT(const char *source, unsigned char **out, size_t *size)
{
    if (!out || !size)
        return -1;
    *out = NULL;
    *size = 0;
    if (!source || strlen(source) > INT_MAX)
        return -1;

    TCCState *s = whale_offline_begin();
    if (!s)
        return -1;
    int rc = -1;
    if (!tcc_set_output_type(s, TCC_OUTPUT_OBJ) &&
        !tcc_compile_string(s, source) && !elf_output_file(s, NULL)) {
        *out = s->whale_object;
        *size = s->whale_size;
        rc = 0;
    } else {
        tcc_free(s->whale_object);
    }
    whale_offline_end(s);
    return rc;
}
