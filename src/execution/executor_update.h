// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/context.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "index/b_plus_tree.h"
#include "index/index_manager.h"
#include "record/rm_defs.h"
#include "record/rm_file_handle.h"
#include "system/sm_manager.h"
#include "system/sm_meta.h"
#include "transaction/transaction.h"

class UpdateExecutor : public AbstractExecutor {
private:
    TabMeta tab_;
    std::vector<Condition> conds_;
    RmFileHandle* fh_;
    std::vector<Rid> rids_;
    std::string tab_name_;
    std::vector<SetClause> set_clauses_;
    SmManager* sm_manager_;

    /** @brief 取得某个索引对应的 B+ 树句柄。 */
    BPlusTree* index_tree(const IndexMeta& index) const {
        return sm_manager_->indexes_
            .at(sm_manager_->get_index_manager()->make_index_name(tab_name_, index.cols))
            .get();
    }

    /** @brief 把一条 SetClause 应用到记录副本上。 */
    void apply_set_clause(const SetClause& clause, char* record) {
        const auto col = tab_.get_col(clause.lhs.col_name);
        const Value& value = clause.rhs;
        if (value.type != col->type) {
            throw IncompatibleTypeError(coltype2str(col->type), coltype2str(value.type));
        }
        if (value.raw == nullptr || value.raw->size != col->len) {
            throw InternalError("Update value is not encoded to the column length");
        }
        std::memcpy(record + col->offset, value.raw->data, static_cast<size_t>(col->len));
    }

public:
    UpdateExecutor(SmManager* sm_manager,
                   const std::string& tab_name,
                   std::vector<SetClause> set_clauses,
                   std::vector<Condition> conds,
                   std::vector<Rid> rids,
                   Context* context) {
        sm_manager_ = sm_manager;
        tab_name_ = tab_name;
        set_clauses_ = std::move(set_clauses);
        tab_ = sm_manager_->db_.get_table(tab_name);
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        conds_ = std::move(conds);
        rids_ = std::move(rids);
        context_ = context;
    }

    /**
     * @brief 按 rids_ 逐条更新记录，并维护表上的全部索引。
     *
     * 处理顺序：先把新记录构造出来，再对所有唯一索引做冲突预检查；只有全部通过才落盘。
     * 这样一旦冲突，抛异常时这一行（记录本身以及它在所有索引中的项）都还没被改动。
     *
     * @throws DuplicateKeyError 新值与某个唯一索引中已有的 key 冲突。把一行的唯一键
     *         更新为它原来的值不算冲突。
     */
    std::unique_ptr<RmRecord> next() override {
        Transaction* txn = context_ != nullptr ? context_->transaction() : nullptr;
        const int record_size = fh_->get_file_hdr().record_size;

        for (const Rid& rid : rids_) {
            auto old_record = fh_->get_record(rid, context_);
            if (old_record == nullptr) {
                throw InternalError("UpdateExecutor: record to update no longer exists");
            }

            // 1. 在副本上完成全部赋值，原记录暂不改动。
            RmRecord new_record(record_size);
            std::memcpy(new_record.data, old_record->data, static_cast<size_t>(record_size));
            for (const SetClause& clause : set_clauses_) {
                apply_set_clause(clause, new_record.data);
            }

            // 2. 唯一索引冲突预检查：先验证，再修改，保证冲突行保持原状。
            for (const IndexMeta& index : tab_.indexes) {
                if (!index.unique) {
                    continue;
                }
                std::vector<char> new_key = index.make_key(new_record.data);
                std::vector<char> old_key = index.make_key(old_record->data);
                if (new_key == old_key) {
                    continue;  // 唯一键改成原值，不算冲突
                }
                std::vector<Rid> existing;
                if (index_tree(index)->get_value(new_key.data(), &existing, txn) && !existing.empty()) {
                    throw DuplicateKeyError();
                }
            }

            // 3. 落盘：先更新记录，再逐个索引做 (旧 key, rid) -> (新 key, rid)。
            fh_->update_record(rid, new_record.data, context_);

            struct AppliedChange {
                BPlusTree* tree;
                std::vector<char> old_key;
                std::vector<char> new_key;
            };
            std::vector<AppliedChange> applied;

            try {
                for (const IndexMeta& index : tab_.indexes) {
                    BPlusTree* tree = index_tree(index);
                    std::vector<char> old_key = index.make_key(old_record->data);
                    std::vector<char> new_key = index.make_key(new_record.data);
                    if (old_key == new_key) {
                        continue;
                    }
                    tree->delete_entry(old_key.data(), rid, txn);
                    tree->insert_entry(new_key.data(), rid, txn);
                    applied.push_back({tree, std::move(old_key), std::move(new_key)});
                }
            } catch (...) {
                // 回滚这一行：撤销已写入的新索引项、恢复旧索引项，最后还原记录。
                for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
                    it->tree->delete_entry(it->new_key.data(), rid, txn);
                    it->tree->insert_entry(it->old_key.data(), rid, txn);
                }
                fh_->update_record(rid, old_record->data, context_);
                throw;
            }
            if (txn != nullptr) {
                txn->append_write_record(WriteRecord(WType::UPDATE_TUPLE, tab_name_, rid, *old_record));
            }
        }
        return nullptr;
    }

    Rid& rid() override { return abstract_rid_; }
};
