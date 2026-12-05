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

#undef USING_LOG_PREFIX
#define USING_LOG_PREFIX SHARE

#include "observer/vector_index/ob_vid_rowkey_cache.h"
#include <algorithm>
#include "lib/allocator/page_arena.h"
#include "lib/time/ob_time_utility.h"
#include "share/rc/ob_server_runtime.h"
#include "share/schema/ob_multi_version_schema_service.h"
#include "share/schema/ob_schema_getter_guard.h"
#include "data_plane/access/ob_table_param.h"
#include "query/engine/basic/ob_pushdown_filter.h"
#include "share/schema/ob_table_schema.h"
#include "storage/access/ob_table_scan_iterator.h"
#include "storage/ls/ob_ls.h"
#include "storage/tx_storage/ob_access_service.h"
#include "storage/tx_storage/ob_ls_service.h"

namespace oceanbase
{
namespace share
{
using namespace common;

static inline uint64_t vid_rk_splitmix64(uint64_t x)
{
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

static inline uint64_t vid_rk_next_pow2(uint64_t n)
{
  uint64_t p = 16;
  while (p < n && p < (1ULL << 30)) {
    p <<= 1;
  }
  return p;
}

void ObVidRowkeySnapshot::dec_ref_and_release()
{
  if (0 == ATOMIC_SAF(&ref_cnt_, 1)) {
    if (OB_NOT_NULL(vids_)) {
      ob_free(vids_);
      vids_ = nullptr;
    }
    if (OB_NOT_NULL(rk_objs_)) {
      ob_free(rk_objs_);
      rk_objs_ = nullptr;
    }
    if (OB_NOT_NULL(payload_arena_)) {
      ob_free(payload_arena_);
      payload_arena_ = nullptr;
    }
    if (OB_NOT_NULL(dense_vid_map_)) {
      ob_free(dense_vid_map_);
      dense_vid_map_ = nullptr;
    }
    if (OB_NOT_NULL(vid_hash_buckets_)) {
      ob_free(vid_hash_buckets_);
      vid_hash_buckets_ = nullptr;
    }
    if (OB_NOT_NULL(rk_hash_buckets_)) {
      ob_free(rk_hash_buckets_);
      rk_hash_buckets_ = nullptr;
    }
    this->~ObVidRowkeySnapshot();
    ob_free(this);
  }
}

uint64_t ObVidRowkeySnapshot::hash_rowkey_objs(const ObObj *objs,
                                               const int64_t rk_col_cnt,
                                               const ObObjMeta *metas,
                                               const bool fast_int_rk)
{
  uint64_t h = 0x517cc1b727220a95ULL;
  if (fast_int_rk) {
    for (int64_t r = 0; r < rk_col_cnt; ++r) {
      const uint64_t v = ob_is_int_tc(objs[r].get_type())
          ? static_cast<uint64_t>(objs[r].get_int())
          : objs[r].get_uint64();
      h = vid_rk_splitmix64(h ^ vid_rk_splitmix64(v));
    }
  } else {
    for (int64_t r = 0; r < rk_col_cnt; ++r) {
      if (objs[r].is_string_type()) {
        h = vid_rk_splitmix64(h ^ objs[r].varchar_hash(metas[r].get_collation_type(), h));
      } else {
        uint64_t col_h = 0;
        (void)objs[r].hash(col_h, h);
        h = vid_rk_splitmix64(h ^ col_h);
      }
    }
  }
  return h;
}

bool ObVidRowkeySnapshot::rowkey_objs_equal(const ObObj *a,
                                            const ObObj *b,
                                            const int64_t rk_col_cnt,
                                            const ObObjMeta *metas,
                                            const bool fast_int_rk)
{
  if (fast_int_rk) {
    for (int64_t r = 0; r < rk_col_cnt; ++r) {
      const ObObjType ta = a[r].get_type();
      if (ta != b[r].get_type()) {
        return false;
      }
      if (ob_is_int_tc(ta)) {
        if (a[r].get_int() != b[r].get_int()) {
          return false;
        }
      } else if (a[r].get_uint64() != b[r].get_uint64()) {
        return false;
      }
    }
    return true;
  }
  for (int64_t r = 0; r < rk_col_cnt; ++r) {
    if (a[r].get_type() != b[r].get_type()) {
      return false;
    }
    int cmp = 0;
    if (a[r].is_string_type()) {
      if (OB_SUCCESS != a[r].compare(b[r], metas[r].get_collation_type(), cmp) || 0 != cmp) {
        return false;
      }
    } else {
      if (OB_SUCCESS != a[r].compare(b[r], cmp) || 0 != cmp) {
        return false;
      }
    }
  }
  return true;
}

bool ObVidRowkeySnapshot::lookup_rowkey_by_vid(const int64_t vid, const ObObj *&out_objs) const
{
  out_objs = nullptr;
  if (row_cnt_ <= 0) {
    return false;
  }
  int32_t row_idx = -1;
  if (OB_NOT_NULL(dense_vid_map_)) {
    if (vid >= min_vid_) {
      const uint64_t off = static_cast<uint64_t>(vid - min_vid_);
      if (off < dense_span_) {
        row_idx = dense_vid_map_[off];
      }
    }
  } else if (OB_NOT_NULL(vid_hash_buckets_)) {
    uint64_t slot = vid_rk_splitmix64(static_cast<uint64_t>(vid)) & vid_hash_mask_;
    while (true) {
      const int32_t idx = vid_hash_buckets_[slot];
      if (idx < 0) {
        break;
      }
      if (vids_[idx] == vid) {
        row_idx = idx;
        break;
      }
      slot = (slot + 1) & vid_hash_mask_;
    }
  }
  if (row_idx >= 0 && row_idx < row_cnt_) {
    out_objs = rk_objs_ + static_cast<int64_t>(row_idx) * rk_col_cnt_;
    return true;
  }
  return false;
}

bool ObVidRowkeySnapshot::lookup_vid_by_rowkey(const ObRowkey &rk, int64_t &out_vid) const
{
  out_vid = 0;
  if (row_cnt_ <= 0 || rk.get_obj_cnt() != rk_col_cnt_ || OB_ISNULL(rk.ptr())
      || OB_ISNULL(rk_hash_buckets_)) {
    return false;
  }
  const ObObj *q_objs = rk.ptr();
  for (int64_t r = 0; r < rk_col_cnt_; ++r) {
    if (q_objs[r].get_type() != rk_metas_[r].get_type()) {
      return false;
    }
  }
  const uint64_t h = hash_rowkey_objs(q_objs, rk_col_cnt_, rk_metas_, fast_int_rk_);
  uint64_t slot = h & rk_hash_mask_;
  while (true) {
    const int32_t idx = rk_hash_buckets_[slot];
    if (idx < 0) {
      return false;
    }
    const ObObj *cand = rk_objs_ + static_cast<int64_t>(idx) * rk_col_cnt_;
    if (rowkey_objs_equal(q_objs, cand, rk_col_cnt_, rk_metas_, fast_int_rk_)) {
      out_vid = vids_[idx];
      return true;
    }
    slot = (slot + 1) & rk_hash_mask_;
  }
}

void ObVidRowkeyCacheMgr::destroy()
{
  ObSEArray<Entry *, 16> to_free;
  {
    TCWLockGuard wr_guard(entries_lock_);
    for (int64_t i = 0; i < entries_.count(); ++i) {
      if (OB_NOT_NULL(entries_.at(i))) {
        (void)to_free.push_back(entries_.at(i));
      }
    }
    entries_.reset();
    ATOMIC_STORE(&total_bytes_, 0);
  }
  for (int64_t i = 0; i < to_free.count(); ++i) {
    Entry *e = to_free.at(i);
    if (OB_NOT_NULL(e->snap_)) {
      e->snap_->dec_ref_and_release();
      e->snap_ = nullptr;
    }
    e->~Entry();
    ob_free(e);
  }
}

void ObVidRowkeyCacheMgr::evict_by_tablet_id(const ObTabletID &tablet_id)
{
  if (!tablet_id.is_valid()) {
    return;
  }
  ObSEArray<ObVidRowkeySnapshot *, 4> snaps_to_release;
  {
    TCWLockGuard wr_guard(entries_lock_);
    for (int64_t i = 0; i < entries_.count(); ++i) {
      Entry *e = entries_.at(i);
      if (OB_NOT_NULL(e)
          && (e->vid_rowkey_tablet_id_ == tablet_id || e->rowkey_vid_tablet_id_ == tablet_id)) {
        TCWLockGuard snap_wr(e->snap_lock_);
        if (OB_NOT_NULL(e->snap_)) {
          ATOMIC_SAF(&total_bytes_, e->snap_->approx_bytes_);
          (void)snaps_to_release.push_back(e->snap_);
          e->snap_ = nullptr;
        }
        ATOMIC_STORE(&e->oversized_sig_, 0);
      }
    }
  }
  for (int64_t i = 0; i < snaps_to_release.count(); ++i) {
    snaps_to_release.at(i)->dec_ref_and_release();
  }
}

void ObVidRowkeyCacheMgr::enforce_global_memory_cap_locked(const Entry *keep_entry)
{
  while (ATOMIC_LOAD(&total_bytes_) > MAX_GLOBAL_BYTES) {
    Entry *victim = nullptr;
    int64_t oldest_ts = INT64_MAX;
    for (int64_t i = 0; i < entries_.count(); ++i) {
      Entry *e = entries_.at(i);
      if (OB_NOT_NULL(e) && e != keep_entry && OB_NOT_NULL(e->snap_)) {
        const int64_t ts = ATOMIC_LOAD(&e->last_access_ts_);
        if (ts < oldest_ts) {
          oldest_ts = ts;
          victim = e;
        }
      }
    }
    if (OB_ISNULL(victim)) {
      break;
    }
    ObVidRowkeySnapshot *old_snap = nullptr;
    {
      TCWLockGuard snap_wr(victim->snap_lock_);
      old_snap = victim->snap_;
      victim->snap_ = nullptr;
    }
    if (OB_NOT_NULL(old_snap)) {
      ATOMIC_SAF(&total_bytes_, old_snap->approx_bytes_);
      old_snap->dec_ref_and_release();
    }
  }
}

int ObVidRowkeyCacheMgr::get_or_create_entry(
    const uint64_t ls_id,
    const ObTabletID &vid_rowkey_tablet_id,
    const ObTabletID &rowkey_vid_tablet_id,
    const int64_t schema_version,
    Entry *&out_entry)
{
  int ret = OB_SUCCESS;
  out_entry = nullptr;
  {
    TCRLockGuard rd_guard(entries_lock_);
    for (int64_t i = 0; i < entries_.count(); ++i) {
      Entry *e = entries_.at(i);
      if (OB_NOT_NULL(e)
          && e->ls_id_ == ls_id
          && e->vid_rowkey_tablet_id_ == vid_rowkey_tablet_id
          && e->rowkey_vid_tablet_id_ == rowkey_vid_tablet_id
          && e->schema_version_ == schema_version) {
        out_entry = e;
        break;
      }
    }
  }
  if (OB_NOT_NULL(out_entry)) {
    return OB_SUCCESS;
  }

  ObSEArray<ObVidRowkeySnapshot *, 4> stale_snaps;
  {
    TCWLockGuard wr_guard(entries_lock_);
    for (int64_t i = 0; i < entries_.count(); ++i) {
      Entry *e = entries_.at(i);
      if (OB_ISNULL(e)) {
        continue;
      }
      if (e->ls_id_ == ls_id
          && e->vid_rowkey_tablet_id_ == vid_rowkey_tablet_id
          && e->rowkey_vid_tablet_id_ == rowkey_vid_tablet_id) {
        if (e->schema_version_ == schema_version) {
          out_entry = e;
        } else {
          // Schema version advanced for this tablet pair: reclaim old schema snapshot memory.
          TCWLockGuard snap_wr(e->snap_lock_);
          if (OB_NOT_NULL(e->snap_)) {
            ATOMIC_SAF(&total_bytes_, e->snap_->approx_bytes_);
            (void)stale_snaps.push_back(e->snap_);
            e->snap_ = nullptr;
          }
        }
      }
    }
    if (OB_ISNULL(out_entry)) {
      if (entries_.count() >= 4096) {
        // Bound metadata entries under extreme DDL churn; fail closed.
      } else {
        void *mem = ob_malloc(sizeof(Entry), ObMemAttr("VidRkEntry"));
        if (OB_ISNULL(mem)) {
          ret = OB_ALLOCATE_MEMORY_FAILED;
        } else {
          Entry *e = new (mem) Entry();
          e->ls_id_ = ls_id;
          e->vid_rowkey_tablet_id_ = vid_rowkey_tablet_id;
          e->rowkey_vid_tablet_id_ = rowkey_vid_tablet_id;
          e->schema_version_ = schema_version;
          if (OB_FAIL(entries_.push_back(e))) {
            e->~Entry();
            ob_free(e);
          } else {
            out_entry = e;
          }
        }
      }
    }
  }
  for (int64_t i = 0; i < stale_snaps.count(); ++i) {
    stale_snaps.at(i)->dec_ref_and_release();
  }
  return ret;
}

int ObVidRowkeyCacheMgr::build_snapshot_from_storage(
    const ObTabletID &vid_rowkey_tablet_id,
    const ObTabletID &rowkey_vid_tablet_id,
    const uint64_t vid_rowkey_table_id,
    const int64_t schema_version,
    const SCN &query_scn,
    const transaction::ObTxDesc *tx_desc,
    const int64_t main_rowkey_cnt,
    const storage::ObTabletQuiescentState &before_state,
    ObVidRowkeySnapshot *&out_snap,
    bool &is_oversized)
{
  int ret = OB_SUCCESS;
  out_snap = nullptr;
  is_oversized = false;
  if (main_rowkey_cnt <= 0 || main_rowkey_cnt > ObVidRowkeySnapshot::MAX_RK_COLS
      || OB_INVALID_ID == vid_rowkey_table_id) {
    return OB_SUCCESS;
  }

  storage::ObLSService *ls_service = ::oceanbase::share::server_service<storage::ObLSService>();
  storage::ObAccessService *oas = ::oceanbase::share::server_service<storage::ObAccessService>();
  if (OB_ISNULL(ls_service) || OB_ISNULL(oas)) {
    return OB_SUCCESS;
  }

  ObArenaAllocator tmp_alloc("VidRkBuild", OB_MALLOC_NORMAL_BLOCK_SIZE);
  storage::ObLS *ls = nullptr;
  storage::ObTabletHandle tablet_handle;
  schema::ObSchemaGetterGuard schema_guard;
  const schema::ObTableSchema *table_schema = nullptr;
  const schema::ObTableSchema *data_table_schema = nullptr;
  ObSEArray<uint64_t, 8> column_ids;
  ObSEArray<uint64_t, 8> rk_col_ids;
  schema::ObTableParam table_param(tmp_alloc);
  storage::ObTableScanParam scan_param;
  ObNewRowIterator *scan_iter = nullptr;

  if (OB_FAIL(ls_service->get_ls(ls)) || OB_ISNULL(ls)) {
    return OB_SUCCESS;
  } else if (OB_FAIL(ls->get_tablet_with_timeout(
                 vid_rowkey_tablet_id, tablet_handle, 0,
                 storage::ObMDSGetTabletMode::READ_READABLE_COMMITED, query_scn))
             || OB_ISNULL(tablet_handle.get_obj())) {
    return OB_SUCCESS;
  } else if (OB_FAIL(schema::ObMultiVersionSchemaService::get_instance().get_runtime_schema_guard(schema_guard))) {
    return OB_SUCCESS;
  } else if (OB_FAIL(schema_guard.get_table_schema(vid_rowkey_table_id, table_schema))
             || OB_ISNULL(table_schema)) {
    return OB_SUCCESS;
  } else if (!table_schema->is_vec_vid_rowkey_type()
             || table_schema->get_schema_version() != schema_version
             || 1 != table_schema->get_rowkey_column_num()) {
    return OB_SUCCESS;
  } else if (OB_FAIL(schema_guard.get_table_schema(table_schema->get_data_table_id(), data_table_schema))
             || OB_ISNULL(data_table_schema)) {
    return OB_SUCCESS;
  } else if (OB_FAIL(data_table_schema->get_rowkey_column_ids(rk_col_ids))
             || rk_col_ids.count() != main_rowkey_cnt) {
    return OB_SUCCESS;
  } else {
    uint64_t vid_column_id = 0;
    for (int64_t i = 0; i < table_schema->get_column_count() && 0 == vid_column_id; ++i) {
      const schema::ObColumnSchemaV2 *col_schema = table_schema->get_column_schema_by_idx(i);
      if (OB_NOT_NULL(col_schema) && col_schema->is_vec_hnsw_vid_column()) {
        vid_column_id = col_schema->get_column_id();
      }
    }
    if (0 == vid_column_id || OB_FAIL(column_ids.push_back(vid_column_id))) {
      return OB_SUCCESS;
    }
    for (int64_t r = 0; r < main_rowkey_cnt; ++r) {
      if (OB_ISNULL(table_schema->get_column_schema(rk_col_ids.at(r)))
          || OB_FAIL(column_ids.push_back(rk_col_ids.at(r)))) {
        return OB_SUCCESS;
      }
    }
    if (OB_FAIL(table_param.convert(*table_schema, column_ids, sql::ObStoragePushdownFlag()))) {
      return OB_SUCCESS;
    }
  }

  ObQueryFlag query_flag(ObQueryFlag::Forward, false, false, false, true, false, false, false);
  query_flag.disable_cache();
  scan_param.scan_flag_.flag_ = query_flag.flag_;
  scan_param.tablet_id_ = vid_rowkey_tablet_id;
  scan_param.schema_version_ = tablet_handle.get_obj()->get_tablet_meta().max_sync_storage_schema_version_;
  scan_param.index_id_ = 0;
  scan_param.is_get_ = false;
  scan_param.timeout_ = INT64_MAX;
  scan_param.limit_param_.limit_ = -1;
  scan_param.limit_param_.offset_ = 0;
  scan_param.snapshot_.init_weak_read(query_scn);
  scan_param.sql_mode_ = SMO_DEFAULT;
  scan_param.allocator_ = &tmp_alloc;
  scan_param.scan_allocator_ = &tmp_alloc;
  scan_param.for_update_ = false;
  scan_param.for_update_wait_timeout_ = INT64_MAX;
  scan_param.frozen_version_ = -1;
  scan_param.output_exprs_ = nullptr;
  scan_param.aggregate_exprs_ = nullptr;
  scan_param.op_ = nullptr;
  scan_param.row2exprs_projector_ = nullptr;
  scan_param.need_scn_ = false;
  scan_param.pd_storage_flag_ = false;
  scan_param.table_param_ = &table_param;
  if (OB_FAIL(scan_param.column_ids_.assign(column_ids))) {
    return OB_SUCCESS;
  }
  scan_param.reserved_cell_count_ = scan_param.column_ids_.count();

  ObObj min_obj = ObObj::make_min_obj();
  ObObj max_obj = ObObj::make_max_obj();
  ObNewRange range;
  range.table_id_ = vid_rowkey_table_id;
  range.start_key_.assign(&min_obj, 1);
  range.end_key_.assign(&max_obj, 1);
  range.border_flag_.set_inclusive_start();
  range.border_flag_.set_inclusive_end();
  if (OB_FAIL(scan_param.key_ranges_.push_back(range))) {
    return OB_SUCCESS;
  }

  const ObIArray<schema::ObColumnParam *> *out_cols = table_param.get_read_info().get_columns();
  if (OB_ISNULL(out_cols) || out_cols->count() != main_rowkey_cnt + 1
      || OB_ISNULL(out_cols->at(0))
      || ObIntType != out_cols->at(0)->get_meta_type().get_type()) {
    return OB_SUCCESS;
  }
  ObObjMeta rk_metas[ObVidRowkeySnapshot::MAX_RK_COLS];
  bool fast_int_rk = true;
  for (int64_t r = 0; r < main_rowkey_cnt; ++r) {
    if (OB_ISNULL(out_cols->at(r + 1))) {
      return OB_SUCCESS;
    }
    rk_metas[r] = out_cols->at(r + 1)->get_meta_type();
    if (!ob_is_integer_type(rk_metas[r].get_type())) {
      fast_int_rk = false;
    }
  }

  if (OB_FAIL(oas->table_scan(scan_param, scan_iter)) || OB_ISNULL(scan_iter)) {
    return OB_SUCCESS;
  }

  ObArray<int64_t> staged_vids;
  ObArray<ObObj> staged_objs;
  int64_t total_payload_bytes = 0;
  bool scan_ok = true;
  storage::ObTableScanIterator *tbl_iter = static_cast<storage::ObTableScanIterator *>(scan_iter);
  blocksstable::ObDatumRow *datum_row = nullptr;
  while (OB_SUCC(tbl_iter->get_next_row(datum_row))) {
    if (OB_ISNULL(datum_row) || datum_row->get_column_count() != main_rowkey_cnt + 1
        || datum_row->storage_datums_[0].is_null()) {
      scan_ok = false;
      break;
    }
    if (staged_vids.count() >= ObVidRowkeySnapshot::MAX_CACHE_ROWS) {
      is_oversized = true;
      scan_ok = false;
      break;
    }
    const int64_t vid = datum_row->storage_datums_[0].get_int();
    if (OB_FAIL(staged_vids.push_back(vid))) {
      scan_ok = false;
      break;
    }
    for (int64_t r = 0; r < main_rowkey_cnt; ++r) {
      ObObj tmp_obj;
      ObObj copied_obj;
      if (OB_FAIL(datum_row->storage_datums_[r + 1].to_obj(tmp_obj, rk_metas[r]))) {
        scan_ok = false;
        break;
      }
      const int64_t deep_sz = tmp_obj.get_deep_copy_size();
      if (deep_sz > 0) {
        total_payload_bytes += deep_sz;
        if (total_payload_bytes > ObVidRowkeySnapshot::MAX_CACHE_BYTES / 2) {
          is_oversized = true;
          scan_ok = false;
          break;
        }
      }
      if (OB_FAIL(ob_write_obj(tmp_alloc, tmp_obj, copied_obj))
          || OB_FAIL(staged_objs.push_back(copied_obj))) {
        scan_ok = false;
        break;
      }
    }
    if (!scan_ok) {
      break;
    }
  }
  if (scan_ok && OB_ITER_END != ret) {
    scan_ok = false;
  }
  ret = OB_SUCCESS;
  (void)oas->revert_scan_iter(scan_iter);
  scan_iter = nullptr;

  if (!scan_ok) {
    return OB_SUCCESS;
  }

  // Post-scan Fail-Closed MVCC bracket: BOTH tablets must still match exact pre-scan quiescent state.
  storage::ObTabletQuiescentState after_state;
  if (!storage::ObTabletQuiescentInspector::inspect_tablet_pair_for_read(
          vid_rowkey_tablet_id, rowkey_vid_tablet_id, query_scn, tx_desc, after_state)
      || !after_state.matches_snapshot(before_state)) {
    return OB_SUCCESS;
  }

  const int64_t row_cnt = staged_vids.count();
  void *snap_mem = ob_malloc(sizeof(ObVidRowkeySnapshot), ObMemAttr("VidRkSnap"));
  if (OB_ISNULL(snap_mem)) {
    return OB_SUCCESS;
  }
  ObVidRowkeySnapshot *snap = new (snap_mem) ObVidRowkeySnapshot();
  snap->pair_state_ = before_state;
  snap->row_cnt_ = row_cnt;
  snap->rk_col_cnt_ = main_rowkey_cnt;
  snap->fast_int_rk_ = fast_int_rk;
  for (int64_t r = 0; r < main_rowkey_cnt; ++r) {
    snap->rk_metas_[r] = rk_metas[r];
  }
  int64_t bytes = static_cast<int64_t>(sizeof(ObVidRowkeySnapshot));

  bool build_ok = true;
  if (row_cnt > 0) {
    const int64_t vids_bytes = row_cnt * static_cast<int64_t>(sizeof(int64_t));
    const int64_t objs_bytes = row_cnt * main_rowkey_cnt * static_cast<int64_t>(sizeof(ObObj));
    snap->vids_ = static_cast<int64_t *>(ob_malloc(vids_bytes, ObMemAttr("VidRkSnap")));
    snap->rk_objs_ = static_cast<ObObj *>(ob_malloc(objs_bytes, ObMemAttr("VidRkSnap")));
    if (total_payload_bytes > 0) {
      snap->payload_arena_ = static_cast<char *>(ob_malloc(total_payload_bytes, ObMemAttr("VidRkSnap")));
    }
    if (OB_ISNULL(snap->vids_) || OB_ISNULL(snap->rk_objs_)
        || (total_payload_bytes > 0 && OB_ISNULL(snap->payload_arena_))) {
      build_ok = false;
    } else {
      bytes += vids_bytes + objs_bytes + total_payload_bytes;
      int64_t min_v = staged_vids.at(0);
      int64_t max_v = staged_vids.at(0);
      int64_t pos = 0;
      for (int64_t i = 0; i < row_cnt && build_ok; ++i) {
        const int64_t v = staged_vids.at(i);
        snap->vids_[i] = v;
        if (v < min_v) min_v = v;
        if (v > max_v) max_v = v;
        for (int64_t r = 0; r < main_rowkey_cnt; ++r) {
          ObObj *dst = new (&snap->rk_objs_[i * main_rowkey_cnt + r]) ObObj();
          const ObObj &src = staged_objs.at(i * main_rowkey_cnt + r);
          const int64_t dsz = src.get_deep_copy_size();
          if (dsz <= 0) {
            *dst = src;
          } else if (pos + dsz > total_payload_bytes
                     || OB_SUCCESS != dst->deep_copy(src, snap->payload_arena_, total_payload_bytes, pos)) {
            build_ok = false;
            break;
          }
        }
      }

      // Build vid -> row_idx map (dense array if density >= 50%, else flat hash).
      if (build_ok) {
        const uint64_t dense_limit = std::max<uint64_t>(static_cast<uint64_t>(row_cnt) * 2ULL, 1024ULL);
        const bool use_dense = (min_v >= 0 && max_v >= min_v
                                && static_cast<uint64_t>(max_v - min_v) < dense_limit);
        if (use_dense) {
          const uint64_t span = static_cast<uint64_t>(max_v - min_v) + 1ULL;
          const int64_t map_bytes = static_cast<int64_t>(span * sizeof(int32_t));
          if (bytes + map_bytes > ObVidRowkeySnapshot::MAX_CACHE_BYTES) {
            is_oversized = true;
            build_ok = false;
          } else if (OB_ISNULL(snap->dense_vid_map_ = static_cast<int32_t *>(ob_malloc(map_bytes, ObMemAttr("VidRkSnap"))))) {
            build_ok = false;
          } else {
            MEMSET(snap->dense_vid_map_, -1, map_bytes);
            snap->min_vid_ = min_v;
            snap->dense_span_ = span;
            bytes += map_bytes;
            for (int64_t i = 0; i < row_cnt; ++i) {
              const uint64_t off = static_cast<uint64_t>(snap->vids_[i] - min_v);
              if (snap->dense_vid_map_[off] >= 0) {
                build_ok = false; // duplicate VID: fail closed
                break;
              }
              snap->dense_vid_map_[off] = static_cast<int32_t>(i);
            }
          }
        } else {
          const uint64_t cap = vid_rk_next_pow2(static_cast<uint64_t>(row_cnt) * 2ULL);
          const int64_t map_bytes = static_cast<int64_t>(cap * sizeof(int32_t));
          if (bytes + map_bytes > ObVidRowkeySnapshot::MAX_CACHE_BYTES) {
            is_oversized = true;
            build_ok = false;
          } else if (OB_ISNULL(snap->vid_hash_buckets_ = static_cast<int32_t *>(ob_malloc(map_bytes, ObMemAttr("VidRkSnap"))))) {
            build_ok = false;
          } else {
            MEMSET(snap->vid_hash_buckets_, -1, map_bytes);
            snap->vid_hash_mask_ = cap - 1ULL;
            bytes += map_bytes;
            for (int64_t i = 0; i < row_cnt && build_ok; ++i) {
              uint64_t slot = vid_rk_splitmix64(static_cast<uint64_t>(snap->vids_[i])) & snap->vid_hash_mask_;
              while (snap->vid_hash_buckets_[slot] >= 0) {
                if (snap->vids_[snap->vid_hash_buckets_[slot]] == snap->vids_[i]) {
                  build_ok = false; // duplicate VID
                  break;
                }
                slot = (slot + 1ULL) & snap->vid_hash_mask_;
              }
              if (build_ok) {
                snap->vid_hash_buckets_[slot] = static_cast<int32_t>(i);
              }
            }
          }
        }
      }

      // Build rowkey -> row_idx hash table (collation-aware for non-integer PKs).
      if (build_ok) {
        const uint64_t cap = vid_rk_next_pow2(static_cast<uint64_t>(row_cnt) * 2ULL);
        const int64_t rk_map_bytes = static_cast<int64_t>(cap * sizeof(int32_t));
        if (bytes + rk_map_bytes > ObVidRowkeySnapshot::MAX_CACHE_BYTES) {
          is_oversized = true;
          build_ok = false;
        } else if (OB_ISNULL(snap->rk_hash_buckets_ = static_cast<int32_t *>(ob_malloc(rk_map_bytes, ObMemAttr("VidRkSnap"))))) {
          build_ok = false;
        } else {
          MEMSET(snap->rk_hash_buckets_, -1, rk_map_bytes);
          snap->rk_hash_mask_ = cap - 1ULL;
          bytes += rk_map_bytes;
          for (int64_t i = 0; i < row_cnt && build_ok; ++i) {
            const ObObj *objs = snap->rk_objs_ + i * main_rowkey_cnt;
            uint64_t slot = ObVidRowkeySnapshot::hash_rowkey_objs(objs, main_rowkey_cnt, rk_metas, fast_int_rk)
                          & snap->rk_hash_mask_;
            while (snap->rk_hash_buckets_[slot] >= 0) {
              const ObObj *existing = snap->rk_objs_ + static_cast<int64_t>(snap->rk_hash_buckets_[slot]) * main_rowkey_cnt;
              if (ObVidRowkeySnapshot::rowkey_objs_equal(objs, existing, main_rowkey_cnt, rk_metas, fast_int_rk)) {
                build_ok = false; // non-bijective duplicate PK: fail closed
                break;
              }
              slot = (slot + 1ULL) & snap->rk_hash_mask_;
            }
            if (build_ok) {
              snap->rk_hash_buckets_[slot] = static_cast<int32_t>(i);
            }
          }
        }
      }
    }
  }

  if (!build_ok) {
    snap->dec_ref_and_release();
    return OB_SUCCESS;
  }

  snap->approx_bytes_ = bytes;
  out_snap = snap;
  return OB_SUCCESS;
}

int ObVidRowkeyCacheMgr::acquire_or_build_snapshot(
    const ObTabletID &vid_rowkey_tablet_id,
    const ObTabletID &rowkey_vid_tablet_id,
    const uint64_t vid_rowkey_table_id,
    const int64_t schema_version,
    const SCN &query_scn,
    const transaction::ObTxDesc *tx_desc,
    const int64_t main_rowkey_cnt,
    ObVidRowkeySnapshot *&out_snap)
{
  int ret = OB_SUCCESS;
  out_snap = nullptr;
  if (!vid_rowkey_tablet_id.is_valid() || !rowkey_vid_tablet_id.is_valid()
      || OB_INVALID_ID == vid_rowkey_table_id
      || main_rowkey_cnt <= 0 || main_rowkey_cnt > ObVidRowkeySnapshot::MAX_RK_COLS) {
    return OB_SUCCESS;
  }
  storage::ObTabletQuiescentState cur_state;
  if (!storage::ObTabletQuiescentInspector::inspect_tablet_pair_for_read(
          vid_rowkey_tablet_id, rowkey_vid_tablet_id, query_scn, tx_desc, cur_state)) {
    return OB_SUCCESS;
  }

  Entry *entry = nullptr;
  if (OB_FAIL(get_or_create_entry(
          static_cast<uint64_t>(cur_state.ls_id.id()),
          vid_rowkey_tablet_id, rowkey_vid_tablet_id, schema_version, entry))
      || OB_ISNULL(entry)) {
    return OB_SUCCESS;
  }

  // Fast path: check existing pinned snapshot under entry leaf read lock.
  {
    TCRLockGuard rd_guard(entry->snap_lock_);
    if (OB_NOT_NULL(entry->snap_)
        && entry->snap_->rk_col_cnt_ == main_rowkey_cnt
        && entry->snap_->pair_state_.matches_snapshot(cur_state)) {
      entry->snap_->inc_ref();
      out_snap = entry->snap_;
    }
  }
  if (OB_NOT_NULL(out_snap)) {
    return OB_SUCCESS;
  }

  // Skip rebuild if this exact tablet signature already exceeded RSS/row caps.
  if (ATOMIC_LOAD(&entry->oversized_sig_) == cur_state.tablet_sig && 0 != cur_state.tablet_sig) {
    return OB_SUCCESS;
  }

  // Single-flight non-blocking rebuild with write-storm cooldown (readers NEVER stall on rebuild).
  const int64_t now_us = ObTimeUtility::fast_current_time();
  const int64_t last_ts = ATOMIC_LOAD(&entry->last_rebuild_ts_);
  if (last_ts > 0 && (now_us - last_ts) < REBUILD_COOLDOWN_US) {
    return OB_SUCCESS;
  }
  if (0 != ATOMIC_CAS(&entry->rebuilding_, 0, 1)) {
    return OB_SUCCESS;
  }
  ATOMIC_STORE(&entry->last_rebuild_ts_, now_us);

  ObVidRowkeySnapshot *built = nullptr;
  bool is_oversized = false;
  (void)build_snapshot_from_storage(
      vid_rowkey_tablet_id, rowkey_vid_tablet_id, vid_rowkey_table_id,
      schema_version, query_scn, tx_desc, main_rowkey_cnt, cur_state,
      built, is_oversized);

  if (is_oversized) {
    ATOMIC_STORE(&entry->oversized_sig_, cur_state.tablet_sig);
  }
  if (OB_NOT_NULL(built)) {
    built->inc_ref(); // one ref for caller, one ref for cache entry
    ObVidRowkeySnapshot *old_snap = nullptr;
    {
      TCWLockGuard wr_guard(entry->snap_lock_);
      old_snap = entry->snap_;
      entry->snap_ = built;
      ATOMIC_STORE(&entry->last_access_ts_, now_us);
      ATOMIC_STORE(&entry->oversized_sig_, 0);
    }
    ATOMIC_AAF(&total_bytes_, built->approx_bytes_);
    if (OB_NOT_NULL(old_snap)) {
      ATOMIC_SAF(&total_bytes_, old_snap->approx_bytes_);
      old_snap->dec_ref_and_release();
    }
    if (ATOMIC_LOAD(&total_bytes_) > MAX_GLOBAL_BYTES) {
      TCWLockGuard mgr_wr(entries_lock_);
      enforce_global_memory_cap_locked(entry);
    }
    out_snap = built;
  }
  ATOMIC_STORE(&entry->rebuilding_, 0);
  return OB_SUCCESS;
}

int ObVidRowkeyCacheMgr::batch_lookup_rowkeys_by_vids(
    const ObTabletID &vid_rowkey_tablet_id,
    const ObTabletID &rowkey_vid_tablet_id,
    const uint64_t vid_rowkey_table_id,
    const int64_t schema_version,
    const SCN &query_scn,
    const transaction::ObTxDesc *tx_desc,
    const int64_t main_rowkey_cnt,
    const int64_t *vids,
    const int64_t count,
    ObIAllocator &allocator,
    ObRowkey **out_rowkeys,
    bool &cache_hit)
{
  int ret = OB_SUCCESS;
  cache_hit = false;
  if (count <= 0 || OB_ISNULL(vids) || OB_ISNULL(out_rowkeys)) {
    return OB_SUCCESS;
  }
  ObVidRowkeySnapshot *snap = nullptr;
  (void)acquire_or_build_snapshot(
      vid_rowkey_tablet_id, rowkey_vid_tablet_id, vid_rowkey_table_id,
      schema_version, query_scn, tx_desc, main_rowkey_cnt, snap);
  if (OB_ISNULL(snap)) {
    return OB_SUCCESS;
  }

  // Allocate ObRowkey + ObObj buffers in one contiguous chunk from query allocator.
  const int64_t rk_cnt = snap->rk_col_cnt_;
  const int64_t rks_bytes = count * static_cast<int64_t>(sizeof(ObRowkey));
  const int64_t objs_bytes = count * rk_cnt * static_cast<int64_t>(sizeof(ObObj));
  char *buf = static_cast<char *>(allocator.alloc(rks_bytes + objs_bytes));
  if (OB_ISNULL(buf)) {
    snap->dec_ref_and_release();
    return OB_ALLOCATE_MEMORY_FAILED;
  }
  ObRowkey *rks = reinterpret_cast<ObRowkey *>(buf);
  ObObj *objs = reinterpret_cast<ObObj *>(buf + rks_bytes);

  bool all_found = true;
  for (int64_t i = 0; i < count && OB_SUCC(ret); ++i) {
    const ObObj *src_objs = nullptr;
    if (!snap->lookup_rowkey_by_vid(vids[i], src_objs)) {
      all_found = false;
      break;
    }
    ObObj *dst_objs = objs + i * rk_cnt;
    if (snap->fast_int_rk_) {
      for (int64_t r = 0; r < rk_cnt; ++r) {
        new (&dst_objs[r]) ObObj(src_objs[r]);
      }
    } else {
      for (int64_t r = 0; r < rk_cnt; ++r) {
        new (&dst_objs[r]) ObObj();
        if (OB_FAIL(ob_write_obj(allocator, src_objs[r], dst_objs[r]))) {
          break;
        }
      }
    }
    if (OB_SUCC(ret)) {
      new (&rks[i]) ObRowkey(dst_objs, rk_cnt);
      out_rowkeys[i] = &rks[i];
    }
  }
  snap->dec_ref_and_release();
  if (OB_SUCC(ret) && all_found) {
    cache_hit = true;
  }
  return ret;
}

int ObVidRowkeyCacheMgr::batch_lookup_vids_by_rowkeys(
    const ObTabletID &vid_rowkey_tablet_id,
    const ObTabletID &rowkey_vid_tablet_id,
    const uint64_t vid_rowkey_table_id,
    const int64_t schema_version,
    const SCN &query_scn,
    const transaction::ObTxDesc *tx_desc,
    const int64_t main_rowkey_cnt,
    const ObRowkey *const *rowkeys,
    const int64_t count,
    int64_t *out_vids,
    bool &cache_hit)
{
  int ret = OB_SUCCESS;
  cache_hit = false;
  if (count <= 0 || OB_ISNULL(rowkeys) || OB_ISNULL(out_vids)) {
    return OB_SUCCESS;
  }
  ObVidRowkeySnapshot *snap = nullptr;
  (void)acquire_or_build_snapshot(
      vid_rowkey_tablet_id, rowkey_vid_tablet_id, vid_rowkey_table_id,
      schema_version, query_scn, tx_desc, main_rowkey_cnt, snap);
  if (OB_ISNULL(snap)) {
    return OB_SUCCESS;
  }

  bool all_found = true;
  for (int64_t i = 0; i < count; ++i) {
    if (OB_ISNULL(rowkeys[i]) || !snap->lookup_vid_by_rowkey(*rowkeys[i], out_vids[i])) {
      all_found = false;
      break;
    }
  }
  snap->dec_ref_and_release();
  if (all_found) {
    cache_hit = true;
  }
  return ret;
}

} // namespace share
} // namespace oceanbase
