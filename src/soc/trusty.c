#include "soc/trusty.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "cpu/internal.h"
#include "mem/mmu.h"
#include "soc/machine.h"

/*
 * Everything that software can see of a core and that each world has for itself. Those that
 * belong to EL2 are here too, as the secure world has none, which must not get in its way.
 */
#define WORLD(F) \
    F(x) F(sp) F(pc) F(n) F(z) F(c) F(v) F(vr) F(p) F(ffr) F(zcr) F(sm) F(za_on) F(smcr) F(smprimap) F(tpidr2) \
    F(fp) F(fpcr) F(el) F(spsel) F(daif) F(pan) F(uao) F(dit) F(ssbs) F(ss) F(il) F(tco) F(btype) \
    F(sp_el) F(elr) F(spsr) F(esr) F(far) F(vbar) F(sctlr) F(tcr) F(ttbr0) F(ttbr1) F(mair) F(amair) F(afsr0) \
    F(afsr1) F(actlr) F(tpidr) F(tpidrro) F(contextidr) F(cpacr) F(cptr) F(hcr) F(vttbr) F(vtcr) F(hpfar) F(mdcr) \
    F(hstr) F(par) F(vpidr) F(vmpidr) F(mdscr) F(csselr) F(disr) F(vsesr) F(vdisr) F(stepped) F(stepped_exclusive) \
    F(dbgbvr) F(dbgbcr) F(dbgwvr) F(dbgwcr) F(lor) F(cntkctl) F(cnthctl) F(gcr) F(rgsr) F(tfsr) F(pauth_keys)

struct world {
#define F(field) __typeof__(((struct cpu *)0)->field) field;
    WORLD(F)
#undef F
};

/*
 * Function IDs have the kind of call in bits 31 and 30, and the service that it is for in
 * bits 24 to 29.
 */
enum { FAST = 1u << 31, WIDE = 1u << 30 };
enum { FIRST_TRUSTED_APP = 48, SECURE_MONITOR = 60, PLATFORM_MONITOR = 61, TRUSTED_OS_LAST = 63 };
#define SERVICE(function) ((function) >> 24 & 63)
enum {
    /* From the secure world. */
    NORMAL_RETURN = 0x3c000000, PUT_CHARACTER = 0xbd000000, GET_REGISTERS = 0xbd000001, PUT_STRING = 0xbd000005,
    /* To it. */
    FIQ_ENTER = 0xbc000004, CPU_SUSPEND = 0xbc000007, CPU_RESUME = 0xbc000008,
    GET_UUID = 0xbf00ff01,
};

/*
 * What phone this is: the chip (6th generation), the product (Pixel 11, "cubs"), the stage
 * (sold to people), the board's version in two parts, and the variant.
 */
static const uint8_t model[6] = { 8, 6, 6, 1, 0, 0 };

static void swap(void *a, void *b, size_t size)
{
    uint8_t part[256];

    for (size_t n; size; size -= n, a = (uint8_t *)a + n, b = (uint8_t *)b + n) {
        n = size < sizeof(part) ? size : sizeof(part);
        memcpy(part, a, n);
        memcpy(a, b, n);
        memcpy(b, part, n);
    }
}

static struct trusty *trusty_of(struct cpu *cpu)
{
    return &cpu->m->phone.trusty;
}

/* What follows from registers that have all changed. */
static void changed(struct cpu *cpu, bool secure)
{
    cpu->secure = secure;
    cpu->excl_valid = cpu->jit_fp = false;
    cpu_pauth_changed(cpu);
    cpu_set_line(cpu, LINE_STEP, cpu->mdscr & 1);
    mmu_flush(cpu);
    cpu_pstate_changed(cpu);
    gic_set_world(&cpu->m->gic, cpu->index, secure);
}

static void switch_worlds(struct cpu *cpu)
{
    struct world *w = trusty_of(cpu)->cores[cpu->index].other;

#define F(field) swap(&cpu->field, &w->field, sizeof(w->field));
    WORLD(F)
#undef F
    changed(cpu, !cpu->secure);
}

/* Trusty has not run on this core: start it, as it is after a reset. */
static void start(struct cpu *cpu)
{
    struct trusty *t = trusty_of(cpu);
    struct world *w = t->cores[cpu->index].other;

#define F(field) memcpy(&w->field, &cpu->field, sizeof(w->field));
    WORLD(F)
#undef F
    cpu_reset(cpu, cpu->m, cpu->index, TRUSTY_BASE, 1);
    cpu->hcr = 1ull << 31 | HCR_APK | HCR_API | HCR_ATA;
    cpu->cnthctl = 3;
    cpu->x[0] = TRUSTY_SIZE;
    cpu->x[1] = BOOT_ARGUMENTS;
    cpu->x[2] = sizeof(model);
    changed(cpu, true);
    t->cores[cpu->index].started = true;
    /* The bootloader runs on the first core, before the system. */
    t->cores[cpu->index].then = cpu->index || t->loader.handle ? RETURN_NOTHING : RETURN_LOADER;
}

static void enter(struct cpu *cpu, uint64_t function, uint64_t x1, uint64_t x2, uint64_t x3, int then)
{
    uint64_t machine = cpu->el == 2 ? cpu->x[7] : 0;    /* a hypervisor says who is calling */

    trusty_of(cpu)->cores[cpu->index].then = then;
    switch_worlds(cpu);
    memset(cpu->x, 0, 8 * sizeof(cpu->x[0]));
    cpu->x[0] = function;
    cpu->x[1] = x1;
    cpu->x[2] = x2;
    cpu->x[3] = x3;
    cpu->x[7] = machine;
}

bool trusty_power_up(struct cpu *cpu)
{
    struct trusty *t = trusty_of(cpu);

    if (!t->present)
        return false;
    if (t->cores[cpu->index].started)
        enter(cpu, CPU_RESUME, 0, 0, 0, RETURN_NOTHING);
    else
        start(cpu);
    return true;
}

bool trusty_power_down(struct cpu *cpu, bool suspend)
{
    struct trusty *t = trusty_of(cpu);

    if (!t->present || !t->cores[cpu->index].started)
        return false;
    enter(cpu, CPU_SUSPEND, 0, 0, 0, suspend ? RETURN_SUSPEND : RETURN_OFF);
    return true;
}

void trusty_interrupt(struct cpu *cpu)
{
    machine_lock(cpu->m);
    if (!cpu->secure && (cpu->lines & LINE_SECURE) && trusty_of(cpu)->cores[cpu->index].started)
        enter(cpu, FIQ_ENTER, 0, 0, 0, RETURN_NOTHING);
    machine_unlock(cpu->m);
}

/* The secure world is done with what it was asked for. */
static void leave(struct cpu *cpu)
{
    uint64_t result = cpu->x[1];
    uint32_t call[4];

    switch_worlds(cpu);
    switch (trusty_of(cpu)->cores[cpu->index].then) {
    case RETURN_RESULT: cpu->x[0] = result; break;
    case RETURN_NOTHING: break;
    case RETURN_LOADER:
        if (bootloader_next(&trusty_of(cpu)->loader, (int32_t)result, call))
            enter(cpu, call[0], call[1], call[2], call[3], RETURN_LOADER);
        break;
    case RETURN_OFF:
        cpu->online = false;
        cpu->yield = true;
        break;
    case RETURN_SUSPEND:
        if (!psci_power_down(cpu, cpu->x[2], cpu->x[3]))
            enter(cpu, CPU_RESUME, 0, 0, 0, RETURN_AWAKE);
        break;
    case RETURN_AWAKE: cpu->x[0] = 0; break;
    }
}

static void put_character(struct trusty *t, char c)
{
    if (c && c != '\n' && c != '\r')
        t->line[t->length++] = c;
    if (!t->length || (c != '\n' && t->length < sizeof(t->line)))
        return;
    if (t->m->verbose)
        fprintf(stderr, "g6emu: [%llu.%03llu] trusty: %.*s\n", (unsigned long long)(machine_time(t->m) / CNTFRQ),
                (unsigned long long)(machine_time(t->m) / (CNTFRQ / 1000) % 1000), (int)t->length, t->line);
    t->length = 0;
}

/* Calls that Trusty makes. */
static bool secure_call(struct trusty *t, struct cpu *cpu)
{
    uint32_t function = (uint32_t)cpu->x[0];
    uint64_t *x = cpu->x;

    switch (function & ~(uint32_t)(SERVICE(function) == PLATFORM_MONITOR ? WIDE : 0)) {
    case NORMAL_RETURN: leave(cpu); return true;
    case PUT_CHARACTER: put_character(t, (char)x[1]); break;
    case PUT_STRING:
        for (unsigned i = 0; i < 56 && (x[1 + i / 8] >> i % 8 * 8 & 0xff); i++)
            put_character(t, (char)(x[1 + i / 8] >> i % 8 * 8));
        break;
    case GET_REGISTERS:                 /* of the interrupt controller */
        x[0] = x[1] == 0 ? cpu->m->board->gicd : x[1] == 2 ? cpu->m->board->gicr : 0;
        return true;
    case 0x83000008:                    /* here is a page to talk about access control */
        break;
    default: return false;
    }
    x[0] = 0;
    return true;
}

bool trusty_call(struct cpu *cpu)
{
    struct trusty *t = trusty_of(cpu);
    uint32_t function = (uint32_t)cpu->x[0];

    if (!t->present)
        return false;
    if (ffa_call(&t->ffa, &cpu->m->bus, cpu->secure, cpu->x))
        return true;
    if (cpu->secure)
        return secure_call(t, cpu);
    if ((function & ~(uint32_t)WIDE) == GET_UUID) {
        for (unsigned i = 0; i < 4; i++)
            cpu->x[i] = trusty_uuid[i];
        return true;
    }
    if (SERVICE(function) < FIRST_TRUSTED_APP || SERVICE(function) > SECURE_MONITOR)
        return false;
    enter(cpu, function, cpu->x[1], cpu->x[2], cpu->x[3], RETURN_RESULT);
    return true;
}

/* ---- Loading ---- */

/* Copy a partition from some offset on, or as much of it as fits. False if there is nothing. */
static bool load(int storage, const char *name, uint32_t skip, uint8_t *to, uint64_t size)
{
    enum { BLOCK = 4096 };
    uint8_t header[BLOCK], entry[128];
    uint64_t at, first, last, length;
    uint32_t entries;

    if (!to || pread(storage, header, sizeof(header), BLOCK) != BLOCK || memcmp(header, "EFI PART", 8))
        return false;
    memcpy(&at, header + 72, 8);
    memcpy(&entries, header + 80, 4);
    for (uint32_t i = 0; i < entries && i < 1024; i++) {
        unsigned n = 0;

        if (pread(storage, entry, sizeof(entry), (off_t)(at * BLOCK + i * sizeof(entry))) != sizeof(entry))
            return false;
        while (n < 36 && entry[56 + 2 * n] == (uint8_t)name[n] && !entry[57 + 2 * n] && name[n])
            n++;
        if (n == 36 || name[n] || entry[56 + 2 * n])
            continue;
        memcpy(&first, entry + 32, 8);
        memcpy(&last, entry + 40, 8);
        length = (last - first + 1) * BLOCK - skip;
        if (length > size)
            length = size;
        if (pread(storage, to, length, (off_t)(first * BLOCK + skip)) != (ssize_t)length)
            return false;
        return to[0] || to[1] || to[2] || to[3];
    }
    return false;
}

bool trusty_init(struct trusty *t, struct machine *m, int storage)
{
    enum { SIGNATURE = 0x5000 };        /* in front of firmware */
    uint8_t vbmeta[0x10000] = { 0 };

    t->m = m;
    if (!load(storage, "gc_a", SIGNATURE, bus_ram_ptr(&m->bus, CONFIG_BASE, CONFIG_SIZE), CONFIG_SIZE) ||
        !load(storage, "tzsw_a", SIGNATURE, bus_ram_ptr(&m->bus, TRUSTY_BASE, TRUSTY_SIZE), TRUSTY_SIZE)) {
        fprintf(stderr, "g6emu: the storage has no secure world: there will be no keys\n");
        return true;
    }
    memcpy(bus_ram_ptr(&m->bus, BOOT_ARGUMENTS, sizeof(model)), model, sizeof(model));
    if (!load(storage, "vbmeta_a", 0, vbmeta, sizeof(vbmeta)))
        fprintf(stderr, "g6emu: the storage has no vbmeta partition: keys are not bound to the system\n");
    bootloader_init(&t->loader, &t->ffa, LOADER_PAGE, bus_ram_ptr(&m->bus, LOADER_PAGE, 0x1000), vbmeta,
                    sizeof(vbmeta));
    t->secure.verbose = m->verbose;
    if (!secure_init(&t->secure, &m->bus, &m->gic, bus_ram_ptr(&m->bus, CONFIG_BASE, CONFIG_SIZE), CONFIG_SIZE))
        return false;
    t->secure.gsa.titan = &m->phone.titan;
    memcpy(m->phone.titan.boot_hash, t->loader.digest, sizeof(t->loader.digest));
    for (unsigned i = 0; i < m->ncpus; i++)
        if (!(t->cores[i].other = calloc(1, sizeof(struct world))))
            return false;
    t->present = true;
    return true;
}

void trusty_free(struct trusty *t)
{
    for (unsigned i = 0; i < G6_NCORES; i++)
        free(t->cores[i].other);
    ffa_free(&t->ffa);
    secure_free(&t->secure);
}
