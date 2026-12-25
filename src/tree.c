#include "tree.h"

#include <endian.h>
#include <stdlib.h>
#include <string.h>

enum { BEGIN_NODE = 1, END_NODE = 2, PROP = 3, NOP = 4, END = 9 };
enum { HEADER = 40, MAX_DEPTH = 64 };
#define MAGIC 0xd00dfeedu

static uint32_t get32(const uint8_t *p)
{
    uint32_t v;

    memcpy(&v, p, 4);
    return be32toh(v);
}

/* Go through the tree, storing what is found if there is a place for it. */
static bool walk(struct tree *t, const uint8_t *p, const uint8_t *stop, const char *strings, uint32_t nstrings)
{
    int path[MAX_DEPTH];
    unsigned depth = 0;

    t->nnodes = t->nproperties = 0;
    while (stop - p >= 4) {
        uint32_t token = get32(p);

        p += 4;
        if (token == BEGIN_NODE) {
            size_t n = strnlen((const char *)p, (size_t)(stop - p));

            if (n == (size_t)(stop - p) || depth == MAX_DEPTH)
                return false;
            if (t->nodes)
                t->nodes[t->nnodes] = (struct tree_node){
                    .name = (const char *)p, .parent = depth ? path[depth - 1] : -1, .first = t->nproperties,
                };
            path[depth++] = (int)t->nnodes++;
            p += (n + 4) & ~(size_t)3;
        } else if (token == END_NODE) {
            if (!depth--)
                return false;
        } else if (token == PROP) {
            uint32_t n, name;

            if (stop - p < 8 || !depth)
                return false;
            n = get32(p);
            name = get32(p + 4);
            p += 8;
            if (n > (size_t)(stop - p) || name >= nstrings)
                return false;
            if (t->nodes) {
                struct tree_node *node = &t->nodes[path[depth - 1]];

                t->properties[t->nproperties] = (struct tree_property){ strings + name, p, n };
                node->count++;
                if (n == 4 && !strcmp(strings + name, "phandle"))
                    node->phandle = get32(p);
            }
            t->nproperties++;
            p += ((size_t)n + 3) & ~(size_t)3;
        } else if (token == END) {
            return !depth && t->nnodes;
        } else if (token != NOP) {
            return false;
        }
    }
    return false;
}

bool tree_read(struct tree *t, const uint8_t *data, size_t length)
{
    uint32_t structure, strings, nstrings, nstructure;

    *t = (struct tree){ 0 };
    if (length < HEADER || get32(data) != MAGIC)
        return false;
    structure = get32(data + 8);
    strings = get32(data + 12);
    nstrings = get32(data + 32);
    nstructure = get32(data + 36);
    if (structure > length || nstructure > length - structure || strings > length ||
        nstrings > length - strings || !nstrings || data[strings + nstrings - 1])
        return false;
    /* Once to count, once to store. */
    if (!walk(t, data + structure, data + structure + nstructure, (const char *)data + strings, nstrings))
        return false;
    t->nodes = calloc(t->nnodes, sizeof(*t->nodes));
    t->properties = calloc(t->nproperties + 1, sizeof(*t->properties));
    if (!t->nodes || !t->properties) {
        tree_free(t);
        return false;
    }
    return walk(t, data + structure, data + structure + nstructure, (const char *)data + strings, nstrings);
}

void tree_free(struct tree *t)
{
    free(t->nodes);
    free(t->properties);
    *t = (struct tree){ 0 };
}

const uint8_t *tree_value(const struct tree *t, int node, const char *name, uint32_t *length)
{
    if (node < 0)
        return NULL;
    for (unsigned i = 0; i < t->nodes[node].count; i++) {
        const struct tree_property *p = &t->properties[t->nodes[node].first + i];

        if (!strcmp(p->name, name)) {
            if (length)
                *length = p->length;
            return p->value;
        }
    }
    return NULL;
}

bool tree_has(const struct tree *t, int node, const char *name)
{
    return tree_value(t, node, name, NULL) != NULL;
}

uint32_t tree_cell(const struct tree *t, int node, const char *name, unsigned i, uint32_t otherwise)
{
    uint32_t length;
    const uint8_t *v = tree_value(t, node, name, &length);

    return v && length / 4 > i ? get32(v + 4 * i) : otherwise;
}

const char *tree_string(const struct tree *t, int node, const char *name)
{
    uint32_t length;
    const uint8_t *v = tree_value(t, node, name, &length);

    return v && length && !v[length - 1] ? (const char *)v : NULL;
}

int tree_by_phandle(const struct tree *t, uint32_t phandle)
{
    for (unsigned i = 0; phandle && i < t->nnodes; i++)
        if (t->nodes[i].phandle == phandle)
            return (int)i;
    return -1;
}

int tree_compatible(const struct tree *t, int after, const char *compatible)
{
    for (int i = after + 1; i < (int)t->nnodes; i++) {
        uint32_t length;
        const char *v = (const char *)tree_value(t, i, "compatible", &length);
        const char *status = tree_string(t, i, "status");

        if (!v || !length || v[length - 1] || (status && strcmp(status, "okay") && strcmp(status, "ok")))
            continue;
        for (const char *p = v; p < v + length; p += strlen(p) + 1)
            if (!strcmp(p, compatible))
                return i;
    }
    return -1;
}

bool tree_registers(const struct tree *t, int node, unsigned n, uint64_t *base, uint64_t *size)
{
    uint32_t length;
    const uint8_t *v = tree_value(t, node, "reg", &length);

    if (!v || length / 16 <= n)
        return false;
    v += 16 * n;
    *base = (uint64_t)get32(v) << 32 | get32(v + 4);
    *size = (uint64_t)get32(v + 8) << 32 | get32(v + 12);
    return true;
}

static unsigned interrupt_cells(const struct tree *t, int controller, uint32_t cells[4], const uint8_t *v,
                                uint32_t length)
{
    uint32_t n = tree_cell(t, controller, "#interrupt-cells", 0, 0);

    if (!n || n > 4 || length / 4 < n)
        return 0;
    for (unsigned i = 0; i < n; i++)
        cells[i] = get32(v + 4 * i);
    return n;
}

unsigned tree_interrupt(const struct tree *t, int node, unsigned n, int *controller, uint32_t cells[4])
{
    uint32_t length, parent = 0;
    const uint8_t *v = tree_value(t, node, "interrupts-extended", &length);
    unsigned used = 0;

    if (v) {
        do {
            v += 4 * used;
            length -= 4 * used;
            if (length < 4 || (*controller = tree_by_phandle(t, get32(v))) < 0)
                return 0;
            v += 4;
            length -= 4;
            used = interrupt_cells(t, *controller, cells, v, length);
        } while (used && n--);
        return used;
    }
    v = tree_value(t, node, "interrupts", &length);
    for (int at = node; v && at >= 0 && !parent; at = t->nodes[at].parent)
        parent = tree_cell(t, at, "interrupt-parent", 0, 0);
    if (!v || (*controller = tree_by_phandle(t, parent)) < 0)
        return 0;
    do {
        v += 4 * used;
        length -= 4 * used;
        used = interrupt_cells(t, *controller, cells, v, length);
    } while (used && n--);
    return used;
}
