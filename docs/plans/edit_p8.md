# Phase 8 — Persistence (writeComposeToDisk)

**Status: partly built; finishing proposed (2026-12-06).** Writing a Scene to disk is built as
`utils::saveComposeToDisk`; per-mutability write-back is not, and is redesigned rather than built as
written below. See [Finishing (2026-12-06)](#finishing-2026-12-06). Everything above that section
is the original design, kept as written.

## Goal

Add the ability to write a runtime `Scene` back to disk as a compose folder
(compose.json + .data files). Honor mutability policies: Locked = skip,
Direct = write in-place, Copy = write new file. Preserve the hierarchical
component tree structure.

Also harden the GPU incremental upload path and fix any rough edges from P6/P7
before the team builds on top of them.

Depends on P6 (hierarchical component tree) and P7 (EditingPolicy).

## What exists (before P8)

- `loadComposeFromDisk` is complete (P6 rewrite).
- `EditingPolicy` carries mutability per component (P7).
- `SceneDiff` reports what changed after edits (P7).
- `writeDataFile` exists (`compose_io.cpp`) — writes a single .data file.
- `flushSceneUpdates` exists for incremental GPU upload (Phase 5).

## What's missing

1. `writeComposeToDisk(Scene&, std::string path, EditingPolicy&)` — the
   top-level persist function.
2. Policy-driven write behavior: Locked = skip, Direct = write source in
   place, Copy = write new file + update sourcePath.
3. Tree structure reconstruction — write compose.json with asset hierarchy
   from the component tree.
4. Round-trip correctness: load → edit → save → reload produces an identical
   tree (handles will differ, but structure/names/transforms/geometry match).
5. `flushSceneUpdates` hardening from the P5 "TODO" (only needed if the P5
   implementation left edge cases).

## Sub-phases

### P8.1 — writeComposeToDisk top-level (compose_io.h, compose_io.cpp)

**Files:** `include/utils/compose_io.h`, `src/utils/compose_io.cpp`

**P8.1a — Declare in compose_io.h**

```cpp
/**
 * Write a Scene back to disk as a compose folder. Creates or overwrites:
 *   folder/compose.json          — component tree with hierarchy
 *   folder/<name>.data           — one .data file per unique source
 *   folder/<name>_<fork>.data    — new .data files for Copy-forked components
 *
 * @param scene    The scene to write.
 * @param folderPath The folder to write into (must exist or be creatable).
 * @param policy   The editing policy (controls Locked/Direct/Copy behavior).
 * @return true on success, false on error.
 */
bool writeComposeToDisk(const Scene& scene, const std::string& folderPath,
                        const EditingPolicy& policy);
```

**P8.1b — Implementation overview**

```cpp
bool writeComposeToDisk(const Scene& scene, const std::string& folderPath,
                        const EditingPolicy& policy) {
    // 1. Collect unique source .data files and their write-back status.
    //    (Direct = overwrite original; Copy = write new file;
    //     Locked = skip)
    struct DataWriteAction {
        std::string originalPath;      // absolute path from load
        std::string writePath;         // where to write (original or new)
        DataFile    data;              // to be written
        bool        isNewFile;         // true if Copy-forked (new path)
    };
    std::vector<DataWriteAction> writeActions;

    // 2. Walk the component tree. For each Data component:
    //    a. Skip if Locked (no persist).
    //    b. Direct: rebuild DataFile from current chunks, write to original path.
    //    c. Copy: rebuild DataFile, write to new path (append _fork to stem).

    // 3. Write compose.json by walking the component tree (P8.2).

    // 4. Execute data writes.
    for (const auto& action : writeActions) {
        // Ensure directory exists
        std::filesystem::create_directories(
            std::filesystem::path(action.writePath).parent_path());
        writeDataFile(action.writePath, action.data);
    }

    return true;
}
```

**P8.1c — Rebuild DataFile from component state**

For a Chunk component (single block):

```cpp
DataFile rebuildDataFile(const Scene& scene, ComponentHandle h) {
    const ComponentRecord& rec = scene.components[h];
    Chunk chunk = scene.chunks[rec.chunkHandle];
    GeometryBlob& blob = scene.geometryPool[chunk.geometryPoolIndex];

    DataFile df;
    df.version = 1;
    df.resolution = chunk.header.resolution;
    df.voxelScale = chunk.header.voxelScale;
    df.hasVoxelTypeData = !blob.voxelTypeData.empty();

    DataBlock block;
    block.gridX = 0; block.gridY = 0; block.gridZ = 0;
    block.geometry = blob.geometry;
    block.voxelTypeData = blob.voxelTypeData;
    df.blocks.push_back(std::move(block));

    return df;
}
```

For a Grid component (multi-block): iterate `grid.cellToChunk`, rebuild a
`DataBlock` per populated cell, extracting the block's grid coords from the
cell index.

### P8.2 — Write compose.json with hierarchy (compose_io.cpp)

**Files:** `src/utils/compose_io.cpp`

**P8.2a — Walk the component tree recursively**

```cpp
static void writeComposeJsonRecursive(const Scene& scene,
                                       ComponentHandle parent,
                                       nlohmann::json& components) {
    // Find all children of `parent`
    for (ComponentHandle h = 0; h < scene.components.size(); ++h) {
        const ComponentRecord& rec = scene.components[h];
        if (rec.parent != parent) continue;

        nlohmann::json comp;

        // Name (if different from auto-generated default)
        comp["name"] = rec.name;

        // Transform (only write if non-default)
        if (rec.localPosition != core::vec3(0.0f))
            comp["position"] = {rec.localPosition.x, rec.localPosition.y, rec.localPosition.z};
        // ... rotation, scale ...

        if (rec.kind == ComponentKind::Asset) {
            comp["type"] = "asset";
            comp["source"] = rec.sourcePath;  // original asset folder path
            // Recurse into children
            comp["components"] = nlohmann::json::array();
            writeComposeJsonRecursive(scene, h, comp["components"]);
        } else {
            comp["type"] = "data";
            // source depends on write action (may point at original or forked .data)
            comp["source"] = getDataWritePath(scene, h);  // filename only
            // Mutability from EditingPolicy
            // (loaded into policy by the caller; we don't store it in Scene)
        }

        components.push_back(std::move(comp));
    }
}
```

**P8.2b — Write compose.json**

```cpp
void writeComposeJson(const Scene& scene, const std::string& folderPath,
                       const EditingPolicy& policy) {
    nlohmann::json root;
    root["version"] = 1;
    root["components"] = nlohmann::json::array();
    writeComposeJsonRecursive(scene, INVALID_COMPONENT_HANDLE, root["components"]);
    // Also write mutability for data components from policy
    // (handled during recursing — write "mutability" for each data component)

    std::string path = (std::filesystem::path(folderPath) / "compose.json").string();
    std::ofstream out(path);
    out << root.dump(4);
}
```

### P8.3 — Copy-forked file naming convention

For `Copy` components whose blob diverged from the original, write a new
.data file alongside the original:

```cpp
std::string getForkedDataPath(const std::string& originalPath, int forkId) {
    std::filesystem::path p(originalPath);
    std::string stem = p.stem().string();
    return (p.parent_path() / (stem + "_fork" + std::to_string(forkId) + ".data")).string();
}
```

The `forkId` is per-original-file, incremented for each divergent copy. The
`ComponentRecord::sourcePath` is updated (in the scene, not persisted to
disk — the compose.json will reference the new filename; the original
sourcePath in the scene points at the pre-fork .data for display/debugging).

### P8.4 — Update tests (editing_p1)

**Files:** `docs/examples/editing_p1/main.cpp`

Add round-trip test:

```cpp
// --- Round-trip test ---
{
    // Load scene
    Scene scene = loadComposeFromDisk("./SponzaScene/");
    EditingPolicy policy = /* default: all Copy */;

    // Edit something
    ComponentHandle h = findComponentByPath(scene, "Sponza/terrain");
    queueVoxelAdd(scene, h, /* some ops */);
    updateScene(EditingContext{scene, policy});

    // Save
    bool ok = writeComposeToDisk(scene, "./roundtrip_test/", policy);
    check(ok, "writeComposeToDisk succeeded");

    // Reload from saved
    Scene reloaded = loadComposeFromDisk("./roundtrip_test/");
    check(reloaded.chunks.size() == scene.chunks.size(),
          "round-trip: same chunk count");
    check(reloaded.components.size() == scene.components.size(),
          "round-trip: same component count");

    // Clean up
    std::filesystem::remove_all("./roundtrip_test/");
}
```

### P8.5 — flushSceneUpdates hardening

**Files:** `src/graphics/gpu_interface.cpp`

Review the P5 implementation for any rough edges:

- Ensure `uploadDirtyBlobs` handles `blobRanges` correctly after pool slot
  recycling (the P5.2 checklist item).
- Ensure `growDataTextures` correctly repacks when allocators fill.
- Add a `gpuData.hasGPU` bool field (separate from the static flag) for
  per-instance GPU state tracking.
- Verify that `syncSceneTables` correctly handles Asset components (which
  have no chunks or grids). It already iterates grids and loose chunks —
  should be fine, but add a comment.

No major API changes. This sub-phase is about correctness and edge case
coverage.

## File change summary

| File | Change |
|------|--------|
| `include/utils/compose_io.h` | Declare `writeComposeToDisk`. |
| `src/utils/compose_io.cpp` | Implement `writeComposeToDisk`. Implement compose.json writer. Implement DataFile rebuild from scene state. Forked file naming. |
| `src/graphics/gpu_interface.cpp` | Add `GPUData::hasGPU` field. Review/harden P5 flush path. |
| `include/data_structures/gpuData.h` | Add `bool hasGPU = false` field. |
| `docs/examples/editing_p1/main.cpp` | Add round-trip tests. |
| `AGENTS.md` | Update Phase 8 status. |

## Definition of done

- `writeComposeToDisk` writes a compose folder containing:
  - `compose.json` with the full component tree (Asset + Data components,
    hierarchy preserved, names preserved, local transforms preserved).
  - One `.data` file per unique blob, with the correct current geometry.
- Locked components are NOT written to disk.
- Direct components overwrite their original `.data` files.
- Copy components write new `.data` files (`_fork1`, `_fork2`, etc.) and
  the compose.json references the new files.
- Load → edit → save → reload produces a scene with the same chunk count,
  component count, component tree structure, and geometry content.
- All P1-P7 assertions still pass.
## Finishing (2026-12-06)

What is built, what the original design no longer fits, and the proposed remainder.

### Where the code is today

| Plan item | Today |
|---|---|
| `writeComposeToDisk(scene, path, policy)` | Built as `utils::saveComposeToDisk(scene, root, folder)` ([`compose_io.h`](../../include/utils/compose_io.h)): a subtree or the whole scene, a subfolder per asset, one `.data` per chunk/grid, instanced chunks share one file, grids re-anchored, ids, palettes and attachments written. |
| `EditingPolicy` (P7) | Never built. The policy is `Chunk::mutability` ([`scene.h`](../../include/data_structures/scene.h)), from the entry's `mutability`. |
| Locked / Direct / Copy write-back | Not built. `mutability` is only part of the instancing key (`path#block#mutability#foldedSlot`) and is saved back as read. Nothing else reads it. The editor never sets it. |
| `_forkN` file naming | Not needed: every save already writes each component's own current voxels into the target folder, which is what Copy meant. |
| Linked data | Built one level up, by [asset_model.md](asset_model.md): `ComponentRecord::externalSource` makes an asset entry a reference, written as a relative `source` and not descended into. |
| Round-trip test (P8.4) | `docs/examples/editing_p1` is gone. Unit tests cover parts of a round trip (ids: `test_local_ids.cpp`, attachments, tombstones, palette overflow); none checks voxels after an edit. |
| P8.5 `flushSceneUpdates` hardening, `GPUData::hasGPU` | Overtaken: the paged voxel pool ([scene-optimization.md](scene-optimization.md)) replaced the P5 upload path. |

### What still makes sense, and what does not

The plan's core idea — a per-`data`-entry policy deciding where a save writes — is **dropped**. It was
written before the asset model, and the asset model answered the same question at the right
granularity: **Copy** (the folder owns its geometry) and **Link** (a reference to a folder edited
elsewhere) per asset. Building `Locked = skip` now would also break every saved scene: `locked` is the
default, so every editor-written entry is `locked`, and every one of them is edited and saved today.

Two real gaps survive from the plan's intent:

- **An edit under a linked asset is lost on save, silently.** Sculpt inside a Link and save: the
  reference is written, the contents are not descended into, the edit is gone. The editor's tooltip
  says "the contents are edited at their source", but nothing stops an edit or warns at save. This is
  what `Direct` was for, at the granularity users actually link at.
- **A grid's `mutability` is dropped on save.** `saveComposeToDisk` reads it off `Chunk::mutability`
  for `ComponentKind::Chunk` only; a `direct` grid comes back `locked`.

### Milestones

**F1 — Save round trip, tested (S).** A new `tests/unit/test_compose_save.cpp`: load a small compose
folder, edit a chunk and a grid (an edit that grows the grid below its origin cell, to cover the
re-anchoring), `saveComposeToDisk`, reload, and compare component tree, names, `localId`s,
transforms, palettes, `mutability` and voxels (read through `utils::blobTiles`, voxel by voxel in
world space). Fix the grid case in `saveComposeToDisk` (`src/utils/compose_io.cpp`): a Grid entry
takes its mutability from its cells' chunks (all share the entry's). No demo change.

**F2 — Edits under a link are written back or refused, never lost (M).**

- Engine: `utils::editedUnderLinks(scene, root)` ([`compose_io.h`](../../include/utils/compose_io.h))
  lists linked asset nodes with an edited component beneath them. "Edited" is the test
  [world-loading.md](world-loading.md) already uses — the blob's `contentStamp` differs from the one
  it was read with — so the eager loader records the read stamp per chunk as `SceneBlocks` does
  (`Chunk::loadedContentStamp`, runtime only), and `utils::SceneBlocks` reuses it instead of its own
  `readStamp`.
- Engine: `saveComposeToDisk(scene, root, folder, SaveOptions)` with
  `SaveOptions::writeLinkedSources`. On: each edited link's subtree is saved into its `sourcePath`
  with the same function (the `Direct` meaning, per asset). Off (default): the reference is written
  as today and a warning names each edited link. The three-argument form stays.
- Editor (`examples/60-scene-editor/main.cpp`, `saveDocumentTo`): before writing, ask
  `editedUnderLinks`; if any, a modal — **Write to source** / **Make it a copy** (clear
  `externalSource`, so the edit stays in this document) / **Cancel**. The Assets panel row of an
  edited link carries a marker.
- Tests: a unit test (edit under a link, save off: source untouched and warned; save on: source
  changed, document still a reference) and an `ASSEMBLYTEST` case for the modal's three answers,
  asserted against the files as the copy-mode check is.
- Docs: [concepts/editing.md](../concepts/editing.md#saving), the scene editor README's Link section.

**F3 — `mutability` documented as what it is (S).** [compose-json.md](../reference/formats/compose-json.md#mutability),
[concepts/editing.md](../concepts/editing.md#saving) and the glossary say `mutability` is the instancing
key, and that write-back is decided per asset (Copy, Link, F2). The "Not implemented" notes go. The
format keeps reading all three values (open question 1).

### Dropped

| Item | Why |
|---|---|
| `EditingPolicy`, `writeComposeToDisk` | P7 was never built; `saveComposeToDisk` and `Chunk::mutability` are the API. |
| Per-entry Locked = skip / Direct = in place / Copy = `_forkN` | Superseded by the asset model's Copy/Link; `locked` is everyone's default, so skip would lose every edit. |
| `rebuildDataFile` | Built as `dataFileFromComponent`, over tile tables. |
| P8.4 in `editing_p1` | That driver is gone; F1 is the test. |
| P8.5, `GPUData::hasGPU` | The upload path it hardened was replaced. |

### Open questions

1. **`direct` and `copy` in the format.** Keep them as instancing-key values only (no behaviour), or
   deprecate them (still read, written as `locked`)? Proposal: keep, documented as inert.
2. **F2's default.** Warn and write the reference (proposed), or refuse the save until the user
   answers? The editor always asks; the question is what a program calling the engine gets.
3. **Block-wise in-place save for streamed worlds.** The one place a per-`.data` `direct` still has a
   use: `saveComposeToDisk` refuses a scene with unloaded blocks, so a world opened through
   `SceneBlocks` cannot be saved without loading all of it (the island demo writes its own files
   instead). Rewriting only the edited blocks of the source `.data` would be `direct` at data level.
   Out of this plan's scope; worth a plan of its own if a game needs it?
