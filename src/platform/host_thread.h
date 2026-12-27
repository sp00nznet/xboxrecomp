/* A host thread made with pthread_create, not CreateThread, onto the
 * process's CPUs (win32_compat.c). On Linux a new thread copies its
 * creator's CPU mask, and a creator in the det ring sits on the ring's one
 * CPU (det_affinity, kernel_guest_det.c) or a guest thread on its core
 * (RECOMP_GUEST_CPUS): a network, force-feedback or raster thread it
 * started would share that CPU with the whole ring. CreateThread already
 * resets the mask, as Win32 does; these threads call xbox_HostThreadStart
 * first (the debug samplers and trace threads too). Elsewhere a new thread
 * starts on every CPU, and it does nothing.
 * The symbol is weak so a library linked without the runtime (a ctest of
 * the net code alone) still links, and then has nothing to undo. */
#ifndef XBOXRECOMP_HOST_THREAD_H
#define XBOXRECOMP_HOST_THREAD_H

#if defined(__linux__)
void xbox_HostThreadUnpin(void) __attribute__((weak));

static inline void xbox_HostThreadStart(void)
{
    if (xbox_HostThreadUnpin)
        xbox_HostThreadUnpin();
}
#else
static inline void xbox_HostThreadStart(void)
{
}
#endif

#endif
