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
#include "observer/composition/retrieval/ob_das_legacy_tr_merge_iter.h"
#include <algorithm>
#include "query/engine/expr/ob_expr_bm25.h"
#include "share/rc/ob_server_runtime.h"
#include "sql/das/iter/ob_das_scan_iter.h"
#include "sql/das/iter/ob_das_text_retrieval_eval_node.h"
#include "sql/das/iter/sparse_retrieval/ob_das_text_retrieval_engine.h"
#include "sql/das/ob_das_ir_define.h"
#include "storage/access/ob_table_scan_range.h"
#include "storage/ob_storage_struct.h"
#include "storage/retrieval/ob_fts_tablet_cache.h"
#include "storage/retrieval/ob_tablet_quiescent_inspector.h"
#include "storage/tx_storage/ob_access_service.h"

namespace oceanbase
{
using namespace share;
namespace sql
{

namespace
{
constexpr int64_t FTS_COALESCE_MIN_BATCH_SIZE = 32;
constexpr int64_t FTS_COALESCE_MAX_DF_RATIO = 6;

int estimate_inv_token_doc_cnt(const ObTableScanParam &agg_param,
                               int64_t &logical_df,
                               int64_t &cost_df)
{
  int ret = OB_SUCCESS;
  logical_df = -1;
  cost_df = -1;
  int64_t logical_row_cnt = 0;
  int64_t physical_row_cnt = 0;
  ObSEArray<common::ObEstRowCountRecord, 1> est_records;
  ObArenaAllocator allocator("FtsEstDf");
  const int64_t timeout_us = THIS_WORKER.get_timeout_remain();
  storage::ObAccessService *access_service = nullptr;
  storage::ObTableScanRange table_scan_range;
  ObSimpleBatch batch;
  batch.type_ = ObSimpleBatch::T_SCAN;
  if (OB_UNLIKELY(agg_param.key_ranges_.empty())) {
    ret = OB_INVALID_ARGUMENT;
  } else {
    batch.range_ = const_cast<ObNewRange *>(&agg_param.key_ranges_.at(0));
    ObTableScanParam est_param;
    est_param.index_id_ = agg_param.index_id_;
    est_param.scan_flag_ = agg_param.scan_flag_;
    est_param.tablet_id_ = agg_param.tablet_id_;
    est_param.tx_id_ = agg_param.tx_id_;
    est_param.schema_version_ = agg_param.schema_version_;
    est_param.frozen_version_ = storage::GET_BATCH_ROWS_READ_SNAPSHOT_VERSION;
    if (OB_ISNULL(access_service =
            ::oceanbase::share::server_service<::oceanbase::storage::ObAccessService>())) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(table_scan_range.init(
                   const_cast<ObTableScanParam &>(agg_param), batch, allocator))) {
    } else if (OB_FAIL(access_service->estimate_row_count(est_param,
                                                          table_scan_range,
                                                          timeout_us,
                                                          est_records,
                                                          logical_row_cnt,
                                                          physical_row_cnt))) {
    } else {
      logical_df = logical_row_cnt;
      cost_df = OB_MAX(logical_row_cnt, physical_row_cnt);
    }
  }
  return ret;
}
} // namespace

ObDASLegacyTRMergeIter::ObDASLegacyTRMergeIter()
  : ObDASIter(ObDASIterType::DAS_ITER_TEXT_RETRIEVAL_MERGE),
    mem_context_(nullptr),
    myself_allocator_(lib::ObMemAttr("SRMergeIterSelf"), OB_MALLOC_NORMAL_BLOCK_SIZE),
    ir_ctdef_(nullptr),
    ir_rtdef_(nullptr),
    tx_desc_(nullptr),
    snapshot_(nullptr),
    query_tokens_(),
    dim_weights_(),
    sr_iter_param_(),
    sparse_retrieval_iter_(nullptr),
    dim_iters_(),
    dim_iter_(),
    total_doc_cnt_scan_param_(nullptr),
    inv_scan_params_(),
    inv_agg_params_(),
    boolean_compute_node_(nullptr),
    block_max_scan_params_(),
    block_max_iter_param_(),
    doc_length_est_param_(),
    doc_length_est_stat_cols_(),
    topk_limit_(0),
    total_doc_cnt_tablet_id_(),
    inv_idx_tablet_id_(),
    flags_(0),
    check_rangekey_inited_(false),
    inv_idx_tablet_switched_(false),
    skip_total_doc_cnt_rescan_(false),
    is_inited_(false),
    scan_params_inited_(false),
    doc_length_est_param_inited_(false),
    use_inline_cache_(false),
    inline_batch_size_(0),
    inline_output_pos_(0),
    inline_doc_ids_(),
    inline_scores_(),
    inline_matched_cnt_(),
    child_scan_started_(),
    inline_skip_(nullptr)
{
}

int ObDASLegacyTRMergeIter::inner_init(ObDASIterParam &param)
{
  int ret = OB_SUCCESS;
  if (IS_INIT) {
    ret = OB_INIT_TWICE;
  } else if (OB_UNLIKELY(ObDASIterType::DAS_ITER_TEXT_RETRIEVAL_MERGE != param.type_)) {
    ret = OB_INVALID_ARGUMENT;
  } else {
    ObDASTRMergeIterParam &merge_param = static_cast<ObDASTRMergeIterParam &>(param);
    ir_ctdef_ = merge_param.ir_ctdef_;
    ir_rtdef_ = merge_param.ir_rtdef_;
    tx_desc_ = merge_param.tx_desc_;
    snapshot_ = merge_param.snapshot_;
    boolean_compute_node_ = merge_param.boolean_compute_node_;
    flags_ = merge_param.flags_;
    for (int64_t i = 0; OB_SUCC(ret) && i < merge_param.query_tokens_.count(); ++i) {
      if (OB_FAIL(query_tokens_.push_back(merge_param.query_tokens_.at(i)))) {
      }
    }
    if (merge_param.dim_weights_.count() >= 1) {
      for (int64_t i = 0; OB_SUCC(ret) && i < merge_param.dim_weights_.count(); ++i) {
        if (OB_FAIL(dim_weights_.push_back(merge_param.dim_weights_.at(i)))) {
        }
      }
    }
    if (OB_FAIL(ret)) {
    } else if (OB_ISNULL(ir_ctdef_) || OB_ISNULL(ir_rtdef_)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (topk_mode_ && OB_FAIL(init_topk_limit())) {
    } else if (OB_ISNULL(mem_context_)) {
      lib::ContextParam mem_param;
      mem_param.set_mem_attr("TextMergeIter", ObCtxIds::DEFAULT_CTX_ID);
      if (OB_FAIL(CURRENT_CONTEXT->CREATE_CONTEXT(mem_context_, mem_param))) {
      }
    }
    sr_iter_param_.max_batch_size_ = merge_param.max_batch_size_; // may be greater than ir_rtdef_->eval_ctx_->max_batch_size_
    inv_idx_tablet_switched_ = false;
    is_inited_ = true;
  }
  return ret;
}

int ObDASLegacyTRMergeIter::init_das_iter_scan_params()
{
  int ret = OB_SUCCESS;
  const int64_t dim_iter_cnt = taat_mode_ ? 1 : query_tokens_.count();
  if (!ir_ctdef_->need_estimate_total_doc_cnt() && 0 != dim_iter_cnt) {
    void *buf = nullptr;
    if (OB_ISNULL(buf = myself_allocator_.alloc(sizeof(ObTableScanParam)))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else {
      total_doc_cnt_scan_param_ = new (buf) ObTableScanParam();
    }
    if (OB_FAIL(ret)) {
    } else if (OB_FAIL(init_das_iter_scan_param(
        total_doc_cnt_tablet_id_,
        ir_ctdef_->get_doc_agg_ctdef(),
        ir_rtdef_->get_doc_agg_rtdef(),
        tx_desc_, snapshot_, mem_context_->get_arena_allocator(),
        *total_doc_cnt_scan_param_))) {
    } else {
      static_cast<ObDASScanIter*>(children_[children_cnt_ - 1])->set_scan_param(*total_doc_cnt_scan_param_);
    }
  }

  if (OB_SUCC(ret) && 0 != dim_iter_cnt) {
    if (FALSE_IT(inv_scan_params_.set_allocator(&myself_allocator_))) {
    } else if (OB_FAIL(inv_scan_params_.init(dim_iter_cnt))) {
    } else if (OB_FAIL(inv_scan_params_.prepare_allocate(dim_iter_cnt))) {
    }

    if (OB_FAIL(ret) || !ir_ctdef_->need_inv_idx_agg()) {
    } else if (FALSE_IT(inv_agg_params_.set_allocator(&myself_allocator_))) {
    } else if (OB_FAIL(inv_agg_params_.init(dim_iter_cnt))) {
    } else if (OB_FAIL(inv_agg_params_.prepare_allocate(dim_iter_cnt))) {
    }

    if (OB_SUCC(ret)) {
      void *inv_buf = nullptr;
      if (OB_ISNULL(inv_buf = myself_allocator_.alloc(sizeof(ObTableScanParam) * dim_iter_cnt))) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else {
        ObTableScanParam *scan_params = static_cast<ObTableScanParam*>(inv_buf);
        for (int64_t i = 0; OB_SUCC(ret) && i < dim_iter_cnt; ++i) {
          inv_scan_params_[i] = new (&scan_params[i]) ObTableScanParam();
          if (OB_FAIL(init_das_iter_scan_param(
              inv_idx_tablet_id_,
              ir_ctdef_->get_inv_idx_scan_ctdef(), ir_rtdef_->get_inv_idx_scan_rtdef(),
              tx_desc_, snapshot_, mem_context_->get_arena_allocator(),
              *inv_scan_params_[i]))) {
          } else {
            static_cast<ObDASScanIter*>(children_[i])->set_scan_param(*inv_scan_params_[i]);
          }
        }
      }

      if (OB_SUCC(ret) && ir_ctdef_->need_inv_idx_agg()) {
        void *agg_buf = nullptr;
        if (OB_ISNULL(agg_buf = myself_allocator_.alloc(sizeof(ObTableScanParam) * dim_iter_cnt))) {
          ret = OB_ALLOCATE_MEMORY_FAILED;
        } else {
          ObTableScanParam *agg_params = static_cast<ObTableScanParam*>(agg_buf);
          for (int64_t i = 0; OB_SUCC(ret) && i < dim_iter_cnt; ++i) {
            inv_agg_params_[i] = new (&agg_params[i]) ObTableScanParam();
            if (OB_FAIL(init_das_iter_scan_param(
                inv_idx_tablet_id_,
                ir_ctdef_->get_inv_idx_agg_ctdef(),
                ir_rtdef_->get_inv_idx_agg_rtdef(),
                tx_desc_, snapshot_, mem_context_->get_arena_allocator(),
                *inv_agg_params_[i]))) {
            } else {
              static_cast<ObDASScanIter*>(children_[i + dim_iter_cnt])->set_scan_param(*inv_agg_params_[i]);
            }
            inv_scan_params_[i]->scan_flag_.scan_order_ = ObQueryFlag::Forward;
          }
        }
      }

    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::init_block_max_iter_param()
{
  int ret = OB_SUCCESS;
  const int64_t token_cnt = query_tokens_.count();
  block_max_scan_params_.set_allocator(&myself_allocator_);
  if (0 == token_cnt) {
    // do nothing
  } else if (OB_FAIL(block_max_iter_param_.init(*ir_ctdef_, myself_allocator_))) {
  } else if (OB_FAIL(block_max_scan_params_.init(token_cnt))) {
  } else if (OB_FAIL(block_max_scan_params_.prepare_allocate(token_cnt))) {
  } else {
    ObTableScanParam *scan_params = nullptr;
    if (OB_ISNULL(scan_params = static_cast<ObTableScanParam *>(myself_allocator_.alloc(sizeof(ObTableScanParam) * token_cnt)))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    }
    for (int64_t i = 0; OB_SUCC(ret) && i < token_cnt; ++i) {
      block_max_scan_params_[i] = new (&scan_params[i]) ObTableScanParam();
      if (OB_FAIL(init_das_iter_scan_param(
          inv_idx_tablet_id_,
          ir_ctdef_->get_block_max_scan_ctdef(),
          ir_rtdef_->get_block_max_scan_rtdef(),
          tx_desc_, snapshot_, mem_context_->get_arena_allocator(),
          *block_max_scan_params_[i]))) {
      }
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::ensure_scan_params_inited()
{
  int ret = OB_SUCCESS;
  if (!scan_params_inited_) {
    if (OB_FAIL(init_das_iter_scan_params())) {
    } else {
      scan_params_inited_ = true;
    }
  }
  if (OB_SUCC(ret) && child_scan_started_.size() < static_cast<size_t>(children_cnt_)) {
    child_scan_started_.resize(static_cast<size_t>(children_cnt_), 0);
  }
  return ret;
}

int ObDASLegacyTRMergeIter::init_doc_length_est_param()
{
  int ret = OB_SUCCESS;
  if (doc_length_est_param_inited_) {
    return OB_SUCCESS;
  }
  const ObTextAvgDocLenEstSpec &doc_len_est_spec = ir_ctdef_->avg_doc_len_est_spec_;
  doc_length_est_stat_cols_.set_allocator(&myself_allocator_);
  if (!ir_ctdef_->need_avg_doc_len_est() || !doc_len_est_spec.can_est_by_sum_skip_index_) {
    // skip
  } else if (OB_UNLIKELY(!doc_len_est_spec.is_valid())) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(doc_length_est_stat_cols_.init(doc_len_est_spec.col_types_.count()))) {
  } else if (OB_FAIL(doc_length_est_stat_cols_.push_back(
      ObSkipIndexColMeta(doc_len_est_spec.col_store_idxes_.at(0), doc_len_est_spec.col_types_.at(0))))) {
  } else if (OB_FAIL(doc_length_est_param_.init(
      doc_length_est_stat_cols_,
      doc_len_est_spec.scan_col_proj_,
      *inv_scan_params_[0], // TODO: use independent param with whole scan range
      true,
      true,
      true))) {
  }
  if (OB_SUCC(ret)) {
    doc_length_est_param_inited_ = true;
  }
  return ret;
}

int ObDASLegacyTRMergeIter::init_das_iter_scan_param(const ObTabletID &tablet_id,
                                               const ObDASScanCtDef *ctdef,
                                               ObDASScanRtDef *rtdef,
                                               transaction::ObTxDesc *tx_desc,
                                               transaction::ObTxReadSnapshot *snapshot,
                                               common::ObArenaAllocator &allocator,
                                               ObTableScanParam &scan_param)
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(ctdef) || OB_ISNULL(rtdef)) {
    ret = OB_INVALID_ARGUMENT;
  } else {


    scan_param.key_ranges_.set_attr(ObMemAttr("ScanParamKR"));
    scan_param.tx_lock_timeout_ = rtdef->tx_lock_timeout_;
    scan_param.index_id_ = ctdef->ref_table_id_;
    scan_param.is_get_ = false; // scan
    scan_param.is_for_foreign_check_ = false;
    scan_param.timeout_ = rtdef->timeout_ts_;
    scan_param.scan_flag_ = rtdef->scan_flag_;
    scan_param.reserved_cell_count_ = ctdef->access_column_ids_.count();
    scan_param.allocator_ = &rtdef->stmt_allocator_;
    scan_param.scan_allocator_ = &allocator;
    scan_param.sql_mode_ = rtdef->sql_mode_;
    scan_param.frozen_version_ = rtdef->frozen_version_;
    scan_param.output_exprs_ = &(ctdef->pd_expr_spec_.access_exprs_);
    scan_param.calc_exprs_ = &(ctdef->pd_expr_spec_.calc_exprs_);
    scan_param.aggregate_exprs_ = &(ctdef->pd_expr_spec_.pd_storage_aggregate_output_);
    scan_param.table_param_ = &(ctdef->table_param_);
    scan_param.op_ = rtdef->p_pd_expr_op_;
    scan_param.row2exprs_projector_ = rtdef->p_row2exprs_projector_;
    scan_param.schema_version_ = ctdef->schema_version_;
    scan_param.runtime_schema_version_ = rtdef->runtime_schema_version_;
    scan_param.limit_param_ = rtdef->limit_param_;
    scan_param.need_scn_ = rtdef->need_scn_;
    scan_param.pd_storage_flag_ = ctdef->pd_expr_spec_.pd_storage_flag_.pd_flag_;
    scan_param.fb_snapshot_ = rtdef->fb_snapshot_;
    scan_param.tablet_id_ = tablet_id;
    if (!ctdef->pd_expr_spec_.pushdown_filters_.empty()) {
      scan_param.op_filters_ = &ctdef->pd_expr_spec_.pushdown_filters_;
    }
    scan_param.pd_storage_filters_ = rtdef->p_pd_expr_op_->pd_storage_filters_;
    if (OB_NOT_NULL(tx_desc)) {
      scan_param.tx_id_ = tx_desc->get_tx_id();
    } else {
      scan_param.tx_id_.reset();
    }

    if (OB_NOT_NULL(snapshot)) {
      if (OB_FAIL(scan_param.snapshot_.assign(*snapshot))) {
      }
    } else {
      ret = OB_ERR_UNEXPECTED;
      LOG_ERROR("null snapshot", K(ret), KP(snapshot));
    }

    if (FAILEDx(scan_param.column_ids_.assign(ctdef->access_column_ids_))) {
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::create_dim_iters()
{
  int ret = OB_SUCCESS;
  if (topk_mode_) {
    if (OB_FAIL(init_block_max_iter_param())) {
    }
    for (int64_t i = 0; OB_SUCC(ret) && i < query_tokens_.count(); ++i) {
      ObTextRetrievalScanIterParam iter_param;
      ObTextRetrievalBlockMaxIter *dim_iter = nullptr;
      if (OB_FAIL(init_dim_iter_param(iter_param, i))) {
      } else if (OB_ISNULL(dim_iter = OB_NEWx(ObTextRetrievalBlockMaxIter, &myself_allocator_))) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else if (OB_FAIL(dim_iter->init(iter_param, block_max_iter_param_, *block_max_scan_params_[i]))) {
      } else if (OB_FAIL(dim_iters_.push_back(dim_iter))) {
      }
    }
  } else if (daat_mode_) {
    for (int64_t i = 0; OB_SUCC(ret) && i < query_tokens_.count(); ++i) {
      ObTextRetrievalScanIterParam iter_param;
      ObTextRetrievalDaaTTokenIter *dim_iter = nullptr;
      if (OB_FAIL(init_dim_iter_param(iter_param, i))) {
      } else if (OB_ISNULL(dim_iter = OB_NEWx(ObTextRetrievalDaaTTokenIter, &myself_allocator_))) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else if (OB_FAIL(dim_iter->init(iter_param))) {
      } else if (OB_FAIL(dim_iters_.push_back(dim_iter))) {
      }
    }
  } else if (taat_mode_) {
    ObTextRetrievalScanIterParam iter_param;
    ObTextRetrievalTokenIter *dim_iter = nullptr;
    if (OB_FAIL(init_dim_iter_param(iter_param, 0))) {
    } else if (OB_ISNULL(dim_iter = OB_NEWx(ObTextRetrievalTokenIter, &myself_allocator_))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else if (OB_FAIL(dim_iter->init(iter_param))) {
    } else {
      dim_iter_ = dim_iter;
    }
  } else {
    ret = OB_ERR_UNEXPECTED;
  }
  return ret;
}

int ObDASLegacyTRMergeIter::init_dim_iter_param(ObTextRetrievalScanIterParam &iter_param, const int64_t &idx)
{
  int ret = OB_SUCCESS;
  if (OB_ISNULL(ir_ctdef_) || OB_ISNULL(ir_rtdef_) || OB_ISNULL(ir_rtdef_->eval_ctx_)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    const int64_t dim_iter_cnt = taat_mode_ ? 1 : query_tokens_.count();
    iter_param.inv_idx_scan_param_ = inv_scan_params_[idx];
    iter_param.inv_idx_scan_iter_ = static_cast<ObDASScanIter*>(children_[idx]);
    if (ir_ctdef_->need_inv_idx_agg()) {
      iter_param.inv_idx_agg_param_ = inv_agg_params_[idx];
      iter_param.inv_idx_agg_iter_ = static_cast<ObDASScanIter*>(children_[idx + dim_iter_cnt]);
      if (OB_UNLIKELY(1 != ir_ctdef_->get_inv_idx_agg_ctdef()
          ->pd_expr_spec_.pd_storage_aggregate_output_.count())) {
        ret = OB_ERR_UNEXPECTED;
      } else {
        iter_param.inv_idx_agg_expr_ = ir_ctdef_->get_inv_idx_agg_ctdef()
            ->pd_expr_spec_.pd_storage_aggregate_output_.at(0);
      }
    }
    iter_param.allocator_ = &myself_allocator_;
    iter_param.mem_context_ = mem_context_;
    iter_param.eval_ctx_ = ir_rtdef_->eval_ctx_;
    iter_param.relevance_expr_ = ir_ctdef_->relevance_expr_;
    iter_param.inv_scan_doc_length_col_ = ir_ctdef_->inv_scan_doc_length_col_;
    iter_param.inv_scan_domain_id_col_ = ir_ctdef_->inv_scan_domain_id_col_;
    iter_param.inv_idx_agg_cache_mode_ = function_lookup_mode_ && !taat_mode_;
  }
  return ret;
}

int ObDASLegacyTRMergeIter::create_sparse_retrieval_iter()
{
  int ret = OB_SUCCESS;
  sr_iter_param_.dim_weights_ = dim_weights_.count() >= 1 ? &dim_weights_ : nullptr;
  sr_iter_param_.limit_param_ = &ir_rtdef_->get_inv_idx_scan_rtdef()->limit_param_;
  sr_iter_param_.eval_ctx_ = ir_rtdef_->eval_ctx_;
  sr_iter_param_.id_proj_expr_ = ir_ctdef_->inv_scan_domain_id_col_;
  sr_iter_param_.relevance_expr_ = ir_ctdef_->relevance_expr_;
  sr_iter_param_.relevance_proj_expr_ = ir_ctdef_->relevance_proj_col_;
  sr_iter_param_.filter_expr_ = ir_ctdef_->match_filter_;
  sr_iter_param_.topk_limit_ = topk_limit_;
  if (OB_NOT_NULL(ir_ctdef_->field_boost_expr_)) {
    ObDatum *boost_datum = nullptr;
    if (OB_FAIL(ir_ctdef_->field_boost_expr_->eval(*ir_rtdef_->eval_ctx_, boost_datum))) {
    } else if (OB_ISNULL(boost_datum) || OB_UNLIKELY(boost_datum->is_null())) {
      ret = OB_NOT_SUPPORTED;
      LOG_USER_ERROR(OB_NOT_SUPPORTED, "null field boost is");
    } else {
      sr_iter_param_.field_boost_ = boost_datum->get_double();
      if (sr_iter_param_.field_boost_ <= 0.0) {
        ret = OB_NOT_SUPPORTED;
        LOG_USER_ERROR(OB_NOT_SUPPORTED, "field boost < 0 is");
      } else if (query_tokens_.count() == 0) {
        // do nothing
      } else if (OB_ISNULL(sr_iter_param_.dim_weights_)) {
        ret = OB_ERR_UNEXPECTED;
      } else {
        for (int64_t i = 0; OB_SUCC(ret) && i < dim_weights_.count(); ++i) {
          if (sr_iter_param_.dim_weights_->at(i) <= 0.0) {
            ret = OB_NOT_SUPPORTED;
            LOG_USER_ERROR(OB_NOT_SUPPORTED, "token weight < 0 is");
          }
        }
      }
    }
  }
  if (OB_FAIL(ret)) {
  } else if (topk_mode_) {
    ObTextDaaTParam iter_param;
    ObTextBMWIter *bmw_iter = nullptr;
    if (OB_FAIL(init_daat_iter_param(iter_param))) {
    } else if (OB_ISNULL(bmw_iter = OB_NEWx(ObTextBMWIter, &myself_allocator_))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else if (OB_FAIL(bmw_iter->init(iter_param))) {
    } else {
      sparse_retrieval_iter_ = bmw_iter;
    }
  } else if (daat_mode_) {
    ObTextDaaTParam iter_param;
    ObTextDaaTIter *daat_iter = nullptr;
    if (OB_FAIL(init_daat_iter_param(iter_param))) {
    } else if (OB_ISNULL(daat_iter = OB_NEWx(ObTextDaaTIter, &myself_allocator_))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else if (OB_FAIL(daat_iter->init(iter_param))) {
    } else {
      sparse_retrieval_iter_ = daat_iter;
    }
  } else if (taat_mode_) {
    ObTextTaaTParam iter_param;
    ObTextTaaTIter *taat_iter = nullptr;
    if (OB_FAIL(init_taat_iter_param(iter_param))) {
    } else if (OB_ISNULL(taat_iter = OB_NEWx(ObTextTaaTIter, &myself_allocator_))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else if (OB_FAIL(taat_iter->init(iter_param))) {
    } else {
      sparse_retrieval_iter_ = taat_iter;
    }
  } else {
    ret = OB_ERR_UNEXPECTED;
  }
  if (OB_SUCC(ret) && function_lookup_mode_) {
    ObSRLookupIter *lookup_iter = nullptr;
    if (OB_UNLIKELY(topk_mode_)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (daat_mode_) {
      if (OB_ISNULL(lookup_iter = OB_NEWx(ObSRSortedLookupIter, &myself_allocator_))) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      }
    } else if (taat_mode_) {
      if (OB_ISNULL(lookup_iter = OB_NEWx(ObSRHashLookupIter, &myself_allocator_))) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      }
    } else {
      ret = OB_ERR_UNEXPECTED;
    }
    if (FAILEDx(lookup_iter->init(sr_iter_param_, *sparse_retrieval_iter_,
                                  myself_allocator_, sr_iter_param_.max_batch_size_))) {
    } else {
      sparse_retrieval_iter_ = lookup_iter;
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::init_daat_iter_param(ObTextDaaTParam &iter_param)
{
  int ret = OB_SUCCESS;
  iter_param.dim_iters_ = &dim_iters_;
  iter_param.base_param_ = &sr_iter_param_;
  iter_param.allocator_ = &myself_allocator_;
  iter_param.mode_flag_ = ir_ctdef_->mode_flag_;
  iter_param.function_lookup_mode_ = function_lookup_mode_;
  iter_param.bm25_param_est_ctx_.total_doc_cnt_expr_
      = ir_ctdef_->get_doc_agg_ctdef()->pd_expr_spec_.pd_storage_aggregate_output_.at(0);
  iter_param.bm25_param_est_ctx_.estimated_total_doc_cnt_ = ir_ctdef_->estimated_total_doc_cnt_;
  iter_param.bm25_param_est_ctx_.need_est_avg_doc_token_cnt_ = ir_ctdef_->need_avg_doc_len_est();
  iter_param.bm25_param_est_ctx_.can_est_by_sum_skip_index_ = ir_ctdef_->avg_doc_len_est_spec_.can_est_by_sum_skip_index_;
  iter_param.bm25_param_est_ctx_.avg_doc_token_cnt_expr_ = ir_ctdef_->avg_doc_token_cnt_expr_;
  iter_param.bm25_param_est_ctx_.doc_length_est_param_ = &doc_length_est_param_;
  if (query_tokens_.count() == 0) {
    // do nothing
  } else if (OB_ISNULL(iter_param.bm25_param_est_ctx_.total_doc_cnt_expr_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(init_doc_length_est_param())) {
  } else if (!ir_ctdef_->need_estimate_total_doc_cnt()) {
    if (OB_UNLIKELY(!static_cast<sql::ObStoragePushdownFlag>(total_doc_cnt_scan_param_->pd_storage_flag_).is_aggregate_pushdown())) {
      ret = OB_NOT_IMPLEMENT;
      LOG_ERROR("aggregate without pushdown not implemented", K(ret));
    } else {
      iter_param.bm25_param_est_ctx_.total_doc_cnt_iter_ = static_cast<sql::ObDASScanIter*>(children_[children_cnt_ - 1]);
    }
  }
  if (OB_SUCC(ret)) {
    if (BOOLEAN_MODE == ir_ctdef_->mode_flag_) {
      ObSRDaaTBooleanRelevanceCollector *boolean_relevance_collector = nullptr;
      if (OB_ISNULL(boolean_relevance_collector = OB_NEWx(ObSRDaaTBooleanRelevanceCollector, &myself_allocator_))) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else if (OB_FAIL(boolean_relevance_collector->init(&myself_allocator_, dim_iters_.count(), boolean_compute_node_))) {
      } else {
        iter_param.relevance_collector_ = boolean_relevance_collector;
      }
    } else {
      int64_t should_match = ir_rtdef_->minimum_should_match_;
      ObSRDaaTInnerProductRelevanceCollector *inner_product_relevance_collector = nullptr;
      if (OB_ISNULL(inner_product_relevance_collector = OB_NEWx(ObSRDaaTInnerProductRelevanceCollector, &myself_allocator_))) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else if (OB_FAIL(inner_product_relevance_collector->init(should_match))) {
      } else {
        iter_param.relevance_collector_ = inner_product_relevance_collector;
      }
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::init_taat_iter_param(ObTextTaaTParam &iter_param)
{
  int ret = OB_SUCCESS;
  iter_param.query_tokens_ = &query_tokens_;
  iter_param.base_param_ = &sr_iter_param_;
  iter_param.allocator_ = &myself_allocator_;
  iter_param.mode_flag_ = ir_ctdef_->mode_flag_;
  iter_param.function_lookup_mode_ = function_lookup_mode_;
  iter_param.bm25_param_est_ctx_.total_doc_cnt_expr_
      = ir_ctdef_->get_doc_agg_ctdef()->pd_expr_spec_.pd_storage_aggregate_output_.at(0);
  iter_param.bm25_param_est_ctx_.estimated_total_doc_cnt_ = ir_ctdef_->estimated_total_doc_cnt_;
  iter_param.bm25_param_est_ctx_.need_est_avg_doc_token_cnt_ = ir_ctdef_->need_avg_doc_len_est();
  iter_param.bm25_param_est_ctx_.can_est_by_sum_skip_index_ = ir_ctdef_->avg_doc_len_est_spec_.can_est_by_sum_skip_index_;
  iter_param.bm25_param_est_ctx_.avg_doc_token_cnt_expr_ = ir_ctdef_->avg_doc_token_cnt_expr_;
  iter_param.bm25_param_est_ctx_.doc_length_est_param_ = &doc_length_est_param_;
  if (OB_ISNULL(iter_param.dim_iter_ = dim_iter_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_ISNULL(iter_param.bm25_param_est_ctx_.total_doc_cnt_expr_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(init_doc_length_est_param())) {
  } else if (!ir_ctdef_->need_estimate_total_doc_cnt()) {
    if (OB_UNLIKELY(!static_cast<sql::ObStoragePushdownFlag>(total_doc_cnt_scan_param_->pd_storage_flag_).is_aggregate_pushdown())) {
      ret = OB_NOT_IMPLEMENT;
      LOG_ERROR("aggregate without pushdown not implemented", K(ret));
    } else {
      iter_param.bm25_param_est_ctx_.total_doc_cnt_iter_ = static_cast<sql::ObDASScanIter*>(children_[children_cnt_ - 1]);
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::set_children_iter_rangekey()
{
  int ret = OB_SUCCESS;
  check_rangekey_inited_ = true;
  if (OB_UNLIKELY(function_lookup_mode_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_UNLIKELY(0 == query_tokens_.count())) {
    // do nothing
  } else if (OB_UNLIKELY(inv_scan_params_.empty()
      || (ir_ctdef_->need_inv_idx_agg() && inv_agg_params_.empty()))) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    const ExprFixedArray *exprs = &(ir_ctdef_->get_inv_idx_scan_ctdef()->pd_expr_spec_.access_exprs_);
    int64 group_id = 0;
    for (int64_t i = 0; i < exprs->count(); ++i) {
      if (T_PSEUDO_GROUP_ID == exprs->at(i)->type_) {
        group_id = exprs->at(i)->locate_expr_datum(*eval_ctx_).get_int();
      }
    }
    int64_t group_idx = ObNewRange::get_group_idx(group_id);
    ObNewRange inv_idx_scan_range;
    const int64_t dim_iter_cnt = taat_mode_ ? 1 : query_tokens_.count();
    for (int64_t i = 0; OB_SUCC(ret) && i < dim_iter_cnt; ++i) {
      if (OB_FAIL(gen_inv_idx_scan_default_range(query_tokens_[i], inv_idx_scan_range))) {
      } else if (ir_ctdef_->need_inv_idx_agg()
          && OB_FAIL(inv_agg_params_[i]->key_ranges_.push_back(inv_idx_scan_range))) {
      } else if (FALSE_IT(inv_idx_scan_range.group_idx_ = group_idx)) {
      } else if (OB_FAIL(inv_scan_params_[i]->key_ranges_.push_back(inv_idx_scan_range))) {
      } else if (topk_mode_ && ir_ctdef_->need_block_max_scan()
          && OB_FAIL(block_max_scan_params_[i]->key_ranges_.push_back(inv_idx_scan_range))) {
      }
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::resolve_bm25_stats_cached(
    const storage::ObTabletQuiescentState &inv_state,
    const share::SCN &query_scn,
    int64_t &out_total_doc_cnt,
    double &out_avg_doc_token_cnt,
    bool &resolved)
{
  int ret = OB_SUCCESS;
  resolved = false;
  out_total_doc_cnt = 0;
  out_avg_doc_token_cnt = sql::ObExprBM25::DEFAULT_AVG_DOC_TOKEN_CNT;

  const bool use_plan_est = ir_ctdef_->need_estimate_total_doc_cnt();
  const bool need_avg_est = ir_ctdef_->need_avg_doc_len_est();
  const bool can_skip_idx = ir_ctdef_->avg_doc_len_est_spec_.can_est_by_sum_skip_index_;
  const ObDASScanCtDef *inv_scan_ctdef = ir_ctdef_->get_inv_idx_scan_ctdef();
  if (OB_ISNULL(inv_scan_ctdef)) {
    return OB_SUCCESS;
  }

  storage::ObTabletQuiescentState stats_state;
  const ObTabletID doc_cnt_tid = use_plan_est ? ObTabletID() : total_doc_cnt_tablet_id_;
  if (use_plan_est) {
    stats_state = inv_state;
  } else if (!storage::ObTabletQuiescentInspector::inspect_tablet_pair_for_read(
                 inv_idx_tablet_id_, total_doc_cnt_tablet_id_, query_scn, tx_desc_, stats_state)) {
    return OB_SUCCESS;
  }

  storage::ObFtsTabletCacheMgr &cache_mgr = storage::ObFtsTabletCacheMgr::get_instance();
  if (cache_mgr.get_bm25_stats(stats_state.ls_id,
                               inv_idx_tablet_id_,
                               doc_cnt_tid,
                               inv_scan_ctdef->schema_version_,
                               ir_ctdef_->estimated_total_doc_cnt_,
                               need_avg_est,
                               can_skip_idx,
                               stats_state,
                               out_total_doc_cnt,
                               out_avg_doc_token_cnt)) {
    if (out_avg_doc_token_cnt <= 0.0) {
      out_avg_doc_token_cnt = sql::ObExprBM25::DEFAULT_AVG_DOC_TOKEN_CNT;
    }
    resolved = true;
    return OB_SUCCESS;
  }

  // Cache miss: compute exact BM25 stats via storage once and publish if still quiescent.
  ObEvalCtx *eval_ctx = ir_rtdef_->eval_ctx_;
  if (OB_ISNULL(eval_ctx)) {
    return OB_ERR_UNEXPECTED;
  }
  if (OB_FAIL(ensure_scan_params_inited())) {
    return ret;
  }

  int64_t total_doc_cnt = 0;
  if (use_plan_est) {
    total_doc_cnt = ir_ctdef_->estimated_total_doc_cnt_;
  } else {
    if (OB_ISNULL(total_doc_cnt_scan_param_)
        || children_cnt_ <= 0
        || !static_cast<sql::ObStoragePushdownFlag>(total_doc_cnt_scan_param_->pd_storage_flag_)
                .is_aggregate_pushdown()
        || OB_ISNULL(ir_ctdef_->get_doc_agg_ctdef())
        || ir_ctdef_->get_doc_agg_ctdef()->pd_expr_spec_.pd_storage_aggregate_output_.empty()) {
      return OB_SUCCESS;
    }
    const int64_t doc_child_idx = children_cnt_ - 1;
    ObDASIter *doc_iter = children_[doc_child_idx];
    if (0 == child_scan_started_[static_cast<size_t>(doc_child_idx)]) {
      if (OB_FAIL(doc_iter->do_table_scan())) {
        return ret;
      }
      child_scan_started_[static_cast<size_t>(doc_child_idx)] = 1;
    } else if (OB_FAIL(doc_iter->rescan())) {
      return ret;
    }
    doc_iter->clear_evaluated_flag();
    if (OB_FAIL(doc_iter->get_next_row())) {
      if (OB_ITER_END == ret) {
        ret = OB_SUCCESS;
        total_doc_cnt = 0;
      } else {
        (void)doc_iter->reuse();
        return ret;
      }
    } else {
      ObExpr *total_doc_cnt_expr =
          ir_ctdef_->get_doc_agg_ctdef()->pd_expr_spec_.pd_storage_aggregate_output_.at(0);
      total_doc_cnt = total_doc_cnt_expr->locate_expr_datum(*eval_ctx, 0).get_int();
    }
    if (OB_FAIL(doc_iter->reuse())) {
      return ret;
    }
  }

  double avg_doc_token_cnt = sql::ObExprBM25::DEFAULT_AVG_DOC_TOKEN_CNT;
  if (need_avg_est) {
    if (can_skip_idx) {
      if (OB_FAIL(init_doc_length_est_param())) {
        return ret;
      } else {
        ObEvalCtx::BatchInfoScopeGuard guard(*eval_ctx);
        guard.set_batch_idx(0);
        storage::ObTextAvgDocLenEstimator avg_est(total_doc_cnt, doc_length_est_param_);
        if (OB_FAIL(avg_est.estimate_avg_doc_len(
                *ir_ctdef_->avg_doc_token_cnt_expr_, *eval_ctx, avg_doc_token_cnt))) {
          return ret;
        }
      }
    } else {
      avg_doc_token_cnt = sql::ObExprBM25::DEFAULT_AVG_DOC_TOKEN_CNT;
    }
  } else {
    ObExpr *avg_arg = ir_ctdef_->relevance_expr_->args_[sql::ObExprBM25::AVG_DOC_CNT_PARAM_IDX];
    ObDatum *avg_datum = nullptr;
    if (OB_NOT_NULL(avg_arg)) {
      ObEvalCtx::BatchInfoScopeGuard guard(*eval_ctx);
      guard.set_batch_idx(0);
      if (OB_FAIL(avg_arg->eval(*eval_ctx, avg_datum))) {
        return ret;
      } else if (OB_NOT_NULL(avg_datum) && !avg_datum->is_null()) {
        avg_doc_token_cnt = avg_datum->get_double();
      }
    }
  }
  if (avg_doc_token_cnt <= 0.0) {
    avg_doc_token_cnt = sql::ObExprBM25::DEFAULT_AVG_DOC_TOKEN_CNT;
  }

  // Post-read MVCC bracket before publishing to shared cache.
  storage::ObTabletQuiescentState post_state;
  const bool post_ok = use_plan_est
      ? storage::ObTabletQuiescentInspector::inspect_tablet_for_read(
            inv_idx_tablet_id_, query_scn, tx_desc_, post_state)
      : storage::ObTabletQuiescentInspector::inspect_tablet_pair_for_read(
            inv_idx_tablet_id_, total_doc_cnt_tablet_id_, query_scn, tx_desc_, post_state);
  if (post_ok && stats_state.matches_snapshot(post_state)) {
    cache_mgr.put_bm25_stats(stats_state.ls_id,
                             inv_idx_tablet_id_,
                             doc_cnt_tid,
                             inv_scan_ctdef->schema_version_,
                             ir_ctdef_->estimated_total_doc_cnt_,
                             need_avg_est,
                             can_skip_idx,
                             stats_state,
                             total_doc_cnt,
                             avg_doc_token_cnt);
  }

  out_total_doc_cnt = total_doc_cnt;
  out_avg_doc_token_cnt = avg_doc_token_cnt;
  resolved = true;
  return OB_SUCCESS;
}

int ObDASLegacyTRMergeIter::load_token_postings_cached(
    const int64_t token_idx,
    const storage::ObTabletQuiescentState &inv_state,
    const share::SCN &query_scn,
    std::shared_ptr<const storage::FtsTokenPostingSnapshot> &out_snap,
    bool &loaded)
{
  int ret = OB_SUCCESS;
  loaded = false;
  out_snap.reset();

  const ObDASScanCtDef *inv_scan_ctdef = ir_ctdef_->get_inv_idx_scan_ctdef();
  if (OB_ISNULL(inv_scan_ctdef) || token_idx < 0 || token_idx >= query_tokens_.count()) {
    return OB_SUCCESS;
  }
  const common::ObCollationType cs_type = ir_ctdef_->search_text_->obj_meta_.get_collation_type();
  storage::ObFtsTabletCacheMgr &cache_mgr = storage::ObFtsTabletCacheMgr::get_instance();
  if (cache_mgr.get_token_postings(inv_state.ls_id,
                                   inv_idx_tablet_id_,
                                   inv_scan_ctdef->schema_version_,
                                   cs_type,
                                   query_tokens_[token_idx],
                                   inv_state,
                                   out_snap)) {
    loaded = true;
    return OB_SUCCESS;
  }

  // Cache miss: full scan [token, MIN]..[token, MAX] once from storage via children_[token_idx].
  if (OB_FAIL(ensure_scan_params_inited())) {
    return ret;
  }
  if (token_idx >= inv_scan_params_.count() || OB_ISNULL(inv_scan_params_[token_idx])) {
    return OB_SUCCESS;
  }

  ObEvalCtx *eval_ctx = ir_rtdef_->eval_ctx_;
  ObExpr *id_expr = ir_ctdef_->inv_scan_domain_id_col_;
  ObExpr *dl_expr = ir_ctdef_->inv_scan_doc_length_col_;
  ObExpr *tf_expr = ir_ctdef_->relevance_expr_->args_[sql::ObExprBM25::RELATED_TOKEN_CNT_PARAM_IDX];
  if (OB_ISNULL(eval_ctx) || OB_ISNULL(id_expr) || OB_ISNULL(dl_expr) || OB_ISNULL(tf_expr)) {
    return OB_SUCCESS;
  }
  const int64_t max_batch = OB_MAX(eval_ctx->max_batch_size_, 1);
  const bool need_eval_tf = (T_REF_COLUMN != tf_expr->type_);
  if (need_eval_tf && OB_ISNULL(inline_skip_)) {
    void *skip_buf = myself_allocator_.alloc(sql::ObBitVector::memory_size(max_batch));
    if (OB_ISNULL(skip_buf)) {
      return OB_ALLOCATE_MEMORY_FAILED;
    }
    inline_skip_ = sql::to_bit_vector(skip_buf);
    inline_skip_->init(max_batch);
  }

  ObTableScanParam *scan_param = inv_scan_params_[token_idx];
  ObNewRange full_range;
  if (OB_FAIL(gen_inv_idx_scan_default_range(query_tokens_[token_idx], full_range))) {
    return ret;
  }
  scan_param->key_ranges_.reuse();
  scan_param->is_get_ = false;
  scan_param->scan_flag_.scan_order_ = ObQueryFlag::Forward;
  if (OB_FAIL(scan_param->key_ranges_.push_back(full_range))) {
    return ret;
  }

  ObDASIter *scan_iter = children_[token_idx];
  if (0 == child_scan_started_[static_cast<size_t>(token_idx)]) {
    if (OB_FAIL(scan_iter->do_table_scan())) {
      scan_param->key_ranges_.reuse();
      return ret;
    }
    child_scan_started_[static_cast<size_t>(token_idx)] = 1;
  } else if (OB_FAIL(scan_iter->rescan())) {
    scan_param->key_ranges_.reuse();
    return ret;
  }

  auto snap = std::make_shared<storage::FtsTokenPostingSnapshot>();
  snap->tablet_sig = inv_state.tablet_sig;
  snap->max_commit_scn = inv_state.max_commit_scn;
  snap->schema_version = inv_scan_ctdef->schema_version_;

  bool ok = true;
  bool has_prev = false;
  uint64_t prev_doc_id = 0;
  bool iter_end = false;
  const bool is_vec = eval_ctx->is_vectorized();
  while (OB_SUCC(ret) && ok && !iter_end) {
    int64_t sub_cnt = 0;
    scan_iter->clear_evaluated_flag();
    if (is_vec) {
      ret = scan_iter->get_next_rows(sub_cnt, max_batch);
      if (OB_ITER_END == ret) {
        iter_end = true;
        ret = OB_SUCCESS;
      }
    } else {
      ret = scan_iter->get_next_row();
      if (OB_ITER_END == ret) {
        iter_end = true;
        ret = OB_SUCCESS;
        sub_cnt = 0;
      } else if (OB_SUCC(ret)) {
        sub_cnt = 1;
      }
    }
    if (OB_FAIL(ret) || sub_cnt <= 0) {
      continue;
    }
    if (snap->postings.size() + static_cast<size_t>(sub_cnt)
        > storage::ObFtsTabletCacheMgr::kMaxSingleTokenPostings) {
      ok = false;
      break;
    }
    if (is_vec) {
      if (need_eval_tf) {
        tf_expr->get_evaluated_flags(*eval_ctx).reset(sub_cnt);
        if (OB_FAIL(tf_expr->eval_batch(*eval_ctx, *inline_skip_, sub_cnt))) {
          break;
        }
      }
      const ObDatumVector id_vec = id_expr->locate_expr_datumvector(*eval_ctx);
      const ObDatumVector dl_vec = dl_expr->locate_expr_datumvector(*eval_ctx);
      const ObDatumVector tf_vec = tf_expr->locate_expr_datumvector(*eval_ctx);
      for (int64_t r = 0; r < sub_cnt; ++r) {
        const ObDatum *id_d = id_vec.at(r);
        const ObDatum *dl_d = dl_vec.at(r);
        const ObDatum *tf_d = tf_vec.at(r);
        if (OB_UNLIKELY(id_d->is_null() || dl_d->is_null() || tf_d->is_null())) {
          ok = false;
          break;
        }
        const uint64_t doc_id = id_d->get_uint();
        const uint64_t doc_len = dl_d->get_uint();
        const uint64_t tf = tf_d->get_uint();
        if (OB_UNLIKELY((has_prev && doc_id <= prev_doc_id)
                        || tf > UINT32_MAX
                        || doc_len > UINT32_MAX)) {
          ok = false;
          break;
        }
        has_prev = true;
        prev_doc_id = doc_id;
        snap->postings.push_back(storage::FtsPosting{
            doc_id, static_cast<uint32_t>(tf), static_cast<uint32_t>(doc_len)});
      }
    } else {
      ObDatum *tf_d = nullptr;
      if (need_eval_tf) {
        tf_expr->clear_evaluated_flag(*eval_ctx);
        if (OB_FAIL(tf_expr->eval(*eval_ctx, tf_d))) {
          break;
        }
      } else {
        tf_d = &tf_expr->locate_expr_datum(*eval_ctx);
      }
      const ObDatum &id_d = id_expr->locate_expr_datum(*eval_ctx);
      const ObDatum &dl_d = dl_expr->locate_expr_datum(*eval_ctx);
      if (OB_UNLIKELY(id_d.is_null() || dl_d.is_null() || OB_ISNULL(tf_d) || tf_d->is_null())) {
        ok = false;
        break;
      }
      const uint64_t doc_id = id_d.get_uint();
      const uint64_t doc_len = dl_d.get_uint();
      const uint64_t tf = tf_d->get_uint();
      if (OB_UNLIKELY((has_prev && doc_id <= prev_doc_id)
                      || tf > UINT32_MAX
                      || doc_len > UINT32_MAX)) {
        ok = false;
        break;
      }
      has_prev = true;
      prev_doc_id = doc_id;
      snap->postings.push_back(storage::FtsPosting{
          doc_id, static_cast<uint32_t>(tf), static_cast<uint32_t>(doc_len)});
    }
  }

  // Always leave children_[token_idx] clean for future rescans or legacy fallback.
  int reuse_ret = scan_iter->reuse();
  (void)reuse_das_iter_scan_param(inv_idx_tablet_id_, *scan_param);
  if (OB_SUCC(ret) && OB_SUCCESS != reuse_ret) {
    ret = reuse_ret;
  }
  if (OB_FAIL(ret) || !ok) {
    return ret;
  }

  snap->build_blocks_and_size();

  // Post-read MVCC bracket before publishing to shared cache.
  storage::ObTabletQuiescentState post_inv_state;
  if (storage::ObTabletQuiescentInspector::inspect_tablet_for_read(
          inv_idx_tablet_id_, query_scn, tx_desc_, post_inv_state)
      && inv_state.matches_snapshot(post_inv_state)) {
    cache_mgr.put_token_postings(inv_state.ls_id,
                                 inv_idx_tablet_id_,
                                 inv_scan_ctdef->schema_version_,
                                 cs_type,
                                 query_tokens_[token_idx],
                                 snap);
  }
  out_snap = std::move(snap);
  loaded = true;
  return OB_SUCCESS;
}

int ObDASLegacyTRMergeIter::try_run_inline_cache_lookup(
    const common::ObIArray<std::pair<ObDocIdExt, int>> &virtual_rangekeys,
    const int64_t batch_size,
    bool &handled)
{
  int ret = OB_SUCCESS;
  handled = false;
  use_inline_cache_ = false;
  inline_batch_size_ = 0;
  inline_output_pos_ = 0;

  // Strict eligibility gates (#17 P0-1):
  //   - function_lookup DAAT mode only (not topk / taat / boolean)
  //   - standard 6-arg BM25 relevance expr & uint64 doc_id & doc_length
  //   - no IR-level match_filter or pushed limit or flashback snapshot
  if (!function_lookup_mode_
      || !daat_mode_
      || taat_mode_
      || topk_mode_
      || nullptr != boolean_compute_node_
      || BOOLEAN_MODE == ir_ctdef_->mode_flag_
      || nullptr != ir_ctdef_->match_filter_
      || OB_ISNULL(ir_ctdef_->relevance_expr_)
      || T_FUN_SYS_BM25 != ir_ctdef_->relevance_expr_->type_
      || 6 != ir_ctdef_->relevance_expr_->arg_cnt_
      || OB_ISNULL(ir_ctdef_->relevance_proj_col_)
      || OB_ISNULL(ir_ctdef_->inv_scan_domain_id_col_)
      || common::ObUInt64Type != ir_ctdef_->inv_scan_domain_id_col_->datum_meta_.type_
      || OB_ISNULL(ir_ctdef_->inv_scan_doc_length_col_)
      || common::ObUInt64Type != ir_ctdef_->inv_scan_doc_length_col_->datum_meta_.type_
      || OB_ISNULL(ir_ctdef_->get_inv_idx_scan_ctdef())
      || OB_ISNULL(ir_rtdef_->get_inv_idx_scan_rtdef())
      || ir_rtdef_->get_inv_idx_scan_rtdef()->fb_snapshot_.is_valid()
      || ir_rtdef_->get_inv_idx_scan_rtdef()->limit_param_.is_valid()
      || OB_ISNULL(snapshot_)
      || !snapshot_->core_.version_.is_valid_and_not_min()
      || !inv_idx_tablet_id_.is_valid()
      || (!ir_ctdef_->need_estimate_total_doc_cnt() && !total_doc_cnt_tablet_id_.is_valid())
      || query_tokens_.count() <= 0
      || batch_size <= 0) {
    return OB_SUCCESS;
  }

  // Validate field_boost / dim_weights identically to create_sparse_retrieval_iter().
  double field_boost = 1.0;
  const bool has_dim_weights = (dim_weights_.count() >= 1);
  if (has_dim_weights && dim_weights_.count() != query_tokens_.count()) {
    return OB_ERR_UNEXPECTED;
  }
  if (OB_NOT_NULL(ir_ctdef_->field_boost_expr_)) {
    ObDatum *boost_datum = nullptr;
    if (OB_FAIL(ir_ctdef_->field_boost_expr_->eval(*ir_rtdef_->eval_ctx_, boost_datum))) {
      return ret;
    } else if (OB_ISNULL(boost_datum) || OB_UNLIKELY(boost_datum->is_null())) {
      ret = OB_NOT_SUPPORTED;
      LOG_USER_ERROR(OB_NOT_SUPPORTED, "null field boost is");
      return ret;
    } else {
      field_boost = boost_datum->get_double();
      if (field_boost <= 0.0) {
        ret = OB_NOT_SUPPORTED;
        LOG_USER_ERROR(OB_NOT_SUPPORTED, "field boost < 0 is");
        return ret;
      } else if (!has_dim_weights) {
        return OB_ERR_UNEXPECTED;
      } else {
        for (int64_t i = 0; i < dim_weights_.count(); ++i) {
          if (dim_weights_.at(i) <= 0.0) {
            ret = OB_NOT_SUPPORTED;
            LOG_USER_ERROR(OB_NOT_SUPPORTED, "token weight < 0 is");
            return ret;
          }
        }
      }
    }
  }

  // Fail-closed MVCC check on `_fts_index` tablet before reading/loading cache.
  const share::SCN query_scn = snapshot_->core_.version_;
  storage::ObTabletQuiescentState inv_state;
  if (!storage::ObTabletQuiescentInspector::inspect_tablet_for_read(
          inv_idx_tablet_id_, query_scn, tx_desc_, inv_state)) {
    return OB_SUCCESS;
  }

  // Validate candidate doc_ids (non-NULL and valid orig_idx).
  for (int64_t j = 0; j < batch_size; ++j) {
    const auto &entry = virtual_rangekeys.at(j);
    if (OB_UNLIKELY(entry.first.get_datum().is_null()
                    || entry.second < 0
                    || entry.second >= batch_size)) {
      return OB_SUCCESS;
    }
  }

  int64_t total_doc_cnt = 0;
  double avg_doc_token_cnt = sql::ObExprBM25::DEFAULT_AVG_DOC_TOKEN_CNT;
  bool stats_resolved = false;
  if (OB_FAIL(resolve_bm25_stats_cached(
          inv_state, query_scn, total_doc_cnt, avg_doc_token_cnt, stats_resolved))) {
    return ret;
  } else if (!stats_resolved) {
    return OB_SUCCESS;
  }

  const int64_t token_cnt = query_tokens_.count();
  ObSEArray<std::shared_ptr<const storage::FtsTokenPostingSnapshot>, 8> token_snaps;
  if (OB_FAIL(token_snaps.reserve(token_cnt))) {
    return ret;
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < token_cnt; ++i) {
    std::shared_ptr<const storage::FtsTokenPostingSnapshot> snap;
    bool loaded = false;
    if (OB_FAIL(load_token_postings_cached(i, inv_state, query_scn, snap, loaded))) {
      return ret;
    } else if (!loaded || nullptr == snap) {
      return OB_SUCCESS;
    } else if (OB_FAIL(token_snaps.push_back(std::move(snap)))) {
      return ret;
    }
  }

  // Prepare output arrays indexed by original input row order [0..batch_size-1].
  inline_doc_ids_.resize(static_cast<size_t>(batch_size));
  inline_scores_.assign(static_cast<size_t>(batch_size), 0.0);
  const int64_t min_should_match = ir_rtdef_->minimum_should_match_;
  const bool check_min_should_match = (min_should_match > 1);
  if (check_min_should_match) {
    inline_matched_cnt_.assign(static_cast<size_t>(batch_size), 0U);
  }
  for (int64_t j = 0; j < batch_size; ++j) {
    const auto &entry = virtual_rangekeys.at(j);
    inline_doc_ids_[static_cast<size_t>(entry.second)] = entry.first.get_datum().get_uint();
  }

  // Adaptive intersection (linear merge when P <= 4*B, galloping binary search when P > 4*B)
  // with exact IEEE-754 ObExprBM25 math matching ObTextRetrievalTokenIter + ObSRDaaTIterImpl.
  for (int64_t i = 0; i < token_cnt; ++i) {
    const storage::FtsTokenPostingSnapshot &snap = *token_snaps.at(i);
    const size_t posting_cnt = snap.postings.size();
    if (0 == posting_cnt) {
      continue;
    }
    double token_weight = sql::ObExprBM25::query_token_weight(snap.logical_df, total_doc_cnt);
    if (has_dim_weights) {
      token_weight = token_weight * field_boost * dim_weights_.at(i);
    }
    const storage::FtsPosting *p = snap.postings.data();
    size_t pi = 0;
    int64_t bi = 0;
    if (posting_cnt <= static_cast<size_t>(batch_size) * 4U) {
      while (pi < posting_cnt && bi < batch_size) {
        const uint64_t qid = virtual_rangekeys.at(bi).first.get_datum().get_uint();
        const uint64_t pid = p[pi].doc_id;
        if (pid < qid) {
          ++pi;
        } else if (pid > qid) {
          ++bi;
        } else {
          const double norm_len = static_cast<double>(p[pi].doc_len) / avg_doc_token_cnt;
          const double contrib = token_weight * sql::ObExprBM25::doc_token_weight(p[pi].tf, norm_len);
          do {
            const size_t orig = static_cast<size_t>(virtual_rangekeys.at(bi).second);
            inline_scores_[orig] += contrib;
            if (check_min_should_match) {
              ++inline_matched_cnt_[orig];
            }
            ++bi;
          } while (bi < batch_size && virtual_rangekeys.at(bi).first.get_datum().get_uint() == pid);
          ++pi;
        }
      }
    } else {
      while (pi < posting_cnt && bi < batch_size) {
        const uint64_t qid = virtual_rangekeys.at(bi).first.get_datum().get_uint();
        if (p[pi].doc_id < qid) {
          size_t step = 1;
          size_t lo = pi;
          size_t hi = pi + step;
          while (hi < posting_cnt && p[hi].doc_id < qid) {
            lo = hi;
            step <<= 1;
            hi = pi + step;
          }
          if (hi > posting_cnt) {
            hi = posting_cnt;
          }
          while (lo < hi) {
            const size_t mid = lo + ((hi - lo) >> 1);
            if (p[mid].doc_id < qid) {
              lo = mid + 1;
            } else {
              hi = mid;
            }
          }
          pi = lo;
          if (pi >= posting_cnt) {
            break;
          }
        }
        if (p[pi].doc_id == qid) {
          const double norm_len = static_cast<double>(p[pi].doc_len) / avg_doc_token_cnt;
          const double contrib = token_weight * sql::ObExprBM25::doc_token_weight(p[pi].tf, norm_len);
          do {
            const size_t orig = static_cast<size_t>(virtual_rangekeys.at(bi).second);
            inline_scores_[orig] += contrib;
            if (check_min_should_match) {
              ++inline_matched_cnt_[orig];
            }
            ++bi;
          } while (bi < batch_size && virtual_rangekeys.at(bi).first.get_datum().get_uint() == qid);
          ++pi;
        } else {
          ++bi;
        }
      }
    }
  }

  if (check_min_should_match) {
    for (int64_t orig = 0; orig < batch_size; ++orig) {
      if (static_cast<int64_t>(inline_matched_cnt_[static_cast<size_t>(orig)]) < min_should_match) {
        inline_scores_[static_cast<size_t>(orig)] = 0.0;
      }
    }
  }

  use_inline_cache_ = true;
  inline_batch_size_ = batch_size;
  inline_output_pos_ = 0;
  handled = true;
  return OB_SUCCESS;
}

int ObDASLegacyTRMergeIter::project_inline_result_row()
{
  int ret = OB_SUCCESS;
  if (inline_output_pos_ >= inline_batch_size_) {
    ret = OB_ITER_END;
  } else {
    ObEvalCtx *eval_ctx = ir_rtdef_->eval_ctx_;
    ObExpr *id_proj_expr = ir_ctdef_->inv_scan_domain_id_col_;
    ObExpr *rel_proj_expr = ir_ctdef_->relevance_proj_col_;
    id_proj_expr->locate_datum_for_write(*eval_ctx).set_uint(
        inline_doc_ids_[static_cast<size_t>(inline_output_pos_)]);
    id_proj_expr->set_evaluated_projected(*eval_ctx);
    rel_proj_expr->locate_datum_for_write(*eval_ctx).set_double(
        inline_scores_[static_cast<size_t>(inline_output_pos_)]);
    rel_proj_expr->set_evaluated_projected(*eval_ctx);
    ++inline_output_pos_;
  }
  return ret;
}

int ObDASLegacyTRMergeIter::project_inline_results_batch(int64_t &count, int64_t capacity)
{
  int ret = OB_SUCCESS;
  count = 0;
  if (inline_output_pos_ >= inline_batch_size_) {
    return OB_ITER_END;
  }
  ObEvalCtx *eval_ctx = ir_rtdef_->eval_ctx_;
  ObEvalCtx::BatchInfoScopeGuard guard(*eval_ctx);
  ObExpr *id_proj_expr = ir_ctdef_->inv_scan_domain_id_col_;
  ObExpr *rel_proj_expr = ir_ctdef_->relevance_proj_col_;
  sql::ObBitVector &id_flags = id_proj_expr->get_evaluated_flags(*eval_ctx);
  sql::ObBitVector &rel_flags = rel_proj_expr->get_evaluated_flags(*eval_ctx);
  const int64_t n = std::min(capacity, inline_batch_size_ - inline_output_pos_);
  for (int64_t i = 0; i < n; ++i) {
    const size_t pos = static_cast<size_t>(inline_output_pos_ + i);
    guard.set_batch_idx(i);
    id_proj_expr->locate_datum_for_write(*eval_ctx).set_uint(inline_doc_ids_[pos]);
    id_flags.set(i);
    rel_proj_expr->locate_datum_for_write(*eval_ctx).set_double(inline_scores_[pos]);
    rel_flags.set(i);
  }
  count = n;
  inline_output_pos_ += n;
  id_proj_expr->set_evaluated_projected(*eval_ctx);
  rel_proj_expr->set_evaluated_projected(*eval_ctx);
  if (inline_output_pos_ >= inline_batch_size_) {
    ret = OB_ITER_END;
  }
  return ret;
}

int ObDASLegacyTRMergeIter::set_children_iter_rangekey(const common::ObIArray<std::pair<ObDocIdExt, int>> &virtual_rangekeys, const int64_t batch_size)
{
  int ret = OB_SUCCESS;
  check_rangekey_inited_ = true;
  use_inline_cache_ = false;
  inline_batch_size_ = 0;
  inline_output_pos_ = 0;
  if (OB_UNLIKELY(!function_lookup_mode_)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    bool handled_inline = false;
    if (OB_FAIL(try_run_inline_cache_lookup(virtual_rangekeys, batch_size, handled_inline))) {
      return ret;
    } else if (handled_inline) {
      return OB_SUCCESS;
    }
    if (nullptr == sparse_retrieval_iter_) {
      if (OB_FAIL(ensure_scan_params_inited())) {
      } else if (OB_FAIL(create_dim_iters())) {
      } else if (OB_FAIL(create_sparse_retrieval_iter())) {
      }
    }
  }
  if (OB_FAIL(ret) || 0 == query_tokens_.count()) {
  } else if (OB_UNLIKELY(inv_scan_params_.empty()
      || (ir_ctdef_->need_inv_idx_agg() && inv_agg_params_.empty()))) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    const ExprFixedArray *exprs = &(ir_ctdef_->get_inv_idx_scan_ctdef()->pd_expr_spec_.access_exprs_);
    int64 group_id = 0;
    for (int64_t i = 0; i < exprs->count(); ++i) {
      if (T_PSEUDO_GROUP_ID == exprs->at(i)->type_) {
        group_id = exprs->at(i)->locate_expr_datum(*eval_ctx_).get_int();
      }
    }
    int64_t group_idx = ObNewRange::get_group_idx(group_id);
    ObNewRange inv_idx_scan_range;
    const int64_t dim_iter_cnt = taat_mode_ ? 1 : query_tokens_.count();
    const bool can_use_point_get =
        (OB_NOT_NULL(ir_ctdef_->get_inv_idx_scan_ctdef())
         && ir_ctdef_->get_inv_idx_scan_ctdef()->table_param_.get_read_info().get_schema_rowkey_count()
                == INV_IDX_ROWKEY_COL_CNT);
    common::ObArenaAllocator &ctx_alloc = mem_context_->get_arena_allocator();
    const common::ObTableID inv_table_id = ir_ctdef_->get_inv_idx_scan_ctdef()->ref_table_id_;
    const ObObjMeta &search_meta = ir_ctdef_->search_text_->obj_meta_;
    const ObObjMeta &doc_id_meta = ir_ctdef_->inv_scan_domain_id_col_->obj_meta_;
    const bool can_coalesce_batch =
        daat_mode_ && !taat_mode_ && can_use_point_get
        && batch_size >= FTS_COALESCE_MIN_BATCH_SIZE
        && ir_ctdef_->need_inv_idx_agg()
        && (OB_ISNULL(sr_iter_param_.limit_param_) || !sr_iter_param_.limit_param_->is_valid())
        && !virtual_rangekeys.at(0).first.get_datum().is_null()
        && !virtual_rangekeys.at(batch_size - 1).first.get_datum().is_null();
    for (int64_t i = 0; OB_SUCC(ret) && i < dim_iter_cnt; ++i) {
      int64_t est_df = -1;
      bool has_cached_df = false;
      if (daat_mode_ && !taat_mode_ && i < dim_iters_.count() && OB_NOT_NULL(dim_iters_[i])
          && OB_SUCCESS == static_cast<storage::ObTextRetrievalDaaTTokenIter *>(dim_iters_[i])
                               ->get_token_doc_cnt(est_df)) {
        has_cached_df = true;
      }
      if (!ir_ctdef_->need_inv_idx_agg() || has_cached_df) {
      } else if (OB_FAIL(gen_inv_idx_scan_default_range(query_tokens_[i], inv_idx_scan_range))) {
      } else if (OB_FAIL(inv_agg_params_[i]->key_ranges_.push_back(inv_idx_scan_range))) {
      }

      bool use_coalesced_range = false;
      if (OB_SUCC(ret) && can_coalesce_batch
          && i < inv_agg_params_.count() && OB_NOT_NULL(inv_agg_params_[i])) {
        int64_t coalesce_df = est_df;
        if (!has_cached_df && !inv_agg_params_[i]->key_ranges_.empty()) {
          int64_t logical_df = -1;
          int64_t cost_df = -1;
          if (OB_SUCCESS == estimate_inv_token_doc_cnt(*inv_agg_params_[i], logical_df, cost_df)) {
            if (logical_df >= 0 && i < dim_iters_.count() && OB_NOT_NULL(dim_iters_[i])) {
              static_cast<storage::ObTextRetrievalDaaTTokenIter *>(dim_iters_[i])
                  ->set_preestimated_token_doc_cnt(logical_df);
            }
            coalesce_df = cost_df;
          } else {
            coalesce_df = -1;
          }
        }
        if (coalesce_df >= 0 && coalesce_df <= batch_size * FTS_COALESCE_MAX_DF_RATIO) {
          use_coalesced_range = true;
        }
      }

      if (OB_FAIL(ret)) {
      } else if (use_coalesced_range) {
        inv_scan_params_[i]->is_get_ = false;
        inv_scan_params_[i]->scan_flag_.scan_order_ = ObQueryFlag::Forward;
        ObObj tmp_token_obj;
        tmp_token_obj.set_string(ObVarcharType, query_tokens_[i]);
        tmp_token_obj.set_meta_type(search_meta);
        ObObj copied_token_obj;
        constexpr int64_t range_obj_cnt = INV_IDX_ROWKEY_COL_CNT * 2;
        void *objs_buf = nullptr;
        ObObj *objs = nullptr;
        if (OB_FAIL(ob_write_obj(ctx_alloc, tmp_token_obj, copied_token_obj))) {
        } else if (OB_ISNULL(objs_buf = ctx_alloc.alloc(sizeof(ObObj) * range_obj_cnt))) {
          ret = OB_ALLOCATE_MEMORY_FAILED;
        } else {
          // Keep start_key_ and end_key_ contiguous across 4 ObObjs as required by
          // ObTextRetrievalTokenIter::advance_to().
          objs = new (objs_buf) ObObj[range_obj_cnt];
          objs[0] = copied_token_obj;
          objs[2] = copied_token_obj;
          if (OB_FAIL(virtual_rangekeys.at(0).first.get_datum().to_obj(objs[1], doc_id_meta))) {
          } else if (OB_FAIL(virtual_rangekeys.at(batch_size - 1).first.get_datum().to_obj(
                         objs[3], doc_id_meta))) {
          } else {
            inv_idx_scan_range.reset();
            inv_idx_scan_range.table_id_ = inv_table_id;
            inv_idx_scan_range.start_key_.assign(objs, INV_IDX_ROWKEY_COL_CNT);
            inv_idx_scan_range.end_key_.assign(&objs[INV_IDX_ROWKEY_COL_CNT], INV_IDX_ROWKEY_COL_CNT);
            inv_idx_scan_range.border_flag_.set_inclusive_start();
            inv_idx_scan_range.border_flag_.set_inclusive_end();
            inv_idx_scan_range.group_idx_ = group_idx;
            if (OB_FAIL(inv_scan_params_[i]->key_ranges_.push_back(inv_idx_scan_range))) {
            }
          }
        }
      } else {
        if (can_use_point_get) {
          inv_scan_params_[i]->is_get_ = true;
          // virtual_rangekeys are strictly sorted by ascending doc_id, so Forward preserves
          // exact ascending output order while keeping storage blockscan enabled.
          inv_scan_params_[i]->scan_flag_.scan_order_ = ObQueryFlag::Forward;
        }
        if (batch_size > 0) {
          ObObj tmp_token_obj;
          tmp_token_obj.set_string(ObVarcharType, query_tokens_[i]);
          tmp_token_obj.set_meta_type(search_meta);
          ObObj copied_token_obj;
          void *objs_buf = nullptr;
          ObObj *objs = nullptr;
          if (OB_FAIL(ob_write_obj(ctx_alloc, tmp_token_obj, copied_token_obj))) {
          } else if (OB_ISNULL(objs_buf = ctx_alloc.alloc(
                         sizeof(ObObj) * INV_IDX_ROWKEY_COL_CNT * batch_size))) {
            ret = OB_ALLOCATE_MEMORY_FAILED;
          } else if (OB_FAIL(inv_scan_params_[i]->key_ranges_.reserve(batch_size))) {
          } else {
            objs = new (objs_buf) ObObj[INV_IDX_ROWKEY_COL_CNT * batch_size];
            for (int64_t j = 0; OB_SUCC(ret) && j < batch_size; ++j) {
              ObObj *row_objs = objs + j * INV_IDX_ROWKEY_COL_CNT;
              row_objs[0] = copied_token_obj;
              if (OB_FAIL(virtual_rangekeys.at(j).first.get_datum().to_obj(
                      row_objs[1], doc_id_meta))) {
              } else {
                ObRowkey row_key(row_objs, INV_IDX_ROWKEY_COL_CNT);
                if (OB_FAIL(inv_idx_scan_range.build_range(inv_table_id, row_key))) {
                } else if (FALSE_IT(inv_idx_scan_range.group_idx_ = group_idx)) {
                } else if (OB_FAIL(inv_scan_params_[i]->key_ranges_.push_back(inv_idx_scan_range))) {
                }
              }
            }
          }
        }
      }
    }
  }
  if (OB_FAIL(ret)) {
  } else if (OB_ISNULL(sparse_retrieval_iter_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(static_cast<ObSRLookupIter *>(sparse_retrieval_iter_)
      ->set_hints(virtual_rangekeys, batch_size))) {
  }
  return ret;
}

int ObDASLegacyTRMergeIter::gen_inv_idx_scan_default_range(const ObString &query_token, ObNewRange &scan_range)
{
  int ret = OB_SUCCESS;
  void *buf = nullptr;
  ObObj *obj_ptr = nullptr;
  common::ObArenaAllocator &ctx_alloc = mem_context_->get_arena_allocator();
  constexpr int64_t obj_cnt = INV_IDX_ROWKEY_COL_CNT * 2;
  ObObj tmp_obj;
  tmp_obj.set_string(ObVarcharType, query_token);
  // We need to ensure collation type / level between query text and token column is compatible
  tmp_obj.set_meta_type(ir_ctdef_->search_text_->obj_meta_);

  if (OB_ISNULL(buf = ctx_alloc.alloc(sizeof(ObObj) * obj_cnt))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else if (OB_ISNULL(obj_ptr = new (buf) ObObj[obj_cnt])) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(ob_write_obj(ctx_alloc, tmp_obj, obj_ptr[0]))) {
  } else if (OB_FAIL(ob_write_obj(ctx_alloc, tmp_obj, obj_ptr[2]))) {
  } else {
    obj_ptr[1].set_min_value();
    obj_ptr[3].set_max_value();
    ObRowkey start_key(obj_ptr, INV_IDX_ROWKEY_COL_CNT);
    ObRowkey end_key(&obj_ptr[2], INV_IDX_ROWKEY_COL_CNT);
    common::ObTableID inv_table_id = ir_ctdef_->get_inv_idx_scan_ctdef()->ref_table_id_;
    scan_range.table_id_ = inv_table_id;
    scan_range.start_key_.assign(obj_ptr, INV_IDX_ROWKEY_COL_CNT);
    scan_range.end_key_.assign(&obj_ptr[2], INV_IDX_ROWKEY_COL_CNT);
    scan_range.border_flag_.set_inclusive_start();
    scan_range.border_flag_.set_inclusive_end();
  }
  return ret;
}

int ObDASLegacyTRMergeIter::gen_inv_idx_scan_one_range(const ObString &query_token, const ObDocIdExt &doc_id, ObNewRange &scan_range)
{
  int ret = OB_SUCCESS;
  void *buf = nullptr;
  ObObj *obj_ptr = nullptr;
  common::ObArenaAllocator &ctx_alloc = mem_context_->get_arena_allocator();
  constexpr int64_t obj_cnt = INV_IDX_ROWKEY_COL_CNT;
  ObObj tmp_obj;
  tmp_obj.set_string(ObVarcharType, query_token);
  // We need to ensure collation type / level between query text and token column is compatible
  tmp_obj.set_meta_type(ir_ctdef_->search_text_->obj_meta_);

  if (OB_ISNULL(buf = ctx_alloc.alloc(sizeof(ObObj) * obj_cnt))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else if (OB_ISNULL(obj_ptr = new (buf) ObObj[obj_cnt])) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(ob_write_obj(ctx_alloc, tmp_obj, obj_ptr[0]))) {
  } else if (OB_FAIL(doc_id.get_datum().to_obj(obj_ptr[1], ir_ctdef_->inv_scan_domain_id_col_->obj_meta_))) {
  } else {
    ObRowkey row_key(obj_ptr, obj_cnt);
    common::ObTableID inv_table_id = ir_ctdef_->get_inv_idx_scan_ctdef()->ref_table_id_;
    if (OB_FAIL(scan_range.build_range(inv_table_id, row_key))) {
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::do_table_scan()
{
  int ret = OB_SUCCESS;
  if (IS_NOT_INIT) {
    ret = OB_NOT_INIT;
  } else if (use_inline_cache_) {
    return OB_SUCCESS;
  } else {
    if (function_lookup_mode_) {
      // skip the following, which should have been done
    } else if (OB_FAIL(ensure_scan_params_inited())) {
    } else if (OB_FAIL(create_dim_iters())) {
    } else if (OB_FAIL(create_sparse_retrieval_iter())) {
    } else if (OB_FAIL(set_children_iter_rangekey())) {
    }
    if (OB_FAIL(ret)) {
    } else if (OB_UNLIKELY(!check_rangekey_inited_)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (child_scan_started_.size() < static_cast<size_t>(children_cnt_)) {
      child_scan_started_.resize(static_cast<size_t>(children_cnt_), 0);
    }
    const int64_t dim_iter_cnt = taat_mode_ ? 1 : query_tokens_.count();
    const bool has_inv_agg = ir_ctdef_->need_inv_idx_agg();
    for (int64_t i = 0; OB_SUCC(ret) && i < children_cnt_; ++i) {
      if (has_inv_agg && i >= dim_iter_cnt && i < 2 * dim_iter_cnt) {
        // ObTextRetrievalTokenIter estimates token doc counts via access_service->estimate_row_count()
        // using inv_agg_params_[i]->key_ranges_; inv_idx_agg_iter_ itself is never read.
        continue;
      }
      if (0 == child_scan_started_[static_cast<size_t>(i)]) {
        if (OB_FAIL(children_[i]->do_table_scan())) {
        } else {
          child_scan_started_[static_cast<size_t>(i)] = 1;
        }
      } else if (OB_FAIL(children_[i]->rescan())) {
      }
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::reuse_das_iter_scan_param(const ObTabletID &tablet_id,
                                                ObTableScanParam &scan_param)
{
  int ret = OB_SUCCESS;
  const ObTabletID &old_tablet_id = scan_param.tablet_id_;
  scan_param.need_switch_param_ = scan_param.need_switch_param_
      || (old_tablet_id.is_valid() && old_tablet_id != tablet_id);
  if (!scan_param.key_ranges_.empty()) {
    scan_param.key_ranges_.reuse();
  }
  scan_param.tablet_id_ = tablet_id;
  return ret;
}

int ObDASLegacyTRMergeIter::inner_reuse()
{
  int ret = OB_SUCCESS;
  const bool was_inline = use_inline_cache_;
  use_inline_cache_ = false;
  inline_batch_size_ = 0;
  inline_output_pos_ = 0;

  if (IS_NOT_INIT) {
    ret = OB_NOT_INIT;
  } else if (was_inline) {
    // Fast inline path either never created legacy sparse_retrieval_iter_ or did not
    // scan legacy children during this batch (cold-load scans already called reuse()).
    // However, on a partition/tablet switch we MUST update scan params, clear
    // skip_total_doc_cnt_rescan_, and invoke reuse() on every started child so
    // ObDASScanIter / ObTableScanIterator runs reset_for_switch() before rescan().
    const bool doc_cnt_tablet_changed =
        OB_NOT_NULL(total_doc_cnt_scan_param_)
        && total_doc_cnt_scan_param_->tablet_id_.is_valid()
        && total_doc_cnt_scan_param_->tablet_id_ != total_doc_cnt_tablet_id_;
    if (inv_idx_tablet_switched_ || doc_cnt_tablet_changed) {
      skip_total_doc_cnt_rescan_ = false;
      if (OB_NOT_NULL(total_doc_cnt_scan_param_)) {
        if (OB_FAIL(reuse_das_iter_scan_param(total_doc_cnt_tablet_id_, *total_doc_cnt_scan_param_))) {
        }
      }
      for (int64_t i = 0; OB_SUCC(ret) && i < inv_scan_params_.count(); ++i) {
        if (OB_NOT_NULL(inv_scan_params_[i])) {
          if (OB_FAIL(reuse_das_iter_scan_param(inv_idx_tablet_id_, *inv_scan_params_[i]))) {
          }
        }
      }
      for (int64_t i = 0; OB_SUCC(ret) && i < inv_agg_params_.count(); ++i) {
        if (OB_NOT_NULL(inv_agg_params_[i])) {
          if (OB_FAIL(reuse_das_iter_scan_param(inv_idx_tablet_id_, *inv_agg_params_[i]))) {
          }
        }
      }
      for (int64_t i = 0; OB_SUCC(ret) && i < block_max_scan_params_.count(); ++i) {
        if (OB_NOT_NULL(block_max_scan_params_[i])) {
          if (OB_FAIL(reuse_das_iter_scan_param(inv_idx_tablet_id_, *block_max_scan_params_[i]))) {
          }
        }
      }
      const int64_t dim_iter_cnt = taat_mode_ ? 1 : query_tokens_.count();
      const bool has_inv_agg = ir_ctdef_->need_inv_idx_agg();
      for (int64_t i = 0; OB_SUCC(ret) && i < children_cnt_; ++i) {
        if (has_inv_agg && i >= dim_iter_cnt && i < 2 * dim_iter_cnt) {
          continue;
        }
        if (static_cast<size_t>(i) < child_scan_started_.size()
            && 0 != child_scan_started_[static_cast<size_t>(i)]) {
          if (OB_FAIL(children_[i]->reuse())) {
          }
        }
      }
      if (OB_SUCC(ret)) {
        if (OB_NOT_NULL(sparse_retrieval_iter_)) {
          sparse_retrieval_iter_->reuse(true);
        }
        for (int64_t i = 0; i < inv_agg_params_.count(); ++i) {
          if (OB_NOT_NULL(inv_agg_params_[i])) {
            inv_agg_params_[i]->need_switch_param_ = false;
          }
        }
      }
    }
    if (OB_NOT_NULL(mem_context_)) {
      mem_context_->reset_remain_one_page();
    }
    inv_idx_tablet_switched_ = false;
    check_rangekey_inited_ = false;
    return ret;
  } else if (OB_ISNULL(sparse_retrieval_iter_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (query_tokens_.count() > 0) {
    const int64_t dim_iter_cnt = taat_mode_ ? 1 : query_tokens_.count();
    const bool has_inv_agg = ir_ctdef_->need_inv_idx_agg();
    const bool has_total_doc_cnt = (OB_NOT_NULL(total_doc_cnt_scan_param_) && children_cnt_ > 0);
    const bool need_rescan_total_doc_cnt = has_total_doc_cnt
        && (inv_idx_tablet_switched_
            || (total_doc_cnt_scan_param_->tablet_id_.is_valid()
                && total_doc_cnt_scan_param_->tablet_id_ != total_doc_cnt_tablet_id_));
    skip_total_doc_cnt_rescan_ = (has_total_doc_cnt && !need_rescan_total_doc_cnt);
    if (need_rescan_total_doc_cnt) {
      if (OB_FAIL(reuse_das_iter_scan_param(total_doc_cnt_tablet_id_, *total_doc_cnt_scan_param_))) {
      }
    }
    for (int64_t i = 0; OB_SUCC(ret) && i < inv_scan_params_.count(); ++i) {
      if (OB_FAIL(reuse_das_iter_scan_param(inv_idx_tablet_id_, *inv_scan_params_[i]))) {
      }
    }
    for (int64_t i = 0; OB_SUCC(ret) && i < inv_agg_params_.count(); ++i) {
      if (OB_FAIL(reuse_das_iter_scan_param(inv_idx_tablet_id_, *inv_agg_params_[i]))) {
      }
    }
    for (int64_t i = 0; OB_SUCC(ret) && i < block_max_scan_params_.count(); ++i) {
      if (OB_FAIL(reuse_das_iter_scan_param(inv_idx_tablet_id_, *block_max_scan_params_[i]))) {
      }
    }
    for (int64_t i = 0; OB_SUCC(ret) && i < children_cnt_; ++i) {
      if (has_inv_agg && i >= dim_iter_cnt && i < 2 * dim_iter_cnt) {
        continue;
      }
      if (skip_total_doc_cnt_rescan_ && i == children_cnt_ - 1) {
        continue;
      }
      if (static_cast<size_t>(i) < child_scan_started_.size()
          && 0 == child_scan_started_[static_cast<size_t>(i)]) {
        continue;
      }
      if (OB_FAIL(children_[i]->reuse())) {
      }
    }
  }

  if (OB_SUCC(ret)) {
    sparse_retrieval_iter_->reuse(inv_idx_tablet_switched_);
    for (int64_t i = 0; i < inv_agg_params_.count(); ++i) {
      if (OB_NOT_NULL(inv_agg_params_[i])) {
        inv_agg_params_[i]->need_switch_param_ = false;
      }
    }
    inv_idx_tablet_switched_ = false;
  }

  if (OB_NOT_NULL(mem_context_)) {
    mem_context_->reset_remain_one_page();
  }
  check_rangekey_inited_ = false;
  return ret;
}

int ObDASLegacyTRMergeIter::rescan()
{
  int ret = OB_SUCCESS;
  if (IS_NOT_INIT) {
    ret = OB_NOT_INIT;
  } else if (use_inline_cache_) {
    return OB_SUCCESS;
  } else if (OB_ISNULL(sparse_retrieval_iter_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (!function_lookup_mode_ && OB_FAIL(set_children_iter_rangekey())) {
  } else if (OB_UNLIKELY(!check_rangekey_inited_)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    if (child_scan_started_.size() < static_cast<size_t>(children_cnt_)) {
      child_scan_started_.resize(static_cast<size_t>(children_cnt_), 0);
    }
    const int64_t dim_iter_cnt = taat_mode_ ? 1 : query_tokens_.count();
    const bool has_inv_agg = ir_ctdef_->need_inv_idx_agg();
    for (int64_t i = 0; OB_SUCC(ret) && i < children_cnt_; ++i) {
      if (has_inv_agg && i >= dim_iter_cnt && i < 2 * dim_iter_cnt) {
        continue;
      }
      if (skip_total_doc_cnt_rescan_ && i == children_cnt_ - 1) {
        continue;
      }
      if (0 == child_scan_started_[static_cast<size_t>(i)]) {
        if (OB_FAIL(children_[i]->do_table_scan())) {
        } else {
          child_scan_started_[static_cast<size_t>(i)] = 1;
        }
      } else if (OB_FAIL(children_[i]->rescan())) {
      }
    }
  }
  return ret;
}

void ObDASLegacyTRMergeIter::release_inline_buffers()
{
  std::vector<uint64_t>().swap(inline_doc_ids_);
  std::vector<double>().swap(inline_scores_);
  std::vector<uint32_t>().swap(inline_matched_cnt_);
  std::vector<uint8_t>().swap(child_scan_started_);
}

int ObDASLegacyTRMergeIter::inner_release()
{
  int ret = OB_SUCCESS;
  if (OB_NOT_NULL(total_doc_cnt_scan_param_)) {
    total_doc_cnt_scan_param_->destroy_schema_guard();
    total_doc_cnt_scan_param_->snapshot_.reset();
    total_doc_cnt_scan_param_->destroy();
    total_doc_cnt_scan_param_ = nullptr;
  }

  for (int64_t i = 0; i < inv_scan_params_.count(); ++i) {
    if (OB_NOT_NULL(inv_scan_params_[i])) {
      inv_scan_params_[i]->destroy_schema_guard();
      inv_scan_params_[i]->snapshot_.reset();
      inv_scan_params_[i]->destroy();
    }
  }
  inv_scan_params_.reset();

  for (int64_t i = 0; i < inv_agg_params_.count(); ++i) {
    if (OB_NOT_NULL(inv_agg_params_[i])) {
      inv_agg_params_[i]->destroy_schema_guard();
      inv_agg_params_[i]->snapshot_.reset();
      inv_agg_params_[i]->destroy();
    }
  }
  inv_agg_params_.reset();

  for (int64_t i = 0; i < block_max_scan_params_.count(); ++i) {
    if (OB_NOT_NULL(block_max_scan_params_[i])) {
      block_max_scan_params_[i]->destroy_schema_guard();
      block_max_scan_params_[i]->snapshot_.reset();
      block_max_scan_params_[i]->destroy();
    }
  }
  block_max_scan_params_.reset();

  if (OB_NOT_NULL(boolean_compute_node_)) {
    boolean_compute_node_->release();
    boolean_compute_node_ = nullptr;
  }

  if (OB_NOT_NULL(sparse_retrieval_iter_)) {
    sparse_retrieval_iter_->reset();
    sparse_retrieval_iter_ = nullptr;
  }
  dim_iters_.reset();
  dim_iter_ = nullptr;
  if (nullptr != mem_context_) {
    mem_context_->reset_remain_one_page();
    DESTROY_CONTEXT(mem_context_);
    mem_context_ = nullptr;
  }
  query_tokens_.reset();
  dim_weights_.reset();
  myself_allocator_.reset();
  ir_ctdef_ = nullptr;
  ir_rtdef_ = nullptr;
  tx_desc_ = nullptr;
  snapshot_ = nullptr;
  topk_limit_ = 0;
  inv_idx_tablet_switched_ = false;
  is_inited_ = false;
  scan_params_inited_ = false;
  doc_length_est_param_inited_ = false;
  use_inline_cache_ = false;
  inline_batch_size_ = 0;
  inline_output_pos_ = 0;
  release_inline_buffers();
  inline_skip_ = nullptr;
  return ret;
}

int ObDASLegacyTRMergeIter::inner_get_next_row()
{
  int ret = OB_SUCCESS;
  if (IS_NOT_INIT) {
    ret = OB_NOT_INIT;
  } else if (use_inline_cache_) {
    ret = project_inline_result_row();
  } else if (OB_ISNULL(sparse_retrieval_iter_)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    ret = sparse_retrieval_iter_->get_next_row();
  }
  return ret;
}

int ObDASLegacyTRMergeIter::inner_get_next_rows(int64_t &count, int64_t capacity)
{
  int ret = OB_SUCCESS;
  if (IS_NOT_INIT) {
    ret = OB_NOT_INIT;
  } else if (use_inline_cache_) {
    if (OB_UNLIKELY(0 == capacity)) {
      count = 0;
    } else {
      ret = project_inline_results_batch(count, capacity);
    }
  } else if (OB_ISNULL(sparse_retrieval_iter_)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_UNLIKELY(0 == capacity)) {
    count = 0;
  } else {
    ret = sparse_retrieval_iter_->get_next_rows(capacity, count);
  }
  return ret;
}

static int get_query_tokens_by_compacting_repeated_token(ObString &query_str,
                                                         const ObCollationType &cs_type,
                                                         ObArray<ObString> &query_tokens,
                                                         ObArray<double> &boost_values,
                                                         common::ObIAllocator &alloc)
{
  int ret = OB_SUCCESS;
  char split_token_tag = ' ';
  char split_boost_tag = '^';
  hash::ObHashMap<ObString, double> token_map;
  const int64_t ft_word_bkt_cnt = MAX(query_str.length() / 10, 2);
  if (OB_FAIL(token_map.create(ft_word_bkt_cnt, common::ObMemAttr("FTWordMap")))) {
  }
  while (!query_str.empty() && OB_SUCC(ret)) {
    ObString token_str = query_str.split_on(split_token_tag);
    query_str = query_str.trim();
    if (token_str.empty()) {
      token_str = query_str;
      query_str.reset();
    }
    ObString token_key = token_str.split_on(split_boost_tag);
    double boost_value = 1.0;
    if (token_key.empty()) {
      token_key = token_str;
      token_str.reset();
    } else {
      char *boost_str = static_cast<char *>(alloc.alloc(token_str.length() + 1));
      if (OB_ISNULL(boost_str)) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else {
        memcpy(boost_str, token_str.ptr(), token_str.length());
        boost_str[token_str.length()] = '\0';
        char *end_ptr = nullptr;
        boost_value = strtod(boost_str, &end_ptr);
        if (end_ptr != boost_str + token_str.length() || boost_value <= 0.0) {
          ret = OB_NOT_SUPPORTED;
          LOG_USER_ERROR(OB_NOT_SUPPORTED, "invalid field boost");
        }
      }
    }
    double cur_boost = 0;
    if (OB_FAIL(ret)) {
    } else if (OB_FAIL(token_map.get_refactored(token_key, cur_boost))) {
      if (OB_HASH_NOT_EXIST != ret) {
      } else if (OB_FAIL(token_map.set_refactored(token_key, boost_value, 1/*overwrite*/))) {
      }
    } else if (OB_FAIL(token_map.set_refactored(token_key, boost_value + cur_boost, 1/*overwrite*/))) {
    }
  }
  if (OB_FAIL(ret)) {
  } else if (OB_FAIL(query_tokens.reserve(token_map.size()))) {
  } else if (OB_FAIL(boost_values.reserve(token_map.size()))) {
  }
  for (hash::ObHashMap<ObString, double>::const_iterator iter = token_map.begin();
      OB_SUCC(ret) && iter != token_map.end();
      ++iter) {
    const ObString &token = iter->first;
    ObString token_string;
    if (OB_FAIL(common::ObCharset::charset_convert(alloc, token, ObCollationType::CS_TYPE_UTF8MB4_GENERAL_CI, cs_type, token_string, common::ObCharset::CONVERT_FLAG::COPY_STRING_ON_SAME_CHARSET))) {
    } else if (OB_FAIL(query_tokens.push_back(token_string))) {
    } else if (OB_FAIL(boost_values.push_back(iter->second))) {
    }
  }
  return ret;
}

static int get_query_tokens_directly(ObString &query_str,
                                     const ObCollationType &cs_type,
                                     ObArray<ObString> &query_tokens,
                                     ObArray<double> &boost_values,
                                     common::ObIAllocator &alloc)
{
  int ret = OB_SUCCESS;
  char split_token_tag = ' ';
  char split_boost_tag = '^';
  while (!query_str.empty() && OB_SUCC(ret)) {
    ObString token_str = query_str.split_on(split_token_tag);
    query_str = query_str.trim();
    if (token_str.empty()) {
      token_str = query_str;
      query_str.reset();
    }
    ObString token_key = token_str.split_on(split_boost_tag);
    double boost_value = 1.0;
    if (token_key.empty()) {
      token_key = token_str;
      token_str.reset();
    } else {
      char *boost_str = static_cast<char *>(alloc.alloc(token_str.length() + 1));
      if (OB_ISNULL(boost_str)) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else {
        memcpy(boost_str, token_str.ptr(), token_str.length());
        boost_str[token_str.length()] = '\0';
        char *end_ptr = nullptr;
        boost_value = strtod(boost_str, &end_ptr);
        if (end_ptr != boost_str + token_str.length() || boost_value <= 0.0) {
          ret = OB_NOT_SUPPORTED;
          LOG_USER_ERROR(OB_NOT_SUPPORTED, "invalid field boost");
        }
      }
    }
    double cur_boost = 0;
    if (OB_FAIL(ret)) {
    } else {
      ObString token_string;
      if (OB_FAIL(common::ObCharset::charset_convert(alloc, token_key, ObCollationType::CS_TYPE_UTF8MB4_GENERAL_CI, cs_type, token_string, common::ObCharset::CONVERT_FLAG::COPY_STRING_ON_SAME_CHARSET))) {
      } else if (OB_FAIL(query_tokens.push_back(token_string))) {
      } else if (OB_FAIL(boost_values.push_back(boost_value))) {
      }
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::build_query_tokens(const ObDASIRScanCtDef *ir_ctdef,
                                         ObDASIRScanRtDef *ir_rtdef,
                                         common::ObIAllocator &alloc,
                                         ObArray<ObString> &query_tokens,
                                         ObArray<double> &boost_values,
                                         ObFtsEvalNode *&root_node,
                                         bool &has_duplicate_boolean_tokens)
{
  int ret = OB_SUCCESS;
  has_duplicate_boolean_tokens = false;
  ObExpr *search_text = ir_ctdef->search_text_;
  ObEvalCtx *eval_ctx = ir_rtdef->eval_ctx_;
  ObDatum *search_text_datum = nullptr;
  if (OB_ISNULL(search_text) || OB_ISNULL(eval_ctx)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (query_tokens.count() != 0 || boost_values.count() != 0) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(search_text->eval(*eval_ctx, search_text_datum))) {
  } else if (0 == search_text_datum->len_) {
    // empty query text
  } else if (OB_NOT_NULL(ir_ctdef->field_boost_expr_)) {
    const ObString &search_text_string = search_text_datum->get_string();
    const ObCollationType &cs_type = search_text->datum_meta_.cs_type_;
    const ObCollationType dst_type = ObCollationType::CS_TYPE_UTF8MB4_GENERAL_CI;

    ObString str_dest;
    if (cs_type != dst_type) {
      ObString tmp_out;
      if (OB_FAIL(ObCharset::tolower(cs_type, search_text_string, tmp_out, alloc))) {
      } else if (OB_FAIL(common::ObCharset::charset_convert(alloc, tmp_out, cs_type, dst_type, str_dest))) {
      }
    } else if (OB_FAIL(ObCharset::tolower(cs_type, search_text_string, str_dest, alloc))){
    }
    if (OB_FAIL(ret)) {
    } else {
      const bool compact_repeated_token = ir_rtdef->minimum_should_match_ <= 1;
      ObString query_str = str_dest.trim();
      if (compact_repeated_token && OB_FAIL(get_query_tokens_by_compacting_repeated_token(query_str, cs_type, query_tokens, boost_values, alloc))) {
      } else if (!compact_repeated_token && OB_FAIL(get_query_tokens_directly(query_str, cs_type, query_tokens, boost_values, alloc))) {
      }
    }
  } else if (BOOLEAN_MODE == ir_ctdef->mode_flag_) {
    const ObString &search_text_string = search_text_datum->get_string();
    const ObCollationType &cs_type = search_text->datum_meta_.cs_type_;
    const ObCollationType dst_type = ObCollationType::CS_TYPE_UTF8MB4_GENERAL_CI;

    ObString str_dest;
    if (cs_type != dst_type) {
      ObString tmp_out;
      if (OB_FAIL(ObCharset::tolower(cs_type, search_text_string, tmp_out, alloc))) {
      } else if (OB_FAIL(common::ObCharset::charset_convert(alloc, tmp_out, cs_type, dst_type, str_dest))) {
      }
    } else if (OB_FAIL(ObCharset::tolower(cs_type, search_text_string, str_dest, alloc))){
    }

    void *buf = nullptr;
    FtsParserResult *fts_parser;
    if (OB_FAIL(ret)) {
    } else if (OB_ISNULL(buf = (&alloc)->alloc(sizeof(FtsParserResult)))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else {
      fts_parser = static_cast<FtsParserResult *>(buf);
    }

    if (OB_FAIL(ret)) {
    } else if (OB_ISNULL(buf = (&alloc)->alloc(str_dest.length() + 1))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else {
      MEMSET(buf, 0, str_dest.length() + 1);
      MEMCPY(buf, str_dest.ptr(), str_dest.length());
    }

    if (OB_FAIL(ret)) {
    } else if (FALSE_IT(fts_parse_docment(static_cast<char *>(buf), str_dest.length(), &alloc, fts_parser))) {
    } else if (FTS_OK != fts_parser->ret_) {
      if (FTS_ERROR_MEMORY == fts_parser->ret_) {
        ret = OB_ALLOCATE_MEMORY_FAILED;
      } else if (FTS_ERROR_SYNTAX == fts_parser->ret_) {
        ret = OB_ERR_PARSER_SYNTAX;
      } else if (FTS_ERROR_OTHER == fts_parser->ret_) {
        ret = OB_ERR_UNEXPECTED;
      }
    } else if (OB_ISNULL(fts_parser->root_)) {
      // do nothing
    } else {
      FtsNode *node = fts_parser->root_;
      ObFtsEvalNode *parant_node =nullptr;
      hash::ObHashMap<ObString, int32_t> tokens_map;
      const int64_t ft_word_bkt_cnt = MAX(search_text_string.length() / 10, 2);
      if (OB_FAIL(tokens_map.create(ft_word_bkt_cnt, common::ObMemAttr("FTWordMap")))) {
      } else if (OB_FAIL(ObFtsEvalNode::fts_boolean_node_create(parant_node, node, cs_type, alloc, query_tokens, tokens_map, has_duplicate_boolean_tokens))) {
      } else {
        root_node = parant_node;
      }
    }
  } else {
    // TODO: FTParseHelper currently does not support deduplicate tokens
    //       We should abstract such universal analyse functors into utility structs
    const ObString &search_text_string = search_text_datum->get_string();
    const ObString &parser_name = ir_ctdef->get_inv_idx_scan_ctdef()->table_param_.get_parser_name();
    const ObString &parser_properties = ir_ctdef->get_inv_idx_scan_ctdef()->table_param_.get_parser_property();

    const ObObjMeta &meta = search_text->obj_meta_;
    int64_t doc_length = 0;
    storage::ObFTParseHelper tokenize_helper;
    common::ObSEArray<ObFTWord, 16> tokens;
    hash::ObHashMap<ObFTWord, int64_t> token_map;
    const int64_t ft_word_bkt_cnt = MAX(search_text_string.length() / 10, 2);
    if (OB_FAIL(tokenize_helper.init(&alloc, parser_name, parser_properties))) {
    } else if (OB_FAIL(token_map.create(ft_word_bkt_cnt, common::ObMemAttr("FTWordMap")))) {
    } else if (OB_FAIL(tokenize_helper.segment(
                           meta,
                           search_text_string.ptr(),
                           search_text_string.length(),
                           doc_length,
                           token_map))) {
    } else {
      for (hash::ObHashMap<ObFTWord, int64_t>::const_iterator iter = token_map.begin();
          OB_SUCC(ret) && iter != token_map.end();
          ++iter) {
        const ObFTWord &token = iter->first;
        ObString token_string;
        if (OB_FAIL(ob_write_string(alloc, token.get_word().get_string(), token_string))) {
        } else if (OB_FAIL(query_tokens.push_back(token_string))) {
        }
      }
    }
  }
  return ret;
}

int ObDASLegacyTRMergeIter::init_topk_limit()
{
  int ret = OB_SUCCESS;
  topk_limit_ = 0;
  ObExpr *topk_limit_expr = ir_ctdef_->topk_limit_expr_;
  ObExpr *topk_offset_expr = ir_ctdef_->topk_offset_expr_;
  if (OB_UNLIKELY(!topk_mode_)) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    int64_t limit = 0;
    int64_t offset = 0;
    ObDatum *topk_limit_datum = nullptr;
    ObDatum *topk_offset_datum = nullptr;
    if (OB_FAIL(topk_limit_expr->eval(*ir_rtdef_->eval_ctx_, topk_limit_datum))) {
    } else if (nullptr != topk_offset_expr && OB_FAIL(topk_offset_expr->eval(*ir_rtdef_->eval_ctx_, topk_offset_datum))) {
    } else {
      limit = (topk_limit_datum->is_null() || topk_limit_datum->get_int() < 0) ? 0 : topk_limit_datum->get_int();
      if (nullptr != topk_offset_datum) {
        offset = (topk_offset_datum->is_null() || topk_offset_datum->get_int() < 0) ? 0 : topk_offset_datum->get_int();
      }
      topk_limit_ = limit + offset;
    }
  }
  return ret;
}

namespace
{

class ObDASLegacyTextRetrievalEngine final
    : public ObIDASTextRetrievalEngine
{
public:
  explicit ObDASLegacyTextRetrievalEngine(common::ObIAllocator &allocator)
    : allocator_(&allocator), iter_(nullptr)
  {}
  ~ObDASLegacyTextRetrievalEngine() override = default;

  int init(ObDASTRMergeIterParam &param) override
  {
    int ret = OB_SUCCESS;
    void *buffer = nullptr;
    if (OB_NOT_NULL(iter_)) {
      ret = OB_INIT_TWICE;
    } else if (OB_ISNULL(buffer = allocator_->alloc(
        sizeof(ObDASLegacyTRMergeIter)))) {
      ret = OB_ALLOCATE_MEMORY_FAILED;
    } else {
      iter_ = new (buffer) ObDASLegacyTRMergeIter();
      if (OB_FAIL(iter_->init(param))) {
      }
    }
    return ret;
  }

  int bind_source_tree(
      ObDASIter **children,
      const uint32_t child_count) override
  {
    int ret = OB_SUCCESS;
    if (OB_ISNULL(iter_)
        || (0 == child_count && nullptr != children)
        || (child_count > 0 && nullptr == children)) {
      ret = OB_INVALID_ARGUMENT;
    } else {
      iter_->get_children() = children;
      iter_->set_children_cnt(child_count);
    }
    return ret;
  }

  int set_related_tablet_ids(
      const ObDASFTSTabletID &related_tablet_ids) override
  {
    return OB_ISNULL(iter_)
        ? OB_NOT_INIT
        : iter_->set_related_tablet_ids(related_tablet_ids);
  }

  int do_table_scan() override
  {
    return OB_ISNULL(iter_) ? OB_NOT_INIT : iter_->do_table_scan();
  }

  int reuse() override
  {
    return OB_ISNULL(iter_) ? OB_NOT_INIT : iter_->reuse();
  }

  int rescan() override
  {
    return OB_ISNULL(iter_) ? OB_NOT_INIT : iter_->rescan();
  }

  int get_next_row() override
  {
    return OB_ISNULL(iter_) ? OB_NOT_INIT : iter_->get_next_row();
  }

  int get_next_rows(int64_t &count, const int64_t capacity) override
  {
    count = 0;
    return OB_ISNULL(iter_)
        ? OB_NOT_INIT : iter_->get_next_rows(count, capacity);
  }

  int set_lookup_keys(
      const common::ObIArray<std::pair<ObDocIdExt, int>> &virtual_rangekeys,
      const int64_t batch_size) override
  {
    return OB_ISNULL(iter_)
        ? OB_NOT_INIT
        : iter_->set_children_iter_rangekey(
            virtual_rangekeys, batch_size);
  }

  bool is_taat_mode() const override
  {
    return OB_NOT_NULL(iter_) && iter_->is_taat_mode();
  }

  int get_query_max_score(double &score) override
  {
    score = 0.0;
    return OB_ISNULL(iter_)
        ? OB_NOT_INIT : iter_->get_query_max_score(score);
  }

  void destroy() override
  {
    common::ObIAllocator *allocator = allocator_;
    if (OB_NOT_NULL(iter_)) {
      // The facade owns the DAS tree.  Release physical state while dynamic
      // dispatch still sees the legacy derived type, but never recurse into
      // or destruct the borrowed children.
      iter_->set_children_cnt(0);
      iter_->get_children() = nullptr;
      if (iter_->is_inited()) {
        const int ret = iter_->release();
        if (OB_SUCCESS != ret) {
        }
      } else {
        iter_->release_inline_buffers();
      }
      // NOTE: Do NOT call iter_->~ObDASLegacyTRMergeIter(): ~ObDASIter()
      // unconditionally invokes release() -> pure-virtual inner_release().
      allocator->free(iter_);
      iter_ = nullptr;
    }
    this->~ObDASLegacyTextRetrievalEngine();
    allocator->free(this);
  }

private:
  common::ObIAllocator *allocator_;
  ObDASLegacyTRMergeIter *iter_;
  DISALLOW_COPY_AND_ASSIGN(ObDASLegacyTextRetrievalEngine);
};

int create_legacy_text_retrieval_engine(
    common::ObIAllocator &allocator,
    ObIDASTextRetrievalEngine *&engine)
{
  int ret = OB_SUCCESS;
  void *buffer = nullptr;
  engine = nullptr;
  if (OB_ISNULL(buffer = allocator.alloc(
      sizeof(ObDASLegacyTextRetrievalEngine)))) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else {
    engine = new (buffer) ObDASLegacyTextRetrievalEngine(allocator);
  }
  return ret;
}

int build_legacy_text_retrieval_query(
    const ObDASIRScanCtDef *ir_ctdef,
    ObDASIRScanRtDef *ir_rtdef,
    common::ObIAllocator &allocator,
    ObArray<ObString> &query_tokens,
    ObArray<double> &boost_values,
    ObFtsEvalNode *&root_node,
    bool &has_duplicate_boolean_tokens)
{
  return ObDASLegacyTRMergeIter::build_query_tokens(
      ir_ctdef, ir_rtdef, allocator, query_tokens, boost_values, root_node,
      has_duplicate_boolean_tokens);
}

struct ObDASLegacyTextRetrievalRegistration
{
  ObDASLegacyTextRetrievalRegistration()
    : ret_(install_legacy_das_text_retrieval_engine())
  {}

  int ret_;
};

// This object is force-retained by the final composition target.  If it is
// absent, the query dispatcher fails closed with OB_NOT_INIT.
ObDASLegacyTextRetrievalRegistration g_text_retrieval_registration;

bool lookup_rowkey_doc_cache_hook(
    const common::ObTabletID &tablet_id,
    int64_t schema_version,
    const share::SCN &query_scn,
    const transaction::ObTxDesc *tx_desc,
    const common::ObIArray<common::ObNewRange> &ranges,
    uint64_t *out_doc_ids,
    ObDASRowkeyDocCacheState &pre_state)
{
  pre_state.reset();
  storage::ObTabletQuiescentState state;
  if (!storage::ObTabletQuiescentInspector::inspect_tablet_for_read(
          tablet_id, query_scn, tx_desc, state)) {
    return false;
  }
  pre_state.valid_ = true;
  pre_state.ls_id_ = state.ls_id.id();
  pre_state.tablet_sig_ = state.tablet_sig;
  pre_state.max_commit_scn_val_ = state.max_commit_scn.is_valid()
      ? state.max_commit_scn.get_val_for_sql() : 0ULL;
  return storage::ObFtsTabletCacheMgr::get_instance().lookup_rowkey_docs(
      state.ls_id, tablet_id, schema_version, state, ranges, out_doc_ids);
}

void populate_rowkey_doc_cache_hook(
    const common::ObTabletID &tablet_id,
    int64_t schema_version,
    const share::SCN &query_scn,
    const transaction::ObTxDesc *tx_desc,
    const ObDASRowkeyDocCacheState &pre_state,
    const common::ObIArray<common::ObNewRange> &ranges,
    const uint64_t *doc_ids,
    int64_t count)
{
  if (!pre_state.valid_ || count <= 0) {
    return;
  }
  storage::ObTabletQuiescentState post_state;
  if (!storage::ObTabletQuiescentInspector::inspect_tablet_for_read(
          tablet_id, query_scn, tx_desc, post_state)) {
    return;
  }
  const uint64_t post_scn_val = post_state.max_commit_scn.is_valid()
      ? post_state.max_commit_scn.get_val_for_sql() : 0ULL;
  if (post_state.ls_id.id() != pre_state.ls_id_
      || post_state.tablet_sig != pre_state.tablet_sig_
      || post_scn_val != pre_state.max_commit_scn_val_) {
    return;
  }
  storage::ObFtsTabletCacheMgr::get_instance().populate_rowkey_docs(
      post_state.ls_id, tablet_id, schema_version, post_state, ranges, doc_ids, count);
}

} // namespace

int install_legacy_das_text_retrieval_engine()
{
  install_das_rowkey_doc_cache_hooks(
      lookup_rowkey_doc_cache_hook,
      populate_rowkey_doc_cache_hook);
  return install_das_text_retrieval_engine_factory(
      create_legacy_text_retrieval_engine,
      build_legacy_text_retrieval_query);
}

} // namespace sql
} // namespace oceanbase
