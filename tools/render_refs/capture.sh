#!/usr/bin/env bash
# Captures every renderer at a fixed look, from one build, into one folder: one image per renderer,
# named after it. Two builds' folders compare with projv_imgdiff (tools/imgdiff):
#
#   tools/render_refs/capture.sh build  /tmp/refs/before
#   tools/render_refs/capture.sh build2 /tmp/refs/after
#   build/bin/projv_imgdiff /tmp/refs/before /tmp/refs/after
#
# The GPU backend's port (docs/plans/vulkan-backend.md) checks each milestone this way. Run it on an
# idle GPU, nothing else drawing. RENDER_REFS_ONLY=fast,film runs only those.
set -u
build=$(realpath "${1:?usage: capture.sh <build dir> <output dir>}")
mkdir -p "${2:?usage: capture.sh <build dir> <output dir>}"
out=$(realpath "$2")
ex="$build/examples"
only=",${RENDER_REFS_ONLY:-},"
failed=0

# run <name> <example> <seconds> <command...>: runs it in the example's folder, unattended, then
# checks that <name>.tga or <name>.png is in the output folder.
run() {
    local name=$1 example=$2 seconds=$3; shift 3
    if [[ "$only" != ",," && "$only" != *",$name,"* ]]; then return; fi
    rm -f "$out/$name".{tga,png}
    echo "== $name"
    (cd "$ex/$example" && timeout "$seconds" env "$@" > "$out/$name.log" 2>&1)
    local status=$?
    local framed
    for framed in "$out/$name"[-_][0-9]*.tga; do [[ -f "$framed" ]] && mv "$framed" "$out/$name.tga"; break; done
    if [[ -f "$out/$name.tga" || -f "$out/$name.png" ]]; then
        echo "   saved (exit $status)"
    else
        echo "   NO IMAGE (exit $status; $out/$name.log)"
        failed=1
    fi
}

# The basic renderer: the world loader's frame 400.
run basic world_loading 120 WORLD_LOADING_CAPTURE="$out/basic" ./world_loading

# The gallery's four, on its default scene and look: frame 300 of each.
for r in fast film restir-pt pt-reference; do
    run "$r" renderer_gallery 180 GALLERY_CAPTURE_AT=300 ./renderer_gallery --renderer "$r" --capture "$out/$r"
done

# The advanced renderer: frame 240, animation on the frame count, a fixed window.
run advanced advanced_renderer 180 ADVANCED_CAPTURE="$out/advanced" ./advanced_renderer

# The demos' voxel renderer, in Voxel Mayhem's park at a fixed look.
run voxel voxel_mayhem_demo 180 MAYHEM_RENDERER=voxel MAYHEM_LOOK=28,2.5,72,28,4,60 MAYHEM_CAPTURE="$out/voxel" \
    ./voxel_mayhem_demo

# The explosion's night renderer, before the detonation.
run night explosion_demo 180 EXPLOSION_SHOTS=3 EXPLOSION_CAPTURE="$out/night" EXPLOSION_DETONATE=100 EXPLOSION_EXIT=4 \
    ./explosion_demo --map city

# The mountains' and Santa Fe's renderers, once everything has generated.
run mountains mountains 400 MOUNTAINS_CAPTURE="$out/mountains" ./mountains
run santa_fe santa_fe 600 MOUNTAINS_CAPTURE="$out/santa_fe" ./santa_fe

# The scene editor's viewport, at a fixed size on its scripted orbit.
run editor scene_editor 300 EDITOR_BENCH=60 EDITOR_BENCH_SIZE=1280x720 EDITOR_BENCH_CAPTURE="$out/editor.png" \
    ./scene_editor ../scene_previewer/scenes/SmallVox

# The player's UI (RmlUi) over the basic renderer: the menu open, frame 90.
run ui user_interface 120 UI_CAPTURE="$out/ui" ./user_interface

exit $failed
