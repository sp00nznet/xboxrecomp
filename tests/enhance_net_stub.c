/*
 * enhance_net_stub.c - enhance_net.h for the enhancement layer's tests,
 * which build the layer from its sources with no network and no kernel:
 * no session is ever asked for, so xbox_enhance_init and the menu see a
 * run without netplay, as a player's run without RECOMP_NET is.
 * A test sets enhance_net_stub_asked to start the mods as a session's run
 * does (xbox_mod_init asks enhance_net_asked; net-mods-off).
 */
#include "enhance_net.h"

#include <stdio.h>

void enhance_net_configure(void) {}
void enhance_net_wait_parent(void) {}
int enhance_net_wanted(void) { return 0; }
int enhance_net_stub_asked;
int enhance_net_asked(void) { return enhance_net_stub_asked; }
int enhance_net_state(void) { return ENET_OFF; }
const char *enhance_net_locked(const char *key, int mod_row)
{
    (void)key; (void)mod_row;
    return NULL;
}
void enhance_net_status_text(char *out, size_t n) { snprintf(out, n, "Off"); }
void enhance_net_pause_toggle(void) {}
void enhance_net_leave(void) {}
int enhance_net_desynced(void) { return 0; }
void enhance_net_quit(void) {}
void enhance_net_show_line(int on) { (void)on; }
int enhance_net_line_shown(void) { return 1; }
int enhance_net_exclude(uint32_t lo, uint32_t hi, int mod)
{
    (void)mod;
    return hi > lo ? 0 : -1;
}
int enhance_net_start(int join, const char *addr, int delay, char *why, size_t n)
{
    (void)join; (void)addr; (void)delay;
    snprintf(why, n, "netplay is not in this build");
    return -1;
}
int enhance_net_join_found(const char *addr, int delay, char *why, size_t n)
{
    (void)addr; (void)delay;
    snprintf(why, n, "netplay is not in this build");
    return -1;
}
int enhance_net_browse(struct enhance_net_found *out, int max)
{
    (void)out; (void)max;
    return -1;
}
void enhance_net_browse_stop(void) {}
void enhance_net_set_discover(int on) { (void)on; }
int enhance_net_discover_on(void) { return 0; }
unsigned enhance_net_sim_scale(void) { return 1; }
int enhance_net_own_aspect(void) { return 0; }
void enhance_net_sim_aspect(unsigned *w, unsigned *h)
{
    *w = 0;
    *h = 0;
}
int enhance_net_exclude_aspect(uint32_t lo, uint32_t hi)
{
    (void)lo; (void)hi;
    return -1;
}
