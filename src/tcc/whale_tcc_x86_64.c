/* Override the engine's native target flags for this AOT backend. */
#undef TCC_TARGET_X86_64
#undef TCC_TARGET_ARM64
#undef TCC_TARGET_I386
#undef TCC_TARGET_PE
#define TCC_TARGET_X86_64 1
#define WHALE_TCC_OBJECT JS_WhaleTccObjectX86_64
#include "whale_tcc_object.inc"
