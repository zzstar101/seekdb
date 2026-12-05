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

#include "storage/retrieval/ob_fts_tablet_cache.h"

#include <algorithm>
#include <cstring>

namespace oceanbase
{
namespace storage
{
namespace
{

inline uint64_t splitmix64(uint64_t x)
{
  x += 0x9e3779b97f4a7c15ULL;
  x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
  x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
  return x ^ (x >> 31);
}

inline uint64_t hash_int2(uint64_t k0, uint64_t k1)
{
  const uint64_t h0 = splitmix64(k0);
  const uint64_t h1 = splitmix64(k1 ^ 0x517cc1b727220a95ULL);
  return h0 ^ (h1 + 0x9e3779b97f4a7c15ULL + (h0 << 6) + (h0 >> 2));
}

inline size_t next_pow2(size_t n)
{
  size_t p = 64;
  while (p < n) {
    p <<= 1;
  }
  return p;
}

inline void sub_bytes_clamped(std::atomic<size_t> &counter, size_t delta)
{
  size_t cur = counter.load(std::memory_order_relaxed);
  while (true) {
    const size_t next = (cur > delta) ? (cur - delta) : 0;
    if (counter.compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
      break;
    }
  }
}

inline void touch_tick(std::atomic<uint64_t> &entry_tick,
                       const std::atomic<uint64_t> &global_clock)
{
  const uint64_t clk = global_clock.load(std::memory_order_relaxed);
  if (entry_tick.load(std::memory_order_relaxed) != clk) {
    entry_tick.store(clk, std::memory_order_relaxed);
  }
}

inline bool extract_fast_int(const common::ObObj &obj, uint64_t &out_bits)
{
  if (obj.is_null() || obj.is_min_value() || obj.is_max_value()) {
    return false;
  }
  const common::ObObjType t = obj.get_type();
  if (common::ob_is_int_tc(t)) {
    out_bits = static_cast<uint64_t>(obj.get_int());
    return true;
  } else if (common::ob_is_uint_tc(t)) {
    out_bits = obj.get_uint64();
    return true;
  }
  return false;
}

inline void insert_int1_slot(std::vector<FtsRowkeyDocTable::Int1Slot> &slots,
                             size_t &entry_count,
                             uint64_t k0,
                             uint64_t doc_id)
{
  const size_t mask = slots.size() - 1;
  size_t pos = static_cast<size_t>(splitmix64(k0)) & mask;
  while (true) {
    auto &slot = slots[pos];
    if (0 == slot.occupied) {
      slot.k0 = k0;
      slot.doc_id = doc_id;
      slot.occupied = 1;
      ++entry_count;
      return;
    } else if (slot.k0 == k0) {
      slot.doc_id = doc_id;
      return;
    }
    pos = (pos + 1) & mask;
  }
}

inline void insert_int2_slot(std::vector<FtsRowkeyDocTable::Int2Slot> &slots,
                             size_t &entry_count,
                             uint64_t k0,
                             uint64_t k1,
                             uint64_t doc_id)
{
  const size_t mask = slots.size() - 1;
  size_t pos = static_cast<size_t>(hash_int2(k0, k1)) & mask;
  while (true) {
    auto &slot = slots[pos];
    if (0 == slot.occupied) {
      slot.k0 = k0;
      slot.k1 = k1;
      slot.doc_id = doc_id;
      slot.occupied = 1;
      ++entry_count;
      return;
    } else if (slot.k0 == k0 && slot.k1 == k1) {
      slot.doc_id = doc_id;
      return;
    }
    pos = (pos + 1) & mask;
  }
}

bool build_merged_rowkey_doc_table(
    const std::shared_ptr<FtsRowkeyDocTable> &existing,
    uint64_t tablet_sig,
    const share::SCN &max_commit_scn,
    int64_t schema_version,
    const common::ObIArray<common::ObNewRange> &ranges,
    const uint64_t *doc_ids,
    int64_t count,
    std::shared_ptr<FtsRowkeyDocTable> &out_table)
{
  out_table.reset();
  if (count <= 0 || OB_ISNULL(doc_ids) || ranges.count() < count) {
    return false;
  }

  const common::ObNewRange &first_range = ranges.at(0);
  if (!first_range.is_single_rowkey()) {
    return false;
  }
  const common::ObRowkey &first_rk = first_range.start_key_;
  const int64_t col_cnt = first_rk.get_obj_cnt();
  if (col_cnt <= 0 || col_cnt > 16 || OB_ISNULL(first_rk.get_obj_ptr())) {
    return false;
  }

  FtsRowkeyDocTable::Mode mode = FtsRowkeyDocTable::Mode::BYTES;
  common::ObObjType col_types[2] = {common::ObNullType, common::ObNullType};
  uint64_t dummy = 0;
  if (1 == col_cnt && extract_fast_int(first_rk.get_obj_ptr()[0], dummy)) {
    mode = FtsRowkeyDocTable::Mode::INT1;
    col_types[0] = first_rk.get_obj_ptr()[0].get_type();
  } else if (2 == col_cnt
             && extract_fast_int(first_rk.get_obj_ptr()[0], dummy)
             && extract_fast_int(first_rk.get_obj_ptr()[1], dummy)) {
    mode = FtsRowkeyDocTable::Mode::INT2;
    col_types[0] = first_rk.get_obj_ptr()[0].get_type();
    col_types[1] = first_rk.get_obj_ptr()[1].get_type();
  }

  const bool merge_existing =
      (nullptr != existing)
      && existing->tablet_sig == tablet_sig
      && existing->max_commit_scn == max_commit_scn
      && existing->schema_version == schema_version
      && existing->mode == mode
      && existing->col_cnt == col_cnt
      && (mode != FtsRowkeyDocTable::Mode::INT1 || existing->col_types[0] == col_types[0])
      && (mode != FtsRowkeyDocTable::Mode::INT2
          || (existing->col_types[0] == col_types[0] && existing->col_types[1] == col_types[1]));

  const size_t base_entries = merge_existing ? existing->entry_count : 0;
  if (base_entries + static_cast<size_t>(count) > ObFtsTabletCacheMgr::kMaxRowkeyDocRowsPerTablet) {
    return false;
  }

  auto tbl = std::make_shared<FtsRowkeyDocTable>();
  tbl->tablet_sig = tablet_sig;
  tbl->max_commit_scn = max_commit_scn;
  tbl->schema_version = schema_version;
  tbl->mode = mode;
  tbl->col_cnt = col_cnt;
  tbl->col_types[0] = col_types[0];
  tbl->col_types[1] = col_types[1];

  const size_t est_total = base_entries + static_cast<size_t>(count);
  if (FtsRowkeyDocTable::Mode::INT1 == mode) {
    const size_t cap = next_pow2(est_total * 2 + 16);
    tbl->int1_slots.resize(cap);
    std::memset(tbl->int1_slots.data(), 0, cap * sizeof(FtsRowkeyDocTable::Int1Slot));
    if (merge_existing) {
      for (const auto &s : existing->int1_slots) {
        if (0 != s.occupied) {
          insert_int1_slot(tbl->int1_slots, tbl->entry_count, s.k0, s.doc_id);
        }
      }
    }
    for (int64_t i = 0; i < count; ++i) {
      const common::ObNewRange &r = ranges.at(i);
      if (!r.is_single_rowkey() || r.start_key_.get_obj_cnt() != 1) {
        return false;
      }
      const common::ObObj &o0 = r.start_key_.get_obj_ptr()[0];
      uint64_t k0 = 0;
      if (o0.get_type() != col_types[0] || !extract_fast_int(o0, k0)) {
        return false;
      }
      insert_int1_slot(tbl->int1_slots, tbl->entry_count, k0, doc_ids[i]);
    }
    tbl->approx_bytes = sizeof(FtsRowkeyDocTable)
        + tbl->int1_slots.capacity() * sizeof(FtsRowkeyDocTable::Int1Slot);
  } else if (FtsRowkeyDocTable::Mode::INT2 == mode) {
    const size_t cap = next_pow2(est_total * 2 + 16);
    tbl->int2_slots.resize(cap);
    std::memset(tbl->int2_slots.data(), 0, cap * sizeof(FtsRowkeyDocTable::Int2Slot));
    if (merge_existing) {
      for (const auto &s : existing->int2_slots) {
        if (0 != s.occupied) {
          insert_int2_slot(tbl->int2_slots, tbl->entry_count, s.k0, s.k1, s.doc_id);
        }
      }
    }
    for (int64_t i = 0; i < count; ++i) {
      const common::ObNewRange &r = ranges.at(i);
      if (!r.is_single_rowkey() || r.start_key_.get_obj_cnt() != 2) {
        return false;
      }
      const common::ObObj *objs = r.start_key_.get_obj_ptr();
      uint64_t k0 = 0;
      uint64_t k1 = 0;
      if (objs[0].get_type() != col_types[0]
          || objs[1].get_type() != col_types[1]
          || !extract_fast_int(objs[0], k0)
          || !extract_fast_int(objs[1], k1)) {
        return false;
      }
      insert_int2_slot(tbl->int2_slots, tbl->entry_count, k0, k1, doc_ids[i]);
    }
    tbl->approx_bytes = sizeof(FtsRowkeyDocTable)
        + tbl->int2_slots.capacity() * sizeof(FtsRowkeyDocTable::Int2Slot);
  } else {
    tbl->bytes_map.reserve(est_total + 16);
    size_t str_bytes = 0;
    if (merge_existing) {
      for (const auto &kv : existing->bytes_map) {
        tbl->bytes_map.emplace(kv.first, kv.second);
        str_bytes += kv.first.size() + 64;
      }
    }
    std::string encoded;
    encoded.reserve(64);
    for (int64_t i = 0; i < count; ++i) {
      const common::ObNewRange &r = ranges.at(i);
      if (!r.is_single_rowkey() || r.start_key_.get_obj_cnt() != col_cnt) {
        return false;
      }
      if (!ObFtsTabletCacheMgr::encode_canonical_rowkey(r.start_key_, encoded)) {
        return false;
      }
      auto ins = tbl->bytes_map.emplace(encoded, doc_ids[i]);
      if (ins.second) {
        str_bytes += encoded.size() + 64;
      } else {
        ins.first->second = doc_ids[i];
      }
    }
    tbl->entry_count = tbl->bytes_map.size();
    tbl->approx_bytes = sizeof(FtsRowkeyDocTable)
        + tbl->bytes_map.bucket_count() * sizeof(void *)
        + str_bytes;
  }

  out_table = std::move(tbl);
  return true;
}

} // namespace

void FtsTokenPostingSnapshot::build_blocks_and_size()
{
  blocks.clear();
  const size_t n = postings.size();
  logical_df = static_cast<int64_t>(n);
  if (n > 0) {
    const size_t block_cnt = (n + kBlockSize - 1) / kBlockSize;
    blocks.reserve(block_cnt);
    for (size_t base = 0; base < n; base += kBlockSize) {
      const size_t end = std::min(base + kBlockSize, n);
      uint32_t max_tf = 0;
      uint32_t min_doc_len = UINT32_MAX;
      for (size_t i = base; i < end; ++i) {
        if (postings[i].tf > max_tf) {
          max_tf = postings[i].tf;
        }
        if (postings[i].doc_len < min_doc_len) {
          min_doc_len = postings[i].doc_len;
        }
      }
      FtsBlockMax bm;
      bm.max_doc_id = postings[end - 1].doc_id;
      bm.max_tf = max_tf;
      bm.min_doc_len = (UINT32_MAX == min_doc_len) ? 1U : min_doc_len;
      blocks.push_back(bm);
    }
  }
  approx_bytes = sizeof(FtsTokenPostingSnapshot)
      + postings.capacity() * sizeof(FtsPosting)
      + blocks.capacity() * sizeof(FtsBlockMax);
}

bool FtsRowkeyDocTable::lookup_batch(const common::ObIArray<common::ObNewRange> &ranges,
                                     uint64_t *out_doc_ids) const
{
  const int64_t n = ranges.count();
  if (n <= 0 || OB_ISNULL(out_doc_ids) || Mode::EMPTY == mode) {
    return false;
  }
  if (Mode::INT2 == mode) {
    if (int2_slots.empty()) {
      return false;
    }
    const size_t mask = int2_slots.size() - 1;
    const Int2Slot *slots = int2_slots.data();
    const common::ObObjType t0 = col_types[0];
    const common::ObObjType t1 = col_types[1];
    for (int64_t i = 0; i < n; ++i) {
      const common::ObNewRange &r = ranges.at(i);
      if (OB_UNLIKELY(!r.is_single_rowkey() || r.start_key_.get_obj_cnt() != 2)) {
        return false;
      }
      const common::ObObj *objs = r.start_key_.get_obj_ptr();
      uint64_t k0 = 0;
      uint64_t k1 = 0;
      if (OB_UNLIKELY(objs[0].get_type() != t0
                      || objs[1].get_type() != t1
                      || !extract_fast_int(objs[0], k0)
                      || !extract_fast_int(objs[1], k1))) {
        return false;
      }
      size_t pos = static_cast<size_t>(hash_int2(k0, k1)) & mask;
      bool found = false;
      while (0 != slots[pos].occupied) {
        if (slots[pos].k0 == k0 && slots[pos].k1 == k1) {
          out_doc_ids[i] = slots[pos].doc_id;
          found = true;
          break;
        }
        pos = (pos + 1) & mask;
      }
      if (!found) {
        return false;
      }
    }
    return true;
  } else if (Mode::INT1 == mode) {
    if (int1_slots.empty()) {
      return false;
    }
    const size_t mask = int1_slots.size() - 1;
    const Int1Slot *slots = int1_slots.data();
    const common::ObObjType t0 = col_types[0];
    for (int64_t i = 0; i < n; ++i) {
      const common::ObNewRange &r = ranges.at(i);
      if (OB_UNLIKELY(!r.is_single_rowkey() || r.start_key_.get_obj_cnt() != 1)) {
        return false;
      }
      const common::ObObj &o0 = r.start_key_.get_obj_ptr()[0];
      uint64_t k0 = 0;
      if (OB_UNLIKELY(o0.get_type() != t0 || !extract_fast_int(o0, k0))) {
        return false;
      }
      size_t pos = static_cast<size_t>(splitmix64(k0)) & mask;
      bool found = false;
      while (0 != slots[pos].occupied) {
        if (slots[pos].k0 == k0) {
          out_doc_ids[i] = slots[pos].doc_id;
          found = true;
          break;
        }
        pos = (pos + 1) & mask;
      }
      if (!found) {
        return false;
      }
    }
    return true;
  } else {
    std::string encoded;
    encoded.reserve(64);
    for (int64_t i = 0; i < n; ++i) {
      const common::ObNewRange &r = ranges.at(i);
      if (OB_UNLIKELY(!r.is_single_rowkey() || r.start_key_.get_obj_cnt() != col_cnt)) {
        return false;
      }
      if (!ObFtsTabletCacheMgr::encode_canonical_rowkey(r.start_key_, encoded)) {
        return false;
      }
      auto it = bytes_map.find(encoded);
      if (it == bytes_map.end()) {
        return false;
      }
      out_doc_ids[i] = it->second;
    }
    return true;
  }
}

ObFtsTabletCacheMgr &ObFtsTabletCacheMgr::get_instance()
{
  static ObFtsTabletCacheMgr instance;
  return instance;
}

ObFtsTabletCacheMgr::ObFtsTabletCacheMgr()
  : posting_bytes_(0),
    rowkey_doc_bytes_(0),
    lru_clock_(1)
{}

bool ObFtsTabletCacheMgr::encode_canonical_token(common::ObCollationType cs_type,
                                                 const common::ObString &token,
                                                 std::string &out_key)
{
  out_key.clear();
  if (token.length() <= 0 || OB_ISNULL(token.ptr())) {
    return false;
  }
  const uint16_t cs_u16 = static_cast<uint16_t>(cs_type);
  if (common::CS_TYPE_BINARY == cs_type) {
    if (token.length() > 256) {
      return false;
    }
    out_key.resize(2 + static_cast<size_t>(token.length()));
    std::memcpy(&out_key[0], &cs_u16, 2);
    std::memcpy(&out_key[2], token.ptr(), static_cast<size_t>(token.length()));
    return true;
  }
  if (token.length() > 128) {
    return false;
  }
  char sk_buf[1056];
  bool is_valid_unicode = false;
  const size_t sk_len = common::ObCharset::sortkey_var_len(
      cs_type,
      token.ptr(),
      static_cast<int64_t>(token.length()),
      sk_buf,
      static_cast<int64_t>(sizeof(sk_buf)),
      false /* use_memcmp_semantics */,
      is_valid_unicode);
  if (!is_valid_unicode || sk_len >= sizeof(sk_buf)) {
    return false;
  }
  out_key.resize(2 + sk_len);
  std::memcpy(&out_key[0], &cs_u16, 2);
  if (sk_len > 0) {
    std::memcpy(&out_key[2], sk_buf, sk_len);
  }
  return true;
}

bool ObFtsTabletCacheMgr::encode_canonical_rowkey(const common::ObRowkey &rowkey,
                                                  std::string &out_key)
{
  out_key.clear();
  const int64_t cnt = rowkey.get_obj_cnt();
  const common::ObObj *objs = rowkey.get_obj_ptr();
  if (cnt <= 0 || cnt > 16 || OB_ISNULL(objs)) {
    return false;
  }
  char sk_buf[1056];
  for (int64_t i = 0; i < cnt; ++i) {
    const common::ObObj &obj = objs[i];
    if (obj.is_null() || obj.is_min_value() || obj.is_max_value()) {
      return false;
    }
    const common::ObObjType t = obj.get_type();
    if (common::ob_is_int_tc(t)) {
      const char tag = 0x01;
      const uint64_t v = static_cast<uint64_t>(obj.get_int());
      out_key.push_back(tag);
      out_key.append(reinterpret_cast<const char *>(&v), sizeof(v));
    } else if (common::ob_is_uint_tc(t)) {
      const char tag = 0x02;
      const uint64_t v = obj.get_uint64();
      out_key.push_back(tag);
      out_key.append(reinterpret_cast<const char *>(&v), sizeof(v));
    } else if (common::ob_is_string_tc(t)) {
      const common::ObCollationType cs = obj.get_collation_type();
      const common::ObString str = obj.get_string();
      if (common::CS_TYPE_BINARY == cs) {
        if (str.length() > 512) {
          return false;
        }
        const char tag = 0x03;
        const uint32_t len = static_cast<uint32_t>(str.length());
        out_key.push_back(tag);
        out_key.append(reinterpret_cast<const char *>(&len), sizeof(len));
        if (len > 0 && OB_NOT_NULL(str.ptr())) {
          out_key.append(str.ptr(), len);
        }
      } else {
        if (str.length() > 128) {
          return false;
        }
        bool is_valid_unicode = false;
        size_t sk_len = 0;
        if (str.length() > 0 && OB_NOT_NULL(str.ptr())) {
          sk_len = common::ObCharset::sortkey_var_len(
              cs,
              str.ptr(),
              static_cast<int64_t>(str.length()),
              sk_buf,
              static_cast<int64_t>(sizeof(sk_buf)),
              false /* use_memcmp_semantics */,
              is_valid_unicode);
          if (!is_valid_unicode || sk_len >= sizeof(sk_buf)) {
            return false;
          }
        }
        const char tag = 0x04;
        const uint16_t cs_u16 = static_cast<uint16_t>(cs);
        const uint32_t len = static_cast<uint32_t>(sk_len);
        out_key.push_back(tag);
        out_key.append(reinterpret_cast<const char *>(&cs_u16), sizeof(cs_u16));
        out_key.append(reinterpret_cast<const char *>(&len), sizeof(len));
        if (sk_len > 0) {
          out_key.append(sk_buf, sk_len);
        }
      }
    } else {
      return false;
    }
  }
  return true;
}

bool ObFtsTabletCacheMgr::get_token_postings(
    const share::ObLSID &ls_id,
    const common::ObTabletID &inv_tablet_id,
    int64_t schema_version,
    common::ObCollationType cs_type,
    const common::ObString &token,
    const ObTabletQuiescentState &cur_state,
    std::shared_ptr<const FtsTokenPostingSnapshot> &out_snap)
{
  out_snap.reset();
  if (!cur_state.is_quiescent || !inv_tablet_id.is_valid()) {
    return false;
  }
  std::string canon_token;
  if (!encode_canonical_token(cs_type, token, canon_token)) {
    return false;
  }
  CacheShard &shard = shards_[shard_index(inv_tablet_id.id())];
  const TabletEpochKey tkey{ls_id.id(), inv_tablet_id.id()};
  common::TCRWLock::RLockGuard guard(shard.lock);
  auto bucket_it = shard.inv_tablets.find(tkey);
  if (bucket_it == shard.inv_tablets.end()) {
    return false;
  }
  const InvTabletBucket &bucket = bucket_it->second;
  if (bucket.tablet_sig != cur_state.tablet_sig
      || bucket.max_commit_scn != cur_state.max_commit_scn
      || bucket.schema_version != schema_version) {
    return false;
  }
  auto tok_it = bucket.tokens.find(canon_token);
  if (tok_it == bucket.tokens.end() || nullptr == tok_it->second) {
    return false;
  }
  touch_tick(tok_it->second->last_access_tick, lru_clock_);
  out_snap = tok_it->second;
  return true;
}

void ObFtsTabletCacheMgr::put_token_postings(
    const share::ObLSID &ls_id,
    const common::ObTabletID &inv_tablet_id,
    int64_t schema_version,
    common::ObCollationType cs_type,
    const common::ObString &token,
    const std::shared_ptr<FtsTokenPostingSnapshot> &snap)
{
  if (nullptr == snap || !inv_tablet_id.is_valid() || snap->approx_bytes > kMaxPostingCacheBytes / 4) {
    return;
  }
  std::string canon_token;
  if (!encode_canonical_token(cs_type, token, canon_token)) {
    return;
  }
  snap->last_access_tick.store(next_tick(), std::memory_order_relaxed);
  const size_t entry_bytes = snap->approx_bytes + canon_token.size() + 64;

  CacheShard &shard = shards_[shard_index(inv_tablet_id.id())];
  const TabletEpochKey tkey{ls_id.id(), inv_tablet_id.id()};
  {
    common::TCRWLock::WLockGuard guard(shard.lock);
    InvTabletBucket &bucket = shard.inv_tablets[tkey];
    if (bucket.tablet_sig != snap->tablet_sig
        || bucket.max_commit_scn != snap->max_commit_scn
        || bucket.schema_version != schema_version) {
      // Epoch or schema changed: reclaim all stale tokens for this tablet immediately.
      if (bucket.total_bytes > 0) {
        sub_bytes_clamped(posting_bytes_, bucket.total_bytes);
      }
      bucket.tokens.clear();
      bucket.total_bytes = 0;
      bucket.tablet_sig = snap->tablet_sig;
      bucket.max_commit_scn = snap->max_commit_scn;
      bucket.schema_version = schema_version;
    }
    auto it = bucket.tokens.find(canon_token);
    if (it != bucket.tokens.end() && nullptr != it->second) {
      const size_t old_bytes = it->second->approx_bytes + canon_token.size() + 64;
      sub_bytes_clamped(posting_bytes_, old_bytes);
      bucket.total_bytes = (bucket.total_bytes > old_bytes) ? (bucket.total_bytes - old_bytes) : 0;
      it->second = snap;
    } else {
      bucket.tokens.emplace(std::move(canon_token), snap);
    }
    bucket.total_bytes += entry_bytes;
    posting_bytes_.fetch_add(entry_bytes, std::memory_order_relaxed);
  }
  if (posting_bytes_.load(std::memory_order_relaxed) > kMaxPostingCacheBytes) {
    evict_postings_if_needed();
  }
}

bool ObFtsTabletCacheMgr::get_bm25_stats(
    const share::ObLSID &ls_id,
    const common::ObTabletID &inv_tablet_id,
    const common::ObTabletID &total_doc_cnt_tablet_id,
    int64_t schema_version,
    int64_t plan_estimated_total_doc_cnt,
    bool need_avg_doc_len_est,
    bool can_est_by_sum_skip_index,
    const ObTabletQuiescentState &cur_state,
    int64_t &out_total_doc_cnt,
    double &out_avg_doc_token_cnt)
{
  if (!cur_state.is_quiescent || !inv_tablet_id.is_valid()) {
    return false;
  }
  const uint8_t flags = static_cast<uint8_t>((need_avg_doc_len_est ? 1U : 0U)
                                             | (can_est_by_sum_skip_index ? 2U : 0U));
  const Bm25StatsKey key{
      ls_id.id(),
      inv_tablet_id.id(),
      total_doc_cnt_tablet_id.is_valid() ? total_doc_cnt_tablet_id.id() : 0ULL,
      schema_version,
      plan_estimated_total_doc_cnt,
      flags};
  CacheShard &shard = shards_[shard_index(inv_tablet_id.id())];
  common::TCRWLock::RLockGuard guard(shard.lock);
  auto it = shard.bm25_stats.find(key);
  if (it == shard.bm25_stats.end()) {
    return false;
  }
  if (it->second.combined_sig != cur_state.tablet_sig
      || it->second.max_commit_scn != cur_state.max_commit_scn) {
    return false;
  }
  touch_tick(it->second.last_access_tick, lru_clock_);
  out_total_doc_cnt = it->second.total_doc_cnt;
  out_avg_doc_token_cnt = it->second.avg_doc_token_cnt;
  return true;
}

void ObFtsTabletCacheMgr::put_bm25_stats(
    const share::ObLSID &ls_id,
    const common::ObTabletID &inv_tablet_id,
    const common::ObTabletID &total_doc_cnt_tablet_id,
    int64_t schema_version,
    int64_t plan_estimated_total_doc_cnt,
    bool need_avg_doc_len_est,
    bool can_est_by_sum_skip_index,
    const ObTabletQuiescentState &cur_state,
    int64_t total_doc_cnt,
    double avg_doc_token_cnt)
{
  if (!cur_state.is_quiescent || !inv_tablet_id.is_valid()) {
    return;
  }
  const uint8_t flags = static_cast<uint8_t>((need_avg_doc_len_est ? 1U : 0U)
                                             | (can_est_by_sum_skip_index ? 2U : 0U));
  const Bm25StatsKey key{
      ls_id.id(),
      inv_tablet_id.id(),
      total_doc_cnt_tablet_id.is_valid() ? total_doc_cnt_tablet_id.id() : 0ULL,
      schema_version,
      plan_estimated_total_doc_cnt,
      flags};
  const uint64_t tick = next_tick();
  CacheShard &shard = shards_[shard_index(inv_tablet_id.id())];
  common::TCRWLock::WLockGuard guard(shard.lock);
  if (shard.bm25_stats.size() > 1024) {
    // Reclaim entries for dropped tablets or stale versions.
    for (auto it = shard.bm25_stats.begin(); it != shard.bm25_stats.end(); ) {
      if (!tablet_exists_in_ls(common::ObTabletID(it->first.inv_tablet_id))) {
        it = shard.bm25_stats.erase(it);
      } else {
        ++it;
      }
    }
    if (shard.bm25_stats.size() > 1024) {
      shard.bm25_stats.clear();
    }
  }
  FtsBm25StatsSnapshot &entry = shard.bm25_stats[key];
  entry.combined_sig = cur_state.tablet_sig;
  entry.max_commit_scn = cur_state.max_commit_scn;
  entry.schema_version = schema_version;
  entry.total_doc_cnt = total_doc_cnt;
  entry.avg_doc_token_cnt = avg_doc_token_cnt;
  entry.plan_estimated_total_doc_cnt = plan_estimated_total_doc_cnt;
  entry.need_avg_doc_len_est = need_avg_doc_len_est;
  entry.can_est_by_sum_skip_index = can_est_by_sum_skip_index;
  entry.last_access_tick.store(tick, std::memory_order_relaxed);
}

bool ObFtsTabletCacheMgr::lookup_rowkey_docs(
    const share::ObLSID &ls_id,
    const common::ObTabletID &rowkey_doc_tablet_id,
    int64_t schema_version,
    const ObTabletQuiescentState &cur_state,
    const common::ObIArray<common::ObNewRange> &ranges,
    uint64_t *out_doc_ids)
{
  if (!cur_state.is_quiescent || !rowkey_doc_tablet_id.is_valid()
      || ranges.empty() || OB_ISNULL(out_doc_ids)) {
    return false;
  }
  CacheShard &shard = shards_[shard_index(rowkey_doc_tablet_id.id())];
  const TabletEpochKey tkey{ls_id.id(), rowkey_doc_tablet_id.id()};
  common::TCRWLock::RLockGuard guard(shard.lock);
  auto it = shard.rowkey_docs.find(tkey);
  if (it == shard.rowkey_docs.end() || nullptr == it->second) {
    return false;
  }
  const FtsRowkeyDocTable &tbl = *it->second;
  if (tbl.tablet_sig != cur_state.tablet_sig
      || tbl.max_commit_scn != cur_state.max_commit_scn
      || tbl.schema_version != schema_version) {
    return false;
  }
  if (!tbl.lookup_batch(ranges, out_doc_ids)) {
    return false;
  }
  touch_tick(tbl.last_access_tick, lru_clock_);
  return true;
}

void ObFtsTabletCacheMgr::populate_rowkey_docs(
    const share::ObLSID &ls_id,
    const common::ObTabletID &rowkey_doc_tablet_id,
    int64_t schema_version,
    const ObTabletQuiescentState &cur_state,
    const common::ObIArray<common::ObNewRange> &ranges,
    const uint64_t *doc_ids,
    int64_t count)
{
  if (!cur_state.is_quiescent || !rowkey_doc_tablet_id.is_valid()
      || count <= 0 || OB_ISNULL(doc_ids) || ranges.count() < count) {
    return;
  }
  CacheShard &shard = shards_[shard_index(rowkey_doc_tablet_id.id())];
  const TabletEpochKey tkey{ls_id.id(), rowkey_doc_tablet_id.id()};

  // Retry at most twice if a concurrent cold reader publishes a peer batch
  // for the same quiescent epoch while we build outside the write lock.
  for (int attempt = 0; attempt < 2; ++attempt) {
    std::shared_ptr<FtsRowkeyDocTable> observed;
    {
      common::TCRWLock::RLockGuard rguard(shard.lock);
      auto it = shard.rowkey_docs.find(tkey);
      if (it != shard.rowkey_docs.end()) {
        observed = it->second;
      }
    }

    std::shared_ptr<FtsRowkeyDocTable> built;
    if (!build_merged_rowkey_doc_table(observed,
                                       cur_state.tablet_sig,
                                       cur_state.max_commit_scn,
                                       schema_version,
                                       ranges,
                                       doc_ids,
                                       count,
                                       built)) {
      return;
    }
    if (built->approx_bytes > kMaxRowkeyDocCacheBytes / 2) {
      return;
    }
    built->last_access_tick.store(next_tick(), std::memory_order_relaxed);

    bool published = false;
    {
      common::TCRWLock::WLockGuard wguard(shard.lock);
      auto it = shard.rowkey_docs.find(tkey);
      std::shared_ptr<FtsRowkeyDocTable> current =
          (it != shard.rowkey_docs.end()) ? it->second : nullptr;
      if (current == observed) {
        if (nullptr != current) {
          sub_bytes_clamped(rowkey_doc_bytes_, current->approx_bytes);
        }
        rowkey_doc_bytes_.fetch_add(built->approx_bytes, std::memory_order_relaxed);
        shard.rowkey_docs[tkey] = std::move(built);
        published = true;
      }
    }
    if (published) {
      break;
    }
  }

  if (rowkey_doc_bytes_.load(std::memory_order_relaxed) > kMaxRowkeyDocCacheBytes) {
    evict_rowkey_docs_if_needed();
  }
}

void ObFtsTabletCacheMgr::evict_tablet(const share::ObLSID &ls_id,
                                       const common::ObTabletID &tablet_id)
{
  if (!tablet_id.is_valid()) {
    return;
  }
  CacheShard &shard = shards_[shard_index(tablet_id.id())];
  const TabletEpochKey tkey{ls_id.id(), tablet_id.id()};
  common::TCRWLock::WLockGuard guard(shard.lock);
  auto inv_it = shard.inv_tablets.find(tkey);
  if (inv_it != shard.inv_tablets.end()) {
    sub_bytes_clamped(posting_bytes_, inv_it->second.total_bytes);
    shard.inv_tablets.erase(inv_it);
  }
  auto rk_it = shard.rowkey_docs.find(tkey);
  if (rk_it != shard.rowkey_docs.end()) {
    if (nullptr != rk_it->second) {
      sub_bytes_clamped(rowkey_doc_bytes_, rk_it->second->approx_bytes);
    }
    shard.rowkey_docs.erase(rk_it);
  }
  for (auto it = shard.bm25_stats.begin(); it != shard.bm25_stats.end(); ) {
    if (it->first.ls_id == ls_id.id()
        && (it->first.inv_tablet_id == tablet_id.id()
            || it->first.doc_cnt_tablet_id == tablet_id.id())) {
      it = shard.bm25_stats.erase(it);
    } else {
      ++it;
    }
  }
}

void ObFtsTabletCacheMgr::evict_all()
{
  for (size_t i = 0; i < kShardCount; ++i) {
    common::TCRWLock::WLockGuard guard(shards_[i].lock);
    shards_[i].inv_tablets.clear();
    shards_[i].bm25_stats.clear();
    shards_[i].rowkey_docs.clear();
  }
  posting_bytes_.store(0, std::memory_order_relaxed);
  rowkey_doc_bytes_.store(0, std::memory_order_relaxed);
}

bool ObFtsTabletCacheMgr::tablet_exists_in_ls(const common::ObTabletID &tablet_id)
{
  if (!tablet_id.is_valid()) {
    return false;
  }
  storage::ObLSService *ls_service =
      ::oceanbase::share::server_service<storage::ObLSService>();
  storage::ObLS *ls = nullptr;
  storage::ObTabletHandle handle;
  if (OB_ISNULL(ls_service)
      || common::OB_SUCCESS != ls_service->get_ls(ls)
      || OB_ISNULL(ls)) {
    return true;  // conservative during startup/teardown
  }
  return common::OB_SUCCESS == ls->get_tablet(tablet_id, handle)
      && OB_NOT_NULL(handle.get_obj());
}

void ObFtsTabletCacheMgr::evict_postings_if_needed()
{
  static std::atomic<bool> evicting(false);
  if (evicting.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  const size_t target_bytes = (kMaxPostingCacheBytes * 3) / 4;

  // Pass 1: reclaim dropped / non-existent tablets first.
  for (size_t s = 0; s < kShardCount; ++s) {
    common::TCRWLock::WLockGuard guard(shards_[s].lock);
    for (auto it = shards_[s].inv_tablets.begin(); it != shards_[s].inv_tablets.end(); ) {
      if (!tablet_exists_in_ls(common::ObTabletID(it->first.tablet_id))) {
        sub_bytes_clamped(posting_bytes_, it->second.total_bytes);
        it = shards_[s].inv_tablets.erase(it);
      } else {
        ++it;
      }
    }
  }

  // Pass 2: LRU eviction of oldest token posting snapshots across shards.
  if (posting_bytes_.load(std::memory_order_relaxed) > target_bytes) {
    for (size_t s = 0; s < kShardCount
         && posting_bytes_.load(std::memory_order_relaxed) > target_bytes; ++s) {
      common::TCRWLock::WLockGuard guard(shards_[s].lock);
      struct Candidate
      {
        TabletEpochKey tkey;
        std::string token;
        uint64_t tick;
        size_t bytes;
      };
      std::vector<Candidate> cands;
      for (const auto &bkv : shards_[s].inv_tablets) {
        for (const auto &tkv : bkv.second.tokens) {
          if (nullptr != tkv.second) {
            cands.push_back(Candidate{
                bkv.first,
                tkv.first,
                tkv.second->last_access_tick.load(std::memory_order_relaxed),
                tkv.second->approx_bytes + tkv.first.size() + 64});
          }
        }
      }
      std::sort(cands.begin(), cands.end(),
                [](const Candidate &a, const Candidate &b) { return a.tick < b.tick; });
      const size_t evict_cnt = std::max<size_t>(1, cands.size() / 2);
      for (size_t i = 0; i < evict_cnt && i < cands.size(); ++i) {
        auto bit = shards_[s].inv_tablets.find(cands[i].tkey);
        if (bit != shards_[s].inv_tablets.end()) {
          auto tit = bit->second.tokens.find(cands[i].token);
          if (tit != bit->second.tokens.end()) {
            bit->second.tokens.erase(tit);
            bit->second.total_bytes = (bit->second.total_bytes > cands[i].bytes)
                ? (bit->second.total_bytes - cands[i].bytes) : 0;
            sub_bytes_clamped(posting_bytes_, cands[i].bytes);
          }
          if (bit->second.tokens.empty()) {
            shards_[s].inv_tablets.erase(bit);
          }
        }
      }
    }
  }
  evicting.store(false, std::memory_order_release);
}

void ObFtsTabletCacheMgr::evict_rowkey_docs_if_needed()
{
  static std::atomic<bool> evicting(false);
  if (evicting.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  const size_t target_bytes = (kMaxRowkeyDocCacheBytes * 3) / 4;

  // Pass 1: reclaim dropped / non-existent tablets first.
  for (size_t s = 0; s < kShardCount; ++s) {
    common::TCRWLock::WLockGuard guard(shards_[s].lock);
    for (auto it = shards_[s].rowkey_docs.begin(); it != shards_[s].rowkey_docs.end(); ) {
      if (!tablet_exists_in_ls(common::ObTabletID(it->first.tablet_id))) {
        if (nullptr != it->second) {
          sub_bytes_clamped(rowkey_doc_bytes_, it->second->approx_bytes);
        }
        it = shards_[s].rowkey_docs.erase(it);
      } else {
        ++it;
      }
    }
  }

  // Pass 2: evict oldest-accessed tablet maps until under target budget.
  if (rowkey_doc_bytes_.load(std::memory_order_relaxed) > target_bytes) {
    for (size_t s = 0; s < kShardCount
         && rowkey_doc_bytes_.load(std::memory_order_relaxed) > target_bytes; ++s) {
      common::TCRWLock::WLockGuard guard(shards_[s].lock);
      struct Candidate
      {
        TabletEpochKey tkey;
        uint64_t tick;
        size_t bytes;
      };
      std::vector<Candidate> cands;
      for (const auto &kv : shards_[s].rowkey_docs) {
        if (nullptr != kv.second) {
          cands.push_back(Candidate{
              kv.first,
              kv.second->last_access_tick.load(std::memory_order_relaxed),
              kv.second->approx_bytes});
        }
      }
      std::sort(cands.begin(), cands.end(),
                [](const Candidate &a, const Candidate &b) { return a.tick < b.tick; });
      const size_t evict_cnt = std::max<size_t>(1, cands.size() / 2);
      for (size_t i = 0; i < evict_cnt && i < cands.size(); ++i) {
        auto it = shards_[s].rowkey_docs.find(cands[i].tkey);
        if (it != shards_[s].rowkey_docs.end()) {
          if (nullptr != it->second) {
            sub_bytes_clamped(rowkey_doc_bytes_, it->second->approx_bytes);
          }
          shards_[s].rowkey_docs.erase(it);
        }
      }
    }
  }
  evicting.store(false, std::memory_order_release);
}

} // namespace storage
} // namespace oceanbase
