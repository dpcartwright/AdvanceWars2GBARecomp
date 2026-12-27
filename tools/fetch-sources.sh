#!/usr/bin/env bash
# Fetch the pinned external sources into external/ (git-ignored), from external.pins.
# Usage: tools/fetch-sources.sh [name...]   (default: gbarecomp)
# Needs: bash, git, network access to the public URL in external.pins. No ROM.
#
#   gbarecomp   the engine (recompiler + runtime) -> external/aw2/gbarecomp.
#               The build-time patches in platform/core/gbarecomp/ are applied
#               over it by platform/native/build-aw2.sh, not here.
#
# There is no game port repo for this title: the recompiler entry points are
# committed at platform/core/gbarecomp/aw2-entries.txt.
# Pins are full commit SHAs; a checkout already at the pin is left alone.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
names=("$@"); [ ${#names[@]} -gt 0 ] || names=(gbarecomp)
declare -A slug=([gbarecomp]=external/aw2/gbarecomp)
for n in "${names[@]}"; do
  spec=$(sed -n "s/^${n} = //p" external.pins)
  [ -n "$spec" ] || { echo "no pin for $n in external.pins" >&2; exit 1; }
  url=${spec%#*}; ref=${spec#*#}
  dir=${slug[$n]:-external/$n}
  if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD)" = "$ref" ]; then
    echo "$n: at $ref"; continue
  fi
  [ -d "$dir/.git" ] || git clone -q --filter=blob:none --no-checkout "$url" "$dir"
  git -C "$dir" fetch -q origin "$ref" 2>/dev/null || git -C "$dir" fetch -q origin
  git -C "$dir" -c advice.detachedHead=false checkout -q "$ref"
  echo "$n: checked out $(git -C "$dir" rev-parse HEAD)"
done
