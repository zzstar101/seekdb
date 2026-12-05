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
#include "ob_expr_json_contains.h"
#include <cstring>
#include <optional>
#include <string>
#include "sql/engine/expr/ob_expr_json_func_helper.h"
#include "ob_expr_json_native_path.h"
#include "sql/engine/ob_exec_context.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;

namespace oceanbase
{
namespace sql
{

namespace
{
class ObJsonContainsCacheCtx : public ObExprOperatorCtx
{
public:
  ObJsonContainsCacheCtx()
    : ObExprOperatorCtx(),
      path_cache_(),
      has_cached_cand_(false),
      cached_cand_type_(ObMaxType),
      cached_cand_bytes_(),
      cached_cand_query_()
  {}
  virtual ~ObJsonContainsCacheCtx() {}

  JsonPathCache *get_path_cache() { return &path_cache_; }

  bool matches_candidate(ObObjType type, const ObString &bytes) const
  {
    return has_cached_cand_
        && cached_cand_type_ == type
        && cached_cand_bytes_.size() == static_cast<size_t>(bytes.length())
        && (bytes.empty()
            || 0 == std::memcmp(cached_cand_bytes_.data(), bytes.ptr(), bytes.length()));
  }

  const common::json::Query *get_cached_candidate() const
  {
    return cached_cand_query_.has_value() ? &(**cached_cand_query_) : nullptr;
  }

  void set_cached_candidate(ObObjType type,
                            const ObString &bytes,
                            rust::Box<common::json::Query> &&query)
  {
    cached_cand_type_ = type;
    cached_cand_bytes_.assign(bytes.ptr(), static_cast<size_t>(bytes.length()));
    cached_cand_query_.emplace(std::move(query));
    has_cached_cand_ = true;
  }

private:
  JsonPathCache path_cache_;
  bool has_cached_cand_;
  ObObjType cached_cand_type_;
  std::string cached_cand_bytes_;
  std::optional<rust::Box<common::json::Query>> cached_cand_query_;
};

ObJsonContainsCacheCtx *get_json_contains_cache_ctx(const uint64_t id, ObExecContext *exec_ctx)
{
  ObJsonContainsCacheCtx *cache_ctx = nullptr;
  if (ObExpr::INVALID_EXP_CTX_ID != id && OB_NOT_NULL(exec_ctx)) {
    cache_ctx = static_cast<ObJsonContainsCacheCtx *>(exec_ctx->get_expr_op_ctx(id));
    if (OB_ISNULL(cache_ctx)) {
      void *buf = nullptr;
      if (OB_SUCCESS == exec_ctx->create_expr_op_ctx(id, sizeof(ObJsonContainsCacheCtx), buf)
          && OB_NOT_NULL(buf)) {
        cache_ctx = new (buf) ObJsonContainsCacheCtx();
      }
    }
  }
  return cache_ctx;
}

int parse_native_json_query_from_bytes(const ObString &json_doc,
                                       const ObJsonInType input_type,
                                       std::optional<rust::Box<common::json::Query>> &query,
                                       const bool emit_user_error = true)
{
  int ret = OB_SUCCESS;
  query.emplace(common::json::new_query(
      rust::Slice<const uint8_t>(reinterpret_cast<const uint8_t *>(json_doc.ptr()), json_doc.length()),
      input_type != ObJsonInType::JSON_BIN,
      ObJsonExprHelper::get_json_text_depth_limit(
          ObJsonExprHelper::get_json_max_depth_config())));
  if ((*query)->status() != common::json::Status::Ok) {
    ret = (*query)->status() == common::json::Status::Depth
        ? OB_ERR_JSON_OUT_OF_DEPTH : OB_ERR_INVALID_JSON_TEXT_IN_PARAM;
    if (emit_user_error) {
      LOG_WARN("fail to parse JSON", K(ret), K((*query)->byte_offset()));
      if (ret == OB_ERR_JSON_OUT_OF_DEPTH) {
        LOG_USER_ERROR(OB_ERR_JSON_OUT_OF_DEPTH);
      } else {
        LOG_USER_ERROR(OB_ERR_INVALID_JSON_TEXT_IN_PARAM);
      }
    }
  }
  return ret;
}

int resolve_candidate_query(const ObExpr &expr,
                            ObEvalCtx &ctx,
                            MultimodeAlloctor &allocator,
                            ObJsonContainsCacheCtx *cache_ctx,
                            const ObDatum *pre_eval_datum,
                            std::optional<rust::Box<common::json::Query>> &owned_query,
                            const common::json::Query *&cand_ptr,
                            bool &is_null,
                            const bool emit_user_error = true)
{
  int ret = OB_SUCCESS;
  cand_ptr = nullptr;
  owned_query.reset();
  ObExpr *cand_arg = expr.args_[1];
  ObObjType val_type = cand_arg->datum_meta_.type_;
  const ObCollationType cs_type = cand_arg->datum_meta_.cs_type_;
  ObDatum *cand_datum = const_cast<ObDatum *>(pre_eval_datum);
  if (!ObJsonExprHelper::is_convertible_to_json(val_type)) {
    ret = OB_ERR_INVALID_TYPE_FOR_JSON;
    if (emit_user_error) {
      LOG_USER_ERROR(OB_ERR_INVALID_TYPE_FOR_JSON, 2, N_JSON_CONTAINS);
    }
  } else if (OB_ISNULL(cand_datum) && OB_FAIL(allocator.eval_arg(cand_arg, ctx, cand_datum))) {
  } else if (val_type == ObNullType || cand_datum->is_null()) {
    is_null = true;
  } else if (val_type != ObJsonType && !ob_is_string_type(val_type)) {
    ret = OB_ERR_INVALID_TYPE_FOR_OP;
    if (emit_user_error) {
      LOG_WARN("input type error", K(val_type));
    }
  } else if (OB_FAIL(ObJsonExprHelper::ensure_collation(val_type, cs_type))) {
  } else {
    bool allow_partial = false;
    ObString json_doc;
    ObJsonInType input_type = ObJsonExprHelper::get_json_internal_type(val_type);
    ObIJsonBase *partial_document = nullptr;
    DEFER(if (partial_document != nullptr) { partial_document->reset(); });
    if (ob_is_json(val_type)
        && ObJsonExprHelper::is_json_partial_update_mode(expr)
        && OB_FAIL(ObJsonExprHelper::is_allow_partial_update(
               expr, ctx, cand_datum->get_string(), allow_partial))) {
    } else if (allow_partial) {
      if (OB_FAIL(ObJsonExprHelper::get_json_for_partial_update(
              expr, *cand_arg, ctx, allocator, *cand_datum, partial_document))) {
      } else if (OB_FAIL(partial_document->get_raw_binary(json_doc, &allocator))) {
      } else {
        input_type = ObJsonInType::JSON_BIN;
      }
    } else if (OB_FAIL(ObTextStringHelper::read_real_string_data(
                   ctx.exec_ctx_, allocator, *cand_datum,
                   cand_arg->datum_meta_, cand_arg->obj_meta_.has_lob_header(), json_doc))) {
    }
    if (OB_SUCC(ret) && !is_null) {
      if (OB_NOT_NULL(cache_ctx) && !allow_partial && cache_ctx->matches_candidate(val_type, json_doc)) {
        cand_ptr = cache_ctx->get_cached_candidate();
      } else if (OB_FAIL(parse_native_json_query_from_bytes(
                     json_doc, input_type, owned_query, emit_user_error))) {
      } else if (OB_NOT_NULL(cache_ctx) && !allow_partial) {
        cache_ctx->set_cached_candidate(val_type, json_doc, std::move(*owned_query));
        owned_query.reset();
        cand_ptr = cache_ctx->get_cached_candidate();
      } else {
        cand_ptr = &(**owned_query);
      }
    }
  }
  return ret;
}

inline int apply_bool_result(const common::json::BoolResult &comparison,
                             const bool is_null_result,
                             ObDatum &res)
{
  int ret = OB_SUCCESS;
  if (comparison.platform_error != OB_SUCCESS) {
    ret = comparison.platform_error;
  } else if (comparison.status != common::json::Status::Ok) {
    ret = comparison.status == common::json::Status::NumericOverflow
              ? OB_NUMERIC_OVERFLOW
              : comparison.status == common::json::Status::UnsupportedComparison
                    ? OB_OP_NOT_ALLOW : OB_ERR_INVALID_JSON_TEXT_IN_PARAM;
  } else if (comparison.is_null || is_null_result) {
    res.set_null();
  } else {
    res.set_int(static_cast<int64_t>(comparison.value));
  }
  return ret;
}
} // namespace

ObExprJsonContains::ObExprJsonContains(ObIAllocator &alloc)
    : ObFuncExprOperator(alloc, T_FUN_SYS_JSON_CONTAINS, N_JSON_CONTAINS, MORE_THAN_ONE, VALID_FOR_GENERATED_COL, NOT_ROW_DIMENSION)
{
}

ObExprJsonContains::~ObExprJsonContains()
{
}

int ObExprJsonContains::calc_result_typeN(ObExprResType &type,
                                          ObExprResType *types_stack,
                                          int64_t param_num,
                                          ObExprTypeCtx &type_ctx) const
{
  UNUSED(type_ctx);
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num > 3)) {
    ret = OB_ERR_PARAM_SIZE;
    ObString func_name_(N_JSON_CONTAINS);
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else {
    type.set_int32();
    type.set_precision(DEFAULT_PRECISION_FOR_BOOL);
    type.set_scale(ObAccuracy::DDL_DEFAULT_ACCURACY[ObIntType].scale_);
    for (int64_t i = 0; OB_SUCC(ret) && i < 2; i++) {
      ObObjType in_type = types_stack[i].get_type();
      if (!ob_is_string_type(in_type)) {
      } else if (OB_FAIL(ObJsonExprHelper::is_valid_for_json(types_stack, i, N_JSON_CONTAINS))) {
      }
    }
    if (OB_SUCC(ret) && param_num == 3) {
      if (OB_FAIL(ObJsonExprHelper::is_valid_for_path(types_stack, 2))) {
      }
    }
  }
  return ret;
}

int ObExprJsonContains::eval_json_contains(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res)
{
  INIT_SUCC(ret);
  bool is_null_result = false;
  ObEvalCtx::TempAllocGuard tmp_alloc_g(ctx);
  MultimodeAlloctor temp_allocator(tmp_alloc_g.get_allocator());
  ObJsonContainsCacheCtx *cache_ctx = get_json_contains_cache_ctx(expr.expr_ctx_id_, &ctx.exec_ctx_);

  // Zero-alloc fast path: 2-arg JSON_CONTAINS(json_col, cand) without partial-update mode.
  ObExpr *target_arg = expr.args_[0];
  if (expr.arg_cnt_ == 2
      && target_arg->datum_meta_.type_ == ObJsonType
      && !ObJsonExprHelper::is_json_partial_update_mode(expr)) {
    ObDatum *target_datum = nullptr;
    std::optional<rust::Box<common::json::Query>> owned_cand;
    const common::json::Query *cand_ptr = nullptr;
    if (OB_FAIL(temp_allocator.eval_arg(target_arg, ctx, target_datum))) {
    } else if (target_datum->is_null()) {
      is_null_result = true;
      if (!ObJsonExprHelper::is_convertible_to_json(expr.args_[1]->datum_meta_.type_)) {
        ret = OB_ERR_INVALID_TYPE_FOR_JSON;
        LOG_USER_ERROR(OB_ERR_INVALID_TYPE_FOR_JSON, 2, N_JSON_CONTAINS);
      }
    } else if (OB_FAIL(resolve_candidate_query(
                   expr, ctx, temp_allocator, cache_ctx, nullptr, owned_cand, cand_ptr, is_null_result))) {
    } else if (!is_null_result) {
      ObString target_bin;
      if (OB_FAIL(ObTextStringHelper::read_real_string_data(
              ctx.exec_ctx_, temp_allocator, *target_datum,
              target_arg->datum_meta_, target_arg->obj_meta_.has_lob_header(), target_bin))) {
      } else {
        const common::json::BoolResult comparison = common::json::binary_contains_query(
            rust::Slice<const uint8_t>(
                reinterpret_cast<const uint8_t *>(target_bin.ptr()), target_bin.length()),
            *cand_ptr);
        ret = apply_bool_result(comparison, false, res);
      }
    }
    if (OB_SUCC(ret) && is_null_result) {
      res.set_null();
    }
    return ret;
  }

  std::optional<rust::Box<common::json::Query>> json_target;
  std::optional<rust::Box<common::json::Query>> owned_cand;
  const common::json::Query *cand_ptr = nullptr;
  if (OB_FAIL(get_native_json_query(
          expr, ctx, temp_allocator, 0, json_target, is_null_result))) {
  } else if (!ObJsonExprHelper::is_convertible_to_json(expr.args_[1]->datum_meta_.type_)) {
    ret = OB_ERR_INVALID_TYPE_FOR_JSON;
    LOG_USER_ERROR(OB_ERR_INVALID_TYPE_FOR_JSON, 2, N_JSON_CONTAINS);
  } else if (!is_null_result && OB_FAIL(resolve_candidate_query(
                 expr, ctx, temp_allocator, cache_ctx, nullptr, owned_cand, cand_ptr, is_null_result))) {
  }

  common::json::BoolResult comparison = common::json::BoolResult();
  if (!is_null_result && OB_SUCC(ret) && expr.arg_cnt_ == 3) {
    JsonPathCache ctx_cache;
    JsonPathCache *path_cache = OB_NOT_NULL(cache_ctx) ? cache_ctx->get_path_cache() : &ctx_cache;
    ObDatum *path_data = NULL;
    if (OB_FAIL(temp_allocator.eval_arg(expr.args_[2], ctx, path_data))) {
    } else if (expr.args_[2]->datum_meta_.type_ == ObNullType || path_data->is_null()) {
      is_null_result = true;
    } else {
      ObString path_val = path_data->get_string();
      const common::json::Path *json_path = NULL;
      if (OB_FAIL(ObJsonExprHelper::get_json_or_str_data(
              expr.args_[2], ctx, temp_allocator, path_val, is_null_result))) {
      } else if (OB_FAIL(find_and_add_native_path_cache(
                     path_cache, json_path, path_val, 2, false))) {
      } else {
        comparison = (*json_target)->contains_at_path(*cand_ptr, *json_path);
      }
    }
  } else if (!is_null_result && OB_SUCC(ret)) {
    comparison = (*json_target)->contains(*cand_ptr);
  }

  if (OB_SUCC(ret)) {
    ret = apply_bool_result(comparison, is_null_result, res);
  }
  return ret;
}

int ObExprJsonContains::eval_json_contains_batch(const ObExpr &expr,
                                                 ObEvalCtx &ctx,
                                                 const ObBitVector &skip,
                                                 const int64_t batch_size)
{
  INIT_SUCC(ret);
  if (batch_size <= 0) {
    return OB_SUCCESS;
  }
  ObExpr *target_arg = expr.args_[0];
  ObExpr *cand_arg = expr.args_[1];
  const bool fast_binary = (expr.arg_cnt_ == 2
                            && target_arg->datum_meta_.type_ == ObJsonType
                            && !ObJsonExprHelper::is_json_partial_update_mode(expr)
                            && !cand_arg->is_batch_result());
  if (!fast_binary) {
    ObDatum *results = expr.locate_batch_datums(ctx);
    ObBitVector &eval_flags = expr.get_evaluated_flags(ctx);
    ObEvalCtx::BatchInfoScopeGuard guard(ctx);
    guard.set_batch_size(batch_size);
    for (int64_t i = 0; OB_SUCC(ret) && i < batch_size; ++i) {
      if (skip.at(i) || eval_flags.at(i)) {
        continue;
      }
      guard.set_batch_idx(i);
      if (OB_FAIL(eval_json_contains(expr, ctx, results[i]))) {
      } else {
        eval_flags.set(i);
      }
    }
    return ret;
  }

  if (OB_FAIL(target_arg->eval_batch(ctx, skip, batch_size))) {
  } else {
    ObDatum *results = expr.locate_batch_datums(ctx);
    ObDatum *target_datums = target_arg->locate_batch_datums(ctx);
    const bool target_is_batch = target_arg->is_batch_result();
    ObBitVector &eval_flags = expr.get_evaluated_flags(ctx);
    ObJsonContainsCacheCtx *cache_ctx =
        get_json_contains_cache_ctx(expr.expr_ctx_id_, &ctx.exec_ctx_);

    bool cand_resolved = false;
    bool cand_is_null = false;
    std::optional<rust::Box<common::json::Query>> owned_cand;
    const common::json::Query *cand_ptr = nullptr;
    const bool target_has_lob_header = target_arg->obj_meta_.has_lob_header();

    static constexpr int64_t kMaxPackedRows = 256;
    static constexpr uint32_t kMaxPackedBytes = 8192;
    static constexpr int32_t kMaxInrowPackLen = 4096;
    uint8_t pack_buf[kMaxPackedBytes];
    uint32_t offsets[kMaxPackedRows];
    uint32_t lengths[kMaxPackedRows];
    int64_t row_idxs[kMaxPackedRows];
    uint8_t out_res[kMaxPackedRows];
    int64_t packed_cnt = 0;
    uint32_t packed_bytes = 0;

    auto flush_packed = [&]() -> int {
      int flush_ret = OB_SUCCESS;
      if (packed_cnt <= 0) {
        return OB_SUCCESS;
      }
      const common::json::BoolResult batch_res = common::json::binary_contains_query_batch(
          rust::Slice<const uint8_t>(pack_buf, packed_bytes),
          rust::Slice<const uint32_t>(offsets, static_cast<size_t>(packed_cnt)),
          rust::Slice<const uint32_t>(lengths, static_cast<size_t>(packed_cnt)),
          *cand_ptr,
          rust::Slice<uint8_t>(out_res, static_cast<size_t>(packed_cnt)));
      if (batch_res.platform_error != OB_SUCCESS || batch_res.status != common::json::Status::Ok) {
        ObDatum dummy;
        flush_ret = apply_bool_result(batch_res, false, dummy);
      } else {
        for (int64_t k = 0; k < packed_cnt; ++k) {
          const int64_t ridx = row_idxs[k];
          results[ridx].set_int(static_cast<int64_t>(out_res[k]));
          eval_flags.set(ridx);
        }
      }
      packed_cnt = 0;
      packed_bytes = 0;
      return flush_ret;
    };

    for (int64_t i = 0; OB_SUCC(ret) && i < batch_size; ++i) {
      if (skip.at(i) || eval_flags.at(i)) {
        continue;
      }
      const ObDatum &target_datum = target_is_batch ? target_datums[i] : target_datums[0];
      if (target_datum.is_null()) {
        if (!ObJsonExprHelper::is_convertible_to_json(cand_arg->datum_meta_.type_)) {
          if (OB_FAIL(flush_packed())) {
            break;
          }
          ret = OB_ERR_INVALID_TYPE_FOR_JSON;
          LOG_USER_ERROR(OB_ERR_INVALID_TYPE_FOR_JSON, 2, N_JSON_CONTAINS);
        } else {
          results[i].set_null();
          eval_flags.set(i);
        }
        continue;
      }
      if (!cand_resolved) {
        ObEvalCtx::TempAllocGuard cand_alloc_g(ctx);
        MultimodeAlloctor cand_allocator(cand_alloc_g.get_allocator());
        ObDatum *cand_datum = nullptr;
        if (OB_FAIL(cand_arg->eval(ctx, cand_datum))) {
          break;
        } else if (OB_FAIL(resolve_candidate_query(
                       expr, ctx, cand_allocator, cache_ctx, cand_datum,
                       owned_cand, cand_ptr, cand_is_null))) {
          break;
        }
        cand_resolved = true;
      }
      if (cand_is_null) {
        results[i].set_null();
        eval_flags.set(i);
        continue;
      }
      ObString target_bin;
      bool is_inrow = false;
      if (!target_has_lob_header) {
        target_bin = target_datum.get_string();
        is_inrow = true;
      } else if (target_datum.len_ >= static_cast<int32_t>(sizeof(ObLobCommon))
                 && !target_datum.get_lob_data().is_mem_loc_
                 && target_datum.get_lob_data().in_row_) {
        const ObLobCommon &lob = target_datum.get_lob_data();
        target_bin.assign_ptr(lob.get_inrow_data_ptr(),
                              static_cast<int32_t>(lob.get_byte_size(target_datum.len_)));
        is_inrow = true;
      }

      if (is_inrow && target_bin.length() >= 0 && target_bin.length() <= kMaxInrowPackLen) {
        const uint32_t len = static_cast<uint32_t>(target_bin.length());
        if (packed_cnt == kMaxPackedRows || packed_bytes + len > kMaxPackedBytes) {
          if (OB_FAIL(flush_packed())) {
            break;
          }
        }
        if (len > 0) {
          std::memcpy(pack_buf + packed_bytes, target_bin.ptr(), len);
        }
        offsets[packed_cnt] = packed_bytes;
        lengths[packed_cnt] = len;
        row_idxs[packed_cnt] = i;
        ++packed_cnt;
        packed_bytes += len;
      } else {
        if (OB_FAIL(flush_packed())) {
          break;
        }
        ObEvalCtx::TempAllocGuard row_alloc_g(ctx);
        MultimodeAlloctor row_allocator(row_alloc_g.get_allocator());
        if (!is_inrow && OB_FAIL(ObTextStringHelper::read_real_string_data(
                ctx.exec_ctx_, row_allocator, target_datum,
                target_arg->datum_meta_, target_has_lob_header, target_bin))) {
          break;
        }
        const common::json::BoolResult comparison = common::json::binary_contains_query(
            rust::Slice<const uint8_t>(
                reinterpret_cast<const uint8_t *>(target_bin.ptr()), target_bin.length()),
            *cand_ptr);
        if (OB_FAIL(apply_bool_result(comparison, false, results[i]))) {
        } else {
          eval_flags.set(i);
        }
      }
    }
    if (OB_SUCC(ret)) {
      ret = flush_packed();
    }
  }
  return ret;
}

int eval_json_contains_or_run_batch(const ObExpr *const *children,
                                    const int64_t child_cnt,
                                    const bool is_first_in_or,
                                    ObEvalCtx &ctx,
                                    ObBitVector &my_skip,
                                    const int64_t batch_size,
                                    ObDatum *results,
                                    ObBitVector &eval_flags,
                                    int64_t &skip_cnt,
                                    bool &fused)
{
  INIT_SUCC(ret);
  fused = false;
  static constexpr int64_t kMaxFusedCands = 32;
  static constexpr uint32_t kMaxCandBufBytes = 4096;
  if (child_cnt < 2 || child_cnt > kMaxFusedCands || batch_size <= 0
      || OB_ISNULL(children) || OB_ISNULL(results)) {
    return OB_SUCCESS;
  }

  const ObExpr *first_child = children[0];
  if (OB_ISNULL(first_child)
      || T_FUN_SYS_JSON_CONTAINS != first_child->type_
      || 2 != first_child->arg_cnt_
      || OB_ISNULL(first_child->args_[0])
      || ObJsonType != first_child->args_[0]->datum_meta_.type_) {
    return OB_SUCCESS;
  }
  ObExpr *target_arg = first_child->args_[0];
  for (int64_t k = 0; k < child_cnt; ++k) {
    const ObExpr *ch = children[k];
    if (OB_ISNULL(ch)
        || T_FUN_SYS_JSON_CONTAINS != ch->type_
        || 2 != ch->arg_cnt_
        || ch->args_[0] != target_arg
        || OB_ISNULL(ch->args_[1])
        || !ch->args_[1]->is_const_expr()
        || ch->args_[1]->is_batch_result()
        || ObJsonExprHelper::is_json_partial_update_mode(*ch)
        || !ObJsonExprHelper::is_convertible_to_json(ch->args_[1]->datum_meta_.type_)) {
      return OB_SUCCESS;
    }
    const ObObjType cand_type = ch->args_[1]->datum_meta_.type_;
    const ObCollationType cand_cs = ch->args_[1]->datum_meta_.cs_type_;
    if (cand_type != ObJsonType
        && (!ob_is_string_type(cand_type)
            || ObCharset::charset_type_by_coll(cand_cs) != CHARSET_UTF8MB4)) {
      return OB_SUCCESS;
    }
  }

  // Strictly validate all constant candidates before fusing: any NULL, parse error,
  // or non-scalar-string candidate bails out cleanly with fused=false (and without
  // leaking LOG_USER_ERROR into the thread warning buffer) so standard ObExprOr
  // preserves exact 3-valued logic and left-to-right error ordering.
  uint8_t cand_buf[kMaxCandBufBytes];
  uint32_t cand_offsets[kMaxFusedCands];
  uint32_t cand_lengths[kMaxFusedCands];
  uint32_t cand_bytes_used = 0;
  {
    ObEvalCtx::TempAllocGuard cand_alloc_g(ctx);
    MultimodeAlloctor cand_allocator(cand_alloc_g.get_allocator());
    for (int64_t k = 0; k < child_cnt; ++k) {
      const ObExpr &ch = *children[k];
      ObDatum *cand_datum = nullptr;
      bool cand_is_null = false;
      std::optional<rust::Box<common::json::Query>> owned_cand;
      const common::json::Query *cand_ptr = nullptr;
      ObJsonContainsCacheCtx *cache_ctx =
          get_json_contains_cache_ctx(ch.expr_ctx_id_, &ctx.exec_ctx_);
      if (OB_SUCCESS != ch.args_[1]->eval(ctx, cand_datum)
          || OB_ISNULL(cand_datum)
          || OB_SUCCESS != resolve_candidate_query(
                 ch, ctx, cand_allocator, cache_ctx, cand_datum,
                 owned_cand, cand_ptr, cand_is_null, false /* emit_user_error */)
          || cand_is_null
          || OB_ISNULL(cand_ptr)
          || !cand_ptr->query_is_scalar_string()) {
        return OB_SUCCESS;
      }
      const rust::Slice<const uint8_t> bin = cand_ptr->query_binary_bytes();
      if (bin.empty() || cand_bytes_used + bin.size() > kMaxCandBufBytes) {
        return OB_SUCCESS;
      }
      std::memcpy(cand_buf + cand_bytes_used, bin.data(), bin.size());
      cand_offsets[k] = cand_bytes_used;
      cand_lengths[k] = static_cast<uint32_t>(bin.size());
      cand_bytes_used += static_cast<uint32_t>(bin.size());
    }
  }

  if (OB_FAIL(target_arg->eval_batch(ctx, my_skip, batch_size))) {
    return ret;
  }

  const ObDatum *target_datums = target_arg->locate_batch_datums(ctx);
  const bool target_is_batch = target_arg->is_batch_result();
  const bool target_has_lob_header = target_arg->obj_meta_.has_lob_header();

  static constexpr int64_t kMaxPackedRows = 256;
  static constexpr uint32_t kMaxPackedBytes = 8192;
  static constexpr int32_t kMaxInrowPackLen = 4096;
  uint8_t pack_buf[kMaxPackedBytes];
  uint32_t offsets[kMaxPackedRows];
  uint32_t lengths[kMaxPackedRows];
  int64_t row_idxs[kMaxPackedRows];
  uint8_t out_res[kMaxPackedRows];
  int64_t packed_cnt = 0;
  uint32_t packed_bytes = 0;

  const rust::Slice<const uint8_t> cand_buf_slice(cand_buf, cand_bytes_used);
  const rust::Slice<const uint32_t> cand_off_slice(cand_offsets, static_cast<size_t>(child_cnt));
  const rust::Slice<const uint32_t> cand_len_slice(cand_lengths, static_cast<size_t>(child_cnt));

  auto apply_row_match = [&](const int64_t ridx, const bool matched) {
    if (matched) {
      results[ridx].set_bool(true);
      my_skip.set(ridx);
      ++skip_cnt;
    } else if (is_first_in_or) {
      results[ridx].set_bool(false);
    }
    if (is_first_in_or) {
      eval_flags.set(ridx);
    }
  };

  auto flush_packed = [&]() -> int {
    int flush_ret = OB_SUCCESS;
    if (packed_cnt <= 0) {
      return OB_SUCCESS;
    }
    const common::json::BoolResult batch_res = common::json::binary_contains_any_string_batch(
        rust::Slice<const uint8_t>(pack_buf, packed_bytes),
        rust::Slice<const uint32_t>(offsets, static_cast<size_t>(packed_cnt)),
        rust::Slice<const uint32_t>(lengths, static_cast<size_t>(packed_cnt)),
        cand_buf_slice,
        cand_off_slice,
        cand_len_slice,
        rust::Slice<uint8_t>(out_res, static_cast<size_t>(packed_cnt)));
    if (batch_res.platform_error != OB_SUCCESS || batch_res.status != common::json::Status::Ok) {
      ObDatum dummy;
      flush_ret = apply_bool_result(batch_res, false, dummy);
    } else {
      for (int64_t k = 0; k < packed_cnt; ++k) {
        apply_row_match(row_idxs[k], 0 != out_res[k]);
      }
    }
    packed_cnt = 0;
    packed_bytes = 0;
    return flush_ret;
  };

  for (int64_t j = 0; OB_SUCC(ret) && j < batch_size; ++j) {
    if (my_skip.at(j)) {
      continue;
    }
    const ObDatum &target_datum = target_is_batch ? target_datums[j] : target_datums[0];
    if (target_datum.is_null()) {
      results[j].set_null();
      if (is_first_in_or) {
        eval_flags.set(j);
      }
      continue;
    }
    ObString target_bin;
    bool is_inrow = false;
    if (!target_has_lob_header) {
      target_bin = target_datum.get_string();
      is_inrow = true;
    } else if (target_datum.len_ >= static_cast<int32_t>(sizeof(ObLobCommon))
               && !target_datum.get_lob_data().is_mem_loc_
               && target_datum.get_lob_data().in_row_) {
      const ObLobCommon &lob = target_datum.get_lob_data();
      target_bin.assign_ptr(lob.get_inrow_data_ptr(),
                            static_cast<int32_t>(lob.get_byte_size(target_datum.len_)));
      is_inrow = true;
    }

    if (is_inrow && target_bin.length() >= 0 && target_bin.length() <= kMaxInrowPackLen) {
      const uint32_t len = static_cast<uint32_t>(target_bin.length());
      if (packed_cnt == kMaxPackedRows || packed_bytes + len > kMaxPackedBytes) {
        if (OB_FAIL(flush_packed())) {
          break;
        }
      }
      if (len > 0) {
        std::memcpy(pack_buf + packed_bytes, target_bin.ptr(), len);
      }
      offsets[packed_cnt] = packed_bytes;
      lengths[packed_cnt] = len;
      row_idxs[packed_cnt] = j;
      ++packed_cnt;
      packed_bytes += len;
    } else {
      if (OB_FAIL(flush_packed())) {
        break;
      }
      ObEvalCtx::TempAllocGuard row_alloc_g(ctx);
      MultimodeAlloctor row_allocator(row_alloc_g.get_allocator());
      if (!is_inrow && OB_FAIL(ObTextStringHelper::read_real_string_data(
              ctx.exec_ctx_, row_allocator, target_datum,
              target_arg->datum_meta_, target_has_lob_header, target_bin))) {
        break;
      }
      const uint32_t single_off = 0;
      const uint32_t single_len = static_cast<uint32_t>(target_bin.length());
      uint8_t single_out = 0;
      const common::json::BoolResult single_res = common::json::binary_contains_any_string_batch(
          rust::Slice<const uint8_t>(
              reinterpret_cast<const uint8_t *>(target_bin.ptr()), target_bin.length()),
          rust::Slice<const uint32_t>(&single_off, 1),
          rust::Slice<const uint32_t>(&single_len, 1),
          cand_buf_slice,
          cand_off_slice,
          cand_len_slice,
          rust::Slice<uint8_t>(&single_out, 1));
      if (single_res.platform_error != OB_SUCCESS || single_res.status != common::json::Status::Ok) {
        ObDatum dummy;
        ret = apply_bool_result(single_res, false, dummy);
      } else {
        apply_row_match(j, 0 != single_out);
      }
    }
  }
  if (OB_SUCC(ret)) {
    ret = flush_packed();
  }
  if (OB_SUCC(ret)) {
    fused = true;
  }
  return ret;
}

int ObExprJsonContains::cg_expr(ObExprCGCtx &expr_cg_ctx,
                                const ObRawExpr &raw_expr,
                                ObExpr &rt_expr) const
{
  UNUSED(expr_cg_ctx);
  UNUSED(raw_expr);
  rt_expr.eval_func_ = eval_json_contains;
  rt_expr.eval_batch_func_ = eval_json_contains_batch;
  return OB_SUCCESS;
}

}
}
