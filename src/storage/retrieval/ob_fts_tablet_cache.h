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

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/ob_range.h"
#include "common/ob_tablet_id.h"
#include "lib/charset/ob_charset.h"
#include "lib/lock/ob_tc_rwlock.h"
#include "lib/string/ob_string.h"
#include "share/ob_ls_id.h"
#include "share/scn.h"
#include "storage/retrieval/ob_tablet_quiescent_inspector.h"

namespace oceanbase
{
namespace storage
{

struct FtsPosting
{
  uint64_t doc_id;
  uint32_t tf;
  uint32_t doc_len;
};

struct FtsBlockMax
{
  uint64_t max_doc_id;
  uint32_t max_tf;
  uint32_t min_doc_len;
};

struct FtsTokenPostingSnapshot
{
  static constexpr size_t kBlockSize = 128;

  uint64_t tablet_sig;
  share::SCN max_commit_scn;
  int64_t schema_version;
  int64_t logical_df;
  std::vector<FtsPosting> postings;  // strictly sorted ascending by doc_id
  std::vector<FtsBlockMax> blocks;   // 128-posting block summaries
  size_t approx_bytes;
  mutable std::atomic<uint64_t> last_access_tick;

  FtsTokenPostingSnapshot()
    : tablet_sig(0),
      max_commit_scn(share::SCN::min_scn()),
      schema_version(0),
      logical_df(0),
      postings(),
      blocks(),
      approx_bytes(sizeof(FtsTokenPostingSnapshot)),
      last_access_tick(0)
  {}

  void build_blocks_and_size();
};

struct FtsBm25StatsSnapshot
{
  uint64_t combined_sig;
  share::SCN max_commit_scn;
  int64_t schema_version;
  int64_t total_doc_cnt;
  double avg_doc_token_cnt;
  int64_t plan_estimated_total_doc_cnt;
  bool need_avg_doc_len_est;
  bool can_est_by_sum_skip_index;
  mutable std::atomic<uint64_t> last_access_tick;

  FtsBm25StatsSnapshot()
    : combined_sig(0),
      max_commit_scn(share::SCN::min_scn()),
      schema_version(0),
      total_doc_cnt(0),
      avg_doc_token_cnt(0.0),
      plan_estimated_total_doc_cnt(0),
      need_avg_doc_len_est(false),
      can_est_by_sum_skip_index(false),
      last_access_tick(0)
  {}
};

// Immutable open-addressed / collation-safe map from main-table PK -> uint64 doc_id
// for a single quiescent epoch of a `_fts_rowkey_doc` tablet.
struct FtsRowkeyDocTable
{
  enum class Mode : uint8_t
  {
    EMPTY = 0,
    INT1 = 1,
    INT2 = 2,
    BYTES = 3,
  };

  struct Int1Slot
  {
    uint64_t k0;
    uint64_t doc_id;
    uint8_t occupied;
  };

  struct Int2Slot
  {
    uint64_t k0;
    uint64_t k1;
    uint64_t doc_id;
    uint8_t occupied;
  };

  uint64_t tablet_sig;
  share::SCN max_commit_scn;
  int64_t schema_version;
  Mode mode;
  int64_t col_cnt;
  common::ObObjType col_types[2];
  size_t entry_count;
  size_t approx_bytes;
  std::vector<Int1Slot> int1_slots;
  std::vector<Int2Slot> int2_slots;
  std::unordered_map<std::string, uint64_t> bytes_map;
  mutable std::atomic<uint64_t> last_access_tick;

  FtsRowkeyDocTable()
    : tablet_sig(0),
      max_commit_scn(share::SCN::min_scn()),
      schema_version(0),
      mode(Mode::EMPTY),
      col_cnt(0),
      col_types{common::ObNullType, common::ObNullType},
      entry_count(0),
      approx_bytes(sizeof(FtsRowkeyDocTable)),
      int1_slots(),
      int2_slots(),
      bytes_map(),
      last_access_tick(0)
  {}

  bool lookup_batch(const common::ObIArray<common::ObNewRange> &ranges,
                    uint64_t *out_doc_ids) const;
};

// Sharded, fail-closed, MVCC-exact in-memory cache for FTS auxiliary tablets:
//   1. Lazy per-token inverted posting lists (`_fts_index`) with 128-doc BlockMax summaries
//   2. Per-tablet BM25 corpus stats (`total_doc_cnt`, `avg_doc_token_cnt`)
//   3. Epoch-keyed `_fts_rowkey_doc` PK -> doc_id maps (INT1/INT2 open-addressed + collation-safe fallback)
//
// Lock hierarchy:
//   - Leaf shard TCRWLock only: NEVER acquired across storage I/O or expression evaluation.
//   - Readers take TCRWLock::RLockGuard (zero cross-core reader cacheline writes).
//   - Hard global RSS caps (128 MiB postings, 64 MiB rowkey-doc) with stale-tablet & LRU eviction.
class ObFtsTabletCacheMgr
{
public:
  static constexpr size_t kShardCount = 16;
  static constexpr size_t kMaxPostingCacheBytes = 128ULL * 1024ULL * 1024ULL;
  static constexpr size_t kMaxRowkeyDocCacheBytes = 64ULL * 1024ULL * 1024ULL;
  static constexpr size_t kMaxSingleTokenPostings = 500000ULL;
  static constexpr size_t kMaxRowkeyDocRowsPerTablet = 500000ULL;

  static ObFtsTabletCacheMgr &get_instance();

  // --- Token posting list cache ---
  bool get_token_postings(const share::ObLSID &ls_id,
                          const common::ObTabletID &inv_tablet_id,
                          int64_t schema_version,
                          common::ObCollationType cs_type,
                          const common::ObString &token,
                          const ObTabletQuiescentState &cur_state,
                          std::shared_ptr<const FtsTokenPostingSnapshot> &out_snap);

  void put_token_postings(const share::ObLSID &ls_id,
                          const common::ObTabletID &inv_tablet_id,
                          int64_t schema_version,
                          common::ObCollationType cs_type,
                          const common::ObString &token,
                          const std::shared_ptr<FtsTokenPostingSnapshot> &snap);

  // --- BM25 corpus stats cache ---
  bool get_bm25_stats(const share::ObLSID &ls_id,
                      const common::ObTabletID &inv_tablet_id,
                      const common::ObTabletID &total_doc_cnt_tablet_id,
                      int64_t schema_version,
                      int64_t plan_estimated_total_doc_cnt,
                      bool need_avg_doc_len_est,
                      bool can_est_by_sum_skip_index,
                      const ObTabletQuiescentState &cur_state,
                      int64_t &out_total_doc_cnt,
                      double &out_avg_doc_token_cnt);

  void put_bm25_stats(const share::ObLSID &ls_id,
                      const common::ObTabletID &inv_tablet_id,
                      const common::ObTabletID &total_doc_cnt_tablet_id,
                      int64_t schema_version,
                      int64_t plan_estimated_total_doc_cnt,
                      bool need_avg_doc_len_est,
                      bool can_est_by_sum_skip_index,
                      const ObTabletQuiescentState &cur_state,
                      int64_t total_doc_cnt,
                      double avg_doc_token_cnt);

  // --- `_fts_rowkey_doc` PK -> doc_id cache ---
  bool lookup_rowkey_docs(const share::ObLSID &ls_id,
                          const common::ObTabletID &rowkey_doc_tablet_id,
                          int64_t schema_version,
                          const ObTabletQuiescentState &cur_state,
                          const common::ObIArray<common::ObNewRange> &ranges,
                          uint64_t *out_doc_ids);

  void populate_rowkey_docs(const share::ObLSID &ls_id,
                            const common::ObTabletID &rowkey_doc_tablet_id,
                            int64_t schema_version,
                            const ObTabletQuiescentState &cur_state,
                            const common::ObIArray<common::ObNewRange> &ranges,
                            const uint64_t *doc_ids,
                            int64_t count);

  // --- Explicit invalidation & cleanup ---
  void evict_tablet(const share::ObLSID &ls_id, const common::ObTabletID &tablet_id);
  void evict_all();

  static bool encode_canonical_token(common::ObCollationType cs_type,
                                     const common::ObString &token,
                                     std::string &out_key);

  static bool encode_canonical_rowkey(const common::ObRowkey &rowkey,
                                      std::string &out_key);

private:
  ObFtsTabletCacheMgr();
  ~ObFtsTabletCacheMgr() = default;
  ObFtsTabletCacheMgr(const ObFtsTabletCacheMgr &) = delete;
  ObFtsTabletCacheMgr &operator=(const ObFtsTabletCacheMgr &) = delete;

  struct TabletEpochKey
  {
    int64_t ls_id;
    uint64_t tablet_id;

    bool operator==(const TabletEpochKey &other) const
    {
      return ls_id == other.ls_id && tablet_id == other.tablet_id;
    }
  };

  struct TabletEpochKeyHash
  {
    size_t operator()(const TabletEpochKey &k) const
    {
      uint64_t h = static_cast<uint64_t>(k.ls_id) * 0x9e3779b97f4a7c15ULL;
      h ^= k.tablet_id + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
      return static_cast<size_t>(h);
    }
  };

  struct Bm25StatsKey
  {
    int64_t ls_id;
    uint64_t inv_tablet_id;
    uint64_t doc_cnt_tablet_id;
    int64_t schema_version;
    int64_t plan_estimated_total_doc_cnt;
    uint8_t flags;

    bool operator==(const Bm25StatsKey &o) const
    {
      return ls_id == o.ls_id
          && inv_tablet_id == o.inv_tablet_id
          && doc_cnt_tablet_id == o.doc_cnt_tablet_id
          && schema_version == o.schema_version
          && plan_estimated_total_doc_cnt == o.plan_estimated_total_doc_cnt
          && flags == o.flags;
    }
  };

  struct Bm25StatsKeyHash
  {
    size_t operator()(const Bm25StatsKey &k) const
    {
      uint64_t h = static_cast<uint64_t>(k.ls_id);
      h = ObTabletQuiescentInspector::mix_sig(h, k.inv_tablet_id);
      h = ObTabletQuiescentInspector::mix_sig(h, k.doc_cnt_tablet_id);
      h = ObTabletQuiescentInspector::mix_sig(h, static_cast<uint64_t>(k.schema_version));
      h = ObTabletQuiescentInspector::mix_sig(h, static_cast<uint64_t>(k.plan_estimated_total_doc_cnt));
      h = ObTabletQuiescentInspector::mix_sig(h, static_cast<uint64_t>(k.flags));
      return static_cast<size_t>(h);
    }
  };

  struct InvTabletBucket
  {
    uint64_t tablet_sig;
    share::SCN max_commit_scn;
    int64_t schema_version;
    size_t total_bytes;
    std::unordered_map<std::string, std::shared_ptr<FtsTokenPostingSnapshot>> tokens;

    InvTabletBucket()
      : tablet_sig(0), max_commit_scn(share::SCN::min_scn()), schema_version(0), total_bytes(0), tokens()
    {}
  };

  struct alignas(64) CacheShard
  {
    common::TCRWLock lock;
    std::unordered_map<TabletEpochKey, InvTabletBucket, TabletEpochKeyHash> inv_tablets;
    std::unordered_map<Bm25StatsKey, FtsBm25StatsSnapshot, Bm25StatsKeyHash> bm25_stats;
    std::unordered_map<TabletEpochKey, std::shared_ptr<FtsRowkeyDocTable>, TabletEpochKeyHash> rowkey_docs;
  };

  static inline size_t shard_index(uint64_t tablet_id)
  {
    uint64_t h = tablet_id;
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    return static_cast<size_t>(h & (kShardCount - 1));
  }

  uint64_t next_tick()
  {
    return lru_clock_.fetch_add(1, std::memory_order_relaxed) + 1;
  }

  void evict_postings_if_needed();
  void evict_rowkey_docs_if_needed();
  static bool tablet_exists_in_ls(const common::ObTabletID &tablet_id);

  CacheShard shards_[kShardCount];
  std::atomic<size_t> posting_bytes_;
  std::atomic<size_t> rowkey_doc_bytes_;
  std::atomic<uint64_t> lru_clock_;
};

} // namespace storage
} // namespace oceanbase
