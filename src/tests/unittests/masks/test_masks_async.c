/*
    This file is part of darktable,
    Copyright (C) 2026 darktable developers.

    darktable is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 3 of the License, or
    (at your option) any later version.

    darktable is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with darktable.  If not, see <http://www.gnu.org/licenses/>.
*/

#include "develop/masks/async.h"
#include <glib.h>
#include <setjmp.h>
#include <stdarg.h>
#include <stddef.h>
#include <cmocka.h>

typedef struct _state_t
{
  GMutex mutex;
  GCond cond;
  GMainContext *context;
  GThread *main_thread;
  gboolean entered, release, worker_timeout, wrong_thread;
  dt_masks_async_t *queue;
  gboolean close_on_apply;
  int ran[4], applied[4];
  int nran, napplied, destroyed;
} _state_t;

typedef struct _request_t
{
  _state_t *state;
  int value;
} _request_t;

static void _run(gpointer data)
{
  _request_t *request = data;
  _state_t *s = request->state;
  g_mutex_lock(&s->mutex);
  if(g_thread_self() == s->main_thread) s->wrong_thread = TRUE;
  s->ran[s->nran++] = request->value;
  if(request->value == 1)
  {
    s->entered = TRUE;
    g_cond_signal(&s->cond);
    const gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
    while(!s->release)
      if(!g_cond_wait_until(&s->cond, &s->mutex, deadline))
      {
        s->worker_timeout = TRUE;
        break;
      }
  }
  g_mutex_unlock(&s->mutex);
}

static void _apply(gpointer data, gpointer owner)
{
  _request_t *request = data;
  _state_t *s = owner;
  assert_ptr_equal(s, request->state);
  assert_ptr_equal(g_thread_self(), s->main_thread);
  s->applied[s->napplied++] = request->value;
  if(s->close_on_apply)
  {
    dt_masks_async_free(s->queue);
    s->queue = NULL;
  }
}

static void _destroy(gpointer data)
{
  _request_t *request = data;
  g_mutex_lock(&request->state->mutex);
  request->state->destroyed++;
  // task data can be destroyed after the main context has dispatched delivery
  g_main_context_wakeup(request->state->context);
  g_mutex_unlock(&request->state->mutex);
  g_free(request);
}

static void _submit(dt_masks_async_t *queue, _state_t *s, int value)
{
  _request_t *request = g_new0(_request_t, 1);
  request->state = s;
  request->value = value;
  dt_masks_async_submit(queue, request);
}

static gboolean _timeout(gpointer data)
{
  *(gboolean *)data = TRUE;
  return G_SOURCE_REMOVE;
}

static void _check_queue(const int mode)
{
  _state_t s = { 0 };
  g_mutex_init(&s.mutex);
  g_cond_init(&s.cond);
  s.main_thread = g_thread_self();
  s.context = g_main_context_new();
  g_main_context_push_thread_default(s.context);
  dt_masks_async_t *queue = dt_masks_async_new(&s, _run, _apply, _destroy);
  s.queue = queue;
  s.close_on_apply = mode == 3;
  _submit(queue, &s, 1);
  g_mutex_lock(&s.mutex);
  const gint64 deadline = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
  while(!s.entered)
    if(!g_cond_wait_until(&s.cond, &s.mutex, deadline)) break;
  const gboolean entered = s.entered;
  g_mutex_unlock(&s.mutex);
  assert_true(entered);

  _submit(queue, &s, 2);
  _submit(queue, &s, 3);
  if(mode == 1)
  {
    dt_masks_async_cancel(queue);
    _submit(queue, &s, 4);
  }
  else if(mode == 2)
  {
    dt_masks_async_free(queue);
    queue = NULL;
  }
  g_mutex_lock(&s.mutex);
  s.release = TRUE;
  g_cond_signal(&s.cond);
  g_mutex_unlock(&s.mutex);

  gboolean expired = FALSE;
  GSource *timer = g_timeout_source_new_seconds(5);
  g_source_set_callback(timer, _timeout, &expired, NULL);
  g_source_attach(timer, s.context);
  const int expected_destroyed = mode == 1 ? 4 : 3;
  while(!expired)
  {
    g_mutex_lock(&s.mutex);
    const gboolean done = s.destroyed == expected_destroyed;
    g_mutex_unlock(&s.mutex);
    if(done) break;
    g_main_context_iteration(s.context, TRUE);
  }
  g_source_destroy(timer);
  g_source_unref(timer);
  dt_masks_async_free(mode == 3 ? s.queue : queue);
  assert_false(expired);
  assert_false(s.worker_timeout);
  assert_false(s.wrong_thread);
  assert_int_equal(s.nran, mode >= 2 ? 1 : 2);
  assert_int_equal(s.ran[0], 1);
  if(mode == 0)
  {
    assert_int_equal(s.ran[1], 3);
    assert_int_equal(s.napplied, 2);
    assert_int_equal(s.applied[0], 1);
    assert_int_equal(s.applied[1], 3);
  }
  else if(mode == 1)
  {
    assert_int_equal(s.ran[1], 4);
    assert_int_equal(s.napplied, 1);
    assert_int_equal(s.applied[0], 4);
  }
  else assert_int_equal(s.napplied, mode == 3 ? 1 : 0);
  g_main_context_pop_thread_default(s.context);
  g_main_context_unref(s.context);
  g_cond_clear(&s.cond);
  g_mutex_clear(&s.mutex);
}

static void test_latest_pending_replaces_intermediate(void **state) { _check_queue(0); }
static void test_cancel_discards_results_and_allows_reuse(void **state) { _check_queue(1); }
static void test_owner_can_close_during_computation(void **state) { _check_queue(2); }
static void test_apply_can_destroy_owner(void **state) { _check_queue(3); }

int main(void)
{
  const struct CMUnitTest tests[] = {
    cmocka_unit_test(test_latest_pending_replaces_intermediate),
    cmocka_unit_test(test_cancel_discards_results_and_allows_reuse),
    cmocka_unit_test(test_owner_can_close_during_computation),
    cmocka_unit_test(test_apply_can_destroy_owner),
  };
  return cmocka_run_group_tests(tests, NULL, NULL);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
