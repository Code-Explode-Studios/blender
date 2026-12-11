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

## Phase 2: responsive editing (design, not implemented)

Keep UI/event handling and final datablock/undo/GPU publication on the main thread. Submit heavy work with Blender's existing task scheduler on an owned mesh snapshot or exclusively owned working mesh. Use revision tokens, bounded memory and cancellation. Discard stale results, validate topology/custom data, and commit one undo transaction on the main thread. Never allow workers to mutate the live mesh behind another operator. Prefer array-based mesh kernels where topology is fixed; partition topology mutation only with explicit conflict ownership.

## Validation before merging

Compare this branch against its parent, same build type and threads, on 100k, 1M and 5M face grids and mixed triangles/quads/n-gons (including nonmanifold and degenerate geometry). Compare deterministic element indices, triangle output/order, UV/custom-data preservation and undo/redo. Run CTest with -WithTests; include ASAN/debug validation where supported. Record wall time, peak RAM and UI input latency independently. Repeat on Android before release. Do not infer UI responsiveness from a shorter synchronous operation.

No Windows build or performance test has been executed as part of this initial change.
