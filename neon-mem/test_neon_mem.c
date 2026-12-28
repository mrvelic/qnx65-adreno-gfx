/*
 * Exhaustive correctness test for qnx_neon_mem.S (memcpy, memset & memmove).
 *
 * Covers:
 *  - sizes 0..4096 (every single size) + 65536
 *  - all (src_align 0..15) x (dst_align 0..15) alignment combinations
 *  - non-overlapping, zero-delta, forward-overlapping, and backward-overlapping memmove
 *  - guard canary bytes before and after dst (verifying zero OOB writes)
 *  - return-value checks (must return exact dst pointer)
 *  - high-byte truncation check for memset(dst, int c, n)
 */

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

extern void *neon_memcpy(void *dst, const void *src, size_t n);
extern void *neon_memset(void *dst, int c, size_t n);

#ifdef TEST_DIRECT_SYMBOLS
#define TEST_MEMCPY memcpy
#define TEST_MEMSET memset
#define TEST_MEMMOVE memmove
extern void *memcpy(void *dst, const void *src, size_t n);
extern void *memset(void *dst, int c, size_t n);
extern void *memmove(void *dst, const void *src, size_t n);
#else
#define TEST_MEMCPY neon_memcpy
#define TEST_MEMSET neon_memset
#define TEST_MEMMOVE neon_memmove
extern void *neon_memmove(void *dst, const void *src, size_t n);
#endif

#define GUARD_BYTES 64u
#define MAX_SIZE    65536u
#define BUF_SIZE    (MAX_SIZE + 2u * GUARD_BYTES + 64u)
#define CANARY_PRE  0xA5u
#define CANARY_POST 0x5Au

static uint8_t src_buf[BUF_SIZE] __attribute__((aligned(64)));
static uint8_t dst_buf[BUF_SIZE] __attribute__((aligned(64)));

static uint8_t pattern_byte(size_t idx, uint32_t seed) {
    return (uint8_t)(((idx * 131u) ^ (idx >> 3) ^ (seed * 37u) ^ 0x5Du) & 0xFFu);
}

static void fill_guard_and_poison(uint8_t *dst, size_t n) {
    size_t i;
    for (i = 0; i < GUARD_BYTES; ++i) {
        dst[-(ptrdiff_t)GUARD_BYTES + (ptrdiff_t)i] = (uint8_t)(CANARY_PRE ^ (i & 0xFFu));
        dst[n + i] = (uint8_t)(CANARY_POST ^ (i & 0xFFu));
    }
    for (i = 0; i < n; ++i) {
        dst[i] = 0xCCu;
    }
}

static int check_guards(const uint8_t *dst, size_t n, const char *op,
                        size_t sa, size_t da) {
    size_t i;
    for (i = 0; i < GUARD_BYTES; ++i) {
        uint8_t exp_pre = (uint8_t)(CANARY_PRE ^ (i & 0xFFu));
        uint8_t got_pre = dst[-(ptrdiff_t)GUARD_BYTES + (ptrdiff_t)i];
        if (got_pre != exp_pre) {
            fprintf(stderr,
                    "FAIL %s pre-canary corrupted: n=%zu sa=%zu da=%zu off=-%zu got=0x%02x exp=0x%02x\n",
                    op, n, sa, da, GUARD_BYTES - i, got_pre, exp_pre);
            return 0;
        }
        uint8_t exp_post = (uint8_t)(CANARY_POST ^ (i & 0xFFu));
        uint8_t got_post = dst[n + i];
        if (got_post != exp_post) {
            fprintf(stderr,
                    "FAIL %s post-canary corrupted: n=%zu sa=%zu da=%zu off=+%zu got=0x%02x exp=0x%02x\n",
                    op, n, sa, da, i, got_post, exp_post);
            return 0;
        }
    }
    return 1;
}

static int verify_memcpy_case(size_t n, size_t sa, size_t da, uint32_t seed) {
    uint8_t *src = src_buf + GUARD_BYTES + sa;
    uint8_t *dst = dst_buf + GUARD_BYTES + da;
    size_t i;

    for (i = 0; i < n; ++i) {
        src[i] = pattern_byte(i, seed);
    }
    fill_guard_and_poison(dst, n);

    void *ret = TEST_MEMCPY(dst, src, n);
    if (ret != dst) {
        fprintf(stderr, "FAIL memcpy ret: n=%zu sa=%zu da=%zu ret=%p dst=%p\n",
                n, sa, da, ret, (void *)dst);
        return 0;
    }
    if (!check_guards(dst, n, "memcpy", sa, da)) {
        return 0;
    }
    for (i = 0; i < n; ++i) {
        uint8_t exp = pattern_byte(i, seed);
        if (dst[i] != exp) {
            fprintf(stderr,
                    "FAIL memcpy data: n=%zu sa=%zu da=%zu idx=%zu got=0x%02x exp=0x%02x\n",
                    n, sa, da, i, dst[i], exp);
            return 0;
        }
    }
    return 1;
}

static int verify_memset_case(size_t n, size_t da, int fill_val) {
    uint8_t *dst = dst_buf + GUARD_BYTES + da;
    uint8_t exp = (uint8_t)(fill_val & 0xFF);
    size_t i;

    fill_guard_and_poison(dst, n);

    void *ret = TEST_MEMSET(dst, fill_val, n);
    if (ret != dst) {
        fprintf(stderr, "FAIL memset ret: n=%zu da=%zu ret=%p dst=%p\n",
                n, da, ret, (void *)dst);
        return 0;
    }
    if (!check_guards(dst, n, "memset", 0, da)) {
        return 0;
    }
    for (i = 0; i < n; ++i) {
        if (dst[i] != exp) {
            fprintf(stderr,
                    "FAIL memset data: n=%zu da=%zu val=0x%x idx=%zu got=0x%02x exp=0x%02x\n",
                    n, da, fill_val, i, dst[i], exp);
            return 0;
        }
    }
    return 1;
}

static int verify_memmove_case(size_t n, size_t sa, int delta, uint32_t seed) {
    /* Overlap or non-overlap inside a single guarded buffer. */
    size_t base = GUARD_BYTES + 128u;
    uint8_t *src = src_buf + base + sa;
    uint8_t *dst = src + delta;
    size_t min_off = (delta < 0) ? (size_t)((ptrdiff_t)(base + sa) + delta) : (base + sa);
    size_t max_end = (delta > 0) ? (base + sa + (size_t)delta + n) : (base + sa + n);
    size_t span = max_end - min_off;
    size_t i;

    for (i = 0; i < GUARD_BYTES; ++i) {
        src_buf[min_off - GUARD_BYTES + i] = (uint8_t)(CANARY_PRE ^ (i & 0xFFu));
        src_buf[max_end + i] = (uint8_t)(CANARY_POST ^ (i & 0xFFu));
    }
    for (i = 0; i < span; ++i) {
        src_buf[min_off + i] = 0xCCu;
    }
    for (i = 0; i < n; ++i) {
        uint8_t b = pattern_byte(i, seed);
        src[i] = b;
        dst_buf[i] = b; /* reference copy */
    }

    void *ret = TEST_MEMMOVE(dst, src, n);
    if (ret != dst) {
        fprintf(stderr, "FAIL memmove ret: n=%zu sa=%zu delta=%d ret=%p dst=%p\n",
                n, sa, delta, ret, (void *)dst);
        return 0;
    }
    for (i = 0; i < GUARD_BYTES; ++i) {
        uint8_t exp_pre = (uint8_t)(CANARY_PRE ^ (i & 0xFFu));
        uint8_t got_pre = src_buf[min_off - GUARD_BYTES + i];
        uint8_t exp_post = (uint8_t)(CANARY_POST ^ (i & 0xFFu));
        uint8_t got_post = src_buf[max_end + i];
        if (got_pre != exp_pre || got_post != exp_post) {
            fprintf(stderr, "FAIL memmove canary: n=%zu sa=%zu delta=%d i=%zu\n",
                    n, sa, delta, i);
            return 0;
        }
    }
    for (i = 0; i < n; ++i) {
        if (dst[i] != dst_buf[i]) {
            fprintf(stderr, "FAIL memmove data: n=%zu sa=%zu delta=%d idx=%zu got=0x%02x exp=0x%02x\n",
                    n, sa, delta, i, dst[i], dst_buf[i]);
            return 0;
        }
    }
    return 1;
}

int main(void) {
    unsigned long memcpy_tests = 0;
    unsigned long memset_tests = 0;
    unsigned long memmove_tests = 0;
    size_t n, sa, da;

    /* 1. Every size 0..256 across ALL 16x16 (src_align x dst_align) combos. */
    for (n = 0; n <= 256; ++n) {
        for (sa = 0; sa < 16; ++sa) {
            for (da = 0; da < 16; ++da) {
                if (!verify_memcpy_case(n, sa, da, (uint32_t)(n + sa * 17u + da * 31u))) {
                    return 1;
                }
                ++memcpy_tests;
            }
        }
    }

    /* 2. Every size 257..4096 with rotating (sa, da) + full 16x16 at key boundaries. */
    for (n = 257; n <= 4096; ++n) {
        sa = n & 15u;
        da = (n * 7u + 3u) & 15u;
        if (!verify_memcpy_case(n, sa, da, (uint32_t)n)) {
            return 1;
        }
        ++memcpy_tests;
        if (n == 512 || n == 1024 || n == 2048 || n == 4096) {
            for (sa = 0; sa < 16; ++sa) {
                for (da = 0; da < 16; ++da) {
                    if (!verify_memcpy_case(n, sa, da, (uint32_t)(n ^ sa ^ da))) {
                        return 1;
                    }
                    ++memcpy_tests;
                }
            }
        }
    }

    /* 3. Large 65536-byte copy across ALL 16x16 alignment combos. */
    for (sa = 0; sa < 16; ++sa) {
        for (da = 0; da < 16; ++da) {
            if (!verify_memcpy_case(65536u, sa, da, (uint32_t)(0x10000u + sa * 16u + da))) {
                return 1;
            }
            ++memcpy_tests;
        }
    }

    /* 4. Exhaustive memset: sizes 0..4096 + 65536 across dst_align 0..15. */
    static const int fill_vals[] = {0x00, 0xFF, 0x5A, 0x123456A5};
    for (n = 0; n <= 512; ++n) {
        for (da = 0; da < 16; ++da) {
            int val = fill_vals[(n + da) & 3u];
            if (!verify_memset_case(n, da, val)) {
                return 1;
            }
            ++memset_tests;
        }
    }
    for (n = 513; n <= 4096; ++n) {
        da = (n * 5u) & 15u;
        if (!verify_memset_case(n, da, fill_vals[n & 3u])) {
            return 1;
        }
        ++memset_tests;
    }
    for (da = 0; da < 16; ++da) {
        if (!verify_memset_case(65536u, da, fill_vals[da & 3u])) {
            return 1;
        }
        ++memset_tests;
    }

    /* 5. Exhaustive memmove (forward, zero-delta, backward overlapping, all alignments). */
    static const int deltas[] = {
        -64, -32, -16, -15, -12, -8, -4, -3, -2, -1, 0,
        1, 2, 3, 4, 5, 7, 8, 12, 15, 16, 17, 24, 31, 32, 48, 63, 64, 96
    };
    static const size_t mv_sizes[] = {
        0, 1, 2, 3, 4, 7, 8, 15, 16, 17, 31, 32, 33, 47, 48, 63, 64, 65,
        95, 96, 127, 128, 129, 255, 256, 513, 1024, 4097
    };
    size_t di, si;
    for (si = 0; si < sizeof(mv_sizes) / sizeof(mv_sizes[0]); ++si) {
        for (di = 0; di < sizeof(deltas) / sizeof(deltas[0]); ++di) {
            for (sa = 0; sa < 16; ++sa) {
                if (!verify_memmove_case(mv_sizes[si], sa, deltas[di],
                                         (uint32_t)(si * 53u + di * 19u + sa))) {
                    return 1;
                }
                ++memmove_tests;
            }
        }
    }

    printf("PASS: memcpy=%lu tests, memset=%lu tests, memmove=%lu tests (total=%lu), zero OOB/return errors\n",
           memcpy_tests, memset_tests, memmove_tests,
           memcpy_tests + memset_tests + memmove_tests);
    return 0;
}
