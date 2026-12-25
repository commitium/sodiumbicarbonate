/* Helpers for bare-metal C tests. They run on g6emu and on qemu -M virt. */
#ifndef GUEST_H
#define GUEST_H

#include <stdbool.h>
#include <stdint.h>

#define GICD 0x08000000ull
#define GICR 0x080a0000ull
#define GICR_STRIDE 0x20000ull
#define UART 0x09000000ull
#define MAX_CPUS 8

#define STR(x) #x
#define read_sysreg(name) \
    ({ uint64_t v_; __asm__ volatile("mrs %0, " STR(name) : "=r"(v_)); v_; })
#define write_sysreg(name, value) \
    __asm__ volatile("msr " STR(name) ", %x0; isb" : : "rZ"((uint64_t)(value)))

static inline uint32_t read32(uint64_t a) { return *(volatile uint32_t *)a; }
static inline void write32(uint64_t a, uint32_t v) { *(volatile uint32_t *)a = v; }
static inline uint64_t read64(uint64_t a) { return *(volatile uint64_t *)a; }
static inline void write64(uint64_t a, uint64_t v) { *(volatile uint64_t *)a = v; }
static inline void write8(uint64_t a, uint8_t v) { *(volatile uint8_t *)a = v; }

static inline void putch(char c) { write32(UART, (uint8_t)c); }

static inline void print(const char *s)
{
    while (*s)
        putch(*s++);
}

static inline void print_hex(uint64_t v)
{
    int shift = 60;

    while (shift && !(v >> shift & 15))
        shift -= 4;
    for (; shift >= 0; shift -= 4)
        putch("0123456789abcdef"[v >> shift & 15]);
}

/* A deterministic random number generator. */
static uint64_t random_state = 0x9e3779b97f4a7c15ull;

static inline uint32_t rnd(uint32_t limit)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return (uint32_t)(random_state >> 20) % limit;
}

/* Implemented by each test. Exceptions other than those handled end the run. */
int main(void);
void irq_handler(bool fiq);

/* From start.S: enter C on another core, with its own stack. */
void secondary_entry(void);
void secondary_main(uint64_t context);

#endif
