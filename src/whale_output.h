/* Shared file handling for the CLI front ends. */
#ifndef WHALE_OUTPUT_H
#define WHALE_OUTPUT_H
#include <stdio.h>
#include <stdlib.h>
#include "whale_aot.h"
#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

static int whale_output_file(const char *path, const void *bytes, size_t size, int executable)
{
    FILE *out = fopen(path, "wb");
    if (!out)
        return -1;
    int error = fwrite(bytes, 1, size, out) != size;
#ifndef _WIN32
    if (executable && !error) {
        struct stat st;
        if (fstat(fileno(out), &st) ||
            fchmod(fileno(out), (st.st_mode & 0666) | ((st.st_mode & 0444) >> 2)))
            error = 1;
    }
#else
    (void)executable;
#endif
    return fclose(out) || error ? -1 : 0;
}

static int whale_output_image(const char *source, const char *target, const char *path)
{
    unsigned char *bytes;
    size_t size;
    if (JS_WhaleAOTBuild(source, target, &bytes, &size)) {
        fprintf(stderr, "cannot compile or link %s\n", path);
        return -1;
    }
    int rc = whale_output_file(path, bytes, size, !target);
    free(bytes);
    if (rc)
        fprintf(stderr, "cannot write %s\n", path);
    return rc;
}
#endif
