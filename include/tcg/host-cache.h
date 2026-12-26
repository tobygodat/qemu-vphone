/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef TCG_HOST_CACHE_H
#define TCG_HOST_CACHE_H

#if defined(CONFIG_LINUX) && defined(HOST_X86_64) && \
    !defined(CONFIG_TCG_INTERPRETER) && !defined(CONFIG_DEBUG_TCG)
#define TCG_HOST_CACHE

extern bool tcg_cache_enabled;
extern bool tcg_cache_recording;
extern __thread bool tcg_cache_collect;
extern void (*tcg_cache_cpu_key)(CPUState *cpu, GChecksum *key);
extern const void *tcg_cache_return;
extern const uint8_t *tcg_cache_base;
extern size_t tcg_cache_size;
TranslationBlock *tcg_cache_lookup(TranslationBlock *key, const void *guest);
void tcg_cache_reset(void);
const uint8_t *tcg_cache_unwind(const TranslationBlock *tb);
void tcg_cache_begin(uint64_t pc);
void tcg_cache_insn(uint64_t pc, uint32_t insn);
void tcg_cache_branch(size_t offset, const void *target, bool call);
void tcg_cache_exit(size_t offset, unsigned index);
void tcg_cache_pool(TranslationBlock *tb, size_t offset);
void tcg_cache_save(TranslationBlock *tb, size_t search);
void tcg_cache_train(TranslationBlock *from, int n, TranslationBlock *to);
void tcg_cache_link(TranslationBlock *tb, int n, uintptr_t addr);
void tcg_cache_start(void);
void tcg_cache_account(uint64_t start);

static inline bool tcg_cache_contains(const void *ptr)
{
    return (uintptr_t)ptr - (uintptr_t)tcg_cache_base < tcg_cache_size;
}

static inline uint64_t tcg_cache_time(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
    return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}
#endif
#endif
