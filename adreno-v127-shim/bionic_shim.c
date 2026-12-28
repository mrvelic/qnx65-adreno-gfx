#include "bionic_shim.h"
#include "android_elf_loader.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>
#include <utime.h>
#include <wctype.h>

extern int shim_setjmp(void *env);
extern void shim_longjmp(void *env, int val);
extern void *qnx_neon_memcpy(void *dst, const void *src, size_t n);
extern void *qnx_neon_memset(void *dst, int c, size_t n);

/* =========================================================================
 * Bionic global data symbols (R_ARM_GLOB_DAT)
 * ========================================================================= */
static FILE *shim_stdin_var = NULL;
static FILE *shim_stdout_var = NULL;
static FILE *shim_stderr_var = NULL;
static uintptr_t shim_stack_chk_guard = 0x000aff0du;

/* Dummy C++ static objects for std::__1::cout / cerr / nothrow / locale::id */
static uint8_t shim_cpp_cout[256];
static uint8_t shim_cpp_cerr[256];
static uint8_t shim_cpp_nothrow[16];
static uint32_t shim_cpp_ctype_id = 1;
static uint32_t shim_cpp_codecvt_id = 2;
static uint32_t shim_cpp_num_get_id = 3;
static uint32_t shim_cpp_num_put_id = 4;

/* =========================================================================
 * 4-byte Bionic pthread_mutex_t / pthread_mutexattr_t wrappers
 * (Bionic ARM32 mutex is 4 bytes; QNX 6.5 pthread_mutex_t is 8 bytes.)
 * ========================================================================= */
#define BIONIC_MUTEX_NORMAL_INIT     0x00000000u
#define BIONIC_MUTEX_RECURSIVE_INIT  0x00004000u
#define BIONIC_MUTEX_ERRORCHECK_INIT 0x00008000u

#define BIONIC_PTHREAD_MUTEX_NORMAL     0
#define BIONIC_PTHREAD_MUTEX_RECURSIVE  1
#define BIONIC_PTHREAD_MUTEX_ERRORCHECK 2

static pthread_mutex_t g_mutex_init_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t *bionic_mutex_get_or_init(uint32_t *bm)
{
   if (!bm)
      return NULL;
   uint32_t v = *(volatile uint32_t *)bm;
   if (v >= 0x10000u)
      return (pthread_mutex_t *)(uintptr_t)v;

   pthread_mutex_lock(&g_mutex_init_lock);
   v = *bm;
   if (v >= 0x10000u) {
      pthread_mutex_unlock(&g_mutex_init_lock);
      return (pthread_mutex_t *)(uintptr_t)v;
   }

   pthread_mutex_t *qm = (pthread_mutex_t *)calloc(1, sizeof(pthread_mutex_t));
   if (qm) {
      pthread_mutexattr_t attr;
      pthread_mutexattr_init(&attr);
      if (v == BIONIC_MUTEX_RECURSIVE_INIT)
         pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
      else if (v == BIONIC_MUTEX_ERRORCHECK_INIT)
         pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_ERRORCHECK);
      pthread_mutex_init(qm, &attr);
      pthread_mutexattr_destroy(&attr);
      __sync_synchronize();
      *bm = (uint32_t)(uintptr_t)qm;
   }
   pthread_mutex_unlock(&g_mutex_init_lock);
   return qm;
}

static int shim_pthread_mutexattr_init(uint32_t *attr)
{
   if (!attr)
      return EINVAL;
   *attr = BIONIC_PTHREAD_MUTEX_NORMAL;
   return 0;
}

static int shim_pthread_mutexattr_destroy(uint32_t *attr)
{
   (void)attr;
   return 0;
}

static int shim_pthread_mutexattr_settype(uint32_t *attr, int type)
{
   if (!attr)
      return EINVAL;
   *attr = (uint32_t)type;
   return 0;
}

static int shim_pthread_mutex_init(uint32_t *bm, const uint32_t *attr)
{
   if (!bm)
      return EINVAL;
   pthread_mutex_t *qm = (pthread_mutex_t *)calloc(1, sizeof(pthread_mutex_t));
   if (!qm)
      return ENOMEM;
   pthread_mutexattr_t qa;
   pthread_mutexattr_init(&qa);
   if (attr) {
      if (*attr == BIONIC_PTHREAD_MUTEX_RECURSIVE)
         pthread_mutexattr_settype(&qa, PTHREAD_MUTEX_RECURSIVE);
      else if (*attr == BIONIC_PTHREAD_MUTEX_ERRORCHECK)
         pthread_mutexattr_settype(&qa, PTHREAD_MUTEX_ERRORCHECK);
   }
   int rc = pthread_mutex_init(qm, &qa);
   pthread_mutexattr_destroy(&qa);
   if (rc != 0) {
      free(qm);
      return rc;
   }
   *bm = (uint32_t)(uintptr_t)qm;
   return 0;
}

static int shim_pthread_mutex_destroy(uint32_t *bm)
{
   if (!bm)
      return EINVAL;
   uint32_t v = *bm;
   if (v >= 0x10000u) {
      pthread_mutex_t *qm = (pthread_mutex_t *)(uintptr_t)v;
      pthread_mutex_destroy(qm);
      free(qm);
      *bm = 0;
   }
   return 0;
}

static int shim_pthread_mutex_lock(uint32_t *bm)
{
   pthread_mutex_t *qm = bionic_mutex_get_or_init(bm);
   return qm ? pthread_mutex_lock(qm) : EINVAL;
}

static int shim_pthread_mutex_trylock(uint32_t *bm)
{
   pthread_mutex_t *qm = bionic_mutex_get_or_init(bm);
   return qm ? pthread_mutex_trylock(qm) : EINVAL;
}

static int shim_pthread_mutex_unlock(uint32_t *bm)
{
   pthread_mutex_t *qm = bionic_mutex_get_or_init(bm);
   return qm ? pthread_mutex_unlock(qm) : EINVAL;
}

/* 4-byte Bionic pthread_cond_t wrappers (QNX pthread_cond_t is 8 bytes) */
static pthread_mutex_t g_cond_init_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_cond_t *bionic_cond_get_or_init(uint32_t *bc)
{
   if (!bc)
      return NULL;
   uint32_t v = *(volatile uint32_t *)bc;
   if (v >= 0x10000u)
      return (pthread_cond_t *)(uintptr_t)v;
   pthread_mutex_lock(&g_cond_init_lock);
   v = *bc;
   if (v >= 0x10000u) {
      pthread_mutex_unlock(&g_cond_init_lock);
      return (pthread_cond_t *)(uintptr_t)v;
   }
   pthread_cond_t *qc = (pthread_cond_t *)calloc(1, sizeof(pthread_cond_t));
   if (qc) {
      pthread_cond_init(qc, NULL);
      __sync_synchronize();
      *bc = (uint32_t)(uintptr_t)qc;
   }
   pthread_mutex_unlock(&g_cond_init_lock);
   return qc;
}

static int shim_pthread_cond_init(uint32_t *bc, const void *attr)
{
   (void)attr;
   if (!bc) return EINVAL;
   pthread_cond_t *qc = (pthread_cond_t *)calloc(1, sizeof(pthread_cond_t));
   if (!qc) return ENOMEM;
   int rc = pthread_cond_init(qc, NULL);
   if (rc != 0) { free(qc); return rc; }
   *bc = (uint32_t)(uintptr_t)qc;
   return 0;
}

static int shim_pthread_cond_destroy(uint32_t *bc)
{
   if (!bc) return EINVAL;
   uint32_t v = *bc;
   if (v >= 0x10000u) {
      pthread_cond_t *qc = (pthread_cond_t *)(uintptr_t)v;
      pthread_cond_destroy(qc);
      free(qc);
      *bc = 0;
   }
   return 0;
}

static int shim_pthread_cond_signal(uint32_t *bc)
{
   pthread_cond_t *qc = bionic_cond_get_or_init(bc);
   return qc ? pthread_cond_signal(qc) : EINVAL;
}

static int shim_pthread_cond_wait(uint32_t *bc, uint32_t *bm)
{
   pthread_cond_t *qc = bionic_cond_get_or_init(bc);
   pthread_mutex_t *qm = bionic_mutex_get_or_init(bm);
   return (qc && qm) ? pthread_cond_wait(qc, qm) : EINVAL;
}

static int shim_pthread_cond_timedwait(uint32_t *bc, uint32_t *bm, const struct timespec *abstime)
{
   pthread_cond_t *qc = bionic_cond_get_or_init(bc);
   pthread_mutex_t *qm = bionic_mutex_get_or_init(bm);
   return (qc && qm && abstime) ? pthread_cond_timedwait(qc, qm, abstime) : EINVAL;
}

static int shim_pthread_setschedparam(pthread_t th, int policy, const void *param)
{
   (void)th; (void)policy; (void)param;
   return 0;
}

/* 4-byte Bionic pthread_once_t (QNX pthread_once_t is 12 bytes!) */
static pthread_mutex_t g_once_lock = PTHREAD_MUTEX_INITIALIZER;

static int shim_pthread_once(volatile uint32_t *once_ctrl, void (*init_fn)(void))
{
   if (!once_ctrl || !init_fn)
      return EINVAL;
   if (*once_ctrl == 2u)
      return 0;
   pthread_mutex_lock(&g_once_lock);
   if (*once_ctrl != 2u) {
      init_fn();
      __sync_synchronize();
      *once_ctrl = 2u;
   }
   pthread_mutex_unlock(&g_once_lock);
   return 0;
}

/* Ignore Bionic pthread_attr_t layout mismatch by passing NULL attr to QNX,
 * and block all signals (especially QNX SIGRTMIN=41) on spawned driver threads. */
static int shim_pthread_create(pthread_t *thread, const void *bionic_attr,
                               void *(*start_routine)(void *), void *arg)
{
   (void)bionic_attr;
   sigset_t all_sigs, old_sigs;
   sigfillset(&all_sigs);
   sigdelset(&all_sigs, SIGSEGV);
   sigdelset(&all_sigs, SIGBUS);
   sigdelset(&all_sigs, SIGFPE);
   sigdelset(&all_sigs, SIGILL);
   sigdelset(&all_sigs, SIGTRAP);
   pthread_sigmask(SIG_SETMASK, &all_sigs, &old_sigs);
   int rc = pthread_create(thread, NULL, start_routine, arg);
   pthread_sigmask(SIG_SETMASK, &old_sigs, NULL);
   return rc;
}

static int shim_pthread_equal(pthread_t a, pthread_t b)
{
   return pthread_equal(a, b);
}

/* Android libcutils property_get(key, value, default_value) */
static int shim_property_get(const char *key, char *value, const char *def_val)
{
   const char *src = def_val ? def_val : "";
   if (key && strcmp(key, "debug.prerotation.disable") == 0)
      src = "1";
   size_t n = strlen(src);
   if (n > 91) n = 91;
   if (value) {
      memcpy(value, src, n);
      value[n] = '\0';
   }
   return (int)n;
}

/* Intercepted dlopen/dlsym/dlclose/dlerror */
static bionic_dlopen_hook_fn  g_dlopen_hook = NULL;
static bionic_dlsym_hook_fn   g_dlsym_hook = NULL;
static bionic_dlclose_hook_fn g_dlclose_hook = NULL;

void bionic_shim_set_dl_hooks(bionic_dlopen_hook_fn open_fn,
                              bionic_dlsym_hook_fn sym_fn,
                              bionic_dlclose_hook_fn close_fn)
{
   g_dlopen_hook = open_fn;
   g_dlsym_hook = sym_fn;
   g_dlclose_hook = close_fn;
}

static void *shim_dlopen(const char *filename, int flags)
{
   if (g_dlopen_hook)
      return g_dlopen_hook(filename, flags);
   return NULL;
}

static void *shim_dlsym(void *handle, const char *symbol)
{
   if (g_dlsym_hook)
      return g_dlsym_hook(handle, symbol);
   return NULL;
}

static int shim_dlclose(void *handle)
{
   if (g_dlclose_hook)
      return g_dlclose_hook(handle);
   return 0;
}

static const char *shim_dlerror(void)
{
   return "bionic_shim: library not found";
}

static int shim_ferror(FILE *f) { return ferror(f); }
static int shim_fputc(int c, FILE *f) { return fputc(c, f); }

/* =========================================================================
 * Bionic libc / FORTIFY / runtime helpers
 * ========================================================================= */
static int *shim_errno(void)
{
   return &errno;
}

static void shim_stack_chk_fail(void)
{
   fprintf(stderr, "bionic_shim: *** stack smashing detected ***\n");
   abort();
}

static void shim_assert2(const char *file, int line, const char *func, const char *expr)
{
   fprintf(stderr, "bionic_shim: ASSERT FAILED %s:%d (%s): %s\n",
           file ? file : "?", line, func ? func : "?", expr ? expr : "?");
   abort();
}

static void *shim_memcpy_chk(void *dst, const void *src, size_t n, size_t dstlen)
{
   (void)dstlen;
   return qnx_neon_memcpy(dst, src, n);
}

static void *shim_memset_chk(void *dst, int c, size_t n, size_t dstlen)
{
   (void)dstlen;
   return qnx_neon_memset(dst, c, n);
}

static char *shim_strcpy_chk(char *dst, const char *src, size_t dstlen)
{
   (void)dstlen;
   return strcpy(dst, src);
}

static char *shim_strcat_chk(char *dst, const char *src, size_t dstlen)
{
   (void)dstlen;
   return strcat(dst, src);
}

static size_t shim_strlen_chk(const char *s, size_t slen)
{
   (void)slen;
   return strlen(s);
}

static int shim_snprintf_chk(char *buf, size_t maxlen, int flag, size_t buflen,
                             const char *fmt, ...)
{
   (void)flag;
   (void)buflen;
   va_list ap;
   va_start(ap, fmt);
   int r = vsnprintf(buf, maxlen, fmt, ap);
   va_end(ap);
   return r;
}

static mode_t shim_umask_chk(mode_t m)
{
   return umask(m);
}

static char *shim_gnu_strerror_r(int errnum, char *buf, size_t buflen)
{
   if (buf && buflen > 0) {
      snprintf(buf, buflen, "errno %d", errnum);
      return buf;
   }
   return strerror(errnum);
}

static int shim_register_atfork(void (*p)(void), void (*pa)(void), void (*c)(void), void *dso)
{
   (void)p; (void)pa; (void)c; (void)dso;
   return 0;
}

static int shim_dladdr(const void *addr, void *info)
{
   (void)addr;
   if (info)
      memset(info, 0, 16);
   return 0;
}

struct bionic_mallinfo {
   size_t arena, ordblks, smblks, hblks, hblkhd;
   size_t usmblks, fsmblks, uordblks, fordblks, keepcost;
};

static struct bionic_mallinfo shim_mallinfo(void)
{
   struct bionic_mallinfo mi;
   memset(&mi, 0, sizeof(mi));
   return mi;
}

/* Android ARM32 Bionic struct stat (104 bytes) */
struct bionic_stat32 {
   uint64_t st_dev;
   uint8_t  __pad0[4];
   uint32_t __st_ino;
   uint32_t st_mode;
   uint32_t st_nlink;
   uint32_t st_uid;
   uint32_t st_gid;
   uint64_t st_rdev;
   uint8_t  __pad3[4];
   int64_t  st_size;
   uint32_t st_blksize;
   uint64_t st_blocks;
   uint32_t st_atime_s;
   uint32_t st_atime_ns;
   uint32_t st_mtime_s;
   uint32_t st_mtime_ns;
   uint32_t st_ctime_s;
   uint32_t st_ctime_ns;
   uint64_t st_ino;
};

static void convert_stat_to_bionic(const struct stat *qs, struct bionic_stat32 *bs)
{
   memset(bs, 0, sizeof(*bs));
   bs->st_dev = (uint64_t)qs->st_dev;
   bs->__st_ino = (uint32_t)qs->st_ino;
   bs->st_ino = (uint64_t)qs->st_ino;
   bs->st_mode = (uint32_t)qs->st_mode;
   bs->st_nlink = (uint32_t)qs->st_nlink;
   bs->st_uid = (uint32_t)qs->st_uid;
   bs->st_gid = (uint32_t)qs->st_gid;
   bs->st_rdev = (uint64_t)qs->st_rdev;
   bs->st_size = (int64_t)qs->st_size;
   bs->st_blksize = (uint32_t)qs->st_blksize;
   bs->st_blocks = (uint64_t)qs->st_blocks;
   bs->st_atime_s = (uint32_t)qs->st_atime;
   bs->st_mtime_s = (uint32_t)qs->st_mtime;
   bs->st_ctime_s = (uint32_t)qs->st_ctime;
}

static int shim_stat(const char *path, struct bionic_stat32 *bs)
{
   struct stat qs;
   if (stat(path, &qs) != 0)
      return -1;
   if (bs)
      convert_stat_to_bionic(&qs, bs);
   return 0;
}

static int shim_fstat(int fd, struct bionic_stat32 *bs)
{
   struct stat qs;
   if (fstat(fd, &qs) != 0)
      return -1;
   if (bs)
      convert_stat_to_bionic(&qs, bs);
   return 0;
}

static int shim_lstat(const char *path, struct bionic_stat32 *bs)
{
   struct stat qs;
   if (lstat(path, &qs) != 0)
      return -1;
   if (bs)
      convert_stat_to_bionic(&qs, bs);
   return 0;
}

/* Android/Linux CLOCK_MONOTONIC=1 vs QNX CLOCK_MONOTONIC=2 */
static int shim_clock_gettime(int aclk, struct timespec *ts)
{
   clockid_t qclk = CLOCK_REALTIME;
   if (aclk == 1 || aclk == 4 || aclk == 6) /* MONOTONIC / RAW / COARSE */
      qclk = CLOCK_MONOTONIC;
   return clock_gettime(qclk, ts);
}

/* Android/Linux MAP_ANONYMOUS=0x20 vs QNX MAP_ANON=0x80000 */
static void *shim_mmap(void *addr, size_t len, int prot, int aflags, int fd, off_t off)
{
   int qflags = 0;
   if (aflags & 0x01) qflags |= MAP_SHARED;
   if (aflags & 0x02) qflags |= MAP_PRIVATE;
   if (aflags & 0x10) qflags |= MAP_FIXED;
   if (aflags & 0x20) qflags |= MAP_ANON;
   return mmap(addr, len, prot, qflags, fd, off);
}

static long shim_sysconf(int aname)
{
   if (aname == 39) return 4096; /* Android _SC_PAGESIZE */
   if (aname == 96 || aname == 97) return 4; /* _SC_NPROCESSORS_CONF/ONLN */
   return -1;
}

static int shim_isinff(float x) { return isinf(x); }
static int shim_isnanf(float x) { return isnan(x); }
static ssize_t shim_read_chk(int fd, void *buf, size_t n, size_t buflen)
{
   (void)buflen;
   return read(fd, buf, n);
}
static int shim_feof(FILE *f) { return feof(f); }
static int shim_fgetc(FILE *f) { return fgetc(f); }
static int shim_islower(int c) { return islower(c); }
static int shim_isupper(int c) { return isupper(c); }
static int shim_isxdigit(int c) { return isxdigit(c); }
static int shim_iswprint(wint_t c) { return iswprint(c); }
static int shim_tolower(int c) { return tolower(c); }
static int shim_getpagesize(void) { return 4096; }

/* Safe stubs for unused LLVM process/signal/dir helpers in libsc-a3xx.so
 * (note: QNX struct dirent layout differs from Bionic, so stub opendir/readdir). */
static int shim_enosys_ret_m1(void) { errno = ENOSYS; return -1; }
static void *shim_enosys_ret_null(void) { errno = ENOSYS; return NULL; }
static int shim_noop_zero(void) { return 0; }
static void *shim_signal_stub(int sig, void *h) { (void)sig; (void)h; return NULL; }
static char *shim_strsignal(int sig) { (void)sig; return "signal"; }

/* Android Bionic utsname uses 65-byte fields vs QNX's 257-byte fields! */
struct bionic_utsname {
   char sysname[65];
   char nodename[65];
   char release[65];
   char version[65];
   char machine[65];
   char domainname[65];
};

static int shim_uname(struct bionic_utsname *bu)
{
   if (!bu)
      return -1;
   memset(bu, 0, sizeof(*bu));
   struct utsname qu;
   if (uname(&qu) == 0) {
      strncpy(bu->sysname, qu.sysname, sizeof(bu->sysname) - 1);
      strncpy(bu->nodename, qu.nodename, sizeof(bu->nodename) - 1);
      strncpy(bu->release, qu.release, sizeof(bu->release) - 1);
      strncpy(bu->version, qu.version, sizeof(bu->version) - 1);
      strncpy(bu->machine, qu.machine, sizeof(bu->machine) - 1);
   }
   return 0;
}

static int shim_getrusage(int who, void *usage)
{
   (void)who;
   if (usage)
      memset(usage, 0, 72);
   return 0;
}

static void shim_aeabi_memcpy(void *dst, const void *src, size_t n)
{
   qnx_neon_memcpy(dst, src, n);
}

static void shim_aeabi_memset(void *dst, size_t n, int c)
{
   /* ARM EABI __aeabi_memset takes (dest, n, c) — note swapped n and c! */
   qnx_neon_memset(dst, c, n);
}

static void *shim_gnu_Unwind_Find_exidx(uintptr_t pc, int *pcount)
{
   return android_elf_find_exidx(pc, pcount);
}

/* =========================================================================
 * C++ / Itanium ABI / ARM EABI shims
 * ========================================================================= */
static void *shim_op_new(size_t n)
{
   void *p = malloc(n ? n : 1);
   return p;
}

static void *shim_op_new_nothrow(size_t n, const void *nt)
{
   (void)nt;
   return malloc(n ? n : 1);
}

static void shim_op_delete(void *p)
{
   free(p);
}

static int shim_cxa_atexit(void (*fn)(void *), void *arg, void *dso)
{
   (void)fn; (void)arg; (void)dso;
   return 0;
}

static int shim_aeabi_atexit(void *obj, void (*fn)(void *), void *dso)
{
   (void)obj; (void)fn; (void)dso;
   return 0;
}

static void shim_cxa_finalize(void *dso)
{
   (void)dso;
}

static void shim_cxa_pure_virtual(void)
{
   fprintf(stderr, "bionic_shim: pure virtual method called\n");
   abort();
}

static pthread_mutex_t g_cxa_guard_lock = PTHREAD_MUTEX_INITIALIZER;

/* ARM EABI C++ guard variable is 32-bit; bit 0 = initialized. */
static int shim_cxa_guard_acquire(uint32_t *guard)
{
   if (*(volatile uint32_t *)guard & 1u)
      return 0;
   pthread_mutex_lock(&g_cxa_guard_lock);
   if (*guard & 1u) {
      pthread_mutex_unlock(&g_cxa_guard_lock);
      return 0;
   }
   return 1;
}

static void shim_cxa_guard_release(uint32_t *guard)
{
   __sync_synchronize();
   *guard = 1u;
   pthread_mutex_unlock(&g_cxa_guard_lock);
}

static int shim_uncaught_exception(void)
{
   return 0;
}

/* Minimal logging stubs for std::__1::locale / ios_base (lets us detect if
 * libsc-a3xx.so ever touches C++ iostreams during normal shader compile). */
static void *shim_locale_ctor(void *self)
{
   if (self) *(void **)self = NULL;
   return self;
}

static void *shim_locale_copy(void *self, const void *other)
{
   if (self && other) *(void **)self = *(void *const *)other;
   return self;
}

static void *shim_locale_dtor(void *self)
{
   return self;
}

static int shim_locale_has_facet(const void *self, const void *id)
{
   (void)self; (void)id;
   return 0;
}

static const void *shim_locale_use_facet(const void *self, const void *id)
{
   (void)self;
   fprintf(stderr, "bionic_shim: WARN std::__1::locale::use_facet(id=%p) called!\n", id);
   return NULL;
}

static void shim_ios_init(void *self, void *sb)
{
   (void)self; (void)sb;
}

static void shim_ios_clear(void *self, unsigned state)
{
   (void)self; (void)state;
}

static void *shim_ios_dtor(void *self)
{
   return self;
}

static void *shim_ios_getloc(void *ret_locale, const void *self)
{
   (void)self;
   if (ret_locale) *(void **)ret_locale = NULL;
   return ret_locale;
}

/* =========================================================================
 * Qualcomm libgsl os_* helpers & stub gsl_* for libadreno_utils.so
 * ========================================================================= */
static void *shim_os_malloc(size_t sz) { return malloc(sz); }
static void *shim_os_calloc(size_t n, size_t sz) { return calloc(n, sz); }
static void *shim_os_realloc(void *p, size_t sz) { return realloc(p, sz); }
static void shim_os_free(void *p) { free(p); }
static void *shim_os_memcpy(void *d, const void *s, size_t n) { return qnx_neon_memcpy(d, s, n); }
static void *shim_os_memset(void *d, int c, size_t n) { return qnx_neon_memset(d, c, n); }
static int shim_os_strcmp(const char *a, const char *b) { return strcmp(a, b); }
static int shim_os_strncmp(const char *a, const char *b, size_t n) { return strncmp(a, b, n); }
static size_t shim_os_strlen(const char *s) { return strlen(s); }
static char *shim_os_strtok_r(char *s, const char *d, char **sp) { return strtok_r(s, d, sp); }
static unsigned long shim_os_strtoul(const char *s, char **e, int b) { return strtoul(s, e, b); }
static double shim_os_atof(const char *s) { return atof(s); }

static size_t shim_os_strlcpy(char *dst, const char *src, size_t sz)
{
   size_t slen = strlen(src);
   if (sz > 0) {
      size_t copy = slen >= sz ? sz - 1 : slen;
      memcpy(dst, src, copy);
      dst[copy] = '\0';
   }
   return slen;
}

static size_t shim_os_strlcat(char *dst, const char *src, size_t sz)
{
   size_t dlen = strlen(dst);
   size_t slen = strlen(src);
   if (dlen >= sz)
      return sz + slen;
   size_t copy = slen >= (sz - dlen) ? (sz - dlen - 1) : slen;
   memcpy(dst + dlen, src, copy);
   dst[dlen + copy] = '\0';
   return dlen + slen;
}

static int shim_os_snprintf(char *buf, size_t sz, const char *fmt, ...)
{
   va_list ap;
   va_start(ap, fmt);
   int r = vsnprintf(buf, sz, fmt, ap);
   va_end(ap);
   return r;
}

static void shim_os_alog(unsigned int level, const char *tag, const char *file,
                         int line, const char *func, const char *fmt, ...)
{
   static int verbose = -1;
   if (verbose < 0)
      verbose = (getenv("QFD_SHIM_ALOG") != NULL);
   if (!verbose)
      return;
   fprintf(stderr, "[alog lv=%u %s %s:%d %s] ", level,
           tag ? tag : "", file ? file : "", line, func ? func : "");
   va_list ap;
   va_start(ap, fmt);
   vfprintf(stderr, fmt ? fmt : "", ap);
   va_end(ap);
   fputc('\n', stderr);
}

/* Minimal GSL stubs for libadreno_utils.so (reports Adreno 320 Avenger). */
static int shim_gsl_library_open(uint32_t flags) { (void)flags; return 0; }
static int shim_gsl_library_close(void) { return 0; }
static uint32_t shim_gsl_device_open(uint32_t id, uint32_t flags) { (void)id; (void)flags; return 1; }
static int shim_gsl_device_close(uint32_t h) { (void)h; return 0; }

struct android_gsl_devinfo {
   uint32_t device_id;
   uint32_t chip_id;
   uint32_t mmu_enabled;
   uint32_t gmem_gpubaseaddr;
   uint32_t gpu_id;
   uint32_t gmem_sizebytes;
};

static int shim_gsl_device_getinfo(uint32_t h, struct android_gsl_devinfo *info)
{
   (void)h;
   if (!info)
      return -1;
   memset(info, 0, sizeof(*info));
   info->device_id = 1;
   info->chip_id = 0x03020002u; /* GSL_CHIPID_A320_AVENGER_2_0 */
   info->mmu_enabled = 1;
   info->gmem_gpubaseaddr = 0;
   info->gpu_id = 320;
   info->gmem_sizebytes = 512u * 1024u;
   return 0;
}

/* Wrappers for QNX functions that may be macros in headers */
static int shim_isalnum(int c) { return isalnum(c); }
static int shim_isalpha(int c) { return isalpha(c); }
static int shim_isprint(int c) { return isprint(c); }
static int shim_isspace(int c) { return isspace(c); }
static int shim_toupper(int c) { return toupper(c); }
/* Translate Linux/Bionic ARM32 O_* flags to QNX 6.5 O_* flags */
static int shim_open(const char *path, int aoflag, ...)
{
   int qoflag = aoflag & 3; /* O_RDONLY=0, O_WRONLY=1, O_RDWR=2 match */
   if (aoflag & 0x0040) qoflag |= O_CREAT;
   if (aoflag & 0x0080) qoflag |= O_EXCL;
   if (aoflag & 0x0200) qoflag |= O_TRUNC;
   if (aoflag & 0x0400) qoflag |= O_APPEND;
   if (aoflag & 0x0800) qoflag |= O_NONBLOCK;
#ifdef O_CLOEXEC
   if (aoflag & 0x80000) qoflag |= O_CLOEXEC;
#endif
   if (qoflag & O_CREAT) {
      va_list ap;
      va_start(ap, aoflag);
      mode_t mode = (mode_t)va_arg(ap, int);
      va_end(ap);
      return open(path, qoflag, mode);
   }
   return open(path, qoflag);
}

/* =========================================================================
 * Symbol lookup table
 * ========================================================================= */
typedef struct {
   const char *name;
   void *addr;
} sym_entry_t;

#define SYM(n, fn) { n, (void *)(uintptr_t)(fn) }

static const sym_entry_t g_shim_syms[] = {
   /* Bionic globals (R_ARM_GLOB_DAT) */
   SYM("stdin", &shim_stdin_var),
   SYM("stdout", &shim_stdout_var),
   SYM("stderr", &shim_stderr_var),
   SYM("__stack_chk_guard", &shim_stack_chk_guard),

   /* Bionic runtime / FORTIFY / ARM EABI */
   SYM("__errno", shim_errno),
   SYM("__stack_chk_fail", shim_stack_chk_fail),
   SYM("__assert2", shim_assert2),
   SYM("__memcpy_chk", shim_memcpy_chk),
   SYM("__memset_chk", shim_memset_chk),
   SYM("__strcpy_chk", shim_strcpy_chk),
   SYM("__strcat_chk", shim_strcat_chk),
   SYM("__strlen_chk", shim_strlen_chk),
   SYM("__snprintf_chk", shim_snprintf_chk),
   SYM("__umask_chk", shim_umask_chk),
   SYM("__gnu_strerror_r", shim_gnu_strerror_r),
   SYM("__register_atfork", shim_register_atfork),
   SYM("__aeabi_memcpy", shim_aeabi_memcpy),
   SYM("__aeabi_memset", shim_aeabi_memset),
   SYM("__gnu_Unwind_Find_exidx", shim_gnu_Unwind_Find_exidx),
   SYM("__isinff", shim_isinff),
   SYM("__isnanf", shim_isnanf),
   SYM("__read_chk", shim_read_chk),
   SYM("dladdr", shim_dladdr),
   SYM("mallinfo", shim_mallinfo),

   /* Safe ARMv7 setjmp/longjmp */
   SYM("setjmp", shim_setjmp),
   SYM("longjmp", shim_longjmp),

   /* 4-byte Bionic pthread wrappers */
   SYM("pthread_mutex_init", shim_pthread_mutex_init),
   SYM("pthread_mutex_destroy", shim_pthread_mutex_destroy),
   SYM("pthread_mutex_lock", shim_pthread_mutex_lock),
   SYM("pthread_mutex_trylock", shim_pthread_mutex_trylock),
   SYM("pthread_mutex_unlock", shim_pthread_mutex_unlock),
   SYM("pthread_mutexattr_init", shim_pthread_mutexattr_init),
   SYM("pthread_mutexattr_destroy", shim_pthread_mutexattr_destroy),
   SYM("pthread_mutexattr_settype", shim_pthread_mutexattr_settype),
   SYM("pthread_cond_init", shim_pthread_cond_init),
   SYM("pthread_cond_destroy", shim_pthread_cond_destroy),
   SYM("pthread_cond_signal", shim_pthread_cond_signal),
   SYM("pthread_cond_wait", shim_pthread_cond_wait),
   SYM("pthread_cond_timedwait", shim_pthread_cond_timedwait),
   SYM("pthread_once", shim_pthread_once),
   SYM("pthread_create", shim_pthread_create),
   SYM("pthread_join", pthread_join),
   SYM("pthread_exit", pthread_exit),
   SYM("pthread_setschedparam", shim_pthread_setschedparam),
   SYM("pthread_key_create", pthread_key_create),
   SYM("pthread_key_delete", pthread_key_delete),
   SYM("pthread_getspecific", pthread_getspecific),
   SYM("pthread_setspecific", pthread_setspecific),
   SYM("pthread_equal", shim_pthread_equal),
   SYM("pthread_self", pthread_self),

   /* Android property & dl* hooks */
   SYM("property_get", shim_property_get),
   SYM("dlopen", shim_dlopen),
   SYM("dlsym", shim_dlsym),
   SYM("dlclose", shim_dlclose),
   SYM("dlerror", shim_dlerror),

   /* Bionic struct/flag-translating POSIX syscalls */
   SYM("stat", shim_stat),
   SYM("fstat", shim_fstat),
   SYM("lstat", shim_lstat),
   SYM("uname", shim_uname),
   SYM("getrusage", shim_getrusage),
   SYM("clock_gettime", shim_clock_gettime),
   SYM("mmap", shim_mmap),
   SYM("munmap", munmap),
   SYM("sysconf", shim_sysconf),

   /* C++ ABI & minimal libc++ shims */
   SYM("_Znwj", shim_op_new),
   SYM("_Znaj", shim_op_new),
   SYM("_ZnwjRKSt9nothrow_t", shim_op_new_nothrow),
   SYM("_ZdlPv", shim_op_delete),
   SYM("_ZdaPv", shim_op_delete),
   SYM("_ZSt7nothrow", shim_cpp_nothrow),
   SYM("_ZSt18uncaught_exceptionv", shim_uncaught_exception),
   SYM("__cxa_atexit", shim_cxa_atexit),
   SYM("__aeabi_atexit", shim_aeabi_atexit),
   SYM("__cxa_finalize", shim_cxa_finalize),
   SYM("__cxa_pure_virtual", shim_cxa_pure_virtual),
   SYM("__cxa_guard_acquire", shim_cxa_guard_acquire),
   SYM("__cxa_guard_release", shim_cxa_guard_release),

   /* std::__1::locale / ios_base stubs */
   SYM("_ZNSt3__14coutE", shim_cpp_cout),
   SYM("_ZNSt3__14cerrE", shim_cpp_cerr),
   SYM("_ZNSt3__15ctypeIcE2idE", &shim_cpp_ctype_id),
   SYM("_ZNSt3__17codecvtIcc9mbstate_tE2idE", &shim_cpp_codecvt_id),
   SYM("_ZNSt3__17num_getIcNS_19istreambuf_iteratorIcNS_11char_traitsIcEEEEE2idE", &shim_cpp_num_get_id),
   SYM("_ZNSt3__17num_putIcNS_19ostreambuf_iteratorIcNS_11char_traitsIcEEEEE2idE", &shim_cpp_num_put_id),
   SYM("_ZNSt3__16localeC1Ev", shim_locale_ctor),
   SYM("_ZNSt3__16localeC1ERKS0_", shim_locale_copy),
   SYM("_ZNSt3__16localeD1Ev", shim_locale_dtor),
   SYM("_ZNKSt3__16locale9has_facetERNS0_2idE", shim_locale_has_facet),
   SYM("_ZNKSt3__16locale9use_facetERNS0_2idE", shim_locale_use_facet),
   SYM("_ZNSt3__18ios_base4initEPv", shim_ios_init),
   SYM("_ZNSt3__18ios_base5clearEj", shim_ios_clear),
   SYM("_ZNSt3__18ios_baseD2Ev", shim_ios_dtor),
   SYM("_ZNKSt3__18ios_base6getlocEv", shim_ios_getloc),

   /* Qualcomm os_* helpers */
   SYM("os_malloc", shim_os_malloc),
   SYM("os_calloc", shim_os_calloc),
   SYM("os_realloc", shim_os_realloc),
   SYM("os_free", shim_os_free),
   SYM("os_memcpy", shim_os_memcpy),
   SYM("os_memset", shim_os_memset),
   SYM("os_snprintf", shim_os_snprintf),
   SYM("os_strcmp", shim_os_strcmp),
   SYM("os_strncmp", shim_os_strncmp),
   SYM("os_strlen", shim_os_strlen),
   SYM("os_strlcpy", shim_os_strlcpy),
   SYM("os_strlcat", shim_os_strlcat),
   SYM("os_strtok_r", shim_os_strtok_r),
   SYM("os_strtoul", shim_os_strtoul),
   SYM("os_atof", shim_os_atof),
   SYM("os_alog", shim_os_alog),

   /* Stub GSL for libadreno_utils.so */
   SYM("gsl_library_open", shim_gsl_library_open),
   SYM("gsl_library_close", shim_gsl_library_close),
   SYM("gsl_device_open", shim_gsl_device_open),
   SYM("gsl_device_close", shim_gsl_device_close),
   SYM("gsl_device_getinfo", shim_gsl_device_getinfo),

   /* Standard C99 / POSIX (ABI-identical between Bionic and QNX libc.so.3) */
   SYM("_exit", _exit),
   SYM("abort", abort),
   SYM("access", access),
   SYM("alarm", shim_noop_zero),
   SYM("asctime", asctime),
   SYM("asctime_r", asctime_r),
   SYM("atof", atof),
   SYM("atoi", atoi),
   SYM("calloc", calloc),
   SYM("chmod", chmod),
   SYM("close", close),
   SYM("closedir", shim_enosys_ret_m1),
   SYM("creat", creat),
   SYM("dup2", shim_enosys_ret_m1),
   SYM("execv", shim_enosys_ret_m1),
   SYM("execve", shim_enosys_ret_m1),
   SYM("exit", exit),
   SYM("fclose", fclose),
   SYM("feof", shim_feof),
   SYM("ferror", shim_ferror),
   SYM("fflush", fflush),
   SYM("fgetc", shim_fgetc),
   SYM("fgets", fgets),
   SYM("fopen", fopen),
   SYM("fork", shim_enosys_ret_m1),
   SYM("fprintf", fprintf),
   SYM("fputc", shim_fputc),
   SYM("fputs", fputs),
   SYM("fread", fread),
   SYM("free", free),
   SYM("fseek", fseek),
   SYM("fseeko", fseeko),
   SYM("ftell", ftell),
   SYM("ftello", ftello),
   SYM("fwrite", fwrite),
   SYM("getcwd", getcwd),
   SYM("getenv", getenv),
   SYM("getgid", getgid),
   SYM("gethostname", gethostname),
   SYM("getpagesize", shim_getpagesize),
   SYM("getpid", getpid),
   SYM("gettimeofday", gettimeofday),
   SYM("getuid", getuid),
   SYM("ioctl", shim_enosys_ret_m1),
   SYM("isalnum", shim_isalnum),
   SYM("isalpha", shim_isalpha),
   SYM("isatty", isatty),
   SYM("islower", shim_islower),
   SYM("isprint", shim_isprint),
   SYM("isspace", shim_isspace),
   SYM("isupper", shim_isupper),
   SYM("iswprint", shim_iswprint),
   SYM("isxdigit", shim_isxdigit),
   SYM("kill", shim_enosys_ret_m1),
   SYM("link", link),
   SYM("localtime", localtime),
   SYM("lseek", lseek),
   SYM("malloc", malloc),
   SYM("memchr", memchr),
   SYM("memcmp", memcmp),
   SYM("memcpy", qnx_neon_memcpy),
   SYM("memmove", memmove),
   SYM("memset", qnx_neon_memset),
   SYM("mkdir", mkdir),
   SYM("mkstemp", mkstemp),
   SYM("nanosleep", nanosleep),
   SYM("open", shim_open),
   SYM("opendir", shim_enosys_ret_null),
   SYM("perror", perror),
   SYM("printf", printf),
   SYM("qsort", qsort),
   SYM("raise", raise),
   SYM("rand", rand),
   SYM("read", read),
   SYM("readdir", shim_enosys_ret_null),
   SYM("readlink", readlink),
   SYM("realloc", realloc),
   SYM("realpath", realpath),
   SYM("remove", remove),
   SYM("rename", rename),
   SYM("rmdir", rmdir),
   SYM("setrlimit", shim_noop_zero),
   SYM("sigaction", shim_noop_zero),
   SYM("sigaddset", shim_noop_zero),
   SYM("sigemptyset", shim_noop_zero),
   SYM("signal", shim_signal_stub),
   SYM("sigprocmask", shim_noop_zero),
   SYM("snprintf", snprintf),
   SYM("sprintf", sprintf),
   SYM("srand", srand),
   SYM("strchr", strchr),
   SYM("strcmp", strcmp),
   SYM("strcpy", strcpy),
   SYM("strdup", strdup),
   SYM("strlcat", shim_os_strlcat),
   SYM("strlcpy", shim_os_strlcpy),
   SYM("strlen", strlen),
   SYM("strncmp", strncmp),
   SYM("strrchr", strrchr),
   SYM("strsignal", shim_strsignal),
   SYM("strstr", strstr),
   SYM("strtod", strtod),
   SYM("strtok_r", strtok_r),
   SYM("strtol", strtol),
   SYM("strtoul", strtoul),
   SYM("symlink", symlink),
   SYM("system", system),
   SYM("time", time),
   SYM("tolower", shim_tolower),
   SYM("toupper", shim_toupper),
   SYM("truncate", truncate),
   SYM("umask", umask),
   SYM("unlink", unlink),
   SYM("utime", utime),
   SYM("vfprintf", vfprintf),
   SYM("vsnprintf", vsnprintf),
   SYM("wait", shim_enosys_ret_m1),
   SYM("waitpid", shim_enosys_ret_m1),
   SYM("write", write),

   /* Standard libm (softfp ARMv7 ABI-identical) */
   SYM("acos", acos),
   SYM("asin", asin),
   SYM("atan", atan),
   SYM("atan2", atan2),
   SYM("ceil", ceil),
   SYM("ceilf", ceilf),
   SYM("cos", cos),
   SYM("cosh", cosh),
   SYM("exp", exp),
   SYM("fabs", fabs),
   SYM("floor", floor),
   SYM("floorf", floorf),
   SYM("fmod", fmod),
   SYM("log", log),
   SYM("log10", log10),
   SYM("logf", logf),
   SYM("modf", modf),
   SYM("pow", pow),
   SYM("sin", sin),
   SYM("sinh", sinh),
   SYM("sqrt", sqrt),
   SYM("sqrtf", sqrtf),
   SYM("tan", tan),
   SYM("tanh", tanh),
};

void bionic_shim_init(void)
{
   shim_stdin_var = stdin;
   shim_stdout_var = stdout;
   shim_stderr_var = stderr;
}

void *bionic_shim_resolve(const char *name, void *user_data)
{
   (void)user_data;
   if (!name)
      return NULL;
   const size_t n = sizeof(g_shim_syms) / sizeof(g_shim_syms[0]);
   for (size_t i = 0; i < n; i++) {
      if (strcmp(g_shim_syms[i].name, name) == 0)
         return g_shim_syms[i].addr;
   }
   return NULL;
}
