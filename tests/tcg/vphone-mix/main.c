typedef unsigned long u64;
typedef unsigned int u32;

#define VA 0x80000000ul
#define CONFLICT (16ul << 20)
#define PAGE 4096
#define ALIGNED __attribute__((aligned(PAGE)))
#define NOINLINE __attribute__((noinline))
#define MEM ((1ul << 10) | (3ul << 8) | (1ul << 2))
#define LEAF (MEM | (1ul << 11) | 3)

static u64 root[2][512] ALIGNED, middle[2][512] ALIGNED;
static volatile u64 leaf[2][512] ALIGNED;
static u64 alias[512] ALIGNED;
static u64 pages[2][64][512] ALIGNED;
static volatile u64 counter;
static volatile u32 *const uart = (void *)0x09000000ul;

static void print(const char *s)
{
    while (*s) {
        *uart = *s++;
    }
}

static void hex(u64 value)
{
    for (int n = 60; n >= 0; n -= 4) {
        *uart = "0123456789abcdef"[(value >> n) & 15];
    }
}

void fatal_exception(u64 vec, u64 esr, u64 elr, u64 far)
{
    print("exception ");
    hex(esr);
    hex(elr);
    hex(far);
    print("\n");
}

static u64 ticks(void)
{
    u64 t;
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(t) :: "memory");
    return t;
}

static void report(const char *phase, u64 start, u64 sum)
{
    u64 elapsed = ticks() - start;
    print(phase);
    print(" ");
    hex(elapsed);
    print(" ");
    hex(sum);
    print("\n");
}

static void select_root(unsigned t)
{
    u64 value = (u64)root[t] | ((u64)(t + 1) << 48);
    asm volatile("msr ttbr0_el1, %0; isb" :: "r"(value) : "memory");
}

static void setup(void)
{
    u64 control;
    for (unsigned t = 0; t < 2; ++t) {
        root[t][0] = (1ul << 10) | 1;
        root[t][1] = 0x40000000ul | MEM | 1;
        root[t][2] = (u64)middle[t] | 3;
        middle[t][0] = (u64)leaf[t] | 3;
        middle[t][CONFLICT >> 21] = (u64)alias | 3;
        for (unsigned p = 0; p < 64; p++) {
            pages[t][p][0] = SEED + p + 64 * t;
            leaf[t][p] = (u64)pages[t][p] | LEAF;
            alias[p] = (u64)pages[0][p] | LEAF;
        }
    }
    u64 tcr = 25ul | (1ul << 8) | (1ul << 10) | (3ul << 12) |
              (1ul << 23) | (2ul << 32) | (1ul << 36);
    asm volatile("dsb ish; msr mair_el1, %0; msr tcr_el1, %1"
                 :: "r"(0xff00ul), "r"(tcr) : "memory");
    select_root(0);
    asm volatile("tlbi vmalle1; dsb ish; isb; mrs %0, sctlr_el1"
                 : "=r"(control) :: "memory");
    control |= (3ul << 30) | (1 << 12) | 5;
    asm volatile("msr sctlr_el1, %0; isb" :: "r"(control) : "memory");
}

static NOINLINE u64 plus1(u64 v) { return v + 1; }
static NOINLINE u64 plus3(u64 v) { return v + 3; }

static u64 (*volatile calls[])(u64) = {plus1, plus3};
extern u64 pac_call(u64 (*fn)(void));
extern u64 pac_leaf(void);

static NOINLINE u64 branches(void)
{
    u64 sum = SEED;
    for (unsigned i = 0; i < BRANCH; i++) {
        sum = calls[((i + SEED) >> 4) & 1](sum);
    }
    return sum;
}

static NOINLINE u64 authenticated(void)
{
    u64 sum = SEED;
    u64 changed = 0;
    for (u64 i = 1; i <= 4; i++) {
        u64 ptr = (u64)pac_leaf;
        asm volatile("pacia %0, %1" : "+r"(ptr) : "r"(i));
        changed |= ptr ^ (u64)pac_leaf;
        asm volatile("autia %0, %1" : "+r"(ptr) : "r"(i));
        if (ptr != (u64)pac_leaf) {
            return ~0ul;
        }
    }
    if (!changed) {
        return ~0ul;
    }
    for (unsigned i = 0; i < PAC; i++) {
        sum += pac_call(pac_leaf);
    }
    return sum;
}

static NOINLINE u64 atomics(void)
{
    u64 sum = 0;
    counter = SEED;
    for (unsigned i = 0; i < ATOMIC; i++) {
        u64 before, expected, next;
        asm volatile("ldaddal %x2, %x0, %1"
                     : "=r"(before), "+Q"(counter) : "r"(1ul) : "memory");
        expected = before + (i & 1);
        next = before + 3;
        asm volatile("casal %x0, %x2, %1"
                     : "+&r"(expected), "+Q"(counter) : "r"(next) : "memory");
        sum += before + expected;
    }
    return sum + counter;
}

static u64 load(u64 base, unsigned p)
{
    return *(volatile u64 *)(base + PAGE * p);
}

static NOINLINE u64 switches(void)
{
    u64 sum = 0;
    for (unsigned i = 0; i < ASID; ++i) {
        unsigned p = (i + SEED) & 63;
        select_root(i & 1);
        u64 sample = load(VA, p);
        if (sample != SEED + p + 64 * (i & 1)) {
            return ~0ul;
        }
        sum += sample;
    }
    select_root(0);
    return sum;
}

static NOINLINE u64 ranges(void)
{
    u64 sum = 0;
    for (unsigned i = 0; i < RANGE; ++i) {
        unsigned p = (i + SEED) % WIDTH;
        unsigned old = (i / WIDTH) & 1;
        u64 operand = (1ul << 48) | (1ul << 46) |
                      ((WIDTH / 2ul - 1) << 39) | (VA >> 12);
        u64 before = load(VA, p);
        u64 other = load(VA + CONFLICT, p);
        leaf[0][p] = 0;
        asm volatile("dsb ishst; tlbi rvae1, %0; dsb ish; isb"
                     :: "r"(operand) : "memory");
        leaf[0][p] = (u64)pages[1 - old][p] | LEAF;
        asm volatile("dsb ishst; isb" ::: "memory");
        u64 after = load(VA, p);
        if (other != SEED + p || before != other + 64 * old ||
            after != other + 64 * (1 - old)) {
            return ~0ul;
        }
        sum += before + other + after;
    }
    return sum;
}

void main(void)
{
    u64 freq, start;
    uart[0x30 / 4] = 0x301;
    setup();
    asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    print("freq ");
    hex(freq);
    print("\n");
    start = ticks();
    report("branch", start, branches());
    start = ticks();
    report("pac", start, authenticated());
    start = ticks();
    report("atomic", start, atomics());
    start = ticks();
    report("asid", start, switches());
    start = ticks();
    report("range", start, ranges());
    print("done\n");
}
