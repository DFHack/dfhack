/**
Copyright © 2018 Pauli <suokkos@gmail.com>

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any
damages arising from the use of this software.

Permission is granted to anyone to use this software for any
purpose, including commercial applications, and to alter it and
redistribute it freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must
   not claim that you wrote the original software. If you use this
   software in a product, an acknowledgment in the product
   documentation would be appreciated but is not required.

2. Altered source versions must be plainly marked as such, and
   must not be misrepresented as being the original software.

3. This notice may not be removed or altered from any source
   distribution.
 */

#pragma once

#ifdef _MSC_VER
#include <windows.h>
#else
#include <pthread.h>
#endif

#include <stdlib.h>

/*! \file dfhack_llimits.h
 * dfhack specific lua porting header that overrides lua defaults for thread
 * safety.
 */

#ifdef _MSC_VER
typedef CRITICAL_SECTION mutex_t;
#else
typedef pthread_mutex_t mutex_t;
#endif

// this structure is copied into memory just before every lua_State.  it is reached by a negative memory offset from the lua_State.
// a lua_State is everything needed by a thread.  it, and extraspace aka dfhack_lua_extra_state live in a struct LX.
// (the root of a Lua execution context is a struct LX and a struct global_State inside a struct LG.)
// the size of this struct dfhack_lua_extra_state should be a multiple of 8 bytes.
typedef struct dfhack_lua_extra_state {
    unsigned long long topguard;
    mutex_t* mutex;  // shared between all lua_States that descend from a particular global_State.
    unsigned long long bottomguard;
} dfhack_lua_extra_state;

#define luai_mutex(L) ((dfhack_lua_extra_state*)lua_getextraspace(L))->mutex

#ifdef _MSC_VER
//#define luai_userstateopen(L) luai_mutex(L) = (mutex_t*)malloc(sizeof(mutex_t)); InitializeCriticalSection(luai_mutex(L))
//#define luai_userstateclose(L) lua_unlock(L); DeleteCriticalSection(luai_mutex(L)); free(luai_mutex(L))
#define dfhack_userstateisok(L) do { \
    assert(((dfhack_lua_extra_state*)lua_getextraspace(L))->topguard == (0x6472617547706F54ULL)); \
    assert(((dfhack_lua_extra_state*)lua_getextraspace(L))->bottomguard == (0x6472617547746F42ULL)); } while (0);
#define luai_userstateopen(/*lua_State with a full LG structure new_context*/ L) do { \
    assert(sizeof(dfhack_lua_extra_state) % 8 == 0); \
    ((dfhack_lua_extra_state*)lua_getextraspace(L))->topguard =  (0x6472617547706F54ULL); \
    ((dfhack_lua_extra_state*)lua_getextraspace(L))->bottomguard = ( 0x6472617547746F42ULL); \
    luai_mutex(L) = (mutex_t*)malloc(sizeof(mutex_t)); InitializeCriticalSection(luai_mutex(L)); \
    dfhack_userstateisok(L); } while (0);
#define luai_userstateclose(/*lua_State with a full LG structure new_context*/ L) do { \
    dfhack_userstateisok(L); lua_unlock(L); DeleteCriticalSection(luai_mutex(L)); free(luai_mutex(L)); } while (0);
#define lua_lock(L)             do { dfhack_userstateisok(L); EnterCriticalSection(luai_mutex(L)); } while (0);
#define lua_unlock(L)           do { dfhack_userstateisok(L); LeaveCriticalSection(luai_mutex(L)); } while (0);
#define luai_userstatethread(/*lua_State current_thread*/ L, /*lua_State with a LX structure new_thread*/ L1) do { } while (0);
#define luai_userstatefree(/*lua_State current_thread*/ L, /*lua_State with a LX structure new_thread*/ L1) do { } while (0);
#else
#define luai_userstateopen(L) do { \
        luai_mutex(L) = (mutex_t*)malloc(sizeof(mutex_t)); \
        pthread_mutexattr_t attr; \
        pthread_mutexattr_init(&attr); \
        pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE); \
        pthread_mutex_init(luai_mutex(L), &attr); \
        pthread_mutexattr_destroy(&attr); \
    } while (0)
#define luai_userstateclose(L) do { \
        lua_unlock(L); \
        pthread_mutex_destroy(luai_mutex(L)); \
        free(luai_mutex(L)); \
    } while (0)
#define lua_lock(L) pthread_mutex_lock(luai_mutex(L))
#define lua_unlock(L) pthread_mutex_unlock(luai_mutex(L))
#endif
