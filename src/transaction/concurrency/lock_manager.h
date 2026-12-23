// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <condition_variable>
#include <list>
#include <mutex>
#include <unordered_map>

#include "common/config.h"
#include "common/defs.h"
#include "transaction/txn_defs.h"

class Transaction;

inline constexpr const char* GroupLockModeStr[] = {"NON_LOCK", "IS", "IX", "S", "X", "SIX"};

class LockManager {
    /* 加锁类型，包括共享锁、排他锁、意向共享锁、意向排他锁、SIX（意向排他锁+共享锁） */
    enum class LockMode { SHARED, EXCLUSIVE, INTENTION_SHARED, INTENTION_EXCLUSIVE, S_IX };

    /* 用于标识加锁队列中排他性最强的锁类型，例如加锁队列中有SHARED和EXLUSIVE两个加锁操作，则该队列的锁模式为X */
    enum class GroupLockMode { NON_LOCK, IS, IX, S, X, SIX };

    /* 事务的加锁申请 */
    class LockRequest {
    public:
        LockRequest(txn_id_t txn_id, LockMode lock_mode) : txn_id_(txn_id), lock_mode_(lock_mode), granted_(false) {}

        txn_id_t txn_id_;     // 申请加锁的事务ID
        LockMode lock_mode_;  // 事务申请加锁的类型
        bool granted_;        // 该事务是否已经被赋予锁
    };

    /* 数据项上的加锁队列 */
    class LockRequestQueue {
    public:
        std::list<LockRequest> request_queue_;  // 加锁队列
        // 条件变量，用于唤醒正在等待加锁的申请，在no-wait策略下无需使用
        std::condition_variable cv_;
        GroupLockMode group_lock_mode_ = GroupLockMode::NON_LOCK;  // 加锁队列的锁模式
    };

public:
    LockManager() = default;

    ~LockManager() = default;

    bool lock_shared_on_record(Transaction* txn, const Rid& rid, int tab_fd);

    bool lock_exclusive_on_record(Transaction* txn, const Rid& rid, int tab_fd);

    bool lock_shared_on_table(Transaction* txn, int tab_fd);

    bool lock_exclusive_on_table(Transaction* txn, int tab_fd);

    bool lock_IS_on_table(Transaction* txn, int tab_fd);

    bool lock_IX_on_table(Transaction* txn, int tab_fd);

    bool unlock(Transaction* txn, LockDataId lock_data_id);

private:
    /**
     * @brief 申请锁的统一入口。
     * @pre 调用方持有 latch_ 之外的外部上下文；本函数内部加锁保护 lock_table_。
     * @throws TransactionAbortException 处于收缩阶段、非法升级或 No-Wait 冲突时中止事务。
     */
    bool acquire_lock(Transaction* txn, const LockDataId& lock_data_id, LockMode lock_mode);

    /** @brief 返回锁模式在相容矩阵与升级矩阵中的下标。 */
    static int mode_index(LockMode mode);

    /** @brief 判断请求锁与当前组合锁模式是否相容。 */
    static bool is_compatible(LockMode requested, GroupLockMode held);

    /** @brief 判断同一事务能否从 held 升级到 requested。 */
    static bool is_upgrade_allowed(LockMode held, LockMode requested);

    /** @brief 判断同一事务已持有的 held 是否已蕴含 requested。 */
    static bool covers(LockMode held, LockMode requested);

    /** @brief 根据队列中的已授予请求重新计算组合锁模式。 */
    static GroupLockMode recompute_group_lock_mode(const LockRequestQueue& queue);

    std::mutex latch_;                                             // 用于锁表的并发
    std::unordered_map<LockDataId, LockRequestQueue> lock_table_;  // 全局锁表
};
