#include "soc/logs.h"

#include <stdio.h>
#include <string.h>

#include "cpu/cpu.h"
#include "mem/mmu.h"

enum { SYS_WRITEV = 66 };
/* What comes before a message: the log's number, the thread and the time, without gaps. */
enum { HEADER = 11, THREAD_AT = 1, SECONDS_AT = 3, NANOSECONDS_AT = 7 };
enum { EVENTS = 2, STATISTICS = 5, SECURITY = 6, LOGS = 8 };    /* these three are not text */

bool logs_wanted;
static FILE *file;

bool logs_open(const char *path)
{
    if (!(file = fopen(path, "w"))) {
        perror(path);
        return false;
    }
    logs_wanted = true;
    return true;
}

void logs_close(void)
{
    logs_wanted = false;
    if (file)
        fclose(file);
    file = NULL;
}

static bool load(struct cpu *cpu, uint64_t from, void *to, uint64_t length)
{
    for (uint64_t i = 0; i < length; i++)
        if (!mem_load(cpu, from + i, 1, (uint8_t *)to + i, cpu->idx))
            return false;
    return true;
}

void logs_call(struct cpu *cpu)
{
    uint64_t parts[4][2];               /* where, and how long: header, level, tag and message */
    uint8_t header[HEADER], level;
    uint32_t seconds, nanoseconds;
    uint16_t thread;
    char tag[128], text[4096];

    if (cpu->x[8] != SYS_WRITEV || cpu->x[2] != 4 || !load(cpu, cpu->x[1], parts, sizeof(parts)) ||
        parts[0][1] != HEADER || parts[1][1] != 1 || !parts[2][1] || parts[2][1] > sizeof(tag) ||
        !parts[3][1] || parts[3][1] > sizeof(text) || !load(cpu, parts[0][0], header, HEADER) ||
        header[0] >= LOGS || header[0] == EVENTS || header[0] == STATISTICS || header[0] == SECURITY ||
        !load(cpu, parts[1][0], &level, 1) || !load(cpu, parts[2][0], tag, parts[2][1]) ||
        !load(cpu, parts[3][0], text, parts[3][1]))
        return;
    memcpy(&thread, header + THREAD_AT, 2);
    memcpy(&seconds, header + SECONDS_AT, 4);
    memcpy(&nanoseconds, header + NANOSECONDS_AT, 4);
    tag[parts[2][1] - 1] = text[parts[3][1] - 1] = 0;
    flockfile(file);
    for (const char *line = text; *line;) {
        int length = (int)strcspn(line, "\n");

        fprintf(file, "%u.%03u %5u %c %s: %.*s\n", seconds, nanoseconds / 1000000, thread,
                "??VDIWEF"[level & 7], tag, length, line);
        line += length + (line[length] == '\n');
    }
    fflush(file);
    funlockfile(file);
}
