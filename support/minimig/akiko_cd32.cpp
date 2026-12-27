// CD32 Akiko native-mode bridge — Main_MiSTer side (M3 MVP).
//
// Mirrors the WinUAE Akiko CD command interpreter (akiko.cpp @ SHA 2c7f8581)
// in just enough fidelity to boot Cannon Fodder. Talks to the FPGA bridge in
// rtl/akiko_hps_bridge.v via UIO class 0xF400 (io_din[15:9] == 7'b1111_010,
// see hps_ext.v:127). Polled once per frame from user_io.cpp.
//
// Protocol (per hps_ext.v):
//   Status poll: spi_w(0x63) → bit[11] = akiko_req (command framed & ready).
//   Read txn :   spi8(0x62); spi32_w(0xF400); { byte = spi_w(0); }*; DisableIO()
//                ends txn → FPGA pulses cmd_done (releases command framer).
//   Write txn:   spi8(0x61); spi32_w(0xF400); { spi_w(byte); }*; DisableIO()
//                ends txn → FPGA pulses result_done (kicks RX DMA).
// Read and write must NEVER be mixed in the same EnableIO/DisableIO scope.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>   // strcasecmp, for discnames.cfg key matching
#include <stdarg.h>
#include <inttypes.h>
#include <stdbool.h>
#include <sys/stat.h>     // mkdir() for /media/fat/saves/Minimig
#include <errno.h>
#include <unistd.h>       // unlink, fsync, close
#include <fcntl.h>        // open, O_RDONLY, posix_fadvise, POSIX_FADV_WILLNEED
#include <time.h>         // clock_gettime for akiko_diag timestamp
#include <byteswap.h>     // bswap_16 for CDDA big-endian → host conversion
#include <pthread.h>      // prefetch read-ahead worker
#include <sched.h>        // its CPU affinity

#include "../../spi.h"
#include "../../fpga_io.h"     // fpga_spi_fast / fpga_spi_fast_block_write
#include "../../user_io.h"
#include "../../ide.h"
#include "../../ide_cdrom.h"
#include "../../hardware.h"   // GetTimer / CheckTimer
#include "../../menu.h"       // menu_present() — OSD-open save trigger
#include "../chd/mister_chd.h" // mister_chd_read_sector for CDDA pump
#include "../physical_disc/physical_disc.h" // physical CD-ROM drive media
#include "akiko_pace.h"                    // sector delivery floor
#include "akiko_prefetch.h"                // PBX prefetch cache and read-ahead
#include "akiko_framing.h"                 // command frame validity + resync
#include "akiko_discfmt.h"                 // MSF/LBA, BCD, ISO9660 descriptors
#include "minimig_config.h"   // minimig_reset() — used to unblock BIOS stuck
                              // on no-CD splash after a boot-with-no-CD-then-mount.
#include "akiko_cd32.h"
#include "cd_savename.h"

// -----------------------------------------------------------------------------
// Debug gating
// -----------------------------------------------------------------------------
// Forward declaration so the debug macro can use it before its definition.
static void akiko_diag(const char *fmt, ...);

// Verbose per-command/per-status diag (TX/RX byte dumps, status change
// chatter). Costly: every line is a synchronous fopen/fwrite/fclose to
// tmpfs, and once gameplay starts CF generates 200+ of these per second.
// Off in production. (The poll-loop throttle in akiko_cd32_poll is what
// was historically masked by this logging — see comment there.)
//
// Which side a log line belongs on, because getting this wrong cost days:
// akiko_dbg is for HIGH-RATE traces -- per command, per sector, per poll --
// and akiko_diag, which is always on, is for RARE events, above all
// failures. cmd_bad() used to be an akiko_dbg, so in production the core
// could answer the BIOS with CH_ERR_CHECKSUM and leave no trace at all;
// that is precisely why the Chuck Rock command-channel desync stayed
// invisible while it was being hunted through sector data and the PBX
// engine. A rejection is by construction rare, and it is the single thing
// you most want in the log.
#define AKIKO_CD32_DEBUG 0
#if AKIKO_CD32_DEBUG
	// Route through akiko_diag so output reaches /tmp/akiko_dbg.log instead
	// of stdout, which Minimig redirects/silences after init.
	#define akiko_dbg(fmt, ...) akiko_diag("[akiko] " fmt, ##__VA_ARGS__)
#else
	#define akiko_dbg(...) do { } while (0)
#endif

// Bus-trace ring drain. Independent flag because the per-entry logging
// dwarfs everything else (>90% of log volume during gameplay). HOWEVER —
// the drain itself MUST run every poll regardless: the trace ring in
// akiko_hps_bridge appears to back-pressure the CPU when full, so an
// undrained ring stalls CF on dense bus activity (e.g. C2P traffic
// during early boot — observed: CF stuck at lba 33 vs lba 25k+ with
// drain enabled). When this flag is 0 we still drain, just silently.

// -----------------------------------------------------------------------------
// WinUAE-derived constants (akiko.cpp)
// -----------------------------------------------------------------------------

// Bridge address class (matches hps_ext.v:127 → akiko_cs).
#define AKIKO_BRIDGE_ADDR  0xF400

// CDDA audio FIFO sub-channel (Phase 33). hps_ext.v:148 selects cdda_cs on
// io_din[15:9] == 7'b1111001 → 0xF200. Each UIO write byte is one half of
// a 16-bit sample word; cdda.v internally pairs up consecutive 16-bit
// writes into stereo frames {right,left} via its LRCK toggle.
// FIFO depth backpressure surfaces in the status word as cdda_req (bit 8):
// HIGH = FIFO has room for at least one full audio sector (cdda.v:79,
// WRITE_REQ <= AVAILABLE_COUNT >= SECTOR_SIZE = 588 stereo samples).
#define AKIKO_CDDA_ADDR        0xF200
#define AKIKO_CDDA_BYTES       2352      // raw red-book audio frame
#define AKIKO_STATUS_CDDA_REQ  (1u << 8) // hps_ext.v:167, cdda_req

// The same class with io_din[0] set is the FIFO's control word (bit 0 = large
// buffer, bit 1 = flush), and a read on either returns its diagnostics behind a
// 0xCDDA signature: underruns, starves, fill, flags. See rtl/cdda.v.
//
// A core built before the control word existed decodes 0xF201 as the SAMPLE
// stream, so a control write to it would land in the FIFO as one stray
// half-frame and swap left and right for the rest of the play. Every control
// write is therefore gated on having seen the signature first.
#define AKIKO_CDDA_CTL_ADDR    0xF201
#define AKIKO_CDDA_CTL_BIG     0x0001
#define AKIKO_CDDA_CTL_FLUSH   0x0002
#define AKIKO_CDDA_SIG         0xCDDA
#define AKIKO_CDDA_FRAMES      588       // stereo frames per sector

// Status-poll cmd byte. Returns one 16-bit word; bit[11] = akiko_req,
// bit[10] = akiko_sec_req (M4 PBX wants a sector pushed).
#define AKIKO_STATUS_CMD             0x63
#define AKIKO_STATUS_REQ             (1u << 11)
#define AKIKO_STATUS_SEC_REQ         (1u << 10)
// Phase 18: bit[9] = akiko_rx_busy = (cdrom_receive_length != 0). Mirror of
// WinUAE's cdrom_can_return_data() gate: when set, the FPGA RX engine still
// has a queued/in-flight response and we must NOT push another frame, or it
// gets dropped (overwritten in result_buffer before the framer drains it).
#define AKIKO_STATUS_RX_BUSY (1u << 9)

// Sub-channel selector inside the 0xF400 class: io_din[8] = 1 selects the
// sector channel (hps_ext.v:135, akiko_cs_sec). 0xF400 | 0x100 = 0xF500.
#define AKIKO_SECTOR_ADDR  0xF500

// Subcode push sub-channel (io_din[4] = 1 -> akiko_cs_subcode in hps_ext.v).
// 0xF400 | 0x10 = 0xF410. Write-only: Main pushes one 96-byte INTERLEAVED P-W
// subchannel block per CD frame during CDDA play; the FPGA DMAs it to
// (addressmisc|0x100) and raises CDINT_SUBCODE (gated on CDFLAG_SUBCODE). See
// research/docs/subcode-streaming-design-2026-05-30.md.
#define AKIKO_SUBCODE_ADDR 0xF410
#define AKIKO_SUB_ENTRY    12     // SUB_ENTRY_SIZE (one subchannel = 12 bytes)
#define AKIKO_SUB_BYTES    96     // SUB_CHANNEL_SIZE (8 channels x 12)

// Phase 32: NVRAM save-dump sub-channel. io_din[6] = 1 selects the NVRAM
// host port (akiko_hps_bridge.v + akiko_nvram.v). 0xF400 | 0x40 = 0xF440.
// Reading streams 1024 bytes (auto-incrementing internal addr counter,
// resets on cs rise). Any write here pulses host_clear_dirty.
#define AKIKO_NVRAM_ADDR              0xF440
#define AKIKO_NVRAM_BYTES             1024
#define AKIKO_NVRAM_DIR               "/media/fat/saves/Minimig"
// Pre-Phase-32.5.1 single-file fallback. Used only when the dirty-debounce
// poll path tries to save and we have no per-game CD path active (e.g. the
// player wrote to EEPROM before any CD got mounted, or the path-setter hook
// hasn't fired yet). After 32.5.1 normal use writes to per-game files
// `cd32-<hash>.nvr` in AKIKO_NVRAM_DIR; legacy `cd32.nvr` is read on first
// load only as a one-shot migration when no per-game file exists.
#define AKIKO_NVRAM_FILE_LEGACY       "/media/fat/saves/Minimig/cd32.nvr"
#define AKIKO_STATUS_NVR_DIRTY        (1u << 7)   // hps_ext bit 7
// Throttle: poll the dirty bit at most once per second; once seen, wait
// this long for the dirty state to stabilize before saving (debounces
// bursty BIOS FlashFile commits, which may take multiple I2C writes).
#define AKIKO_NVRAM_POLL_PERIOD_MS    1000
// 30s debounce: BIOS often re-writes the same FlashFile entries multiple
// times within a few seconds during a save sequence. Idempotent-write
// guard already drops byte-identical re-saves, but we still pay the SPI
// dump cost (~50 ms). Bumping the debounce from 5s reduces dump churn
// from ~12/min worst case to ~2/min, which matters for SD-card wear and
// for the power-cut window during fsync.
#define AKIKO_NVRAM_DIRTY_DEBOUNCE_MS 30000
// How long a pending save may wait for CD audio to stop before it is written
// anyway. See the dirty-debounce path in akiko_cd32_poll.
#define AKIKO_NVRAM_AUDIO_DEFER_MAX_MS 300000
// Minimum interval between two consecutive saves to disk. Even if the
// BIOS keeps making distinct dirty-burst sequences, we won't write to SD
// faster than once per N ms. Protects against pathological save loops.
#define AKIKO_NVRAM_MIN_SAVE_INTERVAL_MS 60000

// Where the core reads the sector rate (akiko.v cd_rate). Not upstream's
// [54:53] -- the save state's restore request and slot on this core -- and not
// [58:56], which hold the A2065 mode (minimig_a2065.h).
#define AKIKO_RATE_STATUS "[62:61]"

// PBX sector size (raw Mode-1/Mode-2 frame).
#define AKIKO_SECTOR_BYTES 2352

// Ext-bus block write shaping: how many words go out per burst, and the gap
// between bursts. Transport shaping only -- the sector delivery RATE is the
// core's (akiko.v, set by akiko_send_rate()), not these.
//
// That distinction is new, and it is the point of this pair of comments. These
// two constants were the rate limit until 2026-09-14, by accident: usleep(10)
// costs a scheduler wakeup (~92 us measured on the MiSTer), not 10 us, so the
// 18 gaps in a 1176-word sector were spending ~1.7 ms while the constants read
// as 180 us. Widening the chunks or shrinking the gap would have removed the
// protection with nothing to say so. They are kept at the values #1277 tested
// because that is the shape that is field-proven, but the timing no longer
// depends on them.
#define AKIKO_FILL_CHUNK_WORDS 64
#define AKIKO_FILL_GAP_US      10

// Per-opcode command lengths *excluding* the trailing checksum byte.
// akiko.cpp:1136 — entries < 0 are "reserved/unsupported".
// Lives in akiko_framing.cpp now, so that akiko_frame_valid() can be unit
// tested without this file's MiSTer includes. Aliased rather than renamed at the
// two other use sites below, which are about command length and not framing.
static const int *const command_lengths = akiko_command_lengths;

// Status / error nibbles. Values are byte-exact mirrors of WinUAE
// akiko.cpp:433-449 — getting these wrong is what kept the no-CD splash
// from rendering: BIOS distinguishes "no disc, drive ready" (0xF8|door =
// 0xF9) from "bad command" (0x80) by exact bit pattern. Returning 0x81
// for no-disc (the wrong NODISK value 0x80 | door 0x01) made BIOS think
// the drive was reporting an unknown command and re-poll forever.
#define CH_ERR_OK          0x00
#define CH_ERR_BADCOMMAND  0x80
#define CH_ERR_NODISK      0xf8
#define CH_ERR_CHECKSUM    0x88
#define CDS_ERROR          0x80
#define CDS_PLAYING        0x08
#define CDS_PLAYEND        0x00

// Drive firmware string returned by INFO (opcode 0x07). Exactly 18 chars,
// matches akiko.cpp:176 #define FIRMWAREVERSION "CHINON  O-658-2 24".
#define AKIKO_FIRMWARE     "CHINON  O-658-2 24"

// Max bytes we can possibly drain in a single command frame: largest table
// entry is 12 (opcode 0x04) plus the checksum = 13. Round up to 32 because
// the FPGA's buffer is 32 bytes and we're paranoid about tooling churn.
#define AKIKO_CMD_MAX      32

// -----------------------------------------------------------------------------
// Module state
// -----------------------------------------------------------------------------

// Auto-init handshake (akiko.cpp:1388-1397):
//   0 = drive cold, host hasn't seen media yet.
//   1 = we sent the {0x0a, present} media-status response.
//   2 = host sent INFO (0x07); fully initialised.
static uint8_t  cd_initialized      = 0;
// Sector-request trace budget for the CURRENT data read. Reset at each arm;
// see the note at its use.
static uint32_t cd_sec_dbg_n        = 0;
// Sectors pushed since the current data read was armed, and the stall probe.
// cdrom_sector_counter increments in the same cycle CDINT_PBX is raised, so
// comparing the two says whether the guest was handed a completion for a
// sector that was never shipped.
static uint32_t cd_sec_pushed       = 0;
static uint32_t cd_sec_last_ms      = 0;
static bool     cd_stall_reported   = false;
// When we started declining sector requests because of a pause, and whether
// that has already been reported. See the decline site.
static uint32_t cd_pause_decline_ms = 0;
static bool     cd_pause_warned     = false;
static uint32_t cd_boot_ready_ms    = 0;   // 0 = no hold pending
static uint32_t cd_boot_settle_ms   = 0;
// Whether the ROM's first INFO since the core load has been seen. See
// akiko_boot_hold_after_info().
static bool     cd_boot_info_seen   = false;

// The shortest gap between the ROM's first INFO and the disc appearing, when a
// hold is in force at all.
//
// The hold is timed from the core load, but the ROM's first INFO is not: across
// 14 cold Super Stardust rounds it came 3.54 s or 3.67 s after the load, in two
// clusters, for reasons on the ROM's side. With the 4 s default the disc
// therefore appeared 0.46 s or 0.33 s after INFO. That is early enough for the
// ROM to take the disc on its first boot cycle, which issues the first READ
// about 2.15 s after INFO. On that cycle CD0 and the boot animation race for
// chip RAM, and the LOADER's 1.81 MB contiguous block depends on which
// allocates first: every 0.46 s round booted, every 0.33 s round failed (8 of
// 8, classified by whether the LOADER read its data at LBA 8501).
//
// A disc that appears 0.83-0.96 s after INFO is taken on the ROM's next cycle
// instead (first READ about 4.7 s after INFO), and Super Stardust booted on all
// 6 rounds of both INFO clusters. Banshee sets the far edge: it fails at a 6 s
// hold, about 2.4 s after INFO. 1.0 s sits inside both, and anchoring it to INFO
// removes the 130 ms the ROM itself wanders by.
#define AKIKO_BOOT_AFTER_INFO_MS 1000
static uint8_t  cd_paused           = 0;
static uint8_t  cd_playing          = 0;       // unused in M3, set by 0x04 (audio)
static uint8_t  cd_led_state        = 0;
// WinUAE akiko.cpp:500 defaults cdrom_door=1 and never clears it. The
// "door" byte is actually a status mask whose bit 0 = CHERR_DISKPRESENT
// (AROS chinon.h:63). With cd_door=0 every INFO/STATUS/STOP/PAUSE/MULTI
// response advertises "no disk present" -- the CD32 BIOS then halts at
// the spinning-CD splash polling CDINTREQ forever, which is exactly what
// we observed. Initial value MUST be 1.
static uint8_t  cd_door             = 1;
static uint32_t cd_play_start_lba   = 0;       // recorded for M4 (real audio/data)
static uint32_t cd_play_end_lba     = 0;

// M4 PBX state: cd_data_lba_base is set when cmd 0x04 is issued in DATA mode
// (cmd[7] bit 7 = 1). On each FPGA sec_req, we read the FPGA's sector_counter
// and fetch LBA = base + counter.
//   -1                  = no data read armed (sec_req pushes zeros to keep PBX flowing)
//   any other negative  = armed at a pre-gap start_msf (e.g. DotC arms at
//                         start_lba=-34 to stream across pre-gap into track 1).
//                         The per-sector push path silences sectors with
//                         (base+counter) < 0 and serves CHD data once the
//                         counter advances enough that the absolute LBA is
//                         non-negative. Earlier code skipped the entire
//                         burst on negative base, which stranded BIOSes
//                         that depend on streaming across pre-gap.
static int32_t  cd_data_lba_base    = -1;

// PBX prefetch cache and read-ahead: akiko_prefetch.h. One instance, for the
// image-backed disc; a physical drive bypasses it (akiko_prefetch_get below).
static akiko_prefetch_t cd_prefetch;
static_assert(AKIKO_PREFETCH_SECTOR_BYTES == AKIKO_SECTOR_BYTES, "prefetch slot size");

// The read-ahead worker. A CHD hunk decode is ~4 ms (5.7 ms at worst, James
// Pond 3), and at 2x a sector is due every 6.67 ms, so a read-ahead step that
// crossed a hunk inside user_io_poll could make a sector late on its own. The
// worker does the read-ahead for a CHD-backed disc on CPU 0, where Main is not
// (main.cpp pins Main to CPU 1). A cue/bin image keeps the inline read-ahead:
// its reads share the track's file position with the main thread, and they
// are cheap page-cache copies anyway. A physical drive never gets here.
//
// pf_mu guards cd_prefetch and the pf_worker_* state. The worker holds it only
// to claim a slot and to file the result, never across a read. The CHD itself
// is serialised by the lock in mister_chd_read_sector, and the worker has its
// own hunk buffer, so main-thread reads keep theirs.
static pthread_mutex_t pf_mu      = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  pf_cv_work = PTHREAD_COND_INITIALIZER;   // something to read
static pthread_cond_t  pf_cv_done = PTHREAD_COND_INITIALIZER;   // a read was filed
static drive_t  *pf_worker_drv   = NULL;   // the drive it reads for, NULL = none
static uint32_t  pf_worker_epoch = 0;      // bumped when that drive is released
static int       pf_worker_busy  = 0;      // a read is in flight
static int       pf_worker_state = 0;      // 0 not started, 1 running, -1 failed
static uint32_t  pf_worker_reads = 0, pf_worker_fails = 0;

static void pf_wait(void *)
{
	pthread_cond_wait(&pf_cv_done, &pf_mu);
}

// Caller holds pf_mu.
static void pf_worker_quiesce_locked(void)
{
	while (pf_worker_busy) pthread_cond_wait(&pf_cv_done, &pf_mu);
}

static void *pf_worker_main(void *)
{
	static uint8_t sec[AKIKO_PREFETCH_SECTOR_BYTES];
	uint8_t  *hunkbuf   = NULL;
	uint32_t  hunkbytes = 0;
	int       hunknum   = -1;
	uint32_t  epoch     = 0;
	chd_file *chd       = NULL;

	pthread_mutex_lock(&pf_mu);
	for (;;) {
		int wi, idx;
		uint32_t lba, gen;
		while (!(pf_worker_drv && akiko_prefetch_claim(&cd_prefetch, &wi, &idx, &lba, &gen))) {
			pthread_cond_wait(&pf_cv_work, &pf_mu);
		}
		drive_t *drv = pf_worker_drv;
		pf_worker_busy = 1;
		// A released drive can come back at the same address with a different
		// CHD in it, so the hunk cache is keyed on the epoch, not the pointer.
		if (epoch != pf_worker_epoch || chd != drv->chd_f) {
			epoch   = pf_worker_epoch;
			chd     = drv->chd_f;
			hunknum = -1;
		}
		pthread_mutex_unlock(&pf_mu);

		int ok = 0;
		if (chd) {
			uint32_t need = chd_get_header(chd)->hunkbytes;
			if (need > hunkbytes) {
				free(hunkbuf);
				hunkbuf   = (uint8_t *)malloc(need);
				hunkbytes = hunkbuf ? need : 0;
				hunknum   = -1;
			}
			if (hunkbuf) ok = cdrom_read_raw_sector_hb(drv, lba, sec, hunkbuf, &hunknum) == 0;
		}

		pthread_mutex_lock(&pf_mu);
		akiko_prefetch_complete(&cd_prefetch, wi, idx, gen, sec, ok);
		pf_worker_reads++;
		if (!ok) pf_worker_fails++;
		pf_worker_busy = 0;
		pthread_cond_broadcast(&pf_cv_done);
	}
	return NULL;
}

// Starts the worker the first time a CHD is read. Returns 1 when it runs.
static int pf_worker_start(void)
{
	if (pf_worker_state) return pf_worker_state > 0;

	pthread_attr_t attr;
	pthread_attr_init(&attr);
	cpu_set_t set;
	CPU_ZERO(&set);
	CPU_SET(0, &set);
	pthread_attr_setaffinity_np(&attr, sizeof(set), &set);
	pthread_t th;
	pf_worker_state = pthread_create(&th, &attr, pf_worker_main, NULL) ? -1 : 1;
	pthread_attr_destroy(&attr);
	if (pf_worker_state > 0) pthread_detach(th);
	akiko_diag("[akiko] prefetch worker %s", pf_worker_state > 0 ? "started on CPU 0" : "FAILED to start, read-ahead stays inline");
	return pf_worker_state > 0;
}

static inline void akiko_prefetch_invalidate(void)
{
	pthread_mutex_lock(&pf_mu);
	akiko_prefetch_invalidate(&cd_prefetch);
	pf_worker_quiesce_locked();
	pthread_mutex_unlock(&pf_mu);
}

void akiko_prefetch_release(drive_t *drv)
{
	pthread_mutex_lock(&pf_mu);
	if (drv && pf_worker_drv == drv) {
		akiko_prefetch_invalidate(&cd_prefetch);
		pf_worker_drv = NULL;
		pf_worker_epoch++;
	}
	pf_worker_quiesce_locked();
	pthread_mutex_unlock(&pf_mu);
}

// Audio-play notification state (mirror of WinUAE cdrom_audiotimeout,
// akiko.cpp:1411-1435). cmd_multi acks PLAY AUDIO synchronously with 0x42
// ("play starting"), but BIOS won't advance past the audio-cued state until
// it sees the asynchronous opcode-0x04 follow-up frame. Values:
//    2,1 -> countdown to "play started" emission (CDS_PLAYING|2)
//   -1   -> stop audio engine, advance to -2 (teardown happens at the stop site)
//   -2   -> emit "play ended" (CDS_PLAYEND)
//   -3   -> emit "play failed" (CDS_ERROR)
static int8_t   cd_audio_timeout    = 0;

// Phase 32.6 P4: wall-clock deadline for the natural play_ended notification.
// Superseded by Phase 33's position-based pump (cd_cdda_lba_next/end) when a
// CDDA pump is actually running — the pump fires playend_notify when it
// finishes pushing the last sector. Kept as a safety net for failure paths
// where the pump was never armed (e.g. cd_find_drive() returned NULL but the
// caller has already advertised 0x42); 0 = inactive.
static uint32_t cd_audio_play_until_ms = 0;

// Phase 33 — CDDA streaming pump state.
//   cd_cdda_lba_next : next absolute LBA to read from the CHD. -1 = idle.
//   cd_cdda_lba_end  : exclusive end LBA (one past the last sector to push).
//   cd_cdda_drv      : drive captured at PLAY-arm time. Held across the run
//                      so a CD swap mid-play deterministically aborts when
//                      the read fails rather than reading from the new disc.
//                      NULL = idle.
// All three are kept in lockstep — set together in cmd_multi and cleared
// together in cmd_stop / pump natural-end / failure paths.
static int32_t cd_cdda_q_pos    = -1;   // SUBQ: last sector played (survives natural end)
static int32_t cd_cdda_q_end    = -1;   // SUBQ: play-end LBA for WinUAE end-clamp
static int32_t cd_cdda_lba_next = -1;
static int32_t cd_cdda_lba_end  = -1;
static drive_t *cd_cdda_drv     = NULL;

// The last sector has been pushed, but with the large buffer there can be up
// to ~186 ms of it still to play. Announcing the end now would tell the guest
// the music had stopped while it can still hear it, so the end is held until
// the FIFO is down to its last sector. Only ever set with the large buffer:
// the normal one ends exactly as it always has.
static bool    cd_cdda_draining = false;
// The FIFO was told to use the large buffer for the current play. Set only
// when the control write actually happened, i.e. on a core that has it.
static bool    cd_cdda_big      = false;

// What the CDDA FIFO reports about itself (rtl/cdda.v).
typedef struct {
	uint16_t underruns;   // starved sample periods after data had flowed (wraps)
	uint16_t starves;     // data -> empty transitions (wraps)
	uint16_t fill;        // frames held
	uint16_t flags;       // bit 0 = large buffer, bit 1 = NTSC rate
} cdda_stats_t;

// Per-play measurements of the audio feed. The FIFO counts its own underruns;
// these say where the time went when it does. Lines are rate-capped per play,
// the summary at the end of a play is not.
#define CDDA_MON_STALL_US     25000   // main loop gaps worth naming
#define CDDA_MON_SLOW_READ_US 15000   // a single sector read this slow is news
#define CDDA_MON_LINE_CAP     40
typedef struct {
	int64_t      last_poll_us;    // previous poll while streaming, 0 = not streaming
	int64_t      last_push_us;    // start of the previous push
	int64_t      worst_gap_since_push_us;
	bool         continuous;      // the previous push belongs to this unbroken stream
	bool         primed;          // the FIFO has been full once in this stream
	bool         have_base;
	cdda_stats_t base;
	uint32_t     lines;
	// summary
	uint32_t     pushes;
	uint32_t     stalls;
	int64_t      max_poll_gap_us;
	int64_t      max_push_gap_us;
	int64_t      max_read_us;
	uint32_t     underrun_events;
	uint32_t     underrun_periods;
	uint32_t     min_fill;
	uint16_t     flags;           // last cdda_stats_t.flags seen
} cdda_mon_t;
static cdda_mon_t cdda_mon;
// -1 not yet probed, 0 the core has no diagnostics, 1 it has.
static int        cdda_core_diag = -1;

// Defined beside the pump, used by the command handlers above it.
static void    akiko_cdda_play_begin(void);
static void    akiko_cdda_play_end(bool flush, const char *why);
static int32_t cdda_buffered_sectors(void);
static bool    akiko_cdda_streaming(void);
static void    cdda_mon_poll(void);

typedef enum {
	CD_MEDIA_UNKNOWN = -1,
	CD_MEDIA_ABSENT  = 0,
	CD_MEDIA_PRESENT = 1
} cd_media_level_t;

static cd_media_level_t cd_media_level = CD_MEDIA_UNKNOWN;
static bool     cd_media_push_pending = false;
static bool     cd_media_event        = false;
// Mounting a disc while one is already in swaps it with no removal in between,
// which no physical drive can do - the tray has to open. A guest is told
// present, then present again, and that is not a media change, so AmigaOS
// keeps serving the old volume from cache and the new disc never appears.
// Owe the guest the absent edge first.
static bool     cd_media_swap_absent  = false;
static uint32_t cd_media_swap_ready_ms = 0;
// Whether the guest has EVER armed a data read since this core load, when the
// next re-announce is due, and how many have been spent. "Ever" is the right
// test: once the ROM has read one sector it is plainly listening, and nothing
// below should touch a machine that is running.
static bool     cd_data_armed_ever   = false;
static uint32_t cd_reannounce_due_ms = 0;
static uint8_t  cd_reannounce_count  = 0;
// The tray cannot open and shut in the same instant, and the removal has to
// reach CDFileSystem before the arrival lands or the two collapse back into
// no change at all.
#define AKIKO_SWAP_SETTLE_MS 700

// Re-announce a disc the guest never asked about.
//
// The ROM can MISS the first media-present edge. Measured 2026-10-03: announce
// at 8 s and the ROM never issues a data read -- it sits on the CD32 animation
// for ever, with no timeout, no retry and no error frame, and nothing is refused
// on our side because nothing is asked. Announce the same disc again at 50 s and
// it boots immediately, LBA 14 then the loader. So the edge is LOST, not
// mistimed: the ROM is not yet listening when it arrives, and we never send
// another.
//
// Raising the hold to 14 s moves the first edge past the window where it is
// lost, which is a tuned constant standing in for a state we cannot read. This
// is the net under it: if the guest has not armed a single data read a few
// seconds after being told a disc is present, tell it again, as a proper
// removal-then-arrival pair -- exactly what a user does when they open the tray
// and shut it.
//
// Bounded, because a disc with nothing to boot is a normal thing to hold: an
// audio CD, an AmigaOS disc, a data disc put in to be browsed. Three attempts is
// enough to cover the window that was ever observed to fail, and then it stops
// and leaves the machine alone.
#define AKIKO_REANNOUNCE_MS   6000
#define AKIKO_REANNOUNCE_MAX  3

// Hold the FIRST media-present announcement after a cold boot, so the CD32 ROM
// comes up and reaches its animation before the disc appears.
//
// WHY. A CD32 title that wants most of chip RAM in one allocation would fail:
// Flink asks for a single contiguous 1774.8 KB block and got 1724.8 KB. It was
// never a consumption problem -- measured against a fair reference (WinUAE with
// its boot ROM enabled, as ours has) we used 666.4 KB against 665.8 KB at the
// same point, a 0.6 KB difference. What differed was how the guest PACKED
// identical demand, and the one input to that we control is WHEN the disc shows
// up.
//
// Presenting a disc that is already there at power-on is not what the hardware
// does. A real CD32 spins up and reads the TOC while the ROM is already
// running, and WinUAE behaves the same way -- the animation shows briefly
// before the disc mounts. Announcing at t=0 made the ROM allocate its CD
// structures in a different order and fragment the region.
//
// The tell was on hardware the whole time: selecting the SAME disc by hand
// after the animation always worked, and a cold boot with it pre-selected never
// did. That was recorded as a false positive early on -- wrongly, because
// "cannot reproduce from a cold boot" WAS the bug rather than evidence against
// it.
//
// THE VALUE. 8000 ms is measured, not chosen: 6000 fails and 8000 works on this
// machine, so the real threshold is between them and the margin here is about
// two seconds. That is thinner than it looks -- a slower disc, another
// Kickstart, or a busier card could push the boot past it, and the symptom
// would be an intermittent out-of-memory indistinguishable from a game bug.
// If that is ever reported, RAISE THIS FIRST.
//
// The value is the user's, from "CD Mount Delay" on the Advanced page, and 0
// there restores the old immediate announce -- which is what makes this cheap
// to falsify if a title ever behaves oddly because of it.
//
// Only the cold boot is delayed. akiko_cd32_init() runs from BootInit
// (minimig_boot.cpp), not on a disc change, so swapping a disc from the OSD
// keeps the existing 700 ms swap settle and does not wait eight seconds.

// TOC streaming state. After cmd_info completes we proactively push TOC
// entries (cmd 0x06 / cdrom_return_toc_entry) one per poll until the BIOS
// has seen each point TOC_REPEAT times. WinUAE pushes one per video frame
// (akiko.cpp:1438-1440). Without this, CD32 BIOS sits at the spinning-CD
// splash forever — it never sends MULTI/READ until TOC is known.
//
//   AKIKO_TOC_MAX_POINTS = 0xA0 + 0xA1 + 0xA2 + real tracks.
//
//   Twice sized to "the biggest disc seen so far" instead of the actual
//   ceiling, and twice bitten by it: 16 fit Cannon Fodder (2 tracks), then 32
//   fit Fire & Ice (23 tracks) and truncated Super Street Fighter II Turbo's
//   CD32 disc (46 tracks) to 29 points, which wedges the BIOS at the spinning
//   CD splash exactly as the untruncated case does -- reported from hardware,
//   2026-09-03.
//
//   The real ceiling is structural, not observational: drive_t.track[] in
//   ide.h, which ide_cdrom.cpp refuses to grow track_cnt past. It was
//   track_t[50] (49 real tracks, 52 points); upstream's 8328d9f0 (#1386, the
//   2026-10-26 sync) made it track_t[100], so real_tracks (= track_cnt - 1)
//   can reach 99 -- also the most a CD can number -- and 3 + 99 = 102 is every
//   point this module can be asked to send. The static_assert below ties the
//   two together, so a resize of drive_t.track[] cannot leave this bound
//   behind a third time.
#define AKIKO_TOC_REPEAT       3
#define AKIKO_TOC_PUSH_PERIOD_MS 20 // 50 Hz, matches WinUAE PAL framesync (akiko.cpp:1438)
#define AKIKO_TOC_MAX_POINTS   102
static_assert(3 + sizeof(((drive_t *)0)->track) / sizeof(track_t) - 1 <= AKIKO_TOC_MAX_POINTS,
              "AKIKO_TOC_MAX_POINTS must hold 0xA0-0xA2 plus every real track drive_t.track[] can hold");
static uint8_t  toc_buffer[AKIKO_TOC_MAX_POINTS * 13];
static uint8_t  toc_point_count     = 0;
static int16_t  toc_push_idx        = -1;   // -1 = idle; else next slot in 3x sequence
static uint32_t toc_push_last_ms    = 0;    // wall-clock ms of last push (Phase 33-B)

// Phase 32.5.1: per-game NVRAM. cd_save_path_active is the full path of the
// per-CD save file currently mirrored in FPGA BRAM (`""` when no CD is
// mounted). cd_save_load_pending is set by akiko_cd32_set_cd_path() (CD
// swap) or akiko_cd32_init() (Minimig core reconfig wiped BRAM) and cleared
// by the poll loop after the load actually fires. cd_save_dirty_observed
// tracks whether we've ever seen the FPGA dirty flag asserted since the
// current save was loaded — used to skip the pre-swap flush when the player
// never touched EEPROM (avoids overwriting a real save with the synthesized
// FlashFile init from a different CD).
static char cd_save_path_active[256] = {0};
static bool cd_save_load_pending     = false;
static bool cd_save_dirty_observed   = false;

// Per-slot guard: set true when akiko_nvram_load_from_path's verify pass
// fails for cd_save_path_active. Cleared when set_cd_path swaps to a new
// slot, or when init() runs and the load is re-armed. While set,
// akiko_nvram_save_to_disk refuses to overwrite the on-disk file — BRAM
// is not a faithful mirror of disk after a failed load (BIOS will see
// the .mif baseline and "rebuild" the FlashFile bootstrap, which our
// dirty-detect would otherwise capture and persist over the user's real
// save). See known-issues-deferred.md "NVRAM disk persistence" section.
static bool cd_save_load_failed      = false;

// -----------------------------------------------------------------------------
// Helpers
// -----------------------------------------------------------------------------

// Where the save file goes, and what it is called, now lives in
// cd_savename.cpp -- it was static here and nothing could link it to test it.
// These two wrappers bind it to this file's compiled-in paths and do the
// logging, which is the only part that wanted to stay here. The format of the
// map file, the sanitising rules and the migration hops are documented there.

// Optional user-supplied "identity = friendly name" map. Exists because CD32
// discs routinely do not carry their own title: Simon the Sorcerer's official
// pressing has volume ID "CD32_TEST", every other ISO9660 name field empty, and
// a root directory of numbered .out chunks. There is nothing on the disc to
// read a real name from, so the only honest source is the person holding it.
#define AKIKO_DISCNAMES_FILE AKIKO_NVRAM_DIR "/discnames.cfg"

static void compute_save_path(const char *cd_path, char *out, size_t outsz)
{
	cd_savename_path(AKIKO_NVRAM_DIR, AKIKO_DISCNAMES_FILE, cd_path, out, outsz);
}

static void migrate_physdisc_save_name(const char *cd_path, const char *new_path)
{
	char from[256];
	int res = cd_savename_migrate(AKIKO_NVRAM_DIR, cd_path, new_path, from, sizeof(from));

	if (res > 0)
	{
		akiko_diag("[akiko] save renamed %s -> %s", from, new_path);
	}
	else if (res < 0)
	{
		akiko_diag("[akiko] save rename %s -> %s FAILED (errno %d) -- "
		           "the old file is left alone", from, new_path, errno);
	}
}

// These live in akiko_discfmt.cpp now, with unit tests in
// tests/test_akiko_discfmt.cpp. Wrapped rather than renamed so the call sites
// throughout this file are untouched.
static inline uint32_t msf_to_lba(uint8_t m, uint8_t s, uint8_t f)
{
	return akiko_msf_to_lba(m, s, f);
}

static inline uint8_t bcd_to_bin(uint8_t b) { return akiko_bcd_to_bin(b); }
static inline uint8_t bin_to_bcd(uint8_t v) { return akiko_bin_to_bcd(v); }

// "Is real CD media inserted?" -- matches WinUAE's `cdrom_disk != NULL` semantic.
// A placeholder drive (cfg=2, no filename) has present=0/cd=1 with chd_f=NULL,
// f=NULL -- that's "drive ready, no media", which WinUAE treats as no-disk for
// cmd_multi/pause/unpause. Checking present+cd alone would let MULTI fall into
// the scan-TOC branch and then PLAY AUDIO with a junk seekpos, trapping BIOS
// in the UNPAUSE polling loop and never letting it render the splash.
static bool cd_is_mounted(void)
{
	if (minimig_cd_drive_get(0)) return true;
	for (int p = 0; p < 2; p++) {
		for (int d = 0; d < 2; d++) {
			drive_t *drv = &ide_inst[p].drive[d];
			if (drv->cd && (drv->chd_f || drv->f || drv->phys)) {
				return true;
			}
		}
	}
	return false;
}

// Find the first CD drive that has real media. NULL if no drive has media.
//
// The dedicated CD32 slot comes first, then the IDE drives. Upstream mounts
// through the slot; a physical disc and anything mounted through hardfile[0]
// still land on ide_inst, and that is what autoboot, the per-game NVRAM key
// and the physical-disc read path all key off.
static drive_t *cd_find_drive(void)
{
	drive_t *slot = minimig_cd_drive_get(0);
	if (slot) return slot;
	for (int p = 0; p < 2; p++) {
		for (int d = 0; d < 2; d++) {
			drive_t *drv = &ide_inst[p].drive[d];
			if (drv->cd && (drv->chd_f || drv->f || drv->phys)) {
				return drv;
			}
		}
	}
	return NULL;
}

// ---------------------------------------------------------------------------
// Disc identity for the OSD. Declared in akiko_cd32.h.
//
// The label is CACHED, and that is not an optimisation. Reading it costs a seek
// to LBA 16, the OSD redraws its rows on every refresh, and on a physical drive
// a seek during CD audio is something you can hear. So it is read at most once
// per mounted disc, on the first ask after the TOC exists, and the result --
// including "there is no label" -- is kept until the disc changes.
//
// Everything else (the track counts) is already in memory and is recomputed on
// every call, so a TOC that arrives late is not stuck behind a cache.
static char cd_label[64] = {};
static bool cd_label_known = false;

// Whether this disc carries CD32 boot code, checked once per disc.
//
// The CD32 BIOS boots out of the ISO9660 SYSTEM AREA -- the first 16 sectors,
// which ISO9660 reserves and which an Amiga CD32 master uses for its bootblock.
// Its first reads on any disc land in that range (measured: lba 14, then 12 on a
// disc that boots). A disc whose system area is entirely zero therefore has
// nothing to execute, and today the machine sits on the splash forever with no
// clue why -- which is indistinguishable from the core being broken.
static bool     cd_boot_checked  = false;
static uint32_t cd_boot_check_ms = 0;

static void cd_label_forget(void)
{
	cd_label[0] = 0;
	cd_label_known = false;
	// Same lifetime as the label: one verdict per disc, re-armed on a change.
	cd_boot_checked  = false;
	cd_boot_check_ms = 0;
}

// Where an ISO9660 volume descriptor's user data starts inside a RAW frame.
//
// We read raw because it is the one call that works for a CHD, a cue+bin and a
// physical drive alike. A raw frame carries 16 bytes of header before MODE1
// user data and 24 before MODE2 form 1. Rather than decide from the mode byte,
// look for the descriptor itself at each offset: that tests the thing we
// actually need, and a disc whose LBA 16 is not a volume descriptor at all
// then reports no label instead of 32 bytes of whatever was lying there.
static int pvd_user_offset(const uint8_t *raw)
{
	return akiko_pvd_user_offset(raw);
}

// Copy an ISO9660 volume identifier out of a descriptor: 32 bytes at offset 40,
// space padded. Non-printable bytes become spaces rather than being dropped, so
// a mangled label still lines up with what other tools show for the same disc.
static void cd_label_from_pvd(const uint8_t *pvd)
{
	akiko_pvd_label(pvd, cd_label, sizeof(cd_label));
}

// What is in the disc's root directory, and is this disc bootable at all?
//
// Reports the root listing to the log. It does NOT decide bootability: see the
// note at the end of the function for the two theories that have already been
// falsified by a title that boots.
//
// Worth having anyway. A disc that mounts with a correct TOC, is read once by
// the BIOS and then leaves the splash up forever is indistinguishable from a
// broken core, and the root listing is the cheapest thing that tells the two
// apart -- it turned around two wrong diagnoses in minutes.
//
// An earlier version of this check counted non-zero bytes in sectors 0-15, on
// the theory that the bootblock lives in the ISO9660 system area. It does not:
// that area is all zero on Chuck Rock, which boots, so the test flagged every
// disc. Kept here as a warning that the obvious place is the wrong one.
//
// Reads raw, because cdrom_read_raw_sector is the one call that serves a CHD, a
// cue+bin, a bare ISO and a physical drive alike. The user-data offset comes
// from the volume descriptor rather than being assumed, and the same offset is
// then used for the directory sectors -- same track, same mode.
#define AKIKO_ROOT_MAX_SECTORS 8

static void cd_check_boot_area(void)
{
	drive_t *drv = cd_find_drive();
	if (!drv) return;

	cd_boot_checked = true;

	// WHICH drive is being served, and what it thinks the disc is.
	//
	// There are two candidates and cd_find_drive() prefers the CD32 slot:
	// ApplyConfiguration fills that slot on a reset, while the OSD's CD row
	// calls ide_open() and fills an ide_inst drive. They can therefore hold
	// DIFFERENT discs, opened at different times -- and the first boot after a
	// flash is served by the slot while a boot after a reset-and-pick is served
	// by the IDE drive. Worth printing, because a disc identity that disagrees
	// with the OSD row is otherwise invisible.
	{
		drive_t *slot = minimig_cd_drive_get(0);
		const char *which = (drv == slot) ? "CD32 slot" : "IDE";
		uint32_t len0 = (drv->track_cnt > 0) ? drv->track[0].length : 0;
		akiko_diag("[akiko] serving: %s drive, tracks=%u track0_len=%u chd=%s f=%s",
		           which, drv->track_cnt, len0,
		           drv->chd_f ? "yes" : "no", drv->f ? "yes" : "no");
	}

	uint8_t raw[2352];
	if (cdrom_read_raw_sector(drv, 16, raw)) {
		akiko_diag("[akiko] root dir: LBA 16 unreadable; no verdict on this disc");
		return;
	}

	const int uoff = akiko_pvd_user_offset(raw);
	if (uoff < 0) {
		akiko_diag("[akiko] root dir: LBA 16 is not a volume descriptor; "
		           "not an ISO9660 disc, no verdict");
		return;
	}

	uint32_t root_lba = 0, root_len = 0;
	if (!akiko_pvd_root_extent(raw + uoff, &root_lba, &root_len)) {
		akiko_diag("[akiko] root dir: no usable root record in the descriptor");
		return;
	}

	uint32_t sectors = root_len / 2048u;
	if (sectors > AKIKO_ROOT_MAX_SECTORS) sectors = AKIKO_ROOT_MAX_SECTORS;

	// The 2048-byte user areas, concatenated, which is what the walker expects.
	static uint8_t root[AKIKO_ROOT_MAX_SECTORS * 2048];
	uint32_t got = 0;
	for (uint32_t i = 0; i < sectors; i++) {
		if (cdrom_read_raw_sector(drv, root_lba + i, raw)) break;
		memcpy(root + (size_t)i * 2048u, raw + uoff, 2048);
		got++;
	}
	if (!got) {
		akiko_diag("[akiko] root dir: extent at LBA %u unreadable", root_lba);
		return;
	}

	// Names, and the one that decides bootability. Logged either way: a verdict
	// with no evidence behind it is the thing that wasted a day on this bug.
	char  names[256] = {0};
	size_t used = 0;
	int   entries = 0, listed = 0, found_tm = 0, found_cdtv = 0;
	char  name[64];
	size_t off = 0;
	int   is_dir = 0;

	while (akiko_iso_dir_next(root, (size_t)got * 2048u, &off,
	                          name, sizeof(name), &is_dir)) {
		entries++;
		if (!strcasecmp(name, "CD32.TM"))  found_tm = 1;
		if (!strcasecmp(name, "CDTV.TM"))  found_cdtv = 1;

		if (name[0] == '.') continue;                 // "." and ".."
		if (used + strlen(name) + 2 < sizeof(names)) {
			if (used) { names[used++] = ' '; }
			used += (size_t)snprintf(names + used, sizeof(names) - used,
			                         "%s%s", name, is_dir ? "/" : "");
			listed++;
		}
	}

	akiko_diag("[akiko] root dir: LBA %u, %u of %u sectors, %d entries, "
	           "CD32.TM=%d CDTV.TM=%d", root_lba, got, root_len / 2048u,
	           entries, found_tm, found_cdtv);
	akiko_diag("[akiko] root dir: %d shown: %s", listed, names);

	// NO VERDICT, deliberately. Two theories of what makes a disc bootable are
	// dead, both killed by the same control:
	//
	//   - boot code in the ISO9660 system area: sectors 0-15 are all zero on
	//     Chuck Rock, which boots, exactly as on a disc that does not;
	//   - the CD32.TM trademark file: Chuck Rock has no CD32.TM either. Its
	//     root is CHUCK, CHUCK.A, CHUCK.B and S/.
	//
	// A warning that fires on a title which boots is worse than none, so this
	// only reports what it found. The next hypothesis is the S/ directory --
	// Amiga startup-sequence -- which Chuck Rock has and the data CD does not,
	// and it needs a second bootable title to test rather than another guess.
	(void)found_tm;
	(void)found_cdtv;
}

int akiko_cd32_disc_info(char *label, int labelsz, int *tracks, int *audio)
{
	if (label && labelsz > 0) label[0] = 0;
	if (tracks) *tracks = 0;
	if (audio)  *audio  = 0;

	drive_t *drv = cd_find_drive();
	if (!drv) return 0;

	// track_cnt includes the lead-out entry ide_cdrom.cpp appends after the
	// real tracks (cdrom_parse), which is not a track anything was written to.
	int real = drv->track_cnt > 0 ? drv->track_cnt - 1 : 0;
	const int max_tracks = (int)(sizeof(drv->track) / sizeof(drv->track[0]));
	if (real > max_tracks) real = max_tracks;

	if (tracks) *tracks = real;
	if (audio) {
		int n = 0;
		// attr & 0x40 is a data track; everything else is CDDA. Same test the
		// CDDA fetch uses, so the count cannot disagree with what will play.
		for (int i = 0; i < real; i++) if (!(drv->track[i].attr & 0x40)) n++;
		*audio = n;
	}

	if (!cd_label_known && real > 0) {
		cd_label_known = true;          // one attempt per disc, pass or fail
		if (drv->phys) {
			// The physical layer already knows how to find the descriptor on a
			// mixed-mode disc (its first DATA track, not LBA 16 of the disc),
			// so use it rather than a second, worse copy of that logic.
			char lbl[64];
			if (physical_disc_disc_label(lbl, sizeof(lbl)) > 0)
				snprintf(cd_label, sizeof(cd_label), "%s", lbl);
		}
		else {
			uint8_t raw[2352];
			if (!cdrom_read_raw_sector(drv, 16, raw)) {
				int off = pvd_user_offset(raw);
				if (off >= 0) cd_label_from_pvd(raw + off);
			}
		}
	}

	if (label && labelsz > 0) snprintf(label, labelsz, "%s", cd_label);
	return 1;
}

// Read the level the poll last announced to the guest, not the mount state.
// Between a swap's removal edge and its arrival there IS a drive with media,
// and telling the guest so at that moment collapses the swap back into no
// change at all.
static inline bool cd_media_present(void)
{
	return cd_media_level == CD_MEDIA_PRESENT;
}

// Read the bridge status word. Mirrors ide_check() but kept private to avoid
// clobbering the IDE poll's read of the same word.
static uint16_t akiko_read_status(void)
{
	uint16_t res;
	EnableIO();
	res = spi_w(AKIKO_STATUS_CMD);
	if (!res) res = spi_w(0);
	DisableIO();
	return res;
}

// Forward decl: cmd_subq (early in dispatch table) reads the FPGA sector
// counter via the helper defined later in the M4 PBX block.
static uint16_t akiko_read_sec_counter(void);

// Active-poll barrier: read status repeatedly until the masked bit matches
// `want_set`, or `max_iters` reached. Each iteration is a SPI status read
// (~µs), so this is a microsecond-scale wait that completes as soon as the
// FPGA actually shows the expected state — vs a fixed usleep which waits
// the worst case every time. Returns true if the expected state was seen.
static bool akiko_wait_status_bit(uint16_t mask, bool want_set, int max_iters)
{
	for (int i = 0; i < max_iters; i++) {
		uint16_t s = akiko_read_status();
		if (((s & mask) != 0) == want_set) return true;
	}
	return false;
}

// -----------------------------------------------------------------------------
// Bridge transactions
// -----------------------------------------------------------------------------

// Drain up to one framed command from the bridge. Returns the number of bytes
// read. The first byte (opcode) tells us how many bytes the rest of the frame
// is — we read exactly cmd_length+1 (incl. checksum). For unknown opcodes we
// fall back to reading the maximum to drain whatever the FPGA has buffered.
// akiko_frame_valid() and akiko_frame_resync() are in akiko_framing.cpp, with
// unit tests in tests/test_akiko_framing.cpp.

// "de ad be ef" into a caller-owned buffer, for the log.
//
// Every line that reports a framing decision carries the bytes it decided on.
// Without them a failure line cannot be diagnosed after the fact and cannot be
// replayed: tests/replay_akiko_log.cpp re-runs the framing over exactly these
// lines, so a captured hang can be re-examined against changed code without the
// hardware. The 2026-09-26 captures had this and a later rework of the logging
// dropped it.
static const char *akiko_hexbuf(const uint8_t *buf, int n, char *out, size_t cap)
{
	int off = 0;
	for (int i = 0; i < n && i < 16 && (size_t)off + 3 < cap; i++) {
		off += snprintf(out + off, cap - (size_t)off, "%02x ", buf[i]);
	}
	if (off > 0) out[off - 1] = '\0';
	else if (cap) out[0] = '\0';
	return out;
}


static int akiko_drain_command(uint8_t *buf)
{
	EnableIO();
	spi8(UIO_DMA_READ);
	spi32_w(AKIKO_BRIDGE_ADDR);

	// First byte = opcode. We have to issue at least one read to know how
	// many follow.
	buf[0] = (uint8_t)spi_w(0);

	int op = buf[0] & 0x0f;
	int payload_len = command_lengths[op];   // bytes following the opcode? No:
	                                         // table is *total* command bytes
	                                         // INCLUDING opcode, EXCLUDING chk.
	int total;
	if (payload_len < 0) {
		// Unknown opcode: one byte, matching the core, which frames it on
		// its first byte (akiko.v expected_total_len, upstream cbf17d2 #263)
		// as WinUAE does. The dispatcher answers it CH_ERR_BADCOMMAND.
		//
		// This used to drain the whole 32-byte buffer, because the core
		// used to frame an unknown opcode only when that buffer was full --
		// so a command channel that met one waited for bytes that never
		// came. The two halves have to agree: an old core with this binary
		// leaves 31 bytes behind; this core with an old binary drains 31
		// bytes that belong to the next command.
		total = 1;
	} else {
		total = payload_len + 1;             // +1 for trailing checksum byte
	}
	if (total > AKIKO_CMD_MAX) total = AKIKO_CMD_MAX;

	for (int i = 1; i < total; i++) {
		buf[i] = (uint8_t)spi_w(0);
	}

	DisableIO();

	// Barrier: wait until the FPGA's TX engine clears its REQ bit. Without
	// this the next status read at top of poll can still show REQ=1 (stale)
	// and we'd re-drain garbage as a phantom command. Bounded to 200 iters
	// (~200µs); typical case is 1-3.
	akiko_wait_status_bit(AKIKO_STATUS_REQ, false, 200);

	return total;
}


// Append the trailing one-byte checksum (akiko.cpp:838-842) and push the whole
// payload to the FPGA via UIO_DMA_WRITE. The FPGA's RX engine DMAs the bytes
// to chip RAM and asserts the CD32 IRQ when result_done strobes.
static void akiko_send_response(const uint8_t *payload, int len)
{
	if (len < 1 || len > AKIKO_CMD_MAX) {
		akiko_diag("[akiko] send_response: bad len %d", len);
		return;
	}

	uint8_t out[AKIKO_CMD_MAX + 1];
	memcpy(out, payload, (size_t)len);

	uint32_t sum = 0;
	for (int i = 0; i < len; i++) sum += out[i];
	out[len] = (uint8_t)(0xff - (sum & 0xff));

	int total = len + 1;

	EnableIO();
	spi8(UIO_DMA_WRITE);
	spi32_w(AKIKO_BRIDGE_ADDR);
	for (int i = 0; i < total; i++) {
		spi_w(out[i]);                       // low 8 bits = byte, high = 0
	}
	DisableIO();

	// Barrier: wait until the FPGA's RX engine registers our payload by
	// raising rx_busy. Without this, the next status read at top of poll
	// can return rx_busy=0 (stale), and the gating logic for auto-init /
	// TOC drip / NVR save would push another response on top of this one.
	// Bounded to 200 iters (~200µs of SPI reads); typical case is 1-3.
	//
	akiko_wait_status_bit(AKIKO_STATUS_RX_BUSY, true, 200);

#if AKIKO_CD32_DEBUG
	akiko_dbg("TX %d bytes:", total);
	for (int i = 0; i < total; i++) printf(" %02x", out[i]);
	printf("\n");
#endif
}

// -----------------------------------------------------------------------------
// TOC build & push (akiko.cpp:758-786, 956-978, 1437-1440)
// -----------------------------------------------------------------------------

static void toc_pack_entry(int point, uint8_t control, uint32_t msf_or_track)
{
	if (toc_point_count >= AKIKO_TOC_MAX_POINTS) return;
	uint8_t *d = &toc_buffer[toc_point_count * 13];
	memset(d, 0, 13);
	d[1] = 1u | ((uint8_t)control << 4);              // adr=1, control in high nibble
	d[3] = (point < 100) ? bin_to_bcd((uint8_t)point) : (uint8_t)point;
	if (point == 0xA0 || point == 0xA1) {
		// "MSF" actually carries the first/last track number in the M slot.
		d[8] = bin_to_bcd((uint8_t)msf_or_track);
	} else {
		uint32_t lsn = msf_or_track + 150u;           // standard 2-second pre-gap
		uint32_t mins = (lsn / 75u) / 60u;
		uint32_t secs = (lsn / 75u) % 60u;
		uint32_t fr   = lsn % 75u;
		d[8]  = bin_to_bcd((uint8_t)mins);
		d[9]  = bin_to_bcd((uint8_t)secs);
		d[10] = bin_to_bcd((uint8_t)fr);
	}
	toc_point_count++;
}

static void akiko_build_toc(void)
{
	toc_point_count = 0;
	toc_push_idx    = -1;

	drive_t *drv = cd_find_drive();
	if (!drv || drv->track_cnt < 2) {
		akiko_diag("[akiko] TOC build SKIP (no drive or no tracks)");
		return;
	}

	int real_tracks = drv->track_cnt - 1;             // last entry is lead-out
	if (real_tracks < 1 || real_tracks > 99) {
		akiko_diag("[akiko] TOC build SKIP (real_tracks=%d)", real_tracks);
		return;
	}

	// Phase 24 diag: dump every track's raw fields so we can see what the
	// CHD parser actually populated.
	for (int i = 0; i <= real_tracks; i++) {
		akiko_diag("[akiko] TRACK[%d] num=%u attr=0x%02x start=%u length=%u chd_off=%u",
		           i, drv->track[i].number, drv->track[i].attr,
		           drv->track[i].start, drv->track[i].length,
		           drv->track[i].chd_offset);
	}

	// Use track 1's data/audio attribute for the 0xA0/0xA1/0xA2 entries.
	uint8_t first_ctrl = (drv->track[0].attr & 0x40) ? 0x04 : 0x00;
	toc_pack_entry(0xA0, first_ctrl, 1);
	toc_pack_entry(0xA1, first_ctrl, real_tracks);
	toc_pack_entry(0xA2, first_ctrl, drv->track[real_tracks].start);

	for (int i = 0; i < real_tracks; i++) {
		uint8_t ctrl = (drv->track[i].attr & 0x40) ? 0x04 : 0x00;
		toc_pack_entry(drv->track[i].number, ctrl, drv->track[i].start);
	}

	// Phase 19: do NOT auto-arm the drip. WinUAE's akiko_handler only emits
	// TOC frames when cdrom_toc_counter >= 0, and that counter is set to 0
	// only inside cdrom_command_multi() at line 1096 — i.e. after BIOS issues
	// MULTI cmd 0x04 with the negative-MSF "scan TOC" sentinel. Auto-arming
	// here (and in cmd_info) caused the drip to run forever, BIOS to consume
	// 700k entries, and never frame LED=1/PLAY because it was stuck in TOC-
	// scan mode. We keep the build (it's cheap) but leave toc_push_idx = -1.
	toc_push_last_ms = 0;
	akiko_diag("[akiko] TOC built: %u points (%d real tracks, lead-out lba=%u)",
	           toc_point_count, real_tracks, drv->track[real_tracks].start);
}

// Push one TOC entry frame. Returns true if a frame was sent (caller should
// then `return` from the poll so we don't double-action this tick).
static bool akiko_push_toc_entry(void)
{
	if (toc_push_idx < 0) return false;
	int point_idx = toc_push_idx / AKIKO_TOC_REPEAT;
	// Phase 19: hard-stop after points*REPEAT pushes, matching WinUAE
	// akiko.cpp:974-976. Looping forever kept BIOS in TOC-scan mode and
	// blocked progression to LED=1/PLAY — BIOS treats counter=-1 as "TOC
	// transmission complete" and only then advances state.
	if (point_idx >= toc_point_count) {
		toc_push_idx = -1;
		akiko_diag("[akiko] TOC drip complete (%u points * %d repeat = %d frames)",
		           toc_point_count, AKIKO_TOC_REPEAT,
		           toc_point_count * AKIKO_TOC_REPEAT);
		return false;
	}
	uint8_t r[15];
	memset(r, 0, sizeof(r));
	r[0] = 0x06;                                       // cmd opcode echo
	r[1] = 0x0a;                                       // "unknown but real CD32 sets it"
	memcpy(r + 2, &toc_buffer[point_idx * 13], 13);
	int counter = toc_push_idx;
	// Phase 19: match WinUAE akiko.cpp:971-973 byte-for-byte. WinUAE does
	// NOT take r[7] mod 100 — it lets BCD wrap naturally past 99. Removed
	// the %100 to avoid drifting after counter/75 >= 76.
	r[6] = bin_to_bcd(99);
	r[7] = bin_to_bcd((uint8_t)(24u + (uint32_t)counter / 75u));
	r[8] = bin_to_bcd((uint8_t)((uint32_t)counter % 75u));
	akiko_send_response(r, 15);
	akiko_diag("[akiko] TOC push idx=%d point_idx=%d point=0x%02x ctrl=0x%02x msf=%02x:%02x:%02x",
	           toc_push_idx, point_idx, r[5], (r[3] >> 4) & 0x0f, r[10], r[11], r[12]);
	toc_push_idx++;
	return true;
}

// -----------------------------------------------------------------------------
// Per-opcode command handlers
// -----------------------------------------------------------------------------

// Extend a pending boot hold so the disc appears no earlier than
// AKIKO_BOOT_AFTER_INFO_MS after the ROM's first INFO. Only the first INFO
// since the core load counts, and only while the hold is still running: a hold
// of 0 stays an immediate announce, and an INFO after the disc has appeared (a
// CPU reset, say) must not take it away again.
static void akiko_boot_hold_after_info(void)
{
	if (cd_boot_info_seen) return;
	cd_boot_info_seen = true;
	if (!cd_boot_ready_ms || CheckTimer(cd_boot_ready_ms)) return;

	const uint32_t floor_ms = (uint32_t)GetTimer(AKIKO_BOOT_AFTER_INFO_MS);
	// Wrap-safe "floor is later than the current deadline".
	if ((int32_t)(floor_ms - cd_boot_ready_ms) > 0) {
		akiko_diag("[akiko] boot settle: first INFO, hold extended by %d ms "
		           "to %u ms after it",
		           (int)(int32_t)(floor_ms - cd_boot_ready_ms),
		           (unsigned)AKIKO_BOOT_AFTER_INFO_MS);
		cd_boot_ready_ms = floor_ms;
	}
}

// 0x07 — INFO/STATUS. akiko.cpp:940-954.
// Response = 20 bytes: { cmd, door, FIRMWAREVERSION[18] }.
static void cmd_info(const uint8_t *cmd)
{
	akiko_boot_hold_after_info();
	uint8_t r[20];
	r[0] = cmd[0];
	r[1] = cd_door;
	memcpy(&r[2], AKIKO_FIRMWARE, 18);       // exactly 18 chars, no NUL
	akiko_send_response(r, 20);
	cd_initialized = 2;
	cd_media_push_pending = true;
	akiko_dbg("INFO -> initialized=2\n");
	// Build TOC eagerly (cheap), but DON'T start streaming. WinUAE's BIOS
	// asks for TOC via MULTI in PLAY mode with seekpos<0 — see cmd_multi.
	akiko_build_toc();
	// Phase 21: removed auto-arm of TOC drip and post-INFO media push.
	// Subagent diff vs WinUAE akiko.cpp:940-954 (cdrom_command_status / INFO)
	// shows WinUAE does NOTHING after building the TOC — it just bumps
	// cd_initialized to 2 and waits for BIOS's next command. The TOC drip
	// counter is set to 0 in EXACTLY ONE place (akiko.cpp:1096), inside
	// cdrom_command_multi when MULTI 0x04 is issued with seekpos<0 (the
	// "scan TOC" sentinel). Our cmd_multi at line 502 already does this.
	// Phase 19.5's auto-arm sent BIOS 15 unsolicited cmd 0x06 frames it
	// never asked for, which corrupted its rxinx/rxcmp FSM and caused it
	// to go silent after the drip completed. Removing it should let BIOS
	// proceed straight from INFO to MULTI 0x04 (data read of boot sector).
}

// Async play-state notification — WinUAE cdrom_playend_notify (akiko.cpp:
// 1110-1121). Emitted by the poll loop after a MULTI audio command, never
// in synchronous response to a command frame.
//   status  0 = started   -> CDS_PLAYING | 0x02 | door
//   status  1 = ended     -> CDS_PLAYEND | door  (==door since CDS_PLAYEND=0)
//   status -1 = failed    -> CDS_ERROR   | door
static void emit_playend_notify(int status)
{
	uint8_t r[2];
	r[0] = 0x04;
	if (status < 0)        r[1] = CDS_ERROR;
	else if (status == 0)  r[1] = CDS_PLAYING | 0x02;
	else                   r[1] = CDS_PLAYEND;
	r[1] |= cd_door;
	akiko_send_response(r, 2);
	akiko_dbg("PLAYEND_NOTIFY status=%d -> %02x\n", status, r[1]);
}

// 0x01 — STOP. akiko.cpp:989-1003.
static void cmd_stop(const uint8_t *cmd)
{
	uint8_t r[2];
	r[0] = cmd[0];
	r[1] = cd_media_present() ? 0x00 : (CH_ERR_NODISK | cd_door);
	cd_playing = 0;
	cd_paused = 0;
	cd_data_lba_base = -1;                       // cancel any data-mode read
	// Phase 33: tear down any in-flight CDDA pump. The FIFO will drain
	// naturally over the next ~13 ms (588 stereo samples remaining at
	// most). No need to flush — RTL just stops getting refills and the
	// AUDIO_L/R outputs go to silence on FIFO empty.
	// A drive told to stop stops: what the FIFO still holds is dropped rather
	// than played out after the STOP (up to ~46 ms, or ~186 ms with the large
	// buffer).
	if (cd_cdda_lba_next >= 0 || cd_cdda_draining) akiko_cdda_play_end(true, "stopped");
	cd_cdda_lba_next = -1;
	cd_cdda_lba_end  = -1;
	cd_cdda_drv      = NULL;
	// If a play-started ack is still pending from a prior MULTI audio that
	// just got STOPped, swallow it. Conversely, a play-ended timeout (-2/-1)
	// is a legitimate "engine just finished" signal and stays armed so BIOS
	// sees the natural end-of-play frame.
	if (cd_audio_timeout > 0) cd_audio_timeout = 0;
	cd_audio_play_until_ms = 0;                  // P4: cancel pending natural end
	akiko_send_response(r, 2);
	akiko_dbg("STOP\n");
}

// 0x02 — PAUSE. WinUAE akiko.cpp:1005-1024. checkerr() at line 1014 returns
// CH_ERR_NODISK | cdrom_door if no disc. We were returning 0 in that case,
// telling BIOS "drive idle, fine" instead of "no disc, waiting for media".
static void cmd_pause(const uint8_t *cmd)
{
	uint8_t r[2];
	r[0] = cmd[0];
	if (!cd_media_present()) {
		r[1] = CH_ERR_NODISK | cd_door;
	} else {
		r[1] = (cd_playing ? CDS_PLAYING : 0) | cd_door;
	}
	// 2026-05-15 WinUAE-parity fix (akiko.cpp:1012): PAUSE stops the TOC
	// drip immediately. CR2 issues PAUSE while the post-cmd-info scan-TOC
	// drip is still pushing frames; without this, we keep firing 0x06-
	// shaped async frames at BIOS during pause, leaving BIOS in a stale
	// "TOC mode" state that prevents it from re-enabling CDFLAG_ENABLE on
	// the next PLAY DATA — the bridge then sits with sec_req silent for
	// 57+ seconds until BIOS times out, by which time the boot has hung.
	toc_push_idx     = -1;
	toc_push_last_ms = 0;
	// WinUAE cdrom_command_pause (akiko.cpp:1011) clears cdrom_audiotimeout
	// unconditionally as the first act of PAUSE. We deliberately do NOT copy
	// that verbatim: our cd_audio_timeout carries semantics WinUAE's field
	// does not. WinUAE's cdrom_audiotimeout only ever holds a positive
	// "play started" countdown, so an unconditional clear is harmless there.
	// Ours also uses negative values (-1/-2/-3) to encode a pending, not-yet-
	// emitted "play ended / play failed" async frame (see the state machine
	// in the poll loop and the arm sites in cmd_multi / akiko_cdda_pump).
	// Clearing those on PAUSE would swallow an end-of-play notification BIOS
	// is waiting on. So we mirror cmd_stop's rule: drop only a pending
	// positive "play started" ack (you paused — you do not want a delayed
	// "now playing" frame) and let a negative end-of-play emission survive.
	if (cd_audio_timeout > 0) cd_audio_timeout = 0;
	// WinUAE early-outs with `if (cdrom_paused) return 2;` (akiko.cpp:1017)
	// before setting cdrom_paused = 1, so a PAUSE arriving while already
	// paused changes no state — it still returns the status frame but does
	// not re-arm anything. Match that: a redundant PAUSE is idempotent. The
	// TOC-drip teardown and the positive-ack clear above still run first,
	// exactly as WinUAE runs its cdrom_toc_counter / cdrom_audiotimeout
	// writes ahead of its early-out.
	if (cd_paused) {
		akiko_send_response(r, 2);
		akiko_dbg("PAUSE (already paused; playing=%d, present=%d)\n",
		          cd_playing, cd_media_present());
		return;
	}
	cd_paused = 1;
	akiko_send_response(r, 2);
	akiko_dbg("PAUSE (playing=%d, present=%d)\n", cd_playing, cd_media_present());
	// How many sectors the guest took before it stopped the read.
	//
	// This is the sharpest difference we have between a boot that works and
	// one that hangs: the failing rounds pause after about twenty sectors, the
	// working ones after at least twenty-four. "At least", because the only
	// instrument was the per-arm sector trace, and that is capped at 24 lines.
	//
	// Raising the cap is the obvious fix and the wrong one. akiko_diag() is a
	// synchronous fopen/fwrite/fclose and the trace sits on the sector path, so
	// a bigger cap buys the count by perturbing the timing that is itself under
	// suspicion -- the same mistake as the 17,000-line no-armed-read log, which
	// cost more than the condition it reported. cd_sec_pushed already counts
	// every sector of the current read exactly, so one line here at the moment
	// of the pause gives the true figure for nothing.
	if (cd_data_lba_base != -1) {
		akiko_diag("[akiko] PAUSE during a data read: %u sectors delivered "
		           "(base=%d, fpga_ctr=%u)",
		           cd_sec_pushed, cd_data_lba_base, akiko_read_sec_counter());
	}
}

// 0x03 — UNPAUSE. WinUAE akiko.cpp:1027-1044. Same checkerr() pattern.
static void cmd_unpause(const uint8_t *cmd)
{
	uint8_t r[2];
	r[0] = cmd[0];
	if (!cd_media_present()) {
		r[1] = CH_ERR_NODISK | cd_door;
	} else {
		r[1] = (cd_playing ? CDS_PLAYING : 0) | cd_door;
	}
	cd_paused = 0;
	akiko_send_response(r, 2);
	akiko_dbg("UNPAUSE (playing=%d, present=%d)\n", cd_playing, cd_media_present());
}

// 0x04 — PLAY/READ. akiko.cpp:1257ff.
//   cmd[1..3] = start MSF (BCD), cmd[4..6] = end MSF (BCD).
//   cmd[7] bit 7: 1 = data read, 0 = audio play.
//   cmd[8] bit 6: 1 = 2x CD speed, 0 = 1x (WinUAE akiko.cpp:1055).
// We *record* the LBAs but do not actually start audio/data — that's M4.
// cdrom_speed is the rate the guest commanded, and mmcd_drive serves at it;
static int cdrom_speed = 1;  // 1x or 2x; updated each cmd_multi

// Where the head is, and the earliest the next sector may be delivered.
//
// A real drive moves its head before it streams; we deliver the first sector of
// a new read instantly, from anywhere to anywhere. cd_head_lba follows what we
// actually served, and an arm that jumps somewhere else sets cd_ready_at_us far
// enough ahead to pay for the trip. Only mmcd_drive, the authentic mode, pays
// it -- the override rates are there for people who want loading over realism.
static int32_t cd_head_lba      = -1;    // -1 = unknown, i.e. just spun up
static int64_t cd_ready_at_us   = 0;     // 0 = no outstanding mechanical delay

// Charge the mechanical cost of moving the head to `to_lba`, if the authentic
// mode is selected. Also used for audio, which seeks exactly like data does.
static void akiko_arm_seek(int32_t to_lba, const char *what)
{
	if (minimig_config.cd_speed != mmcd_drive) return;

	drive_t *drv = cd_find_drive();
	uint32_t span = 0;
	if (drv && drv->track_cnt > 0) span = drv->track[drv->track_cnt - 1].start;

	const int64_t seek_us = akiko_seek_us(cd_head_lba, to_lba, span);
	if (seek_us <= 0) return;

	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	const int64_t now_us = (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
	const int64_t ready  = now_us + seek_us;
	if (ready > cd_ready_at_us) cd_ready_at_us = ready;

	akiko_diag("[akiko] seek %s: %d -> %d, %lld us", what,
	           cd_head_lba, to_lba, (long long)seek_us);
}

static void cmd_multi(const uint8_t *cmd)
{
	uint8_t r[2];
	r[0] = cmd[0];

	int new_speed = (cmd[8] & 0x40) ? 2 : 1;
	if (new_speed != cdrom_speed) {
		akiko_diag("[akiko] cdrom_speed change %dx -> %dx (cmd8=0x%02x)",
		           cdrom_speed, new_speed, cmd[8]);
		cdrom_speed = new_speed;
		// Changing rate is a spindle change. The drive settles before it can
		// stream again, which is why this is charged once per change and not
		// per sector.
		if (minimig_config.cd_speed == mmcd_drive) {
			struct timespec ts;
			clock_gettime(CLOCK_MONOTONIC, &ts);
			const int64_t now_us = (int64_t)ts.tv_sec * 1000000LL
			                     + ts.tv_nsec / 1000LL;
			const int64_t ready = now_us + AKIKO_SPEED_SETTLE_US;
			if (ready > cd_ready_at_us) cd_ready_at_us = ready;
		}
	}

	if (!cd_media_present()) {
		// An empty drive answers CH_ERR_NODISK, the same as STOP, PAUSE and
		// UNPAUSE already do -- WinUAE's checkerr(), akiko.cpp:1014.
		//
		// This branch used to answer 0x01: the door bit with CH_ERR_OK, which
		// tells the guest "no error, carry on" about a drive holding nothing.
		// It is the same mistake the other three commands were fixed for, and
		// it was inherited rather than chosen -- it predates the commit that
		// last touched this condition.
		//
		// It matters because of WHO asks. `checkdisk` is a resident in the CD32
		// extended ROM at priority 49, so it runs before almost anything else
		// and probes with a READ TOC (op 0x04, seekpos < 0). During the cold-boot
		// announce hold the drive is deliberately reporting empty, so that probe
		// lands here -- on every boot this core has ever done. See
		// docs/cd32-extended-rom-modules.md for how the ROM is laid out.
		r[1] = CH_ERR_NODISK | cd_door;
		akiko_send_response(r, 2);
		akiko_diag("[akiko] MULTI: no disk (status=0x%02x)", r[1]);
		return;
	}

	// WinUAE uses signed msf2lsn — values before pre-gap (MSF 00:00:00)
	// produce a negative LSN which the BIOS uses as the "scan TOC" sentinel
	// in the PLAY branch. Match by checking the raw MSF before the lossy
	// uint subtract.
	uint32_t s_msf_total = (((uint32_t)bcd_to_bin(cmd[1]) * 60u
	                       + bcd_to_bin(cmd[2])) * 75u + bcd_to_bin(cmd[3]));
	bool seek_negative = (s_msf_total < 150u);
	uint32_t s_lba = s_msf_total - 150u;          // lossy when seek_negative
	uint32_t e_lba = msf_to_lba(bcd_to_bin(cmd[4]), bcd_to_bin(cmd[5]), bcd_to_bin(cmd[6]));

	cd_play_start_lba = s_lba;
	cd_play_end_lba   = e_lba;

	// cmd[7] bit 7 = data read. Match WinUAE akiko.cpp:1063 — bit 7 only.
	// Earlier code also accepted bit 6 (0x40) as data_read on a speculative
	// CF observation, but log analysis (63,728 PLAY DATA arms in CF boot)
	// shows zero bit-6-only arms; CF always sets bit 7. Bit 6 is unspecified
	// in the CD32 Akiko surface and accepting it as data_read would
	// misclassify any future bit-6 use (likely a scan/seek flag).
	bool data_read = (cmd[7] & 0x80) != 0;
	if (data_read) {
		// Audio-track refusal. CR2/HQ2/Microcosm 2026-05-08: BIOS issues
		// PLAY DATA on LBAs that fall inside audio tracks (CR2 LBA 37224,
		// HQ2 LBA 25667 in pregap then 49810 in track 2 body, Microcosm
		// 19213-area). Pushing real audio bytes produces a 4 ms garbage-
		// CMD storm; pushing silence with counter advance feeds the BIOS
		// file walker zeros that get re-encoded as a next-extent pointer;
		// holding sec_req deadlocks BIOS.
		//
		// Synchronous refusal with CDS_PLAYEND mirrors WinUAE's natural
		// play-end notification — BIOS sees the play has ended, treats
		// the requested file as truncated, and walks to the next dirent.
		// CDS_ERROR alone makes HQ2 retry the same LBA forever.
		//
		// Pregap classification: 150 frames before a track's body start
		// belong to that track per MMC. Without explicit handling, LBAs
		// in the gap (HQ2 25663-25812) fall through both per-track
		// ranges, prefetch returns silence, BIOS reads zeros as a dirent
		// extent and arms PLAY DATA at a garbage LBA.
		drive_t *drv2 = cd_find_drive();
		bool start_is_audio = false;
		bool start_is_oob   = false;
		// seek_negative => s_msf_total < 150, so s_lba underflowed to a huge
		// uint32 (e.g. msf 00:01:54 → s_lba = 4294967275). The classification
		// below compares as uint32 and would trip the OOB branch on the wrap,
		// silently refusing a legitimate pre-gap PLAY DATA. Skip classification
		// in that case and arm the read with a SIGNED negative cd_data_lba_base;
		// akiko_handle_sec_req's per-sector signed-LBA path skip-pushes the
		// pre-gap sectors and serves real data once the counter crosses zero.
		// (Deep Core 2026-05-09: BIOS issued PLAY DATA at start_lba=4294967275
		// = -21 and the OOB branch refused it silently. Confirmed in log:
		// "PLAY DATA REFUSED oob start_lba=4294967275 (cmd7=0x80) — silent".)
		if (!seek_negative && drv2) {
			int real_tracks2 = drv2->track_cnt > 0 ? drv2->track_cnt - 1 : 0;
			uint32_t lead_out2 = (real_tracks2 > 0) ? drv2->track[real_tracks2].start : 0;
			if (lead_out2 && s_lba >= lead_out2) {
				start_is_oob = true;
			}
			for (int i = 0; i < real_tracks2 && !start_is_oob; i++) {
				uint32_t body_end = drv2->track[i].start + drv2->track[i].length;
				if (s_lba >= drv2->track[i].start && s_lba < body_end) {
					start_is_audio = !(drv2->track[i].attr & 0x40);
					break;
				}
				// Pregap region between this track's body end and next
				// track's start. Belongs to the NEXT track per MMC, so
				// classify by the next track's attr.
				if (i + 1 < real_tracks2 &&
				    s_lba >= body_end && s_lba < drv2->track[i + 1].start) {
					start_is_audio = !(drv2->track[i + 1].attr & 0x40);
					break;
				}
			}
		}
		if (start_is_audio) {
			// AUDIO refusal: CDS_ERROR causes HQ2 BIOS to retry the same
			// LBA forever (~36 k retries observed). CDS_PLAYEND mirrors
			// WinUAE's natural-end notification: BIOS sees "play ended",
			// treats the requested file as truncated/empty, and walks to
			// the next directory entry.
			cd_data_lba_base = -1;
			r[1] = CDS_PLAYEND | cd_door;
			akiko_diag("[akiko] PLAY DATA REFUSED audio start_lba=%u (cmd7=0x%02x)",
			           s_lba, cmd[7]);
		} else if (start_is_oob) {
			// OOB refusal: mirror WinUAE exactly (akiko.cpp:1078-1082 for
			// data plays + 1595 is_valid_data_sector + 1361-1362 skip-push).
			// WinUAE returns 0x02 (play started) synchronously regardless
			// of LBA validity, then declines to push PBX bytes for invalid
			// sectors. BIOS waits for PBX, eventually times out internally,
			// and re-reads the parent dirent rather than walking the
			// corrupt linked list.
			//
			// Earlier attempt: CDS_PLAYEND synchronously. That works for
			// AUDIO but creates a tight walk-loop on OOB — BIOS sees
			// "play ended", abandons, and tries the NEXT corrupt dirent
			// pointer immediately. Fast-CHD boots stay clean (BIOS never
			// goes OOB), but slow-CHD boots burn 9 k+ refusals/120 s
			// without recovery.
			cd_data_lba_base = -1;
			r[1] = 0x02;
			akiko_diag("[akiko] PLAY DATA REFUSED oob start_lba=%u (cmd7=0x%02x) — silent (no PBX, no playend)",
			           s_lba, cmd[7]);
		} else {
			// M4: arm the PBX sector fetcher. cdrom_sector_counter on the FPGA
			// is reset to 0 on CDFLAG_ENABLE rising (akiko.cpp:1973-1976), so
			// LBA = base + counter holds across the full read pass.
			cd_data_lba_base = (int32_t)s_lba;

			// Phase 3 item 7: point physical_disc's background prefetch lane
			// at the LBA the BIOS is about to stream. This is the whole reason
			// the worker thread exists -- without a hint its lane_cursor never
			// moves ahead of where we already read, so it prefetches nothing
			// and every sector request becomes a synchronous SG_IO burst
			// inside user_io_poll(). No-op on CHD.
			if (drv2 && drv2->phys) physical_disc_seek_hint((int)s_lba);
			// 2026-05-15 WinUAE-parity fix: cmd_multi at akiko.cpp:1054 sets
			// cdrom_paused = 0 unconditionally on entry. Our scan-TOC and
			// audio-play branches do this, but the data branch was missing it.
			// CR2 fails the sequence scan-TOC → PAUSE → PAUSE → PLAY DATA
			// because cd_paused stays 1 from the pause; bridge CDDA pump is
			// gated by it. (The earlier broader patch that also cleared
			// cd_playing/cd_cdda_lba_next/end broke CR2 by tearing down audio
			// state — only cd_paused needs flipping here.)
			cd_paused = 0;
			// ...but the AUDIO has to stop. WinUAE's cdrom_command_multi calls
			// cdaudiostop() for every MULTI, data reads included (akiko.cpp:
			// 1052), because the head cannot be on the music and the data at
			// once. Without this, clearing cd_paused above RESUMED the pump: a
			// game that pauses its music to load (SSF2T between rounds) got the
			// music back mid-load, and every prefetch refill -- a 128-sector
			// CHD read, 30-65 ms measured -- starved the FIFO and stuttered it.
			//
			// Only the pump goes. cd_playing and the play-state machine are
			// left exactly as they were, which is the line the CR2 regression
			// above drew: tearing those down is what broke its boot.
			if (cd_cdda_lba_next >= 0 || cd_cdda_draining) {
				akiko_diag("[akiko] CDDA stopped by PLAY DATA at lba=%d", cd_cdda_lba_next);
				akiko_cdda_play_end(true, "stopped by a data read");
				cd_cdda_lba_next = -1;
				cd_cdda_lba_end  = -1;
				cd_cdda_drv      = NULL;
			}
			r[1] = 0x02;
			// 2026-06-05 Deep Core counter-drift diagnostic: log the FPGA
			// cdrom_sector_counter AT ARM TIME. If the BIOS issues successive
			// READ DATA without re-pulsing CDFLAG_ENABLE, the counter is NOT
			// reset between reads, so LBA=base+counter delivers base+leftover
			// (wrong sector) — deterministic, matches the read-#3 divergence.
			akiko_arm_seek((int32_t)s_lba, "data");
			cd_sec_dbg_n = 0;   // reopen the trace window for this read
			// The guest is plainly listening, so the re-announce net retires
			// for the rest of this core load.
			cd_data_armed_ever   = true;
			cd_reannounce_due_ms = 0;
			// prev= is the read that just ended, counted exactly rather than
			// inferred from a trace capped at 24 lines. Six reads make up a
			// boot, so this one field turns each round into a sector profile.
			akiko_diag("[akiko] PLAY DATA arm: start_lba=%d (cmd7=0x%02x) "
			           "fpga_ctr@arm=%u prev=%u",
			           (int32_t)s_lba, cmd[7], akiko_read_sec_counter(),
			           cd_sec_pushed);
			cd_sec_pushed     = 0;
			cd_sec_last_ms    = (uint32_t)GetTimer(0);
			cd_stall_reported = false;
		}
	} else if (seek_negative) {
		// PLAY with seekpos < 0 = "scan TOC" trigger (akiko.cpp:1095-1097).
		// Start streaming TOC entries to the BIOS one frame at a time.
		// Phase 23: WinUAE sets r[1] = 0 for scan-TOC (default from line 1057),
		// not 0x42. The 0x42 "play started" status is reserved for actual
		// audio play (seekpos >= 0, line 1099). Our 0x42 here was telling
		// BIOS "play has started" which conflicts with the TOC scan that
		// follows — likely keeping BIOS in audio-play state machine instead
		// of letting it transition to data-read after the TOC.
		cd_data_lba_base = -1;
		cd_playing = 0;
		cd_paused = 0;
		toc_push_idx = (toc_point_count > 0) ? 0 : -1;
		// The first entry waits a full period, as a drive's would. Each entry
		// the ROM receives makes its interrupt code blink the LED through the
		// same staging buffer the task sends commands from, with no lock
		// until the send has begun. Pushed at once, the entry landed 0.6 ms
		// after the READ TOC, between the task's next staging write and its
		// send, once the FMV ROM ran from the 68020 cache: the task sent the
		// LED's sequenced opcode 0x55 as its own, looked that up in its length
		// table, and put 106 bytes in the ring. Every boot, deterministically
		// (FringeCoder/AmigaCD docs/fmv-plan.md, run v34).
		toc_push_last_ms = (uint32_t)GetTimer(0);
		r[1] = 0x00;                              // scan-TOC: no play-started flag
		akiko_diag("[akiko] MULTI scan-TOC trigger (points=%u)", toc_point_count);
	} else {
		// PLAY AUDIO. Synchronous ack (0x42 = "play starting") first; the
		// poll loop emits the asynchronous "play started" follow-up via the
		// cd_audio_timeout state machine. BIOS gates audio-cued game
		// progress on the async frame — without it, titles that start a
		// CDDA cue (Banshee, Speris Legacy, JP3) hang.
		//
		// Phase 33: arm the CDDA streaming pump. cd_cdda_lba_next/end and
		// cd_cdda_drv form the pump's working set; the poll loop's
		// akiko_cdda_pump() then pushes one sector per FIFO-ready tick and
		// fires playend_notify(1) on natural end via cd_audio_timeout = -1.
		akiko_arm_seek((int32_t)s_lba, "audio");
		cd_data_lba_base = -1;
		cd_playing = 1;
		cd_paused = 0;
		r[1] = 0x42;
		cd_audio_timeout = 2;

		// Validate: drive present, non-empty range, range falls inside an
		// audio track (cd_read_audio_sector probes the track table on each
		// read; we sanity-check the start LBA up front so an invalid PLAY
		// fails synchronously via cdrom_audiotimeout = -3 → playend_notify
		// (-1), matching WinUAE akiko.cpp:1432-1435).
		drive_t *drv = cd_find_drive();
		bool valid = false;
		if (drv && e_lba > s_lba) {
			// Probe the start LBA only; the rest of the range will be
			// caught by the pump's per-sector validation. This is cheap
			// (no SPI, just a read of the in-memory track table via the
			// same logic cd_read_audio_sector uses).
			int real_tracks = drv->track_cnt > 0 ? drv->track_cnt - 1 : 0;
			for (int i = 0; i < real_tracks; i++) {
				uint32_t end = drv->track[i].start + drv->track[i].length;
				if (s_lba >= drv->track[i].start && s_lba < end) {
					if (!(drv->track[i].attr & 0x40)) valid = true;
					break;
				}
			}
		}

		if (valid) {
			// Idempotent re-PLAY guard (Liberation/Captive II, Deep Core
			// 2026-05-30): these titles poll PAUSE (op=0x02) then re-issue an
			// IDENTICAL PLAY AUDIO (op=0x04) every ~0.88 s. Unconditionally
			// re-arming cd_cdda_lba_next to s_lba rewound the pump to the track
			// start each poll, so the track never advanced (looping music). If
			// a play is already in progress for the same drive+range and the
			// pump position is still inside [s_lba,e_lba), leave cd_cdda_lba_next
			// alone so playback continues; only re-arm on a new/idle range.
			bool same_range_inflight =
				(cd_cdda_drv == drv) &&
				(cd_cdda_lba_end == (int32_t)e_lba) &&
				(cd_cdda_lba_next >= (int32_t)s_lba) &&
				(cd_cdda_lba_next <  (int32_t)e_lba);
			cd_cdda_drv      = drv;
			if (!same_range_inflight) {
				akiko_cdda_play_begin();
				cd_cdda_lba_next = (int32_t)s_lba;
				cd_cdda_lba_end  = (int32_t)e_lba;
				cd_cdda_q_pos    = (int32_t)s_lba;
			}
			cd_cdda_q_end = (int32_t)e_lba;
			// Wall-clock fallback no longer needed — pump fires playend
			// from natural-end detection on its own. Leave armed at 0.
			cd_audio_play_until_ms = 0;
			if (same_range_inflight) {
				akiko_dbg("CDDA re-PLAY same range s=%u e=%u next=%d kept\n",
				          s_lba, e_lba, cd_cdda_lba_next);
				akiko_diag("[akiko] CDDA re-PLAY same range s_lba=%u e_lba=%u next=%d (position kept)",
				           s_lba, e_lba, cd_cdda_lba_next);
			} else {
				akiko_dbg("CDDA arm s=%u e=%u\n", s_lba, e_lba);
				akiko_diag("[akiko] CDDA arm: s_lba=%u e_lba=%u (drv=%p)",
				           s_lba, e_lba, (void*)drv);
			}
		} else {
			// Bad range or wrong track type — schedule asynchronous
			// failure notify. The synchronous 0x42 ack is already in r[]
			// (sent below); the pump stays idle and the timeout walks
			// 2 → 1 → emit "started", then we override with -3 below to
			// also send the failure frame. Simpler: skip the "started"
			// sequence entirely by going straight to -3.
			if (cd_cdda_lba_next >= 0 || cd_cdda_draining) akiko_cdda_play_end(true, "replaced (invalid PLAY)");
			cd_cdda_drv      = NULL;
			cd_cdda_lba_next = -1;
			cd_cdda_lba_end  = -1;
			cd_audio_timeout = -3;
			cd_audio_play_until_ms = 0;
			cd_playing       = 0;
			akiko_diag("[akiko] CDDA arm INVALID: drv=%p s_lba=%u e_lba=%u",
			           (void*)drv, s_lba, e_lba);
		}
	}

	akiko_send_response(r, 2);
	akiko_dbg("PLAY %s start=%u(%s) end=%u\n",
		data_read ? "DATA" : "AUDIO", s_lba, seek_negative ? "neg" : "pos", e_lba);
}

// 0x05 — LED control. cmd[1] bit 7 set means "respond with new state".
//   Form A (bit7 set): 2-byte response { cmd, led_state }.
//   Form B (bit7 clr): 1-byte response { cmd } (just an ack).
static void cmd_led(const uint8_t *cmd)
{
	uint8_t r[2];
	r[0] = cmd[0];

	if (cmd[1] & 0x80) {
		cd_led_state = cmd[1] & 0x01;
		r[1] = cd_led_state;
		akiko_send_response(r, 2);
	} else {
		// Phase 21: WinUAE akiko.cpp:917-922 returns 0 here, dispatcher at
		// line 1288 calls set_status(DRIVEXMIT) which is "not used by ROM,
		// PIO mode" (akiko.cpp:416). Net effect = no buffer push, no IRQ.
		// We were pushing 1 byte + checksum = 2 bytes that BIOS read as
		// part of the next response, putting our RX buffer 2 bytes ahead
		// of BIOS's RXCMP tracking. Drop the response entirely.
	}
	akiko_dbg("LED cmd1=%02x state=%d\n", cmd[1], cd_led_state);
}

// 0x06 — SUBQ. WinUAE akiko.cpp:1124-1134 + cd_qcode at 706-755.
// Response layout (15 bytes):
//   r[0]    = cmd echo
//   r[1]    = 0
//   r[2..14] = 13-byte Q-code payload, of which 11 are used:
//     [2+0] reserved
//     [2+1] CtlAdr (control nibble in high, adr=1 in low)
//     [2+2] Track (BCD)
//     [2+3] Index (BCD, always 1 for our purposes)
//     [2+4..6] TrackPos M/S/F (BCD, relative to track start with 2-sec pre-gap)
//     [2+7] reserved
//     [2+8..10] DiskPos M/S/F (BCD, absolute with 2-sec pre-gap)
//     [2+11..12] reserved
// If qcode is invalid (no play / no read), set r[2+2]=0x80 sentinel and
// leave the rest zero — mirrors WinUAE's `qcode_valid==0` early-return.
static void cmd_subq(const uint8_t *cmd)
{
	uint8_t r[15];
	memset(r, 0, sizeof(r));
	r[0] = cmd[0];

	drive_t *drv = cd_find_drive();
	uint32_t cur_lba = 0;
	bool valid = false;

	if (drv) {
		if (cd_data_lba_base >= 0) {
			// Active data read: counter gives offset within the burst.
			cur_lba = (uint32_t)cd_data_lba_base + akiko_read_sec_counter();
			valid = true;
		} else if (cd_playing && cd_cdda_q_pos >= 0) {
			// Audio play (Phase 33): pump tracks the next-to-push LBA.
			// Report the position of the sector we *just* pushed
			// (cd_cdda_lba_next - 1) so qcode advances frame-by-frame
			// across the play range. WinUAE's qcode comes from the audio
			// renderer's frame counter — same effect.
			cur_lba = (uint32_t)cd_cdda_q_pos;
			// With the large buffer the sector just pushed is up to 13
			// sectors ahead of the one being heard. Report the audible one,
			// which is what a drive's Q channel describes. The normal buffer
			// reports exactly as before (cdda_buffered_sectors() is 0).
			{
				const int32_t behind = cdda_buffered_sectors();
				if (behind > 0) {
					const int32_t floor_lba = (int32_t)cd_play_start_lba;
					int32_t audible = cd_cdda_q_pos - behind;
					if (audible < floor_lba) audible = floor_lba;
					cur_lba = (uint32_t)audible;
				}
			}
			// WinUAE akiko.cpp:742-750 "end of disc position is not missed":
			// within ~10 frames of the play end, clamp to the exact end so a
			// game polling SUBQ for end-of-audio (DotC) actually sees it.
			if (cd_cdda_q_end > 0 && (cd_cdda_q_end - (int32_t)cur_lba) < 10)
				cur_lba = (uint32_t)cd_cdda_q_end;
			valid = true;
		} else if (cd_playing && cd_play_start_lba > 0) {
			// Pump idle but cd_playing still set (e.g. mid-pump-arm
			// transition). Fall back to recorded start position.
			cur_lba = cd_play_start_lba;
			valid = true;
		}
	}

	if (!valid) {
		r[2 + 2] = 0x80;                    // qcode-invalid sentinel
		akiko_send_response(r, 15);
		return;
	}

	// Locate the track containing cur_lba (linear scan; track_cnt is small).
	int trk_idx = 0;
	int real_tracks = drv->track_cnt > 0 ? drv->track_cnt - 1 : 0;
	for (int i = 0; i < real_tracks; i++) {
		uint32_t end = (i + 1 < drv->track_cnt) ? drv->track[i + 1].start
		                                        : drv->track[i].start + drv->track[i].length;
		if (cur_lba >= drv->track[i].start && cur_lba < end) {
			trk_idx = i;
			break;
		}
	}

	const track_t &t = drv->track[trk_idx];
	// CtlAdr: track attr already holds the control bits in the high nibble
	// (0x40 = data, 0x00 = audio). adr=1 in low nibble (current Q-mode).
	uint8_t ctl_adr = (uint8_t)((t.attr & 0xf0) | 0x01);

	// Two different times, and only one of them carries the pre-gap.
	//
	// The Q channel in mode 1 reports the running time WITHIN THE TRACK, which
	// starts at 00:00:00 at index 1, and the ABSOLUTE time, where lba 0 is
	// 00:02:00 because the two-second lead-in is counted. This added 150 to
	// both, so every track-relative position came back two seconds high -- a
	// player sitting on the first frame of a track would read 00:02:00.
	//
	// Saturate at the track start if cur_lba sits before it; that should not
	// happen in steady state, and a wrapped unsigned here would read as 14 hours.
	uint32_t trk_lsn  = (cur_lba >= t.start) ? (cur_lba - t.start) : 0u;
	uint32_t disk_lsn = cur_lba + 150u;

	uint32_t tm = (trk_lsn / 75u) / 60u;
	uint32_t ts = (trk_lsn / 75u) % 60u;
	uint32_t tf =  trk_lsn % 75u;
	uint32_t dm = (disk_lsn / 75u) / 60u;
	uint32_t ds = (disk_lsn / 75u) % 60u;
	uint32_t df =  disk_lsn % 75u;

	r[2 + 0] = 0;
	r[2 + 1] = ctl_adr;
	r[2 + 2] = bin_to_bcd((uint8_t)t.number);
	r[2 + 3] = bin_to_bcd(1);                       // Index 1
	r[2 + 4] = bin_to_bcd((uint8_t)tm);
	r[2 + 5] = bin_to_bcd((uint8_t)ts);
	r[2 + 6] = bin_to_bcd((uint8_t)tf);
	r[2 + 7] = 0;
	r[2 + 8] = bin_to_bcd((uint8_t)dm);
	r[2 + 9] = bin_to_bcd((uint8_t)ds);
	r[2 + 10] = bin_to_bcd((uint8_t)df);

	akiko_send_response(r, 15);
	akiko_dbg("SUBQ trk=%u lba=%u tpos=%u:%u:%u dpos=%u:%u:%u\n",
	          t.number, cur_lba, tm, ts, tf, dm, ds, df);
}

// Catch-all for unknown / reserved opcodes. akiko.cpp:1161-1191 style.
static void cmd_bad(const uint8_t *cmd, uint8_t err_code)
{
	uint8_t r[2];
	r[0] = (uint8_t)((cmd[0] & 0xf0) | 5);   // top nibble preserved, low = 5
	r[1] = err_code | cd_door;
	akiko_send_response(r, 2);
	akiko_diag("[akiko] BAD cmd=%02x err=%02x", cmd[0], err_code);
}

// -----------------------------------------------------------------------------
// M4 PBX sector channel
// -----------------------------------------------------------------------------

// Read the FPGA's current cdrom_sector_counter (one word on the sec
// sub-channel, 0xF500). The bridge presents hps_sec_status on every read
// strobe; one word is enough. All 16 bits, as upstream has it since
// Main_MiSTer edfe8d7: at 8 bits the counter wrapped after 256 sectors in one
// ENABLE period and base+counter served the start of the read again. A core
// with the 8-bit counter (ours until it takes Minimig-AGA 3192739) gives a
// zero high byte -- fastchip.v pads it -- so it reads exactly as before.
static uint16_t akiko_read_sec_counter(void)
{
	EnableIO();
	spi8(UIO_DMA_READ);
	spi32_w(AKIKO_SECTOR_ADDR);
	uint16_t w = spi_w(0);
	DisableIO();
	return w;
}

// -----------------------------------------------------------------------------
// Phase 32: NVRAM save-dump (UIO 0xF440)
// -----------------------------------------------------------------------------
// Drain all 1024 NVRAM bytes from the FPGA via UIO_DMA_READ on the nvr
// sub-channel. The bridge presents bytes from an internal address counter
// that resets to 0 on cs rising and increments per uio_rd. host_dout has
// 1-cycle BRAM latency; cs is held many cycles before the first read so
// the first byte is valid by then.
static void akiko_ext_block_write(uint16_t addr, const uint8_t *buf, int bytes)
{
	static uint16_t words[AKIKO_SECTOR_BYTES / 2];
	memcpy(words, buf, bytes);

	int total = bytes / 2;

	EnableIO();
	fpga_spi_fast(UIO_DMA_WRITE);
	fpga_spi_fast(addr);
	fpga_spi_fast(0);
	int off = 0;
	while (off < total) {
		int n = total - off < AKIKO_FILL_CHUNK_WORDS ? total - off : AKIKO_FILL_CHUNK_WORDS;
		fpga_spi_fast_block_write(words + off, n);
		off += n;
		if (off < total) usleep(AKIKO_FILL_GAP_US);
	}
	DisableIO();
}

// On-screen messages for the CD32 save file. Queued where the event happens and
// shown once the OSD is closed: Info() drops a message while a menu is open,
// and the save is written when the OSD opens. Failures take Info()'s priority
// slot so a video mode popup cannot replace them.
static char nvr_notice[64]        = {0};
static int  nvr_notice_ms         = 0;
static int  nvr_notice_priority   = 0;
static bool nvr_block_notice_done = false;  // re-armed with each new load

static void akiko_nvram_notice(const char *msg, int ms, int priority)
{
	snprintf(nvr_notice, sizeof(nvr_notice), "%s", msg);
	nvr_notice_ms = ms;
	nvr_notice_priority = priority;
}

static void akiko_nvram_notice_poll(void)
{
	if (!nvr_notice[0] || menu_present()) return;
	akiko_diag("[akiko] NVR notice: %s", nvr_notice);
	Info(nvr_notice, nvr_notice_ms, 0, 0, 0, nvr_notice_priority);
	nvr_notice[0] = 0;
}

static void akiko_nvram_dump(uint8_t *out_1024)
{
	EnableIO();
	spi8(UIO_DMA_READ);
	spi32_w(AKIKO_NVRAM_ADDR);
	for (int i = 0; i < AKIKO_NVRAM_BYTES; i++) {
		out_1024[i] = (uint8_t)spi_w(0);
	}
	DisableIO();
}

// Canonical SD-block load path. user_io_file_mount registers the .nvr
// as virtual disk slot 0; hps_io fires img_mounted, the in-core FSM in
// AmigaCD.sv asserts sd_rd[0] with sd_lba=0, hps_io reads the file and
// streams every byte on sd_buff_dout / sd_buff_wr / sd_buff_addr, and
// AmigaCD.sv pipes that straight into akiko_nvram.load_we. Sidesteps
// the gp_out CDC freeze that broke the ioctl_download path on hardware.
//
// Userspace returns immediately after mounting — the actual BRAM fill
// happens asynchronously. Verify deferred to a poll-driven check below
// (akiko_nvram_verify_load_pending), once the FPGA-side FSM has had
// time to walk the LBA.
static uint32_t  nvr_verify_due_at_ms = 0;        // 0 = no verify pending
static char      nvr_verify_path[1024];

// A load that does not verify is sent again, a few times, before the slot is
// given up on. On a core whose bridge clears its NVRAM address counter with
// the CD32 reset (before RTL 2026-10-09), a load sent on the first poll after
// a power-on with the disc in the config lands entirely on address 0, and
// the BRAM keeps its .mif image. The same load half a second later, with the
// CPU out of reset, lands. Only retried while the guest has not written the
// NVRAM yet: after that, BRAM holds the game's own data and a reload would
// overwrite it.
#define AKIKO_NVRAM_LOAD_RETRIES   5
#define AKIKO_NVRAM_RETRY_GAP_MS   500
static int       nvr_retry_left       = 0;
static uint32_t  nvr_retry_at_ms      = 0;        // 0 = no retry scheduled

static bool akiko_nvram_load_from_path(const char *path)
{
	struct stat st;
	if (stat(path, &st) != 0) {
		akiko_diag("[akiko] NVR load skip: no file at %s (errno=%d)",
		           path, errno);
		return false;
	}
	if (st.st_size != AKIKO_NVRAM_BYTES) {
		akiko_diag("[akiko] NVR load skip: %s wrong size %lld (want %d)",
		           path, (long long)st.st_size, AKIKO_NVRAM_BYTES);
		return false;
	}

	uint8_t nvr[AKIKO_NVRAM_BYTES];
	FILE *f = fopen(path, "rb");
	if (!f) {
		akiko_diag("[akiko] NVR load FAIL: fopen(%s) errno=%d", path, errno);
		cd_save_load_failed = true;
		akiko_nvram_notice("NVRAM load failed\nSaving is disabled", 5000, 1);
		return false;
	}
	size_t got = fread(nvr, 1, sizeof(nvr), f);
	fclose(f);
	if (got != sizeof(nvr)) {
		akiko_diag("[akiko] NVR load FAIL: read %u of %d bytes from %s",
		           (unsigned)got, AKIKO_NVRAM_BYTES, path);
		cd_save_load_failed = true;
		akiko_nvram_notice("NVRAM load failed\nSaving is disabled", 5000, 1);
		return false;
	}

	akiko_ext_block_write(AKIKO_NVRAM_ADDR, nvr, AKIKO_NVRAM_BYTES);

	akiko_diag("[akiko] NVR loaded (%d bytes from %s) — verify in 100 ms",
	           AKIKO_NVRAM_BYTES, path);
	cd_save_load_failed = false;
	strncpy(nvr_verify_path, path, sizeof(nvr_verify_path) - 1);
	nvr_verify_path[sizeof(nvr_verify_path) - 1] = '\0';
	nvr_verify_due_at_ms = (uint32_t)GetTimer(100);
	return true;
}

// Called from akiko_cd32_poll. When the deferred-verify timer expires,
// dump the BRAM via the existing save sub-channel and compare to what's
// on disk. Sets cd_save_load_failed if mismatch (which gates the
// dirty-detect → save path so we don't overwrite a real file with a
// broken load).
static void akiko_nvram_verify_load_pending(void)
{
	if (nvr_retry_at_ms && CheckTimer(nvr_retry_at_ms)) {
		nvr_retry_at_ms = 0;
		if (akiko_read_status() & AKIKO_STATUS_NVR_DIRTY) {
			akiko_diag("[akiko] NVR load retry abandoned: the game has written NVRAM since");
			cd_save_load_failed = true;
			akiko_nvram_notice("NVRAM load failed\nSaving is disabled", 5000, 1);
			return;
		}
		akiko_diag("[akiko] NVR load retry (%d left)", nvr_retry_left);
		akiko_nvram_load_from_path(nvr_verify_path);
		return;
	}
	if (!nvr_verify_due_at_ms) return;
	if (!CheckTimer(nvr_verify_due_at_ms)) return;
	nvr_verify_due_at_ms = 0;

	uint8_t verify[AKIKO_NVRAM_BYTES];
	akiko_nvram_dump(verify);
	uint8_t expected[AKIKO_NVRAM_BYTES];
	FILE *f = fopen(nvr_verify_path, "rb");
	if (!f) {
		akiko_diag("[akiko] NVR verify: fopen(%s) failed errno=%d",
		           nvr_verify_path, errno);
		cd_save_load_failed = true;
		akiko_nvram_notice("NVRAM load failed\nSaving is disabled", 5000, 1);
		return;
	}
	size_t got = fread(expected, 1, AKIKO_NVRAM_BYTES, f);
	fclose(f);
	if (got != AKIKO_NVRAM_BYTES) {
		akiko_diag("[akiko] NVR verify: short read %zu/%d", got, AKIKO_NVRAM_BYTES);
		cd_save_load_failed = true;
		akiko_nvram_notice("NVRAM load failed\nSaving is disabled", 5000, 1);
		return;
	}
	if (memcmp(expected, verify, AKIKO_NVRAM_BYTES) == 0) {
		akiko_diag("[akiko] NVR loaded %d bytes from %s (verify OK)",
		           AKIKO_NVRAM_BYTES, nvr_verify_path);
		cd_save_load_failed = false;
		return;
	}
	int first_bad = -1, mismatches = 0;
	for (int i = 0; i < AKIKO_NVRAM_BYTES; i++) {
		if (verify[i] != expected[i]) {
			if (first_bad < 0) first_bad = i;
			mismatches++;
		}
	}
	akiko_diag("[akiko] NVR LOAD VERIFY FAILED: %d/%d mismatched (first @ 0x%03x)",
	           mismatches, AKIKO_NVRAM_BYTES, first_bad);
	int logged = 0;
	for (int i = 0; i < AKIKO_NVRAM_BYTES && logged < 32; i++) {
		if (verify[i] != expected[i]) {
			akiko_diag("[akiko]   @0x%03x: got 0x%02x want 0x%02x",
			           i, verify[i], expected[i]);
			logged++;
		}
	}
	cd_save_load_failed = true;
	if (nvr_retry_left > 0 && !(akiko_read_status() & AKIKO_STATUS_NVR_DIRTY)) {
		nvr_retry_left--;
		nvr_retry_at_ms = (uint32_t)GetTimer(AKIKO_NVRAM_RETRY_GAP_MS);
	} else {
		akiko_nvram_notice("NVRAM load failed\nSaving is disabled", 5000, 1);
	}
}

// Atomic save to a specific path: dump → write to .tmp → fsync → rename →
// unlink stale .tmp. Returns true on success. Failure paths log via
// akiko_diag and leave the dirty flag set (next poll re-tries). Note that
// akiko_nvram_dump on the bridge auto-clears the dirty flag at end of the
// read burst, so a successful save is naturally idempotent.
//
// Idempotent-write guard: if the dump matches the file already on disk
// byte-for-byte, skip the rewrite. BIOS often re-writes the same value
// (e.g. an entry-accessed flag that was already set), and we don't want
// to churn the SD card or update mtime for a no-op change.
static bool akiko_nvram_save_to_path(const char *path)
{
	uint8_t buf[AKIKO_NVRAM_BYTES];
	akiko_nvram_dump(buf);

	// Idempotent-write guard + bootstrap-overwrite guard. Read current file
	// (if any) and compare.
	//
	// (a) Idempotent: if dump matches disk byte-for-byte, skip rewrite.
	//     BIOS often re-writes the same value (entry-accessed flag etc.) and
	//     we don't want to churn the SD card or update mtime for a no-op.
	//
	// (b) Bootstrap-overwrite: if dump has ZERO meaningful content past the
	//     FlashFile root header (bytes 25..1023 all zero) AND the disk file
	//     has data there, refuse the write. This catches the destructive
	//     cascade observed 2026-05-04: BIOS rebuilds the empty FlashFile
	//     bootstrap (bytes 0..24 only) from scratch when it can't recognize
	//     the existing NVRAM contents → dirty-detect captures the rebuild
	//     → save would silently overwrite the user's real save with the
	//     bootstrap. Real games leave entry data in the 25..1023 region.
	{
		FILE *cur = fopen(path, "rb");
		if (cur) {
			uint8_t disk_buf[AKIKO_NVRAM_BYTES];
			size_t n = fread(disk_buf, 1, AKIKO_NVRAM_BYTES, cur);
			fclose(cur);
			if (n == AKIKO_NVRAM_BYTES) {
				if (memcmp(disk_buf, buf, AKIKO_NVRAM_BYTES) == 0) {
					akiko_diag("[akiko] NVR save skipped: identical to %s", path);
					return true;
				}
				// Bootstrap-overwrite check
				int buf_entry_nz  = 0;
				int disk_entry_nz = 0;
				for (int i = 25; i < AKIKO_NVRAM_BYTES; i++) {
					if (buf[i])      buf_entry_nz++;
					if (disk_buf[i]) disk_entry_nz++;
				}
				if (buf_entry_nz == 0 && disk_entry_nz > 0) {
					akiko_diag("[akiko] NVR save BLOCKED: about to overwrite "
					           "%s (%d entry bytes) with empty FlashFile bootstrap "
					           "(0 entry bytes) — destructive cascade detected, "
					           "refusing.",
					           path, disk_entry_nz);
					akiko_nvram_notice("NVRAM not saved\nIt would erase the saved game", 5000, 1);
					return false;
				}
			}
		}
	}

	// Ensure target directory exists. mkdir is fine if it already does
	// (EEXIST). Other errors surface during fopen.
	if (mkdir(AKIKO_NVRAM_DIR, 0755) != 0 && errno != EEXIST) {
		akiko_diag("[akiko] NVR mkdir(%s) failed: errno=%d", AKIKO_NVRAM_DIR, errno);
		// fall through — fopen below will report the real failure
	}

	char tmp_path[300];
	snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);

	FILE *f = fopen(tmp_path, "wb");
	if (!f) {
		akiko_diag("[akiko] NVR fopen(%s) failed: errno=%d", tmp_path, errno);
		akiko_nvram_notice("NVRAM save failed\nCheck the SD card", 5000, 1);
		return false;
	}
	size_t wrote = fwrite(buf, 1, AKIKO_NVRAM_BYTES, f);
	int    flush = fflush(f);
	int    fsy   = fsync(fileno(f));
	int    cls   = fclose(f);
	if (wrote != AKIKO_NVRAM_BYTES || flush != 0 || fsy != 0 || cls != 0) {
		akiko_diag("[akiko] NVR write incomplete: wrote=%zu flush=%d fsync=%d close=%d",
		           wrote, flush, fsy, cls);
		unlink(tmp_path);
		akiko_nvram_notice("NVRAM save failed\nCheck the SD card", 5000, 1);
		return false;
	}

	if (rename(tmp_path, path) != 0) {
		akiko_diag("[akiko] NVR rename(%s -> %s) failed: errno=%d",
		           tmp_path, path, errno);
		unlink(tmp_path);
		akiko_nvram_notice("NVRAM save failed\nCheck the SD card", 5000, 1);
		return false;
	}

	akiko_diag("[akiko] NVR saved %d bytes to %s", AKIKO_NVRAM_BYTES, path);
	akiko_nvram_notice("NVRAM saved", 1500, 0);
	return true;
}

// Save wrapper used by the dirty-debounce path in poll. Resolves to the
// per-game save filename if a CD path is active; otherwise falls back to
// the legacy single-file slot so writes that happen with no CD context
// (shouldn't normally occur, but cheap insurance) aren't silently dropped.
//
// Load-failure guard: if the most recent load_from_path verify failed for
// this slot, BRAM is the .mif baseline rather than a faithful mirror of
// disk. Any BIOS write into that baseline is BIOS recreating its
// FlashFile bootstrap, NOT a real user save — persisting it would silently
// overwrite the user's real on-disk save with the empty bootstrap
// (observed 2026-05-04, confirmed via byte diff against pre-reset save).
// Refuse the write until set_cd_path or init re-arms the load.
static bool akiko_nvram_save_to_disk(void)
{
	if (cd_save_load_failed && cd_save_path_active[0]) {
		static bool warned_once = false;
		if (!warned_once) {
			akiko_diag("[akiko] NVR save BLOCKED: load failed for %s — refusing to "
			           "overwrite real save with BIOS bootstrap. Future blocks silent.",
			           cd_save_path_active);
			warned_once = true;
		}
		// Once per load: the blocked write stays dirty, so this path is retried
		// every AKIKO_NVRAM_MIN_SAVE_INTERVAL_MS for as long as the game runs.
		if (!nvr_block_notice_done) {
			nvr_block_notice_done = true;
			akiko_nvram_notice("NVRAM not saved\nLoading the save file failed", 5000, 1);
		}
		return false;
	}
	const char *target = (cd_save_path_active[0])
		? cd_save_path_active
		: AKIKO_NVRAM_FILE_LEGACY;
	return akiko_nvram_save_to_path(target);
}

// ---------------------------------------------------------------------------
// Per-game NVRAM, for the OSD. Declared in akiko_cd32.h.
//
// None of this state was visible anywhere. A CD32 save lives in a file named
// after a hash of the disc, in a directory nobody browses, and when a load
// fails its verify pass the writes stop happening silently -- correctly, to
// avoid overwriting a real save with a half-loaded one, but with no way for
// the player to learn that their saves are no longer being kept.

int akiko_cd32_nvram_info(char *path, int pathsz, int *exists, int *failed)
{
	if (path && pathsz > 0) path[0] = 0;
	if (exists) *exists = 0;
	if (failed) *failed = 0;

	if (!cd_save_path_active[0]) return 0;

	if (path && pathsz > 0) snprintf(path, pathsz, "%s", cd_save_path_active);
	if (exists) {
		struct stat st;
		// Right size as well as present: a truncated file is one
		// akiko_nvram_load_from_path will refuse, so calling it "there" would
		// be describing a save that will not load.
		*exists = (!stat(cd_save_path_active, &st) && st.st_size == AKIKO_NVRAM_BYTES);
	}
	if (failed) *failed = cd_save_load_failed ? 1 : 0;
	return 1;
}

int akiko_cd32_nvram_clear(void)
{
	if (!cd_save_path_active[0]) return 0;

	// Delete FIRST. The poll's dirty-detect can fire between these two steps,
	// and with the file already gone the worst it can do is write the old
	// contents back out -- which the zeroing below then supersedes. The other
	// order leaves a window where the machine's copy is written to a file we
	// are about to remove, and the delete then looks like it did nothing.
	if (unlink(cd_save_path_active) && errno != ENOENT) {
		akiko_diag("[akiko] NVR clear FAILED: unlink(%s) errno=%d",
		           cd_save_path_active, errno);
		return 0;
	}

	// Zero the mirror in BRAM. Without this the running machine still holds
	// the save and the next dirty write puts it straight back, so the file
	// reappears and the clear looks like it was ignored.
	//
	// All-zero is what an unwritten NVRAM looks like to the CD32: the BIOS
	// does not recognise it and rebuilds the empty FlashFile bootstrap in
	// bytes 0..24, which is the state a machine that has never been saved on
	// is in. That is also why the bootstrap-overwrite guard in
	// akiko_nvram_save_to_path exists, and why it will not fight this: it only
	// refuses when the DISK file still has entry data, and it no longer does.
	uint8_t zero[AKIKO_NVRAM_BYTES] = {};
	akiko_ext_block_write(AKIKO_NVRAM_ADDR, zero, AKIKO_NVRAM_BYTES);

	// The save is gone, so nothing has been dirtied since it was loaded and no
	// load has failed. Leaving cd_save_dirty_observed set would make the next
	// disc swap flush this machine's now-empty NVRAM to a file that should not
	// exist; leaving cd_save_load_failed set would keep refusing writes to a
	// slot whose problem has just been deleted.
	cd_save_dirty_observed = false;
	cd_save_load_failed    = false;

	akiko_diag("[akiko] NVR cleared: %s removed, BRAM zeroed", cd_save_path_active);
	return 1;
}

// The sector rate, for the core to pace PBX ships at (akiko.v, status[62:61]).
//
// Compared against what cur_status holds rather than a copy of our own, so a
// status reset anywhere else is put right on the next push instead of leaving
// the core at 8x. user_io_status_set() resends the whole status word, so it is
// called only on a change.
//
// Read per push, as the sleep it replaces read its period: changing the OSD
// setting then has an effect on the disc already in the drive, and a READ that
// commands the other speed is paced at it from its first sector.
static_assert(mmcd_fast == 0 && mmcd_2x == 1 && mmcd_drive == 2,
              "akiko_cd_rate_bits() takes mm_cdSpeed by value");
static void akiko_send_rate(void)
{
	const uint32_t rate = (uint32_t)akiko_cd_rate_bits(minimig_config.cd_speed,
	                                                   cdrom_speed);
	if (user_io_status_get(AKIKO_RATE_STATUS) == rate) return;
	user_io_status_set(AKIKO_RATE_STATUS, rate);
	akiko_diag("[akiko] sector rate code %u (cd_speed=%u, commanded %dx)",
	           rate, (unsigned)minimig_config.cd_speed, cdrom_speed);
}

// Push one sector to the akiko sector_buffer as 1176 16-bit words over the
// ext bus. The old hps_io disk-slot path (UIO_SECTOR_RD on a dedicated VDNUM
// slot, ~0.95 ms/sector) is gone: akiko.v takes words now, and the word-wide
// push is both faster and does not burn a virtual disk slot.
static void akiko_push_sector(const uint8_t *buf)
{
	// No sleep here any more: the core holds each ship to the rate, so the
	// sector goes out the moment it is asked for. See akiko_pace.h.
	akiko_send_rate();

	akiko_ext_block_write(AKIKO_SECTOR_ADDR, buf, AKIKO_SECTOR_BYTES);
}

// -----------------------------------------------------------------------------
// Phase 33 — CDDA streaming (UIO 0xF200, FIFO into rtl/cdda.v)
// -----------------------------------------------------------------------------

// Read one 2352-byte raw audio sector from the CHD into buf. Returns true on
// success, false on any failure (no drive, no chd handle, LBA outside any
// track, LBA inside a non-audio track, CHD read error). Failure leaves buf
// untouched; the caller is expected to push silence.
//
// The CHD parser tags audio tracks with sector_size = 2352 and
// attr & 0x40 == 0 (mister_chd.cpp:135-141). For audio sectors the CHD
// stores the raw 2352 bytes verbatim (big-endian per 16-bit sample, the
// canonical red-book layout). We fetch with mister_chd_read_sector using
// the per-track chd_offset because CHD pads each track to 4-sector
// boundaries — see ide_cdrom.cpp:1143 for the same pattern in the data
// path. Re-implemented here rather than calling cdrom_read_raw_sector
// because that helper (a) zero-fills audio tracks (attr != 0 path
// at line 1865-1898 of ide_cdrom.cpp is for data) and (b) we want to
// validate "is this actually audio" before reading.
static bool cd_read_audio_sector(drive_t *drv, uint32_t lba, uint8_t *buf2352)
{
	if (!drv || !buf2352) return false;
	if (!drv->chd_f && !drv->phys && !drv->f) return false;

	bool index0 = false;
	track_t *track = NULL;
	int real_tracks = drv->track_cnt > 0 ? drv->track_cnt - 1 : 0;
	for (int i = 0; i < real_tracks; i++) {
		uint32_t end = drv->track[i].start + drv->track[i].length;
		if (lba >= drv->track[i].start && lba < end) {
			track = &drv->track[i];
			break;
		}
		// inside the index-0 pregap of the next track (lba < its start
		// but covered by the previous track's data): we don't try to be
		// clever for CDDA, just clamp to the owning track if any.
		if (i + 1 < real_tracks && lba < drv->track[i + 1].start &&
		    lba >= end) {
			track = &drv->track[i];
			index0 = true;
			break;
		}
	}

	if (!track) return false;
	// attr & 0x40 == 0 → audio (CDDA). Refuse to play data tracks as audio.
	if (track->attr & 0x40) return false;
	if (track->sectorSize != AKIKO_CDDA_BYTES) return false;

	if (drv->phys) {
		if (physical_disc_read_sector((int)lba, buf2352, NULL)) return false;
		// READ CD (flags 0x10) returns audio in disc order, i.e.
		// little-endian per 16-bit sample. CHD stores it big-endian, and
		// akiko_push_audio_sector byte-swaps unconditionally on the way to
		// the FIFO. Normalise to CHD order here so the push path stays
		// source-agnostic. Getting this wrong is immediately audible:
		// white noise, not silence.
		uint16_t *s = (uint16_t *)buf2352;
		for (int i = 0; i < AKIKO_CDDA_BYTES / 2; i++) s[i] = bswap_16(s[i]);
		return true;
	}

	if (drv->chd_f) {
		return cdrom_read_raw_sector(drv, lba, buf2352) == 0;
	}

	// Raw cue+bin. The track file holds audio in disc order, so it needs the
	// same swap the physical path does, just done in place afterwards.
	track_t *read_track = track;
	if (index0 && track->number > 1) {
		read_track = &drv->track[track->number - 2];
	}
	if (!cdrom_read_track_raw(read_track, lba, buf2352, AKIKO_CDDA_BYTES)) return false;

	int16_t *samples = (int16_t *)buf2352;
	for (int i = 0; i < AKIKO_CDDA_BYTES / 2; i++) {
		samples[i] = (int16_t)bswap_16((uint16_t)samples[i]);
	}
	return true;
}

// Read the bridge status word and check the cdda_req bit. HIGH means the
// FIFO has room for at least one full sector and we can safely push 2352
// bytes without backpressure stalls on the SPI side.
static bool akiko_audio_fifo_ready(void)
{
	return (akiko_read_status() & AKIKO_STATUS_CDDA_REQ) != 0;
}

// Push 2352 bytes of raw audio to the CDDA FIFO via UIO_DMA_WRITE on the
// cdda sub-channel (0xF200). 2352 bytes = 588 stereo frames × 2 channels
// × 2 bytes/sample. CD audio is stored big-endian per 16-bit sample
// (high byte first); after byte-swapping to host order each 16-bit value
// is one channel sample.
//
// Bridge wiring (hps_ext.v:143, 229-235):
//   cdda_dout <= io_din;           // 16-bit, full word from each spi_w
//   cdda_wr   <= cdda_cs;          // pulses HIGH for one cycle per spi_w
//                                  // when cmd == 0x61 and byte_cnt >= 3
//
// cdda.v then walks LRCK on each rising edge of WRITE (cdda_wr):
//   - First spi_w  → DATA = DIN (left sample)
//   - Second spi_w → BUFFER[WRITE_ADDR] = {DIN, DATA} = {right, left}
//                    (AUDIO_L drives BUFFER_Q[15:0], AUDIO_R drives [31:16])
//
// So we send the LEFT sample as the first 16-bit word, then RIGHT, etc.
// Each spi_w transmits the full 16-bit sample value (the FPGA's io_din is
// 16 bits wide).
static void akiko_push_audio_sector(const uint8_t *buf2352)
{
	const uint16_t *src = (const uint16_t *)buf2352;
	const int nframes = AKIKO_CDDA_BYTES / 4;   // 588 stereo frames

	EnableIO();
	spi8(UIO_DMA_WRITE);
	spi32_w(AKIKO_CDDA_ADDR);
	for (int i = 0; i < nframes; i++) {
		uint16_t l = bswap_16(src[2 * i + 0]);  // CHD big-endian → host
		uint16_t r = bswap_16(src[2 * i + 1]);
		spi_w(l);                                // LRCK 0 → DATA = left
		spi_w(r);                                // LRCK 1 → BUFFER = {right,left}
	}
	DisableIO();
}

int akiko_cd32_pcm_room(void)
{
	if (akiko_cdda_streaming() || cd_cdda_lba_next >= 0)
		return 1;
	return akiko_audio_fifo_ready() ? 0 : 2;
}

void akiko_cd32_pcm_push(const int16_t *lr)
{
	EnableIO();
	spi8(UIO_DMA_WRITE);
	spi32_w(AKIKO_CDDA_ADDR);
	for (int i = 0; i < 2 * AKIKO_CDDA_FRAMES; i++)
		spi_w((uint16_t)lr[i]);              // left first: LRCK 0, then right
	DisableIO();
}

static int64_t cdda_now_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

// Read the FIFO's diagnostics. False on a core without them, which answers the
// read with zeros. The signature is searched for in the first three words, as
// minimig_ssdiag.cpp does, rather than assumed to be the first.
static bool akiko_cdda_stats(cdda_stats_t *st)
{
	uint16_t w[7];
	EnableIO();
	spi8(UIO_DMA_READ);
	spi32_w(AKIKO_CDDA_ADDR);
	for (int i = 0; i < 7; i++) w[i] = spi_w(0);
	DisableIO();

	for (int i = 0; i < 3; i++) {
		if (w[i] == AKIKO_CDDA_SIG) {
			st->underruns = w[i + 1];
			st->starves   = w[i + 2];
			st->fill      = w[i + 3];
			st->flags     = w[i + 4];
			cdda_core_diag = 1;
			return true;
		}
	}
	cdda_core_diag = 0;
	return false;
}

bool akiko_cd32_cdda_counters(uint16_t *underruns, uint16_t *starves)
{
	cdda_stats_t st;
	if (!akiko_cdda_stats(&st))
		return false;
	*underruns = st.underruns;
	*starves = st.starves;
	return true;
}

// Write the FIFO's control word. Refused unless the core has been seen to have
// one -- see AKIKO_CDDA_CTL_ADDR for what an older core would do with it.
static bool akiko_cdda_ctl(uint16_t w)
{
	if (cdda_core_diag != 1) return false;
	EnableIO();
	spi8(UIO_DMA_WRITE);
	spi32_w(AKIKO_CDDA_CTL_ADDR);
	spi_w(w);
	DisableIO();
	return true;
}

static void cdda_mon_summary(const char *why)
{
	if (!cdda_mon.pushes) return;
	akiko_diag("[akiko] CDDA play %s: %u sectors, buffer=%s, rate=%s, underruns=%u (%u ms silent), "
	           "stalls>%ums=%u, worst poll gap=%lld ms, worst push gap=%lld ms, "
	           "slowest read=%lld ms, lowest fill=%u ms%s",
	           why, cdda_mon.pushes, cd_cdda_big ? "large" : "normal",
	           (cdda_core_diag != 1) ? "?" : (cdda_mon.flags & 2) ? "ntsc" : "pal",
	           cdda_mon.underrun_events, cdda_mon.underrun_periods * 10u / 441u,
	           CDDA_MON_STALL_US / 1000, cdda_mon.stalls,
	           (long long)(cdda_mon.max_poll_gap_us / 1000),
	           (long long)(cdda_mon.max_push_gap_us / 1000),
	           (long long)(cdda_mon.max_read_us / 1000),
	           (cdda_mon.min_fill == UINT32_MAX) ? 0u : cdda_mon.min_fill * 10u / 441u,
	           (cdda_core_diag == 1) ? "" : " (core has no FIFO diagnostics: underruns not counted)");
	memset(&cdda_mon, 0, sizeof(cdda_mon));
	cdda_mon.min_fill = UINT32_MAX;
}

// A new play starts. Throw away what the FIFO still holds of the previous one --
// a real drive that is told to play somewhere else stops playing where it was --
// and set the buffer depth from the OSD. Probing the diagnostics first is what
// makes the control write safe (akiko_cdda_ctl).
static void akiko_cdda_play_begin(void)
{
	cdda_mon_summary("replaced");
	memset(&cdda_mon, 0, sizeof(cdda_mon));
	cdda_mon.min_fill = UINT32_MAX;
	cd_cdda_draining = false;

	cdda_stats_t st;
	const bool large = amigacd_cd_audio_buffer() == mmab_large;
	cd_cdda_big = false;
	if (akiko_cdda_stats(&st)) {
		akiko_cdda_ctl(AKIKO_CDDA_CTL_FLUSH | (large ? AKIKO_CDDA_CTL_BIG : 0));
		cd_cdda_big = large;
	}
}

// The play is over and nothing more will be pushed for it: STOP, a failed read,
// or the natural end. A STOP silences what is buffered, as the drive would.
static void akiko_cdda_play_end(bool flush, const char *why)
{
	if (flush) akiko_cdda_ctl(cd_cdda_big ? (AKIKO_CDDA_CTL_FLUSH | AKIKO_CDDA_CTL_BIG)
	                                      : AKIKO_CDDA_CTL_FLUSH);
	cd_cdda_draining = false;
	cdda_mon_summary(why);
}

// Once per poll. A gap between two polls while audio streams is time the FIFO
// has to cover on its own; naming the long ones is what ties a stutter to
// whatever else the main loop was doing at that moment.
static void cdda_mon_poll(void)
{
	const bool streaming = cd_cdda_lba_next >= 0 && !cd_paused;
	if (!streaming) {
		cdda_mon.last_poll_us = 0;
		return;
	}
	const int64_t now = cdda_now_us();
	if (cdda_mon.last_poll_us) {
		const int64_t gap = now - cdda_mon.last_poll_us;
		if (gap > cdda_mon.max_poll_gap_us) cdda_mon.max_poll_gap_us = gap;
		if (gap > cdda_mon.worst_gap_since_push_us) cdda_mon.worst_gap_since_push_us = gap;
		if (gap > CDDA_MON_STALL_US) {
			cdda_mon.stalls++;
			if (cdda_mon.lines++ < CDDA_MON_LINE_CAP)
				akiko_diag("[akiko] CDDA main loop stall %lld ms at lba=%d",
				           (long long)(gap / 1000), cd_cdda_lba_next);
		}
	}
	cdda_mon.last_poll_us = now;
}

// After each push: timing, and the FIFO's own account of whether it ran dry
// since the previous one.
static void cdda_mon_push(uint32_t lba, int64_t t_read0, int64_t t_read1)
{
	const int64_t read_us = t_read1 - t_read0;
	cdda_mon.pushes++;
	if (read_us > cdda_mon.max_read_us) cdda_mon.max_read_us = read_us;
	if (read_us > CDDA_MON_SLOW_READ_US && cdda_mon.lines++ < CDDA_MON_LINE_CAP)
		akiko_diag("[akiko] CDDA slow read %lld ms at lba=%u", (long long)(read_us / 1000), lba);

	int64_t push_gap = 0;
	if (cdda_mon.continuous && cdda_mon.last_push_us) {
		push_gap = t_read0 - cdda_mon.last_push_us;
		if (push_gap > cdda_mon.max_push_gap_us) cdda_mon.max_push_gap_us = push_gap;
	}
	cdda_mon.last_push_us = t_read0;

	cdda_stats_t st;
	if (cdda_core_diag == 1 && akiko_cdda_stats(&st)) {
		// The first push of a stream, or the first after a pause, only sets the
		// baseline: the FIFO legitimately ran dry before it, so neither its
		// fill nor its counters say anything about the feed.
		if (cdda_mon.continuous && cdda_mon.have_base) {
			if (cdda_mon.primed && st.fill < cdda_mon.min_fill) cdda_mon.min_fill = st.fill;
			const uint16_t d_starve = (uint16_t)(st.starves - cdda_mon.base.starves);
			const uint16_t d_under  = (uint16_t)(st.underruns - cdda_mon.base.underruns);
			if (d_starve) {
				cdda_mon.underrun_events  += d_starve;
				cdda_mon.underrun_periods += d_under;
				if (cdda_mon.lines++ < CDDA_MON_LINE_CAP)
					akiko_diag("[akiko] CDDA UNDERRUN %u ms silent at lba=%u: push gap %lld ms, "
					           "read %lld ms, worst poll gap %lld ms",
					           d_under * 10u / 441u, lba, (long long)(push_gap / 1000),
					           (long long)(read_us / 1000),
					           (long long)(cdda_mon.worst_gap_since_push_us / 1000));
			}
		}
		cdda_mon.base = st;
		cdda_mon.have_base = true;
		cdda_mon.flags = st.flags;
	}
	cdda_mon.worst_gap_since_push_us = 0;
	cdda_mon.continuous = true;
}

// Sectors still in the FIFO, for the large buffer's position correction. Zero
// with the normal buffer, which reports positions exactly as it always has.
static int32_t cdda_buffered_sectors(void)
{
	if (!cd_cdda_big) return 0;
	cdda_stats_t st;
	if (!akiko_cdda_stats(&st)) return 0;
	return st.fill / AKIKO_CDDA_FRAMES;
}

// True while CD audio is being fed. Used to keep slow housekeeping (the NVRAM
// save) out of the window where a stall is a gap in the music.
static bool akiko_cdda_streaming(void)
{
	return (cd_cdda_lba_next >= 0 && !cd_paused) || cd_cdda_draining;
}

// Build the deinterleaved 96-byte subchannel for `lba`: all zero except the
// Q channel (bytes 12..23), per WinUAE getsub regenerate
// (blkdev_cdimage.cpp:336). Track-relative MSF carries no pre-gap; absolute
// MSF includes the 2-second (150-frame) pre-gap, matching lsn2msf().
static void build_subcode_deint(drive_t *drv, uint32_t lba, uint8_t out[AKIKO_SUB_BYTES])
{
	memset(out, 0, AKIKO_SUB_BYTES);
	if (!drv) return;

	int trk_idx = 0;
	int real_tracks = drv->track_cnt > 0 ? drv->track_cnt - 1 : 0;
	for (int i = 0; i < real_tracks; i++) {
		uint32_t end = (i + 1 < drv->track_cnt) ? drv->track[i + 1].start
		                                        : drv->track[i].start + drv->track[i].length;
		if (lba >= drv->track[i].start && lba < end) { trk_idx = i; break; }
	}
	const track_t &t = drv->track[trk_idx];

	uint8_t *q = out + AKIKO_SUB_ENTRY;       // Q channel at byte offset 12
	q[0] = (uint8_t)((t.attr & 0xf0) | 0x01); // ctrl nibble | adr=1
	q[1] = bin_to_bcd((uint8_t)t.number);     // track number (1-based)
	q[2] = bin_to_bcd(1);                     // index 1

	uint32_t rel = (lba >= t.start) ? (lba - t.start) : 0u; // track-rel, no pregap
	q[3] = bin_to_bcd((uint8_t)((rel / 75u) / 60u));
	q[4] = bin_to_bcd((uint8_t)((rel / 75u) % 60u));
	q[5] = bin_to_bcd((uint8_t)( rel % 75u));
	q[6] = 0;

	uint32_t ab = lba + 150u;                 // absolute, +2s pregap (lsn2msf)
	q[7] = bin_to_bcd((uint8_t)((ab / 75u) / 60u));
	q[8] = bin_to_bcd((uint8_t)((ab / 75u) % 60u));
	q[9] = bin_to_bcd((uint8_t)( ab % 75u));
	// q[10],q[11] = CRC, left zero (WinUAE leaves them 0 on the regen path)
}

// WinUAE sub_to_interleaved (blkdev_cdimage.cpp:280): deinterleaved 8x12
// channel layout -> bit-interleaved 96-byte raw subchannel.
static void sub_to_interleaved(const uint8_t *s, uint8_t *d)
{
	for (int i = 0; i < AKIKO_SUB_BYTES; i++) {
		int dmask = 0x80;
		int smask = 1 << (7 - (i & 7));
		d[i] = 0;
		for (int j = 0; j < 8; j++) {
			if (s[(i / 8) + j * AKIKO_SUB_ENTRY] & smask) d[i] |= dmask;
			dmask >>= 1;
		}
	}
}

// Push one 96-byte INTERLEAVED subchannel block over the subcode UIO channel.
// The FPGA stages it and (if CDFLAG_SUBCODE is set) DMAs it to the game's
// subcode buffer + raises CDINT_SUBCODE. Mirrors akiko_push_sector's slow path.
static void akiko_push_subcode(const uint8_t *d96)
{
	EnableIO();
	spi8(UIO_DMA_WRITE);
	spi32_w(AKIKO_SUBCODE_ADDR);
	for (int i = 0; i < AKIKO_SUB_BYTES; i++) spi_w(d96[i]);
	DisableIO();
}

// Pump tick: if a CDDA play is armed and the FIFO has room, push exactly
// one sector. Returns true if it pushed (caller treats as one bridge
// action consumed and returns from poll). Handles natural end-of-play
// by emitting playend_notify(1) via the cd_audio_timeout state machine.
// The natural end, once the audio has actually been heard to the end.
static void akiko_cdda_natural_end(void)
{
	// WinUAE cd_qcode parity: report the exact play-end so a SUBQ-polling
	// game (DotC) sees end-of-audio; q_end kept for the clamp, cd_playing
	// stays 1 so cmd_subq still answers.
	cd_cdda_q_pos = cd_cdda_q_end;
	// Advance the play-state machine through -1 → -2 → emit
	// playend_notify(1). cd_audio_play_until_ms wall-clock fallback
	// is no longer needed since we just hit natural end.
	cd_audio_play_until_ms = 0;
	cd_audio_timeout = -1;
	akiko_cdda_play_end(false, "ended");
}

static bool akiko_cdda_pump(void)
{
	// Large buffer, everything pushed: wait for the FIFO to play down to its
	// last sector before announcing the end. Ahead of the pause test because
	// the FIFO goes on playing through a pause either way. Checked every 2 ms
	// at most -- the end is a sector (13 ms) wide, and the read would
	// otherwise be an SPI transaction on every poll.
	if (cd_cdda_draining) {
		static int64_t next_check_us = 0;
		const int64_t now = cdda_now_us();
		if (now < next_check_us) return false;
		next_check_us = now + 2000;
		cdda_stats_t st;
		if (!akiko_cdda_stats(&st) || st.fill < AKIKO_CDDA_FRAMES) {
			akiko_diag("[akiko] CDDA large buffer drained, play ends");
			akiko_cdda_natural_end();
		}
		return false;
	}
	if (cd_cdda_lba_next < 0) return false;
	if (cd_paused) {
		cdda_mon.continuous = false;   // the FIFO may run dry; that is not an underrun
		cdda_mon.primed     = false;
		return false;
	}
	if (!cd_cdda_drv) {
		// Drive vanished — abort the pump rather than spin trying to
		// re-acquire (we'd risk reading from a swapped CD).
		cd_cdda_lba_next = -1;
		cd_cdda_lba_end  = -1;
		cd_audio_timeout = -3;
		akiko_diag("[akiko] CDDA pump abort: drive gone");
		akiko_cdda_play_end(false, "aborted (drive gone)");
		return false;
	}
	// The head has to reach the audio too. akiko_arm_seek charges a trip when
	// PLAY arms, and until this was here nothing on the audio side spent it: the
	// first audio sector went out instantly, and the unspent delay then sat there
	// until some later DATA sector cleared it. Declining is how mechanical time
	// is waited out in this file -- never a sleep in the poll loop.
	if (cd_ready_at_us) {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		const int64_t now_us = (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
		if (now_us < cd_ready_at_us) return false;
		cd_ready_at_us = 0;
	}

	if (!akiko_audio_fifo_ready()) {
		cdda_mon.primed = true;        // past the ramp-up: low fill from here is news
		return false;
	}

	uint8_t buf[AKIKO_CDDA_BYTES];
	uint32_t lba = (uint32_t)cd_cdda_lba_next;
	// Audio moves the head like anything else does, so a data read that follows
	// a track pays for the distance from where the music stopped.
	cd_head_lba = (int32_t)lba;
	const int64_t t_read0 = cdda_now_us();
	if (!cd_read_audio_sector(cd_cdda_drv, lba, buf)) {
		// Read failure — push silence so the FIFO doesn't underrun at the
		// boundary, but tear down so we don't loop here forever. WinUAE
		// emits playend_notify(-1) on producer error (akiko.cpp:1432-1435).
		akiko_diag("[akiko] CDDA pump read FAIL at lba=%u, aborting", lba);
		memset(buf, 0, sizeof(buf));
		akiko_push_audio_sector(buf);
		cd_cdda_lba_next = -1;
		cd_cdda_lba_end  = -1;
		cd_cdda_drv      = NULL;
		cd_audio_timeout = -3;
		akiko_cdda_play_end(false, "aborted (read failed)");
		return true;
	}
	const int64_t t_read1 = cdda_now_us();

	akiko_push_audio_sector(buf);
	cd_cdda_lba_next++;
	cd_cdda_q_pos = (int32_t)lba;          // SUBQ reports the sector just played

	// CDDA position heartbeat: stream the Q-subchannel for the sector we just
	// played. The FPGA only DMAs/IRQs it when the game set CDFLAG_SUBCODE, so
	// non-subcode titles are unaffected. Without this, games that arm the
	// SUBCODE interrupt (Liberation, Deep Core) re-cue the music every ~0.9 s.
	{
		uint8_t sub_deint[AKIKO_SUB_BYTES];
		uint8_t sub_intlv[AKIKO_SUB_BYTES];
		build_subcode_deint(cd_cdda_drv, lba, sub_deint);
		sub_to_interleaved(sub_deint, sub_intlv);
		akiko_push_subcode(sub_intlv);
	}

	cdda_mon_push(lba, t_read0, t_read1);

	if ((lba & 0xff) == 0) {
		int32_t remaining = cd_cdda_lba_end - cd_cdda_lba_next;
		(void)remaining;
		akiko_dbg("CDDA pump pushed lba=%u (rem=%d)\n", lba, remaining);
	}

	if (cd_cdda_lba_next >= cd_cdda_lba_end) {
		akiko_dbg("CDDA done at lba=%u\n", lba);
		akiko_diag("[akiko] CDDA pump natural end at lba=%u", lba);
		cd_cdda_lba_next = -1;
		cd_cdda_lba_end  = -1;
		cd_cdda_drv      = NULL;
		// The normal buffer ends here, as it always has. The large one still
		// holds up to ~186 ms of unplayed audio, so the end waits for it (see
		// the top of this function).
		if (cd_cdda_big) cd_cdda_draining = true;
		else             akiko_cdda_natural_end();
	}
	return true;
}

static int akiko_prefetch_read(void *ctx, uint32_t lba, uint8_t *dst)
{
	return cdrom_read_raw_sector((drive_t *)ctx, lba, dst);
}

// Returns 0 on cache hit (buf populated), -1 on miss-and-refill-failed, or
// -2 on cached-as-bad. -2 = sector failed to read; caller should skip the PBX
// push so the FPGA holds sec_req and BIOS retries on the next poll.
//
// The cache policy, and when it reads ahead, are in akiko_prefetch.cpp.
static int akiko_prefetch_get(drive_t *drv, uint32_t lba, uint8_t *out_buf)
{
	// Phase 3 item 8: a physical drive bypasses this cache entirely.
	//
	// A seek that misses the cache reads a whole window, 128 sectors,
	// synchronously. Against a CHD that is cheap -- decompress a few
	// hunks out of the page cache. Against a real drive, each ring miss in
	// physical_disc costs a blocking SG_IO of SYNC_IO_BURST (8) sectors with
	// a 3-second timeout, so one cold window is ~16 blocking round trips
	// executed inside user_io_poll(), to satisfy a request for ONE sector.
	// That is the freeze described under "Blocking I/O in the main loop" in
	// docs/integration-plan.md, not a throughput nicety.
	//
	// physical_disc already caches: a 4096-sector two-lane ring (8x this
	// window cache) with a background worker filling ahead of lane_cursor,
	// aimed by physical_disc_seek_hint above. Stacking a second, synchronous,
	// 128-sector cache on top of an asynchronous one only converts prefetched
	// sectors back into blocking reads.
	//
	// -2 rather than -1 on failure: -1 means "the whole batch failed" and
	// there is no batch here. -2 is the caller's single-bad-sector path,
	// which holds sec_req and lets BIOS retry -- the right behaviour for a
	// disc that is merely dirty. Both land in the same bounded-retry logic.
	if (drv->phys) {
		return (cdrom_read_raw_sector(drv, lba, out_buf) == 0) ? 0 : -2;
	}

	const int async = drv->chd_f && pf_worker_start();

	pthread_mutex_lock(&pf_mu);
	if (async ? (pf_worker_drv != drv) : (pf_worker_drv != NULL)) {
		pf_worker_quiesce_locked();
		pf_worker_drv = async ? drv : NULL;
	}
	cd_prefetch.async    = async;
	cd_prefetch.wait     = pf_wait;
	cd_prefetch.wait_ctx = NULL;
	int rc = akiko_prefetch_get(&cd_prefetch, lba, out_buf, akiko_prefetch_read, drv);
	if (async && cd_prefetch.ahead >= 0) pthread_cond_signal(&pf_cv_work);
	const int      ev    = cd_prefetch.last_event;
	const int      win   = cd_prefetch.last_win;
	const uint32_t base  = cd_prefetch.last_base;
	const int      sync  = cd_prefetch.last_sync;
	const uint32_t hits  = cd_prefetch.hits, misses = cd_prefetch.misses;
	const uint32_t fails = cd_prefetch.failed_sectors, wreads = pf_worker_reads;
	pthread_mutex_unlock(&pf_mu);

	if (ev == AKIKO_PF_FULL && rc == -1) {
		akiko_diag("[akiko] prefetch fill TOTAL FAIL win=%d base=%u (req lba=%u)",
		           win, base, lba);
	} else if (ev != AKIKO_PF_HIT) {
		static const char *const kind[] = { "hit", "full", "partial", "catch-up" };
		akiko_diag("[akiko] prefetch refill win=%d base=%u (req lba=%u %s sync=%d hits=%u misses=%u failed=%u%s worker_reads=%u)",
		           win, base, lba, kind[ev], sync, hits, misses, fails,
		           async ? "" : " inline", wreads);
	}
	return rc;
}

// How late the Main is with each sector, against the rate the core paces
// at (akiko_pace.h, akiko_cadence_t). One line every 600 sectors, and the
// longest gap between two polls of this bridge over the same stretch, which
// is what any lateness has to come from.
static akiko_cadence_t cd_cadence = { -1, 0, 0, {0}, 0, 0 };
static int64_t cd_poll_last_us = 0;
static int64_t cd_poll_gap_max_us = 0;

static void akiko_cadence_note(uint32_t lba, int64_t now_us)
{
	const int64_t period = akiko_rate_period_us(
		(int)user_io_status_get(AKIKO_RATE_STATUS));
	akiko_cadence_add(&cd_cadence, (int32_t)lba, now_us, period);
	if (cd_cadence.n < 600) return;
	const akiko_cadence_t &c = cd_cadence;
	akiko_diag("[akiko] cadence P=%lldus n=%u late 0 %u, <=0.5ms %u, <=1ms %u, "
	           "<=2ms %u, <=5ms %u, more %u; late %lldus total, max %lldus, "
	           "poll gap max %lldus, last lba=%u",
	           (long long)period, c.n, c.bins[0], c.bins[1], c.bins[2],
	           c.bins[3], c.bins[4], c.bins[5], (long long)c.late_us,
	           (long long)c.max_us, (long long)cd_poll_gap_max_us, lba);
	const int32_t keep_lba = c.last_lba;
	const int64_t keep_us  = c.ship_us;
	akiko_cadence_reset(&cd_cadence);
	cd_cadence.last_lba = keep_lba;
	cd_cadence.ship_us  = keep_us;
	cd_poll_gap_max_us  = 0;
}

static void akiko_poll_gap_note(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	const int64_t now = (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
	// Only while a read is armed: an idle bridge's gaps are nobody's problem.
	if (cd_poll_last_us && cd_data_lba_base != -1) {
		const int64_t gap = now - cd_poll_last_us;
		if (gap > cd_poll_gap_max_us) cd_poll_gap_max_us = gap;
	}
	cd_poll_last_us = now;
}

// Service one akiko_sec_req. Reads the engine's current sector_counter,
// fetches LBA = base + counter from the CD image, and pushes the raw 2352-byte
// frame back. On any error (no disc, no data read armed, image read failure)
// we still push 2352 zeros so the engine doesn't stall — the PBX cycle will
// land but the resulting sector will fail Kickstart's data-checksum (returning
// junk is preferable to deadlocking the CD32 boot path on a transient).
//
// Phase 32.6: bucketed timing instrumentation. WinUAE 6.0.3 reaches CF "GO
// FOR IT" in ~40s; we're 5-15x slower. Three phases per sec_req can swallow
// time: (a) sector_counter SPI read, (b) cdrom_read_raw_sector (CHD seek +
// hunk decode), (c) push_sector (2352 byte-by-byte SPI w/ ACK). Sum µs spent
// in each across N sectors and emit one log line per bucket so we can see
// where the bottleneck actually lives before optimizing.
static bool akiko_handle_sec_req(void)
{
	struct timespec ts0, ts1, ts2, ts3;
	static int64_t phase_a_us = 0, phase_b_us = 0, phase_c_us = 0;
	static uint32_t bucket_count = 0;
	const uint32_t BUCKET_SIZE = 256;

	// Phase 33-C diagnostic: log sec_req gap > 50 ms with the lba context.
	// If sec_req keeps firing during the BIOS "stall", bottleneck is elsewhere
	// (CHD read or push). If sec_req goes silent, BIOS has stopped writing
	// cdrom_pbx and the gap is BIOS-internal — pointing at a missing
	// completion notification on our side.
	static uint32_t last_sec_req_ms = 0;
	uint32_t now_ms = (uint32_t)GetTimer(0);
	if (last_sec_req_ms != 0 && (now_ms - last_sec_req_ms) >= 50) {
		akiko_diag("[akiko] sec_req GAP %ums (lba_base=%d)",
		           now_ms - last_sec_req_ms, cd_data_lba_base);
	}
	last_sec_req_ms = now_ms;

	clock_gettime(CLOCK_MONOTONIC, &ts0);
	uint16_t counter = akiko_read_sec_counter();
	clock_gettime(CLOCK_MONOTONIC, &ts1);

	uint8_t buf[AKIKO_SECTOR_BYTES];

	// Two reasons not to serve, and they are different faults.
	//
	// PAUSED: a real drive delivers nothing until it is told to resume. This
	// one used to deliver one more sector into a PBX slot after the guest's
	// PAUSE, and the next read then parsed that surplus as its own first
	// sector. Declining is what the hardware does.
	//
	// NO ARMED READ: the engine is asking for data nobody requested.
	if (!akiko_sec_should_serve(cd_data_lba_base, cd_paused)) {
		if (cd_paused && cd_data_lba_base != -1) {
			// Tracked, not merely declined. If this persists, cd_paused was set
			// and never cleared -- a dead machine rather than a paused one, and
			// silence is the worst way to ship that. Five sites clear the flag
			// against one that sets it, so this should never fire; if it does,
			// the guard below is the bug and the log says so.
			if (!cd_pause_decline_ms) cd_pause_decline_ms = (uint32_t)GetTimer(0);
			if (!cd_pause_warned && akiko_pause_stuck(cd_pause_decline_ms,
			                                          (uint32_t)GetTimer(0), 2000)) {
				cd_pause_warned = true;
				akiko_diag("[akiko] paused with a read armed (base=%d) for over 2 s: "
				           "cd_paused looks stuck, not paused", cd_data_lba_base);
			}
			return false;
		}

		// Throttled, and counted. The core holds sec_req up while we decline,
		// so this fires as fast as the loop runs: 17,049 times in one 90 s
		// round, which was 17,049 of that log's 17,275 lines. akiko_diag is a
		// synchronous fopen/fwrite/fclose and this is the sector path, so the
		// diagnostic cost more than the condition -- and it buried the rest of
		// the log, in a round that turned out to have BOOTED.
		//
		// The running total is the useful part: a handful at a disc change is
		// normal, tens of thousands means the arbiter and the host disagree
		// about whether a read is armed.
		static uint32_t noarm = 0;
		noarm++;
		if (noarm <= 4 || (noarm & 0xfff) == 0) {
			akiko_diag("[akiko] sec_req but no data read armed (counter=%u, %u so far)",
			           counter, noarm);
		}
		return false;
	}

	// Serving again, so any pause that was being tracked is over.
	cd_pause_decline_ms = 0;
	cd_pause_warned     = false;

	// The head is still travelling. Decline, and the engine will ask again --
	// which is what a drive does to a host that asks early, and keeps the poll
	// loop running instead of sleeping in it.
	if (cd_ready_at_us) {
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		const int64_t now_us = (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
		if (now_us < cd_ready_at_us) return false;
		cd_ready_at_us = 0;
	}


	drive_t *drv = cd_find_drive();
	if (!drv) {
		akiko_diag("[akiko] sec_req but no CD drive (counter=%u)", counter);
		return false;
	}

	// Per-sector pre-gap check. Earlier code skipped the entire burst when
	// cd_data_lba_base < 0, which broke DotC: its BIOS arms PLAY DATA at
	// start_lba=-34 (typical CDTV/CD32 boot pattern of streaming across the
	// pre-gap into track 1), then expects real sector data once the counter
	// advances past 34. Per-burst skip stranded BIOS forever waiting on the
	// first real sector. Per-sector handling silences only the genuinely-
	// negative LBAs and serves CHD data once we cross zero.
	int32_t signed_lba = cd_data_lba_base + (int32_t)counter;
	// 2026-06-05 Deep Core counter-drift diagnostic: trace the first sec_reqs
	// so we can see whether `counter` resets to 0 per READ DATA arm or keeps
	// climbing across arms (=> base+counter delivers the wrong sector).
	// Per ARM, not per process. This counter used to be a plain static capped
	// at 60 for the life of the binary, and load_core re-execs the binary -- so
	// the first boot after a flash printed 60 of these lines and every later
	// boot in the same process printed none. That difference reads exactly like
	// a failure signature and is nothing but the counter.
	//
	// cd_sec_dbg_n is reset where cd_data_lba_base is armed, so a failing boot
	// and a working one produce comparable traces.
	if (cd_sec_dbg_n < 24) {
		akiko_diag("[akiko] sec_req#%u base=%d counter=%u -> lba=%d",
		           cd_sec_dbg_n, cd_data_lba_base, counter, signed_lba);
		cd_sec_dbg_n++;
	}

	cd_sec_pushed++;
	cd_sec_last_ms    = (uint32_t)GetTimer(0);
	cd_stall_reported = false;
	// The head is wherever the last sector came from, including the skip-pushed
	// pre-gap ones below: the drive crosses those too.
	cd_head_lba   = signed_lba;
	cd_ready_at_us = 0;                 // the trip is paid for
	if (signed_lba < 0) {
		return false;
	}
	uint32_t lba = (uint32_t)signed_lba;

	// Out-of-bounds guard. BIOS occasionally arms PLAY DATA past lead-out
	// (CF arms start_lba=51216 with lead-out=39909, DotC has hit lba=286166
	// against lead-out=115153). Without this guard, the prefetch refill fails,
	// the cache marks the sector invalid, and we return rc=-2 forever — BIOS
	// keeps re-asserting sec_req, we keep skip-pushing, the core hangs on a
	// black screen. Push silence + advance so BIOS gets *something* and can
	// move on, matching how WinUAE handles a read past the end of media.
	//
	// Defensive: when lead_out==0 (track table empty during a CHD swap window)
	// we previously fell through to a guaranteed-failing CHD read and the
	// ~5000Hz retry storm. Treat unknown geometry as "hold and silence" too —
	// the bounded-retry path below catches the residual case where the OOB
	// arm sneaks through with a stale-but-larger lead_out from a prior CHD.
	int real_tracks = drv->track_cnt > 0 ? drv->track_cnt - 1 : 0;
	uint32_t lead_out = (real_tracks > 0) ? drv->track[real_tracks].start : 0;
	if (!lead_out || lba >= lead_out) {
		static uint32_t last_oob_lba = 0;
		if (lba != last_oob_lba) {
			akiko_diag("[akiko] sec_req lba=%u %s lead_out=%u — push silence, advance",
			           lba, lead_out ? ">=" : "(no track table)", lead_out);
			last_oob_lba = lba;
		}
		memset(buf, 0, sizeof(buf));
		akiko_push_sector(buf);
		return true;
	}

	// Audio-track guard. WinUAE akiko.cpp:1322,1361-1362,1610-1614 sets
	// sector_buffer_info[i]=0 for non-data sectors via is_valid_data_sector
	// (control & 0x0c != 4). cdrom_run_read then SKIPS the PBX push (inc=0)
	// and holds sec_req.
	//
	// Without a guard, BIOS reads raw audio bytes from PBX, treats them as
	// ISO9660 directory data, and uses noise as the next PLAY DATA start
	// MSF — producing the CR2/HQ2/Microcosm 4-ms retry storm with invalid
	// BCD bytes (e.g. 0x7C/0x61). 2026-05-08 trace diff: CR2 boots fine
	// until LBA 37222 (track 2 audio); next CMD has start=0x7C5240E.
	//
	// Pure hold (no push, no IRQ) deadlocks BIOS — it never times out,
	// just waits forever for CDINT_PBX. WinUAE survives this somehow but
	// our 180s capture confirms our BIOS image does not. Solution: hold
	// for a short window (~500 ms) then synthesise a "play ended" frame
	// so BIOS receives the same CDINT_DRIVERECV completion it would get
	// at lead-out, drops CDFLAG_ENABLE, and moves on. Mirrors the
	// audiotimeout=-1 -> playend_notify(1) path WinUAE uses for the audio
	// command end-of-stream.
	{
		track_t *track = NULL;
		for (int i = 0; i < real_tracks; i++) {
			uint32_t end = drv->track[i].start + drv->track[i].length;
			if (lba >= drv->track[i].start && lba < end) {
				track = &drv->track[i];
				break;
			}
		}
		if (track && !(track->attr & 0x40)) {
			static uint32_t held_audio_lba = UINT32_MAX;
			static uint32_t held_count = 0;
			const uint32_t HOLD_MAX = 50;
			if (lba != held_audio_lba) {
				held_audio_lba = lba;
				held_count = 0;
				akiko_diag("[akiko] sec_req lba=%u in audio track (attr=0x%02x) — hold",
				           lba, track->attr);
			}
			held_count++;
			if (held_count >= HOLD_MAX) {
				akiko_diag("[akiko] audio-hold cap reached at lba=%u — emit playend_notify, disarm",
				           lba);
				cd_data_lba_base = -1;
				emit_playend_notify(1);
				held_audio_lba = UINT32_MAX;
				held_count = 0;
			}
			return false;
		}
	}

	int rc = akiko_prefetch_get(drv, lba, buf);
	if (rc != 0) {
		// rc == -1: the entire 128-sector batch read failed (CHD/SPI broken)
		// rc == -2: this individual sector was marked invalid in the cache
		// Bounded retry: WinUAE-style inc=0 hold lets BIOS retry on transients,
		// but if the read keeps failing we'd otherwise spin at ~5000 Hz forever
		// (observed: lba=51216 retry storms when the OOB guard misses because
		// lead_out=0 during a CHD swap, and lba=543450 from junk PLAY DATA
		// arms during core-load transitions). After MAX_FAIL_RETRIES on the
		// same LBA, push silence + advance to unblock BIOS, matching how the
		// OOB guard recovers.
		static const unsigned MAX_FAIL_RETRIES = 8;
		static uint32_t fail_lba = UINT32_MAX;
		static unsigned fail_count = 0;
		if (lba != fail_lba) { fail_lba = lba; fail_count = 0; }
		fail_count++;
		akiko_diag("[akiko] sec_req lba=%u %s (retry %u/%u)", lba,
		           (rc == -1) ? "prefetch FAIL" : "cached invalid",
		           fail_count, MAX_FAIL_RETRIES);
		if (fail_count < MAX_FAIL_RETRIES) return false;
		akiko_diag("[akiko] sec_req lba=%u retry cap reached — push silence, advance", lba);
		fail_lba = UINT32_MAX;
		memset(buf, 0, sizeof(buf));
		akiko_push_sector(buf);
		return true;
	}
	clock_gettime(CLOCK_MONOTONIC, &ts2);

	akiko_push_sector(buf);
	clock_gettime(CLOCK_MONOTONIC, &ts3);
	akiko_cadence_note(lba, (int64_t)ts3.tv_sec * 1000000LL + ts3.tv_nsec / 1000);

	// Signed math throughout — when tv_nsec wraps across a second, the diff
	// is genuinely negative until the tv_sec component compensates. Casting
	// to unsigned mid-computation produces 2^64-class garbage values.
	#define TS_DELTA_US(a, b) \
		(((int64_t)(b).tv_sec  - (int64_t)(a).tv_sec ) * 1000000LL + \
		 ((int64_t)(b).tv_nsec - (int64_t)(a).tv_nsec) / 1000LL)
	phase_a_us += TS_DELTA_US(ts0, ts1);
	phase_b_us += TS_DELTA_US(ts1, ts2);
	phase_c_us += TS_DELTA_US(ts2, ts3);
	#undef TS_DELTA_US
	bucket_count++;

	if (bucket_count >= BUCKET_SIZE) {
		akiko_diag("[akiko] sec_req timing N=%u: ctr_read=%lld chd_read=%lld push=%lld (us total) "
		           "= %lld/%lld/%lld us avg, last lba=%u",
		           bucket_count,
		           (long long)phase_a_us,
		           (long long)phase_b_us,
		           (long long)phase_c_us,
		           (long long)(phase_a_us / bucket_count),
		           (long long)(phase_b_us / bucket_count),
		           (long long)(phase_c_us / bucket_count),
		           lba);
		phase_a_us = phase_b_us = phase_c_us = 0;
		bucket_count = 0;
	}
	return true;
}

// -----------------------------------------------------------------------------
// Bus trace drain (debug)
// -----------------------------------------------------------------------------

// -----------------------------------------------------------------------------
// Top-level poll
// -----------------------------------------------------------------------------

// Phase 32.5.1 entrypoint: register the currently-mounted CD image's path
// so we can pick the right per-game save slot. Called from
// ide_cdrom.cpp::cdrom_parse on every mount/unmount. Empty string =
// unmount. Safe to call before akiko_cd32_init() — state is plain static
// memory and the actual SPI load is deferred to the poll loop.
//
// On a CD swap (different basename hash) we synchronously flush any dirty
// EEPROM contents to the OLD save file before swapping, so `mount A → write
// → mount B → write → mount A` preserves both saves correctly. The flush
// is skipped when we never observed dirty for the old slot — that avoids
// overwriting a real save with the synthesized FlashFile init from a
// different CD when the player just browsed past one image without
// running it.
void akiko_cd32_set_cd_path(const char *path)
{
	cd_media_event = true;
	// Before the same-slot early return below. That return asks whether the
	// SAVE FILE changed; this cache is about the disc in the drive. A remount
	// of the same image hashes to the same save and returns early, and the
	// label should still be re-read -- it costs one seek, once.
	cd_label_forget();

	char new_path[256] = {0};
	if (path && *path) {
		compute_save_path(path, new_path, sizeof(new_path));
		// Before the same-slot check below, so a disc mounted for the first
		// time after this change picks up its existing save rather than
		// starting from the .mif baseline.
		migrate_physdisc_save_name(path, new_path);
	}

	if (strcmp(new_path, cd_save_path_active) == 0) {
		// Same hash slot (or both empty) — nothing to do. Either the
		// user remounted the same CD or this is a pre-init no-op.
		return;
	}

	// Pre-warm Linux page cache for the boot region of the CHD. The PBX
	// prefetch covers ~99% of in-game accesses, but each cache miss still
	// costs a USB read (~30 MB/s on USB 2.0). User-observed: a core reset
	// after first boot makes subsequent boots dramatically faster — that's
	// the kernel page cache, not our cache.
	//
	// 16 MB is enough to cover ISO9660 PVD/path/dirent (LBAs 16-32) plus
	// the typical CD32 boot executable region (~20-50 MB into the disc
	// for most titles). Whole-file readahead (size=0) was tested 2026-05-10
	// but caused a long black-screen stall on Sim City because the kernel
	// readahead saturated USB bandwidth during the BIOS init phase. The
	// 16 MB cap finishes in ~500ms on USB 2.0 — fast enough that it
	// doesn't compete with the BIOS's own reads. Far-LBA streamers
	// (Microcosm: deep video data) still benefit because their boot+
	// menu region is in the warmed window; their late streaming hits
	// the bridge cache normally.
	if (path && *path) {
		int fd = open(path, O_RDONLY | O_CLOEXEC);
		if (fd >= 0) {
			posix_fadvise(fd, 0, 16 * 1024 * 1024, POSIX_FADV_WILLNEED);
			close(fd);
			akiko_diag("[akiko] set_cd_path: fadvise WILLNEED 16MB on %s", path);
		}
	}

	// Flush old save before swap, only if there's a chance writes happened
	// since the last load (the dirty-debounce poll path may have already
	// caught a write in flight; either way, dirty-observed gates this).
	if (cd_save_path_active[0] && cd_save_dirty_observed) {
		akiko_diag("[akiko] set_cd_path: flushing old save %s before swap",
		           cd_save_path_active);
		akiko_nvram_save_to_path(cd_save_path_active);
	}

	// Swap to the new slot.
	strncpy(cd_save_path_active, new_path, sizeof(cd_save_path_active) - 1);
	cd_save_path_active[sizeof(cd_save_path_active) - 1] = 0;
	cd_save_dirty_observed = false;
	// Reset load-failed status — the new slot will set it from its own
	// load_from_path verify result. Without this, a previous slot's failure
	// would block writeback for the new slot too.
	cd_save_load_failed = false;

	if (!cd_save_path_active[0]) {
		cd_save_load_pending = false;
		akiko_diag("[akiko] set_cd_path: CD unmounted, no save file active");
		return;
	}

	// Arm deferred load. The poll path's first-mounted handler will load
	// the file into BRAM after the SPI_RST_USR pulse has finished wiping
	// it but before BIOS issues its first EEPROM I2C read. Sync load from
	// here is unsafe — it both gets wiped by the post-set_cd_path reset
	// AND its 1024-byte spi_w stream perturbs bridge state in a way that
	// breaks CF boot.
	cd_save_load_pending = true;
	akiko_diag("[akiko] set_cd_path: cd=%s -> save=%s (deferred load armed)",
	           path, cd_save_path_active);
}

// Milliseconds to hold the first media announcement, from the user's setting on
// the Advanced page. 0 means no hold, which restores the immediate announce.
//
// /tmp/akiko_boot_delay overrides it, in milliseconds. Two documents and the
// comment on the setting itself have promised this override since the hold was
// introduced, and it was implemented in none of them -- so the one escape hatch
// offered to anyone hitting either failure did nothing, silently. It is also the
// only way to reproduce the 8 s failure on demand now that the default is 14:
// the alternative is rewriting a config file on the card between rounds, which
// is what this investigation spent a day doing.
//
// Milliseconds and not seconds, because that is what the documents promised and
// because the interesting region is a few seconds wide. Bounded at 60 s: a typo
// of 140000 should not look like a hang.
static uint32_t akiko_boot_settle_ms(void)
{
	FILE *f = fopen("/tmp/akiko_boot_delay", "r");
	if (f) {
		unsigned long ms = 0;
		int got = fscanf(f, "%lu", &ms);
		fclose(f);
		if (got == 1 && ms <= 60000) {
			akiko_diag("[akiko] boot settle: /tmp/akiko_boot_delay overrides "
			           "the setting (%lu ms)", ms);
			return (uint32_t)ms;
		}
		akiko_diag("[akiko] boot settle: /tmp/akiko_boot_delay ignored "
		           "(unreadable, or over 60000 ms)");
	}

	unsigned d = minimig_config.cd_mount_delay;
	if (d > AMIGACD_CD_DELAY_MAX) d = AMIGACD_CD_DELAY_DEFAULT;   // corrupt config
	return (uint32_t)d * 1000u;
}

void akiko_cd32_init(void)
{
	cd_boot_settle_ms = akiko_boot_settle_ms();
	cd_boot_ready_ms  = cd_boot_settle_ms ? (uint32_t)GetTimer(cd_boot_settle_ms) : 0;
	cd_boot_info_seen = false;
	akiko_diag("[akiko] boot settle: holding first media announce %u ms",
	           cd_boot_settle_ms);
	// Which machine this round actually ran as, recorded once per core load.
	//
	// Both of these change the timing of the sector path, and neither was in
	// the log. So a saved round cannot be classified after the fact: the fifteen
	// rounds that booted and the nine that did not were compared without knowing
	// whether they shared a sector rate, and cd_speed is a factor of four --
	// 588 sectors/s against 150. A round that cannot be classified cannot be
	// evidence, which is the fourth time an uninstrumented variable has cost
	// this investigation a day.
	akiko_diag("[akiko] config: cd_speed=%s mount_delay=%us",
	           (minimig_config.cd_speed == mmcd_2x)    ? "2x" :
	           (minimig_config.cd_speed == mmcd_drive) ? "drive" : "fast",
	           minimig_config.cd_mount_delay);
	cd_initialized   = 0;
	cd_paused        = 0;
	cd_playing       = 0;
	cd_led_state     = 0;
	cd_door          = 1;                          // see static initializer above
	cd_play_start_lba = 0;
	cd_play_end_lba   = 0;
	cd_data_lba_base = -1;
	// A core load spins the drive up again, so the head is back at the lead-in
	// and nothing is owed.
	cd_head_lba      = -1;
	cd_ready_at_us   = 0;
	cd_audio_timeout = 0;
	cd_audio_play_until_ms = 0;
	cd_cdda_lba_next = -1;
	cd_cdda_lba_end  = -1;
	cd_cdda_drv      = NULL;
	cd_cdda_draining = false;
	cd_cdda_big      = false;
	// A core load may have brought a different core with it.
	cdda_core_diag   = -1;
	cd_media_level   = CD_MEDIA_UNKNOWN;
	cd_media_push_pending = false;
	cd_media_event   = false;
	cd_media_swap_absent   = false;
	cd_media_swap_ready_ms = 0;
	cd_data_armed_ever     = false;
	cd_reannounce_due_ms   = 0;
	cd_reannounce_count    = 0;
	toc_point_count  = 0;
	toc_push_idx     = -1;
	toc_push_last_ms = 0;

	// Cross-core data corruption guard: the 128-sector PBX prefetch buffer
	// is plain static memory, so its contents survive load_core. Without
	// invalidation, DotC asking for an LBA already cached from CF would
	// receive CF's bytes. The post-info media-push pending flag is the
	// same story — a stale "1" here would fire a spurious mediachange
	// push on the very first poll of the new core.
	akiko_prefetch_invalidate();

	// Phase 32.5.1: a Minimig core reset wipes FPGA BRAM. If we already
	// have an active per-game save file (set by cdrom_parse before or
	// after this init), schedule a reload so soft `load_core` of Minimig
	// behaves the same as a hardware reset for save persistence. Without
	// this, the user sees "save vanished" after every core-reload loop.
	cd_save_dirty_observed = false;
	// The pending load might succeed this time (host_we Quartus issue is
	// nondeterministic across power cycles per past observations); clear
	// the failed flag so a successful load isn't blocked, and a failed
	// load can re-set it.
	cd_save_load_failed = false;
	if (cd_save_path_active[0]) {
		cd_save_load_pending = true;
		akiko_diag("[akiko] init: scheduling reload of %s after BRAM wipe",
		           cd_save_path_active);
	}

	akiko_dbg("init\n");
}

// Write a one-line diagnostic to /tmp/akiko_dbg.log, bypassing libc stdio
// buffering. Cheap enough for an event-driven loop. Always compiled in.
static void akiko_diag(const char *fmt, ...)
{
	FILE *f = fopen("/tmp/akiko_dbg.log", "a");
	if (!f) return;
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	fprintf(f, "[%6lu.%06lu] ", (unsigned long)ts.tv_sec, (unsigned long)(ts.tv_nsec / 1000));
	va_list ap; va_start(ap, fmt);
	vfprintf(f, fmt, ap);
	va_end(ap);
	fputc('\n', f);
	fflush(f);
	fclose(f);
}

// Is the core actually configured as a CD32? From MiSTer-devel/Main_MiSTer
// 7d88019 (Kasper Olesen), the only functional line in the whole upstreaming of
// this file that we did not already have -- see
// docs/mister-upstream-merge-assessment.md.
//
// 68020 + AGA + a removable CD slot. Checked against every AmigaCD profile:
// CD32 stays true with D-Cache or the 14 MHz throttle toggled (both live in
// other bits of minimig_config.cpu), and CDTV is false because it is a 68000.
//
// Note hardfile[0].cfg stays 2 with no disc mounted -- ejecting clears the
// filename, not the slot type -- so this does not disturb autoboot, which
// depends on the poll continuing to run before anything is inserted.
// Upstream's dedicated CD32 drive slot is one way to say "this is a CD32"; the
// CPU/chipset/hardfile test below is the other, and is what every AmigaCD
// profile uses. Either is enough.
static inline bool cd32_active(void)
{
	if (minimig_config.cd32_drive.cfg != 0) return true;
	// cpu & 2: the 68020 or, since upstream e836aea, a 68030 (bits 10) -- a
	// CD32 with an accelerator is still a CD32. Was == 3, which on a 68030
	// would have silenced Akiko on the machine that has it.
	return (minimig_config.cpu & 0x02)
	    && ((minimig_config.chipset >> 2) & 7) == 6
	    && minimig_config.hardfile[0].cfg == 2;
}

void akiko_cd32_poll(void)
{
	akiko_poll_gap_note();
	cdda_mon_poll();

	// Hold the disc genuinely ABSENT until the boot settle expires, not merely
	// unannounced. Delaying only the unsolicited push was not enough: the guest
	// also QUERIES media status, cd_media_present() kept answering "present",
	// and from the ROM's point of view the disc was there from power-on -- the
	// animation never appeared. Measured on hardware: the push was held for
	// 2.45 s and nothing else changed.
	//
	// Reporting absent here is what a real late insertion looks like, which is
	// the sequence that produces a 1774.8 KB contiguous block when a disc is
	// selected by hand.
	const bool boot_held = cd_boot_ready_ms && !CheckTimer(cd_boot_ready_ms);
	const bool mounted = cd32_active() && cd_is_mounted() && !boot_held;

	// A data read that has gone quiet. The BIOS stops asking for sectors when
	// it is waiting for a completion, and the existing GAP line cannot report
	// that because it only prints on the next request -- which is exactly what
	// never arrives. Reported once per stall so a wedged machine does not
	// flood the log the way the no-armed-read refusal did.
	if (!cd_stall_reported && cd_data_lba_base != -1 && cd_sec_last_ms
	    && cd32_active() && cd_is_mounted()) {
		uint32_t idle = (uint32_t)GetTimer(0) - cd_sec_last_ms;
		if (idle >= 1500) {
			cd_stall_reported = true;
			uint16_t ctr = akiko_read_sec_counter();
			akiko_diag("[akiko] STALL %u ms: base=%d pushed=%u fpga_ctr=%u%s",
			           idle, cd_data_lba_base, cd_sec_pushed, ctr,
			           (ctr > cd_sec_pushed)
			             ? "  <-- COUNTER AHEAD OF SECTORS PUSHED"
			             : "");
		}
	}

	// The boot-area verdict, once per disc, and deliberately NOT in the mount
	// path: 16 sectors of I/O while the ROM is allocating is exactly the kind of
	// thing the CD mount delay exists to keep away from that moment. Three
	// seconds after the disc is genuinely present the ROM has either started
	// loading or is stuck, the page cache is warm from the mount-time fadvise,
	// and 32 KB costs nothing.
	if (mounted && !cd_boot_checked) {
		if (!cd_boot_check_ms) cd_boot_check_ms = (uint32_t)GetTimer(3000);
		else if (CheckTimer(cd_boot_check_ms)) cd_check_boot_area();
	}
	const cd_media_level_t level = mounted ? CD_MEDIA_PRESENT : CD_MEDIA_ABSENT;

	if (level != cd_media_level || cd_media_event) {
		// A swap is present -> present: a disc replaced while one was in the
		// drive. That is the case the removal edge exists for, and the only one.
		//
		// cd_initialized >= 2 alone is not that test. It is true within a second
		// or two of the ROM starting, disc or no disc, so a disc put into an
		// EMPTY drive was announced as removed and then arrived -- the guest told
		// that a disc it never had had been taken out. No physical drive does
		// that, and it was the first thing the BIOS heard about the only disc it
		// had been given.
		//
		// cd_media_level is still the PREVIOUS level here; it is assigned below.
		const bool swap = cd_media_event && (level == CD_MEDIA_PRESENT)
		                  && (cd_media_level == CD_MEDIA_PRESENT)
		                  && (cd_initialized >= 2);
		cd_media_event   = false;
		cd_data_lba_base = -1;
		akiko_prefetch_invalidate();
		if (cd_cdda_lba_next >= 0 || cd_cdda_draining) akiko_cdda_play_end(true, "disc changed");
		cd_cdda_lba_next = -1;
		cd_cdda_lba_end  = -1;
		cd_cdda_drv      = NULL;
		toc_point_count  = 0;
		toc_push_idx     = -1;
		cd_media_level   = level;
		cd_media_push_pending = true;
		if (swap) cd_media_swap_absent = true;
		if (level == CD_MEDIA_PRESENT) akiko_build_toc();
		akiko_diag("[akiko] media level -> %s (cd_init=%u, announce pending)",
		           (level == CD_MEDIA_PRESENT) ? "present" : "absent",
		           cd_initialized);
	}

	if (!cd32_active()) return;

	// Phase 32.6 P3 (rolled back): tried replacing the floor with a SEC_REQ-
	// drop barrier inside akiko_handle_sec_req, but CF then re-armed PLAY at
	// 250 Hz (15k arms in 60s vs ~1 Hz baseline) and stalled at black screen.
	// The framed RX/TX barriers (rx_busy, req-clear) are sufficient on their
	// own only because their state bit is observable; the sec channel has
	// no analogous bit (sec_done is internal to the bridge), so a small
	// floor remains the simplest correct synchronisation. 20µs was the
	// original known-good value.
	usleep(20);

	static bool first_poll = true;
	if (first_poll) {
		first_poll = false;
		akiko_diag("[akiko] poll alive (first call) mounted=%d", mounted);
	}

	// Phase 32.5.1 deferred load. Triggered by set_cd_path() or init().
	// Only fires once mounted=1 so we don't load before the CHD is open
	// (early load would still work — it's purely a BRAM write — but the
	// log line is more useful when correlated with the mount event).
	if (cd_save_load_pending && mounted) {
		cd_save_load_pending = false;
		nvr_retry_left  = AKIKO_NVRAM_LOAD_RETRIES;
		nvr_retry_at_ms = 0;
		nvr_block_notice_done = false;
		if (cd_save_path_active[0]) {
			// One-shot legacy migration: if the per-game file doesn't
			// exist but the legacy single-file save does, load the
			// legacy data into the per-game slot for this CD. Useful
			// for the user's existing cd32.nvr that pre-dates the
			// per-game scheme.
			struct stat pst;
			if (stat(cd_save_path_active, &pst) != 0 &&
			    stat(AKIKO_NVRAM_FILE_LEGACY, &pst) == 0 &&
			    pst.st_size == AKIKO_NVRAM_BYTES) {
				akiko_diag("[akiko] migrating legacy save %s -> %s",
				           AKIKO_NVRAM_FILE_LEGACY, cd_save_path_active);
				akiko_nvram_load_from_path(AKIKO_NVRAM_FILE_LEGACY);
			} else {
				akiko_nvram_load_from_path(cd_save_path_active);
			}
		}
	}

	// SD-block load is asynchronous (img_mounted edge → FPGA FSM walks
	// LBA 0). akiko_nvram_load_from_path schedules a verify ~250 ms out;
	// service it here once the deadline passes.
	akiko_nvram_verify_load_pending();
	akiko_nvram_notice_poll();

#if AKIKO_CD32_DEBUG
	// While we don't think we're mounted, periodically dump the underlying
	// ide_inst flags so we can see what state the IDE subsystem is in.
	// This burns one log line per second until something flips.
	static int unmounted_dump_throttle = 0;
	if (!mounted && (unmounted_dump_throttle++ % 60) == 0 && unmounted_dump_throttle < 5*60) {
		akiko_diag(
			"[akiko] no drive with media (slot=%p)",
			(void*)minimig_cd_drive_get(0)
		);
	}
#endif

	// Status poll first, so the unsolicited pushes below (auto-init, the
	// media-status edge, the TOC drip) can be gated on the FPGA's rx_busy
	// bit: when it is set the RX engine still has a queued or in-flight
	// response in result_buffer, and pushing now would overwrite it. This is
	// the mirror of WinUAE's cdrom_can_return_data().
	uint16_t status = akiko_read_status();
#if AKIKO_CD32_DEBUG
	static uint16_t last_status = 0xffff;
	static int status_log_count = 0;
	if (status != last_status && status_log_count < 200) {
		akiko_diag("[akiko] status=0x%04x (was 0x%04x)", status, last_status);
		last_status = status;
		status_log_count++;
	}
#endif
	const bool rx_idle = !(status & AKIKO_STATUS_RX_BUSY);

	// Checked HERE, at the top, and not further down with the other media work.
	//
	// Down there it never ran. The branches above it -- command drain, status
	// handling, the media pushes -- each return when they act, and the ROM polls
	// this core continuously while it sits on its animation, so the one place
	// that needed to notice "nobody has asked for the disc" was starved by the
	// traffic proving nobody had asked. The log showed the timer expiring and
	// three and a half seconds passing with the branch never reached.

	// Why it did not fire, when it did not fire.
	//
	// Two builds have now been spent guessing at that from the outside: the
	// first sent zero re-announces because the clock was armed on a branch that
	// never runs at a 0 ms hold, the second still sent zero and the log could
	// not say which of six conditions was false. A diagnostic that names the
	// blocker costs one line and settles it in one round.
	{
		static uint32_t last_why_ms = 0;
		static uint8_t  why_count = 0;
		if (!cd_data_armed_ever && why_count < 20
		    && (!last_why_ms || CheckTimer(last_why_ms))) {
			last_why_ms = (uint32_t)GetTimer(2000);
			why_count++;
			akiko_diag("[akiko] re-announce idle: due=%u present=%d cdda=%d "
			           "init=%u rx_idle=%d playing=%u expired=%d",
			           cd_reannounce_due_ms, (int)cd_media_present(),
			           (int)cd_cdda_lba_next, cd_initialized, (int)rx_idle,
			           cd_playing,
			           cd_reannounce_due_ms
			             ? (int)CheckTimer(cd_reannounce_due_ms) : -1);
		}
	}

	// A REPRODUCER for the first-boot failure, off unless asked for.
	//
	// /tmp/akiko_reannounce_mode picks the arm for one core load:
	//   off      -- the default, and what ships: nothing here runs
	//   pair     -- removal edge then arrival, what a user does with the tray
	//   arrival  -- the arrival alone, no removal
	//
	// This exists because of what `pair` turned out to do. With the announce
	// forced to 8 s the ROM asks for nothing at all; a removal-then-arrival pair
	// revives it every time (8/8 against 0/8, p = 0.00016) and it then runs the
	// boot sequence and STOPS after lba 25622 -- six arms, 14, 19, 17, 25621,
	// 26505, 25622, no loader read at lba 12.
	//
	// That is the exact signature docs/akiko-push-collision.md records for the
	// first boot after a flash: the failure this project chased for weeks, which
	// then stopped reproducing and left every proposed fix untestable. Through
	// this hook it reproduces 6 times in 8, on demand, in about a hundred
	// seconds a round.
	//
	// It shipped OFF while it was only a reproducer. It is ON now, because it has
	// a job: it is the recovery edge an empty-drive abort waits for.
	//
	// cd.device aborts command 4 when the status has bit 7 set ($E58CA4, bpl.w),
	// turns the LED off and returns TDERR_DiskChanged ($E58DCE..$E58DE4, verified
	// against the ROM). That is the correct answer to a probe of an empty drive,
	// and it leaves the ROM waiting for a media change. Measured at an 8 s
	// announce: without the retry 0 of 6, with it 6 of 6, every round opening at
	// lba 14 -- the CD32 boot block -- rather than the lba 16 data-mount path.
	// At the shipped 14 s hold it is 6 of 6 either way and the retry never fires.
	//
	// It is still bounded to three attempts, still excluded while CDDA streams,
	// and still retires the moment any data read is armed. The modes remain, and
	// a reproducer is now `off` plus a short hold:
	//
	//   echo 8000 > /tmp/akiko_boot_delay
	//   echo pair > /tmp/akiko_reannounce_mode
	//   (load the core, mount the disc, watch for the 25622 stop)
	//
	// An arrival with no removal is ignored completely -- 24 of them across 8
	// rounds, not one producing a READ TOC -- so `arrival` is kept only to stop
	// that being re-tried.
	//
	// The third arm exists because `pair` revives a dead ROM every time and the
	// rescued rounds then stop after LBA 25622 without finishing the load. The
	// suspicion is the removal half: AmigaOS is told the disc went away, and
	// whatever it had mounted is invalidated under the loader. An arrival on its
	// own is not a media CHANGE and may well be ignored -- that is the question.
	//
	// Runtime and not a build flag, because at a short hold the INSTRUMENT moves
	// the result: eight rounds failed on one build and the next round booted on a
	// build differing only by log lines, since akiko_diag is a synchronous write
	// on the path being timed. One binary with a flag is the only honest A/B.
	// /tmp/akiko_reannounce_off is still read, as "off", so an older script that
	// sets it is not silently measuring the wrong arm.
	enum { REANN_OFF = 0, REANN_PAIR = 1, REANN_ARRIVAL = 2 };
	static int reann_mode = -1;
	if (reann_mode < 0) {
		reann_mode = REANN_PAIR;     // see the note above: the recovery edge
		FILE *mf = fopen("/tmp/akiko_reannounce_mode", "r");
		if (mf) {
			char w[16] = {0};
			if (fscanf(mf, "%15s", w) == 1) {
				if (!strcmp(w, "off"))          reann_mode = REANN_OFF;
				else if (!strcmp(w, "arrival")) reann_mode = REANN_ARRIVAL;
				else if (!strcmp(w, "pair"))    reann_mode = REANN_PAIR;
			}
			fclose(mf);
		} else {
			FILE *of = fopen("/tmp/akiko_reannounce_off", "r");
			if (of) { fclose(of); reann_mode = REANN_OFF; }
		}
		akiko_diag("[akiko] re-announce mode: %s",
		           reann_mode == REANN_OFF ? "off" :
		           reann_mode == REANN_ARRIVAL ? "arrival" : "pair");
	}

	if (reann_mode != REANN_OFF && cd_reannounce_due_ms && !cd_data_armed_ever
	    && cd_media_present()
	    && cd_cdda_lba_next < 0 && cd_initialized >= 2 && rx_idle
	    && CheckTimer(cd_reannounce_due_ms)) {
		if (cd_reannounce_count < AKIKO_REANNOUNCE_MAX) {
			cd_reannounce_count++;
			// The removal half only in `pair`. In `arrival` the guest is
			// simply told again that a disc is there.
			if (reann_mode == REANN_PAIR) cd_media_swap_absent = true;
			cd_media_push_pending = true;
			cd_reannounce_due_ms  = (uint32_t)GetTimer(AKIKO_REANNOUNCE_MS);
			akiko_diag("[akiko] re-announce %u/%u (%s): disc present for %u ms and no "
			           "data read armed, sending the edge again",
			           cd_reannounce_count, AKIKO_REANNOUNCE_MAX,
			           reann_mode == REANN_ARRIVAL ? "arrival" : "pair",
			           AKIKO_REANNOUNCE_MS);
		} else {
			// Out of attempts. A disc with nothing to boot is normal, so this
			// is not an error -- it is the point at which we stop insisting.
			cd_reannounce_due_ms = 0;
			akiko_diag("[akiko] re-announce: %u attempts made, leaving the disc "
			           "alone (nothing to boot is a normal state)",
			           AKIKO_REANNOUNCE_MAX);
		}
		return;
	}


	if (cd_initialized == 0 && rx_idle) {
		if (cd_media_present()) {
			// Hold the arrival until the settle expires, so the ROM boots into
			// its animation first and allocates in the order it does when a
			// disc is inserted afterwards. Returning WITHOUT setting
			// cd_initialized keeps this branch live for the next poll.
			if (cd_boot_ready_ms && !CheckTimer(cd_boot_ready_ms)) return;
			cd_boot_ready_ms = 0;
			uint8_t r[2];
			r[0] = 0x0a;
			r[1] = 0x01;
			akiko_send_response(r, 2);
			akiko_diag("[akiko] auto-init media-status push: opcode=0x0a status=0x01");
			// This is the cold-boot arrival, and the one the ROM is measured
			// to miss. The first cut of the re-announce started its clock
			// only on the mount-driven push further down, so at a hold of 0
			// -- where this branch sends the only arrival there is -- not a
			// single re-announce ever fired.
			if (!cd_data_armed_ever) {
				cd_reannounce_due_ms = (uint32_t)GetTimer(AKIKO_REANNOUNCE_MS);
			}
		}
		cd_initialized = 1;
		return;
	}

	// The removal half of a swap, sent before the arrival even though a disc is
	// mounted, so cd_media_present() is not the source of the status here.
	if (cd_media_swap_absent && cd_initialized >= 2 && rx_idle) {
		uint8_t r[2];
		r[0] = 0x0a;                                         // CDS_MEDIA_STATUS opcode
		r[1] = 0x00;                                         // media absent
		akiko_send_response(r, 2);
		cd_media_swap_absent   = false;
		cd_media_swap_ready_ms = (uint32_t)GetTimer(AKIKO_SWAP_SETTLE_MS);
		akiko_diag("[akiko] swap: media-status push opcode=0x0a status=0x00 "
		           "(removal edge, arrival held %u ms)", AKIKO_SWAP_SETTLE_MS);
		return;
	}

	if (cd_media_push_pending && cd_initialized >= 2 && rx_idle
	    && (!cd_media_swap_ready_ms || CheckTimer(cd_media_swap_ready_ms))) {
		cd_media_swap_ready_ms = 0;
		uint8_t r[2];
		r[0] = 0x0a;
		r[1] = cd_media_present() ? 0x01 : 0x00;
		akiko_send_response(r, 2);
		cd_media_push_pending = false;
		akiko_build_toc();
		akiko_diag("[akiko] media-status push: opcode=0x0a status=0x%02x", r[1]);
		// Start the clock on an arrival. If the guest asks for anything in the
		// next few seconds this never fires; if it asks for nothing, the edge
		// was lost and it is told again.
		if (r[1] && !cd_data_armed_ever) {
			cd_reannounce_due_ms = (uint32_t)GetTimer(AKIKO_REANNOUNCE_MS);
		}
		return;
	}

	// The disc was announced and the guest has not asked for a byte of it.
	//
	// A real drive cannot do this, which is the point: the guest missed the
	// edge, so it is given a fresh one, removal first.
	//
	// The audio exclusion tests the CDDA pump (cd_cdda_lba_next), not
	// cd_playing. cd_playing is set by the ROM's own startup PLAY frames --
	// the two with cmd[7]=0x03 that every boot sends -- so guarding on it
	// silenced the retry after the first attempt in every round. The pump is
	// the thing that means audio is actually streaming, and a disc being
	// played must not have its tray yanked mid-track.

	// 1.5 Auto-TOC drip: re-enabled in Phase 17, gated on rx_idle in Phase 18.
	// BIOS RXCMP after INFO+post-INFO goes 4,6,7,...,15,30 — the +15 jump from
	// RXCMP=15 to 30 indicates BIOS is waiting for a 15-byte TOC frame to land
	// at offset 30. WinUAE pushes one TOC entry per video frame
	// (akiko.cpp:1438-1440). Throttle accumulates only when the engine is
	// idle — pushing into a busy buffer would silently drop the entry.
	if (cd_initialized == 2 && toc_push_idx >= 0 && rx_idle) {
		// Phase 33-B (2026-05-04): wall-clock 50 Hz pacing — matches
		// WinUAE's framesync-driven cdrom_return_toc_entry()
		// (akiko.cpp:1438-1440, ~50 Hz PAL). Prior /1200 poll-count
		// throttle assumed a ~60 kHz poll rate but the real rate under
		// load is ~6.8 kHz, giving 175 ms/frame and (because the drip-
		// complete detection requires the same throttle to elapse one
		// more time after the last push) a measured 52-second stall
		// before BIOS resumed. Wall-clock pacing is rate-independent.
		uint32_t now_ms = (uint32_t)GetTimer(0);
		if ((now_ms - toc_push_last_ms) >= AKIKO_TOC_PUSH_PERIOD_MS) {
			toc_push_last_ms = now_ms;
			akiko_push_toc_entry();
		}
	}

	// Phase 32: NVRAM persistence. RTL latches nvr_dirty whenever BIOS
	// writes a byte through the I2C path; userspace dumps + saves once
	// the dirty state has held steady for the debounce window (BIOS
	// FlashFile commits are bursty — 16+ writes back-to-back). Gate the
	// dump itself on rx_idle so a save doesn't interleave with a queued
	// MULTI response, but the timestamp tracking runs unconditionally.
	{
		static uint32_t nvr_dirty_seen_at    = 0;  // 0 = not currently dirty
		static uint32_t nvr_last_save_at     = 0;  // wall-clock of last successful save
		static int      nvr_menu_was_present = 0;  // for OSD-open rising-edge detect
		const bool nvr_dirty_now  = (status & AKIKO_STATUS_NVR_DIRTY) != 0;
		const int  nvr_menu_now   = menu_present();
		// OSD-open rising edge: user popped open the OSD menu. Mirrors
		// arcade core pattern at menu.cpp:2217 (UIO_CHK_UPLOAD-driven
		// arcade_nvm_save). Treats OSD-open as "user is about to swap CD,
		// reset, or power down" — flush any pending dirty save now while
		// we still have the data and user attention. Saves the player from
		// the throttle window (which can lose 30s of progress on quick
		// reset).
		const bool osd_open_edge  = nvr_menu_now && !nvr_menu_was_present;
		nvr_menu_was_present      = nvr_menu_now;

		if (nvr_dirty_now) {
			cd_save_dirty_observed = true;     // arms set_cd_path flush
			uint32_t now_ms = (uint32_t)GetTimer(0);
			if (!nvr_dirty_seen_at) {
				nvr_dirty_seen_at = now_ms;
				akiko_diag("[akiko] NVR dirty observed at t=%u", now_ms);
			}
			// Fire on EITHER OSD-open-with-dirty (preferred — explicit
			// user intent, matches arcade pattern) OR the 30s debounce
			// expiring as a safety net for sessions where the user never
			// reopens OSD before power-off.
			// Not while CD audio is playing, unless it has been deferred for
			// AKIKO_NVRAM_AUDIO_DEFER_MAX_MS already. The dump and the fsync
			// behind it block this loop for longer than the audio FIFO lasts
			// (the dump alone is ~50 ms against ~46 ms of buffer), so a save
			// landing mid-track was a guaranteed gap in the music. The guest
			// cannot tell: its NVRAM is in the FPGA, this only decides when the
			// card gets a copy. Music is rarely continuous for minutes, so the
			// save lands in the next silence; the cap is for the game that
			// loops one track forever. The OSD-open trigger is not deferred --
			// the user is about to reset or swap.
			const uint32_t dirty_for = now_ms - nvr_dirty_seen_at;
			const bool audio_holds = akiko_cdda_streaming() &&
				dirty_for < AKIKO_NVRAM_AUDIO_DEFER_MAX_MS;
			const bool throttle_expired = rx_idle && !audio_holds &&
				dirty_for >= AKIKO_NVRAM_DIRTY_DEBOUNCE_MS;
			const bool fire = osd_open_edge || throttle_expired;
			// Min-interval cooldown still applies — protects against
			// pathological save loops regardless of trigger.
			const bool cooldown_clear = !nvr_last_save_at ||
				(now_ms - nvr_last_save_at) >= AKIKO_NVRAM_MIN_SAVE_INTERVAL_MS;
			if (fire && cooldown_clear) {
				if (osd_open_edge) {
					akiko_diag("[akiko] NVR flush: OSD opened with dirty pending");
				}
				// Phase 32.5: bridge auto-clears dirty at end of the
				// READ burst inside save_to_disk's nvram_dump, so no
				// explicit clear-dirty SPI write is needed (and would
				// in fact corrupt byte 0 under the new write-as-load
				// bridge semantics).
				{
					const int64_t t0 = cdda_now_us();
					const bool during_audio = akiko_cdda_streaming();
					akiko_nvram_save_to_disk();
					const int64_t t1 = cdda_now_us();
					if (during_audio)
						akiko_diag("[akiko] NVR save during CD audio took %lld ms",
						           (long long)((t1 - t0) / 1000));
				}
				nvr_dirty_seen_at = 0;
				nvr_last_save_at  = now_ms;
			}
		} else {
			// Flag dropped (RTL reset, or we just cleared it). Re-arm.
			nvr_dirty_seen_at = 0;
		}
	}

	// Audio-play notification state machine (mirrors WinUAE akiko_handler,
	// akiko.cpp:1411-1435). Only steps when the RX engine is idle so we
	// never overwrite an in-flight reply with the play-state frame.
	// Decrements through 2->1 then emits "play started"; advances -1->-2
	// then emits "play ended"; emits "play failed" on -3.
	if (cd_audio_timeout != 0 && rx_idle) {
		if (cd_audio_timeout > 1) {
			cd_audio_timeout--;
		} else if (cd_audio_timeout == 1) {
			emit_playend_notify(0);
			cd_audio_timeout = 0;
		} else if (cd_audio_timeout == -1) {
			// The pump teardown is not done here -- cmd_stop() clears
			// cd_cdda_lba_next/end and cd_cdda_drv itself. This arm
			// only advances to the play-ended emission.
			cd_audio_timeout = -2;
		} else if (cd_audio_timeout == -2) {
			emit_playend_notify(1);
			cd_playing = 0;
			cd_audio_timeout = 0;
			cd_audio_play_until_ms = 0;
		} else if (cd_audio_timeout == -3) {
			emit_playend_notify(-1);
			cd_playing = 0;
			cd_audio_timeout = 0;
			cd_audio_play_until_ms = 0;
		}
		return;                              // one bridge action per poll
	}

	// Phase 32.6 P4: natural play_ended emission after the wall-clock track
	// duration. cmd_multi audio branch arms cd_audio_play_until_ms; we fire
	// the cdrom_playend_notify(1) frame once that deadline passes so games
	// gating on "audio finished" advance correctly. Skipped while the
	// existing cd_audio_timeout state machine is mid-transition (its
	// negative-branch path already handles play_ended for explicit stops).
	if (cd_audio_play_until_ms != 0 && cd_playing && rx_idle &&
	    cd_audio_timeout == 0) {
		uint32_t now_ms = (uint32_t)GetTimer(0);
		if ((int32_t)(now_ms - cd_audio_play_until_ms) >= 0) {
			emit_playend_notify(1);
			cd_playing = 0;
			cd_audio_play_until_ms = 0;
			akiko_diag("[akiko] PLAY AUDIO natural end at t=%u", now_ms);
			return;
		}
	}

	// Phase 33: CDDA pump. Push exactly one audio sector per poll if the
	// FIFO has room (status bit 8 = cdda_req asserted). The pump writes to
	// the cdda sub-channel (0xF200) which is independent of the bridge's
	// RX engine, so no rx_idle gate is needed. Runs even when paused (it
	// will see cd_paused=1 and decline) so the FIFO keeps draining naturally
	// during a pause; resuming starts pushing again from cd_cdda_lba_next.
	// On natural end, the pump arms cd_audio_timeout=-1 so the existing
	// state machine emits playend_notify(1) on a subsequent poll.
	if (akiko_cdda_pump()) {
		return;                              // one bridge action per poll
	}

	if (status & AKIKO_STATUS_SEC_REQ) {
		if (akiko_handle_sec_req()) return;
	}

	if (!(status & AKIKO_STATUS_REQ)) return;

	// Confirm against a FRESH status word. The one above was read at the top
	// of this poll, before the sector push and the async frames below, and
	// REQ is a level: by now the command it announced can already have been
	// drained. Draining on that stale bit pops bytes out of a buffer the
	// FPGA considers empty, which is what leaves the NEXT real command
	// misaligned behind a stray byte. Measured on hardware: boots that hang
	// take two of these, boots that work take one.
	if (!(akiko_read_status() & AKIKO_STATUS_REQ)) return;

	// 3. Drain the framed command.
	uint8_t cmd[AKIKO_CMD_MAX];
	int     n = akiko_drain_command(cmd);
	if (n < 1) {
		akiko_diag("[akiko] drain returned 0 bytes");
		return;
	}

	// A frame the FPGA never had. REQ is a level, and the status read that
	// gated this drain can be one poll stale: the command it announced has
	// already been drained, the buffer is empty, and every byte reads back
	// zero. Answering that with CH_ERR_CHECKSUM is worse than useless --
	// the BIOS gets a reply to a command it never sent, its rx sequence no
	// longer lines up with ours, and the next real command is read with a
	// stray leading byte. Measured on hardware, 2026-09-26, Chuck Rock:
	//
	//     CHECKSUM FAIL n=2 expected=2 sum=00 bytes=00 00
	//     CHECKSUM FAIL n=2 expected=2 sum=00 bytes=00 00
	//     CHECKSUM FAIL n=3 expected=3 sum=e9 bytes=ea 27 d8
	//
	// where "27 d8" is the BIOS's INFO command, swallowed by the frame that
	// stray byte started. The BIOS never gets its INFO answered, stops
	// talking, and the game runs on without ever loading its data file.
	//
	// A real NOP (opcode 0) carries a checksum of 0xff, so it is never all
	// zeros and is still handled below.
	{
		int zeros = 1;
		for (int i = 0; i < n; i++) if (cmd[i]) { zeros = 0; break; }
		if (zeros) {
			char hx3[3 * AKIKO_CMD_MAX + 1];
			akiko_diag("[akiko] PHANTOM n=%d bytes=%s -- dropped",
					           n, akiko_hexbuf(cmd, n, hx3, sizeof(hx3)));
			return;
		}
	}

	// Resync a frame that arrived behind debris.
	//
	// The command stream is fetched from chip RAM by the TX engine, which
	// runs ahead of what the BIOS has written: a drain can consume bytes
	// that are not there yet, and what lands afterwards is the tail of one
	// frame in front of the next. On hardware that reads
	//
	//     CHECKSUM FAIL n=3 bytes=ea 27 d8
	//
	// where ea is the orphaned checksum byte of a LED frame (15 00 ea) and
	// 27 d8 is the BIOS's INFO command, whole and correctly summed, sitting
	// behind it. Answering CH_ERR_CHECKSUM there loses the INFO and the
	// BIOS stops talking to us, which is the Chuck Rock boot hang.
	//
	// So when the frame as it stands is not valid, slide forward a byte at
	// a time and take the first offset that is a complete, correctly summed
	// frame for its own opcode. A byte skipped this way was never a command
	// of its own -- it is the remains of one already answered.
	int skip = akiko_frame_resync(cmd, n);
	if (skip > 0) {
		char hx4[3 * AKIKO_CMD_MAX + 1];
		akiko_diag("[akiko] RESYNC skip=%d op=0x%02x n=%d bytes=%s",
		           skip, cmd[skip] & 0x0f, n,
		           akiko_hexbuf(cmd, n, hx4, sizeof(hx4)));
		memmove(cmd, &cmd[skip], (size_t)(n - skip));
		n -= skip;
	}

#if AKIKO_CD32_DEBUG
	akiko_dbg("RX %d bytes:", n);
	for (int i = 0; i < n; i++) printf(" %02x", cmd[i]);
	printf("\n");
#endif

	int op = cmd[0] & 0x0f;
	int expected_len = command_lengths[op];

	// 4. Validate input checksum (akiko.cpp:1161-1191): sum of all bytes incl.
	//    checksum byte must equal 0xff. Only meaningful for known opcodes.
	if (expected_len > 0) {
		int chk_total = expected_len + 1;    // bytes summed = cmd + chk
		if (n < chk_total) {
			char hx[3 * AKIKO_CMD_MAX + 1];
			akiko_diag("[akiko] SHORT FRAME n=%d expected=%d bytes=%s",
					           n, chk_total, akiko_hexbuf(cmd, n, hx, sizeof(hx)));
			cmd_bad(cmd, CH_ERR_CHECKSUM);
			return;
		}
		uint32_t sum = 0;
		for (int i = 0; i < chk_total; i++) sum += cmd[i];
		if ((sum & 0xff) != 0xff) {
			// A frame whose ONLY missing byte is its checksum has not been
			// corrupted -- it has not finished being written.
			//
			// The TX engine fetches the command from chip RAM and the bridge
			// raises REQ once the expected number of bytes has arrived, but the
			// last byte the 68020 writes is the checksum, and a drain can win
			// that race. What lands is the whole command with a zero where the
			// checksum belongs.
			//
			// This is the end of every stalled boot measured on 2026-10-03:
			// fourteen rounds out of fourteen finish with
			//
			//     CHECKSUM FAIL n=13 bytes=44 00 00 00 00 00 00 03 00 00 00 00 00
			//     BAD cmd=44 err=88
			//
			// against a valid 44 ... b8 -- a READ TOC with its checksum byte
			// still zero. We answer CH_ERR_CHECKSUM, and the ROM stops talking
			// to us for ever. Neither round that booted ends this way.
			//
			// So: if the trailing byte is zero and writing the correct checksum
			// there would make the frame valid, take the command. Every other
			// byte is present, the opcode and length already agree, and the only
			// thing missing is a byte whose value is implied by the rest. A
			// genuinely corrupt frame fails this test, because the sum of a
			// corrupt body does not leave a zero byte as the one needed to
			// complete it -- and a frame with a real checksum of 0x00 (body sum
			// 0xff) is valid already and never reaches here.
			// The predicate lives in akiko_framing.cpp so it can be unit
			// tested; this file cannot be compiled off the target.
			const uint8_t needed = akiko_frame_unwritten_checksum(cmd, chk_total);
			if (needed != 0x00) {
				char hx3[3 * AKIKO_CMD_MAX + 1];
				akiko_diag("[akiko] UNWRITTEN CHECKSUM n=%d expected=%d want=%02x "
				           "bytes=%s -- taking the command",
				           n, chk_total, needed,
				           akiko_hexbuf(cmd, n, hx3, sizeof(hx3)));
				cmd[chk_total - 1] = needed;
			} else {
				char hx2[3 * AKIKO_CMD_MAX + 1];
				akiko_diag("[akiko] CHECKSUM FAIL n=%d expected=%d sum=%02x bytes=%s",
						           n, chk_total, sum & 0xff,
						           akiko_hexbuf(cmd, n, hx2, sizeof(hx2)));
				cmd_bad(cmd, CH_ERR_CHECKSUM);
				return;
			}
		}
	}

	// Diagnostic cmd trace (low volume — skip the very chatty LED 0x05).
	// Helps correlate sec_req with CF's command stream when debugging
	// stuck-after-game-data-reached state.
	if (op != 0x05) {
		char hex[3 * AKIKO_CMD_MAX + 1];
		akiko_diag("[akiko] CMD op=0x%02x n=%d bytes=%s", op, n,
		           akiko_hexbuf(cmd, n, hex, sizeof(hex)));
	}

	// 5. Dispatch.
	switch (op) {
		case 0x00: {
			// Phase 33-A WinUAE-parity: NOP / echo (akiko.cpp:1259-1262).
			// WinUAE returns a 1-byte response equal to the opcode itself
			// (the leading nibble is 0x0 — the responding side overwrites
			// it during framing). We previously fell through to cmd_bad
			// here which sent a 2-byte CH_ERR_BADCOMMAND, which BIOS may
			// have misinterpreted as a real error frame for the previous
			// command.
			uint8_t r[1];
			r[0] = cmd[0];
			akiko_send_response(r, 1);
			akiko_dbg("CMD 0x00 echo\n");
			break;
		}
		case 0x01: cmd_stop(cmd);    break;
		case 0x02: cmd_pause(cmd);   break;
		case 0x03: cmd_unpause(cmd); break;
		case 0x04: cmd_multi(cmd);   break;
		case 0x05: cmd_led(cmd);     break;
		case 0x06: cmd_subq(cmd);    break;
		case 0x07: cmd_info(cmd);    break;
		case 0x08:
		case 0x09:
		case 0x0a:
			// WinUAE-parity (akiko.cpp:1284-1290): these opcodes have
			// valid frame lengths in command_lengths[] (4, 1, 2) so the
			// framer consumes them, but the dispatcher returns len=0 and
			// sends no response payload. Previously we fell through to
			// cmd_bad which emitted a CH_ERR_BADCOMMAND frame — wrong vs
			// WinUAE and could confuse BIOS into treating a legitimately-
			// silent command as a bad-command error for the prior op.
			akiko_dbg("CMD 0x%02x consumed (no response per WinUAE parity)\n", op);
			break;
		default:
			cmd_bad(cmd, CH_ERR_BADCOMMAND);
			break;
	}
}

// ---------------------------------------------------------------------------
// Save state, host side. See akiko_cd32.h for why this exists at all.
// ---------------------------------------------------------------------------

// Versioned and fixed-layout. Every field is a fixed-width type and the struct
// is written and read as raw bytes, so a build that changes the layout has to
// change the version with it -- akiko_cd32_state_load refuses an unknown one
// rather than reinterpreting the bytes, because a drive told to seek to a
// plausible wrong place is worse than one told nothing.
#define AKIKO_SS_MAGIC   0x414B5353u   // "AKSS"
#define AKIKO_SS_VERSION 1u

typedef struct
{
	uint32_t magic;
	uint32_t version;

	// Auto-init handshake. 0 = drive cold, 1 = media status sent, 2 = the BIOS
	// has issued INFO and the drive is up. Restoring this is what stops the
	// restored machine re-running an init the game finished long ago.
	uint8_t  initialized;
	uint8_t  paused;
	uint8_t  playing;
	uint8_t  door;
	uint8_t  led_state;
	uint8_t  speed;            // 1x or 2x, as cmd_multi last set it
	uint8_t  pad0;
	uint8_t  pad1;

	uint32_t play_start_lba;
	uint32_t play_end_lba;

	// The data read position. cd_data_lba_base pairs with the FPGA's
	// cdrom_sector_counter, which travels in the core payload: userspace serves
	// base + counter, so the two only mean anything together.
	int32_t  data_lba_base;

	// CDDA. q_pos and q_end survive a natural end so SUBQ keeps answering;
	// lba_next and lba_end are the pump's own cursor.
	int32_t  cdda_q_pos;
	int32_t  cdda_q_end;
	int32_t  cdda_lba_next;
	int32_t  cdda_lba_end;

	uint8_t  cdda_active;      // whether cd_cdda_drv was non-NULL
	uint8_t  last_mounted;
	uint8_t  pad2;
	uint8_t  pad3;
} akiko_ss_state_t;

int akiko_cd32_state_size(void)
{
	return (int)sizeof(akiko_ss_state_t);
}

void akiko_cd32_state_save(void *buf)
{
	akiko_ss_state_t s;
	memset(&s, 0, sizeof(s));
	s.magic          = AKIKO_SS_MAGIC;
	s.version        = AKIKO_SS_VERSION;
	s.initialized    = cd_initialized;
	s.paused         = cd_paused;
	s.playing        = cd_playing;
	s.door           = cd_door;
	s.led_state      = cd_led_state;
	s.speed          = (uint8_t)cdrom_speed;
	s.play_start_lba = cd_play_start_lba;
	s.play_end_lba   = cd_play_end_lba;
	s.data_lba_base  = cd_data_lba_base;
	s.cdda_q_pos     = cd_cdda_q_pos;
	s.cdda_q_end     = cd_cdda_q_end;
	s.cdda_lba_next  = cd_cdda_lba_next;
	s.cdda_lba_end   = cd_cdda_lba_end;
	s.cdda_active    = (cd_cdda_drv != NULL) ? 1 : 0;
	// The field predates upstream's media-level state machine, which replaced
	// the cd_last_mounted flag it used to carry. cd_media_level means the same
	// thing -- what the guest was last told -- so the on-disk .ss format stays
	// as it was.
	s.last_mounted   = (cd_media_level == CD_MEDIA_PRESENT) ? 1 : 0;
	memcpy(buf, &s, sizeof(s));
}

bool akiko_cd32_state_load(const void *buf, int len)
{
	akiko_ss_state_t s;
	if (len < (int)sizeof(s)) return false;
	memcpy(&s, buf, sizeof(s));
	if (s.magic != AKIKO_SS_MAGIC || s.version != AKIKO_SS_VERSION) return false;

	cd_initialized    = s.initialized;
	cd_paused         = s.paused;
	cd_playing        = s.playing;
	cd_door           = s.door;
	cd_led_state      = s.led_state;
	cdrom_speed       = s.speed ? s.speed : 1;
	cd_play_start_lba = s.play_start_lba;
	cd_play_end_lba   = s.play_end_lba;
	cd_data_lba_base  = s.data_lba_base;
	cd_cdda_q_pos     = s.cdda_q_pos;
	cd_cdda_q_end     = s.cdda_q_end;
	cd_cdda_lba_next  = s.cdda_lba_next;
	cd_cdda_lba_end   = s.cdda_lba_end;
	cd_media_level    = s.last_mounted ? CD_MEDIA_PRESENT : CD_MEDIA_ABSENT;

	// cd_cdda_drv is a POINTER into this run's drive table and cannot be
	// carried across a core reload. It is re-derived instead: the pump only
	// needs to know a drive is there, and cd_find_drive answers that for the
	// disc mounted now. If the user swapped discs between save and restore the
	// LBAs are meaningless anyway and there is nothing better to do than aim
	// them at the disc that is actually in.
	cd_cdda_drv = s.cdda_active ? cd_find_drive() : NULL;
	cd_cdda_draining = false;
	if (!cd_cdda_drv) {
		cd_cdda_lba_next = -1;
		cd_cdda_lba_end  = -1;
	} else {
		// The FIFO's depth is not part of the saved machine; set it again
		// for the play being resumed.
		akiko_cdda_play_begin();
	}

	// The prefetch windows hold sectors from wherever the drive was before the
	// restore. They are a cache of the disc, not state of the machine, so the
	// honest thing is to drop them and let them refill from the restored
	// position -- keeping them risks serving a sector from the old stream.
	akiko_prefetch_invalidate();

	akiko_diag("[akiko] state restored: init=%u base=%d cdda=%d..%d speed=%ux",
	           cd_initialized, cd_data_lba_base,
	           cd_cdda_lba_next, cd_cdda_lba_end, cdrom_speed);
	return true;
}
