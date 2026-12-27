/* gbarecomp_core.c — the gbarecomp GBA engine behind the platform's sim ABI.
 *
 * This translation unit REPLACES platform/core/sim_core.c for Advance Wars
 * (GBA, USA Rev 1) — the first title whose machine is not an emulator of a
 * 16-bit cartridge: the engine is gbarecomp (sp00nznet, MIT), a GBA static
 * recompiler toolkit plus a cycle-accurate GBA runtime, over the advancewars
 * game port (sp00nznet, MIT, alpha) — C code recompiled from the ROM image.
 * platform/native/session-host.c links against this UNMODIFIED (ADR 0031):
 * it calls only the sim ABI. One adapter TU, the way topgear_core.c joins
 * the lakesnes engine; the build row is platform/native/build-aw.sh.
 *
 * The machine is threaded. The gbarecomp runtime is a free-running
 * cycle-accurate machine — the recompiled game's main loop runs as native C
 * code, paced by the runtime's own cycle accounting, and never returns — so
 * the adapter runs it on a dedicated thread and meets it at the frame
 * boundary: the runtime calls display_pace() once per VBlank, after the
 * frame is composed (the hook point the spike named), and the adapter's
 * gate there hands the composed frame to the host and waits for the host's
 * next sim_frame. The machine therefore advances exactly one frame per host
 * call and the host owns the clock — headless otherwise runs flat out, and
 * pacing, not compute, binds (~14x real-time measured single-threaded; four
 * sessions fit the box).
 *
 * The pieces that decide cross-architecture parity (the whole point of the
 * ABI — an x86-64 host and a wasm32 client must agree on every frame hash):
 *
 *   HASH   sim_hash is xxHash64 over the runtime's own snapshot
 *          serialization (gba_snapshot_save: MachineState + SRAM + format
 *          word) — every field an integer or a byte array, no doubles, no
 *          pointers, the struct's padding zero on every target — so the
 *          format word rides inside the hashed bytes the way the LSSF
 *          header does for topgear. SRAM is in the snapshot because it is
 *          guest state: the runtime's own validator struct omits it, and
 *          spec 015 FR-008 closes that gap (different save bytes, different
 *          machine, different hash).
 *
 *   AUDIO  the runtime's APU (gbarecomp-apu.patch) produces int16 stereo at
 *          the hardware rate (32768 Hz); seam A (gba_apu_copy_out) pulls it
 *          once per frame while the guest is parked, an integer
 *          pull-driven resampler converts it to g_audio_rate, and the ring
 *          is owned exactly like sim_core.c's: a FIXED number of samples
 *          per guest frame, produced inside sim_frame, drop-oldest on
 *          overflow, and sim_audio only pops — so the host's drain rate
 *          cannot move sim_hash. The contents are now sound, not the
 *          silence of the stub era; when the runtime produces nothing (the
 *          GBA_VALIDATE freeze) the frame zero-fills, exactly as before.
 *          Seam C (gba_apu_ring_reset) drops the runtime's output ring on
 *          restore; the guest-visible APU state rides the snapshot.
 *
 *   PIXELS the runtime composes 240x160 ARGB8888 — memory bytes B,G,R,A,
 *          exactly what the client's .bgra swizzle with alpha ignored
 *          expects, no conversion. Geometry is reported NATIVE: 240x160,
 *          pitch 960. That is the FR-009 procedure's preferred arm: the
 *          client consumes the reported geometry (loader.ts reads
 *          _sim_width/_sim_height; renderer.ts fits whatever it is given),
 *          so reporting native is pixel-true with zero client change.
 *          Composition is forced every frame (seam 3): headless upstream
 *          composes only kept frames, and sim_pixels must answer every one.
 *
 *   PADS   the packed word's seat 0 (bits 0..11, sim_core.c's trace order)
 *          maps onto the GBA's single 10-bit pad (KEYINPUT 0x130/0x131,
 *          active-low, refreshed at each VBlank by the runtime). AW1 is a
 *          single-pad game: seat 0 is the only live seat (TITLE_LIVE_SEATS=1,
 *          spec 015 FR-010); seats 1..4 are spectators the relay drops at
 *          the merge. SNES Y/X have no GBA counterpart and stay unmapped;
 *          the rest map 1:1 by name.
 *
 *   FRAME  sim_frame call #k runs frame #k against the pad it is handed and
 *          returns that frame's pixels; the machine's thread is parked at the
 *          frame boundary across the return, so the snapshot and hash the
 *          host takes right after read one frozen state, never a mid-frame
 *          one. The pad is latched into KEYINPUT at the VBlank that closes the
 *          frame it is delivered for (the runtime's input is VBlank-latched by
 *          design — hardware-shaped: input state at the frame boundary), and
 *          the game code of the frame after reads it. Both builds run this same
 *          handshake, so the parity trace compares like with like.
 *
 * The runtime seams (spec 015 FR-005) are declared in gbarecomp_seams.h and
 * implemented by gbarecomp-seams.patch, applied to the pinned tree by
 * build-aw.sh: bytes-not-path init, key injection, forced headless render +
 * pixel access, SRAM/snapshot accessors, and the frame-boundary pace hook.
 * All are inert for every upstream consumer; the runtime's own 165/165
 * conformance is the gate that says so.
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
/* The browser (wasm) build runs the machine single-threaded on an emscripten
 * asyncify fiber (see "the machine's fiber" below); the native build runs it
 * on a pthread. Each platform pulls in only its own concurrency header, so
 * the two never mix. */
#ifndef __EMSCRIPTEN__
#include <pthread.h>
#else
#include <emscripten/fiber.h>
#endif

#include "sim_core.h"         /* the ABI: every prototype this TU implements */
#include "gbarecomp_seams.h"  /* the runtime seams this adapter calls */

/* The shared adapter kit: the xxHash64 frame-hash mixer and the hash-cost
 * clock. Both were byte-for-byte this file's copy (and the other two
 * adapters') until the kit; the header carries the provenance and the
 * cross-architecture parity argument. */
#include "sim_adapter_kit.h"

/* The generated game's entry point (gen/game_entry.c; gen/game.h declares it
 * there — the adapter declares it here rather than include the tree's header,
 * so the platform core carries no dependency on the generated tree's layout,
 * and the desktop main the tree ships with is renamed away at build time). */
extern void game_entry(void);

/* ── engine constants ───────────────────────────────────────────────────── */

/* The GBA's clock: 16.78 MHz. The runtime is cycle-based and carries no
 * wall-clock constant of its own; one frame is 228 scanlines x 1232 cycles
 * = 280,896 cycles, so the VBlank rate — what sim_frame_rate reports and the
 * client's audio pacing derives from — is 16,780,000 / 280,896 ≈ 59.737 Hz,
 * the rate the spike measured the machine's frame machine at. */
#define GBA_CPU_CLOCK_HZ 16780000.0
#define GBA_CYCLES_PER_FRAME (228u * 1232u)

/* The field the runtime composes: 240x160, reported native (FR-009). The
 * framebuffer is u32 ARGB; the memory bytes are B,G,R,A — the client's order. */
#define AW_OUT_WIDTH 240
#define AW_OUT_HEIGHT 160
#define AW_OUT_PITCH (AW_OUT_WIDTH * 4)

/* Audio: the runtime's APU (gbarecomp-apu.patch) produces int16 stereo at the
 * hardware rate (32768 Hz, SOUNDBIAS PWM 00 — increment 1's fixed rate); this
 * adapter resamples to g_audio_rate (48000) with an integer fixed-point
 * accumulator and enqueues it. The ring's ownership rule is sim_core.c's —
 * a FIXED production per guest frame, drop-oldest on overflow, pop-only drain
 * — so the host's drain rate cannot move sim_hash. The production count is
 * the same rounding topgear uses: rate / frame rate. */
#define AW_AUDIO_RING 4096u
/* One frame's production pull: the runtime produces 280896/512 = 548.625
 * samples per frame at 32768 Hz; 1024 frames of headroom absorbs the cycle
 * accumulator's phase without ever refusing a pull. */
#define AW_AUDIO_IN_CAP 1024u

/* Pad bits: the platform's seat-word order — the layout sim_core.c defines
 * for its trace sequence and tools/smoke-wasm.mjs mirrors (B=1<<0 ... A=1<<8,
 * X=1<<9; the two remaining SNES buttons, L and R, are bits 10 and 11). */
#define TRACE_PAD_B (1u << 0)
#define TRACE_PAD_START (1u << 3)
#define TRACE_PAD_UP (1u << 4)
#define TRACE_PAD_RIGHT (1u << 7)
#define TRACE_PAD_A (1u << 8)
#define TRACE_PAD_X (1u << 9)

/* The title segment and the state identity the build key names: the snapshot
 * serialization's format (MachineState + SRAM + format word). Owner decision
 * 2026-12-20 (spec 015 D2, resolved): name on the system and the game —
 * gba-<system>-<game>, sequels -2, -3…; the record takes the build's own
 * --boot announcement, never these strings. The defaults are aw1's pair, so
 * every existing build is byte-identical; a sequel row (aw2) passes both
 * defines at its build (see platform/native/build-aw2.sh) — the relay's
 * invariant is gameId == TITLE_CORE == the key's first segment. */
#ifndef AW_TITLE_CORE
#define AW_TITLE_CORE "aw1"
#endif
#ifndef AW_STATE_IDENTITY
#define AW_STATE_IDENTITY "gba-advance-wars-1"
#endif

/* The engine's ABI: the build key's second segment AND sim_abi_version()
 * (the client refuses a checkpoint whose abi differs from the module's, so
 * the two must be one constant). 2 -> 3 on 2026-12-27 when the APU snapshot
 * block grew (GBA_SNAPSHOT_FORMAT 3 -> 4): the identity names are the owner's
 * D2 ruling, so the layout change moves the ABI instead, and the relay then
 * refuses a pre-change room snapshot by key (start restarts the room from its
 * saved game) instead of handing the host bytes it rejects. */
#define AW_SIM_ABI 3

/* ── state ──────────────────────────────────────────────────────────────── */

static int g_booted;
static char g_error[256];
static char g_build_key[96];
static char g_rom_sha256[65];

/* The machine's thread. The guest side parks at every frame boundary (the
 * runtime's display_pace hook, once per VBlank, after the frame is composed)
 * and at a start gate before the first frame; the host side — sim_frame —
 * releases the gate the guest is parked on, waits for it to park at the next
 * one, and copies the composed field while it is stable. The guest is
 * therefore parked across sim_frame's return, so the snapshot sim_hash takes
 * right after reads a machine frozen at a frame boundary, never one mid-frame
 * — that is what makes the hash a function of the pad sequence alone.
 *
 * The counters are the handshake: start_go the host's first-call release,
 * frames_done the boundaries the guest reached, frames_go the gate the host
 * released, frames_requested the host's call index. They are adapter
 * counters, not the runtime's frame_count, so a SoftReset (which restarts the
 * machine) cannot confuse the handshake. */
#ifndef __EMSCRIPTEN__
static pthread_t g_guest;
static pthread_mutex_t g_sync = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_frame_done = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_frame_go = PTHREAD_COND_INITIALIZER;
static unsigned g_start_go, g_frames_done, g_frames_go, g_frames_requested;
#else
/* The browser has no threads to park: emscripten's pthread workers need the
 * main thread's event loop to start and coordinate, and sim_frame — a
 * synchronous ABI call on that very thread — cannot yield to it while it
 * waits. Blocking it here deadlocks the module at frame 0 (measured: the
 * browser probe hangs with "Blocking on the main thread is very dangerous").
 * So the wasm build runs the machine on an emscripten asyncify fiber instead:
 * the fiber carries the game's whole C call stack, suspends at every frame
 * boundary by swapping back to this thread, and sim_frame resumes it for
 * exactly one frame. The fiber is suspended across sim_frame's return — the
 * machine is frozen at the boundary exactly as the parked thread is on the
 * native path, so the snapshot sim_hash takes is identical. */
#define AW_FIBER_C_STACK    (8u * 1024u * 1024u)  /* the guest's C stack */
#define AW_FIBER_ASTACK     (8u * 1024u * 1024u)  /* its asyncify stack, 1:1 */
#define AW_FIBER_MAIN_ASTACK (1024u * 1024u)      /* the host's unwind image */
static emscripten_fiber_t g_host_fiber, g_guest_fiber;
static void *g_guest_stack, *g_guest_astack, *g_host_astack;
#endif
static volatile int g_guest_dead; /* set if gba_run ever returns (never expected) */

static uint8_t g_pixels[AW_OUT_HEIGHT * AW_OUT_PITCH];

static int g_audio_rate = 48000;
static int g_samples_per_frame;               /* fixed production per frame */
/* The output ring: int16 stereo frames, bounded, drop-oldest on overflow,
 * pop-only drain. A TWO-CURSOR FIFO: g_audio_head is the write cursor (where
 * the next produced frame lands), g_audio_tail is the read cursor (where the
 * next drained frame comes from), g_audio_queued is the occupancy. This is
 * sim_core.c's ring shape with the one thing sim_core gets wrong fixed: a
 * single cursor cannot serve both ends — after the producer advances it, the
 * consumer reads from the cursor's new (unwritten) position, so the drain
 * returns gaps/stale data instead of the frames just produced (measured 0%
 * correct frames under a produce-then-drain cadence; two cursors measure
 * 100%). The ownership rule is unchanged and holds for both cursors: fixed
 * production per guest frame inside sim_frame, drop-oldest on overflow (the
 * drop advances the READ cursor — the oldest frames), pop-only drain, and
 * none of the ring state reaches the snapshot, so no drain pattern can move
 * sim_hash. Presentation state, never machine state. */
static int16_t g_audio_ring[AW_AUDIO_RING * 2];
static int16_t g_audio_scratch[AW_AUDIO_RING * 2]; /* one frame's production */
static uint32_t g_audio_head;   /* ring WRITE cursor, in frames */
static uint32_t g_audio_tail;   /* ring READ cursor, in frames */
static uint32_t g_audio_queued; /* frames sitting in g_audio_ring */
/* The production pull: one frame's worth of the runtime's 32768-Hz int16
 * stereo output, copied out through seam A (gba_apu_copy_out) inside
 * sim_frame while the guest is parked at the frame boundary. */
static int16_t g_audio_in[AW_AUDIO_IN_CAP * 2];
static uint32_t g_audio_in_len;  /* frames sitting in g_audio_in */
/* The resampler: a pull-driven integer sample-rate converter. It does NOT
 * assume a fixed 32768->48000 ratio: the runtime's APU is cycle-driven and
 * its exact per-frame production (280896 cycles / the sample interval) is
 * the sibling's business, so a hardcoded ratio would either drain the buffer
 * (production < ratio x consumption) or overflow it. Instead the read
 * position tracks the samples that actually arrive: every frame the adapter
 * pulls `get` new input frames and advances the read position by exactly
 * that many, spread over the fixed g_samples_per_frame outputs with a Q16
 * Bresenham carry. The position therefore lags the pull total by a fixed
 * backlog (AW_RS_BACKLOG), which (a) keeps a safety margin so the read never
 * overtakes the input (no starvation, measured zero over 30k frames), (b)
 * makes the conversion pitch-exact — the read advances 1:1 with arrivals —
 * and (c) is pure integer arithmetic, so it is byte-identical on x86-64 and
 * wasm32 (the discipline doc 39 established for float, sidestepped here).
 * The position and carry carry across calls (lakesnes lesson, doc 39 §2:
 * chunking it differently on the two sides would be two different mixers);
 * production is a fixed count per frame, so the chunking is identical by
 * construction. */
#define AW_RS_BACKLOG 256u /* input frames the read position lags by */
static uint64_t g_rs_read_q; /* read position, Q16 input-frame indices */
static uint32_t g_rs_carry;  /* Bresenham carry, units of 1/65536 frame */
static uint64_t g_rs_total;  /* input frames ever pulled (the buffer's base) */

static uint8_t *g_hash_buf;   /* the serialization sim_hash folds */
static size_t g_save_size;    /* the serialization's byte count (constant per boot) */
static size_t g_save_bound;   /* g_save_size + slack, what sim_save_bound says */
static uint32_t g_saveload_version;
static uint64_t g_hash_bytes, g_hash_ns;

static int g_sram_size;       /* the cart's save size (0x10000 for this cart) */
static uint16_t g_last_pad;   /* the last word's seat 0, for the --pads trace */

/* session-host.c's three snesrecomp-era externs, satisfied here for the
 * native link only (the wasm module never sees them): RtlGetPadState feeds
 * the host's --pads stderr trace, RtlPlayerCount answers the trace's seat
 * count — this machine has one pad port, so one — and g_ram feeds --idle's
 * WRAM hash. --idle is not a mode these titles run, but the host must LINK;
 * the runtime's EWRAM is file-local (no accessor exists short of another
 * seam), so g_ram stays zeroed and the --idle number is meaningless here,
 * stated rather than papered over. AW_HOST_GLUE is defined by the native
 * build script and by nothing else: the wasm module compiles the same
 * adapter without it. */
#ifdef AW_HOST_GLUE
unsigned char g_ram[0x20000];
uint16_t RtlGetPadState(int slot) { return slot == 0 ? g_last_pad : 0; }
int RtlPlayerCount(void) { return 1; }

/* The seven coverage/diag externs session-host.c's --coverage and --diag call.
 * The gbarecomp engine has no interpreter (it recompiles), so it publishes no
 * interpreter cycle share and keeps none of the post-mortem rings; the no-op
 * definitions answer the link and the truth. Same gate, same reason as the
 * three above: the snesrecomp titles define the real ones through their runner
 * and never compile this adapter. See the header for the whole argument. */
#include "host_glue_stubs.h"
#endif

static int sim_fail(int code, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(g_error, sizeof g_error, fmt, ap);
  va_end(ap);
  return code;
}

const char *sim_last_error(void) { return g_error; }

/* ── input mapping ──────────────────────────────────────────────────────── */

/* The platform's seat-0 word (sim_core.c's trace order: B=0, Y=1, SELECT=2,
 * START=3, UP=4, DOWN=5, LEFT=6, RIGHT=7, A=8, X=9, L=10, R=11) onto the
 * GBA's single 10-bit pad, in the runtime's own order (bit set = pressed;
 * A,B,Select,Start,Right,Left,Up,Down,R,L — display.c's SDL order). SNES Y/X
 * have no GBA counterpart and stay unmapped; AW1 is a single-pad game, so
 * seat 0 is the only seat with a mapping (seats 1..4 are spectators — the
 * relay drops their input at the merge, spec 015 FR-010). display_get_keys
 * applies the active-low inversion at the VBlank latch, as it always has. */
static uint16_t aw_pad_to_gba_keys(uint32_t seat0) {
  uint16_t k = 0;
  if (seat0 & (1u << 0)) k |= 1u << 1;  /* B     -> B      */
  if (seat0 & (1u << 2)) k |= 1u << 2;  /* Select-> Select */
  if (seat0 & (1u << 3)) k |= 1u << 3;  /* Start -> Start  */
  if (seat0 & (1u << 4)) k |= 1u << 6;  /* Up    -> Up     */
  if (seat0 & (1u << 5)) k |= 1u << 7;  /* Down  -> Down   */
  if (seat0 & (1u << 6)) k |= 1u << 5;  /* Left  -> Left   */
  if (seat0 & (1u << 7)) k |= 1u << 4;  /* Right -> Right  */
  if (seat0 & (1u << 8)) k |= 1u << 0;  /* A     -> A      */
  if (seat0 & (1u << 10)) k |= 1u << 9; /* L     -> L      */
  if (seat0 & (1u << 11)) k |= 1u << 8; /* R     -> R      */
  return k;
}

/* ── SHA-256 (FIPS 180-4) ─────────────────────────────────────────────────
 * The build key names the ROM's digest (<title>/abi3/<first 16 hex of the
 * sha256>/<identity>), and the gbarecomp tree carries no hash of its own —
 * topgear's engine verifies the image and hands its sha256 to the adapter;
 * this engine does not, so the adapter hashes the image it was handed. The
 * algorithm is the public-domain reference shape; the code is the
 * platform's own. The digest the adapter announces is the digest the bytes
 * it booted have — build-aw.sh verifies the ROM against the pins before
 * translation, and the server refuses a key no catalogue row names. */

#define SHA_ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
#define SHA_CH(x, y, z) (((x) & (y)) ^ (~(x) & (z)))
#define SHA_MAJ(x, y, z) (((x) & (y)) ^ ((x) & (z)) ^ ((y) & (z)))
#define SHA_EP0(x) (SHA_ROTR(x, 2) ^ SHA_ROTR(x, 13) ^ SHA_ROTR(x, 22))
#define SHA_EP1(x) (SHA_ROTR(x, 6) ^ SHA_ROTR(x, 11) ^ SHA_ROTR(x, 25))
#define SHA_SIG0(x) (SHA_ROTR(x, 7) ^ SHA_ROTR(x, 18) ^ ((x) >> 3))
#define SHA_SIG1(x) (SHA_ROTR(x, 17) ^ SHA_ROTR(x, 19) ^ ((x) >> 10))

typedef struct {
  uint32_t state[8];
  uint64_t bitlen;
  uint32_t datalen;
  uint8_t data[64];
} sha256_ctx;

static const uint32_t sha256_k[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static void sha256_transform(sha256_ctx *ctx, const uint8_t data[]) {
  uint32_t m[64], a, b, c, d, e, f, g, h;
  int i;
  for (i = 0; i < 16; i++)
    m[i] = ((uint32_t)data[i * 4] << 24) | ((uint32_t)data[i * 4 + 1] << 16) |
           ((uint32_t)data[i * 4 + 2] << 8) | (uint32_t)data[i * 4 + 3];
  for (i = 16; i < 64; i++)
    m[i] = SHA_SIG1(m[i - 2]) + m[i - 7] + SHA_SIG0(m[i - 15]) + m[i - 16];
  a = ctx->state[0]; b = ctx->state[1]; c = ctx->state[2]; d = ctx->state[3];
  e = ctx->state[4]; f = ctx->state[5]; g = ctx->state[6]; h = ctx->state[7];
  for (i = 0; i < 64; i++) {
    uint32_t t1 = h + SHA_EP1(e) + SHA_CH(e, f, g) + sha256_k[i] + m[i];
    uint32_t t2 = SHA_EP0(a) + SHA_MAJ(a, b, c);
    h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
  }
  ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
  ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(sha256_ctx *ctx) {
  ctx->bitlen = 0;
  ctx->datalen = 0;
  ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
  ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
  ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
  ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

static void sha256_update(sha256_ctx *ctx, const uint8_t *data, size_t len) {
  for (size_t i = 0; i < len; i++) {
    ctx->data[ctx->datalen++] = data[i];
    if (ctx->datalen == 64) {
      sha256_transform(ctx, ctx->data);
      ctx->bitlen += 512;
      ctx->datalen = 0;
    }
  }
}

static void sha256_final(sha256_ctx *ctx, uint8_t hash[32]) {
  uint32_t i = ctx->datalen;
  if (ctx->datalen < 56) {
    ctx->data[i++] = 0x80;
    while (i < 56) ctx->data[i++] = 0x00;
  } else {
    ctx->data[i++] = 0x80;
    while (i < 64) ctx->data[i++] = 0x00;
    sha256_transform(ctx, ctx->data);
    memset(ctx->data, 0, 56);
  }
  ctx->bitlen += (uint64_t)ctx->datalen * 8;
  for (i = 0; i < 8; i++) ctx->data[63 - i] = (uint8_t)(ctx->bitlen >> (8 * i));
  sha256_transform(ctx, ctx->data);
  for (i = 0; i < 4; i++)
    for (int j = 0; j < 8; j++)
      hash[i + 4 * j] = (uint8_t)(ctx->state[j] >> (8 * (3 - i)));
}

static void sha256_hex(const uint8_t *data, size_t len, char out[65]) {
  static const char hex[] = "0123456789abcdef";
  sha256_ctx ctx;
  uint8_t hash[32];
  sha256_init(&ctx);
  sha256_update(&ctx, data, len);
  sha256_final(&ctx, hash);
  for (int i = 0; i < 32; i++) {
    out[i * 2] = hex[hash[i] >> 4];
    out[i * 2 + 1] = hex[hash[i] & 15];
  }
  out[64] = '\0';
}

/* ── audio: production and drain ───────────────────────────────────────────
 * The same ownership rule sim_core.c states: the core produces a FIXED
 * amount per frame inside sim_frame, a bounded queue absorbs whatever the
 * host has not drained (drop-oldest), and sim_audio only pops. A host that
 * drains at a different rate, or not at all, changes what is heard and never
 * what is hashed. The production is the runtime's APU output (seam A,
 * gbarecomp-apu.patch): int16 stereo at 32768 Hz, pulled once per frame
 * while the guest is parked, resampled to g_audio_rate by an exact-rational
 * integer interpolator, and enqueued as exactly g_samples_per_frame frames —
 * the same fixed count the silence era queued, so the ring's behaviour (and
 * the hash contract's blindness to it) is unchanged; only the contents are
 * now sound. */

/* The APU seams are declared in gbarecomp_seams.h (included above); the
 * contract, for orientation:
 *   seam A — production pull: gba_apu_copy_out copies up to `cap` frames of
 *     the runtime's produced audio out (interleaved stereo int16, 32768 Hz),
 *     CONSUMES on copy, and returns the frames copied (0 when empty — e.g.
 *     frozen under GBA_VALIDATE; that is not an error, the shortfall
 *     zero-fills).
 *   seam C — reset/drop: gba_apu_ring_reset resets the runtime output ring's
 *     cursors on restore; guest-visible APU state is untouched (it rides the
 *     snapshot). */

/* Drop-oldest enqueue: the ring never grows past AW_AUDIO_RING frames; what
 * does not fit drops the OLDEST frames. The oldest frames sit at the READ
 * cursor, so an overflow advances g_audio_tail (discarding them) — never the
 * write cursor, which is where the incoming frames land. */
static void aw_audio_enqueue(int frames) {
  uint32_t room = AW_AUDIO_RING - g_audio_queued;
  if ((uint32_t)frames > room) {
    const uint32_t drop = (uint32_t)frames - room;
    g_audio_tail = (g_audio_tail + drop) % AW_AUDIO_RING;
    g_audio_queued -= drop;
  }
  uint32_t first = (uint32_t)frames;
  if (g_audio_head + first > AW_AUDIO_RING) first = AW_AUDIO_RING - g_audio_head;
  memcpy(&g_audio_ring[g_audio_head * 2], g_audio_scratch,
         (size_t)first * 2 * sizeof(int16_t));
  if (frames > first) {
    memcpy(g_audio_ring, &g_audio_scratch[first * 2],
           (size_t)((uint32_t)frames - first) * 2 * sizeof(int16_t));
  }
  g_audio_head = (g_audio_head + (uint32_t)frames) % AW_AUDIO_RING;
  g_audio_queued += (uint32_t)frames;
}

/* One frame of production: pull the runtime's 32768-Hz output into
 * g_audio_in, then convert it to exactly g_samples_per_frame frames of
 * g_audio_rate into g_audio_scratch — the fixed production the ownership
 * rule demands, contents now sound instead of silence.
 *
 * The converter is pull-driven (see the resampler state comment): the read
 * position chases a target that lags the pull total by AW_RS_BACKLOG, and
 * each frame's delta is spread over the fixed output count with a Q16
 * Bresenham carry, so the position advances by exactly the frames that
 * arrived — pitch-exact for whatever rate the runtime's APU actually
 * produces, starvation-free (the backlog is the margin), integer-only (byte
 * parity across x86-64/emcc), and history-carrying across calls (lakesnes
 * lesson, doc 39 §2). When the runtime produces nothing — boot, or the
 * GBA_VALIDATE freeze the sibling's apu.c implements — the pull is 0, the
 * position holds, and the shortfall zero-fills: exactly the silence the
 * pre-APU adapter produced, and what the seam contract expects (copy_out
 * returning 0 is not an error). */
static void aw_audio_produce(void) {
  /* Seam A: pull whatever the runtime has produced, up to the buffer. */
  const uint32_t room = AW_AUDIO_IN_CAP - g_audio_in_len;
  const uint32_t got =
      room ? gba_apu_copy_out(g_audio_in + g_audio_in_len * 2, room) : 0;
  g_audio_in_len += got;
  g_rs_total += got;

  /* Target read position: the pull total minus the backlog, in Q16 input
   * frames. Before AW_RS_BACKLOG frames have ever arrived the target is 0
   * (the position simply waits for input). */
  const uint64_t target =
      (g_rs_total > AW_RS_BACKLOG ? g_rs_total - AW_RS_BACKLOG : 0) << 16;
  /* The position lands exactly on the target every frame and the target
   * never goes back, so delta is non-negative by construction; the clamp
   * is belt-and-braces against a future edit breaking that. */
  const uint64_t delta = target > g_rs_read_q ? target - g_rs_read_q : 0;

  const uint64_t buf0 = g_rs_total - g_audio_in_len; /* buffer base, absolute */
  uint64_t read_q = g_rs_read_q;
  uint32_t carry = g_rs_carry;

  if (delta == 0) {
    /* No new input this frame (boot before the first samples, or the
     * GBA_VALIDATE freeze the sibling's apu.c implements): zero-fill the
     * frame — exactly the silence the pre-APU adapter produced — and leave
     * the position, carry and buffer untouched so interpolation resumes
     * seamlessly when production does. copy_out returning 0 is the seam
     * contract's "nothing yet", not an error. */
    memset(g_audio_scratch, 0, (size_t)g_samples_per_frame * 2 * sizeof(int16_t));
    aw_audio_enqueue(g_samples_per_frame);
    return;
  }
  for (int k = 0; k < g_samples_per_frame; k++) {
    /* Spread the frame's delta over the outputs, one Q16 step at a time:
     * the carry keeps the sum exact, so after the loop the position has
     * advanced by precisely `delta`. */
    const uint64_t acc = carry + delta;
    const uint64_t step = acc / (uint64_t)g_samples_per_frame;
    carry = (uint32_t)(acc - step * (uint64_t)g_samples_per_frame);
    read_q += step;

    /* Linear interpolation at the read position: anchor frame plus the
     * Q16 fraction toward the next. */
    const uint64_t anchor = read_q >> 16;
    const uint32_t frac = (uint32_t)(read_q & 0xFFFFu);
    const uint64_t idx = anchor - buf0; /* buffer-relative anchor */
    const int16_t *a = NULL;
    const int16_t *b = NULL;
    if (idx < g_audio_in_len) a = &g_audio_in[idx * 2];
    if (idx + 1 < g_audio_in_len) b = &g_audio_in[(idx + 1) * 2];
    int16_t o0 = 0, o1 = 0;
    if (a != NULL && b != NULL) {
      /* a + (b-a)*frac/65536, rounded. |b-a| <= 65535 and frac < 65536,
       * so the product fits in uint64 with room to spare. */
      o0 = (int16_t)(a[0] +
                     (int32_t)(((int64_t)(b[0] - a[0]) * (int64_t)frac + 32768)
                               >> 16));
      o1 = (int16_t)(a[1] +
                     (int32_t)(((int64_t)(b[1] - a[1]) * (int64_t)frac + 32768)
                               >> 16));
    } else if (a != NULL) {
      o0 = a[0]; /* edge hold: the anchor exists, its neighbour does not */
      o1 = a[1];
    }
    /* Neither: nothing has been produced here yet — silence. */
    g_audio_scratch[k * 2] = o0;
    g_audio_scratch[k * 2 + 1] = o1;
  }
  g_rs_read_q = read_q;
  g_rs_carry = carry;

  /* Drop the frames the read position has passed; keep the backlog (the
   * anchor frame and its neighbour stay for the next interpolation). */
  const uint64_t anchor = g_rs_read_q >> 16;
  if (anchor > buf0) {
    const uint64_t passed = anchor - buf0;
    const uint32_t used =
        passed > g_audio_in_len ? g_audio_in_len : (uint32_t)passed;
    const uint32_t rest = g_audio_in_len - used;
    memmove(g_audio_in, g_audio_in + (size_t)used * 2,
            (size_t)rest * 2 * sizeof(int16_t));
    g_audio_in_len = rest;
  }

  aw_audio_enqueue(g_samples_per_frame);
}

/* Restore rewind: drop the adapter's presentation state — the output ring,
 * the pull buffer and the resampler's carried history. The guest-visible
 * APU state is restored from the snapshot by the runtime (seam B: no adapter
 * seam — it rides gba_snapshot_load); the runtime's own output ring is
 * dropped through seam C. sim_core.c keeps the same rule ("loading it
 * ignores the ring"), and the frame handshake is undisturbed. */
static void aw_audio_reset(void) {
  g_audio_head = 0;
  g_audio_tail = 0;
  g_audio_queued = 0;
  g_audio_in_len = 0;
  g_rs_read_q = 0;
  g_rs_carry = 0;
  g_rs_total = 0;
  gba_apu_ring_reset();
}

/* ── the machine's thread (native) / the machine's fiber (browser) ──────── */

#ifndef __EMSCRIPTEN__
/* The frame-boundary gate (guest thread): the runtime's display_pace hook,
 * called once per VBlank, after the frame is composed and KEYINPUT latched.
 * Park here until the host's next sim_frame releases this gate; the composed
 * field is stable while parked, which is what lets the host copy it (and
 * hash the machine) with the guest provably not running. */
static void aw_pace_gate(void) {
  pthread_mutex_lock(&g_sync);
  g_frames_done++;
  pthread_cond_broadcast(&g_frame_done);
  while (g_frames_go < g_frames_done && !g_guest_dead)
    pthread_cond_wait(&g_frame_go, &g_sync);
  pthread_mutex_unlock(&g_sync);
}

static void *aw_guest_main(void *arg) {
  (void)arg;
  /* Start gate: the machine runs no frame until the host's first sim_frame
   * asks for one. Without this the first frame would race thread startup —
   * the host's first call could find the guest already past the first VBlank
   * or not yet there — and the first published hash would depend on the
   * scheduler. Held on the same mutex/condvar as the frame gates. */
  pthread_mutex_lock(&g_sync);
  while (g_start_go < 1 && !g_guest_dead)
    pthread_cond_wait(&g_frame_go, &g_sync);
  pthread_mutex_unlock(&g_sync);

  /* SoftReset-aware: gba_run loops the entry with setjmp, so a game restart
   * stays on this thread and the gate keeps working. It returns only if the
   * game's main loop does — never expected; the flag turns a hang into a
   * refusal instead. */
  gba_run(game_entry);
  g_guest_dead = 1;
  pthread_mutex_lock(&g_sync);
  pthread_cond_broadcast(&g_frame_done);
  pthread_cond_broadcast(&g_frame_go);
  pthread_mutex_unlock(&g_sync);
  return NULL;
}
#else
/* The frame-boundary yield (guest fiber): the runtime's display_pace hook,
 * called once per VBlank, after the frame is composed and KEYINPUT latched.
 * Swap back to the host thread, which is parked inside sim_frame's
 * emscripten_fiber_swap; the composed field is stable while the fiber is
 * suspended, which is what lets the host copy it (and hash the machine) with
 * the machine provably not running. The next sim_frame swaps this fiber back
 * in and execution resumes here — the swap returns, display_pace returns, and
 * the scanline scheduler runs the following frame. */
static void aw_pace_fiber(void) {
  emscripten_fiber_swap(&g_guest_fiber, &g_host_fiber);
}

/* The guest fiber's entry: run the machine. gba_run never returns (the game's
 * main loop is infinite); should it ever, the flag turns the host's next wait
 * into a refusal instead of a hang, exactly as the thread path does. */
static void aw_guest_fiber(void *arg) {
  (void)arg;
  gba_run(game_entry);
  g_guest_dead = 1;
}
#endif

/* ── boot ───────────────────────────────────────────────────────────────── */

int sim_init(const uint8_t *rom, size_t len, int audio_rate) {
  if (rom == NULL || len == 0) return sim_fail(SIM_ERR_ARG, "no ROM image");
  if (g_booted)
    return sim_fail(SIM_ERR_STATE, "already booted; start a new process or module");
  if (len > (size_t)0xFFFFFFFFu)
    return sim_fail(SIM_ERR_ARG, "ROM image too large for the runtime (%zu bytes)", len);

  g_error[0] = '\0';

  /* Headless is the display layer's mode, and the runtime's init (below)
   * calls display_init, which refuses a windowless (GBA_NO_SDL) build
   * without it. The public flag parser is the door — the generated game's
   * desktop main uses the same one — and --headless sets nothing else; the
   * returned ROM path is ignored, since seam 1 loads the image. This runs
   * BEFORE gba_init_bytes: display_init reads the flag set here, and a
   * windowless build that has not been told it is headless exits at once. */
  {
    char *argv[2];
    argv[0] = (char *)"session-host." AW_TITLE_CORE;
    argv[1] = (char *)"--headless";
    display_parse_args(2, argv);
  }

  /* Seam 1: the image goes in as bytes, not a path. The runtime copies it
   * into its own buffer; no save path is derived, so nothing touches the
   * filesystem for saves — the relay owns persistence (sim_sram below). */
  gba_init_bytes(rom, (uint32_t)len);

  /* Seam 3: compose every frame. Headless upstream composes only the frames
   * a run keeps (record/screenshot); sim_pixels must answer every frame. */
  display_force_render();

  /* The frame boundary: the runtime's pace hook, once per VBlank after the
   * frame is composed — the clock the machine is gated on (the guest thread
   * on native, the guest fiber in the browser). */
#ifndef __EMSCRIPTEN__
  display_set_pace_hook(aw_pace_gate);
#else
  display_set_pace_hook(aw_pace_fiber);
#endif

  /* The build key: <title>/abi<AW_SIM_ABI>/<first 16 hex of the ROM sha256>/<identity>.
   * Both title-bearing segments are parameterized (AW_TITLE_CORE, default
   * "aw1": aw1's build is byte-identical; build-aw2.sh passes the sequel's
   * two defines) — the relay's invariant is gameId == TITLE_CORE == the key's
   * first segment, so a shared adapter must take the title from its build,
   * never from a literal. The digest segment is the image actually booted —
   * the build scripts verify the ROM against the pins before translation,
   * and the server refuses a key no catalogue row names, so a mispaired image
   * fails there, not here. */
  sha256_hex(rom, len, g_rom_sha256);
  sim_kit_build_key(g_build_key, sizeof g_build_key, AW_TITLE_CORE, AW_SIM_ABI,
                    g_rom_sha256, AW_STATE_IDENTITY);

  /* Audio: the fixed production per frame. 48000 / 59.737 ≈ 804. The ring,
   * the pull buffer and the resampler's carried position all start clean
   * (the statics are zero, but state this explicitly so a re-init path can
   * never inherit a previous machine's audio). */
  g_audio_rate = audio_rate > 0 ? audio_rate : 48000;
  g_samples_per_frame =
      (int)(g_audio_rate / (GBA_CPU_CLOCK_HZ / (double)GBA_CYCLES_PER_FRAME) + 0.5);
  aw_audio_reset();

  /* Measure the snapshot once: the serialization is a fixed byte count for
   * this cart (MachineState + backup_size + format word). The bound carries
   * slack so a caller sizing a buffer from sim_save_bound() is never
   * refused; the serializer itself writes exactly g_save_size bytes. */
  g_save_size = gba_snapshot_size();
  if (g_save_size == 0) {
    gba_shutdown();
    return sim_fail(SIM_ERR_BOOT, "the runtime could not size its snapshot");
  }
  g_save_bound = g_save_size + 4096;
  g_hash_buf = malloc(g_save_bound);
  if (g_hash_buf == NULL) return sim_fail(SIM_ERR_BOOT, "out of memory for the hash buffer");

  /* Read the format the runtime stamps rather than restating it:
   * sim_saveload_version must answer with what the snapshots are written
   * in, and the build key's identity must name the same format. */
  if (gba_snapshot_save(g_hash_buf, (uint32_t)g_save_bound) != (uint32_t)g_save_size) {
    free(g_hash_buf);
    gba_shutdown();
    return sim_fail(SIM_ERR_BOOT, "the snapshot serializer refused its own buffer");
  }
  g_saveload_version = (uint32_t)g_hash_buf[g_save_size - 4] |
                       ((uint32_t)g_hash_buf[g_save_size - 3] << 8) |
                       ((uint32_t)g_hash_buf[g_save_size - 2] << 16) |
                       ((uint32_t)g_hash_buf[g_save_size - 1] << 24);

  /* SRAM: the cart's real save size — 0x10000 (64 KiB FLASH_V) for this
   * image, measured from the machine, never a constant here. */
  g_sram_size = (int)gba_backup_size();

  g_hash_bytes = 0;
  g_hash_ns = 0;
  g_last_pad = 0;
#ifndef __EMSCRIPTEN__
  g_start_go = 0;
  g_frames_done = 0;
  g_frames_go = 0;
  g_frames_requested = 0;
#endif
  g_guest_dead = 0;

#ifndef __EMSCRIPTEN__
  /* The machine's thread: the recompiled game runs as native C that never
   * returns, so it runs here and the host meets it at the frame boundary. */
  if (pthread_create(&g_guest, NULL, aw_guest_main, NULL) != 0) {
    free(g_hash_buf);
    gba_shutdown();
    return sim_fail(SIM_ERR_BOOT, "could not start the machine's thread");
  }
#else
  /* The machine's fiber: allocate its C stack and its asyncify stack (sized
   * 1:1 — undersize and the unwind writes past its end with no check), plus
   * the host's own unwind image, then describe both fibers. The guest fiber
   * is deliberately NOT started here: the host's first sim_frame swaps into
   * it, which runs the machine to the first frame boundary — the fiber
   * replaces the thread model's start gate, so the first published hash still
   * cannot depend on the scheduler. */
  g_guest_stack = malloc(AW_FIBER_C_STACK);
  g_guest_astack = malloc(AW_FIBER_ASTACK);
  g_host_astack = malloc(AW_FIBER_MAIN_ASTACK);
  if (g_guest_stack == NULL || g_guest_astack == NULL || g_host_astack == NULL) {
    free(g_hash_buf);
    gba_shutdown();
    return sim_fail(SIM_ERR_BOOT, "out of memory for the machine's fiber");
  }
  emscripten_fiber_init_from_current_context(&g_host_fiber, g_host_astack,
                                             AW_FIBER_MAIN_ASTACK);
  emscripten_fiber_init(&g_guest_fiber, aw_guest_fiber, NULL, g_guest_stack,
                        AW_FIBER_C_STACK, g_guest_astack, AW_FIBER_ASTACK);
#endif

  g_booted = 1;
  return SIM_OK;
}

int sim_boot(const uint8_t *rom, size_t len, int audio_rate) {
  return sim_init(rom, len, audio_rate);
}

/* ── frames ─────────────────────────────────────────────────────────────── */

int sim_frame(uint32_t pad) {
  if (!g_booted) return sim_fail(SIM_ERR_STATE, "sim_frame before a successful boot");

  /* Seat 0 (bits 0..11) is the machine's one pad; the mapping and the
   * VBlank-latched input model are stated in the header. The pad is set
   * before the release, so the guest latches it at the VBlank that closes the
   * frame it is about to run, and the game code of the frame after reads it. */
  const uint32_t seat0 = pad & 0xfffu;
  g_last_pad = (uint16_t)seat0;
  display_set_keys(aw_pad_to_gba_keys(seat0));

#ifndef __EMSCRIPTEN__
  pthread_mutex_lock(&g_sync);
  /* Release the gate the guest is parked on. The first call releases the
   * start gate (the machine has run nothing yet); every later call releases
   * the boundary the guest is parked at (frames_done), which lets it run
   * exactly one frame and park at the next. The guest stays parked across
   * this return — the snapshot sim_hash takes right after must see the
   * machine frozen at a boundary, not mid-frame. */
  if (g_frames_requested == 0) {
    g_start_go = 1;
    pthread_cond_broadcast(&g_frame_go);
  } else {
    g_frames_go = g_frames_done;
    pthread_cond_broadcast(&g_frame_go);
  }
  g_frames_requested++;
  const unsigned want = g_frames_requested;
  /* Wait for the guest to park at the next boundary: frame `want` is done. */
  while (g_frames_done < want && !g_guest_dead)
    pthread_cond_wait(&g_frame_done, &g_sync);
  if (g_guest_dead) {
    pthread_mutex_unlock(&g_sync);
    return sim_fail(SIM_ERR_STATE, "the machine's thread ended at frame %u", want);
  }
  /* The guest is parked at the new boundary and holds nothing: it is inside
   * cond_wait, the mutex is ours, and the handshake orders its writes to the
   * composed field before our copy — so the copy needs no lock of its own. */
  const uint32_t *fb = display_framebuf();
  for (int y = 0; y < AW_OUT_HEIGHT; y++)
    memcpy(g_pixels + (size_t)y * AW_OUT_PITCH,
           fb + (size_t)y * AW_OUT_WIDTH, AW_OUT_PITCH);
  pthread_mutex_unlock(&g_sync);
#else
  /* Run exactly one frame. Swap into the guest fiber, which advances the
   * machine to the next VBlank and swaps back here from the pace hook; the
   * first call starts the fiber (it runs the boot and the first frame), every
   * later call resumes it from the boundary it suspended at. The fiber is
   * suspended across the swap's return, so the machine is frozen at the
   * boundary exactly as the parked thread is on the native path, and the
   * snapshot sim_hash takes right after sees the same bytes. */
  emscripten_fiber_swap(&g_host_fiber, &g_guest_fiber);
  if (g_guest_dead)
    return sim_fail(SIM_ERR_STATE, "the machine's fiber ended");
  /* Single-threaded: the guest is suspended and holds nothing, so the copy of
   * the composed field needs no lock of its own. */
  const uint32_t *fb = display_framebuf();
  for (int y = 0; y < AW_OUT_HEIGHT; y++)
    memcpy(g_pixels + (size_t)y * AW_OUT_PITCH,
           fb + (size_t)y * AW_OUT_WIDTH, AW_OUT_PITCH);
#endif

  /* One fixed production per frame: pull the runtime's APU output, convert
   * it to g_audio_rate, enqueue exactly g_samples_per_frame frames. The
   * guest is parked at the boundary here (both paths above), so the pull
   * needs no lock, and the ring's ownership rule is unchanged — what moved
   * is the contents: sound instead of silence. */
  aw_audio_produce();
  return SIM_OK;
}

/* ── seats past the first: the machine has one pad port ───────────────────
 * The ABI symbol must exist in BOTH cores — session-host.c calls sim_set_pad
 * for every seat-extension row it reads — but the GBA has one controller
 * port and this adapter maps exactly one pad. A seat-extension wire for this
 * title is a configuration error, and the refusal that fails loudly is the
 * point: dropping it quietly is how desyncs are born. */
int sim_set_pad(int slot, uint16_t buttons) {
  (void)buttons;
  return sim_fail(SIM_ERR_ARG, "the gbarecomp engine has one pad port; seat %d does not exist",
                  slot);
}

int sim_player_count(void) { return 1; }

const uint8_t *sim_pixels(void) { return g_pixels; }
int sim_width(void) { return AW_OUT_WIDTH; }
int sim_height(void) { return AW_OUT_HEIGHT; }
int sim_pitch(void) { return AW_OUT_PITCH; }

int sim_audio(int16_t *out, int frames) {
  if (!g_booted || out == NULL || frames <= 0) return 0;
  int n = (int)((uint32_t)frames < g_audio_queued ? (uint32_t)frames : g_audio_queued);
  /* Pop-only drain of real samples: copy the queued frames out of the ring
   * (wrapping at the end) starting at the READ cursor g_audio_tail, then
   * advance it. The drain rate can change what is heard and never what is
   * hashed — the ring is presentation state. */
  uint32_t first = (uint32_t)n;
  if (g_audio_tail + first > AW_AUDIO_RING) first = AW_AUDIO_RING - g_audio_tail;
  memcpy(out, &g_audio_ring[g_audio_tail * 2], (size_t)first * 2 * sizeof(int16_t));
  if ((uint32_t)n > first) {
    memcpy(&out[first * 2], g_audio_ring,
           (size_t)((uint32_t)n - first) * 2 * sizeof(int16_t));
  }
  g_audio_tail = (g_audio_tail + (uint32_t)n) % AW_AUDIO_RING;
  g_audio_queued -= (uint32_t)n;
  return n;
}

/* ── audio-silence diagnostic (additive observation) ───────────────────────
 * A side-light snapshot of the APU's sound-DMA refill state for the client's
 * [audio-diag]: why would the FIFO be starved? Reads the APU refill queries and
 * the sound DMA's control registers. Observation only — the client calls it at
 * most every few seconds from the pump path; the bus reads charge a handful of
 * cycles, exactly as any guest I/O read would. Never gates control flow.
 * Layout (int32 out[12]):
 *   [0] fifoA level  [1] fifoB level
 *   [2] fifoA dma_source channel (0 = none)  [3] fifoB dma_source channel
 *   [4] DMA CNT_H of fifoA's channel (0 if source not 1..3)
 *   [5] DMA CNT_H of fifoB's channel
 *   [6] SOUNDCNT_X (bit7 = master enable)  [7] SOUNDCNT_H
 *   [8] timer0 CNT_H (audio consumption timer)  [9] timer0 counter (CNT_L)
 *   [10] fifoA tracks timer0?  [11] fifoB tracks timer0?
 */
int sim_audio_diag(int32_t *out) {
  if (!g_booted || out == NULL) return 0;
  const uint32_t fa = apu_fifo_level(0);
  const uint32_t fb = apu_fifo_level(1);
  const uint32_t sa = apu_fifo_dma_source(0);
  const uint32_t sb = apu_fifo_dma_source(1);
  const uint32_t ha = (sa >= 1 && sa <= 3) ? bus_read16(0x40000B0u + sa * 12u + 10u) : 0u;
  const uint32_t hb = (sb >= 1 && sb <= 3) ? bus_read16(0x40000B0u + sb * 12u + 10u) : 0u;
  out[0]  = (int32_t)fa;
  out[1]  = (int32_t)fb;
  out[2]  = (int32_t)sa;
  out[3]  = (int32_t)sb;
  out[4]  = (int32_t)ha;
  out[5]  = (int32_t)hb;
  out[6]  = (int32_t)bus_read16(0x4000084u); /* SOUNDCNT_X */
  out[7]  = (int32_t)bus_read16(0x4000082u); /* SOUNDCNT_H */
  out[8]  = (int32_t)bus_read16(0x4000102u); /* timer0 CNT_H */
  out[9]  = (int32_t)bus_read16(0x4000100u); /* timer0 CNT_L (counter) */
  out[10] = (int32_t)apu_fifo_tracks_timer(0, 0);
  out[11] = (int32_t)apu_fifo_tracks_timer(1, 0);
  return 12;
}

/* ── determinism ────────────────────────────────────────────────────────── */

uint64_t sim_hash(void) {
  if (!g_booted) {
    sim_fail(SIM_ERR_STATE, "sim_hash before a successful boot");
    return 0;
  }
  const uint64_t t0 = sim_now_ns();

  /* The serialization the runtime's own snapshot uses — MachineState + SRAM
   * + format word, every field an integer or byte array, the format word
   * riding inside the hashed bytes the way the LSSF header does for topgear.
   * SRAM is in it because it is guest state (FR-008): different save bytes,
   * different machine, different hash. There is no double to fold — the
   * runtime's state is integers and arrays — so nothing is normalized here;
   * the bytes are the machine. */
  const uint32_t n = gba_snapshot_save(g_hash_buf, (uint32_t)g_save_bound);
  if (n != (uint32_t)g_save_size) {
    /* The serializer's output moved under a fixed measurement: the format
     * changed with the pin, and a hash that silently covered a different
     * byte count than the bound claims is worse than a refusal. */
    sim_fail(SIM_ERR_STATE, "snapshot size drifted (%u bytes, measured %zu)", n,
             g_save_size);
    return 0;
  }

  const uint64_t t1 = sim_now_ns();
  g_hash_bytes = n;
  g_hash_ns = t1 - t0;
  return xxh64(g_hash_buf, n, 0);
}

void sim_hash_cost(uint64_t *bytes, uint64_t *ns) {
  if (bytes) *bytes = g_hash_bytes;
  if (ns) *ns = g_hash_ns;
}

size_t sim_save_bound(void) { return g_booted ? g_save_bound : 0; }

size_t sim_save(uint8_t *out, size_t cap) {
  if (!g_booted || out == NULL || cap == 0) return 0;
  /* The serializer writes exactly the measured size and takes a capacity:
   * refuse before the call rather than overflow a short buffer after it. */
  if (cap < g_save_size) return 0;
  const uint32_t n = gba_snapshot_save(out, (uint32_t)cap);
  return n == (uint32_t)g_save_size ? (size_t)n : 0;
}

int sim_load(const uint8_t *in, size_t len) {
  if (!g_booted) return sim_fail(SIM_ERR_STATE, "sim_load before a successful boot");
  if (in == NULL || len == 0) return sim_fail(SIM_ERR_ARG, "empty snapshot");
  if (len > (size_t)0xFFFFFFFFu)
    return sim_fail(SIM_ERR_ARG, "snapshot too large (%zu bytes)", len);
  /* The runtime validates the blob itself: exact length and the format word
   * — a wrong-length, foreign or stale snapshot is refused here, and the
   * machine keeps its state. The SRAM bytes ride inside (FR-008), so a
   * restored machine carries its save too. */
  if (!gba_snapshot_load(in, (uint32_t)len))
    return sim_fail(SIM_ERR_STATE, "snapshot rejected (%zu bytes)", len);
  /* A restore rewinds the machine, not the speaker: audio queued for ticks
   * that are about to be re-run is dropped — the same rule sim_core.c keeps.
   * The guest-visible APU state was just restored from the snapshot above
   * (it rides the serialization; seam B); the adapter's presentation state
   * (output ring, pull buffer, resampler position) and the runtime's output
   * ring (seam C) are dropped. The machine's thread is parked at the
   * boundary and resumes from the restored state on the next sim_frame; the
   * frame handshake (adapter counters, not the runtime's frame_count) is
   * undisturbed by a restore. */
  aw_audio_reset();
  return SIM_OK;
}

/* ── battery save ───────────────────────────────────────────────────────── */

int sim_sram_size(void) {
  /* The cart's real save: 0x10000 (64 KiB FLASH_V) for this image — the
   * runtime's own backup_size, measured at boot, never a constant here. The
   * relay handles the length; nothing invents persistence. */
  return g_booted ? g_sram_size : 0;
}

int sim_sram(uint8_t *out, size_t cap) {
  const int n = sim_sram_size();
  /* A short buffer is the caller's sizing bug, and a partially written blob
   * would look like a save: refuse instead of truncating. The seam copies
   * backup_size bytes or nothing. */
  if (out == NULL || n <= 0 || cap < (size_t)n) return 0;
  return (int)gba_sram_copy_out(out, (uint32_t)n);
}

int sim_load_sram(const uint8_t *in, size_t len) {
  const int n = sim_sram_size();
  if (n <= 0) {
    if (!g_booted)
      return sim_fail(SIM_ERR_ARG, "sim_load_sram before a successful boot");
    return sim_fail(SIM_ERR_ARG, "sim_load_sram on a cart with no battery RAM");
  }
  if (in == NULL) return sim_fail(SIM_ERR_ARG, "sim_load_sram with a null blob");
  /* Copy nothing unless the length matches: half a save is not a save, and
   * a longer one is another cart's, so the machine keeps its current bytes.
   * The seam re-checks the size anyway; this is the ABI's promise. */
  if (len != (size_t)n)
    return sim_fail(SIM_ERR_ARG, "sram is %d bytes, got %zu", n, len);
  if (!gba_sram_copy_in(in, (uint32_t)len))
    return sim_fail(SIM_ERR_STATE, "sram load rejected (%zu bytes)", len);
  return SIM_OK;
}

/* ── identity ───────────────────────────────────────────────────────────── */

const char *sim_build_key(void) { return g_build_key; }
int sim_abi_version(void) { return AW_SIM_ABI; }

/* The snapshot format version this build's snapshots carry: read from the
 * format word the runtime stamps (the last four bytes of the serialization
 * sim_init measured), not restated here — so this answer and the bytes on
 * the wire cannot disagree. 0 before boot: there is no snapshot yet. */
uint32_t sim_saveload_version(void) { return g_booted ? g_saveload_version : 0; }

double sim_frame_rate(void) {
  /* The runtime's VBlank rate: the GBA's 16.78 MHz clock over 228 scanlines
   * x 1232 cycles. This is what the client's audio pacing derives from, and
   * the rate the spike measured the machine's frame machine at (~59.7 Hz). */
  return GBA_CPU_CLOCK_HZ / (double)GBA_CYCLES_PER_FRAME;
}

uint32_t sim_trace_pad(int frame) {
  /* Eight released rows, then one button held for eight, walking a fixed
   * sequence: the guest sees real edges and real holds without a trace file.
   * Byte-for-byte the sequence sim_core.c and topgear_core.c define and
   * tools/smoke-wasm.mjs mirrors — the trace gate compares the two engines'
   * hashes frame by frame, and this word is part of that contract. Plain
   * integer arithmetic so the mirror reproduces it exactly. */
  static const uint32_t kSeq[6] = {TRACE_PAD_UP, TRACE_PAD_RIGHT, TRACE_PAD_A,
                                   TRACE_PAD_B,   TRACE_PAD_X,    TRACE_PAD_START};
  if (frame < 8) return 0;
  if ((frame % 16) < 8) return 0;
  return kSeq[(uint32_t)(frame / 16) % 6u];
}

/* ── wasm helpers ───────────────────────────────────────────────────────── */

void *sim_alloc(size_t n) { return malloc(n); }
void sim_free(void *p) { free(p); }
