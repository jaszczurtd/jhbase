#ifndef JB_THREAD_H
#define JB_THREAD_H

/** @file thread.h
 * Threads, locks, condition variables and a monotonic clock for Linux and
 * Windows host programs. Enable JHBASE_HOST and link jb::host.
 *
 * jb_thread_t, jb_mutex_t and jb_cond_t hold the native object of the
 * platform, so they need no allocation and a lock or a condition can be a
 * static object. Do not copy or move one that is in use.
 */
#include "jb/status.h"
#include <stdbool.h>
#include <stdint.h>

#ifndef _WIN32
#include <pthread.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

/** A lock that one thread holds at a time. It is not recursive: a thread that
 * locks it twice deadlocks. */
typedef struct jb_mutex {
#ifdef _WIN32
  void *native; /**< SRWLOCK. */
#else
  pthread_mutex_t native;
#endif
} jb_mutex_t;

/** A condition that threads wait for under a jb_mutex_t. */
typedef struct jb_cond {
#ifdef _WIN32
  void *native; /**< CONDITION_VARIABLE. */
#else
  pthread_cond_t native;
  bool monotonic; /**< jb_cond_wait_for measures on the monotonic clock. */
#endif
} jb_cond_t;

/** A started thread, until it is joined or detached. */
typedef struct jb_thread {
#ifdef _WIN32
  void *native; /**< Thread HANDLE. */
#else
  pthread_t native;
#endif
} jb_thread_t;

JB_STATIC_ASSERT(JB_ALIGNOF(jb_mutex_t) >= JB_ALIGNOF(void *) &&
                     JB_ALIGNOF(jb_cond_t) >= JB_ALIGNOF(void *),
                 "jb requires natural lock and condition alignment");

/** Initializer of a static or automatic jb_mutex_t; such a lock needs no
 * jb_mutex_init and no jb_mutex_destroy. */
#ifdef _WIN32
#define JB_MUTEX_INIT                                                                              \
  { 0 }
#else
#define JB_MUTEX_INIT                                                                              \
  { PTHREAD_MUTEX_INITIALIZER }
#endif

/** Initializer of a static or automatic jb_cond_t; such a condition needs no
 * jb_cond_init and no jb_cond_destroy. On Linux its jb_cond_wait_for measures
 * on the wall clock, so a clock adjustment shortens or lengthens that wait;
 * use jb_cond_init where the limit matters. */
#ifdef _WIN32
#define JB_COND_INIT                                                                               \
  { 0 }
#else
#define JB_COND_INIT                                                                               \
  { PTHREAD_COND_INITIALIZER, false }
#endif

/** Function a thread runs. It must not throw across the C API. */
typedef void (*jb_thread_fn)(void *context);

/** Prepare an unlocked lock.
 * @param mutex Required storage; initialize it once.
 * @return HAL_OK, HAL_EINVAL for NULL, or HAL_ENOMEM when the system cannot
 * create another lock. */
hal_status_t jb_mutex_init(jb_mutex_t *mutex);

/** Release a lock from jb_mutex_init that no thread holds or waits for.
 * @param mutex NULL is ignored. */
void jb_mutex_destroy(jb_mutex_t *mutex);

/** Wait until the lock is free and take it.
 * @param mutex Required lock that the calling thread does not hold. */
void jb_mutex_lock(jb_mutex_t *mutex);

/** Give the lock back.
 * @param mutex Required lock that the calling thread holds. */
void jb_mutex_unlock(jb_mutex_t *mutex);

/** Prepare a condition whose jb_cond_wait_for measures on the monotonic clock.
 * @param condition Required storage; initialize it once.
 * @return HAL_OK, HAL_EINVAL for NULL, or HAL_ENOMEM when the system cannot
 * create another condition. */
hal_status_t jb_cond_init(jb_cond_t *condition);

/** Release a condition from jb_cond_init that no thread waits for.
 * @param condition NULL is ignored. */
void jb_cond_destroy(jb_cond_t *condition);

/** Wake every thread waiting for the condition. Change the state the waiters
 * test while holding their lock, or a waiter can miss the change.
 * @param condition Required condition. */
void jb_cond_notify_all(jb_cond_t *condition);

/** Release the lock, wait for a notification and take the lock again. The
 * call can also return without a notification, so test the awaited state in a
 * loop.
 * @param condition Required condition.
 * @param mutex Required lock that the calling thread holds. */
void jb_cond_wait(jb_cond_t *condition, jb_mutex_t *mutex);

/** jb_cond_wait that returns after at most about @p milliseconds. The call
 * does not report why it returned: test the awaited state, and keep an own
 * deadline from jb_monotonic_ms where the total time is limited.
 * @param condition Required condition.
 * @param mutex Required lock that the calling thread holds.
 * @param milliseconds Longest wait; 0 returns after releasing and taking the
 * lock once. */
void jb_cond_wait_for(jb_cond_t *condition, jb_mutex_t *mutex, uint32_t milliseconds);

/** Run entry(context) on a new thread. Every started thread needs exactly one
 * jb_thread_join, successful jb_thread_try_join or jb_thread_detach. On Linux
 * the thread inherits the signal mask of the caller.
 * @param thread Required storage of the started thread; unchanged on failure.
 * @param entry Required function.
 * @param context Passed unchanged to entry. May be NULL.
 * @return HAL_OK, HAL_EINVAL for a NULL thread or entry, HAL_ENOMEM, or
 * HAL_EAGAIN when the system cannot start another thread now. */
hal_status_t jb_thread_start(jb_thread_t *thread, jb_thread_fn entry, void *context);

/** Wait until the thread has ended and release it. Do not call it from the
 * thread itself.
 * @param thread Required thread from jb_thread_start, not joined or detached
 * before. */
void jb_thread_join(jb_thread_t *thread);

/** Release the thread like jb_thread_join, but only when it has already ended.
 * Never waits.
 * @param thread Required thread from jb_thread_start, not joined or detached
 * before.
 * @return true when the thread is released; false when it still runs and needs
 * another call or jb_thread_join. */
bool jb_thread_try_join(jb_thread_t *thread);

/** Let the thread end on its own; the system releases it then. A detached
 * thread still running when the process exits ends with the process.
 * @param thread Required thread from jb_thread_start, not joined or detached
 * before. */
void jb_thread_detach(jb_thread_t *thread);

/** Milliseconds of a monotonic clock that no wall clock adjustment changes.
 * Only differences between two readings of one process are meaningful. */
uint64_t jb_monotonic_ms(void);

/** Suspend the calling thread for at least about @p milliseconds; a Windows
 * wait can end up to one timer tick early. Signals do not shorten the wait on
 * Linux. */
void jb_sleep_ms(uint32_t milliseconds);

#ifdef __cplusplus
}
#endif
#endif
