// tiramisu/src/guest/delayimp32.c
// Minimal x86 delay-load helper for the M7 Phase 1 gate guest.
// lld-link /DELAYLOAD references __delayLoadHelper2 (stdcall, @8); the real
// helper lives in the MSVC CRT (delayimp.lib). This freestanding guest has
// no CRT, so it provides its own. The loader arms PE32 delay imports as
// lazy traps and resolves them at first dispatch (delay_load.h), so this
// guest helper is still never called through the delay IAT. If it ever
// runs it returns NULL (load failed) — fail-visible, never fake success.
typedef unsigned int u32;
void* __stdcall __delayLoadHelper2(void* desc, void* addr) {
  (void)desc; (void)addr;
  return 0;
}
