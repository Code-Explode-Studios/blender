# Async mesh desktop development

Experimental branch based on the Android port. Desktop x64 is the initial build target; mobile is not removed.

## Windows build

Install Git for Windows with Git LFS, CMake on PATH, and Visual Studio 2022 or 2026 with Desktop development with C++, Windows SDK and CMake/Ninja tools. Use a short path without spaces, e.g. C:\src\blender. The Blender dependency submodule is large; allow substantial disk space. Run from an x64 Native Tools Command Prompt if Ninja is not already visible to the build scripts.

    git clone --branch performance/async-mesh-desktop --single-branch https://github.com/Code-Explode-Studios/blender.git
    cd blender
    Build-Desktop.bat -Jobs 4

The wrapper downloads pinned Windows libraries and uses the existing make.bat Ninja pipeline. It does not run make update, pull, or switch branches. Increase Jobs only if RAM allows. It prints the executable path. For VS Build Tools use -VisualStudio 2022b (or 2026b). Use -WithTests for a separate build directory, -DebugBuild for debug, or -ConfigureOnly to configure without compiling.

## Phase 1: parallel kernels, not asynchronous operators

- Index generation: overlap independent vertex, edge and face/loop pool walks for sufficiently large meshes; preserve original iteration order, offsets and dirty-bit publication.
- Beauty tessellation: use the existing mempool scheduler and per-worker heap/arena; output offsets match the standard tessellator. Keep the small-mesh path.
- Both changes are synchronous barriers. The owner of BMesh must prevent concurrent topology edits. No promises of speedup before profiling.

## Phase 2: responsive editing (first experimental operator)

In Edit Mode in a 3D View, select vertices and use F3 > Smooth Vertices (Async Experimental). The original Smooth Vertices is unchanged. The new operator takes a coordinate/edge/selection snapshot for the active mesh only, runs Jacobi smoothing in a background thread using Blender parallel ranges, and checks completion using a 50 ms modal timer. Escape requests cancellation; no partial result is applied. Orbit/pan/zoom events may pass through. Before applying, verify the active object/mesh IDs, counts, ordered edge connectivity, coordinates and selection. Commit on the UI thread with one undo step. Reject shape keys, symmetry and mirror modifiers; estimate a 512 MiB working-buffer ceiling. Snapshot, validation, coordinate publication, normals/tessellation and undo still run synchronously, so large meshes can still pause at either end. This is not a drop-in equivalent to regular Smooth Vertices or a general background topology editor.

Remaining architecture:

Keep UI/event handling and final datablock/undo/GPU publication on the main thread. Submit heavy work with Blender's existing task scheduler on an owned mesh snapshot or exclusively owned working mesh. Use revision tokens, bounded memory and cancellation. Discard stale results, validate topology/custom data, and commit one undo transaction on the main thread. Never allow workers to mutate the live mesh behind another operator. Prefer array-based mesh kernels where topology is fixed; partition topology mutation only with explicit conflict ownership.

## Validation before merging

Compare this branch against its parent, same build type and threads, on 100k, 1M and 5M face grids and mixed triangles/quads/n-gons (including nonmanifold and degenerate geometry). Compare deterministic element indices, triangle output/order, UV/custom-data preservation and undo/redo. Run CTest with -WithTests; include ASAN/debug validation where supported. Record wall time, peak RAM and UI input latency independently. Repeat on Android before release. Do not infer UI responsiveness from a shorter synchronous operation.

No Windows build or performance test has been executed as part of this initial change.

## Async operator manual smoke test

Use a disposable file. Select all on a dense grid, invoke the new operator with F3, orbit during processing, and compare against the expected neighbor-mean smoothing. Test a selected subset, isolated vertices, cancellation before completion, and undo/redo. In a second window attempt to change the active mesh while the job runs; a changed snapshot must be rejected. Test shape-key/mirror rejection and window/file closure during processing. Compare 1M and 5M vertex inputs; record snapshot and commit latency separately. No native build or interactive test has been run yet.
