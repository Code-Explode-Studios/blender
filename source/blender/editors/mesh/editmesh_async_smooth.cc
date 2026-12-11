/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edmesh
 *
 * Experimental snapshot-based, cancellable smoothing. No worker accesses a
 * live BMesh, ID, context, GPU resource or undo stack.
 */

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <memory>
#include <thread>
#include <vector>

#include "BLI_index_range.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_task.hh"

#include "DNA_mesh_types.h"
#include "DNA_modifier_types.h"
#include "DNA_object_types.h"

#include "BKE_context.hh"
#include "BKE_editmesh.hh"
#include "BKE_mesh_types.hh"
#include "BKE_report.hh"

#include "ED_mesh.hh"
#include "ED_screen.hh"

#include "RNA_access.hh"
#include "RNA_define.hh"

#include "WM_api.hh"
#include "WM_types.hh"

#include "bmesh.hh"
#include "mesh_intern.hh"

namespace blender {
namespace {

/* This is a working-buffer estimate, not a process-wide memory guarantee. */
constexpr uint64_t snapshot_budget = 512ull * 1024 * 1024;

struct SmoothSnapshot {
  std::vector<float3> original;
  std::vector<std::array<int, 2>> edges;
  std::vector<uint8_t> selected;
  std::vector<float3> result;
  float factor = 0.5f;
  int iterations = 10;
  std::atomic<bool> stop{false};
  std::atomic<bool> done{false};
  bool failed = false; /* Read only after acquiring done or joining. */
};

struct SmoothOperatorData {
  SmoothSnapshot snapshot;
  std::thread worker;
  wmWindowManager *wm = nullptr;
  wmWindow *window = nullptr;
  wmTimer *timer = nullptr;
  unsigned int object_uid = 0;
  unsigned int mesh_uid = 0;
  int faces = 0;
  int loops = 0;

  ~SmoothOperatorData()
  {
    snapshot.stop.store(true, std::memory_order_relaxed);
    if (worker.joinable()) {
      worker.join();
    }
  }
};

/* Jacobi smoothing: each pass reads one immutable coordinate array and
 * writes another. CSR adjacency avoids per-vertex allocations. */
static void smooth_worker(SmoothSnapshot &s)
{
  try {
    const int count = int(s.original.size());
    if (!s.stop.load(std::memory_order_relaxed)) {
      std::vector<int> offsets(size_t(count) + 1, 0);
      for (const auto &edge : s.edges) {
        if (s.stop.load(std::memory_order_relaxed)) {
          s.done.store(true, std::memory_order_release);
          return;
        }
        ++offsets[edge[0] + 1];
        ++offsets[edge[1] + 1];
      }
      for (int i = 0; i < count; ++i) {
        if (s.stop.load(std::memory_order_relaxed)) {
          s.done.store(true, std::memory_order_release);
          return;
        }
        offsets[i + 1] += offsets[i];
      }
      std::vector<int> neighbors(offsets.back());
      std::vector<int> cursor(offsets);
      for (const auto &edge : s.edges) {
        if (s.stop.load(std::memory_order_relaxed)) {
          s.done.store(true, std::memory_order_release);
          return;
        }
        neighbors[cursor[edge[0]]++] = edge[1];
        neighbors[cursor[edge[1]]++] = edge[0];
      }
      std::vector<float3> current(s.original);
      std::vector<float3> next(count);
      for (int iteration = 0; iteration < s.iterations; ++iteration) {
        if (s.stop.load(std::memory_order_relaxed)) {
          break;
        }
        threading::parallel_for(IndexRange(count), 1024, [&](const IndexRange range) {
          for (const int i : range) {
            if (s.stop.load(std::memory_order_relaxed)) {
              return;
            }
            const int first = offsets[i];
            const int last = offsets[i + 1];
            if (!s.selected[i] || first == last) {
              next[i] = current[i];
              continue;
            }
            /* Accumulate in double precision to avoid overflow on large coordinates. */
            double sum[3] = {};
            for (int j = first; j < last; ++j) {
              if (s.stop.load(std::memory_order_relaxed)) {
                return;
              }
              const float3 &co = current[neighbors[j]];
              for (int axis = 0; axis < 3; ++axis) {
                sum[axis] += double(co[axis]);
              }
            }
            for (int axis = 0; axis < 3; ++axis) {
              const double mean = sum[axis] / double(last - first);
              next[i][axis] = float(double(current[i][axis]) * (1.0 - s.factor) +
                                    mean * s.factor);
            }
          }
        });
        if (s.stop.load(std::memory_order_relaxed)) {
          break;
        }
        current.swap(next);
      }
      if (!s.stop.load(std::memory_order_relaxed)) {
        s.result = std::move(current);
      }
    }
  }
  catch (...) {
    /* Never allow an allocation or task failure to terminate Blender. */
    s.failed = true;
  }
  s.done.store(true, std::memory_order_release);
}

/* Deliberately reject features whose ordinary smoothing semantics differ. */
static bool supported_mesh(const Object &object, const Mesh &mesh)
{
  if (mesh.key || int(mesh.symmetry) != 0) {
    return false;
  }
  for (const ModifierData &md : object.modifiers) {
    if (md.type == eModifierType_Mirror) {
      return false;
    }
  }
  return true;
}

static uint8_t selected_visible(const BMVert *v)
{
  return BM_elem_flag_test(v, BM_ELEM_SELECT) && !BM_elem_flag_test(v, BM_ELEM_HIDDEN);
}

static bool same_position(const float3 &a, const float co[3])
{
  return a[0] == co[0] && a[1] == co[1] && a[2] == co[2];
}

static void smooth_cleanup(wmOperator *op)
{
  auto *data = static_cast<SmoothOperatorData *>(op->customdata);
  op->customdata = nullptr;
  if (data) {
    data->snapshot.stop.store(true, std::memory_order_relaxed);
    if (data->timer) {
      WM_event_timer_remove(data->wm, data->window, data->timer);
    }
    delete data;
  }
}

static void smooth_cancel(bContext * /*C*/, wmOperator *op)
{
  smooth_cleanup(op);
}

static wmOperatorStatus smooth_invoke(bContext *C, wmOperator *op, const wmEvent * /*event*/)
{
  Object *object = CTX_data_edit_object(C);
  if (!object || !CTX_wm_window(C)) {
    return OPERATOR_CANCELLED;
  }
  Mesh *mesh = id_cast<Mesh *>(object->data);
  if (!supported_mesh(*object, *mesh)) {
    BKE_report(op->reports, RPT_WARNING, "Async smooth does not support shape keys or symmetry");
    return OPERATOR_CANCELLED;
  }

  BMesh *bm = BKE_editmesh_bmesh_get_for_write(object);
  if (!bm || bm->totvertsel == 0 || bm->totvert == 0) {
    return OPERATOR_CANCELLED;
  }
  const uint64_t bytes = uint64_t(bm->totvert) * (4 * sizeof(float3) + 2 * sizeof(int) + 1) +
                         uint64_t(bm->totedge) * (sizeof(std::array<int, 2>) + 2 * sizeof(int)) +
                         2 * sizeof(int);
  if (bytes > snapshot_budget) {
    BKE_report(op->reports, RPT_WARNING, "Async smooth exceeds its 512 MiB working buffer limit");
    return OPERATOR_CANCELLED;
  }

  try {
    auto data = std::make_unique<SmoothOperatorData>();
    data->wm = CTX_wm_manager(C);
    data->window = CTX_wm_window(C);
    data->object_uid = object->id.session_uid;
    data->mesh_uid = mesh->id.session_uid;
    data->faces = bm->totface;
    data->loops = bm->totloop;
    SmoothSnapshot &s = data->snapshot;
    s.factor = RNA_float_get(op->ptr, "factor");
    s.iterations = RNA_int_get(op->ptr, "iterations");
    if (!std::isfinite(s.factor)) {
      return OPERATOR_CANCELLED;
    }

    s.original.resize(bm->totvert);
    s.selected.resize(bm->totvert);
    s.edges.reserve(bm->totedge);
    BM_mesh_elem_index_ensure(bm, BM_VERT);
    BMIter iter;
    BMVert *v;
    BMEdge *e;
    BM_ITER_MESH (v, &iter, bm, BM_VERTS_OF_MESH) {
      const int i = BM_elem_index_get(v);
      for (int axis = 0; axis < 3; ++axis) {
        if (!std::isfinite(v->co[axis])) {
          BKE_report(op->reports, RPT_WARNING, "Mesh contains non-finite vertex coordinates");
          return OPERATOR_CANCELLED;
        }
      }
      s.original[i] = float3(v->co);
      s.selected[i] = selected_visible(v);
    }
    BM_ITER_MESH (e, &iter, bm, BM_EDGES_OF_MESH) {
      s.edges.push_back({BM_elem_index_get(e->v1), BM_elem_index_get(e->v2)});
    }
    /* All captures are value buffers. The heap allocation remains alive until
     * completion or cancellation joins the worker. */
    data->worker = std::thread([snapshot = &s]() { smooth_worker(*snapshot); });
    data->timer = WM_event_timer_add(data->wm, data->window, TIMER, 0.05);
    op->customdata = data.release();
    WM_event_add_modal_handler(C, op);
    return OPERATOR_RUNNING_MODAL;
  }
  catch (...) {
    BKE_report(op->reports, RPT_ERROR, "Unable to allocate or start async smoothing");
    return OPERATOR_CANCELLED;
  }
}

/* Validate the active object, mesh, ordered adjacency, coordinates and
 * selection before touching live geometry. Reindexing is main-thread only. */
static BMesh *validated_mesh(bContext *C, const SmoothOperatorData &data, Mesh **r_mesh)
{
  Object *object = CTX_data_edit_object(C);
  if (!object || object->id.session_uid != data.object_uid || !ED_operator_editmesh(C)) {
    return nullptr;
  }
  Mesh *mesh = id_cast<Mesh *>(object->data);
  if (mesh->id.session_uid != data.mesh_uid || !supported_mesh(*object, *mesh)) {
    return nullptr;
  }
  BMesh *bm = BKE_editmesh_bmesh_get_for_write(object);
  const SmoothSnapshot &s = data.snapshot;
  if (!bm || bm->totvert != int(s.original.size()) || bm->totedge != int(s.edges.size()) ||
      bm->totface != data.faces || bm->totloop != data.loops)
  {
    return nullptr;
  }
  BM_mesh_elem_index_ensure(bm, BM_VERT);
  BMIter iter;
  BMVert *v;
  BMEdge *e;
  BM_ITER_MESH (v, &iter, bm, BM_VERTS_OF_MESH) {
    const int i = BM_elem_index_get(v);
    if (!same_position(s.original[i], v->co) || selected_visible(v) != s.selected[i]) {
      return nullptr;
    }
  }
  int i = 0;
  BM_ITER_MESH (e, &iter, bm, BM_EDGES_OF_MESH) {
    if (s.edges[i][0] != BM_elem_index_get(e->v1) || s.edges[i][1] != BM_elem_index_get(e->v2)) {
      return nullptr;
    }
    ++i;
  }
  *r_mesh = mesh;
  return bm;
}

static wmOperatorStatus smooth_modal(bContext *C, wmOperator *op, const wmEvent *event)
{
  auto &data = *static_cast<SmoothOperatorData *>(op->customdata);
  SmoothSnapshot &s = data.snapshot;
  if (event->type == EVT_ESCKEY && event->val == KM_PRESS) {
    /* Request cancellation; let the timer reap the worker when it is done. */
    s.stop.store(true, std::memory_order_relaxed);
    return OPERATOR_RUNNING_MODAL;
  }
  if (event->type != TIMER || event->customdata != data.timer) {
    /* Allow orbit/pan/zoom and unrelated timer processing. Do not start
     * arbitrary editing shortcuts in the originating window. */
    if (event->type == MIDDLEMOUSE || event->type == WHEELUPMOUSE ||
        event->type == WHEELDOWNMOUSE || event->type == MOUSEMOVE || ISTIMER(event->type))
    {
      return OPERATOR_RUNNING_MODAL | OPERATOR_PASS_THROUGH;
    }
    return OPERATOR_RUNNING_MODAL;
  }
  if (!s.done.load(std::memory_order_acquire)) {
    return OPERATOR_RUNNING_MODAL;
  }
  if (s.stop.load(std::memory_order_relaxed) || s.failed || s.result.size() != s.original.size()) {
    if (s.failed) {
      BKE_report(op->reports, RPT_ERROR, "Async smoothing failed; mesh unchanged");
    }
    smooth_cleanup(op);
    return OPERATOR_CANCELLED;
  }

  Mesh *mesh = nullptr;
  BMesh *bm = validated_mesh(C, data, &mesh);
  if (!bm) {
    BKE_report(op->reports, RPT_WARNING, "Mesh changed while smoothing; result discarded");
    smooth_cleanup(op);
    return OPERATOR_CANCELLED;
  }
  BMIter iter;
  BMVert *v;
  BM_ITER_MESH (v, &iter, bm, BM_VERTS_OF_MESH) {
    const int i = BM_elem_index_get(v);
    if (s.selected[i]) {
      for (int axis = 0; axis < 3; ++axis) {
        v->co[axis] = s.result[i][axis];
      }
    }
  }
  BM_lnorspace_invalidate(bm, true);
  EDBMUpdate_Params params{};
  params.calc_looptris = true;
  params.calc_normals = true;
  params.is_destructive = false;
  EDBM_update(mesh, &params);
  smooth_cleanup(op);
  return OPERATOR_FINISHED; /* Window manager pushes one undo step. */
}

}  // namespace

void MESH_OT_vertices_smooth_async(wmOperatorType *ot)
{
  ot->name = "Smooth Vertices (Async Experimental)";
  ot->description = "Smooth selected vertices on a background snapshot; Escape cancels";
  ot->idname = "MESH_OT_vertices_smooth_async";
  ot->poll = ED_operator_editmesh_view3d;
  ot->invoke = smooth_invoke;
  ot->modal = smooth_modal;
  ot->cancel = smooth_cancel;
  ot->flag = OPTYPE_UNDO;

  RNA_def_float_factor(ot->srna, "factor", 0.5f, 0.0f, 1.0f,
                       "Factor", "Blend towards neighboring vertices", 0.0f, 1.0f);
  RNA_def_int(ot->srna, "iterations", 10, 1, 100,
              "Iterations", "Number of smoothing passes", 1, 100);
}

}  // namespace blender
