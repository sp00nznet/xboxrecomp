/* cost_gen.c's entries (the benchmark's stand-in for generated code). */
#ifndef COST_GEN_H
#define COST_GEN_H

#include <stdint.h>

#include "recomp_hook.h"

#define COST_VA_NONE    0x00010000u
#define COST_VA_DORMANT 0x00020000u
#define COST_VA_RUNNING 0x00030000u
#define COST_NSLOTS 3

extern struct recomp_hook_slot cost_slots[COST_NSLOTS];
extern volatile uint32_t cost_counter;

void cost_body(void);
void cost_direct(void);         /* the body called directly, no slot */
void cost_slot_none(void);      /* a slot no mod hooked */
void cost_slot_dormant(void);   /* hooked by a mod inited dormant */
void cost_slot_running(void);   /* hooked by a running mod, empty pre and post */

#endif /* COST_GEN_H */
