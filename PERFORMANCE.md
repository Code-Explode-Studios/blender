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

## Phase 3: experimental background topology

New F3 operators in Edit Mode: **Subdivide (Async Experimental)** (one cut) and **Decimate (Async Experimental)** (50% ratio by default, entire active mesh selected). They run the existing native topology kernels on a private BMesh copy; the worker also calculates normals and tessellation. Decimation now accepts a cooperative cancellation callback checked before setup and between collapse attempts; ordinary callers retain the original behavior. Subdivision cancellation discards the result but cannot interrupt the subdivision kernel itself. Both preserve the live mesh until a validated main-thread commit. Snapshot, BMesh copy, verification, disposal of old data, dependency-graph refresh and undo can still block.

The first rollout only accepts one Blender window, triangle/quad geometry, no shape keys/mirror/multires/Python BMesh references/independent UV selection, and known fixed-size attribute types. The ordered topology, selection history, material indices, positions and supported custom-data bytes are compared exactly (not via a collision-prone hash). The estimated memory admission limit defaults to 2048 MiB; it is not a hard allocator limit. Existing tools are unchanged. These are active-object-only experiments, not replacements for multi-object Edit Mode. The worker kernels themselves remain mostly serial.

For a higher memory budget or different ratio, invoke from a 3D View context using Python: `bpy.ops.mesh.decimate_async('INVOKE_DEFAULT', ratio=0.25, memory_limit_mb=4096)` or `bpy.ops.mesh.subdivide_async('INVOKE_DEFAULT', memory_limit_mb=4096)`. Do not retain a Python BMesh wrapper. The commands require a suitable 3D View context, not the background CLI.

### Verification checklist

- Build with `-WithTests` and run CTest; `BMeshCoreTest.DecimateCancelBeforeSetup` checks that the new callback can abort before touching topology.
- On a disposable triangle/quad grid, compare one async subdivision against normal one-cut subdivision (counts, UVs, selection, materials); compare whole-mesh async decimate against normal decimate with the same ratio. Check undo/redo and repeated operations.
- Escape before and during each operation: no topology may be applied. Subdivision may continue privately until its kernel returns. Verify cancellation and closing the window/file with a running operation.
- Test unsupported attributes, independent UV selection, n-gons, Python wrappers, and a second window; operators must refuse rather than discard unsupported data. Verify stale results after changes from timers/scripts are rejected.
- Record snapshot, background kernel, final commit, peak RAM and UI frame latency separately. No desktop compilation or interactive validation has been performed for this patch.

## Phase 4: parallel decimation setup

Initial face-plane quadric evaluation and edge-collapse candidate costs now use independent worker jobs and contiguous indexed scratch arrays. The vertex-quadric scatter and heap insertion retain the original traversal and floating-point accumulation order. The topology-mutating collapse loop is still serial; competing edge collapses cannot safely edit the same disk/radial rings. The new setup is used from 4096 elements, with a 64 MiB scratch cap per pass and serial fallback beyond it. The cap is a scratch admission bound, not total memory. Ordinary decimation and the experimental async operator both use this path. The optional native `use_parallel_setup` flag permits serial comparisons.

New regression cases: `BMeshCoreTest.DecimateParallelSetupMatchesSerial` compares counts, vertex coordinates and ordered face connectivity; `BMeshCoreTest.LargeMeshIndexAndBeautyTessellation` checks ordered indexing and triangle output above the threading thresholds. Run the BMesh test suite with `-WithTests` before merging. These tests are authored but not run; measure setup and full decimation time, memory and thread scaling on the same input before claiming speedups. This is a data-oriented staging improvement, not a replacement of BMesh storage or parallel mutation.

## Phase 5: independent topology islands

The new opt-in **Subdivide Islands (Async Parallel Experimental)** operator partitions the selected mesh by vertex connectivity (including wire edges), balances complete components into at most eight shards, and runs the native one-cut subdivision kernel concurrently on independent BMesh instances. The partition/merge stages are serial on the background worker, and the main-thread snapshot/validation/commit protocol is unchanged. Shared vertices or edges never cross a shard boundary. Each shard owns its element pools, scratch flags and error stack. Unlike earlier phases, this is actual concurrent topology mutation, not just parallel cost calculation.

First rollout is deliberately limited to fully selected, disconnected, plain triangle/quad meshes with no custom-data layers or selection history; the earlier async subdivide remains available for supported attributed geometry and single connected meshes. Requires at least two vertex-connected components, and can reorder elements. It uses a conservative higher memory admission estimate (10x weighted input). Cancellation is at stage boundaries; native subdivision is not interruptible mid-kernel. Not suitable for a single welded megamesh. No GPU changes.

Regression: `BMeshCoreTest.ParallelIslandsSubdivision` checks two isolated quads, output counts, material retention, mesh validity, source preservation and immediate cancellation. Native build and tests have not been executed. Compare performance on two, four and eight substantial disconnected shells, and test rejected UV/attribute layers and shared-vertex geometry before broader rollout.

## Phase 6: connected-mesh subdivision via indexed boundary ownership

F3 > **Subdivide Connected (Async Parallel Experimental)** performs one uniform linear cut on fully selected plain triangles/quads, including a single welded surface. The new native `BM_mesh_subdivide_connected_parallel` kernel captures indexed vertex, edge and face records. Each original edge owns one midpoint and two child edges; each face owns its interior edges and four child faces (quads also own a center). Workers write non-overlapping flat arrays in two stages with barriers. Adjacent faces refer to the same IDs even across worker ranges, so no post-hoc coordinate welding is used. Face-edge endpoint checks run before reconstruction. Final BMesh allocation/linking is serial on the background coordinator, then the existing validated main-thread publication applies. Materials, smooth face flags, seam/sharp child-edge flags, active-face representative, and full selection are preserved. Loose vertices and wire edges are retained/split. This is not arbitrary regional BMesh mutation or a drop-in replacement for native Subdivide; no smoothing, partial selection, n-gons, custom data (including UVs), shape keys or selection history. Existing operators remain unchanged.

Tests: `BMeshCoreTest.ConnectedSubdivisionWeldedMixedFaces` checks a shared tri/quad boundary, one midpoint, two manifold seam edges, material/selection preservation, cancellation, and unsupported attributes. `BMeshCoreTest.ConnectedSubdivisionLargeGrid` checks counts, boundary edges, manifold interior and Euler characteristic at worker-scale input. Also guard the earlier debug-only validator test for release builds. Tests authored, not run. Measure flat-array generation separately from reconstruction and main-thread snapshot/commit; no speedup claim. The next bottleneck is serial BMesh assembly and support for typed vertex/loop attributes, then region ownership for general editing.

## Phase 7: parallel attribute interpolation for connected subdivision

The connected operator now accepts fixed-size float, float2 (including UV maps), float3, float and byte colors, and booleans on vertex and corner domains. Uses Blender's native interpolation callbacks (equal-weight averages, byte-color rounding, boolean OR); original corners/vertices are copied exactly. Each original face owns its corner interpolation, including its own UV edge midpoint and center, preserving UV seams on welded geometry. Edge and face attributes additionally accept int32/int8 and are copied to children; new interior edges retain Blender defaults. Discrete integer vertex/corner attributes, shape keys, weights, custom normals, unsupported layer types, independent UV selection and history remain excluded. Native layout cloning must preserve all admitted layers and metadata or the operation aborts. Interpolation runs on disjoint preallocated output blocks; allocation and linking remain serial on the background worker. This is uniform interpolation, not all native subdivision modes or UV pin-specific behavior (boolean pins use OR).

Regression `BMeshCoreTest.ConnectedSubdivisionUVSeamAndAttributes` covers mixed welded tri/quad geometry, separate UV values at one shared midpoint, float weights, byte colors, inherited edge IDs and face IDs. The earlier unsupported-layer case now uses an integer vertex layer. Tests authored, not run. Existing island operator remains plain-geometry-only. Profile attribute phase, reconstruction and commit separately before claiming performance improvements.

The large-grid regression also now checks float and UV interpolation above the worker thresholds. Stale-result verification compares actual supported layer values rather than uninitialized alignment padding, avoiding spurious mismatches from padding bytes. These source-level changes have not been compiled or run.
