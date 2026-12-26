/*
 * The secure world of a phone, where Google's Trusty runs: it keeps the keys. The emulator
 * plays the monitor (EL3) that starts it and switches between the worlds, and the phone's own
 * Trusty runs at EL1. While a core is in one world, what it had in the other is kept here.
 *
 * Both worlds see all memory: nothing keeps the normal one away from what is not its own,
 * except that it is not told about it.
 */
#ifndef G6_TRUSTY_H
#define G6_TRUSTY_H

#include "cpu/cpu.h"
#include "soc/bootloader.h"
#include "soc/ffa.h"
#include "soc/secure.h"
#include "soc/tensor_g6.h"

/* Where the firmware puts Trusty. The normal world's memory ends here. */
#define TRUSTY_BASE 0xf7000000ull
#define TRUSTY_SIZE 0x08000000ull
/* Before that is the configuration that parts of the firmware share. */
#define CONFIG_BASE 0xf6fce000ull
#define CONFIG_SIZE 0x32000ull
/* What Trusty is started with is in the last page of that, which nothing uses. */
#define BOOT_ARGUMENTS (CONFIG_BASE + CONFIG_SIZE - 0x1000)
/* A page of the normal world that is used before that starts. */
#define LOADER_PAGE (CONFIG_BASE - 0x1000)

struct world;

struct trusty {
    struct machine *m;
    bool present;
    struct trusty_core {
        struct world *other;        /* the state of the world that the core is not in */
        bool started;
        enum { RETURN_RESULT, RETURN_NOTHING, RETURN_OFF, RETURN_SUSPEND, RETURN_AWAKE, RETURN_LOADER } then;
    } cores[G6_NCORES];
    struct ffa ffa;
    struct bootloader loader;
    struct secure secure;
    char line[256];                 /* of its log, so far */
    unsigned length;
};

/* Take Trusty from the phone's storage. It is no error if that has none. False without memory. */
bool trusty_init(struct trusty *t, struct machine *m, int storage);
void trusty_free(struct trusty *t);

/*
 * The following do nothing and return false if there is no Trusty. They leave the core in the
 * secure world, and go on with what they are for when that returns.
 */
/* A core has been reset, and is about to start in the normal world. */
bool trusty_power_up(struct cpu *cpu);
/* It is about to be turned off, or to lose power in a suspend. */
bool trusty_power_down(struct cpu *cpu, bool suspend);
/* A firmware call, from either world. False if it is not about this. The PC is after it. */
bool trusty_call(struct cpu *cpu);
/* There is an interrupt for the secure world. */
void trusty_interrupt(struct cpu *cpu);

#endif
