/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup edmesh
 *
 * Experimental background topology operations on an exclusively owned BMesh.
 * Live datablocks, Python references and UI state are main-thread only.
 */

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

#include "DNA_mesh_types.h"
#include "DNA_modifier_types.h"
#include "DNA_object_types.h"
#include "DNA_scene_types.h"

#include "BKE_context.hh"
#include "BKE_customdata.hh"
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
#include "bmesh_tools.hh"
#include "mesh_intern.hh"

namespace blender {
namespace {

enum class TopologyKind { Subdivide, Decimate, SubdivideIslands, SubdivideConnected };

/* A conservative admission estimate, not a guarantee against allocator OOM. */
constexpr uint64_t mib = 1024ull * 1024;

/* Exact byte comparison, not a hash. The validation pass does not allocate
 * a second snapshot. Only known fixed-size CustomData types are accepted. */
class SnapshotStream {
  std::vector<unsigned char> *output_ = nullptr;
  const std::vector<unsigned char> *input_ = nullptr;
  size_t position_ = 0;
  bool matches_ = true;

 public:
  explicit SnapshotStream(std::vector<unsigned char> &output) : output_(&output) {}
  explicit SnapshotStream(const std::vector<unsigned char> &input) : input_(&input) {}

  void bytes(const void *data, const size_t size)
  {
    if (size == 0 || !matches_) {
      return;
    }
    if (!data) {
      matches_ = false;
      return;
    }
    if (output_) {
      const auto *begin = static_cast<const unsigned char *>(data);
      output_->insert(output_->end(), begin, begin + size);
    }
    else if (position_ > input_->size() || size > input_->size() - position_ ||
             std::memcmp(input_->data() + position_, data, size) != 0)
    {
      matches_ = false;
    }
    position_ += size;
  }

  template<typename T> void value(const T &value)
  {
    bytes(&value, sizeof(value));
  }

  bool ok() const
  {
    return matches_ && (!input_ || position_ == input_->size());
  }
};

static bool supported_layer(const CustomDataLayer &layer)
{
  if (layer.data || layer.sharing_info ||
      (layer.flag & (CD_FLAG_NOCOPY | CD_FLAG_EXTERNAL | CD_FLAG_RUNTIME_NOINTERP)))
  {
    return false;
  }
  switch (layer.type) {
    case CD_PROP_FLOAT:
    case CD_PROP_INT32:
    case CD_PROP_INT8:
    case CD_PROP_BOOL:
    case CD_PROP_FLOAT2:
    case CD_PROP_FLOAT3:
    case CD_PROP_COLOR:
    case CD_PROP_BYTE_COLOR:
    case CD_ORIGINDEX:
      return true;
    default:
      return false;
  }
}

static bool supported_customdata(const CustomData &data)
{
  if (data.external || data.totsize < 0) {
    return false;
  }
  for (int i = 0; i < data.totlayer; ++i) {
    if (!supported_layer(data.layers[i])) {
      return false;
    }
  }
  return true;
}

static bool supported_mesh(const Object &object, const Mesh &mesh, const BMesh &bm)
{
  if (mesh.key || int(mesh.symmetry) != 0 || bm.py_handle || bm.uv_select_sync_valid ||
      bm.shapenr != 0 || bm.errorstack.first())
  {
    return false;
  }
  for (const ModifierData &md : object.modifiers) {
    if (md.type == eModifierType_Mirror || md.type == eModifierType_Multires) {
      return false;
    }
  }
  return supported_customdata(bm.vdata) && supported_customdata(bm.edata) &&
         supported_customdata(bm.ldata) && supported_customdata(bm.pdata);
}

static void write_layout(SnapshotStream &stream, const CustomData &data)
{
  stream.value(data.totlayer);
  stream.value(data.totsize);
  for (int i = 0; i < data.totlayer; ++i) {
    const CustomDataLayer &layer = data.layers[i];
    stream.value(layer.type);
    stream.value(layer.offset);
    stream.value(layer.flag);
    stream.value(layer.active);
    stream.value(layer.active_rnd);
    stream.value(layer.uid);
    stream.value(layer.name);
  }
}

static bool layouts_match(const CustomData &a, const CustomData &b)
{
  if (a.totlayer != b.totlayer || a.totsize != b.totsize) {
    return false;
  }
  for (int i = 0; i < a.totlayer; ++i) {
    const auto &x = a.layers[i];
    const auto &y = b.layers[i];
    if (x.type != y.type || x.offset != y.offset || x.flag != y.flag ||
        x.active != y.active || x.active_rnd != y.active_rnd || x.uid != y.uid ||
        std::strcmp(x.name, y.name) != 0)
    {
      return false;
    }
  }
  return true;
}

static void write_header(SnapshotStream &stream,
                         const BMHeader &header,
                         const CustomData &data)
{
  /* Temporary scratch tags are not persistent mesh state. */
  const int flags = header.hflag &
                    (BM_ELEM_SELECT | BM_ELEM_HIDDEN | BM_ELEM_SEAM | BM_ELEM_SMOOTH |
                     BM_ELEM_SELECT_UV);
  stream.value(flags);
  /* Compare actual fixed-size layer values, not allocator padding. */
  for (int i = 0; i < data.totlayer; ++i) {
    const CustomDataLayer &layer = data.layers[i];
    const int size = CustomData_sizeof(layer.type);
    if (!header.data || layer.offset < 0 || size <= 0 ||
        size > data.totsize || layer.offset > data.totsize - size)
    {
      stream.bytes(nullptr, 1);
      return;
    }
    stream.bytes(static_cast<const char *>(header.data) + layer.offset, size_t(size));
  }
}

static bool capture_mesh(BMesh &bm, SnapshotStream &stream)
{
  BM_mesh_elem_index_ensure(&bm, BM_ALL_NOLOOP);
  stream.value(bm.totvert);
  stream.value(bm.totedge);
  stream.value(bm.totface);
  stream.value(bm.totloop);
  stream.value(bm.selectmode);
  stream.value(bm.totvertsel);
  stream.value(bm.totedgesel);
  stream.value(bm.totfacesel);
  write_layout(stream, bm.vdata);
  write_layout(stream, bm.edata);
  write_layout(stream, bm.pdata);
  write_layout(stream, bm.ldata);

  BMIter iter;
  BMVert *v;
  BMEdge *e;
  BMFace *f;
  BM_ITER_MESH (v, &iter, &bm, BM_VERTS_OF_MESH) {
    for (int axis = 0; axis < 3; ++axis) {
      if (!std::isfinite(v->co[axis])) {
        return false;
      }
    }
    stream.value(v->co);
    write_header(stream, v->head, bm.vdata);
  }
  BM_ITER_MESH (e, &iter, &bm, BM_EDGES_OF_MESH) {
    stream.value(BM_elem_index_get(e->v1));
    stream.value(BM_elem_index_get(e->v2));
    write_header(stream, e->head, bm.edata);
  }
  BM_ITER_MESH (f, &iter, &bm, BM_FACES_OF_MESH) {
    /* Initial rollout: bounded growth for single-cut triangles/quads only. */
    if (f->len < 3 || f->len > 4) {
      return false;
    }
    stream.value(f->len);
    stream.value(f->mat_nr);
    write_header(stream, f->head, bm.pdata);
    BMLoop *first = BM_FACE_FIRST_LOOP(f);
    BMLoop *l = first;
    do {
      stream.value(BM_elem_index_get(l->v));
      stream.value(BM_elem_index_get(l->e));
      write_header(stream, l->head, bm.ldata);
    } while ((l = l->next) != first);
  }
  const int active = bm.act_face ? BM_elem_index_get(bm.act_face) : -1;
  stream.value(active);
  for (BMEditSelection &selection : bm.selected) {
    stream.value(selection.htype);
    stream.value(BM_elem_index_get(selection.ele));
  }
  return stream.ok();
}

struct TopologyJob {
  TopologyKind kind = TopologyKind::Subdivide;
  BMEditMesh result{};
  std::vector<unsigned char> source;
  std::thread worker;
  std::atomic<bool> stop{false};
  std::atomic<bool> done{false};
  bool failed = false;
  float ratio = 0.5f;
  unsigned int object_uid = 0;
  unsigned int mesh_uid = 0;
  short selectmode = 0;
  short material = 0;
  wmWindowManager *wm = nullptr;
  wmWindow *window = nullptr;
  wmTimer *timer = nullptr;

  ~TopologyJob()
  {
    stop.store(true, std::memory_order_relaxed);
    if (worker.joinable()) {
      worker.join();
    }
    BKE_editmesh_free_data(&result);
  }
};

static bool cancellation_requested(void *userdata)
{
  return static_cast<TopologyJob *>(userdata)->stop.load(std::memory_order_relaxed);
}

static void topology_worker(TopologyJob &job)
{
  try {
    BMesh *bm = job.result.bm;
    if (!cancellation_requested(&job)) {
      BM_mesh_normals_update(bm);
      if (job.kind == TopologyKind::SubdivideIslands ||
          job.kind == TopologyKind::SubdivideConnected)
      {
        BMesh *output = job.kind == TopologyKind::SubdivideIslands ?
                            BM_mesh_subdivide_islands_parallel(bm, cancellation_requested, &job) :
                            BM_mesh_subdivide_connected_parallel(bm, cancellation_requested, &job);
        if (output) {
          BM_mesh_free(bm);
          job.result.bm = bm = output;
        }
        else if (!cancellation_requested(&job)) {
          job.failed = true;
        }
      }
      else if (job.kind == TopologyKind::Subdivide) {
        /* Same defaults as the ordinary Subdivide operator, one cut only. */
        if (!cancellation_requested(&job)) {
          BM_mesh_esubdivide(bm, BM_ELEM_SELECT, 0.0f, SUBD_FALLOFF_LIN, false,
                             0.0f, 0.0f, 1, SUBDIV_SELECT_ORIG, SUBD_CORNER_STRAIGHT_CUT,
                             false, true, false, 0);
        }
      }
      else if (!cancellation_requested(&job)) {
        BM_mesh_decimate_collapse(
            bm, job.ratio, nullptr, 1.0f, false, -1, 0.0f, cancellation_requested, &job);
        if (!cancellation_requested(&job)) {
          short mode = bm->selectmode;
          if ((mode & (SCE_SELECT_VERTEX | SCE_SELECT_EDGE)) == 0) {
            mode |= SCE_SELECT_EDGE;
          }
          EDBM_selectmode_flush_ex(bm, mode);
          BM_mesh_uvselect_clear(bm);
        }
      }
      if (BMO_error_get(bm, nullptr, nullptr, nullptr)) {
        job.failed = true;
      }
      if (!job.failed && !cancellation_requested(&job)) {
        /* Triangle cache and normals are prepared on the worker, not at commit. */
        BKE_editmesh_looptris_and_normals_calc(&job.result, bm);
        bm->spacearr_dirty = BM_SPACEARR_DIRTY_ALL;
#ifndef NDEBUG
        if (!BM_mesh_is_valid(bm)) {
          job.failed = true;
        }
#endif
      }
    }
  }
  catch (...) {
    job.failed = true;
  }
  job.done.store(true, std::memory_order_release);
}

static void topology_cleanup(wmOperator *op)
{
  auto *job = static_cast<TopologyJob *>(op->customdata);
  op->customdata = nullptr;
  if (job) {
    job->stop.store(true, std::memory_order_relaxed);
    if (job->timer) {
      WM_event_timer_remove(job->wm, job->window, job->timer);
    }
    delete job;
  }
}

static void topology_cancel(bContext * /*C*/, wmOperator *op)
{
  topology_cleanup(op);
}

static wmOperatorStatus topology_start(bContext *C, wmOperator *op, const TopologyKind kind)
{
  Object *object = CTX_data_edit_object(C);
  wmWindowManager *wm = CTX_wm_manager(C);
  if (!object || !wm || !CTX_wm_window(C) || wm->windows.first() != wm->windows.last()) {
    BKE_report(op->reports, RPT_WARNING, "Async topology currently requires one Blender window");
    return OPERATOR_CANCELLED;
  }
  Mesh *mesh = id_cast<Mesh *>(object->data);
  BMEditMesh *em = BKE_editmesh_from_object(object);
  BMesh *bm = BKE_editmesh_bmesh_get_for_write(object);
  if (!em || !bm || !supported_mesh(*object, *mesh, *bm)) {
    BKE_report(op->reports, RPT_WARNING,
               "Async topology: unsupported shape keys, attributes, UV sync, mirror or Python references");
    return OPERATOR_CANCELLED;
  }
  if (bm->totface == 0 || bm->totedgesel == 0) {
    return OPERATOR_CANCELLED;
  }
  if ((kind == TopologyKind::SubdivideIslands || kind == TopologyKind::SubdivideConnected) &&
      (bm->selected.first() || bm->totvert != bm->totvertsel || bm->totedge != bm->totedgesel ||
       bm->totface != bm->totfacesel))
  {
    BKE_report(op->reports, RPT_WARNING,
               "Parallel subdivision requires full selection without selection history");
    return OPERATOR_CANCELLED;
  }
  if (kind == TopologyKind::SubdivideIslands &&
      (bm->vdata.totlayer || bm->edata.totlayer || bm->ldata.totlayer || bm->pdata.totlayer))
  {
    BKE_report(op->reports, RPT_WARNING, "Parallel islands requires plain geometry");
    return OPERATOR_CANCELLED;
  }
  if (kind == TopologyKind::Decimate &&
      (bm->totvert != bm->totvertsel || bm->totedge != bm->totedgesel ||
       bm->totface != bm->totfacesel))
  {
    BKE_report(op->reports, RPT_WARNING, "Async decimate requires the entire active mesh selected");
    return OPERATOR_CANCELLED;
  }

  const uint64_t elements = uint64_t(bm->totvert) + bm->totedge + bm->totloop + bm->totface;
  if (elements > 20000000) {
    BKE_report(op->reports, RPT_WARNING, "Async topology exceeds its element admission limit");
    return OPERATOR_CANCELLED;
  }
  const uint64_t custom = uint64_t(bm->totvert) * bm->vdata.totsize +
                          uint64_t(bm->totedge) * bm->edata.totsize +
                          uint64_t(bm->totface) * bm->pdata.totsize +
                          uint64_t(bm->totloop) * bm->ldata.totsize;
  const uint64_t multiplier = kind == TopologyKind::SubdivideIslands ? 10 :
                              kind == TopologyKind::SubdivideConnected ? 8 :
                              kind == TopologyKind::Subdivide ? 5 : 3;
  /* Includes copied mesh, snapshot, possible growth and scratch space.
   * This is deliberately approximate and does not include all Blender memory. */
  const uint64_t estimate = multiplier * (elements * 192 + custom);
  const uint64_t budget = uint64_t(RNA_int_get(op->ptr, "memory_limit_mb")) * mib;
  if (estimate > budget) {
    BKE_report(op->reports, RPT_WARNING, "Async topology exceeds its estimated working memory budget");
    return OPERATOR_CANCELLED;
  }

  try {
    auto job = std::make_unique<TopologyJob>();
    job->kind = kind;
    job->wm = wm;
    job->window = CTX_wm_window(C);
    job->object_uid = object->id.session_uid;
    job->mesh_uid = mesh->id.session_uid;
    job->selectmode = em->selectmode;
    job->material = em->mat_nr;
    if (kind == TopologyKind::Decimate) {
      job->ratio = RNA_float_get(op->ptr, "ratio");
      if (!std::isfinite(job->ratio)) {
        return OPERATOR_CANCELLED;
      }
    }
    SnapshotStream capture(job->source);
    if (!capture_mesh(*bm, capture)) {
      BKE_report(op->reports, RPT_WARNING, "Async topology currently requires finite triangle/quad geometry");
      return OPERATOR_CANCELLED;
    }
    job->result.bm = BM_mesh_copy(bm);
    BMesh *copy = job->result.bm;
    if (!copy || copy->totvert != bm->totvert || copy->totedge != bm->totedge ||
        copy->totface != bm->totface || copy->totloop != bm->totloop ||
        !layouts_match(copy->vdata, bm->vdata) || !layouts_match(copy->edata, bm->edata) ||
        !layouts_match(copy->ldata, bm->ldata) || !layouts_match(copy->pdata, bm->pdata))
    {
      BKE_report(op->reports, RPT_WARNING, "Unable to copy topology without losing data");
      return OPERATOR_CANCELLED;
    }
    job->worker = std::thread([job_ptr = job.get()]() { topology_worker(*job_ptr); });
    job->timer = WM_event_timer_add(wm, job->window, TIMER, 0.05);
    op->customdata = job.release();
    WM_event_add_modal_handler(C, op);
    return OPERATOR_RUNNING_MODAL;
  }
  catch (...) {
    BKE_report(op->reports, RPT_ERROR, "Unable to start async topology operation");
    return OPERATOR_CANCELLED;
  }
}

static wmOperatorStatus subdivide_invoke(bContext *C, wmOperator *op, const wmEvent * /*event*/)
{
  return topology_start(C, op, TopologyKind::Subdivide);
}

static wmOperatorStatus subdivide_islands_invoke(bContext *C, wmOperator *op, const wmEvent * /*event*/)
{
  return topology_start(C, op, TopologyKind::SubdivideIslands);
}

static wmOperatorStatus subdivide_connected_invoke(bContext *C, wmOperator *op, const wmEvent * /*event*/)
{
  return topology_start(C, op, TopologyKind::SubdivideConnected);
}

static wmOperatorStatus decimate_invoke(bContext *C, wmOperator *op, const wmEvent * /*event*/)
{
  return topology_start(C, op, TopologyKind::Decimate);
}

static wmOperatorStatus topology_modal(bContext *C, wmOperator *op, const wmEvent *event)
{
  auto &job = *static_cast<TopologyJob *>(op->customdata);
  if (event->type == EVT_ESCKEY && event->val == KM_PRESS) {
    job.stop.store(true, std::memory_order_relaxed);
    BKE_report(op->reports, RPT_INFO, "Cancellation requested; waiting for a safe boundary");
    return OPERATOR_RUNNING_MODAL;
  }
  if (event->type != TIMER || event->customdata != job.timer) {
    if (event->type == MIDDLEMOUSE || event->type == WHEELUPMOUSE ||
        event->type == WHEELDOWNMOUSE || event->type == MOUSEMOVE || ISTIMER(event->type))
    {
      return OPERATOR_RUNNING_MODAL | OPERATOR_PASS_THROUGH;
    }
    return OPERATOR_RUNNING_MODAL;
  }
  if (!job.done.load(std::memory_order_acquire)) {
    return OPERATOR_RUNNING_MODAL;
  }
  if (cancellation_requested(&job) || job.failed) {
    if (job.failed) {
      BKE_report(op->reports, RPT_ERROR,
                 job.kind == TopologyKind::SubdivideIslands ?
                     "Parallel islands failed or fewer than two disconnected islands; mesh unchanged" :
                 job.kind == TopologyKind::SubdivideConnected ?
                     "Connected subdivision failed or unsupported attributes; mesh unchanged" :
                     "Background topology failed; mesh unchanged");
    }
    topology_cleanup(op);
    return OPERATOR_CANCELLED;
  }

  Object *object = CTX_data_edit_object(C);
  Mesh *mesh = nullptr;
  BMEditMesh *em = nullptr;
  bool valid = false;
  if (object && object->id.session_uid == job.object_uid && ED_operator_editmesh(C) &&
      job.wm->windows.first() == job.wm->windows.last())
  {
    mesh = id_cast<Mesh *>(object->data);
    em = BKE_editmesh_from_object(object);
    BMesh *bm = BKE_editmesh_bmesh_get_for_write(object);
    if (mesh->id.session_uid == job.mesh_uid && em && bm &&
        em->selectmode == job.selectmode && em->mat_nr == job.material &&
        supported_mesh(*object, *mesh, *bm))
    {
      SnapshotStream verify(static_cast<const std::vector<unsigned char> &>(job.source));
      valid = capture_mesh(*bm, verify);
    }
  }
  if (!valid) {
    BKE_report(op->reports, RPT_WARNING, "Live mesh changed; background result discarded");
    topology_cleanup(op);
    return OPERATOR_CANCELLED;
  }

  /* Worker is done and no other code holds its private BMesh. Publish on
   * the main thread, keeping the existing BMEditMesh object and metadata. */
  job.worker.join();
  EDBM_mesh_free_data(em);
  em->bm = job.result.bm;
  job.result.bm = nullptr;
  em->looptris = std::move(job.result.looptris);
  EDBMUpdate_Params params{};
  params.calc_normals = false;
  params.calc_looptris = false;
  params.is_destructive = true;
  EDBM_update(mesh, &params);
  topology_cleanup(op);
  return OPERATOR_FINISHED;
}

static void topology_common_properties(wmOperatorType *ot)
{
  ot->poll = ED_operator_editmesh_view3d;
  ot->modal = topology_modal;
  ot->cancel = topology_cancel;
  ot->flag = OPTYPE_UNDO;
  RNA_def_int(ot->srna, "memory_limit_mb", 2048, 128, 8192, "Memory Budget (MiB)",
              "Estimated working memory admission limit, not a guaranteed process cap", 512, 4096);
}

}  // namespace

void MESH_OT_subdivide_async(wmOperatorType *ot)
{
  ot->name = "Subdivide (Async Experimental)";
  ot->idname = "MESH_OT_subdivide_async";
  ot->description = "Subdivide selected edges once on an isolated background mesh";
  ot->invoke = subdivide_invoke;
  topology_common_properties(ot);
}

void MESH_OT_subdivide_islands_parallel(wmOperatorType *ot)
{
  ot->name = "Subdivide Islands (Async Parallel Experimental)";
  ot->idname = "MESH_OT_subdivide_islands_parallel";
  ot->description = "Subdivide disconnected fully selected plain mesh islands on separate workers";
  ot->invoke = subdivide_islands_invoke;
  topology_common_properties(ot);
}

void MESH_OT_subdivide_connected_parallel(wmOperatorType *ot)
{
  ot->name = "Subdivide Connected (Async Parallel Experimental)";
  ot->idname = "MESH_OT_subdivide_connected_parallel";
  ot->description = "Uniform linear subdivision with shared edge ownership on background workers";
  ot->invoke = subdivide_connected_invoke;
  topology_common_properties(ot);
}

void MESH_OT_decimate_async(wmOperatorType *ot)
{
  ot->name = "Decimate (Async Experimental)";
  ot->idname = "MESH_OT_decimate_async";
  ot->description = "Reduce the fully selected active mesh on an isolated background mesh";
  ot->invoke = decimate_invoke;
  topology_common_properties(ot);
  RNA_def_float_factor(ot->srna, "ratio", 0.5f, 0.01f, 1.0f,
                       "Ratio", "Approximate fraction of faces to retain", 0.01f, 1.0f);
}

}  // namespace blender
