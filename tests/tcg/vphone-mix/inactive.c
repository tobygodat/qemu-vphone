typedef unsigned long u64;
typedef unsigned int u32;

#define PAGE 4096
#define ALIGNED __attribute__((aligned(PAGE)))
#define RAM ((1ul << 10) | (3ul << 8) | (1ul << 2))
#define LEAF (RAM | (1ul << 11) | 3)
#define VA 0x80000000ul
#define ROUNDS 4096

static u64 root[3][512] ALIGNED, middle[3][512] ALIGNED;
static volatile u64 leaf[3][512] ALIGNED;
static u64 pages[4][512] ALIGNED;
static u32 code[1024] ALIGNED;
static u64 stack[2048] __attribute__((aligned(16)));
static volatile u32 *const uart = (void *)0x09000000ul;
static u64 command, ack, failures;
extern void sec_entry(void);
extern u64 psci_call(u64, u64, u64, u64);

static void print(const char *s)
{
    while (*s) {
        *uart = *s++;
    }
}

void fatal_exception(u64 vec, u64 esr, u64 elr, u64 far)
{
    print("exception\n");
}

static void select_root(unsigned n)
{
    u64 ttbr = (u64)root[n] | ((u64)(1 + 256 * n) << 48);

    asm volatile("msr ttbr0_el1, %0; isb" :: "r"(ttbr) : "memory");
}

static void start(void)
{
    u64 tcr = 25ul | (1ul << 8) | (1ul << 10) | (3ul << 12) |
              (1ul << 23) | (2ul << 32) | (1ul << 36);
    u64 control;

    asm volatile("dsb ish; msr mair_el1, %2; msr tcr_el1, %1;"
                 "tlbi vmalle1; dsb ish; isb; mrs %0, sctlr_el1"
                 : "=r"(control) : "r"(tcr), "r"(0xff00ul) : "memory");
    select_root(1);
    control |= (1 << 12) | 5;
    asm volatile("msr sctlr_el1, %0; isb" :: "r"(control) : "memory");
}

static u64 sample(unsigned index, u64 value)
{
    select_root(index);
    return *(volatile u64 *)VA != value;
}

static u64 park(unsigned n)
{
    u64 bad = sample(0, n & 1);
    if (n % 5 == 0) {
        bad += sample(2, 3);
        bad += sample(0, n & 1);
    }
    return bad + sample(1, 2);
}

static u64 patch_code(void)
{
    volatile u32 *alias = (void *)(VA + PAGE);
    u32 (*run)(void) = (void *)code;
    u64 bad = 0;

    for (u32 i = 1; i <= 64; i++) {
        select_root(0);
        alias[0] = 0x52800000 | (i << 5);
        alias[1] = 0xd65f03c0;
        asm volatile("dc cvau, %0; dsb ish; ic ivau, %1; dsb ish; isb"
                     :: "r"(alias), "r"(code) : "memory");
        select_root(1);
        bad += run() != i;
    }
    return bad;
}

void secondary_main(void)
{
    start();
    for (unsigned i = 0; i <= ROUNDS; i++) {
        while (__atomic_load_n(&command, __ATOMIC_ACQUIRE) != i + 1) {
        }
        failures += park(i);
        __atomic_store_n(&ack, i + 1, __ATOMIC_RELEASE);
    }
}

int main(void)
{
    u64 bad = 0;
    u64 op = (1ul << 48) | (VA >> 12);
    u64 range = op | (1ul << 46);

    uart[0x30 / 4] = 0x301;
    for (unsigned i = 0; i < 4; i++) {
        pages[i][0] = i;
    }
    for (unsigned i = 0; i < 3; i++) {
        root[i][0] = (1ul << 10) | 1;
        root[i][1] = 0x40000000ul | RAM | 1;
        root[i][2] = (u64)middle[i] | 3;
        middle[i][0] = (u64)leaf[i] | 3;
        leaf[i][0] = (u64)pages[i ? i + 1 : 0] | LEAF;
    }
    leaf[0][1] = (u64)code | LEAF;
    start();
    bad += patch_code();
    if (psci_call(0xc4000003, 1, (u64)sec_entry, (u64)(stack + 2048))) {
        print("CPU_ON failed\n");
        return 1;
    }
    for (unsigned i = 0; i <= ROUNDS; i++) {
        __atomic_store_n(&command, i + 1, __ATOMIC_RELEASE);
        bad += park(i);
        while (__atomic_load_n(&ack, __ATOMIC_ACQUIRE) != i + 1) {
        }
        if (i == ROUNDS) {
            break;
        }
        leaf[0][0] = 0;
        asm volatile("dsb ishst" ::: "memory");
        switch (i % 3) {
        case 0:
            asm volatile("tlbi vae1is, %0" :: "r"(op) : "memory");
            break;
        case 1:
            asm volatile("tlbi rvae1is, %0" :: "r"(range) : "memory");
            break;
        case 2:
            asm volatile("tlbi vmalle1is" ::: "memory");
            break;
        }
        asm volatile("dsb ish; isb" ::: "memory");
        leaf[0][0] = (u64)pages[1 - (i & 1)] | LEAF;
        asm volatile("dsb ishst; isb" ::: "memory");
    }
    print(bad || failures ? "stale mapping or code\n" :
          "4096 inactive remaps and 64 code edits OK\n");
    return 0;
}
