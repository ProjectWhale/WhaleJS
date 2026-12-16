/*
 * WhaleJS diagnostic switches - build-time, not runtime configuration.
 *
 * Every WHALE_* environment variable read here is a development diagnostic
 * (dump the generated source, report why a function did not compile, count
 * struct helper calls). They are debugging aids for working ON this engine,
 * not configuration for the programs that run on it, so they only exist in a
 * debug build: configure with
 *
 *     xmake f -p mingw -m release --whale_debug=y
 *
 * and WHALE_DEBUG is defined; without it every switch reads as "off", the
 * prints are absent from the binary, and no environment lookup happens.
 * See notes <61> for the full inventory and the reason each exists.
 */
#ifndef WHALE_DBG_H
#define WHALE_DBG_H

#include <stdlib.h>

/* A diagnostic on a FAILURE path, present in every build.

   The switches below are read on the hot path - some once per opcode - so they
   are compiled out of a release build, and the price is that a release build
   can say "this function did not compile" but never why. Failure paths are
   different: they run once per refused function, a getenv there is invisible
   next to the compile that just failed, and the answer is exactly what a bug
   report needs. WhaleNode's census could not see a single [bail-step] line for
   that reason - the one diagnostic that says which opcode the step path also
   refused was compiled away.

   Use this for anything printed on the way out of a failed compile; keep
   whale_dbg_env for anything that runs while code is working. */
#define whale_fail_env(name) (getenv(name) != NULL)

#ifdef WHALE_DEBUG

#define whale_dbg_env(name) (getenv(name) != NULL)

#else

#define whale_dbg_env(name) 0

#endif

#endif /* WHALE_DBG_H */
