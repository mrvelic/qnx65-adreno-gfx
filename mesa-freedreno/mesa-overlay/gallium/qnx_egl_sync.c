/* EGL_KHR_fence_sync implementation for the QNX EGL shim. */
#include "qnx_egl_internal.h"

#define QNX_EGL_SYNC_MAGIC 0x5153594Eu

struct qnx_egl_sync {
   uint32_t magic;
   struct qnx_egl_display *dpy;
   EGLenum type;
   EGLint status;
   EGLint condition;
   struct pipe_fence_handle *fence;
   struct qnx_egl_sync *next;
};

static pthread_mutex_t g_sync_lock = PTHREAD_MUTEX_INITIALIZER;
static struct qnx_egl_sync *g_live_syncs = NULL;

static struct qnx_egl_sync *
qnx_sync_find_locked(void *ptr)
{
   for (struct qnx_egl_sync *cur = g_live_syncs; cur != NULL; cur = cur->next) {
      if ((void *)cur == ptr)
         return cur;
   }
   return NULL;
}

static void
qnx_sync_free_obj(struct qnx_egl_display *dpy, struct qnx_egl_sync *sync)
{
   if (sync->fence && dpy && dpy->fscreen.screen &&
       dpy->fscreen.screen->fence_reference) {
      dpy->fscreen.screen->fence_reference(dpy->fscreen.screen, &sync->fence,
                                           NULL);
   }
   free(sync);
}

QNX_EGL_HIDDEN void
qnx_egl_syncs_cleanup(struct qnx_egl_display *dpy)
{
   struct qnx_egl_sync *to_free = NULL;
   struct qnx_egl_sync **pp;

   if (!dpy)
      return;

   pthread_mutex_lock(&g_sync_lock);
   pp = &g_live_syncs;
   while (*pp) {
      struct qnx_egl_sync *cur = *pp;
      if (cur->dpy == dpy) {
         *pp = cur->next;
         cur->magic = 0;
         cur->next = to_free;
         to_free = cur;
      } else {
         pp = &cur->next;
      }
   }
   pthread_mutex_unlock(&g_sync_lock);

   while (to_free) {
      struct qnx_egl_sync *next = to_free->next;
      qnx_sync_free_obj(dpy, to_free);
      to_free = next;
   }
}

QNX_EGL_EXPORT EGLSyncKHR
qnx_egl_CreateSyncKHR(EGLDisplay dpy_in, EGLenum type,
                      const EGLint *attrib_list)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_sync *sync;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_NO_SYNC_KHR;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_NO_SYNC_KHR;
   }
   if (type != EGL_SYNC_FENCE_KHR) {
      set_error(EGL_BAD_ATTRIBUTE);
      return EGL_NO_SYNC_KHR;
   }
   if (attrib_list && attrib_list[0] != EGL_NONE) {
      set_error(EGL_BAD_ATTRIBUTE);
      return EGL_NO_SYNC_KHR;
   }
   if (!g_cur_ctx || !g_cur_ctx->st) {
      set_error(EGL_BAD_MATCH);
      return EGL_NO_SYNC_KHR;
   }

   sync = (struct qnx_egl_sync *)calloc(1, sizeof(*sync));
   if (!sync) {
      set_error(EGL_BAD_ALLOC);
      return EGL_NO_SYNC_KHR;
   }

   sync->magic = QNX_EGL_SYNC_MAGIC;
   sync->dpy = dpy;
   sync->type = EGL_SYNC_FENCE_KHR;
   sync->condition = EGL_SYNC_PRIOR_COMMANDS_COMPLETE_KHR;

   qnx_finish_cur_glthread();
   /* Pass flags=0 (never ST_FLUSH_FRONT) to capture a GPU fence for
    * previously submitted commands without triggering a front-buffer swap. */
   st_context_flush(g_cur_ctx->st, 0, &sync->fence, NULL, NULL);
   sync->status = sync->fence ? EGL_UNSIGNALED_KHR : EGL_SIGNALED_KHR;

   pthread_mutex_lock(&g_sync_lock);
   sync->next = g_live_syncs;
   g_live_syncs = sync;
   pthread_mutex_unlock(&g_sync_lock);

   set_error(EGL_SUCCESS);
   return (EGLSyncKHR)sync;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_DestroySyncKHR(EGLDisplay dpy_in, EGLSyncKHR sync_in)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_sync *sync = NULL;
   struct qnx_egl_sync **pp;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!sync_in) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   pthread_mutex_lock(&g_sync_lock);
   pp = &g_live_syncs;
   while (*pp) {
      if ((void *)*pp == (void *)sync_in) {
         struct qnx_egl_sync *found = *pp;
         if (found->magic == QNX_EGL_SYNC_MAGIC && found->dpy == dpy) {
            *pp = found->next;
            found->next = NULL;
            found->magic = 0;
            sync = found;
         }
         break;
      }
      pp = &(*pp)->next;
   }
   pthread_mutex_unlock(&g_sync_lock);

   if (!sync) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   qnx_sync_free_obj(dpy, sync);
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}

QNX_EGL_EXPORT EGLint
qnx_egl_ClientWaitSyncKHR(EGLDisplay dpy_in, EGLSyncKHR sync_in,
                          EGLint flags, EGLTimeKHR timeout)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_sync *sync;
   struct pipe_screen *pscreen = NULL;
   struct pipe_fence_handle *tmp_fence = NULL;
   bool has_fence_ref = false;
   bool already_signaled = false;
   bool finished = false;
   uint64_t wait_ns;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!__atomic_load_n(&dpy->initialized, __ATOMIC_ACQUIRE)) {
      set_error(EGL_NOT_INITIALIZED);
      return EGL_FALSE;
   }
   if (!sync_in || (flags & ~EGL_SYNC_FLUSH_COMMANDS_BIT_KHR) != 0) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   pthread_mutex_lock(&g_sync_lock);
   sync = qnx_sync_find_locked((void *)sync_in);
   if (!sync || sync->magic != QNX_EGL_SYNC_MAGIC || sync->dpy != dpy) {
      pthread_mutex_unlock(&g_sync_lock);
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }
   if (sync->status == EGL_SIGNALED_KHR || !sync->fence) {
      sync->status = EGL_SIGNALED_KHR;
      already_signaled = true;
   } else {
      pscreen = dpy->fscreen.screen;
      if (!pscreen || !pscreen->fence_finish) {
         sync->status = EGL_SIGNALED_KHR;
         already_signaled = true;
      } else if (pscreen->fence_reference) {
         pscreen->fence_reference(pscreen, &tmp_fence, sync->fence);
         has_fence_ref = true;
      } else {
         tmp_fence = sync->fence;
      }
   }
   pthread_mutex_unlock(&g_sync_lock);

   if ((flags & EGL_SYNC_FLUSH_COMMANDS_BIT_KHR) &&
       g_cur_ctx && g_cur_ctx->st) {
      qnx_finish_cur_glthread();
      st_context_flush(g_cur_ctx->st, 0, NULL, NULL, NULL);
   }

   if (already_signaled) {
      set_error(EGL_SUCCESS);
      return EGL_CONDITION_SATISFIED_KHR;
   }

   wait_ns = (timeout == EGL_FOREVER_KHR) ? OS_TIMEOUT_INFINITE : (uint64_t)timeout;
   finished = pscreen->fence_finish(pscreen, NULL, tmp_fence, wait_ns);
   if (has_fence_ref && tmp_fence)
      pscreen->fence_reference(pscreen, &tmp_fence, NULL);

   if (finished) {
      pthread_mutex_lock(&g_sync_lock);
      sync = qnx_sync_find_locked((void *)sync_in);
      if (sync && sync->magic == QNX_EGL_SYNC_MAGIC && sync->dpy == dpy)
         sync->status = EGL_SIGNALED_KHR;
      pthread_mutex_unlock(&g_sync_lock);
      set_error(EGL_SUCCESS);
      return EGL_CONDITION_SATISFIED_KHR;
   }

   set_error(EGL_SUCCESS);
   return EGL_TIMEOUT_EXPIRED_KHR;
}

QNX_EGL_EXPORT EGLBoolean
qnx_egl_GetSyncAttribKHR(EGLDisplay dpy_in, EGLSyncKHR sync_in,
                         EGLint attribute, EGLint *value)
{
   struct qnx_egl_display *dpy = (struct qnx_egl_display *)dpy_in;
   struct qnx_egl_sync *sync;
   struct pipe_screen *pscreen = NULL;
   struct pipe_fence_handle *tmp_fence = NULL;
   bool has_fence_ref = false;
   bool need_poll = false;
   EGLint out_val = 0;

   if (dpy != &g_default_dpy) {
      set_error(EGL_BAD_DISPLAY);
      return EGL_FALSE;
   }
   if (!sync_in || !value) {
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   pthread_mutex_lock(&g_sync_lock);
   sync = qnx_sync_find_locked((void *)sync_in);
   if (!sync || sync->magic != QNX_EGL_SYNC_MAGIC || sync->dpy != dpy) {
      pthread_mutex_unlock(&g_sync_lock);
      set_error(EGL_BAD_PARAMETER);
      return EGL_FALSE;
   }

   switch (attribute) {
   case EGL_SYNC_TYPE_KHR:
      out_val = (EGLint)sync->type;
      break;
   case EGL_SYNC_CONDITION_KHR:
      out_val = sync->condition;
      break;
   case EGL_SYNC_STATUS_KHR:
      if (sync->status == EGL_UNSIGNALED_KHR && sync->fence &&
          dpy->fscreen.screen && dpy->fscreen.screen->fence_finish) {
         pscreen = dpy->fscreen.screen;
         if (pscreen->fence_reference) {
            pscreen->fence_reference(pscreen, &tmp_fence, sync->fence);
            has_fence_ref = true;
         } else {
            tmp_fence = sync->fence;
         }
         need_poll = true;
      } else {
         out_val = sync->status;
      }
      break;
   default:
      pthread_mutex_unlock(&g_sync_lock);
      set_error(EGL_BAD_ATTRIBUTE);
      return EGL_FALSE;
   }
   pthread_mutex_unlock(&g_sync_lock);

   if (need_poll) {
      bool signaled = pscreen->fence_finish(pscreen, NULL, tmp_fence, 0);
      if (has_fence_ref && tmp_fence)
         pscreen->fence_reference(pscreen, &tmp_fence, NULL);

      pthread_mutex_lock(&g_sync_lock);
      sync = qnx_sync_find_locked((void *)sync_in);
      if (sync && sync->magic == QNX_EGL_SYNC_MAGIC && sync->dpy == dpy) {
         if (signaled)
            sync->status = EGL_SIGNALED_KHR;
         out_val = sync->status;
      } else {
         out_val = signaled ? EGL_SIGNALED_KHR : EGL_UNSIGNALED_KHR;
      }
      pthread_mutex_unlock(&g_sync_lock);
   }

   *value = out_val;
   set_error(EGL_SUCCESS);
   return EGL_TRUE;
}
