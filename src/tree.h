/* Reading a flattened device tree. */
#ifndef G6_TREE_H
#define G6_TREE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct tree_property {
    const char *name;
    const uint8_t *value;
    uint32_t length;
};

struct tree_node {
    const char *name;
    int parent;                         /* -1 for the root */
    unsigned first, count;              /* its properties */
    uint32_t phandle;                   /* 0 if it has none */
};

struct tree {
    struct tree_node *nodes;
    struct tree_property *properties;
    unsigned nnodes, nproperties;
};

/* The data must stay where it is while the tree is used. False if it is damaged. */
bool tree_read(struct tree *t, const uint8_t *data, size_t length);
void tree_free(struct tree *t);

/* A property's value, or NULL. length may be NULL. */
const uint8_t *tree_value(const struct tree *t, int node, const char *name, uint32_t *length);
/* One 32-bit cell of a property, or "otherwise" if there is no such thing. */
uint32_t tree_cell(const struct tree *t, int node, const char *name, unsigned i, uint32_t otherwise);
const char *tree_string(const struct tree *t, int node, const char *name);
bool tree_has(const struct tree *t, int node, const char *name);

int tree_by_phandle(const struct tree *t, uint32_t phandle);
/* The next node after "after" (-1: from the start) that is compatible and not disabled, or -1. */
int tree_compatible(const struct tree *t, int after, const char *compatible);

/* The nth range of a node's registers, for parents with two address and two size cells. */
bool tree_registers(const struct tree *t, int node, unsigned n, uint64_t *base, uint64_t *size);

/*
 * The nth interrupt of a node: the controller's node, and the cells that say which
 * of its inputs it is. Returns the number of cells, or 0 if there is no such interrupt.
 */
unsigned tree_interrupt(const struct tree *t, int node, unsigned n, int *controller, uint32_t cells[4]);

#endif
