# Testing

What is proven about this tree, and what is not.

## Proven

- **Builds from a clean fetch.** `tools/fetch-sources.sh` then
  `platform/native/build-aw2.sh` on the USA image: the nine-patch engine build,
  translation (5,457 functions in 59 files), compilation, and link all succeed.
- **Boots.** `session-host.aw2 --boot` returns `boot ok` and reports build key
  `aw2/abi3/ef3cc89273f9df88/gba-advance-wars-2`, a 240×160 surface, a
  48,000 Hz / 59.7374 fps timing report, and a first-frame hash.

## Not proven here

- **No deterministic gate with recorded expected hashes is published yet.** The
  first-frame hash a given build prints depends on the compiler and target.
- **No frame-parity or gameplay-completion claim.** A booting host is not a
  claim that every scene renders or plays identically to the hardware.

The engine's own conformance and translation behaviour is documented in
gbarecomp's repository; report translation faults there or in an issue here.
