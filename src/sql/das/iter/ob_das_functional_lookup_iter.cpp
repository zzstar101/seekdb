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

#define USING_LOG_PREFIX SQL_DAS
#include <algorithm>
#include <atomic>
#include "rust/config.h"
#include "sql/das/iter/ob_das_functional_lookup_iter.h"
#include "sql/das/iter/ob_das_scan_iter.h"
#include "sql/das/iter/ob_das_func_data_iter.h"
#include "sql/das/ob_das_scan_op.h"
#include "sql/das/ob_das_ir_define.h"
#include "sql/das/iter/ob_das_text_retrieval_iter.h"

namespace oceanbase
{
using namespace common;
namespace sql
{
namespace
{

std::atomic<ObDASRowkeyDocLookupFn> g_rowkey_doc_lookup_fn(nullptr);
std::atomic<ObDASRowkeyDocPopulateFn> g_rowkey_doc_populate_fn(nullptr);

bool are_ranges_strictly_ascending_single_rowkeys(
    const common::ObIArray<common::ObNewRange> &ranges)
{
  const int64_t n = ranges.count();
  if (n <= 1) {
    return true;
  }
  if (!ranges.at(0).is_single_rowkey()) {
    return false;
  }
  for (int64_t i = 1; i < n; ++i) {
    if (!ranges.at(i).is_single_rowkey()) {
      return false;
    }
    int cmp = 0;
    if (OB_SUCCESS != ranges.at(i - 1).start_key_.compare(ranges.at(i).start_key_, cmp)
        || cmp >= 0) {
      return false;
    }
  }
  return true;
}

} // namespace

void install_das_rowkey_doc_cache_hooks(ObDASRowkeyDocLookupFn lookup_fn,
                                        ObDASRowkeyDocPopulateFn populate_fn)
{
  g_rowkey_doc_populate_fn.store(populate_fn, std::memory_order_release);
  g_rowkey_doc_lookup_fn.store(lookup_fn, std::memory_order_release);
}

int ObDASFuncLookupIter::inner_init(ObDASIterParam &param)
{
  int ret = OB_SUCCESS;
  if (param.type_ != ObDASIterType::DAS_ITER_FUNC_LOOKUP) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    ObDASFuncLookupIterParam &lookup_param = static_cast<ObDASFuncLookupIterParam&>(param);    
    state_ = LookupState::INDEX_SCAN;
    index_end_ = false;
    default_batch_row_count_ = lookup_param.default_batch_row_count_;
    lookup_rowkey_cnt_ = 0;
    lookup_row_cnt_ = 0;
    index_table_iter_ = lookup_param.index_table_iter_;
    data_table_iter_ = lookup_param.data_table_iter_;
    index_ctdef_ = lookup_param.index_ctdef_;
    index_rtdef_ = lookup_param.index_rtdef_;
    lookup_ctdef_ = lookup_param.lookup_ctdef_;
    lookup_rtdef_ = lookup_param.lookup_rtdef_;
    start_table_scan_ = false;
    index_table_iter_started_ = false;
    rowkey_doc_cache_hit_ = false;
    cache_populate_eligible_ = false;
    scan_order_overridden_ = false;
    saved_scan_order_ = common::ObQueryFlag::Forward;
    cache_read_pos_ = 0;
    cache_pre_state_.reset();
    cached_doc_ids_.clear();
    populate_doc_ids_.clear();
    trans_desc_ = lookup_param.trans_desc_;
    snapshot_ = lookup_param.snapshot_;
    lib::ContextParam param;
    param.set_mem_attr(ObModIds::OB_SQL_TABLE_LOOKUP, ObCtxIds::DEFAULT_CTX_ID)
         .set_properties(lib::USE_TL_PAGE_OPTIONAL);
    if (OB_FAIL(CURRENT_CONTEXT->CREATE_CONTEXT(lookup_memctx_, param))) {
    } else if (OB_FAIL(rowkey_exprs_.push_back(lookup_param.doc_id_expr_))) {
    } else if (rowkey_exprs_.count() != 1) {
      ret = OB_ERR_UNEXPECTED;
    }
  }
  return ret;
}

void ObDASFuncLookupIter::reset_lookup_state()
{
  lookup_row_cnt_ = 0;
  lookup_rowkey_cnt_ = 0;
  index_end_ = false;
  state_ = LookupState::INDEX_SCAN;
  if (!is_first_lookup_) {
    data_table_iter_->reuse();
  }
  if (OB_NOT_NULL(lookup_memctx_)) {
    lookup_memctx_->reset_remain_one_page();
  }
  trans_info_array_.reuse();
}

int ObDASFuncLookupIter::inner_reuse()
{
  int ret = OB_SUCCESS;
  ObDASScanIter *index_table_iter = static_cast<ObDASScanIter *>(index_table_iter_);
  storage::ObTableScanParam &index_scan_param = index_table_iter->get_scan_param();
  if (scan_order_overridden_) {
    index_scan_param.scan_flag_.scan_order_ = saved_scan_order_;
    scan_order_overridden_ = false;
  }
  if (!index_scan_param.key_ranges_.empty()) {
    index_scan_param.key_ranges_.reuse();
  }
  rowkey_doc_cache_hit_ = false;
  cache_populate_eligible_ = false;
  cache_read_pos_ = 0;
  cache_pre_state_.reset();
  populate_doc_ids_.clear();
  if (start_table_scan_) {
    if (index_table_iter_started_ && OB_FAIL(index_table_iter_->reuse())) {
    } else if (is_first_lookup_ && OB_FAIL(data_table_iter_->reuse())) {
    } else if (OB_FAIL(ObDASLookupIter::inner_reuse())) {
    } else {
      trans_info_array_.reuse();
    }
  }
  data_scan_read_rowsize_ = 0;
  return ret;
}

int ObDASFuncLookupIter::inner_release()
{
  int ret = OB_SUCCESS;
  if (scan_order_overridden_ && OB_NOT_NULL(index_table_iter_)
      && DAS_ITER_SCAN == index_table_iter_->get_type()) {
    static_cast<ObDASScanIter *>(index_table_iter_)->get_scan_param().scan_flag_.scan_order_ =
        saved_scan_order_;
  }
  start_table_scan_ = false;
  index_table_iter_started_ = false;
  rowkey_doc_cache_hit_ = false;
  cache_populate_eligible_ = false;
  scan_order_overridden_ = false;
  cache_read_pos_ = 0;
  cache_pre_state_.reset();
  std::vector<uint64_t>().swap(cached_doc_ids_);
  std::vector<uint64_t>().swap(populate_doc_ids_);
  if (OB_FAIL(ObDASLocalLookupIter::inner_release())) {
  }
  data_scan_read_rowsize_ = 0;
  return ret;
}

int ObDASFuncLookupIter::start_or_rescan_index_scan()
{
  int ret = OB_SUCCESS;
  OB_ASSERT(index_table_iter_->get_type() == DAS_ITER_SCAN);
  ObDASScanIter *index_table_iter = static_cast<ObDASScanIter *>(index_table_iter_);
  storage::ObTableScanParam &index_scan_param = index_table_iter->get_scan_param();
  ObDASFuncDataIter *merge_iter = static_cast<ObDASFuncDataIter *>(data_table_iter_);
  const ObDASScanCtDef *index_ctdef = static_cast<const ObDASScanCtDef *>(index_ctdef_);

  rowkey_doc_cache_hit_ = false;
  cache_populate_eligible_ = false;
  cache_read_pos_ = 0;
  cache_pre_state_.reset();
  populate_doc_ids_.clear();

  const int64_t range_cnt = index_scan_param.key_ranges_.count();
  ObDASRowkeyDocLookupFn lookup_fn = g_rowkey_doc_lookup_fn.load(std::memory_order_acquire);
  const bool can_try_cache =
      (nullptr != lookup_fn)
      && index_scan_param.is_get_
      && range_cnt > 0
      && OB_NOT_NULL(snapshot_)
      && snapshot_->core_.version_.is_valid_and_not_min()
      && !index_scan_param.fb_snapshot_.is_valid()
      && !index_scan_param.is_for_foreign_check_
      && 1 == rowkey_exprs_.count()
      && OB_NOT_NULL(rowkey_exprs_.at(0))
      && common::ObUInt64Type == rowkey_exprs_.at(0)->datum_meta_.type_
      && (!merge_iter->has_main_lookup_iter()
          || OB_ISNULL(index_ctdef)
          || OB_ISNULL(index_ctdef->group_id_expr_));

  if (can_try_cache) {
    cached_doc_ids_.resize(static_cast<size_t>(range_cnt));
    if (lookup_fn(index_scan_param.tablet_id_,
                  index_scan_param.schema_version_,
                  snapshot_->core_.version_,
                  trans_desc_,
                  index_scan_param.key_ranges_,
                  cached_doc_ids_.data(),
                  cache_pre_state_)) {
      rowkey_doc_cache_hit_ = true;
      return OB_SUCCESS;
    }
  }

  // Compute strict ascending check once; used both to verify safe positional
  // rowkey->doc_id pairing on Forward scans and to safely switch KeepOrder -> Forward.
  const bool need_asc_check =
      index_scan_param.is_get_
      && range_cnt > 1
      && (common::ObQueryFlag::KeepOrder == index_scan_param.scan_flag_.scan_order_
          || (cache_pre_state_.valid_
              && common::ObQueryFlag::Forward == index_scan_param.scan_flag_.scan_order_));
  const bool strictly_ascending =
      (range_cnt <= 1)
      || (need_asc_check && are_ranges_strictly_ascending_single_rowkeys(index_scan_param.key_ranges_));

  // Only populate cache when storage output order is guaranteed to match key_ranges_
  // positionally (point-GET with KeepOrder, or Forward on strictly ascending single rowkeys).
  if (can_try_cache && cache_pre_state_.valid_) {
    const common::ObQueryFlag::ScanOrder ord =
        static_cast<common::ObQueryFlag::ScanOrder>(index_scan_param.scan_flag_.scan_order_);
    const bool order_matches_ranges =
        (common::ObQueryFlag::KeepOrder == ord)
        || (common::ObQueryFlag::Forward == ord && strictly_ascending);
    if (order_matches_ranges) {
      cache_populate_eligible_ = true;
      populate_doc_ids_.reserve(static_cast<size_t>(range_cnt));
    }
  }

  // On a miss, if input PK point-GET ranges are strictly ascending & distinct,
  // switching KeepOrder -> Forward preserves exact 1-to-1 row pairing while
  // keeping storage blockscan enabled.
  if (index_scan_param.is_get_
      && common::ObQueryFlag::KeepOrder == index_scan_param.scan_flag_.scan_order_
      && range_cnt > 1
      && strictly_ascending) {
    saved_scan_order_ =
        static_cast<common::ObQueryFlag::ScanOrder>(index_scan_param.scan_flag_.scan_order_);
    index_scan_param.scan_flag_.scan_order_ = common::ObQueryFlag::Forward;
    scan_order_overridden_ = true;
  }

  if (!index_table_iter_started_) {
    if (OB_FAIL(index_table_iter_->do_table_scan())) {
      if (OB_SNAPSHOT_DISCARDED == ret && index_scan_param.fb_snapshot_.is_valid()) {
        ret = OB_INVALID_QUERY_TIMESTAMP;
      }
    } else {
      index_table_iter_started_ = true;
    }
  } else if (OB_FAIL(index_table_iter_->rescan())) {
  }
  return ret;
}

int ObDASFuncLookupIter::do_table_scan()
{
  int ret = OB_SUCCESS;
  start_table_scan_ = true;
  OB_ASSERT(index_table_iter_->get_type() == DAS_ITER_SCAN);
  ObDASScanIter *index_table_iter = static_cast<ObDASScanIter *>(index_table_iter_);
  storage::ObTableScanParam &index_scan_param = index_table_iter->get_scan_param();
  if (OB_UNLIKELY(index_scan_param.key_ranges_.empty())) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(start_or_rescan_index_scan())) {
  }
  return ret;
}

int ObDASFuncLookupIter::rescan()
{
  int ret = OB_SUCCESS;
  // only rescan index table, data table will be rescan in do_lookup.
  ObDASScanIter *index_table_iter = static_cast<ObDASScanIter *>(index_table_iter_);
  storage::ObTableScanParam &index_scan_param = index_table_iter->get_scan_param();
  if (OB_UNLIKELY(!start_table_scan_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_UNLIKELY(index_scan_param.key_ranges_.empty())) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(start_or_rescan_index_scan())) {
  }
  return ret;
}

int ObDASFuncLookupIter::get_next_row_from_cache()
{
  int ret = OB_SUCCESS;
  bool got_next_row = false;
  int64_t simulate_batch_row_cnt = -EVENT_CALL(EventTable::EN_TABLE_LOOKUP_BATCH_ROW_COUNT);
  const bool use_simulate_batch_row_cnt =
      simulate_batch_row_cnt > 0 && simulate_batch_row_cnt < default_batch_row_count_;
  const int64_t default_row_batch_cnt =
      use_simulate_batch_row_cnt ? simulate_batch_row_cnt : default_batch_row_count_;
  ObDASFuncDataIter *merge_iter = static_cast<ObDASFuncDataIter *>(data_table_iter_);
  do {
    switch (state_) {
      case INDEX_SCAN: {
        reset_lookup_state();
        const int64_t remain = index_scan_rowsize_ - cache_read_pos_;
        const int64_t batch_cnt = std::min(default_row_batch_cnt, remain);
        if (batch_cnt > 0) {
          if (OB_FAIL(merge_iter->reserve_doc_ids(batch_cnt))) {
          }
          for (int64_t i = 0; OB_SUCC(ret) && i < batch_cnt; ++i) {
            if (OB_FAIL(merge_iter->add_uint64_doc_id(
                    cached_doc_ids_[static_cast<size_t>(cache_read_pos_ + i)]))) {
            }
          }
          if (OB_SUCC(ret)) {
            cache_read_pos_ += batch_cnt;
            lookup_rowkey_cnt_ = batch_cnt;
            if (cache_read_pos_ >= index_scan_rowsize_) {
              index_end_ = true;
            }
            state_ = DO_LOOKUP;
          }
        } else {
          index_end_ = true;
          state_ = FINISHED;
        }
        break;
      }
      case DO_LOOKUP: {
        if (OB_FAIL(do_index_lookup())) {
        } else {
          state_ = OUTPUT_ROWS;
        }
        break;
      }
      case OUTPUT_ROWS: {
        data_table_iter_->clear_evaluated_flag();
        if (OB_FAIL(data_table_iter_->get_next_row())) {
          if (OB_LIKELY(OB_ITER_END == ret)) {
            ret = OB_SUCCESS;
            if (OB_FAIL(check_index_lookup())) {
            } else {
              state_ = INDEX_SCAN;
            }
          }
        } else {
          got_next_row = true;
          ++lookup_row_cnt_;
        }
        break;
      }
      case FINISHED: {
        ret = OB_ITER_END;
        break;
      }
      default: {
        ret = OB_ERR_UNEXPECTED;
        break;
      }
    }
  } while (!got_next_row && OB_SUCC(ret));
  return ret;
}

int ObDASFuncLookupIter::get_next_rows_from_cache(int64_t &count, int64_t capacity)
{
  int ret = OB_SUCCESS;
  bool got_next_rows = false;
  int64_t simulate_batch_row_cnt = -EVENT_CALL(EventTable::EN_TABLE_LOOKUP_BATCH_ROW_COUNT);
  const bool use_simulate_batch_row_cnt =
      simulate_batch_row_cnt > 0 && simulate_batch_row_cnt < default_batch_row_count_;
  const int64_t default_row_batch_cnt =
      use_simulate_batch_row_cnt ? simulate_batch_row_cnt : default_batch_row_count_;
  ObDASFuncDataIter *merge_iter = static_cast<ObDASFuncDataIter *>(data_table_iter_);
  do {
    switch (state_) {
      case INDEX_SCAN: {
        reset_lookup_state();
        const int64_t remain = index_scan_rowsize_ - cache_read_pos_;
        const int64_t batch_cnt = std::min(default_row_batch_cnt, remain);
        if (batch_cnt > 0) {
          if (OB_FAIL(merge_iter->reserve_doc_ids(batch_cnt))) {
          }
          for (int64_t i = 0; OB_SUCC(ret) && i < batch_cnt; ++i) {
            if (OB_FAIL(merge_iter->add_uint64_doc_id(
                    cached_doc_ids_[static_cast<size_t>(cache_read_pos_ + i)]))) {
            }
          }
          if (OB_SUCC(ret)) {
            cache_read_pos_ += batch_cnt;
            lookup_rowkey_cnt_ = batch_cnt;
            if (cache_read_pos_ >= index_scan_rowsize_) {
              index_end_ = true;
            }
            state_ = DO_LOOKUP;
          }
        } else {
          index_end_ = true;
          state_ = FINISHED;
        }
        break;
      }
      case DO_LOOKUP: {
        if (OB_FAIL(do_index_lookup())) {
        } else {
          state_ = OUTPUT_ROWS;
        }
        break;
      }
      case OUTPUT_ROWS: {
        count = 0;
        data_table_iter_->clear_evaluated_flag();
        if (OB_FAIL(data_table_iter_->get_next_rows(count, capacity))) {
          if (OB_LIKELY(OB_ITER_END == ret)) {
            ret = OB_SUCCESS;
            if (count > 0) {
              lookup_row_cnt_ += count;
              got_next_rows = true;
            } else if (OB_FAIL(check_index_lookup())) {
            } else {
              state_ = INDEX_SCAN;
            }
          }
        } else {
          lookup_row_cnt_ += count;
          got_next_rows = true;
        }
        break;
      }
      case FINISHED: {
        ret = OB_ITER_END;
        break;
      }
      default: {
        ret = OB_ERR_UNEXPECTED;
        break;
      }
    }
  } while (!got_next_rows && OB_SUCC(ret));
  return ret;
}

void ObDASFuncLookupIter::maybe_populate_rowkey_doc_cache()
{
  if (!cache_populate_eligible_ || rowkey_doc_cache_hit_) {
    return;
  }
  ObDASRowkeyDocPopulateFn populate_fn = g_rowkey_doc_populate_fn.load(std::memory_order_acquire);
  if (nullptr == populate_fn || OB_ISNULL(snapshot_)) {
    cache_populate_eligible_ = false;
    return;
  }
  ObDASScanIter *index_table_iter = static_cast<ObDASScanIter *>(index_table_iter_);
  storage::ObTableScanParam &index_scan_param = index_table_iter->get_scan_param();
  if (populate_doc_ids_.size() == static_cast<size_t>(index_scan_param.key_ranges_.count())) {
    populate_fn(index_scan_param.tablet_id_,
                index_scan_param.schema_version_,
                snapshot_->core_.version_,
                trans_desc_,
                cache_pre_state_,
                index_scan_param.key_ranges_,
                populate_doc_ids_.data(),
                static_cast<int64_t>(populate_doc_ids_.size()));
    cache_populate_eligible_ = false;
  }
}

int ObDASFuncLookupIter::inner_get_next_row()
{
  int ret = OB_SUCCESS;
  ObDASScanIter *index_table_iter = static_cast<ObDASScanIter *>(index_table_iter_);
  storage::ObTableScanParam &index_scan_param = index_table_iter->get_scan_param();
  OB_ASSERT(index_table_iter_->get_type() == DAS_ITER_SCAN);
  index_scan_rowsize_ = index_scan_param.key_ranges_.count();
  if (index_scan_param.key_ranges_.empty()) {
    ret = OB_ITER_END;
  } else if (rowkey_doc_cache_hit_) {
    if (OB_FAIL(get_next_row_from_cache())) {
      if (OB_ITER_END != ret) {
      }
    }
  } else if (OB_FAIL(ObDASLocalLookupIter::inner_get_next_row())) {
    if (OB_ITER_END != ret) {
    }
  }
  if (OB_SUCC(ret)) {
    data_scan_read_rowsize_ += 1;
  } 
  if (OB_ITER_END == ret && !(index_scan_rowsize_ == data_scan_read_rowsize_)) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("unexpected count", K(index_scan_rowsize_), K(data_scan_read_rowsize_));
  }
  return ret;
}

int ObDASFuncLookupIter::inner_get_next_rows(int64_t &count, int64_t capacity)
{
  int ret = OB_SUCCESS;
  ObDASScanIter *index_table_iter = static_cast<ObDASScanIter *>(index_table_iter_);
  storage::ObTableScanParam &index_scan_param = index_table_iter->get_scan_param();
  OB_ASSERT(index_table_iter_->get_type() == DAS_ITER_SCAN);
  index_scan_rowsize_ = index_scan_param.key_ranges_.count();
  if (index_scan_param.key_ranges_.empty()) {
    ret = OB_ITER_END;
  } else if (rowkey_doc_cache_hit_) {
    if (OB_FAIL(get_next_rows_from_cache(count, capacity))) {
      if (OB_ITER_END != ret) {
      }
    }
  } else if (OB_FAIL(ObDASLookupIter::inner_get_next_rows(count, capacity))) {
    if (OB_ITER_END != ret) {
    }
  }
  if (OB_SUCC(ret) || OB_ITER_END == ret) {
    data_scan_read_rowsize_ += count;
  } 
  if (OB_ITER_END == ret && !(index_scan_rowsize_ == data_scan_read_rowsize_)) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("unexpected count", K(index_scan_rowsize_), K(data_scan_read_rowsize_), K(count));
  }
  return ret;
}

int ObDASFuncLookupIter::add_rowkey()
{
  int ret = OB_SUCCESS;
  OB_ASSERT(data_table_iter_->get_type() == DAS_ITER_FUNC_DATA);
  if (OB_FAIL(data_table_iter_->set_scan_rowkey(eval_ctx_, rowkey_exprs_, nullptr, nullptr, 0))) {
  }
  return ret;
}

int ObDASFuncLookupIter::add_rowkeys(int64_t storage_count)
{
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(storage_count > index_scan_rowsize_ - data_scan_read_rowsize_)) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("unexpected count", K(storage_count), K(index_scan_rowsize_));
  } else if (OB_FAIL(ObDASLocalLookupIter::add_rowkeys(storage_count))) {
  }
  return ret;
}

int ObDASFuncLookupIter::do_index_lookup()
{
  int ret = OB_SUCCESS;
  OB_ASSERT(data_table_iter_->get_type() == DAS_ITER_FUNC_DATA);
  ObDASScanIter *index_table_iter = static_cast<ObDASScanIter *>(index_table_iter_);
  storage::ObTableScanParam &index_scan_param = index_table_iter->get_scan_param();
  ObDASFuncDataIter *merge_iter = static_cast<ObDASFuncDataIter *>(data_table_iter_);
  if (cache_populate_eligible_ && !rowkey_doc_cache_hit_) {
    // Capture doc_ids read from `_fts_rowkey_doc` in exact input order BEFORE
    // ObDASFuncDataIter::do_table_scan() sorts doc_ids_ by doc_id.
    const ObIArray<std::pair<ObDocIdExt, int>> &batch_ids = merge_iter->get_doc_ids();
    for (int64_t i = 0; cache_populate_eligible_ && i < batch_ids.count(); ++i) {
      const ObDatum &d = batch_ids.at(i).first.get_datum();
      if (OB_UNLIKELY(d.is_null())) {
        cache_populate_eligible_ = false;
      } else {
        populate_doc_ids_.push_back(d.get_uint());
      }
    }
    maybe_populate_rowkey_doc_cache();
  }
  if (merge_iter->has_main_lookup_iter()) {
    storage::ObTableScanParam &main_lookup_param = merge_iter->get_main_lookup_scan_param();
    int64 group_id = 0;
    if (OB_UNLIKELY(!main_lookup_param.key_ranges_.empty())) {
      ret = OB_ERR_UNEXPECTED;
    } else if (DAS_OP_TABLE_SCAN != index_ctdef_->op_type_) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      const ObDASScanCtDef *index_ctdef = static_cast<const ObDASScanCtDef*>(index_ctdef_);
      if (nullptr != index_ctdef->group_id_expr_) {
        group_id = index_ctdef->group_id_expr_->locate_expr_datum(*eval_ctx_).get_int();
      }
    }
    const int64_t doc_id_count = merge_iter->get_doc_id_count();
    const int64_t start_pos = data_scan_read_rowsize_;
    const int64_t end_pos = data_scan_read_rowsize_ + merge_iter->get_doc_id_count();
    if (OB_FAIL(ret)) {
      // do nothing
    } else if (index_scan_param.key_ranges_.count() < end_pos) {
      ret = OB_ERR_UNEXPECTED;
    }
    for (int64_t cur_pos = start_pos; OB_SUCC(ret) && cur_pos < end_pos; cur_pos++) {
      ObRowkey row_key = index_scan_param.key_ranges_.at(cur_pos).start_key_;
      ObNewRange range;
      range.build_range(merge_iter->get_main_lookup_ctdef()->ref_table_id_, row_key);
      int64_t group_idx = ObNewRange::get_group_idx(group_id);
      range.group_idx_ = group_idx;
      main_lookup_param.key_ranges_.push_back(range);
    }
    if (OB_SUCC(ret)) {
      main_lookup_param.is_get_ = true;
    }
  }
  if (OB_FAIL(ret)) {
  } else if (is_first_lookup_) {
    is_first_lookup_ = false;
    if (OB_FAIL(data_table_iter_->do_table_scan())) {
      if (OB_SNAPSHOT_DISCARDED == ret && lookup_param_.fb_snapshot_.is_valid()) {
        ret = OB_INVALID_QUERY_TIMESTAMP;
      } else if (OB_TRY_LOCK_ROW_CONFLICT != ret) {
      }
    }
  } else if (OB_FAIL(data_table_iter_->rescan())) {
  }
  return ret;
}

int ObDASFuncLookupIter::check_index_lookup()
{
  int ret = OB_SUCCESS;
  OB_ASSERT(data_table_iter_->get_type() == DAS_ITER_FUNC_DATA);
  if ((config::_enable_defensive_check() > 0)) {
    if (OB_UNLIKELY(lookup_rowkey_cnt_ != lookup_row_cnt_)) {
      ret = OB_ERR_DEFENSIVE_CHECK;
      ObString func_name = ObString::make_string("check_lookup_row_cnt");
      LOG_USER_ERROR(OB_ERR_DEFENSIVE_CHECK, func_name.length(), func_name.ptr());
      LOG_ERROR("Fatal Error!!! Catch a defensive error!",
          K(ret), K_(lookup_rowkey_cnt), K_(lookup_row_cnt));
    }
  }
  return ret;
}

void ObDASFuncLookupIter::clear_evaluated_flag()
{
  index_table_iter_->clear_evaluated_flag();
  data_table_iter_->clear_evaluated_flag();
}

int ObDASFuncLookupIter::set_scan_rowkey(ObEvalCtx *eval_ctx,
                                         const ObIArray<ObExpr *> &rowkey_exprs,
                                         const ObDASScanCtDef *lookup_ctdef,
                                         ObIAllocator *alloc,
                                         int64_t group_id)
{
  int ret = OB_SUCCESS;
  if (OB_FAIL(index_table_iter_->set_scan_rowkey(eval_ctx, rowkey_exprs, lookup_ctdef, alloc, group_id))) {
  }
  return ret;
}

}  // namespace sql
}  // namespace oceanbase
