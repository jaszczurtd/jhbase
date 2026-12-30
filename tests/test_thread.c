#include "jb/array.h"
#include "jb/thread.h"
#include "unity.h"

enum {
  WORKERS = 4,
  ROUNDS = 200000,
  /* Far above every wait of a passing test, so a broken wait fails an
   * assertion and does not hang. */
  LIMIT_MS = 10000,
  PROMPT_MS = LIMIT_MS / 2
};

/* Static objects, usable without jb_mutex_init and jb_cond_init. */
static jb_mutex_t static_lock = JB_MUTEX_INIT;
static jb_cond_t static_changed = JB_COND_INIT;

typedef struct {
  jb_mutex_t *lock;
  jb_cond_t *changed;
  unsigned long counter;
  unsigned finished;
  uint32_t delay_ms;
} work_t;

void setUp(void) {}
void tearDown(void) {}

static void finish(work_t *work) {
  jb_mutex_lock(work->lock);
  ++work->finished;
  jb_cond_notify_all(work->changed);
  jb_mutex_unlock(work->lock);
}

static void count_rounds(void *context) {
  work_t *work = context;
  for (unsigned round = 0; round < ROUNDS; ++round) {
    jb_mutex_lock(work->lock);
    ++work->counter;
    jb_mutex_unlock(work->lock);
  }
  finish(work);
}

static void finish_later(void *context) {
  work_t *work = context;
  jb_sleep_ms(work->delay_ms);
  finish(work);
}

static void invalid_parameters(void) {
  jb_thread_t thread;
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_mutex_init(NULL));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_cond_init(NULL));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_thread_start(NULL, finish_later, NULL));
  TEST_ASSERT_EQUAL_INT(HAL_EINVAL, jb_thread_start(&thread, NULL, NULL));
  jb_mutex_destroy(NULL);
  jb_cond_destroy(NULL);
}

/* Detached threads take no join, so the test learns of their end through the
 * static condition. Lost updates of the counter mean the lock let two threads
 * in at once. */
static void detached_threads_share_a_static_lock(void) {
  static work_t work = {&static_lock, &static_changed, 0, 0, 0};
  for (unsigned index = 0; index < WORKERS; ++index) {
    jb_thread_t thread;
    TEST_ASSERT_EQUAL_INT(HAL_OK, jb_thread_start(&thread, count_rounds, &work));
    jb_thread_detach(&thread);
  }
  jb_mutex_lock(&static_lock);
  while (work.finished < WORKERS)
    jb_cond_wait(&static_changed, &static_lock);
  const unsigned long counted = work.counter;
  jb_mutex_unlock(&static_lock);
  TEST_ASSERT_EQUAL_UINT64((uint64_t)WORKERS * ROUNDS, counted);
}

static void joined_threads_share_a_created_lock(void) {
  jb_mutex_t lock;
  jb_cond_t changed;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_mutex_init(&lock));
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_cond_init(&changed));
  work_t work = {&lock, &changed, 0, 0, 0};
  jb_thread_t threads[WORKERS];
  /* The threads use this frame, so every one that started is joined before
   * an assertion can leave it. */
  size_t started = 0;
  while (started < COUNTOF(threads) &&
         jb_thread_start(&threads[started], count_rounds, &work) == HAL_OK)
    ++started;
  for (size_t index = 0; index < started; ++index)
    jb_thread_join(&threads[index]);
  jb_cond_destroy(&changed);
  jb_mutex_destroy(&lock);
  TEST_ASSERT_EQUAL_UINT(COUNTOF(threads), started);
  TEST_ASSERT_EQUAL_UINT(WORKERS, work.finished);
  TEST_ASSERT_EQUAL_UINT64((uint64_t)WORKERS * ROUNDS, work.counter);
}

static void join_waits_for_the_end_of_the_thread(void) {
  work_t work = {&static_lock, &static_changed, 0, 0, 200};
  jb_thread_t thread;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_thread_start(&thread, finish_later, &work));
  jb_thread_join(&thread);
  TEST_ASSERT_EQUAL_UINT(1, work.finished);
}

static void try_join_releases_only_an_ended_thread(void) {
  work_t work = {&static_lock, &static_changed, 0, 0, 0};
  jb_mutex_lock(&static_lock); /* the thread ends only after it took this lock */
  jb_thread_t thread;
  const hal_status_t status = jb_thread_start(&thread, finish_later, &work);
  bool ended = status == HAL_OK && jb_thread_try_join(&thread);
  const bool early = ended;
  jb_mutex_unlock(&static_lock);
  TEST_ASSERT_EQUAL_INT(HAL_OK, status);
  for (const uint64_t started = jb_monotonic_ms();
       !ended && jb_monotonic_ms() - started < LIMIT_MS;) {
    ended = jb_thread_try_join(&thread);
    jb_sleep_ms(1);
  }
  if (!ended)
    jb_thread_join(&thread); /* it uses this frame */
  TEST_ASSERT_FALSE(early);
  TEST_ASSERT_TRUE(ended);
  TEST_ASSERT_EQUAL_UINT(1, work.finished);
}

/* Wait the whole limit although nothing notifies. The limit is longer than a
 * second, so both parts of the deadline count. A wait that returns early needs
 * many calls for it; one that never returns fails the test timeout. */
static void expect_wait_limit(jb_cond_t *changed) {
  enum { WAIT_MS = 1100 };
  unsigned calls = 0;
  jb_mutex_lock(&static_lock);
  const uint64_t started = jb_monotonic_ms();
  uint64_t elapsed = 0;
  while (elapsed < WAIT_MS) {
    jb_cond_wait_for(changed, &static_lock, (uint32_t)(WAIT_MS - elapsed));
    ++calls;
    elapsed = jb_monotonic_ms() - started;
  }
  jb_mutex_unlock(&static_lock);
  TEST_ASSERT_LESS_THAN_UINT(5, calls);
  TEST_ASSERT_LESS_THAN_UINT64(PROMPT_MS, elapsed);
}

static void wait_ends_at_its_limit(void) {
  jb_cond_t created;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_cond_init(&created));
  expect_wait_limit(&created);
  jb_cond_destroy(&created);
  expect_wait_limit(&static_changed);
}

static void zero_limit_returns_at_once(void) {
  jb_mutex_lock(&static_lock);
  const uint64_t started = jb_monotonic_ms();
  jb_cond_wait_for(&static_changed, &static_lock, 0);
  const uint64_t elapsed = jb_monotonic_ms() - started;
  jb_mutex_unlock(&static_lock);
  TEST_ASSERT_LESS_THAN_UINT64(PROMPT_MS, elapsed);
}

/* The notification ends a long wait early; without it the wait takes the
 * whole limit and the elapsed time fails. */
static void notification_ends_a_wait(void) {
  jb_cond_t changed;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_cond_init(&changed));
  work_t work = {&static_lock, &changed, 0, 0, 20};
  jb_thread_t thread;
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_thread_start(&thread, finish_later, &work));
  jb_mutex_lock(&static_lock);
  const uint64_t started = jb_monotonic_ms();
  uint64_t elapsed = 0;
  while (work.finished == 0 && elapsed < LIMIT_MS) {
    jb_cond_wait_for(&changed, &static_lock, (uint32_t)(LIMIT_MS - elapsed));
    elapsed = jb_monotonic_ms() - started;
  }
  const unsigned finished = work.finished;
  jb_mutex_unlock(&static_lock);
  jb_thread_join(&thread);
  jb_cond_destroy(&changed);
  TEST_ASSERT_EQUAL_UINT(1, finished);
  TEST_ASSERT_LESS_THAN_UINT64(PROMPT_MS, elapsed);
}

typedef struct {
  jb_mutex_t lock;
  jb_cond_t changed;
  bool released;
  unsigned waiting;
  unsigned woken;
} gate_t;

static void wait_at_the_gate(void *context) {
  gate_t *gate = context;
  jb_mutex_lock(&gate->lock);
  ++gate->waiting;
  while (!gate->released)
    jb_cond_wait(&gate->changed, &gate->lock);
  ++gate->woken;
  jb_mutex_unlock(&gate->lock);
}

/* Poll a counter of the gate until it reaches WORKERS or the limit passes. */
static unsigned gate_count(gate_t *gate, const unsigned *counter, uint32_t limit_ms) {
  const uint64_t started = jb_monotonic_ms();
  for (;;) {
    jb_mutex_lock(&gate->lock);
    const unsigned count = *counter;
    jb_mutex_unlock(&gate->lock);
    if (count >= WORKERS || jb_monotonic_ms() - started >= limit_ms)
      return count;
    jb_sleep_ms(1);
  }
}

/* One notification wakes every thread that waits, not one of them. */
static void notification_wakes_every_waiting_thread(void) {
  gate_t gate = {JB_MUTEX_INIT, JB_COND_INIT, false, 0, 0};
  jb_thread_t threads[WORKERS];
  size_t started = 0;
  while (started < COUNTOF(threads) &&
         jb_thread_start(&threads[started], wait_at_the_gate, &gate) == HAL_OK)
    ++started;
  /* A thread counts itself under the lock that its wait releases, so the
   * full count means that every thread waits. */
  const unsigned waiting =
      started == COUNTOF(threads) ? gate_count(&gate, &gate.waiting, LIMIT_MS) : 0;
  jb_mutex_lock(&gate.lock);
  gate.released = true;
  jb_cond_notify_all(&gate.changed);
  jb_mutex_unlock(&gate.lock);
  const unsigned woken = gate_count(&gate, &gate.woken, 1000);
  /* Let threads that the notification missed end too, so they can be joined. */
  for (size_t index = 0; index < started; ++index) {
    jb_mutex_lock(&gate.lock);
    jb_cond_notify_all(&gate.changed);
    jb_mutex_unlock(&gate.lock);
    jb_sleep_ms(1);
  }
  for (size_t index = 0; index < started; ++index)
    jb_thread_join(&threads[index]);
  TEST_ASSERT_EQUAL_UINT(COUNTOF(threads), started);
  TEST_ASSERT_EQUAL_UINT(WORKERS, waiting);
  TEST_ASSERT_EQUAL_UINT(WORKERS, woken);
}

static void sleep_takes_its_time_on_a_clock_that_never_steps_back(void) {
  const uint64_t started = jb_monotonic_ms();
  jb_sleep_ms(100);
  const uint64_t elapsed = jb_monotonic_ms() - started;
  /* A Windows wait can end one timer tick (about 16 ms) early. */
  TEST_ASSERT_GREATER_OR_EQUAL_UINT64(80, elapsed);
  TEST_ASSERT_LESS_THAN_UINT64(PROMPT_MS, elapsed);
  uint64_t previous = jb_monotonic_ms();
  for (unsigned reading = 0; reading < 1000; ++reading) {
    const uint64_t now = jb_monotonic_ms();
    TEST_ASSERT_GREATER_OR_EQUAL_UINT64(previous, now);
    previous = now;
  }
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(invalid_parameters);
  /* First, so its detached threads have ended long before the process does. */
  RUN_TEST(detached_threads_share_a_static_lock);
  RUN_TEST(joined_threads_share_a_created_lock);
  RUN_TEST(join_waits_for_the_end_of_the_thread);
  RUN_TEST(try_join_releases_only_an_ended_thread);
  RUN_TEST(wait_ends_at_its_limit);
  RUN_TEST(zero_limit_returns_at_once);
  RUN_TEST(notification_ends_a_wait);
  RUN_TEST(notification_wakes_every_waiting_thread);
  RUN_TEST(sleep_takes_its_time_on_a_clock_that_never_steps_back);
  return UNITY_END();
}
