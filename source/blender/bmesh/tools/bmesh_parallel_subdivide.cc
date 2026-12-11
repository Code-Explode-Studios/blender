/* SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup bmesh
 *
 * Uniform linear subdivision using deterministic index ownership.
 * Unlike independent BMesh shards, neighboring faces share the same output
 * vertex and edge IDs. No worker writes BMesh pools or radial/disk links.
 */

#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <vector>

#include "BLI_task.hh"

#include "bmesh.hh"
#include "bmesh_parallel_subdivide.hh"

namespace blender {
namespace {

using Position = std::array<float, 3>;
struct EdgeRecord {
  int a, b;
  char flags;
};
struct FaceRecord {
  std::array<int, 4> verts{};
  std::array<int, 4> edges{};
  int len = 0;
  int center = -1;
  int inner_start = 0;
  short material = 0;
  char flags = 0;
};

static bool supported(const BMesh &bm)
{
  return bm.totface > 0 && bm.totvert == bm.totvertsel && bm.totedge == bm.totedgesel &&
         bm.totface == bm.totfacesel && !bm.py_handle && !bm.shapenr &&
         !bm.uv_select_sync_valid && !bm.selected.first() && !bm.errorstack.first() &&
         !bm.vdata.totlayer && !bm.edata.totlayer && !bm.ldata.totlayer && !bm.pdata.totlayer &&
         int64_t(bm.totvert) + bm.totedge + bm.totloop + bm.totface <= 20000000;
}

static char edge_flags(const BMEdge &e)
{
  return char(BM_ELEM_SELECT | (e.head.hflag & (BM_ELEM_SEAM | BM_ELEM_SMOOTH)));
}

static bool connects(const EdgeRecord &e, int a, int b)
{
  return (e.a == a && e.b == b) || (e.a == b && e.b == a);
}

/* Output edges [2e, 2e+1] belong to input edge e, in endpoint order. */
static int split_edge_id(const EdgeRecord &e, int edge_index, int vertex)
{
  return 2 * edge_index + int(vertex != e.a);
}

}  // namespace

BMesh *BM_mesh_subdivide_connected_parallel(BMesh *source,
                                            bool (*should_cancel)(void *),
                                            void *cancel_userdata)
{
  const auto cancelled = [&]() { return should_cancel && should_cancel(cancel_userdata); };
  if (!source || !supported(*source) || cancelled()) {
    return nullptr;
  }

  BM_mesh_elem_index_ensure(source, BM_ALL_NOLOOP);
  const int nv = source->totvert;
  const int ne = source->totedge;
  const int nf = source->totface;
  const int nl = source->totloop;
  /* Count bounds above keep these products well below INT_MAX. Allocate
   * exactly-sized outputs after counting quad centers, not via concurrent push. */
  std::vector<EdgeRecord> input_edges(ne);
  std::vector<FaceRecord> input_faces(nf);
  std::vector<Position> positions;
  positions.resize(nv + ne);
  BMIter iter;
  BMVert *v;
  BMEdge *e;
  BMFace *f;
  int active_face = -1;

  BM_ITER_MESH (v, &iter, source, BM_VERTS_OF_MESH) {
    if (cancelled() || !BM_elem_flag_test(v, BM_ELEM_SELECT) ||
        BM_elem_flag_test(v, BM_ELEM_HIDDEN))
    {
      return nullptr;
    }
    const int i = BM_elem_index_get(v);
    for (int axis = 0; axis < 3; ++axis) {
      if (!std::isfinite(v->co[axis])) {
        return nullptr;
      }
      positions[i][axis] = v->co[axis];
    }
  }
  BM_ITER_MESH (e, &iter, source, BM_EDGES_OF_MESH) {
    if (cancelled() || !BM_elem_flag_test(e, BM_ELEM_SELECT) ||
        BM_elem_flag_test(e, BM_ELEM_HIDDEN) || e->v1 == e->v2 ||
        BM_edge_exists(e->v1, e->v2) != e)
    {
      return nullptr;
    }
    input_edges[BM_elem_index_get(e)] = {
        BM_elem_index_get(e->v1), BM_elem_index_get(e->v2), edge_flags(*e)};
  }

  int quad_count = 0;
  int inner_count = 0;
  BM_ITER_MESH (f, &iter, source, BM_FACES_OF_MESH) {
    if (cancelled() || (f->len != 3 && f->len != 4) ||
        !BM_elem_flag_test(f, BM_ELEM_SELECT) || BM_elem_flag_test(f, BM_ELEM_HIDDEN))
    {
      return nullptr;
    }
    const int i = BM_elem_index_get(f);
    FaceRecord &r = input_faces[i];
    r.len = f->len;
    r.material = f->mat_nr;
    r.flags = char(BM_ELEM_SELECT | (f->head.hflag & BM_ELEM_SMOOTH));
    r.inner_start = 2 * ne + inner_count;
    inner_count += r.len;
    if (r.len == 4) {
      r.center = nv + ne + quad_count++;
    }
    BMLoop *l = BM_FACE_FIRST_LOOP(f);
    for (int j = 0; j < r.len; ++j, l = l->next) {
      r.verts[j] = BM_elem_index_get(l->v);
      r.edges[j] = BM_elem_index_get(l->e);
      /* Reject repeated vertices and inconsistent face/edge incidence. */
      for (int k = 0; k < j; ++k) {
        if (r.verts[j] == r.verts[k]) {
          return nullptr;
        }
      }
      if (!connects(input_edges[r.edges[j]], r.verts[j], BM_elem_index_get(l->next->v))) {
        return nullptr;
      }
    }
    if (f == source->act_face) {
      active_face = i;
    }
  }
  if (inner_count != nl || cancelled()) {
    return nullptr;
  }

  positions.resize(nv + ne + quad_count);
  std::vector<EdgeRecord> output_edges(2 * ne + inner_count);
  std::vector<FaceRecord> output_faces(4 * nf);
  constexpr char inner_flags = BM_ELEM_SELECT | BM_ELEM_SMOOTH;

  /* Edge owners create exactly one midpoint and two child edges. Different
   * input faces never duplicate a shared boundary vertex or edge. */
  threading::parallel_for(IndexRange(ne), 1024, [&](const IndexRange range) {
    for (const int i : range) {
      const EdgeRecord &e = input_edges[i];
      const int mid = nv + i;
      for (int axis = 0; axis < 3; ++axis) {
        positions[mid][axis] = float((double(positions[e.a][axis]) +
                                      double(positions[e.b][axis])) * 0.5);
      }
      output_edges[2 * i] = {e.a, mid, e.flags};
      output_edges[2 * i + 1] = {mid, e.b, e.flags};
    }
  });
  if (cancelled()) {
    return nullptr;
  }

  /* Face owners write their four children and their own interior edges.
   * Adjacent workers only read shared original vertices and midpoint IDs.
   * A barrier above ensures all edge records are ready. */
  threading::parallel_for(IndexRange(nf), 512, [&](const IndexRange range) {
    for (const int i : range) {
      const FaceRecord &f = input_faces[i];
      const int n = f.len;
      int mid[4];
      for (int j = 0; j < n; ++j) {
        mid[j] = nv + f.edges[j];
      }
      if (n == 4) {
        for (int axis = 0; axis < 3; ++axis) {
          double sum = 0.0;
          for (int j = 0; j < 4; ++j) {
            sum += positions[f.verts[j]][axis];
          }
          positions[f.center][axis] = float(sum * 0.25);
        }
      }
      for (int j = 0; j < n; ++j) {
        output_edges[f.inner_start + j] = {
            mid[j], n == 4 ? f.center : mid[(j + 1) % n], inner_flags};
      }

      for (int j = 0; j < n; ++j) {
        const int prev = (j + n - 1) % n;
        FaceRecord &out = output_faces[4 * i + j];
        out.len = n;
        out.material = f.material;
        out.flags = f.flags;
        const int first = split_edge_id(input_edges[f.edges[j]], f.edges[j], f.verts[j]);
        const int last = split_edge_id(input_edges[f.edges[prev]], f.edges[prev], f.verts[j]);
        if (n == 4) {
          out.verts = {f.verts[j], mid[j], f.center, mid[prev]};
          out.edges = {first, f.inner_start + j, f.inner_start + prev, last};
        }
        else {
          out.verts = {f.verts[j], mid[j], mid[prev], 0};
          out.edges = {first, f.inner_start + prev, last, 0};
        }
      }
      if (n == 3) {
        FaceRecord &center = output_faces[4 * i + 3];
        center.len = 3;
        center.material = f.material;
        center.flags = f.flags;
        center.verts = {mid[0], mid[1], mid[2], 0};
        center.edges = {f.inner_start, f.inner_start + 1, f.inner_start + 2, 0};
      }
    }
  });
  if (cancelled()) {
    return nullptr;
  }

  /* Explicit connectivity validation before allocation. A shared ID refers
   * to a single edge record; every child side must match its endpoints. */
  for (const FaceRecord &f : output_faces) {
    if (cancelled()) {
      return nullptr;
    }
    for (int j = 0; j < f.len; ++j) {
      if (!connects(output_edges[f.edges[j]], f.verts[j], f.verts[(j + 1) % f.len])) {
        return nullptr;
      }
    }
  }

  const BMAllocTemplate alloc{int(positions.size()), int(output_edges.size()), 4 * nl, 4 * nf};
  BMeshCreateParams params{};
  params.use_toolflags = true;
  std::unique_ptr<BMesh, decltype(&BM_mesh_free)> output(BM_mesh_create(&alloc, &params),
                                                       BM_mesh_free);
  output->selectmode = source->selectmode;
  std::vector<BMVert *> verts(positions.size());
  std::vector<BMEdge *> edges(output_edges.size());

  /* Only this coordinator touches the mutable BMesh allocator. No global edge
   * lookup or post-hoc welding is required because connectivity is explicit. */
  for (int i = 0; i < int(positions.size()); ++i) {
    if (cancelled()) {
      return nullptr;
    }
    verts[i] = BM_vert_create(output.get(), positions[i].data(), nullptr, BM_CREATE_NOP);
    BM_elem_flag_enable(verts[i], BM_ELEM_SELECT);
    ++output->totvertsel;
  }
  for (int i = 0; i < int(output_edges.size()); ++i) {
    if (cancelled()) {
      return nullptr;
    }
    const EdgeRecord &r = output_edges[i];
    edges[i] = BM_edge_create(output.get(), verts[r.a], verts[r.b], nullptr, BM_CREATE_NOP);
    edges[i]->head.hflag = r.flags;
    ++output->totedgesel;
  }
  for (int i = 0; i < int(output_faces.size()); ++i) {
    if (cancelled()) {
      return nullptr;
    }
    const FaceRecord &r = output_faces[i];
    BMVert *fv[4];
    BMEdge *fe[4];
    for (int j = 0; j < r.len; ++j) {
      fv[j] = verts[r.verts[j]];
      fe[j] = edges[r.edges[j]];
    }
    BMFace *face = BM_face_create(output.get(), fv, fe, r.len, nullptr, BM_CREATE_NOP);
    if (!face) {
      return nullptr;
    }
    face->head.hflag = r.flags;
    face->mat_nr = r.material;
    ++output->totfacesel;
    if (active_face >= 0 && i == 4 * active_face) {
      output->act_face = face;
    }
  }
  BM_mesh_normals_update(output.get());
  output->spacearr_dirty = BM_SPACEARR_DIRTY_ALL;
  if (cancelled()) {
    return nullptr;
  }
  return output.release();
}

}  // namespace blender
