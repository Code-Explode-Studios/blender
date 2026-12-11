/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

namespace blender {
struct BMesh;

/**
 * One uniform linear subdivision of a fully selected, plain triangle/quad mesh.
 * Edge midpoint IDs and output edge IDs have single owners even across connected faces.
 * Workers write disjoint flat arrays; BMesh reconstruction is serial. No source topology
 * is mutated (indices may be ensured). No custom data or selection history is accepted.
 * Cancellation callback runs only on the coordinating thread. Returns an owned mesh
 * or nullptr on unsupported input/cancellation. Not a general BMesh subdivide replacement.
 */
BMesh *BM_mesh_subdivide_connected_parallel(BMesh *source,
                                            bool (*should_cancel)(void *) = nullptr,
                                            void *cancel_userdata = nullptr);
}  // namespace blender
