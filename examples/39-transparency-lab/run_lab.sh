#!/usr/bin/env bash
# Runs every lab measurement: the correctness checks, then the benches. Output in lab_results/.
# Run from build-fast/examples/transparency_lab. Needs the GPU to itself (nothing else rendering).
set -u
cd "$(dirname "$0")"
out=lab_results
mkdir -p "$out"
run() {   # name, args...
    local name=$1; shift
    echo "== $name: $*"
    ./transparency_lab "$@" > "$out/$name.log" 2>&1
    echo "   exit $?"
    grep -E "CHECK|BENCH|SHADER|error|ERROR" "$out/$name.log" | sed 's/^.*\] //' | tee "$out/$name.txt"
}
run check-mixed-16    --check --map mixed   --out "$out/cap-mixed-16"
run check-mixed-64    --check --map mixed   --budget 64 --out "$out/cap-mixed-64"
run check-panes-16    --check --map panes   --out "$out/cap-panes-16"
run check-volumes-16  --check --map volumes --out "$out/cap-volumes-16"
run bench-none        --bench --map none
run bench-mixed-opaque --bench --map mixed --opaque
run bench-mixed       --bench --map mixed
run bench-volumes     --bench --map volumes
run bench-panes       --bench --map panes
run bench-mixed-stoch --bench --map mixed --stochastic
# The ocean: one grid volume, the same cut into 16 / ~900 loose components, objects standing in the water.
run check-ocean       --check --map ocean --out "$out/cap-ocean"
run check-ocean-split --check --map ocean --split 256 --out "$out/cap-ocean-split"
run check-ocean-obj   --check --map ocean --objects --out "$out/cap-ocean-obj"
run bench-ocean       --bench --map ocean
run bench-ocean-cell64 --bench --map ocean --cell 64
run bench-ocean-split --bench --map ocean --split 256
run bench-ocean-split64 --bench --map ocean --split 64
run bench-ocean-obj   --bench --map ocean --objects
run bench-ocean-opaque --bench --map ocean --opaque
