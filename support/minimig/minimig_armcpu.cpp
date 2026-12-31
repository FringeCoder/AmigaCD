// The ARM CPU option. MEASUREMENT BUILD -- see docs/arm-cpu-plan.md.
//
// A 68020 runs on the ARM and drives the Amiga's bus through the core's bus
// proxy; Main only decides when it runs. There are two programs for it, and
// both take the same settings:
//   /media/fat/armcpu-jit  tools/armuae, Amiberry's JIT: ~23 times a 68030
//                          in SysInfo. Used when it is installed.
//   /media/fat/armcpu      tools/armcpu, an interpreter (Musashi): slower than
//                          the core's own 68020. Used when the JIT is not.
// It is a separate process, not a thread of Main, for two reasons. It takes
// ARM core 0, away from Main (the interpreter for itself: its -R moves
// interrupts and tasks to core 1, where Main lives anyway). And whatever way it
// ends it gives the bus back to the fx68k on its own (atexit and fatal-signal
// handlers in both), so a Main that crashes or is replaced cannot leave the
// Amiga held.
//
// The core is told "68000" while the ARM CPU is selected (minimig_ConfigCPU):
// the proxy replaces the fx68k's pins, so it only works on that path.

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "minimig_armcpu.h"
#include "minimig_config.h"
#include "minimig_profile.h"
#include "../../file_io.h"
#include "../../user_io.h"
#include "../../spi.h"

static const char *const ARMCPU_JIT = "/media/fat/armcpu-jit";
static const char *const ARMCPU_BIN = "/media/fat/armcpu";
static const char *const ARMCPU_PID = "/tmp/armcpu.pid";
static const char *const ARMCPU_LOG = "/tmp/armcpu.log";

// Word 8 of UIO_GET_VMODE on a core with the bus proxy (hps_ext.v).
#define ARMCPU_PROXY_MAGIC 0xA5C1

bool armcpu_has_jit()
{
	return !access(ARMCPU_JIT, X_OK);
}

bool armcpu_core_has_proxy()
{
	// An access to the bridge with nothing behind it hangs the ARM, so Main
	// cannot probe it: the core has to say it carries the proxy, over SPI.
	// Only our cores are asked (is_minimig() == 2: the core answered 1 to
	// UIO_GET_VMODE, which a stock Minimig does not). A build from before
	// the proxy answers 0 at word 8. This used to be a check for "lwbridge"
	// in the core's path, from when the proxy was a measurement build.
	//
	// Asked once per process: a core load re-execs Main, so a new core is
	// always asked afresh.
	static int has_proxy = -1;
	if (has_proxy < 0)
	{
		has_proxy = 0;
		if (is_minimig() == 2)
		{
			spi_uio_cmd_cont(UIO_GET_VMODE);
			uint16_t w = 0;
			for (int i = 1; i <= 8; i++) w = spi_w(0);
			DisableIO();
			has_proxy = (w == ARMCPU_PROXY_MAGIC);
			printf("armcpu: core %s the bus proxy (GET_VMODE word 8 = %04X)\n",
			       has_proxy ? "has" : "does not have", w);
		}
	}
	return has_proxy && (armcpu_has_jit() || !access(ARMCPU_BIN, X_OK));
}

bool armcpu_wanted()
{
	return minimig_config.armcpu == 1 && armcpu_core_has_proxy();
}

// Fast RAM row index: memory bits 5-4, and bit 7 as bit 2 (menu.cpp).
static int fast_index(unsigned char memory)
{
	return ((memory >> 4) & 0x03) | ((memory & 0x80) >> 5);
}

unsigned char armcpu_core_memory(unsigned char memory)
{
	return armcpu_wanted() ? (unsigned char)(memory & ~0xB0) : memory;
}

// armcpu's board in MB, from the Fast RAM row: none, 2, 4, 8. The Zorro III
// sizes become 8: the ARM CPU's address bus is 24 bits, as on an EC020.
static int armcpu_fast_mb()
{
	static const int mb[8] = { 0, 2, 4, 8, 8, 8, 8, 8 };
	return mb[fast_index(minimig_config.memory)];
}

static pid_t armcpu_pid()
{
	FILE *f = fopen(ARMCPU_PID, "r");
	if (!f) return 0;
	int pid = 0;
	if (fscanf(f, "%d", &pid) != 1) pid = 0;
	fclose(f);
	if (pid <= 0) return 0;

	// still that process, and still armcpu (or armcpu-jit)
	char path[64], cmd[256] = {};
	snprintf(path, sizeof(path), "/proc/%d/cmdline", pid);
	FILE *c = fopen(path, "r");
	if (!c) return 0;
	size_t n = fread(cmd, 1, sizeof(cmd) - 1, c);
	fclose(c);
	cmd[n] = 0;
	return strstr(cmd, "armcpu") ? (pid_t)pid : 0;
}

void armcpu_stop()
{
	pid_t pid = armcpu_pid();
	if (pid)
	{
		// SIGTERM: armcpu finishes the slice, gives the bus back and undoes
		// -R. It is never killed outright, which would leave the Amiga held.
		kill(pid, SIGTERM);
		for (int i = 0; i < 300 && !kill(pid, 0); i++)
		{
			struct timespec ts = { 0, 10 * 1000 * 1000 };
			nanosleep(&ts, NULL);
		}
		if (!kill(pid, 0)) printf("armcpu: pid %d did not stop on SIGTERM\n", pid);
		else printf("armcpu: stopped\n");
	}
	unlink(ARMCPU_PID);
}

static void armcpu_start()
{
	char rom[1024];
	snprintf(rom, sizeof(rom), "%s", getFullPath(minimig_config.kickstart));
	char fast_mb[8];
	snprintf(fast_mb, sizeof(fast_mb), "%d", armcpu_fast_mb());
	// Where armcpu's board goes in exec's memory list. Fast RAM first (-P)
	// everywhere but on a CD32: its cd.device gives Akiko MEMF_PUBLIC
	// buffers, which must be chip RAM for Akiko's DMA, so there the board
	// goes behind chip RAM (-B) and only takes what chip RAM cannot.
	const bool cd32 = amigacd_system() == AMIGACD_SYS_CD32;
	const char *fast_order = cd32 ? "-B" : "-P";
	const bool jit = armcpu_has_jit();
	// The machine's slow RAM (memory bits 3-2, in 512 KB): the JIT keeps it in
	// ARM memory as well, for an A500 that has no fast RAM. The core keeps its
	// own, unused behind it.
	char slow_kb[8];
	snprintf(slow_kb, sizeof(slow_kb), "%d", ((minimig_config.memory >> 2) & 0x03) * 512);

	// Two forks, so the process armcpu runs in is no child of Main's to reap.
	pid_t first = fork();
	if (first < 0) { printf("armcpu: fork: %s\n", strerror(errno)); return; }
	if (first == 0)
	{
		setsid();
		pid_t second = fork();
		if (second != 0) _exit(second < 0);

		FILE *p = fopen(ARMCPU_PID, "w");
		if (p) { fprintf(p, "%d\n", getpid()); fclose(p); }

		// Main has only just released the reset, and the core holds its own
		// for four more frames (minimig_syscontrol counts sof), ~80 ms at
		// 50 Hz. Kickstart on the ARM sizes chip RAM within that time, while
		// the chip bus is still in reset, and found 512 KB of 2 MB on a CD32
		// (2026-11-26): too little to boot. So wait well past it, here in the
		// child, where Main is not held up.
		struct timespec settle = { 0, 250 * 1000 * 1000 };
		nanosleep(&settle, NULL);
		// A stop or restart in the meantime cannot see this process (its
		// command line is not armcpu's yet): it removes or rewrites the pid
		// file instead, and this one then does not start.
		int mine = 0;
		p = fopen(ARMCPU_PID, "r");
		if (p) { if (fscanf(p, "%d", &mine) != 1) mine = 0; fclose(p); }
		if (mine != getpid()) _exit(0);

		int fd = open(ARMCPU_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0644);
		if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); close(fd); }
		// -f: their own guard looks for "lwbridge" in the core's path.
		// armcpu_core_has_proxy() has asked the core itself, which is the
		// check that guard stands in for. A core that answers also has the
		// flat window and the chip RAM mirror the JIT needs: AmigaCD_MiSTer
		// a9bdc89 (both) is an ancestor of 2e5ce33 (the answer).
		//
		// The JIT: -j its translation cache in KB, -E the CD32's extended
		// ROM from a copy in ARM memory. No -R: see armuae.cpp.
		if (jit)
			execl(ARMCPU_JIT, "armcpu-jit", "-b", "-f", fast_order, "-F", fast_mb, "-S", slow_kb,
			      "-C", "68020", "-j", "8192", "-t", "0", "-q", "-r", rom,
			      cd32 ? "-E" : (char *)NULL, (char *)NULL);
		execl(ARMCPU_BIN, "armcpu", "-f", "-c", "0", "-R", fast_order, "-m", "6", "-F", fast_mb,
		      "-C", "68020", "-t", "0", "-q", "-r", rom, (char *)NULL);
		_exit(127);
	}
	waitpid(first, NULL, 0);
	printf("armcpu: %s started on %s, fast RAM %s MB (%s)\n", jit ? "the JIT" : "the interpreter", rom, fast_mb, fast_order);
}

void armcpu_sync()
{
	bool running = armcpu_pid() != 0;
	if (armcpu_wanted() && !running) armcpu_start();
	else if (!armcpu_wanted() && running) armcpu_stop();
}

void armcpu_restart()
{
	// Asks the core here, at config load and reset, outside any other SPI
	// transaction. Later callers (the OSD, fmv_poll inside the IDE wait loop)
	// only read the cached answer.
	armcpu_core_has_proxy();
	armcpu_stop();
	if (armcpu_wanted()) armcpu_start();
}
