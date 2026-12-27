#!/usr/bin/env bash
# build-aw2.sh — Advance Wars 2: Black Hole Rising (GBA, USA): translate the
# pinned ROM into C, compile the generated tree + the gbarecomp runtime + the
# platform adapter into dist/native/session-host.aw2, this title's session
# host.
#
# The sequel row to aw1 on the same engine (gbarecomp, sp00nznet, MIT), and
# the build-aw.sh pattern with the AW2 deltas (spike 2026-12-20 §10):
#   - no game repo: aw1's tree holds two clones (the advancewars port + the
#     toolkit) and feeds the port's entries.txt to translate; AW2 has no port
#     repo, so the tree holds ONE clone (gbarecomp) and the entries file is
#     committed platform content — platform/core/gbarecomp/aw2-entries.txt,
#     built from the Eebit/aw2bhr decompilation (which builds the same ROM).
#   - the Phase-6 fix: at the bare ac1176f pin, translating the AW2 ROM hangs
#     ~15 h in Phase 6 (O(n^2) scans over 598K blocks). The semantics-
#     preserving fix (hash maps + binary searches; proven byte-identical on
#     AW1, ~12x faster) is the build-time patch
#     platform/core/gbarecomp/gbarecomp-aw2-phase6.patch, applied below
#     alongside the seams patch. It touches src/analysis.c + src/translate.c;
#     the seams patch touches src/runtime.c + src/display.c + include — no
#     overlap. AW1's build does NOT apply this patch (AW1 translates in ~88 s
#     without it); AW2's build applies BOTH.
#   - the TU-split (budget packing): the legacy funcs_*.c split is a fixed
#     100-functions-per-file, which on AW2 piles the tree into a handful of
#     enormous TUs — the largest measured 634 MB of generated source (see the
#     compile step below), and gcc -O1 had not finished it after 17 minutes
#     (the patch's measurement). The build-time patch
#     platform/core/gbarecomp/gbarecomp-aw2-tu-split.patch adds a byte budget
#     (--func-file-mb) that packs funcs_*.c at function boundaries instead —
#     source-neutral (translate_function resets all per-function state; names
#     are address-based, so each function's emitted C is identical wherever it
#     lands) though not object-neutral (gcc inlines the cpu_* header helpers
#     TU-dependently, so the linked binary differs) and semantically neutral
#     (AW1 lockstep conformance: byte-identical game behavior) — and the
#     translate step below passes --func-file-mb 16 (the verified budget; the
#     ~5.4-minute full-compile measurement used 16). It touches src/main.c +
#     src/translate.c + include/gba/translate.h; AW1's build does NOT apply it.
#   - the padding plug + compiler opt-out: AW2's ROM ends in ~1.9 MB of 0xFF
#     filler; 0xFFFFFFFF decodes as ARM SWI and the SWI handler continues past
#     the call, so in-flight analysis sweeps marched through the whole padding
#     and emitted ~223 monster "functions" of 16-41 MB of C (about half the
#     generated tree, zero references from real code) that gcc could not finish
#     (a 40 MB function exceeded 40 minutes). The build-time patch
#     platform/core/gbarecomp/gbarecomp-aw2-padding-plug.patch adds a Phase-0
#     pre-pass (mark_padding_runs) that marks every run of >=64 identical bytes
#     CODE_DATA before any sweep starts, and generalises the MSVC-only
#     unoptimised-attribute wrapper on huge functions to gcc/clang. Verified:
#     tree 11.4 GB -> 1.41 GB (-86.7%), monsters 223 -> 0, full 230-file
#     compile 230/230 in ~5 min, real code byte-identical (refgraph: 0 changed
#     functions called by real code). It touches src/analysis.c +
#     src/translate.c; AW1's build does NOT apply it.
#   - the segmentation constraint: the padding plug only catches uniform
#     filler; AW2's real data regions are INTERLEAVED (no-op words, data
#     words and sparse code all decode as valid ARM/Thumb), so sweeps still
#     marched through them into monsters — func_08052CA0 (277k lines,
#     0x08015774-0x084A5502) and func_080AE4AC (144k lines, entry inside a
#     data region) among them — which emcc cannot compile at any
#     optimization level (the wasm blocker; gcc tolerates the shape, which
#     is why the native build shipped). The build-time patch
#     platform/core/gbarecomp/gbarecomp-aw2-segmentation.patch adds a second
#     Phase-0 pre-pass (mark_segmentation): the toolkit's new --code-ranges
#     flag loads the title's verified code ranges (platform/core/gbarecomp/
#     aw2-code-ranges.txt — 6,008 code runs, 498,208 bytes, 0x080000C0-
#     0x0808D6DA, independently derived from this ROM with gbarecomp's
#     analyzer (crt0/IrqMain startup through the libgcc runtime stubs) and
#     verified byte-identical 600-frame output against the retired
#     aw2bhr-derived map, ADR 0032) and marks
#     every ROM halfword OUTSIDE them CODE_DATA before any sweep starts, so
#     the descent, the Phase-4 prologue scan and the Phase-4b pointer scan
#     all stop at the code edge instead of decoding data. It touches
#     src/analysis.c + src/main.c + include/gba/analysis.h; AW1's build does
#     NOT apply it.
#   - the saved-LR BX-return fix: AW2's m4a sound driver saves the caller's
#     return address across calls with `MOV r12, lr` and exits via `BX r12`
#     (14 functions in funcs_044.c, func_0806FBD4 through func_0807033C).
#     The translator's THUMB_BX path had no return shape for that idiom and
#     emitted `cpu_bx(r[N]); return;` — the call-dispatch path, which only
#     knows function entry addresses. The saved return address 0x08070897
#     (mid-function continuation) misses bx_table, falls into the ROM
#     interpreter, leaves g_ret=0x0807040D and unwinds the caller's
#     RECOMP_CALLED: the game's thread ends at frame 48. The patch adds a
#     conservative per-function dataflow pass (scan_saved_lr_regs) that emits
#     RECOMP_RETURN for a BX through a register written only by an
#     unconditional MOV rN, lr; genuine indirect calls stay cpu_bx. It touches
#     src/translate.c + include/gba/translate.h. Markers: scan_saved_lr_regs in
#     translate.c and saved_lr_mask in translate.h.
#   - the pointer-boundary fix: Phase 4b's fresh-entry heuristic
#     (thumb_follows_function_end, used for unanalyzed targets reached by code
#     pointers in data) accepted any target within 12 bytes after a function
#     end, ignoring intervening decoded code. A data word 0x0806FD01 in an
#     asset region pointed at 0x0806FD00 — mid-ply_vol (0x0806FCF8-0x0806FD0A),
#     12 bytes after the preceding function's BX r12 at 0x0806FCF4. Phase 4b
#     queued 0x0806FD00 as a fresh entry, analyzed it before ply_vol's BL
#     continuation reached 0x0806FD00, and marked it visited; ply_vol's
#     continuation block stopped there, so func_0806FCF8 lost its tail (the
#     [r1] |= 3 track-volume flag write and BX r12 return) and the dispatch
#     path (jump-table 0x0806FCF9 -> func_0806FCF8) never recomputed channel
#     volume — gameplay audio silence. The patch requires only segmentation
#     DATA (padding/literal pools) between the matched end instruction and the
#     target; decoded code there rejects the fresh entry, so the pointer
#     becomes a late entry once ply_vol is analyzed and Phase 7 duplicates the
#     tail without truncating the host. It touches src/analysis.c.
#     Marker: AW2-POINTER-BOUNDARY in analysis.c.
#   - the ARM-boundary fix: a Thumb sweep decoding the startup ARM bytes at
#     0x08000230 fell through into the ARM function at 0x08000234 and decoded
#     its ARM PUSH 0xE92D00F0 as a bogus 16-bit LSL + DCW 0xE92D; a Thumb
#     branch misdecoded from 0x0800010A landed mid-ARM at 0x0800044E, and
#     Phase 5 split the ARM block 0x0800043C at that non-instruction boundary,
#     decoding a misaligned ARM block whose conditional AND instructions
#     overwrote LR (frame-47 death). The patch makes Thumb analysis stop at a
#     4-byte-aligned ARM prologue (STMDB mask 0xE92Dxxxx) and queue the address
#     CODE_ARM, and makes Phase 5 and Phase 7 split blocks only at instruction
#     boundaries for the block's mode (ARM 4-byte, Thumb 2-byte). It touches
#     src/analysis.c. Marker: AW2-ARM-BOUNDARY in analysis.c.
#   - the adapter's title segment and state identity are parameterized: this
#     script compiles gbarecomp_core.c with -DAW_TITLE_CORE='"aw2"' and
#     -DAW_STATE_IDENTITY='"gba-advance-wars-2"'; the adapter's own defaults
#     (aw1 / gba-advance-wars-1) keep aw1's build byte-identical.
#
# Why this script and not build-core.sh: same reason as aw1 — the machine is
# gbarecomp, not snesrecomp, and build-core.sh's CORE_ROOTS greps are
# snesrecomp-shaped. The adapter (platform/core/gbarecomp/gbarecomp_core.c)
# implements the platform's sim ABI directly over the runtime, and the link is
# against the UNMODIFIED platform/native/session-host.c.
#
# Pipeline:
#   1. verify the ROM digest against external.pins — the gate; the ROM is
#      a build-time input and never a repo file (SC-011).
#   2. apply the platform's seam patch (gbarecomp-seams.patch), the Phase-6
#      fix (gbarecomp-aw2-phase6.patch), the TU-split budget pack
#      (gbarecomp-aw2-tu-split.patch), the padding plug
#      (gbarecomp-aw2-padding-plug.patch), the segmentation constraint
#      (gbarecomp-aw2-segmentation.patch), the saved-LR BX-return fix
#      (gbarecomp-aw2-bx-return.patch), the ARM-boundary fix
#      (gbarecomp-aw2-arm-boundary.patch) and the pointer-boundary fix
#      (gbarecomp-aw2-pointer-boundary.patch) to the pinned gbarecomp tree, all
#      idempotently (marker-gated): the tree the fingerprint records is the
#      PRISTINE one, the patches are committed content.
#   3. build the gbarecomp toolkit (the recompiler binary) from the tree.
#   4. translate: ROM -> gen/. CWD is the tree root so translate's copies
#      (runtime.c, display.c, the gba/ headers, gba_runtime.h) resolve. The
#      committed entries file feeds the analyzer (--entries). This is the long
#      step on AW2: the 8 MB ROM analyzes to ~600K blocks / ~13K functions and
#      the patched Phase 6 takes the translation to minutes (the spike's
#      measured ~18.5 min wall on the measuring box; the bare pin hangs ~15 h).
#   5. compile gen/*.c (headless, -DGBA_NO_SDL — the upstream-supported CI
#      configuration) + the adapter + session-host.c, link with -lm AFTER the
#      objects.
#   Step split for CI: AW2_TRANSLATE_ONLY=1 stops after step 4 — the
#   generate:code job runs exactly the translate step, and build:native's run
#   of this script reuses the gen/ that job's artifact carries.
#
# The -lm finding, the game_entry.c -Dmain rename, and the boot proof all carry
# over from aw1 (see build-aw.sh's header for the reasons; they are properties
# of the engine and the host, not of the title).
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
# Matches the aw2 row's TITLE_TREE (tools/title.sh): one title tree directory
# with ONE clone beneath it — the engine toolkit. (aw1's tree holds two clones;
# AW2 has no game repo — spike 2026-12-20 §10.)
TREE="$ROOT/external/aw2"
GBA_TREE="$TREE/gbarecomp"
OUT="$ROOT/dist/native"
OBJ="$ROOT/build/aw2/native"
GEN="$ROOT/build/aw2/gen"
SEAMS="$ROOT/platform/core/gbarecomp/gbarecomp-seams.patch"
PHASE6="$ROOT/platform/core/gbarecomp/gbarecomp-aw2-phase6.patch"
TU_SPLIT="$ROOT/platform/core/gbarecomp/gbarecomp-aw2-tu-split.patch"
PADDING_PLUG="$ROOT/platform/core/gbarecomp/gbarecomp-aw2-padding-plug.patch"
SEGMENTATION="$ROOT/platform/core/gbarecomp/gbarecomp-aw2-segmentation.patch"
BX_RETURN="$ROOT/platform/core/gbarecomp/gbarecomp-aw2-bx-return.patch"
ARM_BOUNDARY="$ROOT/platform/core/gbarecomp/gbarecomp-aw2-arm-boundary.patch"
POINTER_BOUNDARY="$ROOT/platform/core/gbarecomp/gbarecomp-aw2-pointer-boundary.patch"
APU="$ROOT/platform/core/gbarecomp/gbarecomp-apu.patch"
CODE_RANGES="$ROOT/platform/core/gbarecomp/aw2-code-ranges.txt"
ENTRIES="$ROOT/platform/core/gbarecomp/aw2-entries.txt"

# The tree has to be the fetched one (tools/fetch-sources.sh's aw2 arm): one
# clone under the title tree directory. The fetch leaves the tree exactly as
# pinned — the seams patch, the Phase-6 fix, the TU-split budget pack, the
# padding plug and the segmentation constraint are this script's, applied
# below, and are committed content, so the tree the fingerprint records stays
# the record. The code-ranges file is a build-time input like the entries
# file (derived platform content, provenance in its header).
[ -f "$GBA_TREE/src/runtime.c" ] && [ -f "$ENTRIES" ] && [ -f "$CODE_RANGES" ] || {
  echo "build-aw2: $TREE is not a fetched aw2 tree (or the entries/code-ranges file is missing) — run" >&2
  echo "  tools/fetch-sources.sh" >&2
  exit 1
}

# ── the ROM: the gate ────────────────────────────────────────────────────────
# The image the pins name, verified before anything translates or runs it. The
# sha1 cross-check (the aw2bhr decomp's pinned image — the same image the
# entries file's header names) is a one-liner the operator can run; the digest
# that gates this build is the sha256.
ROM="${AW2_ROM:-${1:-}}"
if [ -z "$ROM" ]; then
  echo "usage: build-aw2.sh <rom.gba>   (or AW2_ROM=/path/to/rom)" >&2
  echo "  the ROM is a build-time input you supply; see" >&2
  echo "  external.pins for the pinned digest." >&2
  exit 1
fi
[ -f "$ROM" ] || { echo "build-aw2: ROM not found: $ROM" >&2; exit 1; }
# translate changes into the engine tree, so the image path must be absolute.
ROM="$(cd "$(dirname "$ROM")" && pwd)/$(basename "$ROM")"

PINS="$ROOT/external.pins"
WANT="$(sed -n 's/^rom_sha256 *= *//p' "$PINS" 2>/dev/null | head -1 | tr -d '[:space:]')"
WANT_SIZE="$(sed -n 's/^rom_size *= *//p' "$PINS" 2>/dev/null | head -1 | tr -d '[:space:]')"
[ -n "$WANT" ] || { echo "build-aw2: $PINS names no rom_sha256" >&2; exit 1; }
SHA="$(sha256sum "$ROM" | cut -d' ' -f1)"
if [ "$SHA" != "$WANT" ]; then
  echo "build-aw2: ROM sha256 $SHA is not the pinned image ($WANT) —" >&2
  echo "  this build translates and runs the image the pins name, and no other." >&2
  exit 1
fi
if [ -n "$WANT_SIZE" ]; then
  SIZE="$(stat -c %s "$ROM" 2>/dev/null || stat -f %z "$ROM")"
  [ "$SIZE" = "$WANT_SIZE" ] || {
    echo "build-aw2: ROM size $SIZE is not the pinned size ($WANT_SIZE)" >&2
    exit 1
  }
fi
echo "build-aw2: ROM verified (sha256 $SHA, the pinned image)"

CC="${CC:-cc}"
mkdir -p "$OUT" "$OBJ" "$GEN"

# ── the patches (idempotent) ────────────────────────────────────────────────
# Eight build-time patches, each marker-gated so a re-run is a no-op:
#  1. the platform's seams + frame-boundary hook (spec 015 FR-005, the same
#     patch aw1's build applies — same engine, same runtime pin). Marker: the
#     first seam function in runtime.c.
#  2. the Phase-6 translate fix (this row's delta): at the bare pin, translating
#     the AW2 ROM hangs ~15 h in Phase 6 (O(n^2) scans over 598K blocks). The
#     fix replaces the scans with hash maps + binary searches — semantics-
#     preserving, proven byte-identical on AW1. Markers: BlockIndexMap in
#     analysis.c and u32_sorted_find in translate.c (both new symbols the patch
#     introduces).
#  3. the TU-split budget pack (this row's second delta): the legacy split
#     writes funcs_*.c at a fixed 100-functions-per-file, which on AW2 piles
#     the tree into a handful of enormous TUs — the largest measured 634 MB
#     (see the compile step below), and gcc -O1 had not finished it after
#     17 minutes. The patch adds g_func_file_budget + the --func-file-mb CLI
#     flag: with a budget set, functions are packed into funcs_*.c at
#     function boundaries under the byte cap — source-neutral (identical
#     emitted C per function) but not object-neutral (gcc inlines the cpu_*
#     header helpers TU-dependently, so the linked binary differs) and
#     semantically neutral (AW1 lockstep conformance). Markers:
#     g_func_file_budget in translate.c and include/gba/translate.h.
#  4. the padding plug + compiler opt-out (this row's third delta): AW2's ROM
#     ends in ~1.9 MB of 0xFF filler; 0xFFFFFFFF decodes as ARM SWI and the
#     SWI handler continues past the call, so in-flight sweeps marched through
#     the padding into ~223 monster "functions" of 16-41 MB of C (about half
#     the generated tree, zero references from real code) that gcc could not
#     finish (a 40 MB function exceeded 40 minutes). The patch adds a Phase-0
#     pre-pass (mark_padding_runs) that marks every run of >=64 identical bytes
#     CODE_DATA before any sweep starts, and generalises the MSVC-only
#     unoptimised-attribute wrapper on huge functions to gcc/clang. Verified:
#     tree 11.4 GB -> 1.41 GB (-86.7%), monsters 223 -> 0, full compile
#     230/230 in ~5 min, real code byte-identical. Markers: mark_padding_runs
#     in analysis.c and optnone in translate.c.
#  5. the segmentation constraint (this row's fourth delta): the padding plug
#     only catches uniform filler; AW2's real data regions are interleaved
#     (no-op words, data words, sparse code — all decode as valid ARM/Thumb),
#     so sweeps still marched through them into monsters (func_08052CA0,
#     277k lines; func_080AE4AC, 144k lines) that emcc cannot compile at any
#     optimization level — the wasm blocker. The patch adds a second Phase-0
#     pre-pass (mark_segmentation) and the toolkit's --code-ranges flag: the
#     title's verified code ranges (aw2-code-ranges.txt — the
#     independently-derived code-range map, ADR 0032: 6,008 runs from the
#     crt0 startup through the libgcc stubs) is loaded;
#     every ROM halfword outside them is then marked CODE_DATA before any
#     sweep starts, so
#     the descent, the Phase-4 prologue scan and the Phase-4b pointer scan
#     stop at the code edge instead of decoding data. Without the flag the
#     pre-pass is a no-op (the pre-patch behaviour). Markers:
#     mark_segmentation in analysis.c and g_code_ranges_path in main.c.
#  6. the saved-LR BX-return fix (this row's fifth delta): the m4a sound-driver
#     functions save LR across calls (`MOV r12, lr` ... `<calls>` ... `BX r12`).
#     The THUMB_BX emitter had no return shape for that idiom, so it emitted
#     `cpu_bx(rN); return;` — the dispatch path, which only knows function
#     entry addresses; the saved return address missed bx_table, fell into the
#     interpreter and left a mismatched g_ret, unwinding the game at frame 48.
#     A conservative per-function dataflow pass (scan_saved_lr_regs) emits
#     RECOMP_RETURN for a BX through a register written only by an
#     unconditional MOV rN, lr. Markers: scan_saved_lr_regs in translate.c and
#     saved_lr_mask in translate.h.
#  7. the ARM-boundary fix (this row's sixth delta): a Thumb sweep crossed
#     into the ARM function at 0x08000234 and decoded its ARM PUSH as 16-bit
#     Thumb, and a bogus Thumb branch target at 0x0800044E made Phase 5 split
#     the ARM block 0x0800043C at a non-instruction boundary, decoding a
#     misaligned ARM block that overwrote LR (frame-47 death). Thumb analysis
#     now stops at a 4-byte-aligned ARM prologue and queues it CODE_ARM, and
#     Phase 5/7 splits only at instruction boundaries for the block's mode.
#     Marker: AW2-ARM-BOUNDARY in analysis.c.
#  8. the pointer-boundary fix (this row's seventh delta): Phase 4b's
#     thumb_follows_function_end heuristic accepted a target within 12 bytes
#     after any function end without checking the intervening bytes, so a data
#     word pointing mid-function (0x0806FD01 -> 0x0806FD00 inside ply_vol)
#     queued a fresh entry at 0x0806FD00. It was analyzed before ply_vol's BL
#     continuation reached it, truncating ply_vol and dropping its volume-flag
#     tail (aw2 gameplay audio silence). The heuristic now requires every
#     halfword between the end instruction and the target to be CODE_DATA
#     (padding/literal pool), rejecting decoded-code interiors so the pointer
#     becomes a late entry and Phase 7 keeps the host whole.
#     Marker: AW2-POINTER-BOUNDARY in analysis.c.
#
# Every apply is POST-VERIFIED by re-reading its marker: `git apply` can exit
# 0 having written nothing — measured 2026-12-21: a git-diff-format patch
# (with an `index <blob>` line) applied from a directory inside a git worktree
# but under a gitignored path is SILENTLY SKIPPED ("Skipped patch …", rc 0);
# the diff -r format all five patches use resolves and applies correctly in the
# same position. The exit code alone proved nothing, so the marker is the
# verdict — a patch that did not land fails the build here, loudly, instead of
# surfacing hours later as a Phase-6 hang (the phase6 case) or a link error.
if grep -q "gba_init_bytes" "$GBA_TREE/src/runtime.c"; then
  echo "build-aw2: seams already present in the gbarecomp tree — skipping seams patch"
else
  (cd "$GBA_TREE" && git apply -p1 "$SEAMS") || {
    echo "build-aw2: the seam patch does not apply to this gbarecomp tree —" >&2
    echo "  the tree is not the pinned revision, or the patch is stale." >&2
    exit 1
  }
  grep -q "gba_init_bytes" "$GBA_TREE/src/runtime.c" || {
    echo "build-aw2: the seam patch reported success but its marker is absent —" >&2
    echo "  git apply wrote nothing (the silent-skip case above); refusing to build an unpatched tree." >&2
    exit 1
  }
  echo "build-aw2: seam patch applied to the gbarecomp tree (marker verified)"
fi
# 1b. the APU patch (GBA audio, increment 1): apu.c — PSG ch1-4, DMA-sound
#     FIFOs, mixer, snapshot block + the GBA_SNAPSHOT_FORMAT bump — applied
#     right after the seams and BEFORE the aw2-specific patches below, so
#     translate.c is at the same state (pristine + seams) the aw1 tree is at
#     when its build applies the one shared apu patch. The aw2 patches below
#     touch analysis.c / main.c / translate.h and the translate.c function-
#     packing regions, not the runtime_files/sub_headers copy lists or the
#     generated CMakeLists source list (apu.c) the apu patch edits, so the
#     stack composes (re-checked 2026-12-27 for the pr/apu 059ac5b patch: the
#     tree this order produces is identical to applying apu last). Marker: the
#     apu_init call the patch adds to runtime.c; apply is POST-VERIFIED by
#     re-reading the marker (the git-apply silent-skip lesson above).
if grep -q "apu_init" "$GBA_TREE/src/runtime.c"; then
  echo "build-aw2: APU patch already present in the gbarecomp tree — skipping APU patch"
else
  (cd "$GBA_TREE" && git apply -p1 "$APU") || {
    echo "build-aw2: the APU patch does not apply to this gbarecomp tree —" >&2
    echo "  the tree is not the pinned revision, or the patch is stale." >&2
    exit 1
  }
  grep -q "apu_init" "$GBA_TREE/src/runtime.c" || {
    echo "build-aw2: the APU patch reported success but its marker is absent —" >&2
    echo "  git apply wrote nothing (the silent-skip case above); refusing to build without APU." >&2
    exit 1
  }
  echo "build-aw2: APU patch applied to the gbarecomp tree (marker verified)"
fi
if grep -q "BlockIndexMap" "$GBA_TREE/src/analysis.c" && grep -q "u32_sorted_find" "$GBA_TREE/src/translate.c"; then
  echo "build-aw2: Phase-6 fix already present in the gbarecomp tree — skipping phase6 patch"
else
  (cd "$GBA_TREE" && git apply -p1 "$PHASE6") || {
    echo "build-aw2: the Phase-6 patch does not apply to this gbarecomp tree —" >&2
    echo "  the tree is not the pinned revision, or the patch is stale." >&2
    exit 1
  }
  grep -q "BlockIndexMap" "$GBA_TREE/src/analysis.c" && grep -q "u32_sorted_find" "$GBA_TREE/src/translate.c" || {
    echo "build-aw2: the Phase-6 patch reported success but its markers are absent —" >&2
    echo "  git apply wrote nothing (the silent-skip case above); refusing to build an unpatched tree —" >&2
    echo "  the unpatched toolkit hangs ~15 h in Phase 6 on this ROM." >&2
    exit 1
  }
  echo "build-aw2: Phase-6 patch applied to the gbarecomp tree (markers verified)"
fi
if grep -q "g_func_file_budget" "$GBA_TREE/src/translate.c" && grep -q "g_func_file_budget" "$GBA_TREE/include/gba/translate.h"; then
  echo "build-aw2: TU-split budget pack already present in the gbarecomp tree — skipping tu-split patch"
else
  (cd "$GBA_TREE" && git apply -p1 "$TU_SPLIT") || {
    echo "build-aw2: the TU-split patch does not apply to this gbarecomp tree —" >&2
    echo "  the tree is not the pinned revision, or the patch is stale (it was cut" >&2
    echo "  on the Phase-6-applied tree — the order above is the order it needs)." >&2
    exit 1
  }
  grep -q "g_func_file_budget" "$GBA_TREE/src/translate.c" && grep -q "g_func_file_budget" "$GBA_TREE/include/gba/translate.h" || {
    echo "build-aw2: the TU-split patch reported success but its markers are absent —" >&2
    echo "  git apply wrote nothing (the silent-skip case above); refusing to build an" >&2
    echo "  unsplit toolkit — the legacy split's largest TU does not finish compiling." >&2
    exit 1
  }
  echo "build-aw2: TU-split patch applied to the gbarecomp tree (markers verified)"
fi
if grep -q "mark_padding_runs" "$GBA_TREE/src/analysis.c" && grep -q "optnone" "$GBA_TREE/src/translate.c"; then
  echo "build-aw2: padding plug already present in the gbarecomp tree — skipping padding-plug patch"
else
  (cd "$GBA_TREE" && git apply -p1 "$PADDING_PLUG") || {
    echo "build-aw2: the padding-plug patch does not apply to this gbarecomp tree —" >&2
    echo "  the tree is not the pinned revision, or the patch is stale (it was cut" >&2
    echo "  on the Phase-6 + TU-split-applied tree — the order above is the order it needs)." >&2
    exit 1
  }
  grep -q "mark_padding_runs" "$GBA_TREE/src/analysis.c" && grep -q "optnone" "$GBA_TREE/src/translate.c" || {
    echo "build-aw2: the padding-plug patch reported success but its markers are absent —" >&2
    echo "  git apply wrote nothing (the silent-skip case above); refusing to build an" >&2
    echo "  unplugged toolkit — the padding sweeps decode into ~223 monster functions." >&2
    exit 1
  }
  echo "build-aw2: padding-plug patch applied to the gbarecomp tree (markers verified)"
fi
if grep -q "mark_segmentation" "$GBA_TREE/src/analysis.c" && grep -q "g_code_ranges_path" "$GBA_TREE/src/main.c"; then
  echo "build-aw2: segmentation constraint already present in the gbarecomp tree — skipping segmentation patch"
else
  (cd "$GBA_TREE" && git apply -p1 "$SEGMENTATION") || {
    echo "build-aw2: the segmentation patch does not apply to this gbarecomp tree —" >&2
    echo "  the tree is not the pinned revision, or the patch is stale (it was cut" >&2
    echo "  on the Phase-6 + TU-split + padding-plug-applied tree — the order above" >&2
    echo "  is the order it needs)." >&2
    exit 1
  }
  grep -q "mark_segmentation" "$GBA_TREE/src/analysis.c" && grep -q "g_code_ranges_path" "$GBA_TREE/src/main.c" || {
    echo "build-aw2: the segmentation patch reported success but its markers are absent —" >&2
    echo "  git apply wrote nothing (the silent-skip case above); refusing to build an" >&2
    echo "  unsegmented toolkit — the data-as-code monsters reach emcc again." >&2
    exit 1
  }
  echo "build-aw2: segmentation patch applied to the gbarecomp tree (markers verified)"
fi
if grep -q "scan_saved_lr_regs" "$GBA_TREE/src/translate.c" && \
   grep -q "saved_lr_mask" "$GBA_TREE/include/gba/translate.h"; then
  echo "build-aw2: saved-LR BX-return fix already present in the gbarecomp tree — skipping bx-return patch"
else
  (cd "$GBA_TREE" && git apply -p1 "$BX_RETURN") || {
    echo "build-aw2: the saved-LR BX-return patch does not apply to this gbarecomp tree —" >&2
    echo "  the tree is not the pinned revision, or the patch is stale (it was cut" >&2
    echo "  on the Phase-6 + TU-split + padding-plug + segmentation-applied tree — the" >&2
    echo "  order above is the order it needs)." >&2
    exit 1
  }
  grep -q "scan_saved_lr_regs" "$GBA_TREE/src/translate.c" && \
  grep -q "saved_lr_mask" "$GBA_TREE/include/gba/translate.h" || {
    echo "build-aw2: the saved-LR BX-return patch reported success but its markers are absent —" >&2
    echo "  git apply wrote nothing (the silent-skip case above); refusing to build without" >&2
    echo "  the saved-LR return fix — the m4a sound-driver BX-r12 idioms would fall through" >&2
    echo "  cpu_bx and unwind the game at frame 48." >&2
    exit 1
  }
  echo "build-aw2: saved-LR BX-return patch applied to the gbarecomp tree (markers verified)"
fi
if grep -q "AW2-ARM-BOUNDARY" "$GBA_TREE/src/analysis.c"; then
  echo "build-aw2: ARM-boundary fix already present in the gbarecomp tree — skipping arm-boundary patch"
else
  (cd "$GBA_TREE" && git apply -p1 "$ARM_BOUNDARY") || {
    echo "build-aw2: the ARM-boundary patch does not apply to this gbarecomp tree —" >&2
    echo "  the tree is not the pinned revision, or the patch is stale (it was cut" >&2
    echo "  on the Phase-6 + TU-split + padding-plug + segmentation-applied tree — the" >&2
    echo "  order above is the order it needs)." >&2
    exit 1
  }
  grep -q "AW2-ARM-BOUNDARY" "$GBA_TREE/src/analysis.c" || {
    echo "build-aw2: the ARM-boundary patch reported success but its marker is absent —" >&2
    echo "  git apply wrote nothing (the silent-skip case above); refusing to build without" >&2
    echo "  the ARM-boundary fix — Thumb sweeps would misdecode ARM routines and the" >&2
    echo "  game dies at frame 47 (split at 0x0800044E) and frame 98 (0x08000234)." >&2
    exit 1
  }
  echo "build-aw2: ARM-boundary patch applied to the gbarecomp tree (marker verified)"
fi
if grep -q "AW2-POINTER-BOUNDARY" "$GBA_TREE/src/analysis.c"; then
  echo "build-aw2: pointer-boundary fix already present in the gbarecomp tree — skipping pointer-boundary patch"
else
  (cd "$GBA_TREE" && git apply -p1 "$POINTER_BOUNDARY") || {
    echo "build-aw2: the pointer-boundary patch does not apply to this gbarecomp tree —" >&2
    echo "  the tree is not the pinned revision, or the patch is stale (it was cut" >&2
    echo "  on the Phase-6 + TU-split + padding-plug + segmentation + bx-return +" >&2
    echo "  arm-boundary-applied tree — the order above is the order it needs)." >&2
    exit 1
  }
  grep -q "AW2-POINTER-BOUNDARY" "$GBA_TREE/src/analysis.c" || {
    echo "build-aw2: the pointer-boundary patch reported success but its marker is absent —" >&2
    echo "  git apply wrote nothing (the silent-skip case above); refusing to build without" >&2
    echo "  the pointer-boundary fix — a mid-function pointer would truncate ply_vol" >&2
    echo "  and drop its volume-flag tail (aw2 gameplay audio silence)." >&2
    exit 1
  }
  echo "build-aw2: pointer-boundary patch applied to the gbarecomp tree (marker verified)"
fi

# ── the toolkit: the recompiler binary (ROM -> C) ──────────────────────────────
# The seven toolkit translation units (the same list build-aw.sh compiles: the
# game's own CMakeLists lists exactly these for the gbarecomp binary; the
# runtime and display are NOT toolkit sources — they are copied into gen/ by
# translate). The Phase-6 fix and the padding plug touch analysis.c and
# translate.c; the TU-split patch touches main.c, translate.c and
# include/gba/translate.h; the segmentation constraint touches analysis.c,
# main.c and include/gba/analysis.h — all in this list (and the header the
# toolkit compiles against), so the toolkit this script builds IS the patched
# one.
TOOLKIT="$OBJ/gbarecomp"
TOOLKIT_SRCS=(main rom arm thumb disasm analysis translate)
for s in "${TOOLKIT_SRCS[@]}"; do
  [ -f "$GBA_TREE/src/$s.c" ] || { echo "build-aw2: toolkit source missing: $s.c" >&2; exit 1; }
done
TOOLKIT_OBJS=()
for s in "${TOOLKIT_SRCS[@]}"; do
  o="$OBJ/toolkit-$s.o"
  "$CC" -O2 -std=gnu11 -w -I"$GBA_TREE/include" -c "$GBA_TREE/src/$s.c" -o "$o" \
    || { echo "build-aw2: toolkit compile failed: $s.c" >&2; exit 1; }
  TOOLKIT_OBJS+=("$o")
done
"$CC" "${TOOLKIT_OBJS[@]}" -o "$TOOLKIT" || { echo "build-aw2: toolkit link failed" >&2; exit 1; }
echo "build-aw2: toolkit built"

# ── translate: ROM -> gen/ ─────────────────────────────────────────────────────
# CWD is the gbarecomp tree root: translate copies runtime.c and display.c from
# src/ (relative paths "src/%s", "../src/%s", "../../src/%s") and the gba/
# headers from include/ into gen/, so the patched copies are the ones the
# generated tree compiles — which is why the patches above must precede this.
# The entries file (committed platform content: 33 addresses mapped from the
# aw2bhr decomp — init callbacks, BIOS wrappers, task slots) feeds the analyzer
# as designed; there is no game repo to take it from. The code-ranges file
# (independently derived from the ROM with gbarecomp's analyzer, ADR 0032;
# the retired aw2bhr map) is the segmentation constraint — every ROM byte outside the verified code ranges is
# data (mark_segmentation, Phase 0). gen/ is a build artefact: never
# committed, never inside the tree fingerprint.
if [ -f "$GEN/game_entry.c" ] && [ "${AW2_REGEN:-0}" != "1" ]; then
  echo "build-aw2: reusing existing gen/ (AW2_REGEN=1 to re-translate)"
else
  echo "build-aw2: translating ROM -> gen/ (minutes on the measuring box — the 8 MB ROM analyzes to ~600K blocks; the unpatched Phase 6 hangs ~15 h)..."
  rm -rf "$GEN"
  mkdir -p "$GEN"
  # --func-file-mb 16: the TU-split budget — the verified value (the ~5.4-min
  # full-compile measurement used 16; 32 was the provisional first guess).
  # 0 or absent keeps the legacy split.
  (cd "$GBA_TREE" && "$TOOLKIT" translate "$ROM" -o "$GEN" --multi \
     --func-file-mb 16 --entries "$ENTRIES" --code-ranges "$CODE_RANGES") \
    || { echo "build-aw2: translate failed" >&2; exit 1; }
  [ -f "$GEN/game_entry.c" ] || { echo "build-aw2: translate produced no gen/" >&2; exit 1; }
  echo "build-aw2: gen/ built ($(ls "$GEN"/funcs_*.c 2>/dev/null | wc -l) function files)"
fi

# CI step split: the generate:code job runs ONLY this step —
# AW2_TRANSLATE_ONLY=1 stops after the translate, leaving gen/ for the
# build:native job's run of this same script (which reuses gen/ when present,
# the check above). One script, two pipeline stages, no second codepath.
if [ "${AW2_TRANSLATE_ONLY:-0}" = "1" ]; then
  echo "build-aw2: AW2_TRANSLATE_ONLY=1 — translate step done; gen/ is at $GEN (build:native compiles it)"
  exit 0
fi

# ── compile the generated tree (headless) ──────────────────────────────────────
# The tree's own flags (gen/CMakeLists.txt's non-MSVC branch): -O1, plus the
# warning suppressions for the huge generated TUs. -DGBA_NO_SDL is the
# upstream-supported headless configuration — the one a session host wants.
# game_entry.c carries the desktop main; -Dmain renames it away (see header) so
# session-host's main is the one that links. Globbed, not listed: gen/ was just
# written by translate, so *.c IS the generated set (plus translate's own
# runtime.c/display.c copies).
GEN_FLAGS="-O1 -std=gnu11 -DGBA_NO_SDL -Wno-unused-label -Wno-pointer-to-int-cast"
# Parallel — memory-aware, and the one place this script departs from
# build-aw.sh's plain one-job-per-core, because AW2's generated tree is not
# aw1-shaped: 55 of its ~200 TUs are over 50 MB and the largest is 634 MB
# (a recompiled function family, ~100x aw1's biggest TU). Measured 2026-12-21
# on this box: cc1 peak on the largest TU ~0.8 GB at -O1 (and climbing) —
# one job per core would put a 20+ TU burst, several of them 600 MB class,
# in flight at once, and the box's free memory does not absorb that (10 GB
# available under the inference workload; an OOM here takes the neighbours
# with it). So: jobs = min(nproc, max(1, MemAvailable_GB / 2)) — 2 GB is the
# per-job estimate (the measured peak, rounded up for the optimisation phase
# and for a CI box whose memory this script cannot see; where MemAvailable
# is unreadable the cap falls back to nproc, aw1's behaviour). On a 4-core
# CI runner the cap is nproc anyway. Each TU is independent; xargs exits 123
# if any failed, which `set -e` (and pipefail) turn into a stop. Object names
# are deterministic (gen-<base>.o), so the link list is reconstructed from the
# same glob.
JOBS="$(nproc)"
MEM_AVAIL_KB="$(awk '/^MemAvailable:/{print $2}' /proc/meminfo 2>/dev/null || echo 0)"
if [ "${MEM_AVAIL_KB:-0}" -gt 0 ] 2>/dev/null; then
  MEM_JOBS=$(( MEM_AVAIL_KB / 2097152 ))
  if [ "$MEM_JOBS" -lt 1 ]; then MEM_JOBS=1; fi
  if [ "$MEM_JOBS" -lt "$JOBS" ]; then JOBS="$MEM_JOBS"; fi
fi
export CC OBJ GEN GEN_FLAGS
compile_gen() {
  local f="$1" b o extra
  b="$(basename "$f" .c)"
  o="$OBJ/gen-$b.o"
  extra=""
  [ "$b" = "game_entry" ] && extra="-Dmain=aw_game_entry_desktop"
  # shellcheck disable=SC2086
  "$CC" $GEN_FLAGS $extra -I"$GEN" -c "$f" -o "$o" \
    || { echo "build-aw2: compile failed: $b.c" >&2; exit 1; }
}
export -f compile_gen
printf '%s\n' "$GEN"/*.c | xargs -P "$JOBS" -I{} bash -c 'compile_gen "$@"' _ {}
GEN_OBJS=()
for f in "$GEN"/*.c; do GEN_OBJS+=("$OBJ/gen-$(basename "$f" .c).o"); done
echo "build-aw2: gen tree compiled (${#GEN_OBJS[@]} objects, -P$JOBS)"

# ── the adapter and the session host ────────────────────────────────────────────
# The adapter replaces sim_core.c for this title; AW_HOST_GLUE satisfies the
# three snesrecomp-era externs session-host.c declares (g_ram, RtlGetPadState,
# RtlPlayerCount) for the native link. The two title defines are this row's
# delta: the adapter's title segment and state identity are parameterized
# (#ifndef guards, defaults aw1's pair — byte-identical), and this build names
# the sequel's: aw2 for the key's first segment (the relay's invariant is
# gameId == TITLE_CORE == the key's first segment) and gba-advance-wars-2 for
# the identity — the record platform/core/snapshot-key.txt's aw2 line takes is
# the announcement the boot proof below prints, never these strings.
# session-host.c is engine-agnostic — it drives the sim ABI and nothing else —
# and links unmodified.
HOST_FLAGS="-O2 -std=gnu11 -DNDEBUG"
"$CC" $HOST_FLAGS -pthread -I"$ROOT/platform/core" -I"$ROOT/platform/core/gbarecomp" \
  -DAW_HOST_GLUE \
  -DAW_TITLE_CORE='"aw2"' \
  -DAW_STATE_IDENTITY='"gba-advance-wars-2"' \
  -c "$ROOT/platform/core/gbarecomp/gbarecomp_core.c" -o "$OBJ/adapter.o" \
  || { echo "build-aw2: adapter compile failed" >&2; exit 1; }
"$CC" $HOST_FLAGS -I"$ROOT/platform/core" \
  -c "$ROOT/platform/native/session-host.c" -o "$OBJ/session-host.o" \
  || { echo "build-aw2: session-host compile failed" >&2; exit 1; }

# ── link: -lm AFTER every object (the aw1 finding, carried over) ────────────────
# Single-pass ld resolves left to right: the gen objects reference sincosf /
# atan2, so -lm must follow them. -pthread for the adapter's machine thread.
"$CC" "${GEN_OBJS[@]}" "$OBJ/session-host.o" "$OBJ/adapter.o" -lm -pthread \
  -o "$OUT/session-host.aw2" || { echo "build-aw2: link failed" >&2; exit 1; }
printf 'aw2 host built: %s\n' "$OUT/session-host.aw2"

# ── build-time proof: boot and announce the build key ───────────────────────────
# SC-002/SC-005: the host boots the machine, runs one frame, and announces its
# build key (aw2/abi3/<rom16>/<identity>), the geometry it reports, the frame
# rate, and the first frame's hash. The state-identity segment of the key is
# recorded from THIS announcement, never transcribed — it is the value
# platform/core/snapshot-key.txt's aw2 line takes.
echo "proof: booting $OUT/session-host.aw2 --rom $ROM --boot"
"$OUT/session-host.aw2" --rom "$ROM" --boot