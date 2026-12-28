#include "android_elf_loader.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* Minimal self-contained ELF32 ARM constants so we don't depend on Linux <elf.h>
 * extensions that QNX 6.5's <sys/elf.h> omits. */
#define EI_NIDENT       16
#define ELFMAG0         0x7f
#define ELFMAG1         'E'
#define ELFMAG2         'L'
#define ELFMAG3         'F'
#define ELFCLASS32      1
#define ELFDATA2LSB     1
#define ET_DYN          3
#define EM_ARM          40

#define PT_LOAD         1
#define PT_DYNAMIC      2
#define PT_ARM_EXIDX    0x70000001u

#define PF_X            0x1u
#define PF_W            0x2u
#define PF_R            0x4u

#define DT_NULL             0
#define DT_PLTRELSZ         2
#define DT_HASH             4
#define DT_STRTAB           5
#define DT_SYMTAB           6
#define DT_STRSZ            10
#define DT_SYMENT           11
#define DT_INIT             12
#define DT_FINI             13
#define DT_REL              17
#define DT_RELSZ            18
#define DT_RELENT           19
#define DT_JMPREL           23
#define DT_INIT_ARRAY       25
#define DT_FINI_ARRAY       26
#define DT_INIT_ARRAYSZ     27
#define DT_FINI_ARRAYSZ     28
#define DT_ANDROID_REL      0x6000000fu
#define DT_ANDROID_RELSZ    0x60000010u
#define DT_GNU_HASH         0x6ffffef5u

#define SHN_UNDEF       0
#define STB_WEAK        2
#define ELF32_ST_BIND(i) ((i) >> 4)

#define R_ARM_NONE      0
#define R_ARM_ABS32     2
#define R_ARM_GLOB_DAT  21
#define R_ARM_JUMP_SLOT 22
#define R_ARM_RELATIVE  23

#define ELF32_R_SYM(i)  ((i) >> 8)
#define ELF32_R_TYPE(i) ((i) & 0xffu)

/* Android APS2 packed relocation group flags */
#define RELOCATION_GROUPED_BY_INFO_FLAG         1
#define RELOCATION_GROUPED_BY_OFFSET_DELTA_FLAG 2
#define RELOCATION_GROUPED_BY_ADDEND_FLAG       4
#define RELOCATION_GROUP_HAS_ADDEND_FLAG        8

#define PAGE_SIZE       4096u
#define PAGE_DOWN(x)    ((x) & ~(uintptr_t)(PAGE_SIZE - 1u))
#define PAGE_UP(x)      (((x) + (PAGE_SIZE - 1u)) & ~(uintptr_t)(PAGE_SIZE - 1u))

typedef struct {
   uint8_t  e_ident[EI_NIDENT];
   uint16_t e_type;
   uint16_t e_machine;
   uint32_t e_version;
   uint32_t e_entry;
   uint32_t e_phoff;
   uint32_t e_shoff;
   uint32_t e_flags;
   uint16_t e_ehsize;
   uint16_t e_phentsize;
   uint16_t e_phnum;
   uint16_t e_shentsize;
   uint16_t e_shnum;
   uint16_t e_shstrndx;
} elf32_ehdr_t;

typedef struct {
   uint32_t p_type;
   uint32_t p_offset;
   uint32_t p_vaddr;
   uint32_t p_paddr;
   uint32_t p_filesz;
   uint32_t p_memsz;
   uint32_t p_flags;
   uint32_t p_align;
} elf32_phdr_t;

typedef struct {
   uint32_t d_tag;
   uint32_t d_val;
} elf32_dyn_t;

typedef struct {
   uint32_t st_name;
   uint32_t st_value;
   uint32_t st_size;
   uint8_t  st_info;
   uint8_t  st_other;
   uint16_t st_shndx;
} elf32_sym_t;

typedef struct {
   uint32_t r_offset;
   uint32_t r_info;
} elf32_rel_t;

struct android_dso {
   char *path;
   void *map_base;
   size_t map_size;
   uintptr_t load_bias;

   const elf32_sym_t *symtab;
   const char *strtab;
   size_t strsz;

   /* DT_GNU_HASH tables */
   uint32_t gnu_nbucket;
   uint32_t gnu_symoffset;
   uint32_t gnu_bloom_size;
   uint32_t gnu_bloom_shift;
   const uint32_t *gnu_bloom;
   const uint32_t *gnu_buckets;
   const uint32_t *gnu_chain;

   /* DT_HASH fallback */
   uint32_t sysv_nchain;

   /* ARM_EXIDX */
   uintptr_t rx_start;
   uintptr_t rx_end;
   void *exidx_addr;
   int exidx_count;

   /* Lifecycle */
   uintptr_t init_fn;
   const uintptr_t *init_array;
   size_t init_array_count;
   const uintptr_t *fini_array;
   size_t fini_array_count;

   struct android_dso *next;
};

static android_dso_t *g_dso_list = NULL;

extern void qnx_kuser_memory_barrier(void);
extern int  qnx_kuser_cmpxchg(int oldval, int newval, volatile int *ptr);

static uint32_t gnu_hash_str(const char *s)
{
   uint32_t h = 5381u;
   for (const unsigned char *p = (const unsigned char *)s; *p; p++)
      h = (h << 5) + h + *p;
   return h;
}

void *android_elf_dlsym(const android_dso_t *dso, const char *name)
{
   if (!dso || !name || !dso->symtab || !dso->strtab)
      return NULL;

   if (dso->gnu_nbucket > 0 && dso->gnu_buckets && dso->gnu_chain) {
      uint32_t h = gnu_hash_str(name);
      if (dso->gnu_bloom && dso->gnu_bloom_size > 0) {
         uint32_t word = dso->gnu_bloom[(h / 32u) % dso->gnu_bloom_size];
         uint32_t mask = (1u << (h & 31u)) |
                         (1u << ((h >> dso->gnu_bloom_shift) & 31u));
         if ((word & mask) != mask)
            return NULL;
      }

      uint32_t idx = dso->gnu_buckets[h % dso->gnu_nbucket];
      if (idx < dso->gnu_symoffset)
         return NULL;

      for (;; idx++) {
         const elf32_sym_t *sym = &dso->symtab[idx];
         uint32_t chain_val = dso->gnu_chain[idx - dso->gnu_symoffset];
         if (((chain_val ^ h) >> 1) == 0) {
            const char *sname = dso->strtab + sym->st_name;
            if (strcmp(sname, name) == 0 && sym->st_shndx != SHN_UNDEF)
               return (void *)(dso->load_bias + sym->st_value);
         }
         if (chain_val & 1u)
            break;
      }
      return NULL;
   }

   if (dso->sysv_nchain > 0) {
      for (uint32_t i = 0; i < dso->sysv_nchain; i++) {
         const elf32_sym_t *sym = &dso->symtab[i];
         if (sym->st_shndx != SHN_UNDEF &&
             strcmp(dso->strtab + sym->st_name, name) == 0) {
            return (void *)(dso->load_bias + sym->st_value);
         }
      }
   }
   return NULL;
}

void *android_elf_dlsym_global(const char *name)
{
   for (android_dso_t *d = g_dso_list; d; d = d->next) {
      void *addr = android_elf_dlsym(d, name);
      if (addr)
         return addr;
   }
   return NULL;
}

void *android_elf_find_exidx(uintptr_t pc, int *pcount)
{
   for (android_dso_t *d = g_dso_list; d; d = d->next) {
      if (d->exidx_addr && pc >= d->rx_start && pc < d->rx_end) {
         if (pcount)
            *pcount = d->exidx_count;
         return d->exidx_addr;
      }
   }
   if (pcount)
      *pcount = 0;
   return NULL;
}

static int apply_one_reloc(android_dso_t *dso,
                           uint32_t r_offset,
                           uint32_t r_info,
                           android_sym_resolver_fn resolver,
                           void *resolver_ctx,
                           int *unresolved_count)
{
   uint32_t rtype = ELF32_R_TYPE(r_info);
   uint32_t rsym = ELF32_R_SYM(r_info);
   uint32_t *target = (uint32_t *)(dso->load_bias + r_offset);

   switch (rtype) {
   case R_ARM_NONE:
      return 0;

   case R_ARM_RELATIVE:
      *target += (uint32_t)dso->load_bias;
      return 0;

   case R_ARM_ABS32:
   case R_ARM_GLOB_DAT:
   case R_ARM_JUMP_SLOT: {
      uintptr_t sym_addr = 0;
      if (rsym != 0) {
         const elf32_sym_t *sym = &dso->symtab[rsym];
         const char *name = dso->strtab + sym->st_name;

         if (sym->st_shndx != SHN_UNDEF) {
            sym_addr = dso->load_bias + sym->st_value;
         } else {
            void *resolved = NULL;
            if (resolver)
               resolved = resolver(name, resolver_ctx);
            if (!resolved)
               resolved = android_elf_dlsym_global(name);
            if (!resolved) {
               if (ELF32_ST_BIND(sym->st_info) == STB_WEAK) {
                  sym_addr = 0;
               } else {
                  fprintf(stderr,
                          "android_elf: UNRESOLVED [%s] sym='%s' type=%u off=0x%x\n",
                          dso->path, name, rtype, r_offset);
                  (*unresolved_count)++;
                  return 0;
               }
            } else {
               sym_addr = (uintptr_t)resolved;
            }
         }
      }

      if (rtype == R_ARM_ABS32)
         *target += (uint32_t)sym_addr;
      else
         *target = (uint32_t)sym_addr;
      return 0;
   }

   default:
      fprintf(stderr, "android_elf: unsupported reloc type %u at 0x%x in %s\n",
              rtype, r_offset, dso->path);
      return -1;
   }
}

typedef struct {
   const uint8_t *cur;
   const uint8_t *end;
   int err;
} sleb_reader_t;

static int64_t read_sleb128(sleb_reader_t *r)
{
   uint64_t result = 0;
   unsigned shift = 0;
   uint8_t byte = 0;

   while (r->cur < r->end) {
      byte = *r->cur++;
      result |= (uint64_t)(byte & 0x7fu) << shift;
      shift += 7;
      if ((byte & 0x80u) == 0) {
         if (shift < 64 && (byte & 0x40u))
            result |= (~0ULL << shift);
         return (int64_t)result;
      }
      if (shift >= 64) {
         r->err = 1;
         return 0;
      }
   }
   r->err = 1;
   return 0;
}

static int apply_aps2_relocs(android_dso_t *dso,
                             const uint8_t *buf,
                             size_t sz,
                             android_sym_resolver_fn resolver,
                             void *resolver_ctx,
                             int *unresolved_count)
{
   if (sz < 4 || memcmp(buf, "APS2", 4) != 0) {
      fprintf(stderr, "android_elf: bad APS2 header in %s\n", dso->path);
      return -1;
   }

   sleb_reader_t rd = { buf + 4, buf + sz, 0 };
   int64_t num_relocs = read_sleb128(&rd);
   int64_t reloc_offset = read_sleb128(&rd);
   if (rd.err || num_relocs < 0) {
      fprintf(stderr, "android_elf: corrupt APS2 header in %s\n", dso->path);
      return -1;
   }

   int64_t remaining = num_relocs;
   while (remaining > 0) {
      int64_t g_size = read_sleb128(&rd);
      int64_t g_flags = read_sleb128(&rd);
      int64_t g_off_delta = (g_flags & RELOCATION_GROUPED_BY_OFFSET_DELTA_FLAG)
                               ? read_sleb128(&rd)
                               : 0;
      int64_t g_info = (g_flags & RELOCATION_GROUPED_BY_INFO_FLAG)
                          ? read_sleb128(&rd)
                          : 0;
      if ((g_flags & RELOCATION_GROUP_HAS_ADDEND_FLAG) &&
          (g_flags & RELOCATION_GROUPED_BY_ADDEND_FLAG)) {
         (void)read_sleb128(&rd);
      }
      if (rd.err || g_size <= 0 || g_size > remaining) {
         fprintf(stderr, "android_elf: corrupt APS2 group in %s\n", dso->path);
         return -1;
      }

      for (int64_t i = 0; i < g_size; i++) {
         reloc_offset += (g_flags & RELOCATION_GROUPED_BY_OFFSET_DELTA_FLAG)
                            ? g_off_delta
                            : read_sleb128(&rd);
         int64_t r_info = (g_flags & RELOCATION_GROUPED_BY_INFO_FLAG)
                             ? g_info
                             : read_sleb128(&rd);
         if ((g_flags & RELOCATION_GROUP_HAS_ADDEND_FLAG) &&
             !(g_flags & RELOCATION_GROUPED_BY_ADDEND_FLAG)) {
            (void)read_sleb128(&rd);
         }
         if (rd.err) {
            fprintf(stderr, "android_elf: truncated APS2 stream in %s\n",
                    dso->path);
            return -1;
         }

         if (apply_one_reloc(dso, (uint32_t)reloc_offset, (uint32_t)r_info,
                             resolver, resolver_ctx, unresolved_count) != 0)
            return -1;
      }
      remaining -= g_size;
   }

   fprintf(stderr, "android_elf: applied %lld APS2 relocs in %s\n",
           (long long)num_relocs, dso->path);
   return 0;
}

static uint8_t *read_entire_file(const char *path, size_t *out_size)
{
   int fd = open(path, O_RDONLY);
   if (fd < 0) {
      fprintf(stderr, "android_elf: open(%s) failed: %s\n", path, strerror(errno));
      return NULL;
   }
   struct stat st;
   if (fstat(fd, &st) != 0 || st.st_size <= 0) {
      fprintf(stderr, "android_elf: fstat(%s) failed\n", path);
      close(fd);
      return NULL;
   }
   size_t sz = (size_t)st.st_size;
   uint8_t *buf = (uint8_t *)malloc(sz);
   if (!buf) {
      close(fd);
      return NULL;
   }
   size_t got = 0;
   while (got < sz) {
      ssize_t n = read(fd, buf + got, sz - got);
      if (n <= 0) {
         if (n < 0 && errno == EINTR)
            continue;
         free(buf);
         close(fd);
         return NULL;
      }
      got += (size_t)n;
   }
   close(fd);
   *out_size = sz;
   return buf;
}

android_dso_t *android_elf_load(const char *path,
                                android_sym_resolver_fn resolver,
                                void *resolver_ctx)
{
   size_t file_size = 0;
   uint8_t *file_buf = read_entire_file(path, &file_size);
   if (!file_buf)
      return NULL;

   if (file_size < sizeof(elf32_ehdr_t)) {
      fprintf(stderr, "android_elf: %s too small\n", path);
      free(file_buf);
      return NULL;
   }

   const elf32_ehdr_t *eh = (const elf32_ehdr_t *)file_buf;
   if (eh->e_ident[0] != ELFMAG0 || eh->e_ident[1] != ELFMAG1 ||
       eh->e_ident[2] != ELFMAG2 || eh->e_ident[3] != ELFMAG3 ||
       eh->e_ident[4] != ELFCLASS32 || eh->e_ident[5] != ELFDATA2LSB ||
       eh->e_type != ET_DYN || eh->e_machine != EM_ARM) {
      fprintf(stderr, "android_elf: %s is not ELF32 ARM ET_DYN\n", path);
      free(file_buf);
      return NULL;
   }

   if (eh->e_phoff + (size_t)eh->e_phnum * eh->e_phentsize > file_size) {
      fprintf(stderr, "android_elf: %s phdrs out of bounds\n", path);
      free(file_buf);
      return NULL;
   }

   uintptr_t min_vaddr = UINTPTR_MAX;
   uintptr_t max_vaddr = 0;
   const elf32_phdr_t *dyn_ph = NULL;
   const elf32_phdr_t *exidx_ph = NULL;

   for (uint16_t i = 0; i < eh->e_phnum; i++) {
      const elf32_phdr_t *ph =
         (const elf32_phdr_t *)(file_buf + eh->e_phoff + i * eh->e_phentsize);
      if (ph->p_type == PT_LOAD) {
         uintptr_t seg_start = PAGE_DOWN(ph->p_vaddr);
         uintptr_t seg_end = PAGE_UP(ph->p_vaddr + ph->p_memsz);
         if (seg_start < min_vaddr)
            min_vaddr = seg_start;
         if (seg_end > max_vaddr)
            max_vaddr = seg_end;
      } else if (ph->p_type == PT_DYNAMIC) {
         dyn_ph = ph;
      } else if (ph->p_type == PT_ARM_EXIDX) {
         exidx_ph = ph;
      }
   }

   if (min_vaddr >= max_vaddr || !dyn_ph) {
      fprintf(stderr, "android_elf: %s missing PT_LOAD or PT_DYNAMIC\n", path);
      free(file_buf);
      return NULL;
   }

   size_t map_size = (size_t)(max_vaddr - min_vaddr);
   void *map_base = mmap(NULL, map_size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON, -1, 0);
   if (map_base == MAP_FAILED) {
      fprintf(stderr, "android_elf: mmap(%zu) failed: %s\n", map_size,
              strerror(errno));
      free(file_buf);
      return NULL;
   }

   android_dso_t *dso = (android_dso_t *)calloc(1, sizeof(*dso));
   if (!dso) {
      munmap(map_base, map_size);
      free(file_buf);
      return NULL;
   }

   dso->path = strdup(path);
   dso->map_base = map_base;
   dso->map_size = map_size;
   dso->load_bias = (uintptr_t)map_base - min_vaddr;

   /* Copy all PT_LOAD segments into memory */
   for (uint16_t i = 0; i < eh->e_phnum; i++) {
      const elf32_phdr_t *ph =
         (const elf32_phdr_t *)(file_buf + eh->e_phoff + i * eh->e_phentsize);
      if (ph->p_type != PT_LOAD)
         continue;
      if (ph->p_offset + ph->p_filesz > file_size) {
         fprintf(stderr, "android_elf: segment %u out of bounds in %s\n", i, path);
         goto fail;
      }
      void *dst = (void *)(dso->load_bias + ph->p_vaddr);
      memcpy(dst, file_buf + ph->p_offset, ph->p_filesz);
      if (ph->p_flags & PF_X) {
         dso->rx_start = dso->load_bias + PAGE_DOWN(ph->p_vaddr);
         dso->rx_end = dso->load_bias + PAGE_UP(ph->p_vaddr + ph->p_memsz);
      }
   }

   if (exidx_ph) {
      dso->exidx_addr = (void *)(dso->load_bias + exidx_ph->p_vaddr);
      dso->exidx_count = (int)(exidx_ph->p_memsz / 8u);
   }

   /* Parse PT_DYNAMIC */
   const elf32_dyn_t *dyn = (const elf32_dyn_t *)(dso->load_bias + dyn_ph->p_vaddr);
   const elf32_rel_t *rel = NULL;
   size_t relsz = 0;
   const elf32_rel_t *jmprel = NULL;
   size_t pltrelsz = 0;
   const uint8_t *android_rel = NULL;
   size_t android_relsz = 0;

   for (; dyn->d_tag != DT_NULL; dyn++) {
      switch (dyn->d_tag) {
      case DT_SYMTAB:
         dso->symtab = (const elf32_sym_t *)(dso->load_bias + dyn->d_val);
         break;
      case DT_STRTAB:
         dso->strtab = (const char *)(dso->load_bias + dyn->d_val);
         break;
      case DT_STRSZ:
         dso->strsz = dyn->d_val;
         break;
      case DT_GNU_HASH: {
         const uint32_t *gh = (const uint32_t *)(dso->load_bias + dyn->d_val);
         dso->gnu_nbucket = gh[0];
         dso->gnu_symoffset = gh[1];
         dso->gnu_bloom_size = gh[2];
         dso->gnu_bloom_shift = gh[3];
         dso->gnu_bloom = &gh[4];
         dso->gnu_buckets = dso->gnu_bloom + dso->gnu_bloom_size;
         dso->gnu_chain = dso->gnu_buckets + dso->gnu_nbucket;
         break;
      }
      case DT_HASH: {
         const uint32_t *sh = (const uint32_t *)(dso->load_bias + dyn->d_val);
         dso->sysv_nchain = sh[1];
         break;
      }
      case DT_REL:
         rel = (const elf32_rel_t *)(dso->load_bias + dyn->d_val);
         break;
      case DT_RELSZ:
         relsz = dyn->d_val;
         break;
      case DT_JMPREL:
         jmprel = (const elf32_rel_t *)(dso->load_bias + dyn->d_val);
         break;
      case DT_PLTRELSZ:
         pltrelsz = dyn->d_val;
         break;
      case DT_ANDROID_REL:
         android_rel = (const uint8_t *)(dso->load_bias + dyn->d_val);
         break;
      case DT_ANDROID_RELSZ:
         android_relsz = dyn->d_val;
         break;
      case DT_INIT:
         dso->init_fn = dso->load_bias + dyn->d_val;
         break;
      case DT_INIT_ARRAY:
         dso->init_array = (const uintptr_t *)(dso->load_bias + dyn->d_val);
         break;
      case DT_INIT_ARRAYSZ:
         dso->init_array_count = dyn->d_val / sizeof(uintptr_t);
         break;
      case DT_FINI_ARRAY:
         dso->fini_array = (const uintptr_t *)(dso->load_bias + dyn->d_val);
         break;
      case DT_FINI_ARRAYSZ:
         dso->fini_array_count = dyn->d_val / sizeof(uintptr_t);
         break;
      default:
         break;
      }
   }

   fprintf(stderr,
           "android_elf: mapped %s @ %p (size=0x%zx, min_vaddr=0x%lx, bias=0x%lx)\n",
           path, map_base, map_size, (unsigned long)min_vaddr,
           (unsigned long)dso->load_bias);

   int unresolved = 0;

   /* Apply standard DT_REL */
   if (rel && relsz > 0) {
      size_t count = relsz / sizeof(elf32_rel_t);
      for (size_t i = 0; i < count; i++) {
         if (apply_one_reloc(dso, rel[i].r_offset, rel[i].r_info,
                             resolver, resolver_ctx, &unresolved) != 0)
            goto fail;
      }
      fprintf(stderr, "android_elf: applied %zu DT_REL relocs in %s\n", count, path);
   }

   /* Apply Android APS2 DT_ANDROID_REL */
   if (android_rel && android_relsz > 0) {
      if (apply_aps2_relocs(dso, android_rel, android_relsz,
                            resolver, resolver_ctx, &unresolved) != 0)
         goto fail;
   }

   /* Apply DT_JMPREL (eager BIND_NOW) */
   if (jmprel && pltrelsz > 0) {
      size_t count = pltrelsz / sizeof(elf32_rel_t);
      for (size_t i = 0; i < count; i++) {
         if (apply_one_reloc(dso, jmprel[i].r_offset, jmprel[i].r_info,
                             resolver, resolver_ctx, &unresolved) != 0)
            goto fail;
      }
      fprintf(stderr, "android_elf: applied %zu JMPREL relocs in %s\n", count, path);
   }

   if (unresolved > 0) {
      fprintf(stderr, "android_elf: FAIL %s has %d unresolved symbol(s)\n",
              path, unresolved);
      goto fail;
   }

   /* Patch Linux ARM32 kuser helper literal pool constants (0xffff0fa0 / 0xffff0fc0)
    * inside executable segments to our native QNX ARMv7 equivalents. */
   {
      uint32_t patched_dmb = 0, patched_cmpxchg = 0;
      uint32_t dmb_addr = (uint32_t)(uintptr_t)&qnx_kuser_memory_barrier;
      uint32_t cas_addr = (uint32_t)(uintptr_t)&qnx_kuser_cmpxchg;
      for (uint16_t i = 0; i < eh->e_phnum; i++) {
         const elf32_phdr_t *ph =
            (const elf32_phdr_t *)(file_buf + eh->e_phoff + i * eh->e_phentsize);
         if (ph->p_type != PT_LOAD || !(ph->p_flags & PF_X))
            continue;
         uint32_t *w = (uint32_t *)(dso->load_bias + ph->p_vaddr);
         size_t nwords = ph->p_filesz / 4u;
         for (size_t k = 0; k < nwords; k++) {
            if (w[k] == 0xffff0fa0u) {
               w[k] = dmb_addr;
               patched_dmb++;
            } else if (w[k] == 0xffff0fc0u) {
               w[k] = cas_addr;
               patched_cmpxchg++;
            }
         }
      }
      if (patched_dmb || patched_cmpxchg) {
         fprintf(stderr, "android_elf: patched kuser helpers in %s (dmb=%u cmpxchg=%u)\n",
                 path, patched_dmb, patched_cmpxchg);
      }
   }

   /* Apply final PT_LOAD memory protections and flush ARM I-cache */
   for (uint16_t i = 0; i < eh->e_phnum; i++) {
      const elf32_phdr_t *ph =
         (const elf32_phdr_t *)(file_buf + eh->e_phoff + i * eh->e_phentsize);
      if (ph->p_type != PT_LOAD)
         continue;
      int prot = 0;
      if (ph->p_flags & PF_R) prot |= PROT_READ;
      if (ph->p_flags & PF_W) prot |= PROT_WRITE;
      if (ph->p_flags & PF_X) prot |= PROT_EXEC;

      uintptr_t start = dso->load_bias + PAGE_DOWN(ph->p_vaddr);
      uintptr_t end = dso->load_bias + PAGE_UP(ph->p_vaddr + ph->p_memsz);
      if (mprotect((void *)start, (size_t)(end - start), prot) != 0) {
         fprintf(stderr, "android_elf: mprotect(%p, 0x%zx, 0x%x) failed: %s\n",
                 (void *)start, (size_t)(end - start), prot, strerror(errno));
         goto fail;
      }
      if (prot & PROT_EXEC) {
         msync((void *)start, (size_t)(end - start), MS_INVALIDATE_ICACHE);
      }
   }

   free(file_buf);
   file_buf = NULL;

   /* Register before running constructors so EXIDX & global lookups work inside ctors */
   dso->next = g_dso_list;
   g_dso_list = dso;

   if (dso->init_fn) {
      typedef void (*init_fn_t)(void);
      fprintf(stderr, "android_elf: calling DT_INIT @ %p\n", (void *)dso->init_fn);
      ((init_fn_t)dso->init_fn)();
   }

   if (dso->init_array && dso->init_array_count > 0) {
      typedef void (*ctor_fn_t)(void);
      fprintf(stderr, "android_elf: running %zu INIT_ARRAY constructors for %s...\n",
              dso->init_array_count, path);
      for (size_t i = 0; i < dso->init_array_count; i++) {
         uintptr_t fn = dso->init_array[i];
         if (fn == 0 || fn == (uintptr_t)-1)
            continue;
         ((ctor_fn_t)fn)();
      }
      fprintf(stderr, "android_elf: all %zu constructors PASS for %s\n",
              dso->init_array_count, path);
   }

   return dso;

fail:
   if (file_buf)
      free(file_buf);
   if (dso) {
      free(dso->path);
      munmap(dso->map_base, dso->map_size);
      free(dso);
   }
   return NULL;
}

void android_elf_unload(android_dso_t *dso)
{
   if (!dso)
      return;

   if (dso->fini_array && dso->fini_array_count > 0) {
      typedef void (*dtor_fn_t)(void);
      for (size_t i = dso->fini_array_count; i > 0; i--) {
         uintptr_t fn = dso->fini_array[i - 1];
         if (fn == 0 || fn == (uintptr_t)-1)
            continue;
         ((dtor_fn_t)fn)();
      }
   }

   android_dso_t **pp = &g_dso_list;
   while (*pp) {
      if (*pp == dso) {
         *pp = dso->next;
         break;
      }
      pp = &(*pp)->next;
   }

   munmap(dso->map_base, dso->map_size);
   free(dso->path);
   free(dso);
}

uintptr_t android_elf_load_bias(const android_dso_t *dso)
{
   return dso ? dso->load_bias : 0;
}

uintptr_t android_elf_map_base(const android_dso_t *dso)
{
   return dso ? (uintptr_t)dso->map_base : 0;
}

size_t android_elf_map_size(const android_dso_t *dso)
{
   return dso ? dso->map_size : 0;
}
