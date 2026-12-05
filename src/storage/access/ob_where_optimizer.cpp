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
#define USING_LOG_PREFIX STORAGE
#include "ob_where_optimizer.h"
#include "storage/access/ob_table_access_param.h"

namespace oceanbase
{
namespace storage
{
#define REORDER_FILTER_INTERVAL 32
ObWhereOptimizer::ObWhereOptimizer() 
  : iter_param_(nullptr)
  , filter_(nullptr)
  , batch_num_(0)
  , reorder_filter_times_(0)
  , reorder_filter_interval_(1)
  , disable_bypass_(false)
  , is_inited_(false)
{
}

int ObWhereOptimizer::init(
  const ObTableIterParam *iter_param,
  sql::ObPushdownFilterExecutor *filter)
{
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(is_inited_)) {
    ret = OB_INIT_TWICE;
  } else if (OB_ISNULL(iter_param_ = iter_param) || OB_ISNULL(filter_ = filter)) {
    ret = OB_INVALID_ARGUMENT;
  } else {
    filter_conditions_.reset();
    batch_num_ = 0;
    reorder_filter_times_ = 0;
    reorder_filter_interval_ = 1;
    disable_bypass_ = false;
    static_reorder_and_filters(filter);
    judge_filter_whether_enable_reorder(filter);
    is_inited_ = true;
  }
  return ret;
}

void ObWhereOptimizer::reset()
{
  iter_param_ = nullptr;
  filter_ = nullptr;
  filter_conditions_.reset();
  batch_num_ = 0;
  reorder_filter_times_ = 0;
  reorder_filter_interval_ = 1;
  disable_bypass_ = false;
  is_inited_ = false;
}

void ObWhereOptimizer::reuse()
{
  iter_param_ = nullptr;
  filter_ = nullptr;
  filter_conditions_.reuse();
  batch_num_ = 0;
  reorder_filter_times_ = 0;
  reorder_filter_interval_ = 1;
  disable_bypass_ = false;
  is_inited_ = false;
}

int ObWhereOptimizer::analyze(bool &reordered)
{
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(!is_inited_)) {
    ret = OB_NOT_INIT;
  } else {
    ret = analyze_impl(*filter_, reordered);
  }
  return ret;
}

int ObWhereOptimizer::get_static_and_child_tier(const sql::ObPushdownFilterExecutor *child)
{
  // Tier 0: selective fixed-width scalar pure WHITE_FILTER (EQ/LT/LE/GT/GE/BT/IN)
  // Tier 1: fixed-width scalar pure WHITE_FILTER (NE/IS_NULL/IS_NOT_NULL)
  // Tier 2: variable-width/string/LOB pure WHITE_FILTER
  // Tier 3: BLACK_FILTER, OR, AND, DYNAMIC, SEMISTRUCT, SAMPLE, EXTERNAL (never reordered relative to each other)
  int tier = 3;
  if (nullptr != child && sql::PushdownExecutorType::WHITE_FILTER_EXECUTOR == child->get_type()) {
    const sql::ObWhiteFilterExecutor *white = static_cast<const sql::ObWhiteFilterExecutor *>(child);
    const sql::ObWhiteFilterOperatorType op = white->get_op_type();
    if (op >= sql::WHITE_OP_EQ && op <= sql::WHITE_OP_NN) {
      const common::ObIArray<sql::ObExpr *> *col_exprs = white->get_column_exprs();
      bool is_fixed_width = false;
      if (nullptr != col_exprs && 1 == col_exprs->count() && nullptr != col_exprs->at(0)) {
        const common::ObObjType t = col_exprs->at(0)->obj_meta_.get_type();
        is_fixed_width = common::ob_is_integer_type(t)
                      || common::ob_is_real_type(t)
                      || common::ob_is_datetime_tc(t)
                      || common::ob_is_mysql_datetime_tc(t)
                      || common::ob_is_date_tc(t)
                      || common::ob_is_mysql_date_tc(t)
                      || common::ob_is_time_tc(t)
                      || common::ob_is_year_tc(t)
                      || common::ob_is_otimestampe_tc(t);
      }
      if (is_fixed_width) {
        tier = (sql::WHITE_OP_NE == op || sql::WHITE_OP_NU == op || sql::WHITE_OP_NN == op) ? 1 : 0;
      } else {
        tier = 2;
      }
    }
  }
  return tier;
}

void ObWhereOptimizer::static_reorder_and_filters(sql::ObPushdownFilterExecutor *filter)
{
  if (nullptr == filter || !filter->is_logic_op_node()) {
    return;
  }
  sql::ObPushdownFilterExecutor **children = filter->get_childs();
  const uint32_t child_cnt = filter->get_child_count();
  if (nullptr == children) {
    return;
  }
  for (uint32_t i = 0; i < child_cnt; ++i) {
    if (nullptr != children[i] && children[i]->is_logic_op_node()) {
      static_reorder_and_filters(children[i]);
    }
  }
  if (!filter->is_logic_and_node() || child_cnt < 2) {
    return;
  }
  bool has_sample = false;
  for (uint32_t i = 0; i < child_cnt; ++i) {
    if (nullptr == children[i] || children[i]->is_sample_node()) {
      has_sample = true;
      break;
    }
  }
  if (has_sample) {
    return;
  }
  // Stable insertion sort by tier: hoists provably error-free WHITE_FILTER_EXECUTORs
  // ahead of BLACK_FILTER/OR/etc. while strictly preserving relative order within each tier
  // (especially among all Tier-3 BLACK_FILTER and OR children).
  for (uint32_t i = 1; i < child_cnt; ++i) {
    sql::ObPushdownFilterExecutor *key = children[i];
    const int key_tier = get_static_and_child_tier(key);
    if (key_tier >= 3) {
      continue;
    }
    uint32_t j = i;
    while (j > 0 && get_static_and_child_tier(children[j - 1]) > key_tier) {
      children[j] = children[j - 1];
      --j;
    }
    children[j] = key;
  }
}

int ObWhereOptimizer::analyze_impl(sql::ObPushdownFilterExecutor &filter, bool &reordered)
{
  int ret = OB_SUCCESS;
  sql::ObPushdownFilterExecutor **children = filter.get_childs();
  const int64_t child_cnt = filter.get_child_count();

  if (filter.is_enable_reorder()) {
    // Only dynamically reorder the contiguous prefix of pure WHITE_FILTER_EXECUTORs
    // (never swapping BLACK_FILTER or OR nodes past guarding predicates).
    int64_t sortable_cnt = 0;
    if (filter.is_logic_and_node()) {
      while (sortable_cnt < child_cnt && get_static_and_child_tier(children[sortable_cnt]) < 3) {
        ++sortable_cnt;
      }
    } else {
      sortable_cnt = child_cnt;
    }
    if (sortable_cnt >= 2) {
      if (OB_FAIL(filter_conditions_.prepare_allocate(sortable_cnt))) {
      } else {
        for (int64_t i = 0; i < sortable_cnt; ++i) {
          filter_conditions_.at(i).idx_ = i;
          collect_filter_info(*children[i], filter_conditions_.at(i));
        }

        lib::ob_sort(&filter_conditions_.at(0), &filter_conditions_.at(0) + sortable_cnt);
        bool need_reorder = false;
        for (int64_t i = 0; i < sortable_cnt; ++i) {
          if (i != filter_conditions_.at(i).idx_) {
            need_reorder = true;
            break;
          }
        }
        if (need_reorder) {
          for (int64_t i = 0; i < sortable_cnt; ++i) {
            children[i] = filter_conditions_.at(i).filter_;
          }
          reordered = true;
        }
      }
    }
  } else if (filter.is_logic_op_node()) {
    for (int64_t i = 0; OB_SUCC(ret) && i < child_cnt; ++i) {
      if (OB_FAIL(analyze_impl(*children[i], reordered))) {
      }
    }
  }

  return ret;
}

void ObWhereOptimizer::collect_filter_info(
    sql::ObPushdownFilterExecutor &filter,
    ObFilterCondition &filter_condition)
{
  filter_condition.filter_cost_time_ = filter.get_filter_realtime_statistics().get_filter_cost_time();
  filter_condition.filtered_row_cnt_ = filter.get_filter_realtime_statistics().get_filtered_row_cnt();
  filter_condition.skip_index_skip_mb_cnt_ = filter.get_filter_realtime_statistics().get_skip_index_skip_mb_cnt();
  filter.get_filter_realtime_statistics().reset();
  filter_condition.filter_ = &filter;
}

void ObWhereOptimizer::judge_filter_whether_enable_reorder(sql::ObPushdownFilterExecutor *filter) {
  if (filter == nullptr) {
    // do nothing
  } else if (filter->is_logic_op_node()) {
    bool enable_reorder = true;
    for (uint32_t i = 0; i < filter->get_child_count(); ++i) {
      sql::ObPushdownFilterExecutor *child = filter->get_childs()[i];
      if (nullptr == child) {
        enable_reorder = false;
      } else if (child->is_logic_op_node()) {
        enable_reorder = false;
        judge_filter_whether_enable_reorder(child);
      } else if (child->is_sample_node()) {
        enable_reorder = false;
      } else if (filter->is_logic_and_node() && get_static_and_child_tier(child) >= 3) {
        // Keep disable_bypass short-circuit active for BLACK_FILTER/DYNAMIC/etc. children;
        // static_reorder_and_filters already hoisted pure WHITE_FILTERs ahead of them.
        enable_reorder = false;
      }
    }
    filter->set_enable_reorder(enable_reorder);
  }
}

int ObWhereOptimizer::reorder_row_filter() {
  int ret = OB_SUCCESS;
  bool reordered = false;
  ++batch_num_;
  if (!filter_->is_logic_op_node()) {
    /* If there is only one node in the filter tree, do nothing. */
  } else if (reorder_filter_times_ >= reorder_filter_interval_) {
    if (OB_FAIL(analyze(reordered))) {
    } else {
      reorder_filter_times_ = 0;
      reorder_filter_interval_ = REORDER_FILTER_INTERVAL;
    }
  } else {
    ++reorder_filter_times_;
  }
  if (reordered) {
    LOG_TRACE("Reorder row filter tree", K(ret), KP(this), K(batch_num_), KP(filter_), K(filter_->get_type()),
      K(reorder_filter_times_), K(reorder_filter_interval_), K(reordered), K(filter_->get_filter_realtime_statistics()));
  }
  return ret;
}

}
}
