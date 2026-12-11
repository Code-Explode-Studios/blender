/* SPDX-FileCopyrightText: 2023 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

#include "testing/testing.h"

#include "BLI_math_vector_c.hh"
#include "BLI_array.hh"

#include "BKE_gtest_base.hh"
#include "BKE_customdata.hh"

#include "bmesh.hh"
#include "bmesh_tools.hh"

namespace blender {

class BMeshCoreTest : public bke::BlenderGTestBase {};

TEST_F(BMeshCoreTest, BMVertCreate)
{
  BMesh *bm;
  BMVert *bv1, *bv2, *bv3;
  const float co1[3] = {1.0f, 2.0f, 0.0f};

  BMeshCreateParams bmesh_create_params{};
  bmesh_create_params.use_toolflags = true;
  bm = BM_mesh_create(&bm_mesh_allocsize_default, &bmesh_create_params);
  EXPECT_EQ(bm->totvert, 0);
  /* make a custom layer so we can see if it is copied properly */
  BM_data_layer_add(bm, &bm->vdata, CD_PROP_FLOAT);
  bv1 = BM_vert_create(bm, co1, nullptr, BM_CREATE_NOP);
  ASSERT_TRUE(bv1 != nullptr);
  EXPECT_EQ(bv1->co[0], 1.0f);
  EXPECT_EQ(bv1->co[1], 2.0f);
  EXPECT_EQ(bv1->co[2], 0.0f);
  EXPECT_TRUE(is_zero_v3(bv1->no));
  EXPECT_EQ(bv1->head.htype, char(BM_VERT));
  EXPECT_EQ(bv1->head.hflag, 0);
  EXPECT_EQ(bv1->head.api_flag, 0);
  bv2 = BM_vert_create(bm, nullptr, nullptr, BM_CREATE_NOP);
  ASSERT_TRUE(bv2 != nullptr);
  EXPECT_TRUE(is_zero_v3(bv2->co));
  /* create with example should copy custom data but not select flag */
  BM_vert_select_set(bm, bv2, true);
  BM_elem_float_data_set(&bm->vdata, bv2, CD_PROP_FLOAT, 1.5f);
  bv3 = BM_vert_create(bm, co1, bv2, BM_CREATE_NOP);
  ASSERT_TRUE(bv3 != nullptr);
  EXPECT_FALSE(BM_elem_flag_test((BMElem *)bv3, BM_ELEM_SELECT));
  EXPECT_EQ(BM_elem_float_data_get(&bm->vdata, bv3, CD_PROP_FLOAT), 1.5f);
  EXPECT_EQ(BM_mesh_elem_count(bm, BM_VERT), 3);
  BM_mesh_free(bm);
}

TEST_F(BMeshCoreTest, DecimateCancelBeforeSetup)
{
  BMeshCreateParams params{};
  params.use_toolflags = true;
  BMesh *bm = BM_mesh_create(&bm_mesh_allocsize_default, &params);
  const float coords[3][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
  BMVert *verts[3];
  for (int i = 0; i < 3; ++i) {
    verts[i] = BM_vert_create(bm, coords[i], nullptr, BM_CREATE_NOP);
  }
  BM_face_create_verts(bm, verts, 3, nullptr, BM_CREATE_NOP, true);
  int calls = 0;
  BM_mesh_decimate_collapse(
      bm, 0.0f, nullptr, 1.0f, false, -1, 0.0f,
      [](void *userdata) {
        ++*static_cast<int *>(userdata);
        return true;
      },
      &calls);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(bm->totvert, 3);
  EXPECT_EQ(bm->totedge, 3);
  EXPECT_EQ(bm->totface, 1);
  BM_mesh_free(bm);
}

/* Enough faces/edges to enter the parallel setup path. Non-flat coordinates
 * exercise both quadric and topology costs without random input. */
static BMesh *make_decimate_grid(const int side)
{
  BMeshCreateParams params{};
  params.use_toolflags = true;
  BMesh *bm = BM_mesh_create(&bm_mesh_allocsize_default, &params);
  Array<BMVert *> verts(side * side);
  for (int y = 0; y < side; ++y) {
    for (int x = 0; x < side; ++x) {
      const float co[3] = {float(x), float(y), float((x * y) % 11) * 0.04f};
      verts[y * side + x] = BM_vert_create(bm, co, nullptr, BM_CREATE_NOP);
    }
  }
  for (int y = 0; y < side - 1; ++y) {
    for (int x = 0; x < side - 1; ++x) {
      const int i = y * side + x;
      BMVert *a[3] = {verts[i], verts[i + 1], verts[i + side + 1]};
      BMVert *b[3] = {verts[i], verts[i + side + 1], verts[i + side]};
      BM_face_create_verts(bm, a, 3, nullptr, BM_CREATE_NOP, true);
      BM_face_create_verts(bm, b, 3, nullptr, BM_CREATE_NOP, true);
    }
  }
  BM_mesh_normals_update(bm);
  BM_mesh_elem_index_ensure(bm, BM_ALL);
  return bm;
}

TEST_F(BMeshCoreTest, DecimateParallelSetupMatchesSerial)
{
  BMesh *serial = make_decimate_grid(64);
  BMesh *parallel = BM_mesh_copy(serial);
  BM_mesh_decimate_collapse(serial, 0.8f, nullptr, 1.0f, false, -1, 0.0f,
                            nullptr, nullptr, false);
  BM_mesh_decimate_collapse(parallel, 0.8f, nullptr, 1.0f, false, -1, 0.0f,
                            nullptr, nullptr, true);
  EXPECT_EQ(serial->totvert, parallel->totvert);
  EXPECT_EQ(serial->totedge, parallel->totedge);
  EXPECT_EQ(serial->totface, parallel->totface);
  EXPECT_EQ(serial->totloop, parallel->totloop);
  BM_mesh_elem_index_ensure(serial, BM_ALL);
  BM_mesh_elem_index_ensure(parallel, BM_ALL);
  BMIter a_iter, b_iter;
  BMVert *a = static_cast<BMVert *>(BM_iter_new(&a_iter, serial, BM_VERTS_OF_MESH, static_cast<void *>(nullptr)));
  BMVert *b = static_cast<BMVert *>(BM_iter_new(&b_iter, parallel, BM_VERTS_OF_MESH, static_cast<void *>(nullptr)));
  while (a && b) {
    for (int axis = 0; axis < 3; ++axis) {
      EXPECT_EQ(a->co[axis], b->co[axis]);
    }
    a = static_cast<BMVert *>(BM_iter_step(&a_iter));
    b = static_cast<BMVert *>(BM_iter_step(&b_iter));
  }
  EXPECT_EQ(a, nullptr);
  EXPECT_EQ(b, nullptr);
  BMFace *fa = static_cast<BMFace *>(BM_iter_new(&a_iter, serial, BM_FACES_OF_MESH, static_cast<void *>(nullptr)));
  BMFace *fb = static_cast<BMFace *>(BM_iter_new(&b_iter, parallel, BM_FACES_OF_MESH, static_cast<void *>(nullptr)));
  while (fa && fb) {
    EXPECT_EQ(fa->len, fb->len);
    if (fa->len == fb->len) {
      BMLoop *la = BM_FACE_FIRST_LOOP(fa);
      BMLoop *lb = BM_FACE_FIRST_LOOP(fb);
      for (int j = 0; j < fa->len; ++j) {
        EXPECT_EQ(BM_elem_index_get(la->v), BM_elem_index_get(lb->v));
        la = la->next;
        lb = lb->next;
      }
    }
    fa = static_cast<BMFace *>(BM_iter_step(&a_iter));
    fb = static_cast<BMFace *>(BM_iter_step(&b_iter));
  }
  EXPECT_EQ(fa, nullptr);
  EXPECT_EQ(fb, nullptr);
  BM_mesh_free(serial);
  BM_mesh_free(parallel);
}

TEST_F(BMeshCoreTest, LargeMeshIndexAndBeautyTessellation)
{
  BMesh *bm = make_decimate_grid(256);
  bm->elem_index_dirty |= BM_ALL;
  BM_mesh_elem_index_ensure(bm, BM_ALL);
  EXPECT_EQ(bm->elem_index_dirty & BM_ALL, 0);
  BMIter iter;
  BMVert *v;
  BMEdge *e;
  BMFace *f;
  int i;
  BM_ITER_MESH_INDEX (v, &iter, bm, BM_VERTS_OF_MESH, i) {
    EXPECT_EQ(BM_elem_index_get(v), i);
  }
  BM_ITER_MESH_INDEX (e, &iter, bm, BM_EDGES_OF_MESH, i) {
    EXPECT_EQ(BM_elem_index_get(e), i);
  }
  Array<std::array<BMLoop *, 3>> tris(bm->totloop - 2 * bm->totface);
  BM_mesh_calc_tessellation_beauty(bm, tris);
  int loop_index = 0;
  BM_ITER_MESH_INDEX (f, &iter, bm, BM_FACES_OF_MESH, i) {
    EXPECT_EQ(BM_elem_index_get(f), i);
    BMLoop *l = BM_FACE_FIRST_LOOP(f);
    for (int j = 0; j < 3; ++j) {
      EXPECT_EQ(BM_elem_index_get(l), loop_index++);
      EXPECT_EQ(tris[i][j], l);
      l = l->next;
    }
  }
  BM_mesh_free(bm);
}

TEST_F(BMeshCoreTest, ParallelIslandsSubdivision)
{
  BMeshCreateParams params{};
  params.use_toolflags = true;
  BMesh *source = BM_mesh_create(&bm_mesh_allocsize_default, &params);
  for (int island = 0; island < 2; ++island) {
    const float x = float(island * 10);
    const float coords[4][3] = {{x, 0, 0}, {x + 1, 0, 0}, {x + 1, 1, 0}, {x, 1, 0}};
    BMVert *v[4];
    for (int i = 0; i < 4; ++i) {
      v[i] = BM_vert_create(source, coords[i], nullptr, BM_CREATE_NOP);
    }
    BMFace *f = BM_face_create_verts(source, v, 4, nullptr, BM_CREATE_NOP, true);
    f->mat_nr = short(island);
    BM_face_select_set(source, f, true);
  }
  BM_mesh_normals_update(source);
  int partitions = 0;
  BMesh *result = BM_mesh_subdivide_islands_parallel(source, nullptr, nullptr, &partitions);
  EXPECT_EQ(source->totvert, 8);
  EXPECT_EQ(source->totface, 2);
  EXPECT_EQ(partitions, 2);
  EXPECT_NE(result, nullptr);
  if (result) {
    EXPECT_EQ(result->totvert, 18);
    EXPECT_EQ(result->totface, 8);
#ifndef NDEBUG
    EXPECT_TRUE(BM_mesh_is_valid(result));
#endif
    BMIter iter;
    BMFace *f;
    int materials[2] = {};
    BM_ITER_MESH (f, &iter, result, BM_FACES_OF_MESH) {
      if (f->mat_nr == 0 || f->mat_nr == 1) {
        ++materials[f->mat_nr];
      }
    }
    EXPECT_EQ(materials[0], 4);
    EXPECT_EQ(materials[1], 4);
    BM_mesh_free(result);
  }
  BMesh *cancelled = BM_mesh_subdivide_islands_parallel(
      source, [](void *) { return true; }, nullptr, &partitions);
  EXPECT_EQ(cancelled, nullptr);
  EXPECT_EQ(partitions, 0);
  if (cancelled) {
    BM_mesh_free(cancelled);
  }
  BM_mesh_free(source);
}

TEST_F(BMeshCoreTest, ConnectedSubdivisionWeldedMixedFaces)
{
  BMeshCreateParams params{};
  params.use_toolflags = true;
  BMesh *source = BM_mesh_create(&bm_mesh_allocsize_default, &params);
  const float co[5][3] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}, {2, 0, 0}};
  BMVert *v[5];
  for (int i = 0; i < 5; ++i) {
    v[i] = BM_vert_create(source, co[i], nullptr, BM_CREATE_NOP);
  }
  BMVert *quad[4] = {v[0], v[1], v[2], v[3]};
  BMVert *tri[3] = {v[1], v[4], v[2]};
  BMFace *q = BM_face_create_verts(source, quad, 4, nullptr, BM_CREATE_NOP, true);
  BMFace *t = BM_face_create_verts(source, tri, 3, nullptr, BM_CREATE_NOP, true);
  q->mat_nr = 1;
  t->mat_nr = 2;
  BM_face_select_set(source, q, true);
  BM_face_select_set(source, t, true);
  BMEdge *shared = BM_edge_exists(v[1], v[2]);
  BM_elem_flag_enable(shared, BM_ELEM_SEAM);
  BM_elem_flag_disable(shared, BM_ELEM_SMOOTH);
  source->act_face = q;
  BMesh *result = BM_mesh_subdivide_connected_parallel(source);
  EXPECT_NE(result, nullptr);
  EXPECT_EQ(source->totvert, 5);
  EXPECT_EQ(source->totface, 2);
  if (result) {
    EXPECT_EQ(result->totvert, 12);
    EXPECT_EQ(result->totedge, 19);
    EXPECT_EQ(result->totface, 8);
    EXPECT_EQ(result->totloop, 28);
    EXPECT_EQ(result->totvertsel, 12);
    EXPECT_EQ(result->totedgesel, 19);
    EXPECT_EQ(result->totfacesel, 8);
    EXPECT_EQ(result->act_face ? result->act_face->mat_nr : -1, 1);
    BMIter iter;
    BMVert *vert;
    int midpoints = 0;
    BM_ITER_MESH (vert, &iter, result, BM_VERTS_OF_MESH) {
      if (vert->co[0] == 1.0f && vert->co[1] == 0.5f) {
        ++midpoints;
      }
    }
    EXPECT_EQ(midpoints, 1);
    BMEdge *edge;
    int seam_count = 0;
    BM_ITER_MESH (edge, &iter, result, BM_EDGES_OF_MESH) {
      if (BM_elem_flag_test(edge, BM_ELEM_SEAM)) {
        ++seam_count;
        EXPECT_EQ(BM_edge_face_count(edge), 2);
        EXPECT_FALSE(BM_elem_flag_test(edge, BM_ELEM_SMOOTH));
      }
    }
    EXPECT_EQ(seam_count, 2);
    BMFace *face;
    int quads = 0, triangles = 0;
    BM_ITER_MESH (face, &iter, result, BM_FACES_OF_MESH) {
      if (face->len == 4 && face->mat_nr == 1) {
        ++quads;
      }
      if (face->len == 3 && face->mat_nr == 2) {
        ++triangles;
      }
    }
    EXPECT_EQ(quads, 4);
    EXPECT_EQ(triangles, 4);
#ifndef NDEBUG
    EXPECT_TRUE(BM_mesh_is_valid(result));
#endif
    BM_mesh_free(result);
  }
  BMesh *cancelled = BM_mesh_subdivide_connected_parallel(
      source, [](void *) { return true; }, nullptr);
  EXPECT_EQ(cancelled, nullptr);
  if (cancelled) {
    BM_mesh_free(cancelled);
  }
  BM_data_layer_add(source, &source->vdata, CD_PROP_INT32);
  BMesh *unsupported = BM_mesh_subdivide_connected_parallel(source);
  EXPECT_EQ(unsupported, nullptr);
  if (unsupported) {
    BM_mesh_free(unsupported);
  }
  BM_mesh_free(source);
}

TEST_F(BMeshCoreTest, ConnectedSubdivisionLargeGrid)
{
  BMesh *source = make_decimate_grid(64);
  BM_data_layer_add_named(source, &source->vdata, CD_PROP_FLOAT, "linear");
  BM_data_layer_add_named(source, &source->ldata, CD_PROP_FLOAT2, "UVMap");
  const int linear = CustomData_get_offset_named(&source->vdata, CD_PROP_FLOAT, "linear");
  const int uv = CustomData_get_offset_named(&source->ldata, CD_PROP_FLOAT2, "UVMap");
  BMIter iter;
  BMVert *v;
  BMFace *f;
  BM_ITER_MESH (v, &iter, source, BM_VERTS_OF_MESH) {
    BM_ELEM_CD_SET_FLOAT(v, linear, v->co[0] + v->co[1]);
  }
  BM_ITER_MESH (f, &iter, source, BM_FACES_OF_MESH) {
    BM_face_select_set(source, f, true);
    BMLoop *l = BM_FACE_FIRST_LOOP(f);
    for (int j = 0; j < f->len; ++j, l = l->next) {
      auto *p = static_cast<float *>(BM_ELEM_CD_GET_VOID_P(l, uv));
      p[0] = l->v->co[0];
      p[1] = l->v->co[1];
    }
  }
  const int verts = source->totvert;
  const int edges = source->totedge;
  const int faces = source->totface;
  BMesh *result = BM_mesh_subdivide_connected_parallel(source);
  EXPECT_NE(result, nullptr);
  if (result) {
    EXPECT_EQ(result->totvert, verts + edges);
    EXPECT_EQ(result->totedge, 2 * edges + 3 * faces);
    EXPECT_EQ(result->totface, 4 * faces);
    EXPECT_EQ(result->totloop, 12 * faces);
    EXPECT_EQ(result->totvert - result->totedge + result->totface, 1);
    int boundary = 0;
    BMEdge *e;
    BM_ITER_MESH (e, &iter, result, BM_EDGES_OF_MESH) {
      if (BM_edge_is_boundary(e)) {
        ++boundary;
      }
      else {
        EXPECT_TRUE(BM_edge_is_manifold(e));
      }
    }
    EXPECT_EQ(boundary, 8 * (64 - 1));
    const int out_linear = CustomData_get_offset_named(&result->vdata, CD_PROP_FLOAT, "linear");
    const int out_uv = CustomData_get_offset_named(&result->ldata, CD_PROP_FLOAT2, "UVMap");
    BM_ITER_MESH (v, &iter, result, BM_VERTS_OF_MESH) {
      EXPECT_FLOAT_EQ(BM_ELEM_CD_GET_FLOAT(v, out_linear), v->co[0] + v->co[1]);
    }
    BM_ITER_MESH (f, &iter, result, BM_FACES_OF_MESH) {
      BMLoop *l = BM_FACE_FIRST_LOOP(f);
      for (int j = 0; j < f->len; ++j, l = l->next) {
        const auto *p = static_cast<const float *>(BM_ELEM_CD_GET_VOID_P(l, out_uv));
        EXPECT_FLOAT_EQ(p[0], l->v->co[0]);
        EXPECT_FLOAT_EQ(p[1], l->v->co[1]);
      }
    }
    BM_mesh_free(result);
  }
  EXPECT_EQ(source->totvert, verts);
  EXPECT_EQ(source->totface, faces);
  BM_mesh_free(source);
}

TEST_F(BMeshCoreTest, ConnectedSubdivisionUVSeamAndAttributes)
{
  BMeshCreateParams params{};
  params.use_toolflags = true;
  BMesh *source = BM_mesh_create(&bm_mesh_allocsize_default, &params);
  BM_data_layer_add_named(source, &source->vdata, CD_PROP_FLOAT, "weight");
  BM_data_layer_add_named(source, &source->vdata, CD_PROP_BYTE_COLOR, "color");
  BM_data_layer_add_named(source, &source->ldata, CD_PROP_FLOAT2, "UVMap");
  BM_data_layer_add_named(source, &source->edata, CD_PROP_INT32, "edge_id");
  BM_data_layer_add_named(source, &source->pdata, CD_PROP_INT32, "face_id");
  const int weight = CustomData_get_offset_named(&source->vdata, CD_PROP_FLOAT, "weight");
  const int color = CustomData_get_offset_named(&source->vdata, CD_PROP_BYTE_COLOR, "color");
  const int uv = CustomData_get_offset_named(&source->ldata, CD_PROP_FLOAT2, "UVMap");
  const int edge_id = CustomData_get_offset_named(&source->edata, CD_PROP_INT32, "edge_id");
  const int face_id = CustomData_get_offset_named(&source->pdata, CD_PROP_INT32, "face_id");
  const float co[5][3] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}, {2, 0, 0}};
  BMVert *v[5];
  for (int i = 0; i < 5; ++i) {
    v[i] = BM_vert_create(source, co[i], nullptr, BM_CREATE_NOP);
    BM_ELEM_CD_SET_FLOAT(v[i], weight, co[i][1] * 2.0f);
    auto *rgba = static_cast<unsigned char *>(BM_ELEM_CD_GET_VOID_P(v[i], color));
    rgba[0] = static_cast<unsigned char>(co[i][1] * 200);
    rgba[1] = rgba[2] = 0;
    rgba[3] = 255;
  }
  BMVert *quad[4] = {v[0], v[1], v[2], v[3]};
  BMVert *tri[3] = {v[1], v[4], v[2]};
  BMFace *q = BM_face_create_verts(source, quad, 4, nullptr, BM_CREATE_NOP, true);
  BMFace *t = BM_face_create_verts(source, tri, 3, nullptr, BM_CREATE_NOP, true);
  BM_face_select_set(source, q, true);
  BM_face_select_set(source, t, true);
  q->mat_nr = 0;
  t->mat_nr = 1;
  for (BMFace *f : {q, t}) {
    BM_ELEM_CD_SET_INT(f, face_id, 42 + f->mat_nr);
    BMLoop *l = BM_FACE_FIRST_LOOP(f);
    for (int j = 0; j < f->len; ++j, l = l->next) {
      auto *p = static_cast<float *>(BM_ELEM_CD_GET_VOID_P(l, uv));
      p[0] = l->v->co[0] + 10.0f * f->mat_nr;
      p[1] = l->v->co[1];
    }
  }
  BMEdge *shared = BM_edge_exists(v[1], v[2]);
  BM_ELEM_CD_SET_INT(shared, edge_id, 91);

  BMesh *result = BM_mesh_subdivide_connected_parallel(source);
  EXPECT_NE(result, nullptr);
  if (result) {
    const int out_weight = CustomData_get_offset_named(&result->vdata, CD_PROP_FLOAT, "weight");
    const int out_color = CustomData_get_offset_named(&result->vdata, CD_PROP_BYTE_COLOR, "color");
    const int out_uv = CustomData_get_offset_named(&result->ldata, CD_PROP_FLOAT2, "UVMap");
    const int out_edge = CustomData_get_offset_named(&result->edata, CD_PROP_INT32, "edge_id");
    const int out_face = CustomData_get_offset_named(&result->pdata, CD_PROP_INT32, "face_id");
    EXPECT_EQ(result->totvert, 12);
    EXPECT_EQ(result->totface, 8);
    BMVert *mid = nullptr;
    BMVert *vert;
    BMEdge *e;
    BMFace *f;
    BMIter iter;
    BM_ITER_MESH (vert, &iter, result, BM_VERTS_OF_MESH) {
      EXPECT_FLOAT_EQ(BM_ELEM_CD_GET_FLOAT(vert, out_weight), vert->co[1] * 2.0f);
      if (vert->co[0] == 1.0f && vert->co[1] == 0.5f) {
        EXPECT_EQ(mid, nullptr);
        mid = vert;
        const auto *rgba = static_cast<const unsigned char *>(
            BM_ELEM_CD_GET_VOID_P(vert, out_color));
        EXPECT_EQ(rgba[0], 100);
        EXPECT_EQ(rgba[3], 255);
      }
    }
    EXPECT_NE(mid, nullptr);
    int inherited_edges = 0;
    BM_ITER_MESH (e, &iter, result, BM_EDGES_OF_MESH) {
      if (BM_ELEM_CD_GET_INT(e, out_edge) == 91) {
        ++inherited_edges;
        EXPECT_EQ(BM_edge_face_count(e), 2);
      }
    }
    EXPECT_EQ(inherited_edges, 2);
    int seam_corners[2] = {};
    BM_ITER_MESH (f, &iter, result, BM_FACES_OF_MESH) {
      EXPECT_EQ(BM_ELEM_CD_GET_INT(f, out_face), 42 + f->mat_nr);
      BMLoop *l = BM_FACE_FIRST_LOOP(f);
      for (int j = 0; j < f->len; ++j, l = l->next) {
        const auto *p = static_cast<const float *>(BM_ELEM_CD_GET_VOID_P(l, out_uv));
        EXPECT_FLOAT_EQ(p[0], l->v->co[0] + 10.0f * f->mat_nr);
        EXPECT_FLOAT_EQ(p[1], l->v->co[1]);
        if (l->v == mid && (f->mat_nr == 0 || f->mat_nr == 1)) {
          ++seam_corners[f->mat_nr];
        }
      }
    }
    EXPECT_EQ(seam_corners[0], 2);
    EXPECT_EQ(seam_corners[1], 3);
    BM_mesh_free(result);
  }
  EXPECT_EQ(source->totvert, 5);
  EXPECT_EQ(source->totface, 2);
  BM_mesh_free(source);
}

}  // namespace blender
