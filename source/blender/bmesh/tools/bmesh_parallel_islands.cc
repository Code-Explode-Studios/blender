/* SPDX-License-Identifier: GPL-2.0-or-later */

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <numeric>
#include <vector>

#include "BLI_math_vector_c.hh"
#include "BLI_task.hh"

#include "bmesh.hh"
#include "bmesh_parallel_islands.hh"

namespace blender {
namespace {

constexpr int max_partitions = 8;
constexpr int64_t max_elements = 20000000;
using MeshPtr = std::unique_ptr<BMesh, decltype(&BM_mesh_free)>;

class DisjointSets {
  std::vector<int> parent_;
  std::vector<int> size_;

 public:
  explicit DisjointSets(int count) : parent_(count), size_(count, 1)
  {
    std::iota(parent_.begin(), parent_.end(), 0);
  }

  int root(int i)
  {
    while (parent_[i] != i) {
      parent_[i] = parent_[parent_[i]];
      i = parent_[i];
    }
    return i;
  }

  void unite(int a, int b)
  {
    a = root(a);
    b = root(b);
    if (a == b) {
      return;
    }
    if (size_[a] < size_[b]) {
      std::swap(a, b);
    }
    parent_[b] = a;
    size_[a] += size_[b];
  }

  int size(int root) const
  {
    return size_[root];
  }
};

static bool supported(const BMesh &bm)
{
  if (bm.py_handle || bm.shapenr || bm.uv_select_sync_valid || bm.selected.first() ||
      bm.errorstack.first() || bm.vdata.totlayer || bm.edata.totlayer ||
      bm.ldata.totlayer || bm.pdata.totlayer || bm.totface == 0 ||
      bm.totvert != bm.totvertsel || bm.totedge != bm.totedgesel ||
      bm.totface != bm.totfacesel)
  {
    return false;
  }
  const int64_t total = int64_t(bm.totvert) + bm.totedge + bm.totloop + bm.totface;
  return total <= max_elements;
}

/* Preserve persistent geometry flags, but never copy scratch API/tool flags.
 * Selection counts are updated explicitly as in BM_mesh_copy. */
static char persistent_flags(const BMHeader &head)
{
  return char(head.hflag & (BM_ELEM_SELECT | BM_ELEM_HIDDEN | BM_ELEM_SEAM | BM_ELEM_SMOOTH));
}

static BMVert *copy_vert(BMesh *dst, const BMVert *v)
{
  BMVert *result = BM_vert_create(dst, v->co, nullptr, BM_CREATE_NOP);
  result->head.hflag = persistent_flags(v->head);
  copy_v3_v3(result->no, v->no);
  dst->totvertsel += BM_elem_flag_test_bool(result, BM_ELEM_SELECT);
  return result;
}

static BMEdge *copy_edge(BMesh *dst, const BMEdge *e, BMVert *a, BMVert *b)
{
  BMEdge *result = BM_edge_create(dst, a, b, nullptr, BM_CREATE_NOP);
  result->head.hflag = persistent_flags(e->head);
  dst->totedgesel += BM_elem_flag_test_bool(result, BM_ELEM_SELECT);
  return result;
}

static BMFace *copy_face(BMesh *dst,
                         const BMFace *f,
                         const std::vector<BMVert *> &verts,
                         const std::vector<BMEdge *> &edges)
{
  if (f->len < 3 || f->len > 4) {
    return nullptr;
  }
  BMVert *fv[4];
  BMEdge *fe[4];
  const BMLoop *l = BM_FACE_FIRST_LOOP(f);
  for (int i = 0; i < f->len; ++i, l = l->next) {
    fv[i] = verts[BM_elem_index_get(l->v)];
    fe[i] = edges[BM_elem_index_get(l->e)];
  }
  BMFace *result = BM_face_create(dst, fv, fe, f->len, nullptr, BM_CREATE_NOP);
  if (!result) {
    return nullptr;
  }
  result->head.hflag = persistent_flags(f->head);
  result->mat_nr = f->mat_nr;
  copy_v3_v3(result->no, f->no);
  dst->totfacesel += BM_elem_flag_test_bool(result, BM_ELEM_SELECT);
  return result;
}

static MeshPtr create_mesh(const short selectmode)
{
  BMeshCreateParams params{};
  params.use_toolflags = true;
  MeshPtr mesh(BM_mesh_create(&bm_mesh_allocsize_default, &params), BM_mesh_free);
  mesh->selectmode = selectmode;
  return mesh;
}

/* Append into a private destination. Source indices are valid before mapping.
 * Never call concurrently on the same destination. */
static bool append_mesh(BMesh *dst, BMesh *src)
{
  if (src->vdata.totlayer || src->edata.totlayer || src->ldata.totlayer ||
      src->pdata.totlayer || src->selected.first())
  {
    return false;
  }
  BM_mesh_elem_index_ensure(src, BM_ALL_NOLOOP);
  std::vector<BMVert *> verts(src->totvert);
  std::vector<BMEdge *> edges(src->totedge);
  BMIter iter;
  BMVert *v;
  BMEdge *e;
  BMFace *f;
  BM_ITER_MESH (v, &iter, src, BM_VERTS_OF_MESH) {
    verts[BM_elem_index_get(v)] = copy_vert(dst, v);
  }
  BM_ITER_MESH (e, &iter, src, BM_EDGES_OF_MESH) {
    edges[BM_elem_index_get(e)] = copy_edge(
        dst, e, verts[BM_elem_index_get(e->v1)], verts[BM_elem_index_get(e->v2)]);
  }
  BM_ITER_MESH (f, &iter, src, BM_FACES_OF_MESH) {
    BMFace *copy = copy_face(dst, f, verts, edges);
    if (!copy) {
      return false;
    }
    if (f == src->act_face) {
      dst->act_face = copy;
    }
  }
  return true;
}

}  // namespace

BMesh *BM_mesh_subdivide_islands_parallel(BMesh *source,
                                         bool (*should_cancel)(void *),
                                         void *cancel_userdata,
                                         int *r_partitions)
{
  if (r_partitions) {
    *r_partitions = 0;
  }
  const auto cancelled = [&]() { return should_cancel && should_cancel(cancel_userdata); };
  if (!source || !supported(*source) || cancelled()) {
    return nullptr;
  }

  BM_mesh_elem_index_ensure(source, BM_ALL_NOLOOP);
  DisjointSets sets(source->totvert);
  BMIter iter;
  BMEdge *e;
  BMVert *v;
  BMFace *f;
  BM_ITER_MESH (e, &iter, source, BM_EDGES_OF_MESH) {
    /* Wire edges participate too: vertex-connected islands must stay together. */
    sets.unite(BM_elem_index_get(e->v1), BM_elem_index_get(e->v2));
  }
  if (cancelled()) {
    return nullptr;
  }

  /* Group whole components into at most eight balanced work queues. A single
   * connected component never gets cut across a worker boundary. */
  std::vector<int> roots;
  std::vector<int> bucket(source->totvert, -1);
  for (int i = 0; i < source->totvert; ++i) {
    if (sets.root(i) == i) {
      roots.push_back(i);
    }
  }
  const int partitions = std::min(max_partitions, int(roots.size()));
  if (partitions < 2) {
    return nullptr;
  }
  std::sort(roots.begin(), roots.end(), [&](int a, int b) {
    return sets.size(a) != sets.size(b) ? sets.size(a) > sets.size(b) : a < b;
  });
  std::array<int64_t, max_partitions> load{};
  for (int root : roots) {
    const int part = int(std::min_element(load.begin(), load.begin() + partitions) - load.begin());
    bucket[root] = part;
    load[part] += sets.size(root);
  }
  for (int i = 0; i < source->totvert; ++i) {
    bucket[i] = bucket[sets.root(i)];
  }

  std::vector<MeshPtr> shards;
  shards.reserve(partitions);
  for (int i = 0; i < partitions; ++i) {
    shards.push_back(create_mesh(source->selectmode));
  }
  std::vector<BMVert *> verts(source->totvert);
  std::vector<BMEdge *> edges(source->totedge);
  BM_ITER_MESH (v, &iter, source, BM_VERTS_OF_MESH) {
    const int i = BM_elem_index_get(v);
    verts[i] = copy_vert(shards[bucket[i]].get(), v);
  }
  BM_ITER_MESH (e, &iter, source, BM_EDGES_OF_MESH) {
    const int a = BM_elem_index_get(e->v1);
    const int b = BM_elem_index_get(e->v2);
    if (bucket[a] != bucket[b]) {
      return nullptr;
    }
    edges[BM_elem_index_get(e)] = copy_edge(shards[bucket[a]].get(), e, verts[a], verts[b]);
  }
  BM_ITER_MESH (f, &iter, source, BM_FACES_OF_MESH) {
    if (f->len < 3 || f->len > 4) {
      return nullptr;
    }
    BMLoop *l = BM_FACE_FIRST_LOOP(f);
    const int part = bucket[BM_elem_index_get(l->v)];
    for (int j = 0; j < f->len; ++j, l = l->next) {
      if (bucket[BM_elem_index_get(l->v)] != part) {
        return nullptr;
      }
    }
    BMFace *copy = copy_face(shards[part].get(), f, verts, edges);
    if (!copy) {
      return nullptr;
    }
    if (f == source->act_face) {
      shards[part]->act_face = copy;
    }
  }
  if (cancelled()) {
    return nullptr;
  }

  /* Actual topology mutation is concurrent, but each task owns a completely
   * separate BMesh, including all four pools, tool flags and error stack.
   * The cancellation callback is intentionally not called from these tasks. */
  threading::parallel_for(IndexRange(partitions), 1, [&](const IndexRange range) {
    for (const int i : range) {
      BMesh *bm = shards[i].get();
      if (bm->totedgesel != 0) {
        BM_mesh_esubdivide(bm, BM_ELEM_SELECT, 0.0f, SUBD_FALLOFF_LIN, false,
                           0.0f, 0.0f, 1, SUBDIV_SELECT_ORIG, SUBD_CORNER_STRAIGHT_CUT,
                           false, true, false, 0);
      }
    }
  });
  if (cancelled()) {
    return nullptr;
  }

  MeshPtr output = create_mesh(source->selectmode);
  for (auto &shard : shards) {
    if (cancelled() || BMO_error_get(shard.get(), nullptr, nullptr, nullptr) ||
        !append_mesh(output.get(), shard.get()))
    {
      return nullptr;
    }
    shard.reset(); /* Release finished shard before processing the next. */
  }
  BM_mesh_normals_update(output.get());
  output->spacearr_dirty = BM_SPACEARR_DIRTY_ALL;
  if (cancelled()) {
    return nullptr;
  }
  if (r_partitions) {
    *r_partitions = partitions;
  }
  return output.release();
}

}  // namespace blender
