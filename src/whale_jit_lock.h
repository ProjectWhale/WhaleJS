/*
 * Process-global JIT compile lock and per-thread reentrancy guard.
 *
 * TinyCC's state and the generator's scratch buffers are process-global
 * singletons, so every public entry that touches them is serialized here. The
 * lock is recursive: an entry may call a lower-level entry on the same thread.
 * in_compile is per-thread and rejects a nested compile attempt, which the
 * single TCCState cannot support.
 */
#ifndef WHALE_JIT_LOCK_H
#define WHALE_JIT_LOCK_H

#ifdef __cplusplus
extern "C" {
#endif

void JS_WhaleJitLock(void);
void JS_WhaleJitUnlock(void);

/* Acquire the lock and claim the per-thread compile guard. Returns 0 when this
   thread is already inside a compile; the lock is not held in that case. */
int  JS_WhaleJitCompileEnter(void);
void JS_WhaleJitCompileLeave(void);
int  JS_WhaleJitInCompile(void);

#ifdef __cplusplus
}
#endif

#endif /* WHALE_JIT_LOCK_H */
