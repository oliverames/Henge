#include "harness.h"

#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

#include "classify.h"
#include "exception.h"
#include "memop.h"
#include "mmu.h"

/* What a guest can ask of the engine at the edges: lengths, addresses that look like an empty table
   entry, instruction words the CPU does not have, FPCR's trap bits, and two CPU_ONs at once. */

DECLARE_PROGRAM(p_unmapped);
DECLARE_PROGRAM(p_ret);
DECLARE_PROGRAM(p_br);
DECLARE_PROGRAM(p_calls);
DECLARE_PROGRAM(p_undefined);
DECLARE_PROGRAM(p_fpcr);
DECLARE_PROGRAM(p_divide);
extern const char bounds_programs_begin[], bounds_programs_finish[];
extern const uint32_t undefined_words[], undefined_words_end[], copied_words[], copied_words_end[];

#define ADDR(sym) ((uint64_t)(uintptr_t)(sym))

static HvMachine m;
static uint8_t *stack;
static HvCpu c;
static int failures, checks;

static int check(const char *prog, const char *what, uint64_t got, uint64_t want) {
    checks++;
    if (got == want) return 1;
    printf("  %s: %s = %llx, expected %llx\n", prog, what, (unsigned long long)got, (unsigned long long)want);
    failures++;
    return 0;
}

static int run(const TestProgram *p, uint64_t x9, uint64_t fpcr, void (*setup)(HvCpu *)) {
    static HvCpu init;
    memset(&init, 0, sizeof init);
    seed_cpu(&init, 7, ADDR(stack) + 32768);
    init.x[9] = x9;
    init.fpcr = fpcr;
    if (run_jit(&m, p, &init, &c, setup)) {
        failures++;
        return -1;
    }
    return 0;
}

static void phys_lengths(void) {
    static HvMachine pm;
    if (hv_machine_init(&pm, 4 << 20)) exit(1);
    uint8_t *ram = aligned_alloc(16384, 32768);
    memset(ram, 0x5a, 32768);
    hv_machine_add_ram(&pm, 0x10000000, 32768, ram, 0);
    HvRam *r = hv_ram_lookup(&pm, 0x10000000);
    uint8_t b[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    r->code_pages[0] = 1;
    uint32_t gen = r->page_gen[0];
    check("phys", "a write of nothing", (uint64_t)hv_phys_write(&pm, 0x10000000, b, 0), 0);
    check("phys", "a read of nothing", (uint64_t)hv_phys_read(&pm, 0x10000000, b, 0), 0);
    check("phys", "page generation after a write of nothing", r->page_gen[0], gen);
    r->code_pages[0] = 0;

    check("phys", "all of the region", ADDR(hv_phys_ptr(&pm, 0x10000000, 32768)), ADDR(ram));
    check("phys", "its last byte", ADDR(hv_phys_ptr(&pm, 0x10007fff, 1)), ADDR(ram + 32767));
    static const uint64_t far[][2] = {
        {0x10000000, 32769}, {0x10007fff, 2}, {0x10000100, ~0ull - 0x50}, {0x10000001, ~0ull},
        {0x10004000, 0ull - 0x4000}, {0x10007fff, 0ull - 0x10007fff},
    };
    for (size_t i = 0; i < sizeof far / sizeof far[0]; i++)
        check("phys", "a range that leaves the region", ADDR(hv_phys_ptr(&pm, far[i][0], far[i][1])), 0);
    check("phys", "a write past the end fails", hv_phys_write(&pm, 0x10007ffc, b, 8) != 0, 1);
    check("phys", "and writes nothing", ram[32764], 0x5a);
    hv_machine_free(&pm);
    free(ram);
}

/* An address the empty tag of the slot it looks in lets through would be used with that entry's addend. */
static int empty_entries(void) {
    int before = failures;
    hv_cpu_reset(&c, &m);
    unsigned bad = 0;
    for (uint32_t slot = 0; slot < HV_TLB_SIZE; slot++)
        for (int t = 0; t < 4; t++) {
            HvTlbEntry *e = hv_tlb_ent(&c, slot, t);
            uint64_t tags[2] = {e->read_tag, e->write_tag};
            for (int i = 0; i < 2; i++)
                bad += ((tags[i] >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1)) == slot ||
                       (((tags[i] + 0x3fff) >> HV_TLB_PAGE_BITS) & (HV_TLB_SIZE - 1)) == slot;
        }
    check("empty TLB", "entries an address matches", bad, 0);

    bad = 0;
    for (int t = 0; t < HV_IJC_TABLES; t++) { /* a branch to the salt itself: tag 0 */
        const uint64_t *tab = c.pc_state->ijc + (size_t)t * (HV_IJC_TABLE_BYTES / 8);
        const uint64_t *ent = tab + (size_t)hv_ijc_index(0) * 2, *ent4 = tab + (size_t)hv_ijc_index(4) * 2;
        bad += ent[0] == 0 || ent[2] == 0 || ent4[0] == 4 || ent4[2] == 4;
    }
    check("empty branch cache", "tables a branch to the salt matches", bad, 0);
    bad = 0;
    for (int t = 0; t < HV_IJC_TABLES; t++) {
        uint64_t tag[4];
        memcpy(tag, c.ret_tab[t], sizeof tag);
        bad += tag[0] == 0 || tag[2] == 4; /* the entries of addresses with bits 14..2 of 0 and of 1 */
    }
    check("empty return tables", "tables a return to the salt matches", bad, 0);
    return failures == before;
}

static void at_ret_salt(HvCpu *cpu) { cpu->x[9] = cpu->ret_salt[1]; }
static void at_ijc_salt(HvCpu *cpu) { cpu->x[9] = cpu->ijc_salt[1]; }
static void at_el0(HvCpu *cpu) { cpu->el = 0, cpu->spsel = 0; }

static void odd_addresses(void) {
    static const TestProgram unmapped = TEST_PROGRAM(p_unmapped), ret = TEST_PROGRAM(p_ret), br = TEST_PROGRAM(p_br);
    static const uint64_t at[] = {0x8080808080808080ull, 0x808080808080bf00ull, 0x808080808080c000ull, 0x1010101010101040ull};
    for (size_t i = 0; i < sizeof at / sizeof at[0]; i++) {
        if (run(&unmapped, at[i], 0, NULL)) continue;
        check("unmapped", "exceptions", c.x[24], 6);
        check("unmapped", "data aborts at the address", c.x[11], 6);
    }
    if (!run(&ret, 0, 0, at_ret_salt)) {
        check("ret", "the salt is still the address", c.ret_salt[1], c.x[9]);
        check("ret", "exceptions", c.x[24], 1);
        check("ret", "class", c.x[20] >> 26, 0x21);
        check("ret", "FAR", c.x[21], c.x[9]);
        check("ret", "ELR", c.x[22], c.x[9]);
    }
    if (!run(&br, 0, 0, at_ijc_salt)) {
        check("br", "the salt is still the address", c.ijc_salt[1], c.x[9]);
        check("br", "exceptions", c.x[24], 1);
        check("br", "class", c.x[20] >> 26, 0x21);
        check("br", "FAR", c.x[21], c.x[9]);
        check("br", "ELR", c.x[22], c.x[9]);
    }
}

static uint64_t cached_code(const HvCpu *cpu) {
    uint64_t n = 0;
    for (size_t i = 1; i < (size_t)HV_IJC_TABLES * (HV_IJC_TABLE_BYTES / 8); i += 2) n += cpu->pc_state->ijc[i] != 0;
    return n;
}

/* Code that goes leaves nothing in the branch cache that points at it, whatever salt it was cached under. */
static void dropped_code(void) {
    static const TestProgram calls = TEST_PROGRAM(p_calls);
    if (run(&calls, 0, 0, at_el0)) return;
    check("calls", "targets cached", cached_code(&c) != 0, 1);
    hv_flush_blocks(&m);
    check("calls", "targets cached after a flush", cached_code(&c), 0);

    static HvMachine ring;
    if (hv_machine_init(&ring, 64 << 10)) exit(1);
    hv_jit_ring(&ring.jit, 2);
    hv_machine_add_ram(&ring, ADDR(bounds_programs_begin), (uint64_t)(bounds_programs_finish - bounds_programs_begin),
                       (void *)(uintptr_t)bounds_programs_begin, 1);
    hv_machine_add_ram(&ring, ADDR(stack), 65536, stack, 0);
    static HvCpu init, rc;
    seed_cpu(&init, 9, ADDR(stack) + 32768);
    if (run_jit(&ring, &calls, &init, &rc, at_el0)) {
        failures++;
        return;
    }
    check("calls, ring", "targets cached", cached_code(&rc) != 0, 1);
    hv_evict_blocks(&ring);
    check("calls, ring", "evictions", ring.stats.evictions, 1);
    check("calls, ring", "targets cached after an eviction", cached_code(&rc), 0);
}

static void instruction_words(void) {
    int before = failures;
    for (const uint32_t *w = undefined_words; w < undefined_words_end; w++) {
        HvMemOp op;
        HvInsnKind k = hv_classify(*w);
        int refused = k == HV_INSN_UNDEFINED || (k == HV_INSN_MEMORY && hv_mem_decode(*w, &op) != 0);
        if (!refused) printf("  %08x is %s\n", *w, hv_insn_kind_name(k));
        check("words", "refused", (uint64_t)refused, 1);
    }
    for (const uint32_t *w = copied_words; w < copied_words_end; w++) {
        HvInsnKind k = hv_classify(*w);
        if (k != HV_INSN_COPY) printf("  %08x is %s\n", *w, hv_insn_kind_name(k));
        check("words", "copied", k, HV_INSN_COPY);
    }
    if (failures != before) return; /* the host may not have them either */
    static const TestProgram undefined = TEST_PROGRAM(p_undefined);
    if (run(&undefined, 0, 0, NULL)) return;
    check("undefined", "exceptions", c.x[24], (uint64_t)(undefined_words_end - undefined_words));
    check("undefined", "ESR bits other than an undefined instruction's", c.x[12], 0);
    check("undefined", "last ELR", c.x[22], ADDR(undefined_words_end - 1));
}

static void fpcr_traps(void) {
    static const TestProgram fpcr = TEST_PROGRAM(p_fpcr), divide = TEST_PROGRAM(p_divide);
    int before = failures;
    if (run(&fpcr, 0, 0x01009f00, NULL)) return;
    check("fpcr", "at the start", c.x[2], 0x01000000);
    check("fpcr", "after setting the trap enables", c.x[3], 0);
    check("fpcr", "after setting them and FZ from x18", c.x[4], 0x01000000);
    check("fpcr", "after setting them from x7", c.x[7], 0);
    if (failures != before) return; /* the divide would trap */
    if (run(&divide, 0, 0, NULL)) return;
    check("divide", "1 / 0", c.x[8], 0x7ff0000000000000ull);
}

static HvMachine pw;
static HvCpu cpus[3];

static void *power_on(void *arg) {
    hv_exception_insn(arg, 0xd4000002, 0x10000); /* hvc #0 */
    return NULL;
}

static void two_cpu_ons(void) {
    if (hv_machine_init(&pw, 4 << 20)) exit(1);
    for (int i = 0; i < 3; i++) {
        hv_cpu_reset_index(&cpus[i], &pw, (uint32_t)i);
        cpus[i].mpidr = (uint64_t)i;
        cpus[i].x[0] = 0xc4000003; /* CPU_ON */
        cpus[i].x[1] = 2;
        cpus[i].x[2] = 0x1000u + (unsigned)i;
    }
    cpus[2].off = cpus[2].parked_off = 1;
    pthread_t t[2];
    pthread_mutex_lock(&cpus[2].pc_state->wake_mu); /* both callers get as far as this lock */
    for (int i = 0; i < 2; i++) pthread_create(&t[i], NULL, power_on, &cpus[i]);
    usleep(100000);
    pthread_mutex_unlock(&cpus[2].pc_state->wake_mu);
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
    int winner = cpus[0].x[0] != 0;
    check("CPU_ON twice", "the first", cpus[winner].x[0], 0);
    check("CPU_ON twice", "the second (ALREADY_ON)", cpus[!winner].x[0], (uint64_t)-4);
    check("CPU_ON twice", "where the CPU starts", cpus[2].pc, 0x1000u + (unsigned)winner);
    check("CPU_ON twice", "the CPU is on", (uint64_t)cpus[2].off, 0);
    hv_machine_free(&pw);
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    alarm(60);
    if (hv_machine_init(&m, 4 << 20)) return 1;
    stack = aligned_alloc(16384, 65536);
    hv_machine_add_ram(&m, ADDR(bounds_programs_begin), (uint64_t)(bounds_programs_finish - bounds_programs_begin),
                       (void *)(uintptr_t)bounds_programs_begin, 1);
    hv_machine_add_ram(&m, ADDR(stack), 65536, stack, 0);
    phys_lengths();
    if (empty_entries()) odd_addresses(); /* a match goes to a wild host address */
    dropped_code();
    instruction_words();
    fpcr_traps();
    two_cpu_ons();
    printf("engine bounds: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
