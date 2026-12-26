/*
 * Android's log, without help from Android: programs hand each message to logd with one
 * system call, writev(), in a form of its own. This looks at those calls.
 */
#ifndef G6_LOGS_H
#define G6_LOGS_H

#include <stdbool.h>

struct cpu;

/* False if the file can't be written. */
bool logs_open(const char *path);
void logs_close(void);
/* A program makes a system call. If that is a message for the log, write it down. */
void logs_call(struct cpu *cpu);

extern bool logs_wanted;

#endif
