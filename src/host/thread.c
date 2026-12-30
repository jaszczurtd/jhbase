#ifndef _WIN32
#define _GNU_SOURCE /* pthread_tryjoin_np */
#endif

#include "jb/thread.h"
#include <stdlib.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <process.h>
#include <windows.h>
JB_STATIC_ASSERT(sizeof(SRWLOCK) == sizeof(void *) && sizeof(CONDITION_VARIABLE) == sizeof(void *),
                 "jb lock and condition storage must hold the Windows objects");
#else
#include <time.h>
#endif

typedef struct {
  jb_thread_fn entry;
  void *context;
} jt_start_t;

static void jt_run(void *argument) {
  const jt_start_t start = *(jt_start_t *)argument;
  free(argument);
  start.entry(start.context);
}

#ifdef _WIN32
static unsigned __stdcall jt_native_entry(void *argument) {
  jt_run(argument);
  return 0;
}
#else
static void *jt_native_entry(void *argument) {
  jt_run(argument);
  return NULL;
}
#endif

hal_status_t jb_mutex_init(jb_mutex_t *mutex) {
  if (mutex == NULL)
    return HAL_EINVAL;
#ifdef _WIN32
  InitializeSRWLock((SRWLOCK *)&mutex->native);
  return HAL_OK;
#else
  return pthread_mutex_init(&mutex->native, NULL) == 0 ? HAL_OK : HAL_ENOMEM;
#endif
}

void jb_mutex_destroy(jb_mutex_t *mutex) {
#ifdef _WIN32
  (void)mutex;
#else
  if (mutex != NULL)
    (void)pthread_mutex_destroy(&mutex->native);
#endif
}

void jb_mutex_lock(jb_mutex_t *mutex) {
#ifdef _WIN32
  AcquireSRWLockExclusive((SRWLOCK *)&mutex->native);
#else
  (void)pthread_mutex_lock(&mutex->native);
#endif
}

void jb_mutex_unlock(jb_mutex_t *mutex) {
#ifdef _WIN32
  ReleaseSRWLockExclusive((SRWLOCK *)&mutex->native);
#else
  (void)pthread_mutex_unlock(&mutex->native);
#endif
}

hal_status_t jb_cond_init(jb_cond_t *condition) {
  if (condition == NULL)
    return HAL_EINVAL;
#ifdef _WIN32
  InitializeConditionVariable((CONDITION_VARIABLE *)&condition->native);
  return HAL_OK;
#else
  pthread_condattr_t attributes;
  if (pthread_condattr_init(&attributes) != 0)
    return HAL_ENOMEM;
  const bool created = pthread_condattr_setclock(&attributes, CLOCK_MONOTONIC) == 0 &&
                       pthread_cond_init(&condition->native, &attributes) == 0;
  (void)pthread_condattr_destroy(&attributes);
  condition->monotonic = created;
  return created ? HAL_OK : HAL_ENOMEM;
#endif
}

void jb_cond_destroy(jb_cond_t *condition) {
#ifdef _WIN32
  (void)condition;
#else
  if (condition != NULL)
    (void)pthread_cond_destroy(&condition->native);
#endif
}

void jb_cond_notify_all(jb_cond_t *condition) {
#ifdef _WIN32
  WakeAllConditionVariable((CONDITION_VARIABLE *)&condition->native);
#else
  (void)pthread_cond_broadcast(&condition->native);
#endif
}

void jb_cond_wait(jb_cond_t *condition, jb_mutex_t *mutex) {
#ifdef _WIN32
  (void)SleepConditionVariableSRW((CONDITION_VARIABLE *)&condition->native,
                                  (SRWLOCK *)&mutex->native, INFINITE, 0);
#else
  (void)pthread_cond_wait(&condition->native, &mutex->native);
#endif
}

void jb_cond_wait_for(jb_cond_t *condition, jb_mutex_t *mutex, uint32_t milliseconds) {
#ifdef _WIN32
  /* INFINITE is the largest value; a limit that long still ends. */
  const DWORD limit = milliseconds == INFINITE ? INFINITE - 1u : milliseconds;
  (void)SleepConditionVariableSRW((CONDITION_VARIABLE *)&condition->native,
                                  (SRWLOCK *)&mutex->native, limit, 0);
#else
  /* The deadline is absolute on the clock the condition was created with. */
  struct timespec until;
  (void)clock_gettime(condition->monotonic ? CLOCK_MONOTONIC : CLOCK_REALTIME, &until);
  until.tv_sec += (time_t)(milliseconds / 1000u);
  until.tv_nsec += (long)(milliseconds % 1000u) * 1000000L;
  if (until.tv_nsec >= 1000000000L) {
    until.tv_sec += 1;
    until.tv_nsec -= 1000000000L;
  }
  (void)pthread_cond_timedwait(&condition->native, &mutex->native, &until);
#endif
}

hal_status_t jb_thread_start(jb_thread_t *thread, jb_thread_fn entry, void *context) {
  if (thread == NULL || entry == NULL)
    return HAL_EINVAL;
  jt_start_t *start = malloc(sizeof(*start));
  if (start == NULL)
    return HAL_ENOMEM;
  start->entry = entry;
  start->context = context;
#ifdef _WIN32
  const uintptr_t native = _beginthreadex(NULL, 0, jt_native_entry, start, 0, NULL);
  const bool started = native != 0u;
  if (started)
    thread->native = (void *)native;
#else
  pthread_t native;
  const bool started = pthread_create(&native, NULL, jt_native_entry, start) == 0;
  if (started)
    thread->native = native;
#endif
  if (!started) {
    free(start);
    return HAL_EAGAIN;
  }
  return HAL_OK;
}

void jb_thread_join(jb_thread_t *thread) {
#ifdef _WIN32
  (void)WaitForSingleObject((HANDLE)thread->native, INFINITE);
  (void)CloseHandle((HANDLE)thread->native);
#else
  (void)pthread_join(thread->native, NULL);
#endif
}

bool jb_thread_try_join(jb_thread_t *thread) {
#ifdef _WIN32
  if (WaitForSingleObject((HANDLE)thread->native, 0) != WAIT_OBJECT_0)
    return false;
  (void)CloseHandle((HANDLE)thread->native);
  return true;
#else
  return pthread_tryjoin_np(thread->native, NULL) == 0;
#endif
}

void jb_thread_detach(jb_thread_t *thread) {
#ifdef _WIN32
  (void)CloseHandle((HANDLE)thread->native);
#else
  (void)pthread_detach(thread->native);
#endif
}

/* A fine clock: a coarse Windows tick could read before a deadline that a
 * timer of the system has already passed. */
uint64_t jb_monotonic_ms(void) {
#ifdef _WIN32
  LARGE_INTEGER counter, frequency;
  (void)QueryPerformanceCounter(&counter);
  (void)QueryPerformanceFrequency(&frequency);
  const uint64_t ticks = (uint64_t)counter.QuadPart, rate = (uint64_t)frequency.QuadPart;
  return ticks / rate * 1000u + ticks % rate * 1000u / rate;
#else
  struct timespec now;
  (void)clock_gettime(CLOCK_MONOTONIC, &now);
  return (uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u;
#endif
}

void jb_sleep_ms(uint32_t milliseconds) {
#ifdef _WIN32
  Sleep(milliseconds == INFINITE ? INFINITE - 1u : milliseconds);
#else
  struct timespec duration = {(time_t)(milliseconds / 1000u),
                              (long)(milliseconds % 1000u) * 1000000L};
  while (nanosleep(&duration, &duration) != 0) {
  }
#endif
}
