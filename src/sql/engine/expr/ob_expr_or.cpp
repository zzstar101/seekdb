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
#include "sql/engine/expr/ob_expr_or.h"
#include "sql/engine/expr/ob_expr_json_func_helper.h"

namespace oceanbase
{
using namespace common;
namespace sql
{

int eval_json_contains_or_run_batch(const ObExpr *const *children,
                                    int64_t child_cnt,
                                    bool is_first_in_or,
                                    ObEvalCtx &ctx,
                                    ObBitVector &my_skip,
                                    int64_t batch_size,
                                    ObDatum *results,
                                    ObBitVector &eval_flags,
                                    int64_t &skip_cnt,
                                    bool &fused);

ObExprOr::ObExprOr(ObIAllocator &alloc)
    : ObLogicalExprOperator(alloc, T_OP_OR, N_OR, PARAM_NUM_UNKNOWN, NOT_ROW_DIMENSION)
{
  param_lazy_eval_ = true;
}

int ObExprOr::calc_result_typeN(ObExprResType &type,
                                ObExprResType *types_stack,
                                int64_t param_num,
                                ObExprTypeCtx &type_ctx) const
{
  UNUSED(type_ctx);
  UNUSED(types_stack);
  UNUSED(param_num);
  int ret = OB_SUCCESS;
  //just keep enumset as origin
  type.set_int32();
  type.set_precision(DEFAULT_PRECISION_FOR_BOOL);
  type.set_scale(DEFAULT_SCALE_FOR_INTEGER);
  return ret;
}


// create table t1 as (select null or ''); -> NULL;
// create table t1 as (select 1 or ''); -> 1;
// create table t1 as (select 0 or ''); -> 0;
/*static int calc_with_one_empty_str(const ObDatum &in_datum, ObDatum &out_datum)
{
  int ret = OB_SUCCESS;
  if (in_datum.is_null()) {
    out_datum.set_null();
  } else {
    out_datum.set_bool(in_datum.get_bool());
  }
  return ret;
}*/

static int calc_or_expr2(const ObDatum &left, const ObDatum &right, ObDatum &res)
{
  int ret = OB_SUCCESS;
  if (left.is_true() || right.is_true()) {
    res.set_true();
  } else if (left.is_null() || right.is_null()) {
    res.set_null();
  } else {
    res.set_false();
  }
  return ret;
}
// Special processing:
// 1. select null or ''; -> or result is 0
//    Reason: For the select statement, cast_mode will automatically add WARN_ON_FAIL, so an empty string is converted to a number when,
//    Result is 0, error code is overwritten, the above statement will return 0
// 2. create table t1 as (select null or ''); -> the result of or is NULL
//    Reason: For non-select/explain statements, cast_mode does not have WARN_ON_FAIL, so the above empty string conversion to number,
//    report OB_ERR_TRUNCATED_WRONG_VALUE_FOR_FIELD, but for compatibility with MySQL, special handling will be performed here,
//    Overwrite the error code, and the result of or should be NULL rather than 0
//
// The special handling mentioned above applies when an empty string reaches OR
// evaluation directly.
int calc_or_exprN(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res_datum)
{
  int ret = OB_SUCCESS;
  ObDatum *tmp_res = NULL;
  ObDatum *child_res = NULL;
  if (OB_FAIL(expr.args_[0]->eval(ctx, tmp_res))) {
  } else if (tmp_res->is_null()) {
    res_datum.set_null();
  } else {
    res_datum.set_bool(tmp_res->get_bool());
  }
  if (OB_SUCC(ret) && !res_datum.is_true()) {
    for (int64_t i = 1; OB_SUCC(ret) && i < expr.arg_cnt_; ++i) {
      if (OB_FAIL(expr.args_[i]->eval(ctx, child_res))) {
      }
      if (OB_SUCC(ret)) {
        if (OB_FAIL(calc_or_expr2(res_datum, *child_res, res_datum))) {
        } else if (res_datum.is_true()) {
          break;
        }
      }
    }
  }
  return ret;
}

int ObExprOr::cg_expr(ObExprCGCtx &expr_cg_ctx, const ObRawExpr &raw_expr,
                       ObExpr &rt_expr) const
{
  int ret = OB_SUCCESS;
  UNUSED(expr_cg_ctx);
  if (OB_ISNULL(rt_expr.args_) || OB_UNLIKELY(2 > rt_expr.arg_cnt_) ||
      OB_UNLIKELY(rt_expr.arg_cnt_ != raw_expr.get_param_count())) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    rt_expr.eval_func_ = calc_or_exprN;
    rt_expr.eval_batch_func_ = eval_or_batch_exprN;
  }
  return ret;
}

int ObExprOr::eval_or_batch_exprN(const ObExpr &expr, ObEvalCtx &ctx,
                                    const ObBitVector &skip, const int64_t batch_size)
{
  int ret = OB_SUCCESS;
  ObDatum *results = expr.locate_batch_datums(ctx);
  if (OB_ISNULL(results)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    ObBitVector &eval_flags = expr.get_evaluated_flags(ctx);
    ObBitVector &my_skip = expr.get_pvt_skip(ctx);
    my_skip.deep_copy(skip, batch_size);
    const int64_t real_param = batch_size - my_skip.accumulate_bit_cnt(batch_size);
    int64_t skip_cnt = 0; // record the number of skips in a batch, all parameters are skipped to end

    for (int64_t arg_idx = 0; OB_SUCC(ret) && arg_idx < expr.arg_cnt_ && skip_cnt < real_param; ) {
      const bool is_first = (0 == arg_idx);
      const ObExpr *cur_arg = expr.args_[arg_idx];
      // General-purpose fusion for contiguous JSON_CONTAINS(same_json_col, const_str) OR chains:
      // decodes each row's binary JSON array once instead of K times while preserving exact
      // SQL 3-valued logic and left-to-right error semantics.
      if (arg_idx + 1 < expr.arg_cnt_
          && OB_NOT_NULL(cur_arg)
          && T_FUN_SYS_JSON_CONTAINS == cur_arg->type_
          && 2 == cur_arg->arg_cnt_
          && OB_NOT_NULL(cur_arg->args_[0])
          && ObJsonType == cur_arg->args_[0]->datum_meta_.type_
          && OB_NOT_NULL(cur_arg->args_[1])
          && cur_arg->args_[1]->is_const_expr()) {
        int64_t run_end = arg_idx + 1;
        const ObExpr *shared_target = cur_arg->args_[0];
        while (run_end < expr.arg_cnt_
               && (run_end - arg_idx) < 32
               && OB_NOT_NULL(expr.args_[run_end])
               && T_FUN_SYS_JSON_CONTAINS == expr.args_[run_end]->type_
               && 2 == expr.args_[run_end]->arg_cnt_
               && expr.args_[run_end]->args_[0] == shared_target
               && OB_NOT_NULL(expr.args_[run_end]->args_[1])
               && expr.args_[run_end]->args_[1]->is_const_expr()) {
          ++run_end;
        }
        if (run_end - arg_idx >= 2) {
          bool fused = false;
          if (OB_FAIL(eval_json_contains_or_run_batch(
                  &expr.args_[arg_idx],
                  run_end - arg_idx,
                  is_first,
                  ctx,
                  my_skip,
                  batch_size,
                  results,
                  eval_flags,
                  skip_cnt,
                  fused))) {
            break;
          } else if (fused) {
            arg_idx = run_end;
            continue;
          }
        }
      }

      const bool is_last = (arg_idx == expr.arg_cnt_ - 1);
      if (OB_FAIL(expr.args_[arg_idx]->eval_batch(ctx, my_skip, batch_size))) {
      } else if (expr.args_[arg_idx]->is_batch_result()) {
        ObDatum *datum_array = expr.args_[arg_idx]->locate_batch_datums(ctx);
        for (int64_t j = 0; j < batch_size; ++j) {
          if (my_skip.at(j)) {
            continue;
          }
          const ObDatum &curr_datum = datum_array[j];
          if (curr_datum.is_null()) {
            results[j].set_null();
          } else if (true == curr_datum.get_bool()) {
            results[j].set_bool(true);
            if (!is_last) {
              my_skip.set(j);
              ++skip_cnt;
            }
          } else if (is_first) {
            results[j].set_bool(false);
          }
          if (is_first) {
            eval_flags.set(j);
          }
        }
      } else {
        const ObDatum &curr_datum = expr.args_[arg_idx]->locate_expr_datum(ctx);
        for (int64_t j = 0; j < batch_size; ++j) {
          if (my_skip.at(j)) {
            continue;
          }
          if (curr_datum.is_null()) {
            results[j].set_null();
          } else if (true == curr_datum.get_bool()) {
            results[j].set_bool(true);
            if (!is_last) {
              my_skip.set(j);
              ++skip_cnt;
            }
          } else if (is_first) {
            results[j].set_bool(false);
          }
          if (is_first) {
            eval_flags.set(j);
          }
        }
      }
      ++arg_idx;
    }
  }
  return ret;
}


}
}
