#include "soc/phone.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "soc/logs.h"
#include "soc/machine.h"

/* The number of registers for messages in each mailbox of a group, by position. */
struct mailbox_group {
    unsigned words[(MAILBOX_SIZE - 0x10) / 4];
};

static void *allocate(struct phone *p, size_t size)
{
    void **more = realloc(p->memory, (p->nmemory + 1) * sizeof(*more)), *memory;

    if (!more || !(memory = calloc(1, size))) {
        fprintf(stderr, "g6emu: out of memory\n");
        exit(1);
    }
    p->memory = more;
    return more[p->nmemory++] = memory;
}

/* The nth interrupt of a node, or one that is not connected. */
static struct line interrupt(struct phone *p, int node, unsigned n)
{
    struct line line = { 0 };
    uint32_t cells[4];
    int controller;
    unsigned used = tree_interrupt(&p->tree, node, n, &controller, cells);

    if (!used)
        return line;
    if (p->aggregators[controller]) {
        line.gia = p->aggregators[controller];
        line.number = cells[0];
    } else if (used >= 3 && cells[0] == 0) {    /* a shared one of the interrupt controller */
        line.gic = &p->m->gic;
        line.number = 32 + cells[1];
    }
    return line;
}

/* The same, by name. */
static struct line named_interrupt(struct phone *p, int node, const char *name)
{
    uint32_t length = 0;
    const char *names = (const char *)tree_value(&p->tree, node, "interrupt-names", &length), *at = names;

    if (!names || !length || names[length - 1])
        return (struct line){ 0 };
    for (unsigned n = 0; at < names + length; n++, at += strlen(at) + 1)
        if (!strcmp(at, name))
            return interrupt(p, node, n);
    return (struct line){ 0 };
}

static bool add(struct phone *p, const struct device *device)
{
    if (bus_add_device(&p->m->bus, device))
        return true;
    fprintf(stderr, "g6emu: no room for a device at 0x%llx\n", (unsigned long long)device->base);
    return false;
}

static bool add_aggregators(struct phone *p)
{
    static const char *const kinds[] = { "google,level-sgia", "google,pulse-sgia" };
    const struct tree *t = &p->tree;
    uint64_t base, size;

    for (unsigned pulse = 0; pulse < 2; pulse++)
        for (int i = -1; (i = tree_compatible(t, i, kinds[pulse])) >= 0;) {
            struct device d;

            if (!tree_registers(t, i, 0, &base, &size))
                continue;
            p->aggregators[i] = allocate(p, sizeof(struct gia));
            d = gia_device(p->aggregators[i], pulse, base);
            if (!add(p, &d))
                return false;
        }
    /* Now that all are there, connect them. */
    for (unsigned i = 0; i < t->nnodes; i++)
        if (p->aggregators[i])
            p->aggregators[i]->output = interrupt(p, (int)i, 0);
    return true;
}

/* Registers that a group of mailboxes has in common. */
static bool group_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct mailbox_group *g = opaque;

    (void)size;
    *value = offset == 0 ? 0x4d4241                     /* "MBA" */
           : offset == 4 ? 3 << 24                      /* the version */
           : offset >= 0x10 && offset / 4 - 4 < sizeof(g->words) / 4 ? g->words[offset / 4 - 4] : 0;
    return true;
}

static bool ignore_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    (void)opaque;
    (void)offset;
    (void)size;
    (void)value;
    return true;
}

/*
 * The debugging processor ("GDMC"). A message starts with the service's number and flags;
 * the answer to all is that something went wrong.
 */
static void debugger(void *firmware, struct mailbox *box, const uint32_t *message)
{
    enum { ONE_WAY = 1 << 21, ANSWER = 1 << 22, ERROR = 1 << 23 };
    uint32_t answer[MESSAGE_WORDS] = { message[0] | ANSWER | ERROR };

    (void)firmware;
    if (!(message[0] & (ONE_WAY | ANSWER)))
        mailbox_send(box, answer);
}

/* A processor that there is nothing about yet. */
static void nobody(void *firmware, struct mailbox *box, const uint32_t *message)
{
    const struct phone *p = firmware;

    if (p->m->verbose)
        fprintf(stderr, "g6emu: %s: message %08x %08x %08x %08x\n", box->name, message[0], message[1],
                message[2], message[3]);
}

/* How many of the power manager's channels are places in this mailbox. */
static unsigned channels_of(const struct phone *p, uint32_t mailbox)
{
    int client = tree_compatible(&p->tree, -1, "google,mba-cpm-iface");
    uint32_t length = 0;
    unsigned count = 0;

    tree_value(&p->tree, client, "mboxes", &length);
    for (unsigned i = 0; i < length / 8; i++)
        count += tree_cell(&p->tree, client, "mboxes", 2 * i, 0) == mailbox;
    return count;
}

static bool add_mailboxes(struct phone *p)
{
    const struct tree *t = &p->tree;
    struct mailbox_group **groups = allocate(p, t->nnodes * sizeof(*groups));
    uint64_t base, size;

    for (int i = -1; (i = tree_compatible(t, i, "google,mba-ctrl")) >= 0;) {
        int group = tree_by_phandle(t, tree_cell(t, i, "google,syscon-phandle", 0, 0));
        uint32_t number = tree_cell(t, i, "google,syscon-phandle", 1, 0);
        int place = tree_by_phandle(t, tree_cell(t, i, "google,syscon-client-phandle", 0, 0));
        struct mailbox *box = allocate(p, sizeof(*box));
        struct device d;

        if (!tree_registers(t, i, 0, &base, &size) && !tree_registers(t, place, 0, &base, &size))
            continue;
        box->name = t->nodes[i].name;
        box->handler = nobody;
        box->firmware = p;
        box->line = interrupt(p, i, 0);
        box->queue = tree_has(t, i, "queue-mode");
        box->length = box->words = tree_cell(t, i, "payload-size", 0, GSA_WORDS);
        if (group >= 0 && !strncmp(t->nodes[group].name, "mba_cep_syscon", 14))
            box->handler = debugger;
        if (place >= 0) {
            box->handler = gsa_message;
            box->firmware = &p->gsa;
        }
        if (box->queue)
            box->words = box->length * channels_of(p, t->nodes[i].phandle);
        if (!box->words || box->words > MAILBOX_WORDS || box->length > MESSAGE_MAX) {
            fprintf(stderr, "g6emu: %s: wrong size\n", box->name);
            return false;
        }
        p->mailboxes[i] = box;
        d = mailbox_device(box, base);
        if (!add(p, &d))
            return false;
        if (group < 0)
            continue;
        if (!groups[group]) {
            groups[group] = allocate(p, sizeof(**groups));
            d = (struct device){ .name = "mailboxes", .opaque = groups[group], .read = group_read,
                                 .write = ignore_write };
            if (!tree_registers(t, group, 0, &d.base, &d.size) || !add(p, &d))
                return false;
        }
        if (number < sizeof(groups[group]->words) / 4)
            groups[group]->words[number] = box->words;
    }
    return true;
}

/* The mailbox that a client's nth channel is one of. */
static struct mailbox *channel(struct phone *p, int client, unsigned n)
{
    int node = tree_by_phandle(&p->tree, tree_cell(&p->tree, client, "mboxes", 2 * n, 0));

    return node < 0 ? NULL : p->mailboxes[node];
}

static bool add_power_manager(struct phone *p)
{
    const struct tree *t = &p->tree;
    int node = tree_compatible(t, -1, "google,mba-cpm-iface");
    struct mailbox *in = channel(p, node, tree_cell(t, node, "req-mboxes-idx", 0, 0));
    struct mailbox *out = channel(p, node, tree_cell(t, node, "resp-mboxes-idx", 0, 0));

    if (!in || !out) {
        fprintf(stderr, "g6emu: the device tree has no mailboxes of the power manager\n");
        return false;
    }
    in->handler = cpm_message;
    in->firmware = &p->cpm;
    return cpm_init(&p->cpm, t, out, p->m->verbose);
}

static bool add_smmus(struct phone *p)
{
    const struct tree *t = &p->tree;
    uint64_t base, size;

    for (int i = -1; (i = tree_compatible(t, i, "arm,smmu-v3")) >= 0;) {
        struct smmu *s = allocate(p, sizeof(*s));
        struct device d;

        if (!tree_registers(t, i, 0, &base, &size))
            continue;
        s->events = named_interrupt(p, i, "eventq");
        s->errors = named_interrupt(p, i, "gerror");
        s->secure = allocate(p, sizeof(*s));
        p->smmus[i] = s;
        d = smmu_device(s, &p->m->bus, base);
        if (!add(p, &d))
            return false;
    }
    return true;
}

static bool add_spmi(struct phone *p)
{
    const struct tree *t = &p->tree;
    uint64_t base, size;

    for (int i = -1; (i = tree_compatible(t, i, "google,smartdv-spmi")) >= 0;) {
        struct spmi *s = allocate(p, sizeof(*s));
        struct device d;

        if (!tree_registers(t, i, 0, &base, &size))
            continue;
        d = spmi_device(s, base);
        if (!add(p, &d))
            return false;
        for (int chip = 0; chip < (int)t->nnodes; chip++) {
            const char *kind = tree_string(t, chip, "compatible");
            uint8_t *registers;

            if (t->nodes[chip].parent != i || !tree_has(t, chip, "reg"))
                continue;
            registers = allocate(p, 0x10000);
            /* Drivers check what they talk to. */
            if (kind && !strcmp(kind, "maxim,max77779pmic-spmi"))
                registers[0x00] = registers[0x60] = 0x79;
            spmi_attach(s, tree_cell(t, chip, "reg", 0, 0), registers);
        }
    }
    return true;
}

static bool add_timer(struct phone *p)
{
    const struct tree *t = &p->tree;
    int node = tree_compatible(t, -1, "google,sst");
    uint64_t base, size;
    struct device d;

    if (!tree_registers(t, node, 0, &base, &size))
        return true;
    p->sst.line = interrupt(p, node, 0);
    p->sst.rate = tree_cell(t, tree_by_phandle(t, tree_cell(t, node, "clocks", 0, 0)), "clock-frequency", 0, 38400000);
    d = sst_device(&p->sst, p->m, base, size);
    return add(p, &d);
}

/*
 * Hardware that nothing is known to need, apart from drivers that give up, or wait for long,
 * unless a register says that it is there or ready. The others keep what is written.
 */
static const struct ready {
    uint64_t base;
    uint32_t size, offset, bits;
} ready[] = {
    { 0x0a240000, 0x1000, 0x08, 1 },            /* USB and DisplayPort switch: acknowledged */
    { 0x0a2b3000, 0x80, 0x28, 1 << 15 },        /* USB PHY: its memory is ready */
    { 0x0f7d8000, 0x800, 0x04, 0x100 },         /* display link: version 1.00 */
    { 0x3480a000, 0x1000, 0x04, 1 },            /* the GPU's power switch: acknowledged */
};

struct ready_device {
    const struct ready *what;
    uint32_t registers[0x1000 / 4];
};

static bool ready_read(void *opaque, uint64_t offset, unsigned size, uint64_t *value)
{
    const struct ready_device *r = opaque;

    if (size != 4)
        return false;
    *value = r->registers[offset / 4] | (offset == r->what->offset ? r->what->bits : 0);
    return true;
}

static bool ready_write(void *opaque, uint64_t offset, unsigned size, uint64_t value)
{
    struct ready_device *r = opaque;

    if (size != 4)
        return false;
    r->registers[offset / 4] = (uint32_t)value;
    return true;
}

static bool add_ready(struct phone *p)
{
    for (unsigned i = 0; i < sizeof(ready) / sizeof(ready[0]); i++) {
        struct ready_device *r = allocate(p, sizeof(*r));
        struct device d = { .name = "ready", .base = ready[i].base, .size = ready[i].size, .opaque = r,
                            .read = ready_read, .write = ready_write };

        r->what = &ready[i];
        if (!add(p, &d))
            return false;
    }
    return true;
}

/* The memory of a device as it sees it, from its "iommus". */
static struct dma dma_of(struct phone *p, int node)
{
    int smmu = tree_by_phandle(&p->tree, tree_cell(&p->tree, node, "iommus", 0, 0));

    return (struct dma){ .bus = &p->m->bus, .smmu = smmu < 0 ? NULL : p->smmus[smmu],
                         .stream = tree_cell(&p->tree, node, "iommus", 1, 0) };
}

static bool add_security(struct phone *p)
{
    p->gsa = (struct gsa){ .dma = dma_of(p, tree_compatible(&p->tree, -1, "google,gs101-gsa-v1")),
                           .verbose = p->m->verbose };
    return true;
}

static void power_written(void *phone, unsigned node, uint64_t value)
{
    struct phone *p = phone;

    if (node == p->ufs_power)
        ufs_power(&p->ufs, value != 0);
}

static uint64_t milliseconds(void *machine)
{
    return machine_time(machine) / (CNTFRQ / 1000);
}

static bool add_frequencies(struct phone *p)
{
    struct device levels = frequencies_levels(&p->frequencies), cores = frequencies_cores(&p->frequencies), votes;
    struct device temperatures = thermal_tables(), statistics = statistics_device(&p->statistics);

    p->statistics.now = milliseconds;
    p->statistics.clock = p->m;
    return add(p, &statistics) && add(p, &levels) && add(p, &cores) && add(p, &temperatures) &&
           (!frequencies_votes(&p->frequencies, &p->tree, &votes) || add(p, &votes));
}

/* What it keeps is next to the storage. */
static bool add_titan(struct phone *p)
{
    char *name = allocate(p, strlen(p->m->extras.storage) + sizeof(".titan"));

    strcpy(name, p->m->extras.storage);
    strcat(name, ".titan");
    if (!titan_init(&p->titan, name))
        fprintf(stderr, "g6emu: %s: cannot be used: the Titan chip will forget everything\n", name);
    p->titan.verbose = p->m->verbose;
    p->titan.now = milliseconds;
    p->titan.clock = p->m;
    p->gsa.titan = &p->titan;
    return true;
}

static bool add_storage(struct phone *p)
{
    const struct tree *t = &p->tree;
    int node = tree_compatible(t, -1, "google,ufshc"), domain;
    uint64_t base, size;
    char path[64];

    if (node < 0)
        return true;
    if (!ufs_init(&p->ufs, p->m->extras.storage) || !add_titan(p))
        return false;
    p->ufs.verbose = p->m->verbose;
    p->ufs.dma = dma_of(p, node);
    p->ufs.line = interrupt(p, node, 0);
    for (unsigned i = 0; i < UFS_QUEUES; i++)
        p->ufs.queue_line[i] = interrupt(p, node, 1 + i);
    for (unsigned i = 0; i < UFS_PARTS; i++) {
        struct device d;

        if (!tree_registers(t, node, i, &base, &size))
            continue;
        d = ufs_device(&p->ufs, i, base);
        if (!add(p, &d))
            return false;
    }
    /* The second of its power domains is the one that turns it on. */
    domain = tree_by_phandle(t, tree_cell(t, node, "power-domains", 1, 0));
    if (domain >= 0 && tree_string(t, domain, "mbfs-node-name")) {
        snprintf(path, sizeof(path), "syspm/clients/vm1/%s", tree_string(t, domain, "mbfs-node-name"));
        p->ufs_power = cpm_file(&p->cpm, path);
    }
    p->cpm.written = power_written;
    p->cpm.owner = p;
    return trusty_init(&p->trusty, p->m, p->ufs.file);
}

uint64_t phone_tick(struct phone *p)
{
    return p->sst.m ? sst_update(&p->sst) : UINT64_MAX;
}

bool phone_init(struct phone *p, struct machine *m, const uint8_t *tree, size_t length)
{
    uint8_t *copy;

    p->m = m;
    copy = memcpy(allocate(p, length), tree, length);
    if (!tree_read(&p->tree, copy, length)) {
        fprintf(stderr, "g6emu: the device tree is damaged\n");
        return false;
    }
    p->aggregators = allocate(p, p->tree.nnodes * sizeof(*p->aggregators));
    p->mailboxes = allocate(p, p->tree.nnodes * sizeof(*p->mailboxes));
    p->smmus = allocate(p, p->tree.nnodes * sizeof(*p->smmus));
    return add_aggregators(p) && add_mailboxes(p) && add_power_manager(p) && add_smmus(p) &&
           add_spmi(p) && add_timer(p) && add_frequencies(p) && add_security(p) && add_storage(p) && add_ready(p) &&
           (!m->extras.log || logs_open(m->extras.log));
}

void phone_free(struct phone *p)
{
    logs_close();
    cpm_free(&p->cpm);
    ufs_free(&p->ufs);
    titan_free(&p->titan);
    trusty_free(&p->trusty);
    tree_free(&p->tree);
    for (unsigned i = 0; i < p->nmemory; i++)
        free(p->memory[i]);
    free(p->memory);
    *p = (struct phone){ 0 };
}

bool phone_call(struct phone *p, uint32_t function, uint64_t x[4])
{
    switch (function) {
    case 0x82000701: case 0x82000702:           /* power domains and clocks: always on */
    case 0x8300000e: case 0x8300000f: case 0x83000010: case 0x83000011:     /* about the SMMUs */
        x[0] = x[1] = 0;
        return true;
    }
    if (p->m->verbose)
        fprintf(stderr, "g6emu: unknown firmware call %08x (%llx, %llx, %llx)\n", function,
                (unsigned long long)x[1], (unsigned long long)x[2], (unsigned long long)x[3]);
    return false;
}
