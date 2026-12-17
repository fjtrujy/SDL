/*
  Simple DirectMedia Layer
  Copyright (C) 1997-2026 Sam Lantinga <slouken@libsdl.org>

  This software is provided 'as-is', without any express or implied
  warranty.  In no event will the authors be held liable for any damages
  arising from the use of this software.

  Permission is granted to anyone to use this software for any purpose,
  including commercial applications, and to alter it and redistribute it
  freely, subject to the following restrictions:

  1. The origin of this software must not be misrepresented; you must not
     claim that you wrote the original software. If you use this software
     in a product, an acknowledgment in the product documentation would be
     appreciated but is not required.
  2. Altered source versions must be plainly marked as such, and must not be
     misrepresented as being the original software.
  3. This notice may not be removed or altered from any source distribution.
*/
#include "SDL_internal.h"

#if defined(SDL_THREAD_PSP) && defined(SDL_THREAD_GENERIC_RWLOCK_SUFFIX)

/* PSP read-write locks: lock-free uncontended acquisition/release using Allegrex
 * LL/SC, mutex+condition only for the blocking path. Reader recursive
 * semantics and reader preference match the existing generic implementation.
 * All state/waiter operations are sequentially consistent to ensure
 * registration + recheck cannot lose an unlock notification. */
struct SDL_RWLock
{
    SDL_Mutex *mutex;
    SDL_Condition *condition;
    int state;       /* -1 exclusive writer, >= 0 number of read locks */
    int waiters;     /* registered blocking operations */
};

SDL_FORCE_INLINE int load(const int *p)
{
    return __atomic_load_n(p, __ATOMIC_SEQ_CST);
}

SDL_FORCE_INLINE bool cas(int *p, int old, int next)
{
    return __atomic_compare_exchange_n(p, &old, next, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
}

SDL_RWLock *SDL_CreateRWLock(void)
{
    SDL_RWLock *rw = SDL_calloc(1, sizeof(*rw));
    if (!rw) return NULL;
    rw->mutex = SDL_CreateMutex();
    if (rw->mutex) rw->condition = SDL_CreateCondition();
    if (!rw->mutex || !rw->condition) {
        SDL_DestroyCondition(rw->condition);
        SDL_DestroyMutex(rw->mutex);
        SDL_free(rw);
        return NULL;
    }
    return rw;
}

void SDL_DestroyRWLock(SDL_RWLock *rw)
{
    if (rw) {
        SDL_assert(load(&rw->state) == 0 && load(&rw->waiters) == 0);
        SDL_DestroyCondition(rw->condition);
        SDL_DestroyMutex(rw->mutex);
        SDL_free(rw);
    }
}

SDL_FORCE_INLINE bool try_read(SDL_RWLock *rw)
{
    int state = load(&rw->state);
    while (state >= 0 && state < SDL_MAX_SINT32) {
        if (cas(&rw->state, state, state + 1)) return true;
        state = load(&rw->state);
    }
    return false;
}
SDL_FORCE_INLINE bool try_write(SDL_RWLock *rw)
{
    return cas(&rw->state, 0, -1);
}

bool SDL_TryLockRWLockForReading(SDL_RWLock *rw)
{
    return !rw || try_read(rw);
}
bool SDL_TryLockRWLockForWriting(SDL_RWLock *rw)
{
    return !rw || try_write(rw);
}

static void wait_lock(SDL_RWLock *rw, bool writing)
{
    SDL_LockMutex(rw->mutex);
    __atomic_add_fetch(&rw->waiters, 1, __ATOMIC_SEQ_CST);
    /* Register before rechecking under mutex. If release ran before the
     * registration, the recheck can acquire; otherwise it will signal. */
    while (!(writing ? try_write(rw) : try_read(rw))) {
        SDL_WaitCondition(rw->condition, rw->mutex);
    }
    __atomic_sub_fetch(&rw->waiters, 1, __ATOMIC_SEQ_CST);
    SDL_UnlockMutex(rw->mutex);
}

void SDL_LockRWLockForReading(SDL_RWLock *rw) SDL_NO_THREAD_SAFETY_ANALYSIS
{
    if (rw && !try_read(rw)) wait_lock(rw, false);
}
void SDL_LockRWLockForWriting(SDL_RWLock *rw) SDL_NO_THREAD_SAFETY_ANALYSIS
{
    if (rw && !try_write(rw)) wait_lock(rw, true);
}

void SDL_UnlockRWLock(SDL_RWLock *rw) SDL_NO_THREAD_SAFETY_ANALYSIS
{
    if (!rw) return;
    int state, next;
    do {
        state = load(&rw->state);
        SDL_assert(state == -1 || state > 0);
        if (!state) return; /* unlocking an unowned lock is undefined */
        next = state < 0 ? 0 : state - 1;
    } while (!cas(&rw->state, state, next));
    if (!next && load(&rw->waiters)) {
        SDL_LockMutex(rw->mutex);
        if (load(&rw->waiters)) SDL_BroadcastCondition(rw->condition);
        SDL_UnlockMutex(rw->mutex);
    }
}

#endif /* PSP native RWLock */
