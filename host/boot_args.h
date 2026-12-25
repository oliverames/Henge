#ifndef HENGEVM_BOOT_ARGS_H
#define HENGEVM_BOOT_ARGS_H

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "vmapple.h"

/* What vm.c reads from the guest's boot_args: the boot screen, and the device tree for HV_ADT_PATCH. The guest's
   CPUs may write them at any time, so each field is loaded once and only that value is checked and used. */

/* Widths and heights a boot screen may have, and the bytes a row may have beyond its pixels: a 16 KB page, more
   than any alignment iBoot gives a row. */
#define HV_BOOT_SCREEN_MAX 8192
#define HV_BOOT_ROW_SLACK 0x4000

typedef struct HvBootScreen {
    uint64_t offset; /* of the pixels, in RAM */
    uint32_t width, height, stride;
} HvBootScreen;

/* The Video part of the boot_args at `args`: 0 if it is a 32-bit screen that lies in RAM, or -1. */
static inline int hv_boot_screen(const uint8_t *args, uint64_t ram_size, HvBootScreen *s) {
    const volatile uint64_t *q = (const volatile uint64_t *)args;
    uint64_t base = q[5], row = q[7], w = q[8], h = q[9], depth = q[10];
    if (w < 320 || w > HV_BOOT_SCREEN_MAX || h < 200 || h > HV_BOOT_SCREEN_MAX || (depth & 0xff) != 32) return -1;
    if (row < w * 4 || row > w * 4 + HV_BOOT_ROW_SLACK || base < VMAPPLE_MEM) return -1;
    uint64_t offset = base - VMAPPLE_MEM, bytes = row * h;
    if (bytes > ram_size || offset > ram_size - bytes) return -1;
    *s = (HvBootScreen){.offset = offset, .width = (uint32_t)w, .height = (uint32_t)h, .stride = (uint32_t)row};
    return 0;
}

typedef struct HvBootTree {
    uint64_t offset; /* in RAM */
    uint32_t len;
    uint64_t room; /* to the end of the tree's last 16 KB page */
} HvBootTree;

/* The device tree of the page at `args`: 0 if that is a boot_args whose tree lies in RAM, or -1. */
static inline int hv_boot_tree(const uint8_t *args, uint64_t ram_size, HvBootTree *t) {
    const volatile uint16_t *h = (const volatile uint16_t *)args;
    const volatile uint64_t *q = (const volatile uint64_t *)args;
    uint16_t revision = h[0], version = h[1];
    if (revision < 2 || revision > 3 || version < 1 || version > 3) return -1;
    uint64_t virt = q[1], phys = q[2], mem = q[3], tree = q[12];
    uint32_t len = *(const volatile uint32_t *)(args + 0x68);
    if (virt >> 40 != 0xfffffe || phys < VMAPPLE_MEM || phys >= VMAPPLE_MEM + ram_size || mem == 0 || mem > ram_size) return -1;
    uint64_t pa = tree - virt + phys;
    if (tree < virt || pa < VMAPPLE_MEM || len < 8 || len > ram_size || pa - VMAPPLE_MEM > ram_size - len) return -1;
    t->offset = pa - VMAPPLE_MEM;
    t->len = len;
    t->room = ((pa + len + 0x3fff) & ~0x3fffull) - pa;
    if (t->room > ram_size - t->offset) t->room = ram_size - t->offset;
    return 0;
}

/* Experiment (HV_ADT_PATCH="node/prop=value,..."): u32 values put into the guest's device tree while the kernel
   is young, before IOKit copies it into the registry. For the screen's shape: on a MacBook Pro, /product has
   display-corner-radius and partially-occluded-display, which WindowServer builds the display's shape from; a
   virtual Mac's tree has display-corner-radius (0) on /chosen and no partially-occluded-display. A property already
   in the tree, with room for a u32, is changed in place; one marked + (+product/partially-occluded-display=1) is
   added if missing, into the slack left in the tree's last 16 KB page.
   Apple's device tree: node {u32 properties, u32 children, properties, children}; property {char name[32], u32
   length (top bit a flag), value padded to 4}. boot_args has deviceTreeP (a kernel address) at +0x60 and its length
   at +0x68. */
#define HV_ADT_DEPTH 64 /* levels of nodes; Apple's trees have fewer than 10 */
static inline uint32_t adt_u32(const uint8_t *p) { return *(const volatile uint32_t *)p; }

static inline int adt_skip(const uint8_t *dt, uint64_t len, uint64_t at, uint64_t *next, int depth) {
    if (depth > HV_ADT_DEPTH || at + 8 > len) return -1;
    uint32_t nprops = adt_u32(dt + at), nkids = adt_u32(dt + at + 4);
    at += 8;
    for (uint32_t i = 0; i < nprops; i++) {
        if (at + 36 > len) return -1;
        at += 36 + ((adt_u32(dt + at + 32) & 0x7fffffff) + 3) / 4 * 4;
    }
    for (uint32_t i = 0; i < nkids; i++)
        if (adt_skip(dt, len, at, &at, depth + 1)) return -1;
    *next = at;
    return 0;
}

/* The property's value in the child of the root called `node`, or NULL; with `node_at`, where that node starts
   (also when it lacks the property). */
static inline uint8_t *adt_find(uint8_t *dt, uint64_t len, const char *node, const char *prop, uint32_t *plen, uint64_t *node_at_out) {
    if (len < 8) return NULL;
    uint32_t nprops = adt_u32(dt), nkids = adt_u32(dt + 4);
    uint64_t at = 8;
    for (uint32_t i = 0; i < nprops; i++) {
        if (at + 36 > len) return NULL;
        at += 36 + ((adt_u32(dt + at + 32) & 0x7fffffff) + 3) / 4 * 4;
    }
    for (uint32_t k = 0; k < nkids; k++) {
        uint64_t node_at = at, p = at + 8, next;
        if (p > len) return NULL;
        uint32_t n = adt_u32(dt + at);
        uint8_t *found = NULL;
        int named = 0;
        for (uint32_t i = 0; i < n && p + 36 <= len; i++) {
            uint32_t l = adt_u32(dt + p + 32) & 0x7fffffff;
            if (!strncmp((char *)dt + p, "name", 32) && p + 36 + l <= len && !strncmp((char *)dt + p + 36, node, l)) named = 1;
            if (!strncmp((char *)dt + p, prop, 32) && p + 36 + l <= len) found = dt + p + 36, *plen = l;
            p += 36 + (l + 3) / 4 * 4;
        }
        if (named) {
            if (node_at_out) *node_at_out = node_at;
            return found;
        }
        if (adt_skip(dt, len, node_at, &next, 1)) return NULL;
        at = next;
    }
    return NULL;
}

/* A u32 property added to a node, as its first: the rest of the tree moves up 40 bytes. Only into slack: the zeros
   between the last node's end and the length boot_args gives (iBoot rounds it up), or failing that between the length
   and its 16 KB page's end, when boot_args gets the new length. */
static inline int adt_add(uint8_t *dt, uint32_t *dtlen, uint64_t room, uint64_t node_at, const char *prop, uint32_t value) {
    uint64_t len = *dtlen, at = node_at + 8, used;
    if (adt_skip(dt, len, 0, &used, 0) || at > used) return -1;
    for (uint64_t i = used; i < len && i < used + 40; i++)
        if (dt[i]) return -1; /* not slack after all */
    if (used + 40 > (room > len ? room : len)) return -1;
    memmove(dt + at + 40, dt + at, used - at);
    memset(dt + at, 0, 32);
    strncpy((char *)dt + at, prop, 31);
    *(uint32_t *)(dt + at + 32) = 4;
    *(uint32_t *)(dt + at + 36) = value;
    *(uint32_t *)(dt + node_at) += 1;
    if (used + 40 > len) *dtlen = (uint32_t)(used + 40);
    return 0;
}

/* Applies HV_ADT_PATCH's items to a tree of *dtlen bytes, which grows into `room` when an added property needs it. */
static inline void hv_adt_patch(uint8_t *dt, uint32_t *dtlen, uint64_t room, const char *spec) {
    char buf[512];
    snprintf(buf, sizeof buf, "%s", spec);
    for (char *save, *item = strtok_r(buf, ",", &save); item; item = strtok_r(NULL, ",", &save)) {
        char node[64], prop[33];
        unsigned value;
        int add = *item == '+'; /* +node/prop=value: added if the tree lacks it */
        if (sscanf(item + add, "%63[^/]/%31[^=]=%i", node, prop, (int *)&value) != 3) continue;
        uint32_t l = 0, before = *dtlen;
        uint64_t node_at = 0;
        uint8_t *v = adt_find(dt, *dtlen, node, prop, &l, &node_at);
        if (!v && add && node_at) {
            if (adt_add(dt, dtlen, room, node_at, prop, value) == 0) {
                fprintf(stderr, "hengevm: adt patch: /%s %s added = %u (tree %u -> %u bytes)\n", node, prop, value, before, *dtlen);
            } else {
                uint64_t used = 0;
                adt_skip(dt, *dtlen, 0, &used, 0);
                fprintf(stderr, "hengevm: adt patch: no room to add /%s %s (tree %u bytes, %llu in nodes, page end %llu)\n", node, prop,
                        *dtlen, (unsigned long long)used, (unsigned long long)room);
            }
            continue;
        }
        if (!v || l < 4) {
            fprintf(stderr, "hengevm: adt patch: /%s %s not in the guest's tree (%s)\n", node, prop, v ? "too short" : "missing");
            continue;
        }
        uint32_t was = *(uint32_t *)v;
        *(uint32_t *)v = value;
        fprintf(stderr, "hengevm: adt patch: /%s %s %u -> %u\n", node, prop, was, value);
    }
}

#endif
