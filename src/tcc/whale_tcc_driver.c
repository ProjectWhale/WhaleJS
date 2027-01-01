/* Standalone cross compiler. The WhaleJS lexer is never entered here.
   Keep its hook local to this tool, outside the runtime's shared TCCState. */
#include "../whale_dbg.h"
#include "tcc.c"

_Thread_local int whale_tok_active;
void whale_next_token(void)
{
    abort();
}
