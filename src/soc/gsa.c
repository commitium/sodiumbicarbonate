#include "soc/gsa.h"

#include <stdio.h>

enum {
    CHIP_ID = 3, ECHO = 34, TPU_COMMAND = 51, UNLOAD_TPU = 52, RESTORE_KEYS = 74, SET_KEY_MODE = 75,
    AOC_COMMAND = 91, UNLOAD_AOC = 92, DEBUG_STATUS = 100, DEBUG_CHIP_ID = 101, ROM_VERSION = 140,
    STAY_AWAKE = 150, MAY_SLEEP = 151, SUSPENDING = 152, RESUMED = 153, DSP_COMMAND = 241, UNLOAD_DSP = 242,
};
enum { GENERIC_ERROR = 128 };
#define ANSWER 0x80000000u

/*
 * A request is a command, the number of arguments and those; the answer is
 * the command, an error, the number of results and those.
 */
void gsa_message(void *opaque, struct mailbox *box, const uint32_t *message)
{
    const struct gsa *g = opaque;
    uint32_t answer[GSA_WORDS] = { message[0] | ANSWER };

    switch (message[0]) {
    case ECHO:
        answer[2] = message[1] < GSA_WORDS - 3 ? message[1] : GSA_WORDS - 3;
        for (unsigned i = 0; i < answer[2]; i++)
            answer[3 + i] = message[2 + i];
        break;
    case CHIP_ID: case DEBUG_CHIP_ID:
        answer[2] = 2;
        answer[3] = 0x56e27a19;                 /* made up */
        answer[4] = 0x0c35b8d4;
        break;
    case DEBUG_STATUS: case ROM_VERSION:
        answer[2] = 1;
        break;
    case STAY_AWAKE: case MAY_SLEEP: case SUSPENDING: case RESUMED: case RESTORE_KEYS: case SET_KEY_MODE:
    case UNLOAD_TPU: case UNLOAD_AOC: case UNLOAD_DSP:
        break;
    default:
        answer[1] = GENERIC_ERROR;
        if (g->verbose)
            fprintf(stderr, "g6emu: security processor: unknown command %u (%x, %x, %x, %x)\n", message[0],
                    message[2], message[3], message[4], message[5]);
    }
    mailbox_send(box, answer);
}
