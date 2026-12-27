# AdvanceWars2GBARecomp

A static recompilation of *Advance Wars 2: Black Hole Rising* (Nintendo /
Intelligent Systems, Game Boy Advance, USA) to C. It targets the USA cartridge
only.

It is built on [gbarecomp](https://github.com/sp00nznet/gbarecomp) (MIT): the
recompiler turns the game's ARM/Thumb code into C, and its cycle-accurate
runtime provides the GBA hardware around it. This repository holds the game
layer — the platform ABI adapter (`platform/core/`), our engine patches, and the
headless session host (`platform/native/`) — plus the build recipe. Two things
are unusual for this title: it has no separate game-port repository on GitHub,
so the recompiler entry points are committed here
(`platform/core/gbarecomp/aw2-entries.txt`), and its 8 MB image needs a longer
build-time patch stack (below) that the prequel does not.

> **You need your own copy of the game.** No ROM, no patch and no generated C is
> in this repository or its releases. Regeneration reads your cartridge image
> and refuses any other.

## Status

The build works end to end. Measured on a clean fetch of the pinned engine:

- `--multi` translation produces **5,457 functions** in 59 generated files (fast,
  because the Phase-6, TU-split and padding patches below are in place); the
  build-time patches, the ABI adapter and the host compile and link into
  `dist/native/session-host.aw2`.
- `session-host.aw2 --boot` boots the machine and announces its build key
  `aw2/abi3/ef3cc89273f9df88/gba-advance-wars-2`, a 240×160 video surface, a
  48,000 Hz / 59.7374 fps timing report, and a first-frame hash.

That is a build and boot proof, not a claim of frame-perfect parity with the
hardware. What the development record supports is in [TESTING.md](TESTING.md).

## The cartridge

| Edition | What you supply | SHA-256 |
|---|---|---|
| USA | *Advance Wars 2: Black Hole Rising* (USA), 8,388,608 bytes, headerless | `ef3cc89273f9df88020f07751ea6306b25c39df01893822fe431550eedf9b134` |

## Quick start

```sh
tools/fetch-sources.sh                                        # engine at the pinned commit
platform/native/build-aw2.sh rom/advance-wars-2-usa.gba       # verify, patch, translate, compile, link, boot
```

The build script applies our engine patches, translates your image, compiles the
generated C headless (`-DGBA_NO_SDL`), links the ABI adapter and the host, then
boots the result to prove it. Full steps and prerequisites are in
[BUILDING.md](BUILDING.md).

## Engine patches

Applied to the pinned gbarecomp tree by `platform/native/build-aw2.sh`,
idempotently (a re-run is a no-op). The first two are shared with the prequel;
the rest address this image's size and layout.

| Patch | What it changes |
|---|---|
| `gbarecomp-seams.patch` | Four runtime seams the platform adapter needs: initialise from an in-memory image, and copy SRAM/snapshot state in and out of opaque buffers |
| `gbarecomp-apu.patch` | A GBA audio runtime: PSG channels, the two Direct Sound DMA FIFOs, a mixer, and an audio snapshot block |
| `gbarecomp-aw2-phase6.patch` | Phase-6 analysis uses hash maps and binary searches instead of an O(n²) scan. Semantics-preserving, ~12× faster; without it this image's analysis runs for hours |
| `gbarecomp-aw2-tu-split.patch` | `translate --func-file-mb` packs `funcs_*.c` at function boundaries by a byte budget, instead of the fixed 100-functions-per-file split that makes one enormous translation unit |
| `gbarecomp-aw2-padding-plug.patch` | A Phase-0 pre-pass marks long runs of one repeated byte as data, so the image's ~1.9 MB of `0xFF` filler is not swept as code |
| `gbarecomp-aw2-segmentation.patch` | `--code-ranges` constrains the sweep to verified code addresses from a range file, marking everything else data before it runs |
| `gbarecomp-aw2-bx-return.patch` | Treats a `BX` through a register that holds a saved link register as a return |
| `gbarecomp-aw2-arm-boundary.patch` | Stops Thumb sweeps at ARM prologues; splits blocks on the ARM/Thumb boundary |
| `gbarecomp-aw2-pointer-boundary.patch` | With a code-range map, keeps literal pools and alignment across entry boundaries |

The patches are the same changes we offer upstream in
[sp00nznet/gbarecomp](https://github.com/sp00nznet/gbarecomp) pull requests.

## Repository map

| Path | What it is |
|---|---|
| `platform/core/` | The platform ABI (`sim_core.h`, `sim_adapter_kit.h`, `host_glue_stubs.h`) and its gbarecomp adapter (`gbarecomp_core.c`, `gbarecomp_seams.h`) |
| `platform/core/gbarecomp/` | The engine patches, the recompiler entry points (`aw2-entries.txt`) and the code-range map (`aw2-code-ranges.txt`) |
| `platform/native/` | The headless session host (`session-host.c`, engine-agnostic) and the build recipe (`build-aw2.sh`) |
| `tools/fetch-sources.sh` | Fetches the pinned engine into `external/` (git-ignored) |
| `tools/check-public.py` | The publication gate (deny-list scan) |
| `external.pins` | The engine commit and the cartridge hashes |

## Licence

Our code is under the PolyForm Noncommercial License 1.0.0 ([LICENSE](LICENSE)).
Third-party components and their licences are listed in
[THIRD_PARTY.md](THIRD_PARTY.md). The game, its content and anything generated
from it belong to their rights holders; this repository grants no rights to them.

*Advance Wars* is a trademark of Nintendo. This is a fan project, not affiliated
with or endorsed by Nintendo or Intelligent Systems.
