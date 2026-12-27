/* native/session-host — the authoritative headless session, driven over stdio.
 *
 * One machine, one input row per guest frame, one hash row out. Nothing here
 * decides what a frame is: that is platform/core/sim_core.c, the same code the
 * browser runs. This file only moves bytes between stdin/stdout and that core.
 * Pacing is the relay's: input rows are the clock, the host never sleeps
 * against a wall clock of its own ("the frame boundary is the beam's vblank
 * edge, never a host timer"). sim_frame_rate() reports the guest's nominal rate
 * and the hello frame carries it to the relay.
 *
 * ── wire format (integers little-endian, no padding) ──────────────────────
 *
 *   frame   : u32 len | payload            len counts the payload bytes
 *   payload : u8 type | body               so len >= 1 always
 *
 * 1 hello         in: char build_key[] NUL        out: build_key NUL | u32 micro_fps
 *                                                             (or type 6 + reason on mismatch)
 * 2 input         in: u32 tick | u32 pad          out: 3
 *                  body 8, or 14 when the session's title runs more than two
 *                  live seats: three little-endian u16s follow — seats 2, 3,
 *                  4, raw 12-bit pads — applied through sim_set_pad (the
 *                  runtime's RtlSetPadState door) before the frame, in
 *                  ascending slot order. A body the host cannot honour (9..13
 *                  bytes, or a seat the core refuses) is a protocol
 *                  violation: the host fails loudly rather than dropping it.
 * 3 client_hash   in: u32 tick | u64 hash         out: u32 tick | u64 our hash | u8 match
 *                                                  plus a 4 snapshot when match == 0
 * 4 snapshot      in: u32 tick (0xffffffff = live) out: u32 tick | u32 len | bytes
 *                                                  (len 0: that tick is not retained)
 * 5 load          in: u32 len | bytes             out: u8 status (0 = ok)
 * 6 quit          in: optional char reason[] NUL   no reply
 * 7 sram          in: (empty)                     out: u32 len | bytes
 * 8 sram_write    in: u32 len | bytes             out: u8 status
 *                  0 = loaded, 1 = refused          refused for a null/short
 *                                                  frame or a len that is not
 *                                                  this cart's SRAM size
 * 9 capture       in: (empty)                     out: u32 tick | u32 w | u32 h
 *                                                    | u32 pitch | w*h*4 RGBA
 *                                                  the current video frame as
 *                                                  the core rasterises it, with
 *                                                  g_last_tick beside it; the
 *                                                  request neither steps a tick
 *                                                  nor hashes
 *
 * Types 7/8 move the battery save (ADR 0010). The blob is guest state, so it
 * changes sim_hash(): the relay writes it from the authoritative host and gives
 * it to every peer before frame 0, and a write of the wrong length is refused
 * rather than truncated, because a partial save is not a save.
 *
 * Type 9 is the frame the server stores next to a save slot so the lobby can
 * show the characters as they stood at save time; the server crops the faces
 * from these RGBA bytes, so the host ships the full field. The reply is a
 * single ~1 MiB buffer written straight out, so it does not travel through
 * the g_out scratch the other replies use.
 *
 * Modes: protocol loop by default; --trace N replays the fixed trace
 * (sim_trace_pad) printing "N HHHHHHHHHHHHHHHH" per frame, the format
 * tools/smoke-wasm.mjs prints, so the two are diffable byte for byte; --boot
 * boots, runs one frame, reports and exits; --pads prints one line per tick
 * (see trace_pads) beside whatever mode is running, which is how the second
 * seat's input became observable at all.
 */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "sim_core.h"

/* ── interp-coverage accessors (runner internals) ─────────────────────────
 * session-host links the whole runner (build-core.sh globs snes/*.c), so the
 * always-on interpretation counters resolve at link time. Declared here rather
 * than included to keep this file's include set at sim_core.h + libc; the
 * definitions mirror snes/interp_bridge.h (InterpExecutionShare) and
 * snes/interp816.c (the per-page maps). The counters are write-only aggregates
 * charged from instruction zero in every configuration, release included, so
 * reading them here changes no behaviour and nothing about determinism. */
typedef struct {
  uint64_t interp_insns, interp_cycles, cpu_cycles, master_cycles;
  int frame;
  double interp_cycle_pct, aot_cycle_pct;
} InterpExecutionShare;
void InterpExecutionShareGet(InterpExecutionShare *out);
uint64_t interp816_page_cycles(unsigned page);
uint64_t interp816_page_insns(unsigned page);
unsigned interp816_page_count(void);
/* ── post-mortem diagnostic dumps (runner internals) ─────────────────────
 * The desktop host's post-mortem emits these; headless session-host never
 * did. --diag writes them at exit. All are always-on aggregates/rings, so
 * reading them changes no behaviour and nothing about determinism. Each
 * function emits one trailing-comma  "key": {...},  section. */
void CpuUnresolvedAbandonDumpJson(FILE *f);
void CpuDispatchLogDumpJson(FILE *f);
void InterpExecutionShareDumpJson(FILE *f);

#define TICK_LIVE 0xffffffffu

static const char *g_rom_path;
static const char *g_sram_in;   /* --sram-in: blob loaded before frame 0 */
static const char *g_sram_out;  /* --sram-out: blob written when the mode returns */
static int g_frames_audio;      /* audio frames pulled after each tick */
static int g_ring;              /* snapshots retained for resync */
static int g_stats;
/* --pads: print each tick's two pads after the frame (see trace_pads). */
static int g_pads;
/* --movie: TAS-replay input source. A text file with one packed pad word
 * per line (8 hex digits, the same packing sim_frame takes: seat 0 in bits
 * 0..11, seat 1 in bits 12..23). When loaded, mode_trace feeds these words
 * instead of sim_trace_pad; frames past the end of the movie get released
 * pads (0). */
static uint32_t *g_movie_pads = NULL;
static size_t g_movie_frames = 0;
/* --audio-dump: hash the audio the trace drains (research doc 39 §7 gate 1).
 * Trace mode only, together with --audio; see dump_audio() and
 * tools/harness/audio-parity.sh. */
static int g_audio_dump;
/* --coverage PATH: write an interp-coverage report at exit — the headline
 * AOT-vs-interpreter cycle share plus the hottest guest pages by interpreted
 * cycles (the burndown worklist). Off by default; the report goes to PATH,
 * never stdout/stderr, so the harness byte-comparison of trace output is
 * unaffected. See dump_interp_coverage(). */
static const char *g_coverage_path;
/* --diag PATH: at exit, write the post-mortem diagnostic sections the desktop
 * host emits but this host never did — the unresolved-abandon promotion
 * worklist (sites + hit counts), the recent dispatch ring (found/mirror), and
 * the interpreter execution share — as one JSON object. The burndown reads the
 * worklist to pick AOT-promotion targets; off by default, written to PATH not
 * stdout/stderr, so trace byte-comparison is unaffected. See dump_diag(). */
static const char *g_diag_path;

/* The bytes sim_audio drained under --audio-dump, in drain order, hashed
 * after the trace (dump_audio) with the same FNV-1a-64 and the same
 * 4096-sample-frame (= 16384-byte) chunking as tools/smoke-wasm.mjs's
 * --audio-dump, so the two dumps compare byte for byte (audio-parity.sh).
 * The buffer is sized exactly in mode_trace; run_tick appends within it. */
static uint8_t *g_dump_buf;
static size_t g_dump_len;
static size_t g_dump_cap;

/* The framework's own pad state and seat count, read after every tick so the
 * trace reports what the machine was handed rather than what the caller
 * sent. Declared in runner/src/common_rtl.h and exported from the framework's
 * common_rtl.c — the same translation unit the host links (topgear's adapter
 * satisfies the same externs) — so nothing here re-declares the framework's
 * storage. RtlPlayerCount is how many seats the machine holds: two with no
 * multitap, five with one tap. */
uint16_t RtlGetPadState(int slot);
int RtlPlayerCount(void);

static uint8_t *g_rom;
static size_t g_rom_len;

/* Rolling snapshot ring, tick-indexed. Each slot also keeps the hash we
 * published for that tick, so a client_hash row is answered for the tick it
 * names rather than the live one. */
typedef struct {
  uint32_t tick;
  uint64_t hash;
  size_t len;
  uint8_t *bytes;
} Snapshot;
static Snapshot *g_ring_slots;
static size_t g_ring_n;

static uint8_t *g_out;          /* response scratch: bound + header */
static size_t g_out_cap;

/* ── ROM ────────────────────────────────────────────────────────────────── */

static int load_rom(void) {
  const char *path = g_rom_path ? g_rom_path : getenv("SNESRECOMP_ROM");
  if (!path || !*path) {
    fprintf(stderr, "session-host: no ROM; pass --rom or set SNESRECOMP_ROM\n");
    return -1;
  }
  FILE *f = fopen(path, "rb");
  if (!f) { fprintf(stderr, "session-host: cannot open %s\n", path); return -1; }
  long n = 0;
  if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) > 0) {
    rewind(f);
    g_rom = malloc((size_t)n);
    if (g_rom && fread(g_rom, 1, (size_t)n, f) == (size_t)n) g_rom_len = (size_t)n;
    else n = 0;
  }
  fclose(f);
  if (!n) { free(g_rom); g_rom = NULL; return -1; }
  return 0;
}

/* ── battery save ───────────────────────────────────────────────────────── */

/* --sram-in: the relay hands the session the blob it stores (ADR 0010), so the
 * host and every peer begin from one machine state. The cart fixes the length,
 * so a file of the wrong size is a configuration error: the process refuses to
 * start rather than quietly begin a new game that hashes differently from the
 * rest of the session. */
static int load_sram(const char *path) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    fprintf(stderr, "session-host: --sram-in: cannot open %s\n", path);
    return -1;
  }
  long size = 0;
  if (fseek(f, 0, SEEK_END) != 0 || (size = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
    fprintf(stderr, "session-host: --sram-in: cannot size %s\n", path);
    fclose(f);
    return -1;
  }
  uint8_t *buf = malloc(size > 0 ? (size_t)size : 1u);
  if (!buf) {
    fprintf(stderr, "session-host: --sram-in: out of memory\n");
    fclose(f);
    return -1;
  }
  const size_t got = fread(buf, 1, (size_t)size, f);
  fclose(f);
  if (got != (size_t)size) {
    fprintf(stderr, "session-host: --sram-in: short read from %s\n", path);
    free(buf);
    return -1;
  }
  /* The refusal is the point: sim_load_sram compares against this cart's size
   * and leaves the (freshly booted, empty) SRAM untouched when it differs. */
  const int rc = sim_load_sram(buf, (size_t)size);
  free(buf);
  if (rc != SIM_OK) {
    fprintf(stderr, "session-host: --sram-in: %s: %s\n", path, sim_last_error());
    return -1;
  }
  return 0;
}

/* --sram-out: the save of record is whatever the authoritative machine holds,
 * so main() dumps it after the mode returns. That covers the EOF path too —
 * the relay going away is exactly when the last progress would otherwise be
 * lost. Temp file + rename in the same directory, so a reader (the relay's 5 s
 * poll, or a harness) can never observe a half-written blob. */
static int save_sram(const char *path) {
  const int n = sim_sram_size();
  if (n <= 0) {
    fprintf(stderr, "session-host: --sram-out: no battery RAM to save\n");
    return -1;
  }
  uint8_t *buf = malloc((size_t)n);
  if (!buf) {
    fprintf(stderr, "session-host: --sram-out: out of memory\n");
    return -1;
  }
  if (sim_sram(buf, (size_t)n) != n) {
    fprintf(stderr, "session-host: --sram-out: sim_sram refused a %d-byte buffer\n", n);
    free(buf);
    return -1;
  }
  const size_t tmp_len = strlen(path) + sizeof ".XXXXXX";
  char *tmp = malloc(tmp_len);
  if (!tmp) {
    fprintf(stderr, "session-host: --sram-out: out of memory\n");
    free(buf);
    return -1;
  }
  snprintf(tmp, tmp_len, "%s.XXXXXX", path);
  const int fd = mkstemp(tmp);
  if (fd < 0) {
    fprintf(stderr, "session-host: --sram-out: cannot create a temp file beside %s\n", path);
    free(tmp);
    free(buf);
    return -1;
  }
  int rc = 0;
  if (fchmod(fd, 0644) != 0) rc = -1;
  size_t off = 0;
  while (rc == 0 && off < (size_t)n) {
    const ssize_t w = write(fd, buf + off, (size_t)n - off);
    if (w <= 0) rc = -1;
    else off += (size_t)w;
  }
  if (close(fd) != 0) rc = -1;
  if (rc == 0 && rename(tmp, path) != 0) rc = -1;
  if (rc != 0) {
    fprintf(stderr, "session-host: --sram-out: cannot write %s\n", path);
    unlink(tmp);
  }
  free(tmp);
  free(buf);
  return rc;
}

/* ── io ─────────────────────────────────────────────────────────────────── */

static int read_exact(FILE *f, uint8_t *p, size_t n) {
  return n && fread(p, 1, n, f) != n;
}

static uint32_t rd_u32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint16_t rd_u16(const uint8_t *p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}
static uint64_t rd_u64(const uint8_t *p) {
  return (uint64_t)rd_u32(p) | ((uint64_t)rd_u32(p + 4) << 32);
}
static void wr_u32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static void wr_u64(uint8_t *p, uint64_t v) {
  wr_u32(p, (uint32_t)v);
  wr_u32(p + 4, (uint32_t)(v >> 32));
}

static void put_frame(FILE *f, const uint8_t *payload, size_t n) {
  uint8_t hdr[4];
  wr_u32(hdr, (uint32_t)n);
  fwrite(hdr, 1, 4, f);
  if (n) fwrite(payload, 1, n, f);
  fflush(f);
}

/* type 1 hello: char build_key[] NUL | u32 micro_fps. */
static size_t hello_payload(uint8_t *out) {
  const size_t keylen = strlen(sim_build_key()) + 1;
  out[0] = 1;
  memcpy(out + 1, sim_build_key(), keylen);
  wr_u32(out + 1 + keylen, (uint32_t)(sim_frame_rate() * 1e6 + 0.5));
  return keylen + 5;
}

/* ── snapshot ring ──────────────────────────────────────────────────────── */

static void ring_init(void) {
  if (g_ring <= 0) return;
  g_ring_slots = calloc((size_t)g_ring, sizeof *g_ring_slots);
  if (!g_ring_slots) { g_ring = 0; return; }
  g_ring_n = (size_t)g_ring;
}

static void ring_put(uint32_t tick, uint64_t hash) {
  if (!g_ring_slots) return;
  Snapshot *s = &g_ring_slots[tick % g_ring_n];
  if (!s->bytes) s->bytes = malloc(sim_save_bound());
  if (!s->bytes) return;
  s->len = sim_save(s->bytes, sim_save_bound());
  s->hash = hash;
  s->tick = s->len ? tick : 0;
}

/* Bytes for `tick`, or NULL when it has been overwritten. */
static const Snapshot *ring_get(uint32_t tick) {
  if (!g_ring_slots) return NULL;
  const Snapshot *s = &g_ring_slots[tick % g_ring_n];
  return (s->len && s->tick == tick) ? s : NULL;
}

/* ── one tick ───────────────────────────────────────────────────────────── */
static int16_t *g_audio;
/* A client_hash row for a tick we no longer retain is answered against this. */
static uint64_t g_last_hash;
static uint32_t g_last_tick;

/* The --pads line for one tick, after the frame ran. Both pads come from the
 * framework's own state, not from the caller's word, so the trace cannot be
 * made to look right by echoing the input back: it reports what the machine
 * holds, which is the only thing the guest sees. `RtlRunFrame` writes the
 * packed word it was given (seat 0 in bits 0..11, seat 1 in 12..23) into the
 * two pads, so the pair it prints is the answer to "did seat 1's buttons
 * arrive as that player's own pad" — the question no instrument in the tree
 * could answer before 2026-12-01, when a second player's input was being
 * mangled into the wrong field and nothing showed it.
 *
 * It goes to stderr, never stdout: stdout is the protocol channel, and one
 * line of text there would be read as a frame. It is on by nothing and turned
 * on by --pads, so the default host output stays byte-for-byte what it was. */
static void trace_pads(uint32_t tick, uint32_t packed) {
  if (!g_pads) return;
  fprintf(stderr, "pads %u p0=%03x p1=%03x packed=%08x", tick,
          (unsigned)RtlGetPadState(0), (unsigned)RtlGetPadState(1), packed);
  /* Every seat the machine holds, not just the two the word carries: a
   * multitap title's seats 2..4 are fed through sim_set_pad, and the proof
   * that a seat's input arrived is the framework holding it here, after the
   * frame. A two-seat machine prints the line it always printed —
   * RtlPlayerCount is 2, so the loop adds nothing and the trace stays
   * byte-identical for it. */
  for (int seat = 2; seat < RtlPlayerCount(); seat++)
    fprintf(stderr, " p%d=%03x", seat, (unsigned)RtlGetPadState(seat));
  fputc('\n', stderr);
}

static uint64_t run_tick(uint32_t tick, uint32_t pad) {
  if (sim_frame(pad) != SIM_OK) {
    fprintf(stderr, "session-host: frame %u: %s\n", tick, sim_last_error());
    exit(1);
  }
  trace_pads(tick, pad);
  if (g_frames_audio > 0) {
    if (!g_audio) g_audio = malloc(sizeof(int16_t) * 2u * (size_t)g_frames_audio);
    if (g_audio) {
      const int w = sim_audio(g_audio, g_frames_audio);
      if (g_audio_dump && w > 0) {
        const size_t nb = (size_t)w * 4u;
        if (g_dump_len + nb > g_dump_cap) {
          fprintf(stderr, "session-host: audio dump overflow at tick %u\n", tick);
          exit(1);
        }
        memcpy(g_dump_buf + g_dump_len, g_audio, nb);
        g_dump_len += nb;
      }
    }
  }
  const uint64_t h = sim_hash();
  ring_put(tick, h);
  g_last_hash = h;
  g_last_tick = tick;
  return h;
}

/* ── modes ──────────────────────────────────────────────────────────────── */

static void report_costs(uint64_t frames, double wall_ms) {
  uint64_t bytes = 0, ns = 0;
  sim_hash_cost(&bytes, &ns);
  fprintf(stderr, "session-host: %llu frames in %.1f ms (%.3f ms/frame), hash %llu B %llu ns (%.3f ms) last\n",
          (unsigned long long)frames, wall_ms, frames ? wall_ms / (double)frames : 0.0,
          (unsigned long long)bytes, (unsigned long long)ns, (double)ns / 1e6);
}

/* --coverage report. The headline is the same InterpExecutionShareGet the
 * debug server's interp_stats and the post-mortem execution_share section use,
 * so a coverage run and a live query cannot disagree. The per-page rows come
 * from interp816.c's always-on 256-byte-page maps and mirror debug_server.c's
 * cmd_interp_profile: top-N by interpreted cycles via bounded insertion (no
 * allocation, deterministic cycles-desc/page-asc order), each row's pct_cpu
 * against the same g_cpu.cycles denominator, so rows read directly as "fixing
 * this page is worth N% of the guest". Written to g_coverage_path, not a
 * stream — default output stays byte-identical. */
static void dump_interp_coverage(const char *path) {
  InterpExecutionShare share;
  InterpExecutionShareGet(&share);
  const unsigned n_pages = interp816_page_count();
  enum { TOP = 256 };
  unsigned best_page[TOP];
  uint64_t best_cyc[TOP];
  int n_best = 0;
  uint64_t interp_total = 0, shown_cycles = 0;
  unsigned pages_touched = 0;
  for (unsigned page = 0; page < n_pages; page++) {
    uint64_t c = interp816_page_cycles(page);
    if (c == 0) continue;
    pages_touched++;
    interp_total += c;
    if (n_best == TOP && c <= best_cyc[TOP - 1]) continue;
    int slot = n_best < TOP ? n_best : TOP - 1;
    while (slot > 0 && best_cyc[slot - 1] < c) {
      best_cyc[slot] = best_cyc[slot - 1];
      best_page[slot] = best_page[slot - 1];
      slot--;
    }
    best_cyc[slot] = c;
    best_page[slot] = page;
    if (n_best < TOP) n_best++;
  }
  FILE *f = fopen(path, "w");
  if (!f) {
    fprintf(stderr, "session-host: --coverage: cannot open %s\n", path);
    return;
  }
  fprintf(f,
          "{\"headline\":{\"interp_cycle_pct\":%.4f,\"aot_cycle_pct\":%.4f,"
          "\"interp_cycles\":%llu,\"interp_insns\":%llu,\"cpu_cycles\":%llu,"
          "\"master_cycles\":%llu,\"frame\":%d},\"pages_touched\":%u,\"top\":[",
          share.interp_cycle_pct, share.aot_cycle_pct,
          (unsigned long long)share.interp_cycles,
          (unsigned long long)share.interp_insns,
          (unsigned long long)share.cpu_cycles,
          (unsigned long long)share.master_cycles, share.frame, pages_touched);
  for (int k = 0; k < n_best; k++) {
    unsigned page = best_page[k];
    shown_cycles += best_cyc[k];
    fprintf(f, "%s{\"pc24\":\"0x%06x\",\"cycles\":%llu,\"insns\":%llu,\"pct_cpu\":%.4f}",
            k ? "," : "", page << 8, (unsigned long long)best_cyc[k],
            (unsigned long long)interp816_page_insns(page),
            share.cpu_cycles ? 100.0 * (double)best_cyc[k] / (double)share.cpu_cycles : 0.0);
  }
  fprintf(f, "],\"top_cycles_share_of_interp\":%.4f}\n",
          interp_total ? 100.0 * (double)shown_cycles / (double)interp_total : 0.0);
  fclose(f);
  fprintf(stderr,
          "session-host: coverage -> %s (interp %.2f%% of guest CPU cycles, "
          "%u pages touched, top %d = %.1f%% of interp cycles)\n",
          path, share.interp_cycle_pct, pages_touched, n_best,
          interp_total ? 100.0 * (double)shown_cycles / (double)interp_total : 0.0);
}

/* --diag: the post-mortem sections as one JSON object. The framework dump
 * functions each emit a trailing-comma  "key": {...},  section, so buffer them,
 * drop the final comma, and close the object. Behaviour-neutral: reads only
 * always-on aggregates/rings (the same ones the desktop post-mortem dumps). */
static void dump_diag(const char *path) {
  FILE *mem = tmpfile();
  if (!mem) return;
  fprintf(mem, "{\n");
  CpuUnresolvedAbandonDumpJson(mem);
  CpuDispatchLogDumpJson(mem);
  InterpExecutionShareDumpJson(mem);
  fflush(mem);
  long len = ftell(mem);
  if (len > 0 && fseek(mem, 0, SEEK_SET) == 0) {
    char *buf = (char *)malloc((size_t)len + 1);
    if (buf) {
      size_t rd = fread(buf, 1, (size_t)len, mem);
      buf[rd] = '\0';
      size_t n = rd;
      while (n > 0 && (buf[n-1]=='\n' || buf[n-1]==' ' || buf[n-1]=='\t' || buf[n-1]=='\r')) n--;
      if (n > 0 && buf[n-1] == ',') n--;
      FILE *f = fopen(path, "w");
      if (f) {
        fwrite(buf, 1, n, f);
        fprintf(f, "\n}\n");
        fclose(f);
        fprintf(stderr, "session-host: diag -> %s\n", path);
      }
      free(buf);
    }
  }
  fclose(mem);
}

static double now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1e3 + (double)ts.tv_nsec / 1e6;
}

/* The framework's cart loader printfs `[snes_load] name=...` to stdout inside
 * SnesInit, and the trace file is byte-compared against the wasm module's: on
 * points fd 1 at fd 2 and flushes the buffer while it stays there, off puts
 * both back. Nothing else writes to stdout but hash rows and protocol frames. */
static void stdout_to_stderr(int *saved, int on) {
  fflush(stdout);
  if (on) {
    *saved = dup(STDOUT_FILENO);
    if (*saved >= 0) dup2(STDERR_FILENO, STDOUT_FILENO);
    return;
  }
  if (*saved < 0) return;
  fflush(stdout);
  dup2(*saved, STDOUT_FILENO);
  close(*saved);
  *saved = -1;
}

static int boot(void) {
  if (load_rom() != 0) return 1;
  int saved = -1;
  stdout_to_stderr(&saved, 1);
  const int rc = sim_boot(g_rom, g_rom_len, 48000);
  stdout_to_stderr(&saved, 0);
  if (rc != SIM_OK) {
    fprintf(stderr, "session-host: boot failed (%d): %s\n", rc, sim_last_error());
    return 1;
  }
  /* After boot, because the cart's SRAM size is only known then; before the
   * first frame, because SRAM is guest state and has to be in place before any
   * hash is published. */
  if (g_sram_in && load_sram(g_sram_in) != 0) return 1;
  return 0;
}

/* Proof the raster path drew, without shipping a screenshot: how many RGBA
 * bytes are non-zero and a byte sum over the field. */
static void report_pixels(FILE *f) {
  const uint8_t *px = sim_pixels();
  const size_t n = (size_t)sim_width() * (size_t)sim_height() * 4u;
  uint64_t nz = 0, s = 0;
  for (size_t i = 0; i < n; i++) { s += px[i]; if (px[i]) nz++; }
  fprintf(f, "last field: %llu/%zu non-zero RGBA bytes, byte sum %llu\n",
          (unsigned long long)nz, n, (unsigned long long)s);
}

static int mode_boot(void) {
  if (boot() != 0) return 1;
  if (sim_frame(0) != SIM_OK) {
    fprintf(stderr, "session-host: first frame: %s\n", sim_last_error());
    return 1;
  }
  printf("boot ok\nbuild %s\nvideo %dx%d pitch %d\naudio %d Hz nominal %.4f fps\n",
         sim_build_key(), sim_width(), sim_height(), sim_pitch(), 48000, sim_frame_rate());
  report_pixels(stdout);
  printf("hash %016llx\n", (unsigned long long)sim_hash());
  return ferror(stdout) ? 1 : 0;
}

static void dump_audio(void);

static int mode_trace(int frames) {
  if (boot() != 0) return 1;
  if (g_audio_dump) {
    /* Exact size: sim_audio returns at most what was asked, every tick asks
     * for g_frames_audio frames, so frames × that × 4 bytes is the bound. */
    g_dump_cap = (size_t)frames * (size_t)g_frames_audio * 4u;
    g_dump_buf = malloc(g_dump_cap);
    if (!g_dump_buf) {
      fprintf(stderr, "session-host: audio dump allocation failed\n");
      return 1;
    }
  }
  const double t0 = now_ms();
  /* --movie replaces the fixed trace pads (sim_trace_pad) with the TAS
   * recording's per-frame pad words; frames past the end of the movie are
   * fed released pads (0). The default (no --movie) is byte-for-byte the
   * same as before. */
  if (g_movie_pads && frames > 0 && (size_t)frames > g_movie_frames)
    fprintf(stderr, "session-host: --movie ends at frame %zu; feeding released pads after that\n",
            g_movie_frames);
  for (int i = 0; i < frames; i++) {
    const uint32_t pad = g_movie_pads
        ? ((size_t)i < g_movie_frames ? g_movie_pads[i] : 0u)
        : sim_trace_pad(i);
    const uint64_t h = run_tick((uint32_t)i, pad);
    printf("%d %016llx\n", i, (unsigned long long)h);
  }
  if (g_audio_dump) dump_audio();
  report_costs((uint64_t)frames, now_ms() - t0);
  report_pixels(stderr);
  return ferror(stdout) ? 1 : 0;
}

/* ── the idle cross-check (`--idle`) ────────────────────────────────────────
 * The question a second title has to answer before it can ship here: does the
 * platform's core drive the SAME machine as the title's own headless driver?
 * `--trace` cannot answer it, because it feeds the M1 parity trace pads
 * (sim_trace_pad) while a title's headless driver runs released pads
 * (`RtlRunFrame(0)`), and it prints only the platform's hash.
 *
 * So: released pads every frame, and at each checkpoint print both numbers —
 *
 *   hash f=… wram=… fb=…   the TITLE's own definition, so a `diff` against that
 *                          title's headless driver's stdout is byte-exact:
 *                          FNV-1a64 over the WRAM image and over the first
 *                          256*4*224 bytes of the field (the definition a
 *                          title's own headless driver prints; the region
 *                          sizes are the framework's, not a per-title choice —
 *                          `extern uint8 g_ram[0x20000]`, runner/src/common_rtl.h:33
 *                          in every pinned tree, and the 256x224/1024-pitch
 *                          field sim_core.h declares);
 *   sim  f=… hash=…        the platform ABI's full-state hash (sim_hash), the
 *                          number the relay and the client actually agree on.
 *
 * A title with no headless driver to compare against simply never runs this
 * mode; the protocol, trace and boot paths are untouched by its existence.
 * g_ram is declared here rather than by including the framework header because
 * this file is the host side of the ABI and includes nothing from the tree —
 * the pixels, in contrast, come through the ABI (sim_pixels), never through the
 * framework's framebuffer. */
extern unsigned char g_ram[0x20000];

static uint64_t fnv1a64(const uint8_t *p, size_t n) {
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 0x100000001b3ull; }
  return h;
}

/* stdout, after the hash rows: byte count, one hash per 4096-sample-frame
 * chunk (the last one partial when the stream does not fill it), then the
 * whole-stream hash. The first chunk that differs from the wasm dump
 * localizes the first divergent sample window. */
static void dump_audio(void) {
  printf("AUDIO_BYTES %zu\n", g_dump_len);
  size_t off = 0;
  long idx = 0;
  while (off < g_dump_len) {
    size_t n = g_dump_len - off;
    if (n > 16384u) n = 16384u;
    printf("AUDIO_CHUNK %ld %016llx\n", idx, (unsigned long long)fnv1a64(g_dump_buf + off, n));
    idx++;
    off += n;
  }
  printf("AUDIO_GLOBAL %016llx\n", (unsigned long long)fnv1a64(g_dump_buf, g_dump_len));
}

static int mode_idle(int frames, int every) {
  if (boot() != 0) return 1;
  if (every <= 0) every = frames;
  const double t0 = now_ms();
  for (int f = 1; f <= frames; f++) {
    if (sim_frame(0) != SIM_OK) {
      fprintf(stderr, "session-host: frame %d: %s\n", f, sim_last_error());
      return 1;
    }
    if (f % every == 0) {
      printf("hash f=%d wram=%016llx fb=%016llx\n", f,
             (unsigned long long)fnv1a64(g_ram, sizeof g_ram),
             (unsigned long long)fnv1a64(sim_pixels(), (size_t)256 * 4 * 224));
      printf("sim  f=%d hash=%016llx\n", f, (unsigned long long)sim_hash());
    }
  }
  report_costs((uint64_t)frames, now_ms() - t0);
  report_pixels(stderr);
  return ferror(stdout) ? 1 : 0;
}

static int mode_protocol(void) {
  if (boot() != 0) return 1;
  ring_init();

  uint8_t *in = malloc(sim_save_bound() + 64);
  if (!in) return 1;
  g_out_cap = sim_save_bound() + 64;
  g_out = malloc(g_out_cap);
  if (!g_out) return 1;

  uint8_t *p;
  put_frame(stdout, g_out, hello_payload(g_out));

  uint64_t ticks = 0;
  const double t0 = now_ms();
  for (;;) {
    uint8_t hdr[4];
    if (read_exact(stdin, hdr, 4)) break;              /* EOF: relay went away */
    const uint32_t len = rd_u32(hdr);
    if (len == 0 || len > sim_save_bound() + 32) {
      fprintf(stderr, "session-host: bad frame length %u\n", len);
      return 1;
    }
    if (read_exact(stdin, in, len)) break;
    const uint8_t type = in[0];
    const uint8_t *body = in + 1;
    const size_t n = len - 1;

    if (type == 6) {
      if (n) fprintf(stderr, "session-host: relay quit: %s\n", (const char *)body);
      break;
    }

    switch (type) {
      case 1: {
        const char *want = n ? (const char *)body : "";
        if (strcmp(want, sim_build_key()) == 0) {
          put_frame(stdout, g_out, hello_payload(g_out));
        } else {
          fprintf(stderr, "session-host: build mismatch: client %s, host %s\n", want, sim_build_key());
          p = g_out; p[0] = 6;
          const size_t wl = strlen("build mismatch") + 1;
          memcpy(p + 1, "build mismatch", wl);
          put_frame(stdout, g_out, wl + 1);
          return 1;
        }
      } break;

      case 2: {
        if (n < 8) { fprintf(stderr, "session-host: short input row\n"); return 1; }
        const uint32_t tick = rd_u32(body);
        /* The full packed word: seat 0 in bits 0..11, seat 1 in bits 12..23 —
         * the field `RtlRunFrame` reads seat 1 from. Truncating it here would
         * silently drop the second seat's input while the relay (and the wasm
         * build) applied it (ADR 0012). */
        const uint32_t pad = rd_u32(body + 4);
        /* Seat extension (five-player contract §3 option c): when the
         * session's title runs more than two live seats, the relay appends
         * three little-endian u16s — seats 2, 3, 4, raw 12-bit pads — after
         * the u32 pair (body 14 instead of 8). Apply them through the
         * runtime's RtlSetPadState door BEFORE the frame, in ascending slot
         * order: the word keeps owning seats 0/1 (RtlRunFrame overwrites
         * those two every frame), and seats 2+ keep what this call last put
         * there. A body the host cannot honour is a protocol violation —
         * fail loudly, never drop it quietly — because silently running the
         * frame on the previous frame's seat pads is how desyncs are born. */
        if (n >= 14) {
          for (int i = 0; i < 3; i++) {
            const uint16_t seat_pad = rd_u16(body + 8 + 2 * (size_t)i);
            if (sim_set_pad(2 + i, seat_pad) != SIM_OK) {
              fprintf(stderr, "session-host: seat %d pad rejected: %s\n",
                      2 + i, sim_last_error());
              return 1;
            }
          }
        } else if (n > 8) {
          fprintf(stderr, "session-host: partial seat extension: %zu body bytes, want 8 or >= 14\n", n);
          return 1;
        }
        const uint64_t h = run_tick(tick, pad);
        ticks++;
        p = g_out; p[0] = 3;
        wr_u32(p + 1, tick);
        wr_u64(p + 5, h);
        put_frame(stdout, g_out, 13);
      } break;

      case 3: {
        if (n < 12) { fprintf(stderr, "session-host: short hash row\n"); return 1; }
        const uint32_t tick = rd_u32(body);
        const uint64_t theirs = rd_u64(body + 4);
        const Snapshot *snap = ring_get(tick);
        /* Answer for the tick it names: that slot's snapshot is still retained,
         * so its published hash is. Otherwise fall back to the live tick, which
         * is the only thing we can say anything about. */
        const uint64_t ours = snap ? snap->hash : g_last_hash;
        const int match = (theirs == ours);
        p = g_out; p[0] = 3;
        wr_u32(p + 1, tick);
        wr_u64(p + 5, ours);
        p[13] = (uint8_t)(match ? 1 : 0);
        put_frame(stdout, g_out, 14);
        if (!match && snap) {
          p = g_out; p[0] = 4;
          wr_u32(p + 1, tick);
          wr_u32(p + 5, (uint32_t)snap->len);
          memcpy(p + 9, snap->bytes, snap->len);
          put_frame(stdout, g_out, 9 + snap->len);
        }
      } break;

      case 4: {
        const uint32_t want = n >= 4 ? rd_u32(body) : TICK_LIVE;
        const Snapshot *snap = (want == TICK_LIVE) ? ring_get(g_last_tick) : ring_get(want);
        const size_t len = snap ? snap->len : 0;
        p = g_out; p[0] = 4;
        wr_u32(p + 1, snap ? snap->tick : 0);
        wr_u32(p + 5, (uint32_t)len);
        if (len) memcpy(p + 9, snap->bytes, len);
        put_frame(stdout, g_out, 9 + len);
      } break;

      case 5: {
        if (n < 4) { fprintf(stderr, "session-host: short load row\n"); return 1; }
        const uint32_t len = rd_u32(body);
        const int rc = (len > n - 4) ? SIM_ERR_ARG : sim_load(body + 4, len);
        p = g_out; p[0] = 5; p[1] = (uint8_t)(rc == SIM_OK ? 0 : 1);
        if (rc != SIM_OK) fprintf(stderr, "session-host: load: %s\n", sim_last_error());
        put_frame(stdout, g_out, 2);
      } break;

      /* 7 sram: read the blob the host would store as the save of record. A
       * cart with no battery RAM answers len 0, which is a fact about the
       * machine rather than an error, so no status byte is needed. */
      case 7: {
        const int want = sim_sram_size();
        const int got = (want > 0 && g_out_cap > 5)
                            ? sim_sram(g_out + 5, g_out_cap - 5)
                            : 0;
        p = g_out; p[0] = 7;
        wr_u32(p + 1, (uint32_t)got);
        put_frame(stdout, g_out, 5 + (size_t)got);
      } break;

      /* 8 sram_write: replace the blob. The length is checked against this
       * cart's SRAM before the pointer is touched, so a wrong or truncated
       * body is a status-1 refusal and the machine keeps running with the
       * bytes it already had. */
      case 8: {
        uint8_t status = 1;
        if (n >= 4) {
          const uint32_t len = rd_u32(body);
          const int want = sim_sram_size();
          if (want <= 0) {
            fprintf(stderr, "session-host: sram write refused: this cart has no battery RAM\n");
          } else if (len != (uint32_t)want || (size_t)len > n - 4) {
            fprintf(stderr, "session-host: sram write refused: %u bytes carried, %d expected\n",
                    len, want);
          } else if (sim_load_sram(body + 4, (size_t)len) != SIM_OK) {
            fprintf(stderr, "session-host: sram write refused: %s\n", sim_last_error());
          } else {
            status = 0;
          }
        }
        p = g_out; p[0] = 8; p[1] = status;
        put_frame(stdout, g_out, 2);
      } break;

      /* 9 capture: the authoritative picture the room is on, for the save-slot
       * face art the server stores beside a save. It is a pure read: no tick
       * runs and no hash is taken, so answering it cannot move the machine.
       * The pixel bytes go out after the header as one fwrite of the exact
       * frame size — the field is ~1 MiB, far too big to route through the
       * g_out scratch the other replies use. The rows are written out at the
       * core's own pitch, so only a non-standard raster needs a per-row copy. */
      case 9: {
        const int w = sim_width(), h = sim_height(), pitch = sim_pitch();
        if (w <= 0 || h <= 0 || pitch < w * 4) {
          fprintf(stderr, "session-host: capture: bad video geometry %dx%d pitch %d\n", w, h, pitch);
          return 1;
        }
        const size_t n = (size_t)w * (size_t)h * 4u;
        uint8_t head[17];
        head[0] = 9;
        wr_u32(head + 1, g_last_tick);
        wr_u32(head + 5, (uint32_t)w);
        wr_u32(head + 9, (uint32_t)h);
        wr_u32(head + 13, (uint32_t)pitch);
        const uint8_t *px = sim_pixels();
        uint8_t hdr[4];
        wr_u32(hdr, (uint32_t)(17u + n));
        fwrite(hdr, 1, 4, stdout);
        fwrite(head, 1, 17, stdout);
        if (pitch == w * 4) {
          fwrite(px, 1, n, stdout);
        } else {
          for (int y = 0; y < h; y++) fwrite(px + (size_t)y * (size_t)pitch, 1, (size_t)w * 4u, stdout);
        }
        fflush(stdout);
      } break;

      default:
        fprintf(stderr, "session-host: unknown frame type %u\n", type);
        return 1;
    }
  }

  if (g_stats) report_costs(ticks, now_ms() - t0);
  return 0;
}

/* ── TAS movie (--movie) ────────────────────────────────────────────────── */

/* --movie: the TAS-replay input source. One packed pad word per line (8 hex
 * digits, the same packing sim_frame takes); the array replaces sim_trace_pad
 * in mode_trace. Read whole at startup with realloc-doubling capacity, so the
 * trace loop only indexes it. Frames past the end of the movie get pad 0
 * (released), noted once on stderr (see mode_trace). */
static int load_movie(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) {
    fprintf(stderr, "session-host: --movie: cannot open %s\n", path);
    return 1;
  }
  char *line = NULL;
  size_t cap = 0;
  ssize_t len;
  size_t n = 0, alloc = 0;
  while ((len = getline(&line, &cap, f)) != -1) {
    /* Strip the trailing newline/CR; a blank line is not a frame. */
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
    if (len == 0) continue;
    if (n == alloc) {
      alloc = alloc ? alloc * 2 : 64;
      uint32_t *grown = realloc(g_movie_pads, alloc * sizeof *grown);
      if (!grown) {
        fprintf(stderr, "session-host: --movie: out of memory\n");
        free(line);
        fclose(f);
        return 1;
      }
      g_movie_pads = grown;
    }
    g_movie_pads[n++] = (uint32_t)strtoul(line, NULL, 16);
  }
  free(line);
  fclose(f);
  g_movie_frames = n;
  return 0;
}

/* ── entry ──────────────────────────────────────────────────────────────── */

int main(int argc, char **argv) {
  int mode = 0;                 /* 0 protocol, 1 trace, 2 boot, 3 idle */
  int frames = 600;
  int every = 1200;             /* --idle checkpoint spacing */
  for (int i = 1; i < argc; i++) {
    const char *a = argv[i];
    if (!strcmp(a, "--rom") && i + 1 < argc) g_rom_path = argv[++i];
    else if (!strcmp(a, "--trace") && i + 1 < argc) { mode = 1; frames = atoi(argv[++i]); }
    else if (!strcmp(a, "--idle") && i + 1 < argc) {
      mode = 3;
      const char *v = argv[++i];
      const char *colon = strchr(v, ':');
      frames = atoi(v);
      if (colon) every = atoi(colon + 1);
    }
    else if (!strcmp(a, "--boot")) mode = 2;
    else if (!strcmp(a, "--audio") && i + 1 < argc) g_frames_audio = atoi(argv[++i]);
    else if (!strcmp(a, "--audio-dump")) g_audio_dump = 1;
    else if (!strcmp(a, "--ring") && i + 1 < argc) g_ring = atoi(argv[++i]);
    else if (!strcmp(a, "--sram-in") && i + 1 < argc) g_sram_in = argv[++i];
    else if (!strcmp(a, "--sram-out") && i + 1 < argc) g_sram_out = argv[++i];
    else if (!strcmp(a, "--stats")) g_stats = 1;
    else if (!strcmp(a, "--pads")) g_pads = 1;
    else if (!strcmp(a, "--movie") && i + 1 < argc) {
      if (load_movie(argv[++i]) != 0) return 1;   /* TAS-replay input source */
    }
    else if (!strcmp(a, "--coverage") && i + 1 < argc) g_coverage_path = argv[++i];
    else if (!strcmp(a, "--diag") && i + 1 < argc) g_diag_path = argv[++i];
    else if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
      printf("usage: session-host [--rom PATH] [--trace N] [--idle FRAMES[:EVERY]] [--boot] "
             "[--audio FRAMES] [--audio-dump] [--ring N] [--sram-in PATH] [--sram-out PATH] "
             "[--stats] [--pads] [--movie FILE] [--coverage PATH] [--diag PATH]\n");
      return 0;
    } else if (a[0] != '-' && !g_rom_path) g_rom_path = a;
    else { fprintf(stderr, "session-host: unknown argument %s\n", a); return 2; }
  }
  if (mode == 0 && g_ring <= 0) g_ring = 16;   /* protocol mode can always resync */
  if (g_audio_dump && (mode != 1 || g_frames_audio <= 0)) {
    fprintf(stderr, "session-host: --audio-dump needs --trace N together with --audio M\n");
    return 2;
  }

  setvbuf(stdout, NULL, _IOFBF, 1u << 16);
  int rc = mode == 1 ? mode_trace(frames)
           : mode == 2 ? mode_boot()
           : mode == 3 ? mode_idle(frames, every)
                       : mode_protocol();
  /* Dumped here rather than inside a mode so every return path covers it,
   * including the protocol loop leaving on EOF: the relay has gone away and
   * this is the last chance to capture what the session wrote. A failure to
   * write turns a successful run into a failed one, because the save was the
   * reason for the flag; a mode that already failed keeps its own code. */
  if (g_sram_out && save_sram(g_sram_out) != 0 && rc == 0) rc = 1;
  if (g_coverage_path) dump_interp_coverage(g_coverage_path);
  if (g_diag_path) dump_diag(g_diag_path);   /* diagnostic only; never changes rc */
  free(g_movie_pads);   /* --movie buffer; safe when NULL (no --movie) */
  return rc;
}
