#ifndef MINIMIG_ARMCPU_H
#define MINIMIG_ARMCPU_H

// The ARM CPU option: a 68020 run on the ARM, driving the Amiga's bus through
// the core's 68000 bus proxy -- by tools/armuae's JIT if it is installed, by
// tools/armcpu's interpreter if not. MEASUREMENT BUILD -- see
// docs/arm-cpu-plan.md. Only a core with the proxy can run it.

// The core in the FPGA has the bus proxy behind the lightweight bridge, and
// one of the two programs is installed.
bool armcpu_core_has_proxy();

// The JIT is installed, so it is the one that runs.
bool armcpu_has_jit();

// Whether minimig_config asks for the ARM CPU AND the core can run it.
bool armcpu_wanted();

// The memory byte the core is sent. With the ARM CPU on, the core's own
// Zorro II fast RAM is left out: armcpu brings its own board, sized by the
// same Fast RAM setting, and two boards do not fit in the 8 MB Zorro II
// space (the CD32 Kickstart never gets out of its autoconfig loop).
unsigned char armcpu_core_memory(unsigned char memory);

// Start armcpu if it is wanted and not running, stop it if it is running and
// not wanted. Cheap when nothing changes.
void armcpu_sync();

// A machine reset: a running armcpu is restarted, so the 68000 on the ARM
// cold-starts with the chipset (armcpu resets it as it starts).
void armcpu_restart();

// Stop it whatever the config says: before another core is loaded, whose
// FPGA has nothing behind the bridge for armcpu to talk to.
void armcpu_stop();

#endif
