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
#include <gio/gio.h>

struct dt_masks_async_t
{
  gint refs;
  gpointer owner;
  dt_masks_async_run_t run;
  dt_masks_async_apply_t apply;
  GDestroyNotify destroy;
  gpointer pending;
  gboolean running;
  guint64 generation;
};

typedef struct _work_t
{
  dt_masks_async_t *queue;
  gpointer request;
  guint64 generation;
} _work_t;

static void _unref(dt_masks_async_t *queue)
{
  if(g_atomic_int_dec_and_test(&queue->refs)) g_free(queue);
}

static void _work_free(gpointer data)
{
  _work_t *work = data;
  work->queue->destroy(work->request);
  _unref(work->queue);
  g_free(work);
}

static void _run(GTask *task, gpointer source, gpointer data, GCancellable *cancellable)
{
  _work_t *work = data;
  work->queue->run(work->request);
  g_task_return_boolean(task, TRUE);
}

static void _start(dt_masks_async_t *queue);

static void _done(GObject *source, GAsyncResult *result, gpointer data)
{
  _work_t *work = g_task_get_task_data(G_TASK(result));
  dt_masks_async_t *queue = work->queue;
  // keep running set through apply: a reentrant submit must wait until this
  // delivery has finished, and apply is allowed to cancel or destroy its owner
  if(queue->owner && queue->generation == work->generation)
    queue->apply(work->request, queue->owner);
  queue->running = FALSE;
  if(queue->owner && queue->pending) _start(queue);
}

static void _start(dt_masks_async_t *queue)
{
  _work_t *work = g_new0(_work_t, 1);
  g_atomic_int_inc(&queue->refs);
  work->queue = queue;
  work->request = queue->pending;
  work->generation = queue->generation;
  queue->pending = NULL;
  queue->running = TRUE;
  GTask *task = g_task_new(NULL, NULL, _done, NULL);
  g_task_set_task_data(task, work, _work_free);
  g_task_run_in_thread(task, _run);
  g_object_unref(task);
}

dt_masks_async_t *dt_masks_async_new(gpointer owner,
                                    dt_masks_async_run_t run,
                                    dt_masks_async_apply_t apply,
                                    GDestroyNotify destroy)
{
  dt_masks_async_t *queue = g_new0(dt_masks_async_t, 1);
  queue->refs = 1;
  queue->owner = owner;
  queue->run = run;
  queue->apply = apply;
  queue->destroy = destroy;
  return queue;
}

void dt_masks_async_submit(dt_masks_async_t *queue, gpointer request)
{
  if(queue->pending) queue->destroy(queue->pending);
  queue->pending = request;
  if(!queue->running) _start(queue);
}

void dt_masks_async_cancel(dt_masks_async_t *queue)
{
  if(!queue) return;
  queue->generation++;
  if(queue->pending) queue->destroy(queue->pending);
  queue->pending = NULL;
}

void dt_masks_async_free(dt_masks_async_t *queue)
{
  if(!queue) return;
  dt_masks_async_cancel(queue);
  queue->owner = NULL;
  _unref(queue);
}
// clang-format off
// modelines: These editor modelines have been set for all relevant files by tools/update_modelines.py
// vim: shiftwidth=2 expandtab tabstop=2 cindent
// kate: tab-indents: off; indent-width 2; replace-tabs on; indent-mode cstyle; remove-trailing-spaces modified;
// clang-format on
