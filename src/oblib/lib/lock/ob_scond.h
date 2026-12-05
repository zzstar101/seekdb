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

#ifndef OCEANBASE_LOCK_OB_SCOND_H_
#define OCEANBASE_LOCK_OB_SCOND_H_
#include "lib/ob_define.h"
#include "lib/thread_local/ob_tsi_utils.h"
#include "lib/lock/ob_futex.h"
#include "lib/wait_event/ob_wait_event.h"

namespace oceanbase
{
namespace common
{
struct SimpleCond
{
public:
  SimpleCond(): n_waiters_(0), event_no_(ObWaitEventIds::DEFAULT_COND_WAIT) {}
  SimpleCond(int32_t event_no): n_waiters_(0), event_no_(event_no) {}
  ~SimpleCond() {}

  void init(int32_t event_no) { event_no_ = event_no; }
  uint32_t get_key() { return __atomic_load_n(&futex_.uval(), __ATOMIC_SEQ_CST); }
  bool has_waiters() const { return __atomic_load_n(&n_waiters_, __ATOMIC_SEQ_CST) > 0; }
  int wait(uint32_t key, int64_t timeout) {
    int ret = OB_SUCCESS;
    if (timeout > 0 && get_key() == key) {
      __atomic_fetch_add(&n_waiters_, 1, __ATOMIC_SEQ_CST);
      if (get_key() == key) {
        ret = futex_.wait(key, timeout);
      }
      __atomic_fetch_sub(&n_waiters_, 1, __ATOMIC_SEQ_CST);
    }

    return ret;
  }

  uint32_t signal(uint32_t limit = 1) {
    uint32_t n2wakeup = 0;
    __atomic_fetch_add(&futex_.uval(), 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&n_waiters_, __ATOMIC_SEQ_CST) > 0) {
      n2wakeup = (uint32_t)futex_.wake(limit);
    }
    return n2wakeup;
  }
private:
  lib::ObFutex futex_;
  uint32_t n_waiters_;
  int32_t event_no_;
};

struct SCondReadyFlag
{
public:
  SCondReadyFlag(): lock_(0) {}
  ~SCondReadyFlag() {}
  bool trylock() {
    bool bool_ret = false;
    int value = ATOMIC_LOAD(&lock_);
    if (value <= 0) {
      if (ATOMIC_BCAS(&lock_, value, 1)) {
        bool_ret = true;
      }
    }
    return bool_ret;
  }
  void unlock() { ATOMIC_STORE(&lock_, 0); }
private:
  int lock_;
} CACHE_ALIGNED;

class SCondSimpleCounter
{
public:
  SCondSimpleCounter(): count_(0) {}
  void add(uint32_t x) { ATOMIC_FAA(&count_, x); }
  uint32_t fetch() {
    int64_t sum = ATOMIC_TAS(&count_, 0);
    return (uint32_t)std::min(sum, static_cast<int64_t>(65536));
  }
private:
  int64_t count_;
} CACHE_ALIGNED;

class SCondCounter
{
public:
  enum { CPU_COUNT = OB_MAX_CPU_NUM };
  struct Item
  {
    Item(): count_(0) {}
    int64_t count_ CACHE_ALIGNED;
  };
  SCondCounter() {}
  void add(uint32_t x, uint32_t icpu_id) { ATOMIC_FAA(&count_[icpu_id % CPU_COUNT].count_, x); }
  uint32_t fetch() {
    int64_t sum = 0;
    for(int i = 0; i < CPU_COUNT; i++) {
      if (ATOMIC_LOAD(&count_[i].count_) != 0) {
        sum += ATOMIC_TAS(&count_[i].count_, 0);
      }
    }
    return (uint32_t)std::min(sum, static_cast<int64_t>(65536));
  }
private:
  Item count_[CPU_COUNT];
};

class SCondSimpleIdGen
{
public:
  uint32_t next() { return (uint32_t)icpu_id(); }
  uint32_t get() { return (uint32_t)icpu_id(); }
};

template <int PRIO>
struct SCondTemp
{
public:
  typedef SimpleCond CondPerCpu;
  typedef SCondReadyFlag Lock;
  typedef SCondCounter Counter;
  typedef SCondSimpleIdGen IdGen;
  enum {
    CPU_COUNT = OB_MAX_CPU_NUM,
    COND_COUNT = CPU_COUNT,
    MASK_WORDS = (COND_COUNT + 63) / 64,
    LOOP_LIMIT = 8
  };
  SCondTemp() {
    for (int p = 0; p < PRIO; ++p) {
      for (int w = 0; w < MASK_WORDS; ++w) {
        prepared_mask_[p][w] = 0;
      }
    }
  }
  void signal(uint32_t x = 1, int prio=0, bool fixed_wakeup_order = false) {
    uint32_t icpu_id = id_gen_.get();
    if (fixed_wakeup_order == false) {
      for (int p = PRIO-1; p >= prio && x > 0; p--) {
        const uint32_t woken = conds_[icpu_id % COND_COUNT][p].signal(x);
        x = woken >= x ? 0 : (x - woken);
      }
    }
    if (x > 0) {
      n2wakeup_.add(x, icpu_id);
      int64_t loop_cnt = 0;
      bool locked = false;
      while (loop_cnt < LOOP_LIMIT) {
        if (lock_.trylock()) {
          locked = true;
          do_wakeup(fixed_wakeup_order);
          lock_.unlock();
          break;
        } else {
          PAUSE();
          loop_cnt++;
        }
      }
      if (!locked) {
        do_wakeup(fixed_wakeup_order);
      }
    }
  }
  void prepare(int prio=0, int32_t index = -1) {
    uint32_t id = 0;
    uint32_t key = get_key(prio, id, index);
    id += (prio << 16);
    get_wait_key() = ((uint64_t)id<<32) + key;
  }
  int wait(int64_t timeout){
    uint64_t wait_key = get_wait_key();
    return wait((uint32_t)(wait_key>>32), (uint32_t)wait_key, timeout);
  }
protected:
  uint32_t get_key(int prio, uint32_t& id, int32_t index)
  {
    if (index >= 0) {
      id = index % COND_COUNT;
    } else {
      id = (id_gen_.next() % COND_COUNT);
    }
    const int word = static_cast<int>(id >> 6);
    const uint64_t bit = 1ULL << (id & 63);
    if ((__atomic_load_n(&prepared_mask_[prio][word], __ATOMIC_ACQUIRE) & bit) == 0) {
      __atomic_fetch_or(&prepared_mask_[prio][word], bit, __ATOMIC_SEQ_CST);
    }
    return conds_[id][prio].get_key();
  }
  int wait(uint32_t id, uint32_t key, int64_t timeout) {
    return conds_[((uint16_t)id) % COND_COUNT][id >> 16].wait(key, timeout);
  }
private:
  static inline int ctz64(uint64_t v) {
#if defined(__GNUC__) || defined(__clang__)
    return __builtin_ctzll(v);
#else
    int c = 0;
    while ((v & 1ULL) == 0) {
      v >>= 1;
      ++c;
    }
    return c;
#endif
  }
  static uint64_t& get_wait_key() {
    RLOCAL(uint64_t, key);
    return key;
  }
  void do_wakeup(bool fixed_wakeup_order = false) {
    UNUSED(fixed_wakeup_order);
    uint32_t n2wakeup = n2wakeup_.fetch();
    if (0 == n2wakeup) {
      return;
    }
    uint64_t masks[PRIO][MASK_WORDS];
    // Pass 1: wake slots with confirmed sleeping waiters without dirtying
    // futex words on empty slots.
    for (int p = PRIO - 1; p >= 0; p--) {
      for (int w = 0; w < MASK_WORDS; w++) {
        uint64_t mask = __atomic_load_n(&prepared_mask_[p][w], __ATOMIC_SEQ_CST);
        masks[p][w] = mask;
        while (n2wakeup > 0 && mask != 0) {
          const int bit = ctz64(mask);
          mask &= (mask - 1);
          const int idx = (w << 6) + bit;
          if (idx < COND_COUNT && conds_[idx][p].has_waiters()) {
            const uint32_t woken = conds_[idx][p].signal(n2wakeup);
            n2wakeup = woken >= n2wakeup ? 0 : (n2wakeup - woken);
          }
        }
      }
    }
    // Pass 2 (Dekker safety): if no sleeping waiter was woken in Pass 1, bump
    // futex keys on active prepared slots so any worker between prepare() and
    // wait() observes a key change and retries pop without sleeping.
    for (int p = PRIO - 1; n2wakeup > 0 && p >= 0; p--) {
      for (int w = 0; n2wakeup > 0 && w < MASK_WORDS; w++) {
        uint64_t mask = masks[p][w];
        while (n2wakeup > 0 && mask != 0) {
          const int bit = ctz64(mask);
          mask &= (mask - 1);
          const int idx = (w << 6) + bit;
          if (idx < COND_COUNT) {
            const uint32_t woken = conds_[idx][p].signal(n2wakeup);
            n2wakeup = woken >= n2wakeup ? 0 : (n2wakeup - woken);
          }
        }
      }
    }
  }
private:
  Lock lock_ CACHE_ALIGNED;
  uint64_t prepared_mask_[PRIO][MASK_WORDS];
  CondPerCpu conds_[COND_COUNT][PRIO];
  Counter n2wakeup_;
  IdGen id_gen_;
};

using SCond = SCondTemp<1>;

}; // end namespace common
}; // end namespace oceanbase

#endif /* OCEANBASE_LOCK_OB_SCOND_H_ */
