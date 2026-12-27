# Building

Everything here runs from the repository root. There is one build step; the
script drives the whole pipeline (fetch, apply patches, translate, compile,
link, boot).

## 1. Prerequisites

| For | Needs |
|---|---|
| Fetching | git, network access to the public URL in `external.pins` |
| Building | a C compiler (`cc`, gcc or clang, C11/gnu11); `make` is not required (the script calls the compiler directly) |

No SDL is needed: the generated tree is built headless (`-DGBA_NO_SDL`).

## 2. Fetch the engine

```sh
tools/fetch-sources.sh
```

This clones gbarecomp (the recompiler + runtime) into `external/aw2/gbarecomp`
(ignored by git) and checks out the pinned commit. The build-time patches in
`platform/core/gbarecomp/` are applied over it by the build script.

## 3. Put your cartridge image in `rom/`

See [`rom/README.md`](rom/README.md) for the digests. The build verifies the
image's SHA-256 (and size) against `external.pins` and stops on a mismatch.

## 4. Build and boot

```sh
platform/native/build-aw2.sh rom/advance-wars-2-usa.gba
```

This:

1. verifies the image against `external.pins`;
2. applies the engine patches in `platform/core/gbarecomp/` — the two shared with
   the prequel (`gbarecomp-seams.patch`, `gbarecomp-apu.patch`) and the seven
   AW2-specific ones (`gbarecomp-aw2-*.patch`) — to the pinned engine
   (idempotent), and builds the recompiler from it;
3. translates the ROM into `build/aw2/gen/` (package `--func-file-mb 16`;
   `--code-ranges` from `aw2-code-ranges.txt`; `--entries` from
   `aw2-entries.txt`) — ~5,457 functions;
4. compiles the generated C headless, plus the ABI adapter
   (`platform/core/gbarecomp/gbarecomp_core.c`) and the host
   (`platform/native/session-host.c`), and links `dist/native/session-host.aw2`;
5. boots it once (`--boot`), which prints the build key, the video geometry, the
   frame rate and a first-frame hash.

The generated C in `build/` and the host in `dist/` are derived from your ROM:
never commit or share them (both are git-ignored).

`AW2_TRANSLATE_ONLY=1` stops after the translate step. `AW2_ROM=/path` supplies
the image instead of the argument.

## Tested from a clean fetch

On 2026-12-27, from a clean clone: `tools/fetch-sources.sh` then
`platform/native/build-aw2.sh` on the USA image. Translation produced 5,457
functions in 59 files; the build linked; `--boot` reported build key
`aw2/abi3/ef3cc89273f9df88/gba-advance-wars-2`, a 240×160 surface, 59.7374 fps.
