/* sim_adapter_kit.h — the shared, engine-independent helpers the three sim ABI
 * adapters carry.
 *
 * The platform integrates three recompiler engines behind ONE C ABI
 * (sim_core.h): the snesrecomp framework (sim_core.c), lakesnes
 * (topgear/topgear_core.c) and gbarecomp (gbarecomp/gbarecomp_core.c). Each
 * adapter must decide the same cross-architecture-parity questions — the frame
 * hash's mixer, the clock the hash cost is measured against — identically, or
 * an x86-64 host and a wasm32 client disagree on every frame. Those decisions
 * were, until this kit, spelled out three times: the xxHash64 mixer and the
 * nanosecond clock were byte-for-byte the same code in all three adapters.
 *
 * This header is the single source for the pieces that are genuinely shared:
 * pure functions of their inputs, with no engine state, no engine registers and
 * no per-title configuration, so every adapter can include them and get the
 * same bytes. Each piece below was verified byte-for-byte identical across the
 * three adapters BEFORE extraction, and the extraction is proven behavior-
 * preserving by the frame-hash harness (an x86-64 host and the wasm32 client
 * must agree on every frame hash — ADR 0007): the hash IS xxh64 over the
 * machine's snapshot, so a changed mixer changes every hash.
 *
 * WHAT STAYS PER-ENGINE (and why — do NOT "deduplicate" these into the kit):
 *   - sim_fail / sim_last_error: they write the adapter's OWN g_error buffer;
 *     the function is coupled to per-TU state, not pure.
 *   - the audio ring (enqueue/drain): bounded FIFO ownership is the same RULE
 *     in all three, but the ring state lives in per-engine statics and the
 *     scratch buffer differs (a fixed array in sim_core/gbarecomp, a malloc'd
 *     buffer in topgear). Sharing it means restructuring each adapter's audio
 *     state, which the frame hash cannot see (audio is presentation state, not
 *     machine state) — a separate, higher-risk change, deliberately deferred.
 *   - sim_trace_pad: the sequence is identical, but it is written in terms of
 *     the adapter's own TRACE_PAD_* bit macros, and the three adapters do not
 *     define the same set (snesrecomp carries the full 12-bit SNES pad; the
 *     other two carry only the six the trace walks).
 *   - the build key (sim_core.c's): snesrecomp names abi3 and folds the raw
 *     digest bytes (%02x per byte) rather than a hex string, so its key is
 *     built inline. The hex-digest format that topgear and gbarecomp share IS in
 *     the kit (sim_kit_build_key) — it was the one duplicated spelling, and a
 *     wire contract the server parses deserves a single source.
 *   - the HASH/AUDIO/PIXELS/PADS/FRAME parity rules in each header: those are
 *     engine-facing contract prose, engine-specific by nature.
 *
 * The functions here are `static`, exactly as each adapter carried them: every
 * translation unit that includes this header gets its own private copy, with no
 * linkage change and no symbol added to any module. */
#ifndef PLATFORM_CORE_SIM_ADAPTER_KIT_H
#define PLATFORM_CORE_SIM_ADAPTER_KIT_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

/* ── clock ───────────────────────────────────────────────────────────────────
 * The nanosecond clock sim_hash brackets its serialize+fold with, for
 * sim_hash_cost. Monotonic where the platform has it, wall clock otherwise.
 * Pure: a function of the system clock, identical bytes in all three adapters. */
static uint64_t sim_now_ns(void) {
  struct timespec ts;
#if defined(CLOCK_MONOTONIC)
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) memset(&ts, 0, sizeof ts);
#else
  if (clock_gettime(CLOCK_REALTIME, &ts) != 0) memset(&ts, 0, sizeof ts);
#endif
  return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* ── xxHash64 (Yann Collet, BSD-2) ──────────────────────────────────────────
 * 64-bit, 8-byte stripes, and every load is assembled byte-by-byte in little
 * endian, so the value is a function of the bytes alone: no width, alignment,
 * endianness or undefined-behaviour dependence between the x86-64/aarch64 host
 * build and the wasm32 client build. This is the frame hash's mixer; the three
 * adapters carried this exact code until the kit. */

#define XX_P1 0x9E3779B185EBCA87ull
#define XX_P2 0xC2B2AE3D27D4EB4Full
#define XX_P3 0x165667B19E3779F9ull
#define XX_P4 0x85EBCA77C2B2AE63ull
#define XX_P5 0x27D4EB2F165667C5ull

static uint64_t xx_rd64(const uint8_t *p) {
  return (uint64_t)p[0] | ((uint64_t)p[1] << 8) | ((uint64_t)p[2] << 16) |
         ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 32) |
         ((uint64_t)p[5] << 40) | ((uint64_t)p[6] << 48) |
         ((uint64_t)p[7] << 56);
}

static uint32_t xx_rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}

static uint64_t xx_rotl(uint64_t x, unsigned r) {
  return (x << r) | (x >> (64u - r));
}

static uint64_t xx_round(uint64_t acc, uint64_t input) {
  acc += input * XX_P2;
  acc = xx_rotl(acc, 31);
  return acc * XX_P1;
}

static uint64_t xx_merge(uint64_t acc, uint64_t val) {
  val = xx_round(0, val);
  return (acc ^ val) * XX_P1 + XX_P4;
}

static uint64_t xxh64(const uint8_t *p, size_t n, uint64_t seed) {
  const uint8_t *const end = p + n;
  uint64_t h;

  if (n >= 32) {
    uint64_t v1 = seed + XX_P1 + XX_P2, v2 = seed + XX_P2, v3 = seed,
             v4 = seed - XX_P1;
    do {
      v1 = xx_round(v1, xx_rd64(p));
      v2 = xx_round(v2, xx_rd64(p + 8));
      v3 = xx_round(v3, xx_rd64(p + 16));
      v4 = xx_round(v4, xx_rd64(p + 24));
      p += 32;
    } while ((size_t)(end - p) >= 32);
    h = xx_rotl(v1, 1) + xx_rotl(v2, 7) + xx_rotl(v3, 12) + xx_rotl(v4, 18);
    h = xx_merge(h, v1);
    h = xx_merge(h, v2);
    h = xx_merge(h, v3);
    h = xx_merge(h, v4);
  } else {
    h = seed + XX_P5;
  }

  h += (uint64_t)n;

  while ((size_t)(end - p) >= 8) {
    h = xx_rotl(h ^ xx_round(0, xx_rd64(p)), 27) * XX_P1 + XX_P4;
    p += 8;
  }
  if ((size_t)(end - p) >= 4) {
    h = xx_rotl(h ^ ((uint64_t)xx_rd32(p) * XX_P1), 23) * XX_P2 + XX_P3;
    p += 4;
  }
  while (p < end) {
    h = xx_rotl(h ^ ((uint64_t)(*p) * XX_P5), 11) * XX_P1;
    p++;
  }

  h ^= h >> 33;
  h *= XX_P2;
  h ^= h >> 29;
  h *= XX_P3;
  h ^= h >> 32;
  return h;
}

/* ── build key (the hex-digest engines) ────────────────────────────────────
 * The build key the server parses to refuse a stale sim.wasm, a foreign ROM
 * and a mismatched port layer with one string:
 *   <title>/abi<N>/<first 16 hex of the ROM sha256>/<state identity>
 * topgear_core.c and gbarecomp_core.c spelled this format independently until
 * the kit. It is a wire contract, so it now has one spelling. The ABI is the
 * engine's own (each adapter's sim_abi_version; the client compares the two, so
 * an adapter passes the same constant to both): topgear is abi2 through
 * sim_kit_build_key_abi2, gbarecomp moved to abi3 on 2026-12-27 (snapshot
 * layout change, platform/core/snapshot-key.txt). sim_core.c does NOT use these
 * helpers: it folds the raw digest bytes (%02x per byte) rather than a hex
 * string, so its key is built inline (see the header note above). They are
 * `inline` so a TU that includes the kit but does not build such a key
 * (sim_core.c) does not trip -Wunused-function on them. */
static inline void sim_kit_build_key(char *out, size_t cap, const char *title, int abi,
                                     const char *sha256_hex, const char *identity) {
  snprintf(out, cap, "%s/abi%d/%.16s/%s", title, abi, sha256_hex, identity);
}
static inline void sim_kit_build_key_abi2(char *out, size_t cap, const char *title,
                                          const char *sha256_hex, const char *identity) {
  sim_kit_build_key(out, cap, title, 2, sha256_hex, identity);
}
#endif /* PLATFORM_CORE_SIM_ADAPTER_KIT_H */