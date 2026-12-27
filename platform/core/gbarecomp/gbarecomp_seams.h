/* gbarecomp_seams.h — the platform's seam contract over the gbarecomp runtime.
 *
 * The gbarecomp engine (sp00nznet, MIT — a GBA static-recompilation toolkit
 * plus a cycle-accurate GBA runtime) was written for a desktop host: it takes
 * a ROM path, reads its keys from SDL or a --input script, composes only the
 * frames a run keeps (record/screenshot), and persists its flash save to
 * <rom>.sav at shutdown. The platform's sim ABI (platform/core/sim_core.h)
 * asks different things of the same machine: ROM bytes in, a packed pad word
 * per frame, pixels every frame, the save as bytes in both directions, and a
 * snapshot that carries the SRAM the runtime's own state struct omits.
 *
 * The gap is closed by small, additive, upstream-shaped seams — the
 * platform's fork content for spec 015 (FR-005), delivered as
 * platform/core/gbarecomp/gbarecomp-seams.patch, applied by
 * platform/native/build-aw.sh to the pinned gbarecomp tree before translation
 * (the tree the fingerprint records is the pristine one; the patch is
 * committed content, so pins + patch together are the whole record — when the
 * seams land upstream or in a fork, the pin moves and the patch empties).
 * Every seam is inert unless this adapter calls it: the SDL window, --record,
 * --input script, --frames and the conformance harness see exactly the
 * machine they saw before, and the runtime's own validation (165/165) must
 * still pass against the patched tree — a seam that changes machine behaviour
 * is a defect, not a seam (spec 015 FR-005).
 *
 * The declarations below mirror the runtime-side ones the patch adds
 * (include/gba/gba_runtime.h, include/gba/display.h and include/gba/apu.h in the
 * tree); they must agree. Types here are stdint — the runtime's u8/u16/u32 are typedefs
 * of exactly these, so the signatures are the same ABI.
 */
#ifndef PLATFORM_CORE_GBARECOMP_SEAMS_H
#define PLATFORM_CORE_GBARECOMP_SEAMS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ── seam 1: bytes-not-path init ─────────────────────────────────────────
 * The same machine gba_init(path) builds, from an image the caller already
 * holds (the sim ABI passes bytes and keeps the pointer). No save path is
 * derived, so the runtime never touches the filesystem for saves: persistence
 * belongs to the host (sim_sram/sim_load_sram over seam 4). The image is
 * copied into the runtime's own buffer (gba_shutdown frees it). */
void gba_init_bytes(const uint8_t *rom, uint32_t len);

/* ── seam 4: SRAM accessors ───────────────────────────────────────────────
 * The flash buffer's meaningful bytes — `backup_size` (0x10000 for this
 * cart's FLASH_V 64 KiB part, never the 128 KiB allocation) at offset 0, the
 * same bytes the runtime's own sram_save/sram_load write and read. Copy out
 * returns the byte count written, or 0 for a null buffer or one shorter than
 * the save. Copy in returns the byte count written, or 0 when len is not the
 * cart's save size (a partial blob is not a save; the buffer keeps its
 * bytes). */
uint32_t gba_backup_size(void);
uint32_t gba_sram_copy_out(uint8_t *dst, uint32_t cap);
uint32_t gba_sram_copy_in(const uint8_t *src, uint32_t len);

/* Snapshot serialization (spec 015 FR-008): the runtime's own validator
 * state (MachineState: EWRAM/IWRAM/IO/palette/VRAM/OAM, registers, flags,
 * cycle/scanline counters, timers) PLUS the SRAM buffer the validator's
 * struct omits, plus a format word — [MachineState][backup_size SRAM bytes]
 * [u32 format, LE]. Every field is an integer or a byte array (no doubles,
 * no pointers, the struct's padding zero on every target), so the
 * serialization is byte-identical across build targets and hashable as the
 * machine's full state. save: bytes written, 0 if cap is too small. load: 1
 * restored, 0 refused (wrong length or format word — the machine keeps its
 * state). size: the exact byte count both use. */
uint32_t gba_snapshot_size(void);
uint32_t gba_snapshot_save(uint8_t *out, uint32_t cap);
uint32_t gba_snapshot_load(const uint8_t *in, uint32_t len);

/* ── GBA audio seams (increment 1; mirror include/gba/apu.h in the tree —
 * the two must agree). Types are stdint here and the runtime's s16/u32 in
 * apu.h; those typedefs are exactly these types, so the signatures are the
 * same ABI. Carrier: platform/core/gbarecomp/gbarecomp-apu.patch. ─────────
 *
 * Seam A — production pull: copy up to `cap` SAMPLE FRAMES of produced audio
 * out of the runtime's output ring, interleaved stereo int16 (L,R,L,R...) at
 * the APU native rate (32768 Hz, the SOUNDBIAS PWM-00 default). CONSUMES what
 * it copies (advances the ring read cursor); returns frames copied (0 when the
 * ring is empty, dst NULL, or cap 0). The adapter calls it once per frame while
 * the machine is parked at the frame boundary — no locking. Under GBA_VALIDATE
 * the APU is frozen (no apu_step, no production), so 0 is legitimate there.
 *
 * Seam C — reset/drop on restore: reset the output ring (read+write cursors,
 * discarding produced-but-undrained samples). Guest-visible APU state is NOT
 * touched — it rides inside gba_snapshot_save/load (format word 2), so no
 * adapter seam is needed for the snapshot block (Seam B = none). The adapter
 * calls this from sim_load alongside zeroing its own ring; the runtime's
 * snapshot load also resets the ring, so the two are consistent and idempotent.
 *
 * The mix output ring is presentation state (never in the snapshot, host drain
 * rate cannot move sim_hash); the APU's guest-visible state (FIFO contents,
 * PSG channels, control latches) is machine state and rides in the snapshot. */
uint32_t gba_apu_copy_out(int16_t *dst, uint32_t cap);
void gba_apu_ring_reset(void);

/* ── seam 2: key injection ────────────────────────────────────────────────
 * The host's pad word becomes the key source. `pressed` is in the runtime's
 * own bit order (bit set = pressed; A,B,Select,Start,Right,Left,Up,Down,R,L);
 * display_get_keys applies the active-low inversion at each VBlank refresh of
 * KEYINPUT, exactly as before. The SDL and --input-script paths are the only
 * other writers of that state, and neither exists in a headless platform
 * build, so this setter is the key source there. */
void display_set_keys(uint16_t pressed);

/* ── seam 3: forced headless render + pixel access ────────────────────────
 * Headless upstream composes only the frames a run keeps (record/screenshot)
 * — "drawing is half a headless run". force_render composes every frame;
 * framebuf returns the composed 240x160 field, ARGB8888 (memory bytes B,G,R,
 * A — the byte order the platform's client swizzle expects). The writer is
 * the machine's thread; the adapter reads it only while that thread is parked
 * at the frame boundary. */
void display_force_render(void);
const uint32_t *display_framebuf(void);

/* Frame-boundary hook: called once per VBlank from display_pace(), after the
 * frame is composed — the one point per frame where an external driver can
 * observe the boundary. Replaces the SDL_Delay pace when set (the platform
 * drives headless; the adapter owns the clock). */
void display_set_pace_hook(void (*fn)(void));

/* ── pre-existing public API the adapter uses (not seams) ──────────────────
 * These are the runtime's own entry points, declared here so the platform
 * core carries no dependency on the tree's header layout. The patch does not
 * touch them; they are the runtime's documented interface. */

/* The runtime's flag parser. The adapter calls it with --headless only — the
 * mode the windowless (GBA_NO_SDL) build requires, since display_init refuses
 * a build without it — and ignores the returned ROM path (seam 1 already
 * loaded the image). */
const char *display_parse_args(int argc, char *argv[]);

/* Run the recompiled game with SoftReset support: calls entry_func in a loop,
 * restarting from the top whenever the game issues a SoftReset. The adapter
 * runs this on the machine's thread (gba_init_bytes must have run first). */
void gba_run(void (*entry_func)(void));

/* Shutdown: flushes the save to its path (none under seam 1), frees the
 * runtime's memory map. The adapter calls it only on a boot path that is
 * about to fail, so a half-built machine does not leak into the refusal. */
void gba_shutdown(void);

/* ── audio-silence diagnostic reads (the engine already exports these; the
 * adapter declares them here so the platform core carries no dependency on the
 * tree's header layout — same rule as the rest of this file). bus_read16 is the
 * runtime's memory read (charges cycles as on hardware); the apu_fifo_* queries
 * are the APU's refill-state accessors (apu.c, carried by gbarecomp-apu.patch).
 * Used only by sim_audio_diag, the additive audio-silence observation. */
uint16_t bus_read16(uint32_t addr);
uint32_t apu_fifo_level(int fifo);
uint32_t apu_fifo_dma_source(int fifo);
int apu_fifo_tracks_timer(int fifo, int timer);

#ifdef __cplusplus
}
#endif
#endif /* PLATFORM_CORE_GBARECOMP_SEAMS_H */
