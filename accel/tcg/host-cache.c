/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "tcg/host-cache.h"

#ifdef TCG_HOST_CACHE
bool tcg_cache_enabled;
static uint64_t generated, cpu_ns;

void tcg_cache_account(uint64_t start)
{
    qatomic_add(&cpu_ns, tcg_cache_time() - start);
    qatomic_inc(&generated);
}

static void cache_finish(void)
{
    info_report("TCG_A64_CACHE generated=%" PRIu64 " cpu_ns=%" PRIu64,
                generated, cpu_ns);
}

void tcg_cache_start(void)
{
    const char *option = getenv("TCG_A64_CACHE");

    if (!tcg_cache_enabled && option && !strcmp(option, "stats")) {
        tcg_cache_enabled = true;
        atexit(cache_finish);
    }
}
#endif
