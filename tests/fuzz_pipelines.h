#pragma once
#include <stdint.h>

/* Pipelines as the guest's driver sends them, made by this machine's Metal for fuzz_devices.c. */
enum { FUZZ_VERTEX, FUZZ_FRAGMENT, FUZZ_KERNEL, FUZZ_PATCH, FUZZ_TILE, FUZZ_FUNCTIONS };
typedef struct {
    uint8_t library[FUZZ_FUNCTIONS][16384]; /* one function each */
    uint32_t library_len[FUZZ_FUNCTIONS];
    uint8_t descriptor[4][448];             /* serialized: render, compute, render with patches, tile */
    uint32_t descriptor_len[4];             /* 0 for a tile one this Metal cannot serialize */
} FuzzPipelines;

/* The descriptors name their functions as objects refs[0..4]. 0, or -1 if this Metal cannot. */
int fuzz_pipelines_make(FuzzPipelines *p, const uint32_t refs[FUZZ_FUNCTIONS]);

/* From here on Metal reads only the descriptors in p. Its reader ends the process at others, which nothing outside it can
   tell apart, and the devices' own writes to guest memory can change the ones there. */
void fuzz_pipelines_only(const FuzzPipelines *p);
