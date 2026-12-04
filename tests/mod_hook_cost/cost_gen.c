/*
 * cost_gen.c - what the generated code holds for the benchmark: one lifted
 * body and four entries to it, as recomp_hook_slots.c writes them (a slot
 * table and a RECOMP_HOOK_CALL around the body). In its own file, so the
 * calls from test_main.c are real calls, as a lifted caller's are.
 */
#include "recomp_hook.h"
#include "cost_gen.h"

#include <stdint.h>

volatile uint32_t cost_counter;

struct recomp_hook_slot cost_slots[COST_NSLOTS] = {
    { COST_VA_NONE, 0u, 0, 0, NULL },
    { COST_VA_DORMANT, 0u, 0, 0, NULL },
    { COST_VA_RUNNING, 0u, 0, 0, NULL },
};
RECOMP_HOOK_SLOTS(cost_slots, COST_NSLOTS)

/* A small lifted body: one guest store. */
void cost_body(void)
{
    cost_counter++;
}

void cost_direct(void)
{
    cost_body();
}

void cost_slot_none(void)
{
    RECOMP_HOOK_CALL(&cost_slots[0], cost_body);
}

void cost_slot_dormant(void)
{
    RECOMP_HOOK_CALL(&cost_slots[1], cost_body);
}

void cost_slot_running(void)
{
    RECOMP_HOOK_CALL(&cost_slots[2], cost_body);
}
