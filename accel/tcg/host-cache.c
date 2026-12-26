/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "qemu/osdep.h"
#include "qemu/atomic.h"
#include "qemu/error-report.h"
#include "qemu/thread.h"
#include "qemu/lockable.h"
#include "exec/target_page.h"
#include "exec/translation-block.h"
#include "hw/core/cpu.h"
#include "tcg/tcg.h"
#include "tcg/host-cache.h"

#ifdef TCG_HOST_CACHE
#include "host/cpuinfo.h"
#include "crypto/hash.h"

enum { MAX_HELPERS = 8192, MAX_FIXUPS = 128, DIGEST = 32 };
#define TABLE_SIZE (MAX_HELPERS * sizeof(void *))
#define TB_STRIDE ROUND_UP(sizeof(TranslationBlock), 64)

typedef struct {
    uint64_t phys, cs_base;
    uint32_t flags, cflags, code, guest;
    uint16_t size, icount, length, search;
    uint16_t reset[TB_JMP_SLOTS];
} Entry;

typedef struct {
    uint8_t key[DIGEST];
    uint32_t count, code_size, guest_size, helpers;
} Trailer;

typedef struct {
    enum { FIX_EXIT, FIX_JMP, FIX_CALL } kind;
    size_t offset;
    uintptr_t target;
} Fixup;

static __thread struct {
    uint64_t pc;
    unsigned count, nfix;
    uint32_t words[TCG_MAX_INSNS];
    Fixup fix[MAX_FIXUPS];
} block;

static struct {
    int fd;
    char *path, *temp;
    QemuMutex lock;
    GArray *entries;
    GByteArray *bytes;
    uint32_t offsets[MAX_HELPERS];
    Trailer trailer;
} writer;

extern const char __executable_start[], _etext[];
bool tcg_cache_enabled;
bool tcg_cache_recording;
__thread bool tcg_cache_collect;
void (*tcg_cache_cpu_key)(CPUState *cpu, GChecksum *key);
const void *tcg_cache_return;
static uint64_t generated, cpu_ns;
static unsigned cpu_generation;

static bool digest(const void *p, size_t len, uint8_t out[DIGEST])
{
    size_t size = DIGEST;

    return !qcrypto_hash_bytes(QCRYPTO_HASH_ALGO_SHA256, p, len,
                               &out, &size, NULL);
}

static bool cache_key(uint8_t key[DIGEST])
{
    static const char * const options[] = {
        "VPHONE_LOOKUP_STATS", "VPHONE_RET_PREFETCH", "VPHONE_XPAGE_LINKS",
        "VPHONE_XPAGE_REFILL", "VPHONE_INLINE_LOOKUP", "VPHONE_RAS",
        "VPHONE_RAS_STATS", "VPHONE_IBC", "VPHONE_IBC_STATS",
        "VPHONE_LONG_TB", "VPHONE_LONG_TB_FOLLOW", "VPHONE_FENCE",
        "VPHONE_INSN_STATS", "VPHONE_MARK", "VPHONE_FAST_CNT",
        "VPHONE_INLINE_ZVA", "VPHONE_NATIVE_FP", "VPHONE_SYSREG_STATS",
        "SINAPIS_TCG_ADDSUB_CV", "SINAPIS_TCG_ADCS_CV",
        "FASTQVM_A64_NZCV_FUSION", "FASTQVM_A64_IR_OPT",
    };
    g_autoptr(GMappedFile) exe = g_mapped_file_new("/proc/self/exe", false, NULL);
    g_autoptr(GChecksum) sum = g_checksum_new(G_CHECKSUM_SHA256);
    uint32_t config[] = { cpuinfo, TARGET_PAGE_BITS, sizeof(TranslationBlock) };
    size_t length = DIGEST;
    CPUState *cpu;

    if (!tcg_cache_cpu_key || tcg_splitwx_diff || !exe ||
        !digest(g_mapped_file_get_contents(exe), g_mapped_file_get_length(exe),
                key)) {
        return false;
    }
    g_checksum_update(sum, key, DIGEST);
    g_checksum_update(sum, (const guchar *)config, sizeof(config));
    CPU_FOREACH(cpu) {
        const char *name = object_get_typename(OBJECT(cpu));

        g_checksum_update(sum, (const guchar *)name, strlen(name) + 1);
        tcg_cache_cpu_key(cpu, sum);
    }
    for (int i = 0; i < ARRAY_SIZE(options); i++) {
        const char *value = getenv(options[i]);
        uint8_t present = value != NULL;

        g_checksum_update(sum, &present, 1);
        if (value) {
            g_checksum_update(sum, (const guchar *)value, strlen(value) + 1);
        }
    }
    g_checksum_get_digest(sum, key, &length);
    cpu_generation = cpu_list_generation_id_get();
    return true;
}

void tcg_cache_begin(uint64_t pc)
{
    block.pc = pc;
    block.count = block.nfix = 0;
    tcg_cache_collect = true;
}

void tcg_cache_insn(uint64_t pc, uint32_t insn)
{
    if (pc != block.pc + 4 * block.count || block.count == TCG_MAX_INSNS ||
        (insn & 0xfe000000) == 0xd4000000 ||
        (insn & 0x9e00fc00) == 0x1400) {
        tcg_cache_collect = false;
        return;
    }
    block.words[block.count++] = insn;
}

static void add_fixup(Fixup f)
{
    if (block.nfix == MAX_FIXUPS) {
        tcg_cache_collect = false;
    } else {
        block.fix[block.nfix++] = f;
    }
}

void tcg_cache_branch(size_t offset, const void *target, bool call)
{
    uintptr_t token = 0;

    if (target == tcg_cache_return) {
        token = 1;
    } else if (target != tcg_code_gen_epilogue) {
        token = (uintptr_t)target - (uintptr_t)__executable_start;
        if (token < 2 || token > UINT32_MAX ||
            token >= (uintptr_t)_etext - (uintptr_t)__executable_start) {
            tcg_cache_collect = false;
            return;
        }
    }
    add_fixup((Fixup){ call ? FIX_CALL : FIX_JMP, offset, token });
}

void tcg_cache_exit(size_t offset, unsigned index)
{
    add_fixup((Fixup){ FIX_EXIT, offset, index });
}

static bool relocate(uint8_t *code, Entry *e)
{
    Trailer *t = &writer.trailer;
    intptr_t tb = -(intptr_t)(TABLE_SIZE + (t->count + 1) * TB_STRIDE);

    for (unsigned i = 0; i < block.nfix; i++) {
        const Fixup *f = &block.fix[i];
        uint8_t *p = code + f->offset;
        intptr_t end = e->code + f->offset;

        if (f->kind == FIX_EXIT) {
            if (f->offset + 10 > e->length || p[0] != 0x48 || p[1] != 0xb8) {
                return false;
            }
            memcpy(p, "\x48\x8d\x05", 3);
            stl_le_p(p + 3, tb + f->target - end - 7);
            memcpy(p + 7, "\x0f\x1f\x00", 3);
        } else {
            unsigned slot = 0;

            if (f->offset + 13 > e->length || p[0] != 0x49 || p[1] != 0xbb ||
                p[10] != 0x41 || p[11] != 0xff ||
                p[12] != (f->kind == FIX_CALL ? 0xd3 : 0xe3)) {
                return false;
            }
            while (slot < t->helpers && writer.offsets[slot] != f->target) {
                slot++;
            }
            if (slot == MAX_HELPERS) {
                return false;
            }
            if (slot == t->helpers) {
                writer.offsets[t->helpers++] = f->target;
            }
            memcpy(p, "\x0f\x1f\x80\x00\x00\x00\x00\xff", 8);
            p[8] = f->kind == FIX_CALL ? 0x15 : 0x25;
            stl_le_p(p + 9, slot * 8 - TABLE_SIZE - end - 13);
        }
    }
    return true;
}

static bool append(const void *data, size_t length)
{
    return qemu_write_full(writer.fd, data, length) == length;
}

void tcg_cache_save(TranslationBlock *tb, size_t search)
{
    Trailer *t = &writer.trailer;
    unsigned total = tb->tc.size + search;
    size_t pad;
    g_autofree uint8_t *copy = NULL;
    Entry e = { 0 };

    if (!tcg_cache_collect || !block.count || tb->icount != block.count ||
        tb->size != block.count * 4 || search > UINT16_MAX ||
        tb_page_addr0(tb) == -1 || tb_page_addr1(tb) != -1 ||
        (tb->cflags & ~(CF_PARALLEL | CF_CLUSTER_MASK)) != CF_PCREL ||
        cpu_generation != cpu_list_generation_id_get()) {
        return;
    }
    QEMU_LOCK_GUARD(&writer.lock);
    if (writer.fd < 0 ||
        TABLE_SIZE + (t->count + 1) * TB_STRIDE + t->code_size +
        total + 64 > INT32_MAX) {
        return;
    }
    pad = ((uintptr_t)tb->tc.ptr - t->code_size) & 63;
    e.phys = tb_page_addr0(tb);
    e.cs_base = tb->cs_base;
    e.flags = tb->flags;
    e.cflags = tb->cflags;
    e.code = t->code_size + pad;
    e.guest = writer.bytes->len;
    e.size = tb->size;
    e.icount = tb->icount;
    e.length = tb->tc.size;
    e.search = search;
    copy = g_malloc0(pad + total);
    memcpy(copy + pad, tb->tc.ptr, total);
    if (!relocate(copy + pad, &e)) {
        return;
    }
    for (int n = 0; n < TB_JMP_SLOTS; n++) {
        unsigned off = tb->jmp_insn_offset[n] - 1;
        intptr_t slot = -(intptr_t)(TABLE_SIZE + (t->count + 1) * TB_STRIDE)
                        + offsetof(TranslationBlock, jmp_target_addr[n]);

        e.reset[n] = tb->jmp_reset_offset[n];
        if (e.reset[n] != TB_JMP_OFFSET_INVALID) {
            if (off >= e.length || off + 6 > e.reset[n] ||
                copy[pad + off] != 0xe9) {
                return;
            }
            memcpy(copy + pad + off, "\xff\x25", 2);
            stl_le_p(copy + pad + off + 2, slot - e.code - off - 6);
        }
    }
    if (!append(copy, total + pad)) {
        close(writer.fd);
        writer.fd = -1;
        return;
    }
    g_array_append_val(writer.entries, e);
    g_byte_array_append(writer.bytes, (uint8_t *)block.words, e.size);
    t->code_size += total + pad;
    t->count++;
}

static bool publish(void)
{
    Trailer *t = &writer.trailer;
    static const uint8_t zero[4096];
    size_t next = ROUND_UP(t->code_size, 4096);
    g_autoptr(GMappedFile) file = NULL;
    uint8_t hash[DIGEST];

    t->guest_size = writer.bytes->len;
    if (writer.fd < 0 || !t->count ||
        !append(zero, next - t->code_size) ||
        !append(writer.entries->data, t->count * sizeof(Entry)) ||
        !append(writer.bytes->data, t->guest_size) ||
        !append(writer.offsets, t->helpers * sizeof(uint32_t)) ||
        !append(t, sizeof(*t))) {
        return false;
    }
    file = g_mapped_file_new_from_fd(writer.fd, false, NULL);
    return file && digest(g_mapped_file_get_contents(file),
                          g_mapped_file_get_length(file), hash) &&
           append(hash, sizeof(hash)) && fdatasync(writer.fd) == 0 &&
           link(writer.temp, writer.path) == 0;
}

void tcg_cache_account(uint64_t start)
{
    qatomic_add(&cpu_ns, tcg_cache_time() - start);
    qatomic_inc(&generated);
}

static void cache_finish(void)
{
    if (tcg_cache_recording) {
        QEMU_LOCK_GUARD(&writer.lock);
        if (!publish()) {
            warn_report("TCG_A64_CACHE: cannot publish %s", writer.path);
        }
        unlink(writer.temp);
        if (writer.fd >= 0) {
            close(writer.fd);
            writer.fd = -1;
        }
    }
    info_report("TCG_A64_CACHE generated=%" PRIu64 " cpu_ns=%" PRIu64
                " saved=%u helpers=%u", generated, cpu_ns,
                writer.trailer.count, writer.trailer.helpers);
}

void tcg_cache_start(void)
{
    const char *option = getenv("TCG_A64_CACHE");

    if (tcg_cache_enabled || !option || !option[0]) {
        return;
    }
    tcg_cache_enabled = true;
    atexit(cache_finish);
    if (!strcmp(option, "stats")) {
        return;
    }
    if (g_str_has_prefix(option, "record:/") && cache_key(writer.trailer.key)) {
        writer.path = g_strdup(option + strlen("record:"));
        writer.temp = g_strconcat(writer.path, ".XXXXXX", NULL);
        writer.fd = g_mkstemp_full(writer.temp, O_CLOEXEC | O_RDWR, 0600);
        if (writer.fd >= 0) {
            qemu_mutex_init(&writer.lock);
            writer.entries = g_array_new(false, false, sizeof(Entry));
            writer.bytes = g_byte_array_new();
            tcg_cache_recording = true;
            return;
        }
    }
    warn_report("TCG_A64_CACHE: cannot start recording");
}
#endif
