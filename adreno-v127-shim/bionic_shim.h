#ifndef QNX_BIONIC_SHIM_H
#define QNX_BIONIC_SHIM_H

/* Initialize runtime globals (stdin/stdout/stderr pointers, mutex table). */
void bionic_shim_init(void);

/* Optional hooks for dlopen/dlsym/dlclose interception inside Android DSOs. */
typedef void *(*bionic_dlopen_hook_fn)(const char *filename, int flags);
typedef void *(*bionic_dlsym_hook_fn)(void *handle, const char *symbol);
typedef int   (*bionic_dlclose_hook_fn)(void *handle);

void bionic_shim_set_dl_hooks(bionic_dlopen_hook_fn open_fn,
                              bionic_dlsym_hook_fn sym_fn,
                              bionic_dlclose_hook_fn close_fn);

/* Resolve an Android Bionic / libc++ / Qualcomm os_* symbol name
 * to its QNX host wrapper address. Compatible with android_sym_resolver_fn. */
void *bionic_shim_resolve(const char *name, void *user_data);

#endif /* QNX_BIONIC_SHIM_H */
