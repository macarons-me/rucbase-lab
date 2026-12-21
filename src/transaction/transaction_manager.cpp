// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#include "transaction_manager.h"

#include <vector>

#include "system/sm_manager.h"
#include "transaction/concurrency/lock_manager.h"

namespace {

void release_locks(LockManager* lock_manager, Transaction* txn) {
    if (lock_manager == nullptr || txn == nullptr) {
        return;
    }

    // unlock() 可能会修改事务自己的锁集合；先复制，避免遍历时集合发生变化。
    const std::vector<LockDataId> locks(txn->lock_set().begin(), txn->lock_set().end());
    for (const LockDataId& lock_data_id : locks) {
        lock_manager->unlock(txn, lock_data_id);
    }
}

}  // namespace

/**
 * @brief 创建新事务并由 *this 独占。
 * @note 不要从外部传入 Transaction*。所有事务都必须由本函数 make_unique 后放入 txn_map_。
 */
Transaction* TransactionManager::begin(LogManager* log_manager) {
    (void)log_manager;

    const txn_id_t txn_id = next_txn_id_.fetch_add(1);
    auto txn = std::make_unique<Transaction>(txn_id);
    txn->set_start_ts(next_timestamp_.fetch_add(1));
    txn->set_state(TransactionState::GROWING);

    Transaction* transaction = txn.get();
    {
        std::lock_guard<std::mutex> guard(latch_);
        txn_map_.emplace(txn_id, std::move(txn));
    }
    return transaction;
}

/**
 * @brief 事务的提交方法。
 */
void TransactionManager::commit(Transaction* txn, LogManager* log_manager) {
    (void)log_manager;
    if (txn == nullptr) {
        return;
    }

    txn->set_state(TransactionState::COMMITTED);
    release_locks(lock_manager_, txn);
    txn->lock_set().clear();
    txn->write_set().clear();

    std::lock_guard<std::mutex> guard(latch_);
    const auto it = txn_map_.find(txn->get_transaction_id());
    if (it != txn_map_.end() && it->second.get() == txn) {
        txn_map_.erase(it);
    }
}

/**
 * @brief 事务的终止（回滚）方法。
 */
void TransactionManager::abort(Transaction* txn, LogManager* log_manager) {
    (void)log_manager;
    if (txn == nullptr) {
        return;
    }

    txn->set_state(TransactionState::ABORTED);

    // 同一记录可能被多次修改，必须严格按写集的逆序恢复。
    auto& write_set = txn->write_set();
    for (auto it = write_set.rbegin(); it != write_set.rend(); ++it) {
        const WriteRecord& write_record = *it;
        if (sm_manager_ == nullptr) {
            throw InternalError("TransactionManager has no storage manager for rollback");
        }

        const auto handle_it = sm_manager_->fhs_.find(write_record.table_name());
        if (handle_it == sm_manager_->fhs_.end() || handle_it->second == nullptr) {
            throw InternalError("Table handle not found during rollback: " + write_record.table_name());
        }

        RmFileHandle* file_handle = handle_it->second.get();
        switch (write_record.write_type()) {
            case WType::INSERT_TUPLE:
                file_handle->delete_record(write_record.rid(), nullptr);
                break;
            case WType::DELETE_TUPLE:
                if (write_record.record().data == nullptr) {
                    throw InternalError("Missing record image during DELETE rollback");
                }
                file_handle->insert_record(write_record.rid(), write_record.record().data);
                break;
            case WType::UPDATE_TUPLE:
                if (write_record.record().data == nullptr) {
                    throw InternalError("Missing record image during UPDATE rollback");
                }
                file_handle->update_record(write_record.rid(), write_record.record().data, nullptr);
                break;
        }
    }

    write_set.clear();
    release_locks(lock_manager_, txn);
    txn->lock_set().clear();

    std::lock_guard<std::mutex> guard(latch_);
    const auto it = txn_map_.find(txn->get_transaction_id());
    if (it != txn_map_.end() && it->second.get() == txn) {
        txn_map_.erase(it);
    }
}
