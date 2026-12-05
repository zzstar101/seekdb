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
#include "data_plane/transaction/ob_tx_desc_access.h"
#include "share/ob_ls_id.h"
#include "share/rc/ob_server_runtime.h"
#include "share/scn.h"
#include "storage/ls/ob_ls.h"
#include "storage/memtable/ob_memtable.h"
#include "storage/ob_i_table.h"
#include "storage/tablet/ob_tablet.h"
#include "storage/tx_storage/ob_ls_service.h"

namespace oceanbase
{
namespace transaction
{
class ObTxDesc;
} // namespace transaction
namespace storage
{

struct ObTabletQuiescentState
{
  bool is_quiescent;
  share::ObLSID ls_id;
  share::SCN max_commit_scn;
  uint64_t tablet_sig;

  ObTabletQuiescentState()
    : is_quiescent(false),
      ls_id(),
      max_commit_scn(share::SCN::min_scn()),
      tablet_sig(0)
  {}

  void reset()
  {
    is_quiescent = false;
    ls_id.reset();
    max_commit_scn = share::SCN::min_scn();
    tablet_sig = 0;
  }

  inline bool is_visible_at(const share::SCN &query_scn) const
  {
    return is_quiescent
        && query_scn.is_valid_and_not_min()
        && (!max_commit_scn.is_valid_and_not_min() || max_commit_scn <= query_scn);
  }

  inline bool matches_snapshot(const ObTabletQuiescentState &other) const
  {
    return is_quiescent
        && other.is_quiescent
        && ls_id == other.ls_id
        && tablet_sig == other.tablet_sig
        && max_commit_scn == other.max_commit_scn;
  }
};

// Shared Fail-Closed MVCC quiescent-state inspector for read-side auxiliary
// caches (FTS inverted/rowkey-doc caches and vector vid-rowkey/merged caches).
//
// Correctness contract:
//   1. Caller transaction must have no uncommitted local write state
//      (tx_desc_is_clean() natively allows clean lazy-tx_id RO transactions).
//   2. Every memtable on the tablet must be a data memtable with
//      write_ref == 0 && pending_cb_cnt == 0 && unsubmitted_cnt == 0 and
//      non-poisoned max_commit_version / max_end_scn (!= SCN::max_scn()).
//   3. Every SSTable must have deterministic upper_trans_version in
//      [0, INT64_MAX) and non-poisoned end_scn.
//   4. max_commit_scn = max(memtable max_commit_version, memtable max_end_scn,
//      SSTable upper_trans_version, SSTable end_scn) must satisfy
//      max_commit_scn <= query_scn so historical REPEATABLE READ snapshots
//      always fail closed.
//   5. Any snapshot publication must bracket storage reads with pre/post
//      matches_snapshot() verification.
class ObTabletQuiescentInspector
{
public:
  static inline uint64_t mix_sig(uint64_t h, uint64_t v)
  {
    return h ^ (v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
  }

  static inline bool is_tx_clean(const transaction::ObTxDesc *tx_desc)
  {
    if (OB_ISNULL(tx_desc)) {
      return true;
    }
    return oceanbase::data_plane::tx_desc_is_clean(tx_desc)
        && !oceanbase::data_plane::tx_desc_has_temporary_tables(tx_desc);
  }

  static inline bool inspect_tablet(const common::ObTabletID &tablet_id,
                                    ObTabletQuiescentState &out_state)
  {
    out_state.reset();
    if (!tablet_id.is_valid()) {
      return false;
    }
    int ret = common::OB_SUCCESS;
    storage::ObLSService *ls_service =
        ::oceanbase::share::server_service<storage::ObLSService>();
    storage::ObLS *ls = nullptr;
    storage::ObTabletHandle tablet_handle;
    if (OB_ISNULL(ls_service) || OB_FAIL(ls_service->get_ls(ls)) || OB_ISNULL(ls)) {
      return false;
    } else if (OB_FAIL(ls->get_tablet(tablet_id, tablet_handle))
               || OB_ISNULL(tablet_handle.get_obj())) {
      return false;
    }

    const storage::ObTablet *tablet = tablet_handle.get_obj();
    const share::ObLSID ls_id(share::ObLSID::SYS_LS_ID);
    share::SCN max_commit_scn = share::SCN::min_scn();
    uint64_t sig = 0x9e3779b97f4a7c15ULL;
    sig = mix_sig(sig, static_cast<uint64_t>(ls_id.id()));
    sig = mix_sig(sig, static_cast<uint64_t>(tablet_id.id()));

    bool quiescent = true;
    storage::ObTablet::ObTableHandleArray memtable_handles;
    if (OB_FAIL(tablet->get_all_memtables_from_memtable_mgr(memtable_handles))) {
      return false;
    }
    sig = mix_sig(sig, static_cast<uint64_t>(memtable_handles.count()));
    for (int64_t i = 0; i < memtable_handles.count(); ++i) {
      const storage::ObTableHandleV2 &handle = memtable_handles.at(i);
      if (!handle.is_valid()
          || OB_ISNULL(handle.get_table())
          || !handle.get_table()->is_data_memtable()) {
        quiescent = false;
        break;
      }
      const memtable::ObMemtable *mt =
          static_cast<const memtable::ObMemtable *>(handle.get_table());
      if (mt->get_write_ref() > 0
          || mt->get_pending_cb_cnt() > 0
          || mt->get_unsubmitted_cnt() > 0) {
        quiescent = false;
        break;
      }
      const share::SCN commit_scn = mt->get_max_commit_version();
      if (share::SCN::max_scn() == commit_scn) {
        quiescent = false;
        break;
      }
      if (commit_scn.is_valid_and_not_min() && commit_scn > max_commit_scn) {
        max_commit_scn = commit_scn;
      }
      const share::SCN end_scn = mt->get_max_end_scn();
      if (share::SCN::max_scn() == end_scn) {
        quiescent = false;
        break;
      }
      if (end_scn.is_valid_and_not_min() && end_scn > max_commit_scn) {
        max_commit_scn = end_scn;
      }
      const share::SCN start_scn = mt->get_start_scn();
      sig = mix_sig(sig, mt->get_commit_seq());
      sig = mix_sig(sig, start_scn.is_valid() ? start_scn.get_val_for_sql() : 0ULL);
      sig = mix_sig(sig, commit_scn.is_valid() ? commit_scn.get_val_for_sql() : 0ULL);
      sig = mix_sig(sig, end_scn.is_valid() ? end_scn.get_val_for_sql() : 0ULL);
    }

    if (quiescent) {
      storage::ObTableStoreIterator sstable_iter;
      if (OB_FAIL(tablet->get_all_sstables(sstable_iter))) {
        return false;
      }
      int64_t sstable_cnt = 0;
      storage::ObITable *tbl = nullptr;
      while (OB_SUCC(sstable_iter.get_next(tbl))) {
        ++sstable_cnt;
        if (OB_ISNULL(tbl)) {
          quiescent = false;
          break;
        }
        const int64_t upper_ver = tbl->get_upper_trans_version();
        if (upper_ver < 0 || INT64_MAX == upper_ver) {
          quiescent = false;
          break;
        }
        if (upper_ver > 0) {
          share::SCN upper_scn;
          if (OB_FAIL(upper_scn.convert_for_tx(upper_ver))) {
            quiescent = false;
            break;
          } else if (upper_scn.is_valid_and_not_min() && upper_scn > max_commit_scn) {
            max_commit_scn = upper_scn;
          }
        }
        const share::SCN start_scn = tbl->get_start_scn();
        const share::SCN end_scn = tbl->get_end_scn();
        if (share::SCN::max_scn() == end_scn) {
          quiescent = false;
          break;
        }
        if (end_scn.is_valid_and_not_min() && end_scn > max_commit_scn) {
          max_commit_scn = end_scn;
        }
        sig = mix_sig(sig, static_cast<uint64_t>(upper_ver));
        sig = mix_sig(sig, start_scn.is_valid() ? start_scn.get_val_for_sql() : 0ULL);
        sig = mix_sig(sig, end_scn.is_valid() ? end_scn.get_val_for_sql() : 0ULL);
        sig = mix_sig(sig, static_cast<uint64_t>(tbl->get_key().table_type_));
      }
      if (quiescent && common::OB_ITER_END != ret) {
        quiescent = false;
      }
      sig = mix_sig(sig, static_cast<uint64_t>(sstable_cnt));
    }

    out_state.is_quiescent = quiescent;
    out_state.ls_id = ls_id;
    out_state.max_commit_scn = max_commit_scn;
    out_state.tablet_sig = sig;
    return true;
  }

  static inline bool inspect_tablet_for_read(const common::ObTabletID &tablet_id,
                                             const share::SCN &query_scn,
                                             const transaction::ObTxDesc *tx_desc,
                                             ObTabletQuiescentState &out_state)
  {
    out_state.reset();
    if (!is_tx_clean(tx_desc) || !query_scn.is_valid_and_not_min()) {
      return false;
    }
    return inspect_tablet(tablet_id, out_state) && out_state.is_visible_at(query_scn);
  }

  static inline bool inspect_tablets_for_read(const common::ObTabletID *tablet_ids,
                                              int64_t count,
                                              const share::SCN &query_scn,
                                              const transaction::ObTxDesc *tx_desc,
                                              ObTabletQuiescentState &combined_state)
  {
    combined_state.reset();
    if (OB_ISNULL(tablet_ids)
        || count <= 0
        || !is_tx_clean(tx_desc)
        || !query_scn.is_valid_and_not_min()) {
      return false;
    }
    share::SCN max_commit_scn = share::SCN::min_scn();
    uint64_t combined_sig = 0x517cc1b727220a95ULL;
    share::ObLSID ls_id;
    for (int64_t i = 0; i < count; ++i) {
      ObTabletQuiescentState st;
      if (!inspect_tablet(tablet_ids[i], st) || !st.is_visible_at(query_scn)) {
        return false;
      }
      if (i == 0) {
        ls_id = st.ls_id;
      } else if (ls_id != st.ls_id) {
        return false;
      }
      if (st.max_commit_scn.is_valid_and_not_min() && st.max_commit_scn > max_commit_scn) {
        max_commit_scn = st.max_commit_scn;
      }
      combined_sig = mix_sig(combined_sig, st.tablet_sig);
    }
    combined_state.is_quiescent = true;
    combined_state.ls_id = ls_id;
    combined_state.max_commit_scn = max_commit_scn;
    combined_state.tablet_sig = combined_sig;
    return true;
  }

  static inline bool inspect_tablet_pair_for_read(const common::ObTabletID &first_tablet_id,
                                                  const common::ObTabletID &second_tablet_id,
                                                  const share::SCN &query_scn,
                                                  const transaction::ObTxDesc *tx_desc,
                                                  ObTabletQuiescentState &combined_state)
  {
    const common::ObTabletID ids[2] = {first_tablet_id, second_tablet_id};
    return inspect_tablets_for_read(ids, 2, query_scn, tx_desc, combined_state);
  }
};

} // namespace storage
} // namespace oceanbase
