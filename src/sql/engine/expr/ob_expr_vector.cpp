/*
 * Copyright (c) 2025 OceanBase.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define USING_LOG_PREFIX SQL_ENG
#include <cmath>
#if defined(__SSE2__) || defined(__AVX2__)
#include <immintrin.h>
#endif
#include "sql/engine/expr/ob_expr_vector.h"
#include "sql/engine/expr/ob_array_expr_utils.h"
#include "data_plane/vector/ob_vector_norm.h"

namespace oceanbase
{
namespace sql
{

ObExprVectorDistance::SparseVectorDisFunc::FuncPtrType ObExprVectorDistance::SparseVectorDisFunc::spiv_distance_funcs[] = 
{
  nullptr, // cosine_distance
  ObSparseVectorIpDistance::spiv_ip_distance_func,
  nullptr, // l2_distance
  nullptr, // l1_distance
  nullptr, // l2_square
  nullptr,
};

ObExprVector::ObExprVector(ObIAllocator &alloc,
                         ObExprOperatorType type,
                         const char *name,
                         int32_t param_num, 
                         int32_t dimension) : ObFuncExprOperator(alloc, type, name, param_num, VALID_FOR_GENERATED_COL, dimension) 
{
}
// [a,b,c,...] is array type, there is no dim_cnt_ in ObCollectionArrayType
int ObExprVector::calc_result_type2(
    ObExprResType &type,
    ObExprResType &type1,
    ObExprResType &type2,
    common::ObExprTypeCtx &type_ctx) const
{
  int ret = OB_SUCCESS;
  uint16_t unused_id = UINT16_MAX;
  if (OB_FAIL(ObArrayExprUtils::calc_cast_type2(type_, type1, type2, type_ctx, unused_id))) {
  } else {
    type.set_type(ObDoubleType);
    type.set_calc_type(ObDoubleType);
  }
  return ret;
}

int ObExprVector::calc_result_type1(
    ObExprResType &type,
    ObExprResType &type1,
    common::ObExprTypeCtx &type_ctx) const
{
  int ret = OB_SUCCESS; 
  if (OB_FAIL(ObArrayExprUtils::calc_cast_type(type_, type1, type_ctx))) {
  } else {
    type.set_type(ObDoubleType);
    type.set_calc_type(ObDoubleType);
  }
  return ret;
}

ObExprVectorDistance::ObExprVectorDistance(ObIAllocator &alloc)
    : ObExprVector(alloc, T_FUN_SYS_VECTOR_DISTANCE, N_VECTOR_DISTANCE, TWO_OR_THREE, NOT_ROW_DIMENSION)
{}

ObExprVectorDistance::ObExprVectorDistance(
    ObIAllocator &alloc,
    ObExprOperatorType type,
    const char *name,
    int32_t param_num, 
    int32_t dimension)
      : ObExprVector(alloc, type, name, param_num, dimension)
{}

int ObExprVectorDistance::calc_result_typeN(
    ObExprResType &type,
    ObExprResType *types_stack,
    int64_t param_num,
    common::ObExprTypeCtx &type_ctx) const
{
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num > 3)) {
    ObString func_name_(get_name());
    ret = OB_ERR_PARAM_SIZE;
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else if (OB_FAIL(calc_result_type2(type, types_stack[0], types_stack[1], type_ctx))) {
  }
  return ret;
}

int ObExprVectorDistance::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                                  ObExpr &rt_expr) const
{
  int ret = OB_SUCCESS;
  rt_expr.eval_func_ = ObExprVectorDistance::calc_distance;
  return ret;
}

int ObExprVectorDistance::calc_distance(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  int ret = OB_SUCCESS;
  ObVecDisType dis_type = ObVecDisType::EUCLIDEAN; // default metric
  if (3 == expr.arg_cnt_) {
    ObDatum *datum = NULL;
    if (OB_FAIL(expr.args_[2]->eval(ctx, datum))) {
    } else if (datum->is_null()) {
      ret = OB_INVALID_ARGUMENT;
    } else {
      dis_type = static_cast<ObVecDisType>(datum->get_int());
    }
  }
  if (FAILEDx(calc_distance(expr, ctx, res_datum, dis_type))) {
  }
  return ret;
}

int ObExprVectorDistance::calc_distance(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum, ObVecDisType dis_type)
{
  int ret = OB_SUCCESS;
  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  common::ObArenaAllocator &tmp_allocator = tmp_alloc_g.get_allocator();
  ObIArrayType *arr_l = NULL;
  ObIArrayType *arr_r = NULL;
  bool contain_null = false;
  double distance = 0.0;
  if (dis_type < ObVecDisType::COSINE || dis_type >= ObVecDisType::MAX_TYPE) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(ObArrayExprUtils::get_type_vector(*(expr.args_[0]), ctx, tmp_allocator, arr_l, contain_null))) {
  } else if (OB_FAIL(ObArrayExprUtils::get_type_vector(*(expr.args_[1]), ctx, tmp_allocator, arr_r, contain_null))) {
  } else if (contain_null) {
    res_datum.set_null();
  } else if (OB_ISNULL(arr_l) || OB_ISNULL(arr_r)) {
    ret = OB_ERR_UNEXPECTED;
  } else if ((arr_l->get_array_type()->is_sparse_vector_type() && !arr_r->get_array_type()->is_sparse_vector_type()) 
             || (!arr_l->get_array_type()->is_sparse_vector_type() && arr_r->get_array_type()->is_sparse_vector_type())) {
  } else if (arr_l->get_array_type()->is_sparse_vector_type() && arr_r->get_array_type()->is_sparse_vector_type()) {
    const ObMapType *spv_l = dynamic_cast<const ObMapType *>(arr_l);
    const ObMapType *spv_r = dynamic_cast<const ObMapType *>(arr_r);
    if (OB_ISNULL(spv_l) || OB_ISNULL(spv_r)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (dis_type != ObVecDisType::DOT) {
      ret = OB_NOT_SUPPORTED;
    } else if (OB_FAIL(SparseVectorDisFunc::spiv_distance_funcs[static_cast<int64_t>(dis_type)](spv_l, spv_r, distance))) {
    } else {
      res_datum.set_double(distance);
    }
  } else {
    if (OB_UNLIKELY(arr_l->size() != arr_r->size())) {
      ret = OB_ERR_INVALID_VECTOR_DIM;
    } else if (arr_l->contain_null() || arr_r->contain_null()) {
      ret = OB_ERR_NULL_VALUE;
    } else {
      const float *data_l = reinterpret_cast<const float*>(arr_l->get_data());
      const float *data_r = reinterpret_cast<const float*>(arr_r->get_data());
      const uint32_t size = arr_l->size();
      if (DisFunc<float>::distance_funcs[static_cast<int64_t>(dis_type)] == nullptr) {
        ret = OB_NOT_SUPPORTED;
      } else if (OB_FAIL(DisFunc<float>::distance_funcs[static_cast<int64_t>(dis_type)](data_l, data_r, size, distance))) {
        if (OB_ERR_NULL_VALUE == ret) {
          res_datum.set_null();
          ret = OB_SUCCESS; // ignore
        } else {
        }
      } else {
        res_datum.set_double(distance);
      }
    }
  }
  
  return ret;
}

ObExprVectorL1Distance::ObExprVectorL1Distance(ObIAllocator &alloc)
    : ObExprVectorDistance(alloc, T_FUN_SYS_L1_DISTANCE, N_VECTOR_L1_DISTANCE, 2, NOT_ROW_DIMENSION) {}

int ObExprVectorL1Distance::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                                    ObExpr &rt_expr) const
{
    int ret = OB_SUCCESS;  
    rt_expr.eval_func_ = ObExprVectorL1Distance::calc_l1_distance;
    return ret;
}

int ObExprVectorL1Distance::calc_l1_distance(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  return ObExprVectorDistance::calc_distance(expr, ctx, res_datum, ObVecDisType::MANHATTAN);
}

static int calc_l2_distance_batch(const ObExpr &expr,
                                  ObEvalCtx &ctx,
                                  const ObBitVector &skip,
                                  const int64_t batch_size);

ObExprVectorL2Distance::ObExprVectorL2Distance(ObIAllocator &alloc)
    : ObExprVectorDistance(alloc, T_FUN_SYS_L2_DISTANCE, N_VECTOR_L2_DISTANCE, 2, NOT_ROW_DIMENSION) {}

int ObExprVectorL2Distance::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                                    ObExpr &rt_expr) const
{
    int ret = OB_SUCCESS;  
    rt_expr.eval_func_ = ObExprVectorL2Distance::calc_l2_distance;
    rt_expr.eval_batch_func_ = calc_l2_distance_batch;
    return ret;
}

int ObExprVectorL2Distance::calc_l2_distance(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  return ObExprVectorDistance::calc_distance(expr, ctx, res_datum, ObVecDisType::EUCLIDEAN);
}

ObExprVectorL2Squared::ObExprVectorL2Squared(ObIAllocator &alloc)
    : ObExprVectorDistance(alloc, T_FUN_SYS_L2_SQUARED, N_VECTOR_L2_SQUARED, 2, NOT_ROW_DIMENSION) {}

int ObExprVectorL2Squared::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                                    ObExpr &rt_expr) const
{
    int ret = OB_SUCCESS;  
    rt_expr.eval_func_ = ObExprVectorL2Squared::calc_l2_squared;
    return ret;
}

int ObExprVectorL2Squared::calc_l2_squared(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  return ObExprVectorDistance::calc_distance(expr, ctx, res_datum, ObVecDisType::EUCLIDEAN_SQUARED);
}

static inline int calc_cosine_f32_hoisted_norm(const float *a,
                                               const float *b,
                                               const uint32_t dim,
                                               const double norm_b,
                                               double &distance)
{
  int ret = OB_SUCCESS;
  double ip = 0.0;
  double norm_a = 0.0;
  uint32_t i = 0;
#if defined(__AVX2__) && defined(__FMA__)
  __m256d v_ip = _mm256_setzero_pd();
  __m256d v_na = _mm256_setzero_pd();
  for (; i + 4 <= dim; i += 4) {
    __m256d va = _mm256_cvtps_pd(_mm_loadu_ps(a + i));
    __m256d vb = _mm256_cvtps_pd(_mm_loadu_ps(b + i));
    v_ip = _mm256_fmadd_pd(va, vb, v_ip);
    v_na = _mm256_fmadd_pd(va, va, v_na);
  }
  double ip_lanes[4];
  double na_lanes[4];
  _mm256_storeu_pd(ip_lanes, v_ip);
  _mm256_storeu_pd(na_lanes, v_na);
  ip = (ip_lanes[0] + ip_lanes[1]) + (ip_lanes[2] + ip_lanes[3]);
  norm_a = (na_lanes[0] + na_lanes[1]) + (na_lanes[2] + na_lanes[3]);
#elif defined(__SSE2__)
  __m128d v_ip = _mm_setzero_pd();
  __m128d v_na = _mm_setzero_pd();
  for (; i + 2 <= dim; i += 2) {
    __m128d va = _mm_cvtps_pd(_mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(a + i))));
    __m128d vb = _mm_cvtps_pd(_mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(b + i))));
    v_ip = _mm_add_pd(v_ip, _mm_mul_pd(va, vb));
    v_na = _mm_add_pd(v_na, _mm_mul_pd(va, va));
  }
  double ip_lanes[2];
  double na_lanes[2];
  _mm_storeu_pd(ip_lanes, v_ip);
  _mm_storeu_pd(na_lanes, v_na);
  ip = ip_lanes[0] + ip_lanes[1];
  norm_a = na_lanes[0] + na_lanes[1];
#endif
  for (; i < dim; ++i) {
    const double da = static_cast<double>(a[i]);
    const double db = static_cast<double>(b[i]);
    ip += da * db;
    norm_a += da * da;
  }
  if (OB_UNLIKELY(std::isinf(ip) || std::isinf(norm_a) || std::isinf(norm_b))) {
    ret = OB_NUMERIC_OVERFLOW;
  } else if (0.0 == norm_a || 0.0 == norm_b) {
    ret = OB_ERR_NULL_VALUE;
  } else {
    const double denom = std::sqrt(norm_a * norm_b);
    if (OB_UNLIKELY(0.0 == denom)) {
      ret = OB_ERR_NULL_VALUE;
    } else {
      const double sim = ip / denom;
      distance = common::ObVectorCosineDistance<float>::get_cosine_distance(sim);
    }
  }
  return ret;
}

static inline int calc_l2_f32_simd(const float *a,
                                   const float *b,
                                   const uint32_t dim,
                                   double &distance)
{
  int ret = OB_SUCCESS;
  double sum = 0.0;
  uint32_t i = 0;
#if defined(__AVX2__) && defined(__FMA__)
  __m256d v_sum = _mm256_setzero_pd();
  for (; i + 4 <= dim; i += 4) {
    __m256d va = _mm256_cvtps_pd(_mm_loadu_ps(a + i));
    __m256d vb = _mm256_cvtps_pd(_mm_loadu_ps(b + i));
    __m256d vd = _mm256_sub_pd(va, vb);
    v_sum = _mm256_fmadd_pd(vd, vd, v_sum);
  }
  double lanes[4];
  _mm256_storeu_pd(lanes, v_sum);
  sum = (lanes[0] + lanes[1]) + (lanes[2] + lanes[3]);
#elif defined(__SSE2__)
  __m128d v_sum = _mm_setzero_pd();
  for (; i + 2 <= dim; i += 2) {
    __m128d va = _mm_cvtps_pd(_mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(a + i))));
    __m128d vb = _mm_cvtps_pd(_mm_castsi128_ps(_mm_loadl_epi64(reinterpret_cast<const __m128i *>(b + i))));
    __m128d vd = _mm_sub_pd(va, vb);
    v_sum = _mm_add_pd(v_sum, _mm_mul_pd(vd, vd));
  }
  double lanes[2];
  _mm_storeu_pd(lanes, v_sum);
  sum = lanes[0] + lanes[1];
#endif
  for (; i < dim; ++i) {
    const double vd = static_cast<double>(a[i]) - static_cast<double>(b[i]);
    sum += vd * vd;
  }
  if (OB_UNLIKELY(std::isinf(sum))) {
    ret = OB_NUMERIC_OVERFLOW;
  } else {
    distance = std::sqrt(sum);
  }
  return ret;
}

template <ObExprVectorDistance::ObVecDisType DisType>
static int calc_vector_distance_batch_impl(const ObExpr &expr,
                                           ObEvalCtx &ctx,
                                           const ObBitVector &skip,
                                           const int64_t batch_size)
{
  int ret = OB_SUCCESS;
  ObExpr *arg_l = expr.args_[0];
  ObExpr *arg_r = expr.args_[1];
  const bool l_is_batch = arg_l->is_batch_result();
  const bool r_is_batch = arg_r->is_batch_result();
  if (!l_is_batch || r_is_batch
      || !arg_l->obj_meta_.is_collection_sql_type()
      || !arg_r->obj_meta_.is_collection_sql_type()) {
    // Fallback to row-by-row for non-standard shapes.
    ObDatum *results = expr.locate_batch_datums(ctx);
    ObBitVector &eval_flags = expr.get_evaluated_flags(ctx);
    ObEvalCtx::BatchInfoScopeGuard guard(ctx);
    guard.set_batch_size(batch_size);
    for (int64_t i = 0; OB_SUCC(ret) && i < batch_size; ++i) {
      if (skip.at(i) || eval_flags.at(i)) {
        continue;
      }
      guard.set_batch_idx(i);
      if (OB_FAIL(ObExprVectorDistance::calc_distance(expr, ctx, results[i], DisType))) {
      } else {
        eval_flags.set(i);
      }
    }
    return ret;
  }

  ObDatum *results = expr.locate_batch_datums(ctx);
  ObBitVector &eval_flags = expr.get_evaluated_flags(ctx);
  bool has_active = false;
  for (int64_t i = 0; i < batch_size; ++i) {
    if (!skip.at(i) && !eval_flags.at(i)) {
      has_active = true;
      break;
    }
  }
  if (!has_active) {
    return OB_SUCCESS;
  }
  if (OB_FAIL(arg_l->eval_batch(ctx, skip, batch_size))) {
    return ret;
  }
  ObDatum *datums_l = arg_l->locate_batch_datums(ctx);

  // Resolve constant RHS query vector and LHS UDT metadata once per batch.
  ObEvalCtx::TempAllocGuard const_alloc_g(ctx);
  common::ObArenaAllocator &const_alloc = const_alloc_g.get_allocator();
  ObIArrayType *arr_r = nullptr;
  bool r_is_null = false;
  ObSubSchemaValue subschema_l;
  if (OB_FAIL(ObArrayExprUtils::get_type_vector(*arg_r, ctx, const_alloc, arr_r, r_is_null))) {
    return ret;
  } else if (r_is_null) {
    for (int64_t i = 0; i < batch_size; ++i) {
      if (skip.at(i) || eval_flags.at(i)) {
        continue;
      }
      results[i].set_null();
      eval_flags.set(i);
    }
    return OB_SUCCESS;
  } else if (OB_ISNULL(arr_r)) {
    return OB_ERR_UNEXPECTED;
  } else if (arr_r->get_array_type()->is_sparse_vector_type()) {
    ObEvalCtx::BatchInfoScopeGuard guard(ctx);
    guard.set_batch_size(batch_size);
    for (int64_t i = 0; OB_SUCC(ret) && i < batch_size; ++i) {
      if (skip.at(i) || eval_flags.at(i)) {
        continue;
      }
      guard.set_batch_idx(i);
      if (OB_FAIL(ObExprVectorDistance::calc_distance(expr, ctx, results[i], DisType))) {
      } else {
        eval_flags.set(i);
      }
    }
    return ret;
  } else if (OB_FAIL(ctx.exec_ctx_.get_sqludt_meta_by_subschema_id(
                 arg_l->obj_meta_.get_subschema_id(), subschema_l))) {
    return ret;
  } else if (subschema_l.type_ >= OB_SUBSCHEMA_MAX_TYPE) {
    return OB_ERR_UNEXPECTED;
  }

  const ObSqlCollectionInfo *coll_info_l =
      reinterpret_cast<const ObSqlCollectionInfo *>(subschema_l.value_);
  ObCollectionArrayType *arr_type_l =
      static_cast<ObCollectionArrayType *>(coll_info_l->collection_meta_);
  if (arr_type_l->is_sparse_vector_type()) {
    ObEvalCtx::BatchInfoScopeGuard guard(ctx);
    guard.set_batch_size(batch_size);
    for (int64_t i = 0; OB_SUCC(ret) && i < batch_size; ++i) {
      if (skip.at(i) || eval_flags.at(i)) {
        continue;
      }
      guard.set_batch_idx(i);
      if (OB_FAIL(ObExprVectorDistance::calc_distance(expr, ctx, results[i], DisType))) {
      } else {
        eval_flags.set(i);
      }
    }
    return ret;
  }

  const ObCollectionArrayType *arr_type_r =
      static_cast<const ObCollectionArrayType *>(arr_r->get_array_type());
  const bool r_is_f32_vec =
      OB_NOT_NULL(arr_type_r)
      && arr_type_r->type_id_ == ObNestedType::OB_VECTOR_TYPE
      && OB_NOT_NULL(arr_type_r->element_type_)
      && arr_type_r->element_type_->type_id_ == ObNestedType::OB_BASIC_TYPE
      && static_cast<const ObCollectionBasicType *>(arr_type_r->element_type_)->basic_meta_.get_obj_type() == ObFloatType;
  if (!r_is_f32_vec) {
    ObEvalCtx::BatchInfoScopeGuard guard(ctx);
    guard.set_batch_size(batch_size);
    for (int64_t i = 0; OB_SUCC(ret) && i < batch_size; ++i) {
      if (skip.at(i) || eval_flags.at(i)) {
        continue;
      }
      guard.set_batch_idx(i);
      if (OB_FAIL(ObExprVectorDistance::calc_distance(expr, ctx, results[i], DisType))) {
      } else {
        eval_flags.set(i);
      }
    }
    return ret;
  }

  const float *data_r = reinterpret_cast<const float *>(arr_r->get_data());
  const uint32_t dim_r = arr_r->size();
  const bool r_has_null = arr_r->contain_null();
  const bool l_is_dense_f32_vec =
      arr_type_l->type_id_ == ObNestedType::OB_VECTOR_TYPE
      && OB_NOT_NULL(arr_type_l->element_type_)
      && arr_type_l->element_type_->type_id_ == ObNestedType::OB_BASIC_TYPE
      && static_cast<const ObCollectionBasicType *>(arr_type_l->element_type_)->basic_meta_.get_obj_type() == ObFloatType;
  if (arr_type_l->type_id_ == ObNestedType::OB_VECTOR_TYPE && !l_is_dense_f32_vec) {
    ObEvalCtx::BatchInfoScopeGuard guard(ctx);
    guard.set_batch_size(batch_size);
    for (int64_t i = 0; OB_SUCC(ret) && i < batch_size; ++i) {
      if (skip.at(i) || eval_flags.at(i)) {
        continue;
      }
      guard.set_batch_idx(i);
      if (OB_FAIL(ObExprVectorDistance::calc_distance(expr, ctx, results[i], DisType))) {
      } else {
        eval_flags.set(i);
      }
    }
    return ret;
  }
  const bool l_has_lob_header = arg_l->obj_meta_.has_lob_header();

  // Hoist constant RHS squared norm once per batch for COSINE.
  double norm_r = 0.0;
  if (DisType == ObExprVectorDistance::ObVecDisType::COSINE) {
    for (uint32_t k = 0; k < dim_r; ++k) {
      const double db = static_cast<double>(data_r[k]);
      norm_r += db * db;
    }
  }

  auto eval_row_distance = [&](const float *data_l, ObDatum &out_datum) -> int {
    double distance = 0.0;
    int calc_ret = OB_SUCCESS;
    if (DisType == ObExprVectorDistance::ObVecDisType::COSINE) {
      calc_ret = calc_cosine_f32_hoisted_norm(data_l, data_r, dim_r, norm_r, distance);
    } else {
      calc_ret = calc_l2_f32_simd(data_l, data_r, dim_r, distance);
    }
    if (OB_ERR_NULL_VALUE == calc_ret) {
      out_datum.set_null();
      calc_ret = OB_SUCCESS;
    } else if (OB_SUCCESS == calc_ret) {
      out_datum.set_double(distance);
    }
    return calc_ret;
  };

  ObArenaAllocator *fallback_alloc = nullptr;
  alignas(ObArenaAllocator) char fallback_alloc_buf[sizeof(ObArenaAllocator)];

  for (int64_t i = 0; OB_SUCC(ret) && i < batch_size; ++i) {
    if (skip.at(i) || eval_flags.at(i)) {
      continue;
    }
    if (datums_l[i].is_null()) {
      results[i].set_null();
      eval_flags.set(i);
      continue;
    }
    ObString blob_data = datums_l[i].get_string();
    // Zero-copy fast path for in-row dense float32 ObVectorF32Data LOBs.
    bool handled_fast = false;
    if (OB_LIKELY(l_is_dense_f32_vec && l_has_lob_header
                  && blob_data.length() >= static_cast<int64_t>(offsetof(ObLobCommon, buffer_)))) {
      const ObLobCommon *lob = reinterpret_cast<const ObLobCommon *>(blob_data.ptr());
      if (OB_LIKELY(lob->is_valid() && lob->in_row_ && !lob->is_mem_loc_
                    && !lob->opt_compress_ && !lob->opt_deduplicate_ && !lob->has_content_type_)) {
        const int64_t hdr_size = static_cast<int64_t>(offsetof(ObLobCommon, buffer_))
            + (lob->is_init_ ? static_cast<int64_t>(sizeof(ObLobData)) : 0);
        if (OB_LIKELY(blob_data.length() >= hdr_size)) {
          const int64_t byte_size = lob->get_byte_size(blob_data.length());
          if (OB_LIKELY(byte_size >= 0
                        && hdr_size + byte_size <= blob_data.length()
                        && (byte_size % static_cast<int64_t>(sizeof(float))) == 0)) {
            handled_fast = true;
            const uint32_t dim_l = static_cast<uint32_t>(byte_size / static_cast<int64_t>(sizeof(float)));
            if (OB_UNLIKELY(dim_l != dim_r)) {
              ret = OB_ERR_INVALID_VECTOR_DIM;
            } else if (OB_UNLIKELY(r_has_null)) {
              ret = OB_ERR_NULL_VALUE;
            } else {
              const float *data_l = reinterpret_cast<const float *>(lob->get_inrow_data_ptr());
              if (OB_FAIL(eval_row_distance(data_l, results[i]))) {
              } else {
                eval_flags.set(i);
              }
            }
          }
        }
      }
    }
    if (!handled_fast && OB_SUCC(ret)) {
      if (OB_ISNULL(fallback_alloc)) {
        fallback_alloc = new (fallback_alloc_buf) ObArenaAllocator("VecDisBatch");
      } else {
        fallback_alloc->reuse();
      }
      ObIArrayType *arr_l = nullptr;
      if (OB_FAIL(ObTextStringHelper::read_real_string_data(
              ctx.exec_ctx_, fallback_alloc, ObLongTextType, CS_TYPE_BINARY, l_has_lob_header, blob_data))) {
      } else if (OB_FAIL(ObArrayTypeObjFactory::construct(*fallback_alloc, *arr_type_l, arr_l, true))) {
      } else if (OB_FAIL(arr_l->init(blob_data))) {
      } else if (OB_UNLIKELY(arr_l->size() != dim_r)) {
        ret = OB_ERR_INVALID_VECTOR_DIM;
      } else if (arr_l->contain_null() || r_has_null) {
        ret = OB_ERR_NULL_VALUE;
      } else {
        const float *data_l = reinterpret_cast<const float *>(arr_l->get_data());
        if (OB_FAIL(eval_row_distance(data_l, results[i]))) {
        } else {
          eval_flags.set(i);
        }
      }
    }
  }
  if (OB_NOT_NULL(fallback_alloc)) {
    fallback_alloc->~ObArenaAllocator();
  }
  return ret;
}

static int calc_cosine_distance_batch(const ObExpr &expr,
                                      ObEvalCtx &ctx,
                                      const ObBitVector &skip,
                                      const int64_t batch_size)
{
  return calc_vector_distance_batch_impl<ObExprVectorDistance::ObVecDisType::COSINE>(
      expr, ctx, skip, batch_size);
}

static int calc_l2_distance_batch(const ObExpr &expr,
                                  ObEvalCtx &ctx,
                                  const ObBitVector &skip,
                                  const int64_t batch_size)
{
  return calc_vector_distance_batch_impl<ObExprVectorDistance::ObVecDisType::EUCLIDEAN>(
      expr, ctx, skip, batch_size);
}

ObExprVectorCosineDistance::ObExprVectorCosineDistance(ObIAllocator &alloc)
    : ObExprVectorDistance(alloc, T_FUN_SYS_COSINE_DISTANCE, N_VECTOR_COS_DISTANCE, 2, NOT_ROW_DIMENSION) {}

int ObExprVectorCosineDistance::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                                    ObExpr &rt_expr) const
{
    int ret = OB_SUCCESS;  
    rt_expr.eval_func_ = ObExprVectorCosineDistance::calc_cosine_distance;
    rt_expr.eval_batch_func_ = calc_cosine_distance_batch;
    return ret;
}

int ObExprVectorCosineDistance::calc_cosine_distance(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  return ObExprVectorDistance::calc_distance(expr, ctx, res_datum, ObVecDisType::COSINE);
}

ObExprVectorIPDistance::ObExprVectorIPDistance(ObIAllocator &alloc)
    : ObExprVectorDistance(alloc, T_FUN_SYS_INNER_PRODUCT, N_VECTOR_INNER_PRODUCT, 2, NOT_ROW_DIMENSION) {}

int ObExprVectorIPDistance::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                                    ObExpr &rt_expr) const
{
    int ret = OB_SUCCESS;  
    rt_expr.eval_func_ = ObExprVectorIPDistance::calc_inner_product;
    return ret;
}

int ObExprVectorIPDistance::calc_inner_product(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  return ObExprVectorDistance::calc_distance(expr, ctx, res_datum, ObVecDisType::DOT);
}

ObExprVectorNegativeIPDistance::ObExprVectorNegativeIPDistance(ObIAllocator &alloc)
    : ObExprVectorDistance(alloc, T_FUN_SYS_NEGATIVE_INNER_PRODUCT, N_VECTOR_NEGATIVE_INNER_PRODUCT, 2, NOT_ROW_DIMENSION) {}

int ObExprVectorNegativeIPDistance::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                                    ObExpr &rt_expr) const
{
    int ret = OB_SUCCESS;  
    rt_expr.eval_func_ = ObExprVectorNegativeIPDistance::calc_negative_inner_product;
    return ret;
}

int ObExprVectorNegativeIPDistance::calc_negative_inner_product(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(ObExprVectorDistance::calc_distance(expr, ctx, res_datum, ObVecDisType::DOT))) {
  } else if (!res_datum.is_null() && res_datum.get_double() != 0) {
    double value = -1 * res_datum.get_double();
    res_datum.set_double(value);
  }
  return ret;
}

ObExprVectorDims::ObExprVectorDims(ObIAllocator &alloc)
    : ObExprVector(alloc, T_FUN_SYS_VECTOR_DIMS, N_VECTOR_DIMS, 1, NOT_ROW_DIMENSION) {}

int ObExprVectorDims::calc_result_type1(
    ObExprResType &type,
    ObExprResType &type1,
    common::ObExprTypeCtx &type_ctx) const
{
  int ret = OB_SUCCESS; 
  if (OB_FAIL(ObArrayExprUtils::calc_cast_type(type_, type1, type_ctx))) {
  } else {
    type.set_type(ObIntType);
    type.set_precision(ObAccuracy::DDL_DEFAULT_ACCURACY[ObIntType].precision_);
    type.set_scale(ObAccuracy::DDL_DEFAULT_ACCURACY[ObIntType].scale_);
    type.set_calc_type(ObIntType);
  }
  return ret;
}
int ObExprVectorDims::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                                    ObExpr &rt_expr) const
{
    int ret = OB_SUCCESS;
    rt_expr.eval_func_ = ObExprVectorDims::calc_dims;
    if (rt_expr.arg_cnt_ != 1 || OB_ISNULL(rt_expr.args_)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (rt_expr.args_[0]->type_ == T_FUN_SYS_CAST) {
      // return error if cast failed
      rt_expr.args_[0]->extra_  &= ~CM_WARN_ON_FAIL;
    }
    return ret;
}

int ObExprVectorDims::calc_dims(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  int ret = OB_SUCCESS;
  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  common::ObArenaAllocator &tmp_allocator = tmp_alloc_g.get_allocator();
  ObIArrayType *arr = NULL;
  bool contain_null = false;
  if (OB_FAIL(ObArrayExprUtils::get_type_vector(*(expr.args_[0]), ctx, tmp_allocator, arr, contain_null))) {
  } else if (contain_null) {
    res_datum.set_null();
  } else if (OB_ISNULL(arr)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (arr->contain_null()) {
    ret = OB_ERR_NULL_VALUE;
  } else {
    res_datum.set_int(arr->size());
  }
  return ret;
}

ObExprVectorNorm::ObExprVectorNorm(ObIAllocator &alloc)
    : ObExprVector(alloc, T_FUN_SYS_VECTOR_NORM, N_VECTOR_NORM, 1, NOT_ROW_DIMENSION) {}

int ObExprVectorNorm::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                                    ObExpr &rt_expr) const
{
    int ret = OB_SUCCESS;  
    rt_expr.eval_func_ = ObExprVectorNorm::calc_norm;
    if (rt_expr.arg_cnt_ != 1 || OB_ISNULL(rt_expr.args_)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (rt_expr.args_[0]->type_ == T_FUN_SYS_CAST) {
      // return error if cast failed
      rt_expr.args_[0]->extra_  &= ~CM_WARN_ON_FAIL;
    }
    return ret;
}

int ObExprVectorNorm::calc_norm(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  int ret = OB_SUCCESS;
  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  common::ObArenaAllocator &tmp_allocator = tmp_alloc_g.get_allocator();
  ObIArrayType *arr = NULL;
  bool contain_null = false;
  if (OB_FAIL(ObArrayExprUtils::get_type_vector(*(expr.args_[0]), ctx, tmp_allocator, arr, contain_null))) {
  } else if (contain_null) {
    res_datum.set_null();
  } else if (OB_ISNULL(arr)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (arr->contain_null()) {
    ret = OB_ERR_NULL_VALUE;
  } else {
    double norm = 0.0;
    const float *data = reinterpret_cast<const float*>(arr->get_data());
    if (OB_FAIL(ObVectorNorm::vector_norm_func(data, arr->size(), norm))) {
    } else {
      res_datum.set_double(norm);
    }
  }
  return ret;
}

} // sql
} // oceanbase
