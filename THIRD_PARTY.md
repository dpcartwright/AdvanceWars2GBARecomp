# Third-party components

Nothing third-party is vendored in this repository. These are fetched or
supplied at build time:

| Component | Licence | How it is used |
|---|---|---|
| [gbarecomp](https://github.com/sp00nznet/gbarecomp) (recompiler and runtime) by sp00nznet | MIT | Fetched by `tools/fetch-sources.sh` into `external/` at the commit in `external.pins`; our patches in `platform/core/gbarecomp/` modify it |
| a C compiler and libc | their own licences | Installed by you |

The engine is MIT-licensed. Our own code — the ABI adapter, the host and the
patches — is under the PolyForm Noncommercial License 1.0.0 ([LICENSE](LICENSE)).

This title has no separate game-port repository; the recompiler entry points
(`aw2-entries.txt`) and the code-range map (`aw2-code-ranges.txt`) are committed
here as build inputs.

The game itself, and everything generated from it (`build/`, `dist/`, saves),
belongs to its rights holders. This repository grants no rights to the game.
