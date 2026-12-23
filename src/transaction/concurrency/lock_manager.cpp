// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "lock_manager.h"

#include <algorithm>
#include <utility>

#include "transaction/transaction.h"

namespace {

// 下标顺序统一为 IS(0), IX(1), S(2), X(3), SIX(4)。
constexpr bool kCompatibility[5][5] = {
    /* requested \ held */ /* IS   */ {true, true, true, false, true},
    /* IX   */ {true, true, false, false, false},
    /* S    */ {true, false, true, false, false},
    /* X    */ {false, false, false, false, false},
    /* SIX  */ {true, false, false, false, false},
};

// 同一事务升级路径：行 = 已持有，列 = 请求。
constexpr bool kUpgrade[5][5] = {
    /* held \ requested */ /* IS   */ {true, true, true, false, false},
    /* IX   */ {false, true, false, true, false},
    /* S    */ {false, false, true, true, true},
    /* X    */ {false, false, false, true, false},
    /* SIX  */ {false, false, false, false, true},
};

// 同一事务已持有的锁是否已经蕴含请求的锁：行 = 已持有，列 = 请求。
constexpr bool kCovers[5][5] = {
    /* held \ requested */ /* IS   */ {true, false, false, false, false},
    /* IX   */ {true, true, false, false, false},
    /* S    */ {true, false, true, false, false},
    /* X    */ {true, true, true, true, true},
    /* SIX  */ {true, true, true, false, true},
};

}  // namespace

int LockManager::mode_index(LockMode mode) {
    switch (mode) {
        case LockMode::INTENTION_SHARED:
            return 0;
        case LockMode::INTENTION_EXCLUSIVE:
            return 1;
        case LockMode::SHARED:
            return 2;
        case LockMode::EXCLUSIVE:
            return 3;
        case LockMode::S_IX:
            return 4;
    }
    return -1;
}

bool LockManager::is_compatible(LockMode requested, GroupLockMode held) {
    const int req = mode_index(requested);
    const int group = static_cast<int>(held);
    if (req < 0 || group <= 0 || group > 5) {
        return false;
    }
    return kCompatibility[req][group - 1];
}

bool LockManager::is_upgrade_allowed(LockMode held, LockMode requested) {
    const int h = mode_index(held);
    const int r = mode_index(requested);
    if (h < 0 || r < 0) {
        return false;
    }
    return kUpgrade[h][r];
}

bool LockManager::covers(LockMode held, LockMode requested) {
    const int h = mode_index(held);
    const int r = mode_index(requested);
    if (h < 0 || r < 0) {
        return false;
    }
    return kCovers[h][r];
}

LockManager::GroupLockMode LockManager::recompute_group_lock_mode(const LockRequestQueue& queue) {
    bool present[5] = {};
    for (const auto& request : queue.request_queue_) {
        if (request.granted_) {
            present[mode_index(request.lock_mode_)] = true;
        }
    }
    if (present[3]) {
        return GroupLockMode::X;
    }
    if (present[4] || (present[1] && present[2])) {
        return GroupLockMode::SIX;
    }
    if (present[2]) {
        return GroupLockMode::S;
    }
    if (present[1]) {
        return GroupLockMode::IX;
    }
    if (present[0]) {
        return GroupLockMode::IS;
    }
    return GroupLockMode::NON_LOCK;
}

bool LockManager::acquire_lock(Transaction* txn, const LockDataId& lock_data_id, LockMode lock_mode) {
    const txn_id_t txn_id = txn->get_transaction_id();
    if (txn->get_state() == TransactionState::SHRINKING) {
        throw TransactionAbortException(txn_id, AbortReason::LOCK_ON_SHIRINKING);
    }

    std::lock_guard<std::mutex> guard(latch_);
    auto it = lock_table_.find(lock_data_id);
    if (it == lock_table_.end()) {
        // LockRequestQueue 含 condition_variable，不可移动，必须在 map 中就地构造。
        auto& queue = lock_table_.try_emplace(lock_data_id).first->second;
        queue.request_queue_.emplace_back(txn_id, lock_mode);
        queue.request_queue_.back().granted_ = true;
        queue.group_lock_mode_ = recompute_group_lock_mode(queue);
        txn->lock_set().insert(lock_data_id);
        return true;
    }

    auto& queue = it->second;
    auto& requests = queue.request_queue_;
    auto existing = std::find_if(requests.begin(), requests.end(), [txn_id](const LockRequest& req) {
        return req.txn_id_ == txn_id && req.granted_;
    });

    if (existing != requests.end()) {
        const LockMode held = existing->lock_mode_;
        if (covers(held, lock_mode)) {
            return true;
        }
        if (!is_upgrade_allowed(held, lock_mode)) {
            throw TransactionAbortException(txn_id, AbortReason::UPGRADE_CONFLICT);
        }
        // No-Wait：存在其他事务的等待请求时不允许升级，避免等待链形成死锁。
        for (const auto& req : requests) {
            if (!req.granted_ && req.txn_id_ != txn_id) {
                throw TransactionAbortException(txn_id, AbortReason::UPGRADE_CONFLICT);
            }
        }
        // 升级只受其他事务已授予锁的约束，且不允许等待。
        for (const auto& req : requests) {
            if (!req.granted_ || req.txn_id_ == txn_id) {
                continue;
            }
            const auto other_mode = static_cast<GroupLockMode>(mode_index(req.lock_mode_) + 1);
            if (!is_compatible(lock_mode, other_mode)) {
                throw TransactionAbortException(txn_id, AbortReason::UPGRADE_CONFLICT);
            }
        }
        existing->lock_mode_ = lock_mode;
        queue.group_lock_mode_ = recompute_group_lock_mode(queue);
        txn->lock_set().insert(lock_data_id);
        return true;
    }

    // No-Wait 死锁预防：与现有组合锁模式不相容则立即中止，不加入等待队列。
    if (!is_compatible(lock_mode, queue.group_lock_mode_)) {
        throw TransactionAbortException(txn_id, AbortReason::DEADLOCK_PREVENTION);
    }
    requests.emplace_back(txn_id, lock_mode);
    requests.back().granted_ = true;
    queue.group_lock_mode_ = recompute_group_lock_mode(queue);
    txn->lock_set().insert(lock_data_id);
    return true;
}

/**
 * @description: 申请行级共享锁
 * @return {bool} 加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {Rid&} rid 加锁的目标记录ID 记录所在的表的fd
 * @param {int} tab_fd
 */
bool LockManager::lock_shared_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    return acquire_lock(txn, LockDataId(tab_fd, rid, LockDataType::RECORD), LockMode::SHARED);
}

/**
 * @description: 申请行级排他锁
 * @return {bool} 加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {Rid&} rid 加锁的目标记录ID
 * @param {int} tab_fd 记录所在的表的fd
 */
bool LockManager::lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd) {
    return acquire_lock(txn, LockDataId(tab_fd, rid, LockDataType::RECORD), LockMode::EXCLUSIVE);
}

/**
 * @description: 申请表级读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_shared_on_table(Transaction* txn, int tab_fd) {
    return acquire_lock(txn, LockDataId(tab_fd, LockDataType::TABLE), LockMode::SHARED);
}

/**
 * @description: 申请表级写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_exclusive_on_table(Transaction* txn, int tab_fd) {
    return acquire_lock(txn, LockDataId(tab_fd, LockDataType::TABLE), LockMode::EXCLUSIVE);
}

/**
 * @description: 申请表级意向读锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IS_on_table(Transaction* txn, int tab_fd) {
    return acquire_lock(txn, LockDataId(tab_fd, LockDataType::TABLE), LockMode::INTENTION_SHARED);
}

/**
 * @description: 申请表级意向写锁
 * @return {bool} 返回加锁是否成功
 * @param {Transaction*} txn 要申请锁的事务对象指针
 * @param {int} tab_fd 目标表的fd
 */
bool LockManager::lock_IX_on_table(Transaction* txn, int tab_fd) {
    return acquire_lock(txn, LockDataId(tab_fd, LockDataType::TABLE), LockMode::INTENTION_EXCLUSIVE);
}

/**
 * @description: 释放锁
 * @return {bool} 返回解锁是否成功
 * @param {Transaction*} txn 要释放锁的事务对象指针
 * @param {LockDataId} lock_data_id 要释放的锁ID
 */
bool LockManager::unlock(Transaction* txn, LockDataId lock_data_id) {
    std::lock_guard<std::mutex> guard(latch_);
    auto it = lock_table_.find(lock_data_id);
    if (it == lock_table_.end()) {
        txn->lock_set().erase(lock_data_id);
        return false;
    }

    auto& queue = it->second;
    const txn_id_t txn_id = txn->get_transaction_id();
    for (auto req = queue.request_queue_.begin(); req != queue.request_queue_.end();) {
        if (req->txn_id_ == txn_id) {
            req = queue.request_queue_.erase(req);
        } else {
            ++req;
        }
    }
    queue.group_lock_mode_ = recompute_group_lock_mode(queue);
    if (queue.request_queue_.empty()) {
        lock_table_.erase(it);
    }
    txn->lock_set().erase(lock_data_id);
    return true;
}
