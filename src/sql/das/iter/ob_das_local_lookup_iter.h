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

#ifndef OBDEV_SRC_SQL_DAS_ITER_OB_DAS_LOCAL_LOOKUP_ITER_H_
#define OBDEV_SRC_SQL_DAS_ITER_OB_DAS_LOCAL_LOOKUP_ITER_H_

#include "sql/das/iter/ob_das_lookup_iter.h"
#include "data_plane/access/ob_table_scan_param.h"

namespace oceanbase
{
using namespace common;
namespace sql
{

struct ObDASLocalLookupIterParam : public ObDASLookupIterParam
{
public:
  ObDASLocalLookupIterParam()
    : ObDASLookupIterParam(false /*local lookup*/),
      trans_desc_(nullptr),
      snapshot_(nullptr)
  {}
  transaction::ObTxDesc *trans_desc_;
  transaction::ObTxReadSnapshot *snapshot_;
  virtual bool is_valid() const override
  {
    return true;
  }
};

class ObDASScanCtDef;
class ObDASScanRtDef;
class ObDASFuncLookupIter;
class ObDASLocalLookupIter : public ObDASLookupIter
{
public:
  ObDASLocalLookupIter(const ObDASIterType type = ObDASIterType::DAS_ITER_LOCAL_LOOKUP)
    : ObDASLookupIter(type),
      trans_info_array_(),
      lookup_param_(),
      lookup_tablet_id_(),
      trans_desc_(nullptr),
      snapshot_(nullptr),
      is_first_lookup_(true),
      skip_lookup_filters_when_prefilter_(false),
      applied_skip_lookup_filters_(false),
      vid_rowkey_cache_enabled_(false),
      vid_rowkey_cache_batch_ok_(false),
      vid_rowkey_cache_hnsw_iter_(nullptr),
      vid_rowkey_main_rk_cnt_(0),
      cached_vids_(),
      cached_rks_(),
      cached_rk_cursor_(0)
  {}
  virtual ~ObDASLocalLookupIter() {}

  storage::ObTableScanParam &get_lookup_param() { return lookup_param_; }
  void set_tablet_id(const ObTabletID &tablet_id) { lookup_tablet_id_ = tablet_id; }
  void set_skip_lookup_filters_when_prefilter(bool skip) { skip_lookup_filters_when_prefilter_ = skip; }
  void enable_vid_rowkey_cache(const ObDASHNSWScanIter *hnsw_iter, const int64_t main_rk_cnt)
  {
    vid_rowkey_cache_enabled_ = (nullptr != hnsw_iter && main_rk_cnt > 0);
    vid_rowkey_cache_batch_ok_ = vid_rowkey_cache_enabled_;
    vid_rowkey_cache_hnsw_iter_ = hnsw_iter;
    vid_rowkey_main_rk_cnt_ = main_rk_cnt;
  }
  int init_scan_param(storage::ObTableScanParam &param, const ObDASScanCtDef *ctdef, ObDASScanRtDef *rtdef);

protected:
  virtual int inner_init(ObDASIterParam &param) override;
  virtual int inner_reuse() override;
  virtual int inner_release() override;
  virtual int do_table_scan() override;
  virtual int rescan() override;
  virtual void reset_lookup_state() override;

  virtual int add_rowkey() override;
  virtual int add_rowkeys(int64_t count) override;
  virtual int do_index_lookup() override;
  virtual int check_index_lookup() override;
  virtual int try_vid_cache_lookup(bool &cache_hit) override;
  virtual int get_next_vid_cache_row() override;
  virtual int get_next_vid_cache_rows(int64_t &count, int64_t capacity) override;
protected:
  int init_rowkey_exprs_for_compat();

protected:
  ObSEArray<ObDatum *, 4> trans_info_array_;
   // Local lookup das task could rescan multiple times during execution.
  storage::ObTableScanParam lookup_param_;
  ObTabletID lookup_tablet_id_;
  transaction::ObTxDesc *trans_desc_;
  transaction::ObTxReadSnapshot *snapshot_;
  bool is_first_lookup_;
  bool skip_lookup_filters_when_prefilter_;
  bool applied_skip_lookup_filters_;
  bool vid_rowkey_cache_enabled_;
  bool vid_rowkey_cache_batch_ok_;
  const ObDASHNSWScanIter *vid_rowkey_cache_hnsw_iter_;
  int64_t vid_rowkey_main_rk_cnt_;
  ObSEArray<int64_t, 64> cached_vids_;
  ObSEArray<common::ObRowkey *, 64> cached_rks_;
  int64_t cached_rk_cursor_;
};

}  // namespace sql
}  // namespace oceanbase


#endif /* OBDEV_SRC_SQL_DAS_ITER_OB_DAS_LOOKUP_ITER_H_ */
