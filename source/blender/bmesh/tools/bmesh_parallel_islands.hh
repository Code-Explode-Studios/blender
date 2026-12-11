/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

namespace blender {
struct BMesh;

/**
 * Experimental one-cut subdivision of disconnected, fully selected triangle/quad geometry.
 * Creates a new mesh; caller owns it. Source topology is not changed (indices may be ensured).
 * Plain geometry only: no custom data, Python handles, UV sync or selection history.
 * Cancellation is checked at safe boundaries; callback is called only by the coordinating thread.
 * Returns nullptr on unsupported input, cancellation or failure. r_partitions is optional.
 */
BMesh *BM_mesh_subdivide_islands_parallel(BMesh *source,
                                         bool (*should_cancel)(void *) = nullptr,
                                         void *cancel_userdata = nullptr,
                                         int *r_partitions = nullptr);
}  // namespace blender
