/* Compatibility front end. All compilation and linking live in the SDK. */
#include "whale_aot.h"
#include "whale_output.h"
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    FILE *in;
    char *source = NULL;
    long length;
    int rc = 1;
    if (argc != 3) {
        fprintf(stderr, "usage: whale-link generated.c output\n");
        return 1;
    }
    in = fopen(argv[1], "rb");
    if (!in || fseek(in, 0, SEEK_END) || (length = ftell(in)) <= 0 ||
        fseek(in, 0, SEEK_SET) || !(source = malloc((size_t)length + 1)) ||
        fread(source, 1, length, in) != (size_t)length || memchr(source, 0, length)) {
        fprintf(stderr, "whale-link: cannot read source %s\n", argv[1]);
    } else {
        source[length] = 0;
        rc = whale_output_image(source, NULL, argv[2]) != 0;
    }
    if (in)
        fclose(in);
    free(source);
    return rc;
}
