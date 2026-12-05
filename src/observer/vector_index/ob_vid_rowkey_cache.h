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

#pragma once

#include <stdint.h>
#include "common/ob_tablet_id.h"
#include "common/rowkey/ob_rowkey.h"
#include "lib/allocator/ob_allocator.h"
#include "lib/container/ob_se_array.h"
#include "lib/lock/ob_tc_rwlock.h"
#include "share/scn.h"
#include "storage/retrieval/ob_tablet_quiescent_inspector.h"

namespace oceanbase
{
namespace transaction
{
class ObTxDesc;
} // namespace transaction
namespace share
{

struct ObVidRowkeySnapshot
{
  static constexpr int64_t MAX_RK_COLS = 8;
  static constexpr int64_t MAX_CACHE_ROWS = 200000;
  static constexpr int64_t MAX_CACHE_BYTES = 32 * 1024 * 1024; // 32 MiB hard cap

  int64_t ref_cnt_;
  storage::ObTabletQuiescentState pair_state_;
  int64_t row_cnt_;
  int64_t rk_col_cnt_;
  common::ObObjMeta rk_metas_[MAX_RK_COLS];
  bool fast_int_rk_;
  int64_t approx_bytes_;

  int64_t *vids_;
  common::ObObj *rk_objs_;
  char *payload_arena_;

  // vid -> row_idx (dense array when VID density >= 50%, else open-addressed hash)
  int32_t *dense_vid_map_;
  int64_t min_vid_;
  uint64_t dense_span_;

  int32_t *vid_hash_buckets_;
  uint64_t vid_hash_mask_;

  // rowkey -> row_idx (open-addressed hash; collation-aware for non-integer PKs)
  int32_t *rk_hash_buckets_;
  uint64_t rk_hash_mask_;

  ObVidRowkeySnapshot()
    : ref_cnt_(1),
      pair_state_(),
      row_cnt_(0),
      rk_col_cnt_(0),
      fast_int_rk_(false),
      approx_bytes_(0),
      vids_(nullptr),
      rk_objs_(nullptr),
      payload_arena_(nullptr),
      dense_vid_map_(nullptr),
      min_vid_(0),
      dense_span_(0),
      vid_hash_buckets_(nullptr),
      vid_hash_mask_(0),
      rk_hash_buckets_(nullptr),
      rk_hash_mask_(0) {}

  void inc_ref() { ATOMIC_AAF(&ref_cnt_, 1); }
  void dec_ref_and_release();

  bool lookup_rowkey_by_vid(const int64_t vid, const common::ObObj *&out_objs) const;
  bool lookup_vid_by_rowkey(const common::ObRowkey &rk, int64_t &out_vid) const;

  static uint64_t hash_rowkey_objs(const common::ObObj *objs,
                                   const int64_t rk_col_cnt,
                                   const common::ObObjMeta *metas,
                                   const bool fast_int_rk);
  static bool rowkey_objs_equal(const common::ObObj *a,
                                const common::ObObj *b,
                                const int64_t rk_col_cnt,
                                const common::ObObjMeta *metas,
                                const bool fast_int_rk);
};

// Shared Fail-Closed MVCC-exact bidirectional vid <-> rowkey snapshot cache.
// Keyed by (ls_id, vid_rowkey_tablet_id, rowkey_vid_tablet_id, schema_version)
// and shared across all vector indexes on the same base table.
//
// Lock order: entries_lock_ -> entry->snap_lock_ (leaf locks; NEVER held across
// storage scans or ObTabletQuiescentInspector calls).
class ObVidRowkeyCacheMgr
{
public:
  static constexpr int64_t MAX_GLOBAL_BYTES = 32 * 1024 * 1024; // 32 MiB global RSS cap
  static constexpr int64_t REBUILD_COOLDOWN_US = 20 * 1000;     // 20 ms write-storm cooldown

  ObVidRowkeyCacheMgr()
    : entries_lock_(),
      entries_(),
      total_bytes_(0)
  {
    entries_.set_attr(common::ObMemAttr("VidRkCache"));
  }
  ~ObVidRowkeyCacheMgr() { destroy(); }

  void destroy();
  void evict_by_tablet_id(const common::ObTabletID &tablet_id);

  int batch_lookup_rowkeys_by_vids(
      const common::ObTabletID &vid_rowkey_tablet_id,
      const common::ObTabletID &rowkey_vid_tablet_id,
      const uint64_t vid_rowkey_table_id,
      const int64_t schema_version,
      const SCN &query_scn,
      const transaction::ObTxDesc *tx_desc,
      const int64_t main_rowkey_cnt,
      const int64_t *vids,
      const int64_t count,
      common::ObIAllocator &allocator,
      common::ObRowkey **out_rowkeys,
      bool &cache_hit);

  int batch_lookup_vids_by_rowkeys(
      const common::ObTabletID &vid_rowkey_tablet_id,
      const common::ObTabletID &rowkey_vid_tablet_id,
      const uint64_t vid_rowkey_table_id,
      const int64_t schema_version,
      const SCN &query_scn,
      const transaction::ObTxDesc *tx_desc,
      const int64_t main_rowkey_cnt,
      const common::ObRowkey *const *rowkeys,
      const int64_t count,
      int64_t *out_vids,
      bool &cache_hit);

private:
  struct Entry
  {
    uint64_t ls_id_;
    common::ObTabletID vid_rowkey_tablet_id_;
    common::ObTabletID rowkey_vid_tablet_id_;
    int64_t schema_version_;
    common::TCRWLock snap_lock_;
    ObVidRowkeySnapshot *snap_;
    int64_t rebuilding_;
    int64_t last_rebuild_ts_;
    int64_t last_access_ts_;
    uint64_t oversized_sig_;

    Entry()
      : ls_id_(0),
        vid_rowkey_tablet_id_(),
        rowkey_vid_tablet_id_(),
        schema_version_(0),
        snap_lock_(),
        snap_(nullptr),
        rebuilding_(0),
        last_rebuild_ts_(0),
        last_access_ts_(0),
        oversized_sig_(0) {}
  };

  int acquire_or_build_snapshot(
      const common::ObTabletID &vid_rowkey_tablet_id,
      const common::ObTabletID &rowkey_vid_tablet_id,
      const uint64_t vid_rowkey_table_id,
      const int64_t schema_version,
      const SCN &query_scn,
      const transaction::ObTxDesc *tx_desc,
      const int64_t main_rowkey_cnt,
      ObVidRowkeySnapshot *&out_snap);

  int get_or_create_entry(
      const uint64_t ls_id,
      const common::ObTabletID &vid_rowkey_tablet_id,
      const common::ObTabletID &rowkey_vid_tablet_id,
      const int64_t schema_version,
      Entry *&out_entry);

  int build_snapshot_from_storage(
      const common::ObTabletID &vid_rowkey_tablet_id,
      const common::ObTabletID &rowkey_vid_tablet_id,
      const uint64_t vid_rowkey_table_id,
      const int64_t schema_version,
      const SCN &query_scn,
      const transaction::ObTxDesc *tx_desc,
      const int64_t main_rowkey_cnt,
      const storage::ObTabletQuiescentState &before_state,
      ObVidRowkeySnapshot *&out_snap,
      bool &is_oversized);

  void enforce_global_memory_cap_locked(const Entry *keep_entry);

private:
  common::TCRWLock entries_lock_;
  common::ObSEArray<Entry *, 16> entries_;
  int64_t total_bytes_;
};

} // namespace share
} // namespace oceanbase
