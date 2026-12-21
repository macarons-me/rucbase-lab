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

class DeleteExecutor : public AbstractExecutor {
private:
    TabMeta tab_;                   // 表的元数据
    std::vector<Condition> conds_;  // delete的条件
    RmFileHandle* fh_;              // 表的数据文件句柄
    std::vector<Rid> rids_;         // 需要删除的记录的位置
    std::string tab_name_;          // 表名称
    SmManager* sm_manager_;

    /** @brief 取得某个索引对应的 B+ 树句柄。 */
    BPlusTree* index_tree(const IndexMeta& index) const {
        return sm_manager_->indexes_
            .at(sm_manager_->get_index_manager()->make_index_name(tab_name_, index.cols))
            .get();
    }

public:
    DeleteExecutor(SmManager* sm_manager,
                   const std::string& tab_name,
                   std::vector<Condition> conds,
                   std::vector<Rid> rids,
                   Context* context) {
        sm_manager_ = sm_manager;
        tab_name_ = tab_name;
        tab_ = sm_manager_->db_.get_table(tab_name);
        fh_ = sm_manager_->fhs_.at(tab_name).get();
        conds_ = std::move(conds);
        rids_ = std::move(rids);
        context_ = context;
    }

    /**
     * @brief 按 rids_ 删除记录，并按 (key, rid) 删除它在每个索引中的项。
     * @note 同一 key 在普通索引中可能对应多条记录，只能删掉属于当前记录的那一条，
     *       因此这里用索引项的 (key, rid) 做精确删除，而不是按 key 批量删。
     */
    std::unique_ptr<RmRecord> next() override {
        Transaction* txn = context_ != nullptr ? context_->transaction() : nullptr;

        for (const Rid& rid : rids_) {
            // 删除索引项前要先读出记录内容，用于计算它在各索引中的 key。
            auto record = fh_->get_record(rid, context_);
            if (record == nullptr) {
                throw InternalError("DeleteExecutor: record to delete no longer exists");
            }

            for (const IndexMeta& index : tab_.indexes) {
                BPlusTree* tree = index_tree(index);
                std::vector<char> key = index.make_key(record->data);
                tree->delete_entry(key.data(), rid, txn);
            }

            fh_->delete_record(rid, context_);
            if (txn != nullptr) {
                txn->append_write_record(WriteRecord(WType::DELETE_TUPLE, tab_name_, rid, *record));
            }
        }
        return nullptr;
    }

    Rid& rid() override { return abstract_rid_; }
};
