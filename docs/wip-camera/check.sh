#!/bin/bash
# check.sh BIN VIEW ROUTE...: play routes with a build, print its camera faults. ROM=path to the ROM.
B=$(realpath "$1"); V=$2; shift 2; T=$(realpath "$(dirname "$0")/../../port/tools/cameracheck.py")
for r in "$@"; do r=$(realpath "$r"); d=$(mktemp -d); (cd "$d" && VIEWDEBUG=1 MMZ_ROM=$ROM timeout 115 "$B" --headless --route "$r" --view "$V" --rom "$ROM" > log 2>&1
echo "## $(basename "$r") $V"; python3 "$T" -v 3 --log log | cut -c1-260); done
