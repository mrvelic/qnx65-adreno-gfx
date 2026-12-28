#ifndef QNX_ANDROID_ELF_LOADER_H
#define QNX_ANDROID_ELF_LOADER_H

#include <stddef.h>
#include <stdint.h>

typedef struct android_dso android_dso_t;

/* Resolver callback: given an undefined symbol name, return host address or NULL. */
typedef void *(*android_sym_resolver_fn)(const char *name, void *user_data);

/* Load an Android ARMv7 ET_DYN shared object from disk, apply PT_LOAD mapping,
 * DT_REL / DT_ANDROID_REL (APS2) / DT_JMPREL relocations, flush I-cache,
 * and run DT_INIT / DT_INIT_ARRAY constructors.
 *
 * Returns NULL on failure (details logged to stderr). */
android_dso_t *android_elf_load(const char *path,
                                android_sym_resolver_fn resolver,
                                void *resolver_ctx);

/* Look up an exported symbol in a single loaded DSO via DT_GNU_HASH (or linear
 * fallback). Returns virtual address (with Thumb bit preserved) or NULL. */
void *android_elf_dlsym(const android_dso_t *dso, const char *name);

/* Look up an exported symbol across all currently loaded Android DSOs. */
void *android_elf_dlsym_global(const char *name);

/* Look up the ARM_EXIDX table for a given PC across all loaded Android DSOs
 * (implements __gnu_Unwind_Find_exidx). */
void *android_elf_find_exidx(uintptr_t pc, int *pcount);

/* Unload a DSO (runs DT_FINI_ARRAY and munmaps). */
void android_elf_unload(android_dso_t *dso);

/* Basic metadata getters for diagnostics. */
uintptr_t android_elf_load_bias(const android_dso_t *dso);
uintptr_t android_elf_map_base(const android_dso_t *dso);
size_t android_elf_map_size(const android_dso_t *dso);

#endif /* QNX_ANDROID_ELF_LOADER_H */
