/* Shared simulation core: the one ABI both builds export.
 *
 * The native session host (platform/native) and the browser's wasm module
 * (platform/wasm) link the SAME translation unit for everything that decides
 * what a frame is: boot, run, rasterize, hash, snapshot. Nothing here touches
 * SDL, threads, the network or the filesystem — the ROM image and every output
 * buffer belong to the caller. That is what makes a frame hash from the browser
 * comparable with a frame hash from the session host (ADR 0007).
 *
 * Names and signatures are the wasm ABI table in platform/README.md. */
#ifndef PLATFORM_CORE_SIM_CORE_H
#define PLATFORM_CORE_SIM_CORE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* sim_init / sim_frame return 0, and sim_load returns 0, on success. */
#define SIM_OK 0
#define SIM_ERR_ARG 1     /* null/empty input the caller should not have passed */
#define SIM_ERR_ROM 2     /* the framework refused the image */
#define SIM_ERR_BOOT 3    /* the machine did not come up */
#define SIM_ERR_STATE 4   /* snapshot rejected, or used before boot */

/* The geometry this build rasterizes: one PPU field, cut at the beam's vblank
 * edge, which is 224 lines of 256 pixels, RGBA8. A widescreen title widens the
 * field through its own port layer; the accessors exist so the presenter never
 * hardcodes it. */
#define SIM_WIDTH 256
#define SIM_HEIGHT 224
#define SIM_PITCH (SIM_WIDTH * 4)

/* ── boot ─────────────────────────────────────────────────────────────── */

/* Boot the machine. `rom` is the raw image the caller keeps alive: the
 * framework stores the pointer (g_rom), it does not copy the image.
 * `audio_rate` is the S-DSP output rate in Hz (48000 for both of our builds);
 * <= 0 means 48000.
 *
 * README.md names this entry point `sim_init`; the session-host brief names it
 * `sim_boot`. One implementation, both spellings exported, so the client and
 * the host link the same core regardless of which name they were written
 * against. */
int sim_init(const uint8_t *rom, size_t len, int audio_rate);
int sim_boot(const uint8_t *rom, size_t len, int audio_rate);

/* ── one frame ────────────────────────────────────────────────────────── */

/* Run one guest frame with the packed pad word (seat 0 in bits 0..11, seat 1 in
 * bits 16..27; the framework rejects simultaneous up/down and left/right
 * itself), then rasterize the field that frame produced. Both sides call
 * run+rasterize as one unit: the raster replay walks the DMA/HDMA journals, so
 * skipping it is a different machine, not just a missing picture.
 * Returns 0, or SIM_ERR_STATE before boot. */
int sim_frame(uint32_t pad);

/* ── seats past the second ─────────────────────────────────────────────── */

/* Set one seat's 12-bit pad through the runtime's own pad-state door
 * (RtlSetPadState) — the same door the framework's desktop host and its
 * netplay push seats 2..7 through, and the one a multitap title's extra
 * seats are fed through. The packed word of sim_frame still owns seats 0/1
 * every frame (RtlRunFrame overwrites them from the word), so this is the
 * door for seats 2..SNES_MAX_PLAYERS-1; calling it for 0/1 is allowed, and
 * the next sim_frame overwrites those two. The framework filters opposing
 * d-pad directions on every seat, exactly as it does for the word.
 * Returns SIM_OK, SIM_ERR_ARG for a slot outside 0..SNES_MAX_PLAYERS-1, or
 * SIM_ERR_STATE before boot: the machine that would hold the pad does not
 * exist yet, and a pad set now would be wiped by the boot reset anyway, so
 * the caller hears about it instead. */
int sim_set_pad(int slot, uint16_t buttons);

/* How many seats the machine holds right now: the framework's own answer
 * (RtlPlayerCount) — 2 with no multitap, 5 with one tap, 8 with two. The
 * relay does NOT read this; the live-seat count is per-title config, and
 * the wire's seat extension is conditional on that config, never discovered
 * from the host. Harnesses assert against it that the machine agrees with
 * the config: a five-seat room's host must answer 5. */
int sim_player_count(void);

/* RGBA8 framebuffer of the frame just run, top-left origin, SIM_PITCH bytes a
 * line. Valid until the next sim_frame. */
const uint8_t *sim_pixels(void);
int sim_width(void);
int sim_height(void);
int sim_pitch(void);

/* Interleaved stereo S-DSP samples, `frames` sample frames (2 * frames int16s)
 * at the boot rate. The core drains the S-DSP by a fixed nominal amount every
 * field and buffers the result here, because a host's drain rate must not be
 * able to move sim_hash(); this call only reads that buffer, so it never
 * advances anything. Returns frames written — fewer than asked for when the
 * caller has fallen behind, which is a playback underrun to cover with a hold,
 * not a machine difference. */
int sim_audio(int16_t *out, int frames);

/* ── determinism ──────────────────────────────────────────────────────── */

/* Hash of the frame just run, as the GUEST's machine state: xxHash64 folded
 * over the framework's own snapshot chunk stream (every device range
 * snes_saveload writes, plus the beam driver's resume PC / execution state /
 * raster journal), with the host's cycle bookkeeping masked out — the DSP's
 * 32 KiB host output ring and trailing padding, the floating-point catch-up
 * accumulator, and the counters, cursors and clock anchors that a snapshot
 * resume's interpreted tail advances differently than the compiled
 * continuation did (sim_core.c, "the frame hash's guest view": cpu/APU cycle
 * counters, beam hPos/vPos, IRQ instrumentation and anchors, the per-clock
 * DSP simulation, the SPC execution position, and the rollback residue's
 * host side). Guest state stays: WRAM, PPU, SPC RAM, port latches, cpu
 * registers, memsel/last_hdmaen, ppu_rb, hdma_pending_init, the apu_frame_clock
 * guest-time fields. The snapshot path serializes the full residue unchanged —
 * rollback needs every byte; only this walk folds a reduced view, and the
 * reduction fails closed (an unrecognized layout folds raw).
 *
 * Not simply the rollback blob: the blob is raw device-struct memory, so it is
 * only comparable between builds with the same pointer width — measured here,
 * the x86-64 blob is 4 bytes longer than the wasm32 one because `sizeof(Dsp)`
 * rounds to 8 rather than 4. Every byte of guest state in front of the DSP ring
 * is identical on both sides, which is what this walk hashes. sim_save() and
 * sim_load() still exchange the framework's own blob, which is build-local by
 * design (the snapshot guard rejects a cross-arch one rather than mis-loading
 * it). Changing this definition MUST bump sim_abi_version(). */
uint64_t sim_hash(void);

/* Bytes and nanoseconds the last sim_hash() spent serializing+hashing, for the
 * parity runs to report. `bytes` is the hashed prefix length. */
void sim_hash_cost(uint64_t *bytes, uint64_t *ns);

/* Upper bound for one snapshot, for sizing a caller's buffer. 0 until boot
 * succeeds, because the bound comes from the machine that is loaded. */
size_t sim_save_bound(void);

/* Serialize a rollback snapshot; returns bytes written, 0 if `cap` is too
 * small. sim_load restores one, and re-rasterizes nothing: the next
 * sim_frame() draws from the restored machine. */
size_t sim_save(uint8_t *out, size_t cap);
int sim_load(const uint8_t *in, size_t len);

/* ── battery save ─────────────────────────────────────────────────────── */

/* The cart's battery-backed RAM: the framework's `g_sram` / `g_sram_size`,
 * pointed at snes->cart->ram when the machine boots. The size is the cart's
 * own — the ROM header's $FFD8 field, which is 8192 bytes for the retail
 * Secret of Evermore image this port boots — never a constant in this ABI. The
 * product decision (ADR 0010) makes this blob the save of record, written by
 * the relay from the authoritative host and never accepted from a client, so
 * the ABI has to move it as bytes in both directions.
 *
 * It is guest state, not host presentation state: cart_saveload() streams the
 * same bytes into the snapshot, so different SRAM means a different sim_hash().
 * Both sides must load identical bytes before the first compared frame or every
 * hash disagrees — and no input replay can repair that, because the save
 * pre-dates the session. That is why this is bytes-only here: interpreting,
 * merging or normalising it belongs to the game, not to the transport.
 *
 * Returns 0 before boot and on a cart with no battery RAM. */
int sim_sram_size(void);

/* Copy the whole SRAM blob out, verbatim: the bytes the guest wrote are the
 * save, so nothing here reorders or zero-fills anything. Returns the byte count
 * written, or 0 for a null buffer, a buffer shorter than sim_sram_size(), or
 * before boot; it never writes past `cap` and never allocates. */
int sim_sram(uint8_t *out, size_t cap);

/* Replace the whole SRAM blob. Returns SIM_OK, or SIM_ERR_ARG when not booted,
 * when `in` is null, or when `len` differs from sim_sram_size(): a partial blob
 * is not a save and a longer one belongs to another cart, so both are refused
 * and the existing bytes stay exactly as they were. A pre-boot call is an
 * argument error rather than SIM_ERR_STATE because the cart's size is only
 * known after boot, so the caller has no length it could correctly pass.
 *
 * Changing these bytes changes sim_hash(); see the note above. */
int sim_load_sram(const uint8_t *in, size_t len);

/* ── identity ─────────────────────────────────────────────────────────── */

/* "<title>/abi<sim_abi_version>/<sha256(rom) first 16 hex>/<state identity>",
 * built at boot. The server refuses a client whose key differs, which catches a
 * stale sim.wasm, a different ROM and a different port layer with one string.
 * Empty until boot succeeds. */
const char *sim_build_key(void);
int sim_abi_version(void);

/* The savestate format version this build stamps its snapshots with, as
 * `sim_init` read it from the framework — the same value `sim_hash` folds in,
 * so the hash and the snapshot agree about the format they were built under.
 * NOT the version inside the rollback snapshot: the rollback blob is not an
 * RTLS savestate and carries no version field (`common_rtl.h:425-427`), so
 * the only honest "which format is this" answer on either target is this
 * one, which is why the wasm probe reads it and not the header bytes.
 * 0 before boot. */
uint32_t sim_saveload_version(void);

/* Last failure, never NULL. Cleared by a successful sim_init. */
const char *sim_last_error(void);

/* Nominal guest frame rate in Hz (NTSC 21.477270 MHz / 357368 master cycles),
 * scaled by the last frame's measured duration when the framework's extended
 * frame timing is enabled. */
double sim_frame_rate(void);

/* ── the fixed input trace both builds replay ─────────────────────────── */

/* The M1 parity trace: a pure function of the frame index, so the Node smoke
 * test and the native session host feed the identical pad words without
 * shipping a trace file. tools/smoke-wasm.mjs mirrors this arithmetic.
 * Seat 0 only; seat 1 stays released. */
uint32_t sim_trace_pad(int frame);

/* ── wasm helpers ─────────────────────────────────────────────────────── */

/* Scratch in the module's own heap for the JS side (ROM image, pixel copies,
 * snapshot buffers); free with sim_free. Native hosts use their own malloc. */
void *sim_alloc(size_t n);
void sim_free(void *p);

#ifdef __cplusplus
}
#endif
#endif /* PLATFORM_CORE_SIM_CORE_H */
