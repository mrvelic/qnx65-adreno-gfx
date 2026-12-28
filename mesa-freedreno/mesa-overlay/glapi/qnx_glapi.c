/* QNX 6.5 fast glapi dispatch/context cache.
 *
 * QNX 6.5 GCC uses emulated TLS (--disable-tls), so __thread compiles to
 * __emutls_get_address() -> dmb + pthread_getspecific() on every GL call and
 * forces GCC 15 to spill arguments to Krait's Write-Through L1D stack.
 *
 * Single-active-GL-thread fast-path assumption:
 *   - When at most one application thread binds a GL context (state 1),
 *     _qfd_fast_Dispatch and _qfd_fast_Context cache the active pointers in
 *     hidden globals so hot GL entrypoints avoid emutls completely.
 *   - Mesa's glthread worker updates only its own TLS slot via
 *     _mesa_glapi_set_glthread_{dispatch,context}, while reading
 *     _qfd_fast_Context while the app thread holds the context bound.
 *     EGL context transitions drain glthread before unbinding so no worker
 *     can observe a cleared/freed context.
 *   - Cold context-management paths (_mesa_make_current, st_api_make_current,
 *     st_destroy_context, st_api_get_current) read TLS directly via
 *     _mesa_glapi_get_context() so an unbound thread can never alias the
 *     active thread's context.
 *   - On unbind by the owner thread, _qfd_fast_Context and _qfd_fast_Dispatch
 *     clear to NULL immediately so unbound callers fall back to TLS.
 *   - If a second application thread binds a real context/dispatch, or if
 *     QFD_FAST_GLAPI=0 is set in the environment, both state machines latch
 *     permanently to state 2 (multi-thread / pure emutls fallback) and clear
 *     the fast pointers to NULL.
 */

#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#include "glapi/glapi_priv.h"

__attribute__((visibility("hidden")))
struct _glapi_table *_qfd_fast_Dispatch = NULL;
__attribute__((visibility("hidden")))
void *_qfd_fast_Context = NULL;

/* 0 = uninitialized/none, 1 = single app owner, 2 = multi-thread / disabled */
__attribute__((visibility("hidden"))) int _qfd_disp_state = 0;
__attribute__((visibility("hidden"))) int _qfd_ctx_state = 0;

static pthread_mutex_t _qfd_tls_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t _qfd_disp_owner;
static pthread_t _qfd_ctx_owner;
static int _qfd_env_checked = 0;

static void
_qfd_check_env_locked(void)
{
   if (_qfd_env_checked)
      return;
   _qfd_env_checked = 1;
   const char *env = getenv("QFD_FAST_GLAPI");
   if (env && strcmp(env, "0") == 0) {
      __atomic_store_n(&_qfd_ctx_state, 2, __ATOMIC_RELEASE);
      __atomic_store_n(&_qfd_disp_state, 2, __ATOMIC_RELEASE);
      __atomic_store_n(&_qfd_fast_Context, NULL, __ATOMIC_RELEASE);
      __atomic_store_n(&_qfd_fast_Dispatch, NULL, __ATOMIC_RELEASE);
   }
}

__attribute__((visibility("hidden")))
void
_qfd_tls_update_context(void *new_ptr)
{
   pthread_t self = pthread_self();
   pthread_mutex_lock(&_qfd_tls_lock);
   _qfd_check_env_locked();
   int state = __atomic_load_n(&_qfd_ctx_state, __ATOMIC_ACQUIRE);
   if (state == 0) {
      if (new_ptr != NULL) {
         _qfd_ctx_owner = self;
         __atomic_store_n(&_qfd_ctx_state, 1, __ATOMIC_RELEASE);
      }
      __atomic_store_n(&_qfd_fast_Context, new_ptr, __ATOMIC_RELEASE);
   } else if (state == 1) {
      if (pthread_equal(self, _qfd_ctx_owner)) {
         __atomic_store_n(&_qfd_fast_Context, new_ptr, __ATOMIC_RELEASE);
      } else if (new_ptr != NULL) {
         __atomic_store_n(&_qfd_ctx_state, 2, __ATOMIC_RELEASE);
         __atomic_store_n(&_qfd_fast_Context, NULL, __ATOMIC_RELEASE);
      }
   }
   pthread_mutex_unlock(&_qfd_tls_lock);
}

__attribute__((visibility("hidden")))
void
_qfd_tls_update_dispatch(struct _glapi_table *eff, int is_noop)
{
   pthread_t self = pthread_self();
   pthread_mutex_lock(&_qfd_tls_lock);
   _qfd_check_env_locked();
   int state = __atomic_load_n(&_qfd_disp_state, __ATOMIC_ACQUIRE);
   if (state == 0) {
      if (!is_noop) {
         _qfd_disp_owner = self;
         __atomic_store_n(&_qfd_disp_state, 1, __ATOMIC_RELEASE);
         __atomic_store_n(&_qfd_fast_Dispatch, eff, __ATOMIC_RELEASE);
      } else {
         __atomic_store_n(&_qfd_fast_Dispatch, NULL, __ATOMIC_RELEASE);
      }
   } else if (state == 1) {
      if (pthread_equal(self, _qfd_disp_owner)) {
         __atomic_store_n(&_qfd_fast_Dispatch, is_noop ? NULL : eff,
                          __ATOMIC_RELEASE);
      } else if (!is_noop) {
         __atomic_store_n(&_qfd_disp_state, 2, __ATOMIC_RELEASE);
         __atomic_store_n(&_qfd_fast_Dispatch, NULL, __ATOMIC_RELEASE);
      }
   }
   pthread_mutex_unlock(&_qfd_tls_lock);
}

__attribute__((visibility("hidden"), cold, noinline))
struct _glapi_table *
_qfd_get_dispatch_slow(void)
{
   return _mesa_glapi_tls_Dispatch;
}

__attribute__((visibility("hidden"), cold, noinline))
void *
_qfd_get_context_slow(void)
{
   return _mesa_glapi_tls_Context;
}
