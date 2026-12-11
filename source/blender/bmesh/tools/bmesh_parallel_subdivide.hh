/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

namespace blender {
struct BMesh;

/**
 * One uniform linear subdivision of a fully selected triangle/quad mesh.
 * Edge midpoint IDs and output edge IDs have single owners even across connected faces.
 * Workers write disjoint flat arrays; BMesh reconstruction is serial. No source topology
 * is mutated (indices may be ensured). Supported value-only attributes are interpolated
 * per vertex/corner or copied per edge/face. Unsupported layers and history are rejected.
 * Cancellation callback runs only on the coordinating thread. Returns an owned mesh
 * or nullptr on unsupported input/cancellation. Not a general BMesh subdivide replacement.
 */
BMesh *BM_mesh_subdivide_connected_parallel(BMesh *source,
                                            bool (*should_cancel)(void *) = nullptr,
                                            void *cancel_userdata = nullptr);
}  // namespace blender
