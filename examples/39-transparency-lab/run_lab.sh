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
