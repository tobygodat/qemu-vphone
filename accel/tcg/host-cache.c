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
#include "qemu/xxhash.h"

enum { MAX_HELPERS = 8192, MAX_FIXUPS = 128, DIGEST = 32 };
#define TABLE_SIZE (MAX_HELPERS * sizeof(void *))
#define LINK_SIZE (32u << 20)
#define DATA_SIZE (LINK_SIZE + TABLE_SIZE)
#define HUGE_SIZE (2u << 20)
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
    GHashTable *ids;
    GByteArray *bytes;
    uint32_t offsets[MAX_HELPERS];
    Trailer trailer;
} writer;

static struct {
    const uint8_t *guest;
    const Entry *entries;
    uint32_t *index, mask, count, helpers;
} reader;

extern const char __executable_start[], _etext[];
bool tcg_cache_enabled;
bool tcg_cache_recording;
__thread bool tcg_cache_collect;
void (*tcg_cache_cpu_key)(CPUState *cpu, GChecksum *key);
const void *tcg_cache_return;
const uint8_t *tcg_cache_base;
size_t tcg_cache_size;
static uint64_t generated, generation_ns, hits, mismatch;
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
        "VPHONE_FAST_F32",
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

void tcg_cache_pool(TranslationBlock *tb, size_t offset)
{
    for (unsigned i = 0; i < block.nfix; i++) {
        if (block.fix[i].kind != FIX_EXIT && block.fix[i].offset + 2 == offset) {
            return;
        }
    }
    for (int n = 0; n < TB_JMP_SLOTS; n++) {
        if (tb->jmp_insn_offset[n] != TB_JMP_OFFSET_INVALID &&
            tb->jmp_insn_offset[n] + 6 == offset) {
            return;
        }
    }
    tcg_cache_collect = false;
}

static bool relocate(uint8_t *code, Entry *e)
{
    Trailer *t = &writer.trailer;
    intptr_t tb = -(intptr_t)(DATA_SIZE + (t->count + 1) * TB_STRIDE);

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

            if (f->offset + 6 > e->length || p[0] != 0xff ||
                p[1] != (f->kind == FIX_CALL ? 0x15 : 0x25)) {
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
            stl_le_p(p + 2, slot * 8 - TABLE_SIZE - end - 6);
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
    unsigned length = tcg_ctx->data_gen_ptr ?
                      (void *)tcg_ctx->data_gen_ptr - tb->tc.ptr : tb->tc.size;
    size_t pad, count, extent, prefix, guest_size;
    g_autofree uint8_t *copy = NULL;
    Entry e = { 0 };

    if (!tcg_cache_collect || !block.count || tb->icount != block.count ||
        tb->size != block.count * 4 || !search || search > UINT16_MAX ||
        !length || length > UINT16_MAX ||
        tb_page_addr0(tb) == -1 || tb_page_addr1(tb) != -1 ||
        (tb->cflags & ~(CF_PARALLEL | CF_CLUSTER_MASK)) != CF_PCREL ||
        cpu_generation != cpu_list_generation_id_get()) {
        return;
    }
    QEMU_LOCK_GUARD(&writer.lock);
    count = t->count + 1;
    pad = -t->code_size & 15;
    extent = ROUND_UP(t->code_size + pad + length, 4096);
    prefix = ROUND_UP(DATA_SIZE + count * TB_STRIDE, 4096);
    guest_size = ROUND_UP(writer.bytes->len + tb->size + search, 4);
    if (writer.fd < 0 || count * TB_JMP_SLOTS > LINK_SIZE ||
        prefix + extent > INT32_MAX ||
        extent + count * sizeof(Entry) + guest_size + TABLE_SIZE +
        sizeof(*t) + DIGEST > INT32_MAX) {
        return;
    }
    e.phys = tb_page_addr0(tb);
    e.cs_base = tb->cs_base;
    e.flags = tb->flags;
    e.cflags = tb->cflags;
    e.code = t->code_size + pad;
    e.guest = writer.bytes->len;
    e.size = tb->size;
    e.icount = tb->icount;
    e.length = length;
    e.search = search;
    copy = g_malloc0(pad + length);
    memcpy(copy + pad, tb->tc.ptr, length);
    if (!relocate(copy + pad, &e)) {
        return;
    }
    for (int n = 0; n < TB_JMP_SLOTS; n++) {
        unsigned off = tb->jmp_insn_offset[n] - 1;
        intptr_t slot = -(intptr_t)(DATA_SIZE + (t->count + 1) * TB_STRIDE)
                        + offsetof(TranslationBlock, jmp_target_addr[n]);
        intptr_t flag = -(intptr_t)(TABLE_SIZE + (t->count + 1) * TB_JMP_SLOTS)
                        + n;

        e.reset[n] = tb->jmp_reset_offset[n];
        if (e.reset[n] != TB_JMP_OFFSET_INVALID) {
            uint8_t *p;

            if (off >= e.length || off + 20 != e.reset[n] ||
                copy[pad + off] != 0xe9) {
                return;
            }
            p = copy + pad + off;
            memcpy(p, "\x80\x3d", 2);
            stl_le_p(p + 2, flag - e.code - off - 7);
            memcpy(p + 6, "\x00\x74\x05\xe9", 4);
            stl_le_p(p + 10, 0);
            memcpy(p + 14, "\xff\x25", 2);
            stl_le_p(p + 16, slot - e.code - off - 20);
        }
    }
    if (!append(copy, length + pad)) {
        close(writer.fd);
        writer.fd = -1;
        return;
    }
    g_array_append_val(writer.entries, e);
    g_byte_array_append(writer.bytes, (uint8_t *)block.words, e.size);
    g_byte_array_append(writer.bytes, tb->tc.ptr + tb->tc.size, search);
    t->code_size += length + pad;
    t->count++;
    g_hash_table_insert(writer.ids, tb, GUINT_TO_POINTER(t->count));
}

void tcg_cache_train(TranslationBlock *from, int n, TranslationBlock *to)
{
    unsigned src, dst;

    QEMU_LOCK_GUARD(&writer.lock);
    src = GPOINTER_TO_UINT(g_hash_table_lookup(writer.ids, from));
    dst = GPOINTER_TO_UINT(g_hash_table_lookup(writer.ids, to));
    if (src && dst && writer.fd >= 0) {
        Entry *e = &g_array_index(writer.entries, Entry, src - 1);
        Entry *d = &g_array_index(writer.entries, Entry, dst - 1);
        int64_t end = e->code + e->reset[n];
        int32_t disp = d->code - (end - 6);

        if (e->reset[n] != TB_JMP_OFFSET_INVALID &&
            pwrite(writer.fd, &disp, 4, end - 10) != 4) {
            close(writer.fd);
            writer.fd = -1;
        }
    }
}

void tcg_cache_link(TranslationBlock *tb, int n, uintptr_t addr)
{
    const uint8_t *p = tb->tc.ptr + tb->jmp_reset_offset[n] - 20;
    uint8_t *flag = (uint8_t *)p + 7 + (int32_t)ldl_le_p(p + 2);
    uintptr_t predicted = (uintptr_t)p + 14 + (int32_t)ldl_le_p(p + 10);

    qatomic_set(&tb->jmp_target_addr[n], addr);
    qatomic_set(flag, addr == predicted);
}

static bool publish(void)
{
    Trailer *t = &writer.trailer;
    static const uint8_t zero[4096];
    size_t next = ROUND_UP(t->code_size, 4096);
    g_autoptr(GMappedFile) file = NULL;
    uint8_t hash[DIGEST];

    unsigned pad = -writer.bytes->len & 3;
    g_byte_array_append(writer.bytes, zero, pad);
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

static uint32_t entry_hash(uint64_t phys, uint64_t cs_base,
                           uint32_t flags, uint32_t cflags)
{
    return qemu_xxhash8(phys, 0, cs_base, flags, cflags);
}

static bool valid_entry(const Entry *e, const Trailer *t, size_t floor)
{
    if (!e->icount || e->icount > TCG_MAX_INSNS || e->size != 4 * e->icount ||
        (e->phys & 3) || (e->phys & ~TARGET_PAGE_MASK) + e->size > TARGET_PAGE_SIZE ||
        (e->cflags & ~(CF_PARALLEL | CF_CLUSTER_MASK)) != CF_PCREL ||
        !e->length || !e->search || e->code < floor ||
        (size_t)e->code + e->length > t->code_size ||
        (size_t)e->guest + e->size + e->search > t->guest_size) {
        return false;
    }
    for (int n = 0; n < TB_JMP_SLOTS; n++) {
        if (e->reset[n] != TB_JMP_OFFSET_INVALID &&
            (e->reset[n] < 20 || e->reset[n] >= e->length)) {
            return false;
        }
    }
    return true;
}

static bool prepare_code(void *base, size_t extent)
{
    if (mprotect(base, extent, PROT_READ | PROT_EXEC)) {
        return false;
    }
    if (extent < HUGE_SIZE) {
        return true;
    }
#ifdef MADV_COLLAPSE
    madvise(base, extent, MADV_HUGEPAGE);
    if (!madvise(base, QEMU_ALIGN_DOWN(extent, HUGE_SIZE), MADV_COLLAPSE)) {
        return true;
    }
#endif
    warn_report("TCG_A64_CACHE: huge pages unavailable for large code mapping");
    return false;
}

static bool load_cache(int fd)
{
    Trailer t;
    struct stat st;
    uint8_t key[DIGEST], hash[DIGEST];
    size_t extent, prefix, size, floor = 0;
    uint8_t *area, *base;
    const Entry *entries;
    const uint8_t *guest;
    const uint32_t *offsets;
    const void **slots;
    g_autofree uint32_t *index = NULL;
    uint32_t mask;

    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 077) || st.st_size < sizeof(t) + DIGEST ||
        st.st_size > INT32_MAX || !cache_key(key)) {
        return false;
    }
    size = st.st_size;
    if (pread(fd, &t, sizeof(t), size - sizeof(t) - DIGEST) != sizeof(t) ||
        memcmp(t.key, key, sizeof(key)) || !t.count || t.helpers > MAX_HELPERS ||
        !t.code_size || t.code_size > INT32_MAX || t.guest_size % 4) {
        return false;
    }
    extent = ROUND_UP((size_t)t.code_size, 4096);
    prefix = ROUND_UP(DATA_SIZE + t.count * TB_STRIDE, 4096);
    if ((size_t)t.count * TB_JMP_SLOTS > LINK_SIZE ||
        prefix + extent > INT32_MAX ||
        extent + t.count * sizeof(Entry) + t.guest_size +
        t.helpers * sizeof(uint32_t) + sizeof(t) + DIGEST != size) {
        return false;
    }
    area = mmap(NULL, prefix + size + HUGE_SIZE, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (area == MAP_FAILED) {
        return false;
    }
    base = QEMU_ALIGN_PTR_UP(area + prefix, HUGE_SIZE);
    madvise(area, base - area, MADV_HUGEPAGE);
    if (mmap(base, size, PROT_READ, MAP_PRIVATE | MAP_FIXED, fd, 0) != base ||
        !digest(base, size - DIGEST, hash) ||
        memcmp(hash, base + size - DIGEST, DIGEST) ||
        memcmp(&t, base + size - DIGEST - sizeof(t), sizeof(t))) {
        goto fail;
    }
    entries = (const Entry *)(base + extent);
    guest = (const uint8_t *)(entries + t.count);
    offsets = (const uint32_t *)(guest + t.guest_size);
    slots = (const void **)(base - TABLE_SIZE);
    for (unsigned i = 0; i < t.helpers; i++) {
        uint32_t off = offsets[i];

        if (off >= (uintptr_t)_etext - (uintptr_t)__executable_start) {
            goto fail;
        }
        slots[i] = off == 0 ? tcg_code_gen_epilogue :
                   off == 1 ? tcg_cache_return : __executable_start + off;
    }
    mask = pow2ceil(t.count * 2) - 1;
    index = g_try_new0(uint32_t, mask + 1);
    if (!index) {
        goto fail;
    }
    for (unsigned i = 0; i < t.count; i++) {
        const Entry *e = entries + i;
        uint32_t j = entry_hash(e->phys, e->cs_base, e->flags, e->cflags);

        if (!valid_entry(e, &t, floor)) {
            goto fail;
        }
        floor = e->code + e->length;
        for (unsigned probe = 0; probe < 16; probe++, j++) {
            if (!index[j & mask]) {
                index[j & mask] = i + 1;
                break;
            }
        }
    }
    if (!prepare_code(base, extent) ||
        mprotect(slots, TABLE_SIZE, PROT_READ)) {
        goto fail;
    }
    tcg_cache_base = base;
    tcg_cache_size = t.code_size;
    reader.guest = guest;
    reader.entries = entries;
    reader.index = g_steal_pointer(&index);
    reader.mask = mask;
    reader.count = t.count;
    reader.helpers = t.helpers;
    return true;

 fail:
    munmap(area, prefix + size + HUGE_SIZE);
    return false;
}

void tcg_cache_reset(void)
{
    if (tcg_cache_base) {
        size_t bytes = LINK_SIZE + ROUND_UP(reader.count * TB_STRIDE, 4096);
        void *end = (void *)tcg_cache_base - TABLE_SIZE;

        if (madvise(end - bytes, bytes, MADV_DONTNEED)) {
            memset(end - bytes, 0, bytes);
        }
    }
    if (tcg_cache_recording) {
        g_hash_table_remove_all(writer.ids);
    }
}

static bool guest_matches(const Entry *e, const uint32_t *guest)
{
    const uint8_t *saved = reader.guest + e->guest;

    for (int i = 0; i < e->icount; i++) {
        if (qatomic_read(guest + i) != ldl_le_p(saved + 4 * i)) {
            return false;
        }
    }
    return true;
}

TranslationBlock *tcg_cache_lookup(TranslationBlock *key, const void *guest)
{
    uint64_t phys = tb_page_addr0(key);
    uint32_t i = entry_hash(phys, key->cs_base, key->flags, key->cflags);
    uint32_t id;

    if (!guest || cpu_generation != cpu_list_generation_id_get()) {
        return NULL;
    }
    for (unsigned probe = 0; probe < 16 && (id = reader.index[i++ & reader.mask]);
         probe++) {
        const Entry *e = reader.entries + id - 1;
        TranslationBlock *tb;

        if (e->phys != phys || e->cs_base != key->cs_base ||
            e->flags != key->flags || e->cflags != key->cflags) {
            continue;
        }
        if (!guest_matches(e, guest)) {
            qatomic_inc(&mismatch);
            continue;
        }
        tb = (void *)tcg_cache_base - DATA_SIZE - id * TB_STRIDE;
        if (qatomic_cmpxchg(&tb->tc.ptr, NULL, tcg_cache_base + e->code)) {
            continue;
        }
        tb->tc.size = e->length;
        tb->size = e->size;
        tb->icount = e->icount;
        tb->cs_base = e->cs_base;
        tb->flags = e->flags;
        tb->cflags = e->cflags;
        tb_set_page_addr0(tb, phys);
        tb_set_page_addr1(tb, -1);
        memcpy(tb->jmp_reset_offset, e->reset, sizeof(e->reset));
        memset(tb->jmp_insn_offset, 0xff, sizeof(tb->jmp_insn_offset));
        qatomic_inc(&hits);
        return tb;
    }
    return NULL;
}

const uint8_t *tcg_cache_unwind(const TranslationBlock *tb)
{
    size_t id = (tcg_cache_base - DATA_SIZE - (const uint8_t *)tb) / TB_STRIDE;
    const Entry *e = reader.entries + id - 1;

    return reader.guest + e->guest + e->size;
}

void tcg_cache_account(uint64_t start)
{
    qatomic_add(&generation_ns, tcg_cache_time() - start);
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
    info_report("TCG_A64_CACHE generated=%" PRIu64 " generation_ns=%" PRIu64
                " hits=%" PRIu64 " mismatch=%" PRIu64 " saved=%u helpers=%u",
                generated, generation_ns, hits, mismatch,
                writer.trailer.count, writer.trailer.helpers + reader.helpers);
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
    if (g_str_has_prefix(option, "read:/")) {
        int fd = open(option + strlen("read:"),
                      O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0 || !load_cache(fd)) {
            warn_report("TCG_A64_CACHE: cache rejected; using normal TCG");
        }
        if (fd >= 0) {
            close(fd);
        }
        return;
    }
    if (g_str_has_prefix(option, "record:/") && cache_key(writer.trailer.key)) {
        writer.path = g_strdup(option + strlen("record:"));
        writer.temp = g_strconcat(writer.path, ".XXXXXX", NULL);
        writer.fd = g_mkstemp_full(writer.temp, O_CLOEXEC | O_RDWR, 0600);
        if (writer.fd >= 0) {
            qemu_mutex_init(&writer.lock);
            writer.ids = g_hash_table_new(g_direct_hash, g_direct_equal);
            writer.entries = g_array_new(false, false, sizeof(Entry));
            writer.bytes = g_byte_array_new();
            tcg_cache_recording = true;
            return;
        }
    }
    warn_report("TCG_A64_CACHE: cannot start recording");
}
#endif
