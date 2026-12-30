/*
 * rawslot.c — Dedicated minimal TLS slot library (librawslot.so) for Linux ARM64.
 *
 * Mirrors apksim/native/linux/rawslot.c:
 * On Linux ARM64 with glibc, TPIDR_EL0 is owned by glibc's TCB. Loaded OHOS musl
 * libraries that issue raw `mrs xN, tpidr_el0` or raw syscall thunks need a fast
 * per-thread pointer slot reachable at a fixed offset from TPIDR_EL0 (`initial-exec`).
 *
 * Putting this single pointer in its own tiny shared library ensures glibc's scarce
 * late-dlopen static TLS surplus is not exhausted by the main ELF loader's buffers.
 */

static __thread void *g_hapsim_raw_slot __attribute__((tls_model("initial-exec")));

void **hapsim_raw_slot(void) {
    return &g_hapsim_raw_slot;
}
