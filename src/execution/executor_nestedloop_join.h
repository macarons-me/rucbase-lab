// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "common/common.h"
#include "common/defs.h"
#include "common/errors.h"
#include "executor_abstract.h"
#include "record/rm_defs.h"
#include "system/sm_meta.h"

/**
 * @brief 嵌套循环连接（Nested Loop Join）。
 *
 * 对左孩子的每一条记录，把右孩子从头扫描一遍，两两组合后检查连接条件。
 * 输出记录布局：左孩子记录在前，右孩子记录在后，与 cols_ 一致。
 *
 * @note 本实验只要求支持两表连接。孩子算子的迭代接口为
 *       begin_tuple() / is_end() / next() / next_tuple()，右孩子会被重复扫描多次。
 */
class NestedLoopJoinExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> left_;   // 左儿子节点（需要join的表）
    std::unique_ptr<AbstractExecutor> right_;  // 右儿子节点（需要join的表）
    size_t len_;                               // join后获得的每条记录的长度
    std::vector<ColMeta> cols_;                // join后获得的记录的字段

    std::vector<Condition> fed_conds_;  // join条件
    bool is_end_;

    // ---- 迭代状态 ----
    std::unique_ptr<RmRecord> left_rec_;   // 当前左记录
    std::unique_ptr<RmRecord> right_rec_;  // 当前匹配到的右记录

    /** @brief 按列类型比较两个定长字段；char(n) 忽略尾部填充零。 */
    static int compare_field(const char* lhs, const char* rhs, const ColMeta& col) {
        switch (col.type) {
            case TYPE_INT: {
                int lhs_val = 0;
                int rhs_val = 0;
                std::memcpy(&lhs_val, lhs, sizeof(lhs_val));
                std::memcpy(&rhs_val, rhs, sizeof(rhs_val));
                return (lhs_val > rhs_val) - (lhs_val < rhs_val);
            }
            case TYPE_FLOAT: {
                float lhs_val = 0;
                float rhs_val = 0;
                std::memcpy(&lhs_val, lhs, sizeof(lhs_val));
                std::memcpy(&rhs_val, rhs, sizeof(rhs_val));
                return (lhs_val > rhs_val) - (lhs_val < rhs_val);
            }
            case TYPE_STRING: {
                // CHAR 是零填充的定长字段，按去掉填充零后的字符串比较，
                // 这样不同长度的 char(n) 比较结果也与排序归并连接一致。
                const std::string_view lhs_text{lhs, strnlen(lhs, static_cast<size_t>(col.len))};
                const std::string_view rhs_text{rhs, strnlen(rhs, static_cast<size_t>(col.len))};
                const int cmp = lhs_text.compare(rhs_text);
                return (cmp > 0) - (cmp < 0);
            }
        }
        throw InternalError("Unexpected column type in NestedLoopJoin comparison");
    }

    /** @brief 把三值比较结果套用到比较运算符上。 */
    static bool apply_comparison(int cmp, CompOp op) {
        switch (op) {
            case OP_EQ:
                return cmp == 0;
            case OP_NE:
                return cmp != 0;
            case OP_LT:
                return cmp < 0;
            case OP_GT:
                return cmp > 0;
            case OP_LE:
                return cmp <= 0;
            case OP_GE:
                return cmp >= 0;
        }
        throw InternalError("Unexpected comparison operator in NestedLoopJoin");
    }

    /** @brief 拼接左右两条记录（左在前、右在后）。 */
    std::unique_ptr<RmRecord> join_records(const RmRecord& left, const RmRecord& right) const {
        auto record = std::make_unique<RmRecord>(static_cast<int>(len_));
        std::memcpy(record->data, left.data, left_->tuple_len());
        std::memcpy(record->data + left_->tuple_len(), right.data, right_->tuple_len());
        return record;
    }

    /** @brief 判断拼接后的记录是否满足全部连接条件。 */
    bool satisfies(const RmRecord& joined) {
        for (Condition& cond : fed_conds_) {
            const auto lhs_col = get_col(cols_, cond.lhs_col);
            const char* lhs = joined.data + lhs_col->offset;
            int cmp = 0;
            if (cond.is_rhs_val) {
                if (cond.rhs_val.type != lhs_col->type) {
                    throw IncompatibleTypeError(coltype2str(lhs_col->type), coltype2str(cond.rhs_val.type));
                }
                if (cond.rhs_val.raw == nullptr) {
                    cond.rhs_val.init_raw(lhs_col->len);
                } else if (cond.rhs_val.raw->size != lhs_col->len) {
                    throw InternalError("NestedLoopJoin condition value is not encoded to the column length");
                }
                cmp = compare_field(lhs, cond.rhs_val.raw->data, *lhs_col);
            } else {
                const auto rhs_col = get_col(cols_, cond.rhs_col);
                if (rhs_col->type != lhs_col->type) {
                    throw IncompatibleTypeError(coltype2str(lhs_col->type), coltype2str(rhs_col->type));
                }
                cmp = compare_field(lhs, joined.data + rhs_col->offset, *lhs_col);
            }
            if (!apply_comparison(cmp, cond.op)) {
                return false;
            }
        }
        return true;
    }

    /**
     * @brief 从右孩子的当前位置开始找第一条满足条件的记录。
     * @return 是否找到；找到时 right_rec_ 指向该记录。
     */
    bool find_match_in_right() {
        while (!right_->is_end()) {
            auto candidate = right_->next();
            if (candidate == nullptr) {
                throw InternalError("NestedLoopJoinExecutor received a null record from its right child");
            }
            auto joined = join_records(*left_rec_, *candidate);
            if (satisfies(*joined)) {
                right_rec_ = std::move(candidate);
                return true;
            }
            right_->next_tuple();
        }
        return false;
    }

    /** @brief 推进到下一个匹配；右孩子读完后换下一条左记录并重扫右孩子。 */
    void seek_match() {
        while (true) {
            if (find_match_in_right()) {
                return;
            }
            left_->next_tuple();
            if (left_->is_end()) {
                is_end_ = true;
                return;
            }
            left_rec_ = left_->next();
            if (left_rec_ == nullptr) {
                throw InternalError("NestedLoopJoinExecutor received a null record from its left child");
            }
            right_->begin_tuple();
        }
    }

public:
    NestedLoopJoinExecutor(std::unique_ptr<AbstractExecutor> left,
                           std::unique_ptr<AbstractExecutor> right,
                           std::vector<Condition> conds) {
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tuple_len() + right_->tuple_len();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto& col : right_cols) {
            col.offset += static_cast<int>(left_->tuple_len());
        }

        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());
        is_end_ = false;
        fed_conds_ = std::move(conds);
    }

    void begin_tuple() override {
        left_rec_.reset();
        right_rec_.reset();
        left_->begin_tuple();
        right_->begin_tuple();
        is_end_ = false;

        if (left_->is_end()) {
            is_end_ = true;
            return;
        }
        left_rec_ = left_->next();
        if (left_rec_ == nullptr) {
            throw InternalError("NestedLoopJoinExecutor received a null record from its left child");
        }
        seek_match();
    }

    void next_tuple() override {
        if (is_end_) {
            return;
        }
        right_->next_tuple();
        seek_match();
    }

    std::unique_ptr<RmRecord> next() override {
        if (is_end_ || left_rec_ == nullptr || right_rec_ == nullptr) {
            throw InternalError("NestedLoopJoinExecutor::next called after the end");
        }
        return join_records(*left_rec_, *right_rec_);
    }

    bool is_end() const override { return is_end_; }

    size_t tuple_len() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    ColMeta get_col_offset(const TabCol& target) override { return *get_col(cols_, target); }

    std::string executor_type() override { return "NestedLoopJoinExecutor"; }

    Rid& rid() override { return abstract_rid_; }
};
