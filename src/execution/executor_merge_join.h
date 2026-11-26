// Copyright (c) 2023-2027 Renmin University of China
// SPDX-License-Identifier: MulanPSL-2.0

#pragma once

#include <cstddef>
#include <cstring>
#include <iterator>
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
 * @brief 排序归并连接（Sort-Merge Join）。
 *
 * 左右孩子的输出都已按各自的连接键升序排列（Planner 会在两侧放置 SortExecutor）。
 * 算子同时推进左右两侧，只输出连接键相等、且满足其余连接条件的记录对。
 * 输出记录的布局与嵌套循环连接相同：左孩子记录在前，右孩子记录在后。
 *
 * @note 两侧都可能出现连接键重复的记录。火山模型的孩子算子只能向前迭代，不能回退。
 */
class MergeJoinExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> left_;   // 左孩子，按 left_key_ 升序输出
    std::unique_ptr<AbstractExecutor> right_;  // 右孩子，按 right_key_ 升序输出
    size_t len_;                               // 连接后每条记录的长度
    std::vector<ColMeta> cols_;                // 连接后记录的字段；右孩子字段的 offset 已加上左记录长度

    Condition merge_cond_;                   // 归并键：left_key_ = right_key_
    ColMeta left_key_;                       // 连接键在左孩子记录中的位置
    ColMeta right_key_;                      // 连接键在右孩子记录中的位置
    std::vector<Condition> residual_conds_;  // 其余连接条件，在连接键相等后继续检查

    // ---- 归并过程的状态 ----
    bool end_ = true;            // 是否已经没有结果
    std::unique_ptr<RmRecord> left_cur_;   // 左右两侧各保留一条"待比较"的记录
    std::unique_ptr<RmRecord> right_cur_;
    std::vector<std::unique_ptr<RmRecord>> left_group_;   // 连接键相同的一组左记录
    std::vector<std::unique_ptr<RmRecord>> right_group_;  // 连接键相同的一组右记录
    std::vector<char> key_;                               // 当前这一组连接键的原始字节
    std::vector<std::unique_ptr<RmRecord>> pending_;      // 已算出、尚未返回的结果
    size_t pending_pos_ = 0;

    /** @brief 数值类型统一提升为 double 比较。 */
    static bool is_numeric(ColType type) { return type == TYPE_INT || type == TYPE_FLOAT; }

    static double number_at(ColType type, const char* data) {
        if (type == TYPE_INT) {
            int value = 0;
            memcpy(&value, data, sizeof(value));
            return static_cast<double>(value);
        }
        float value = 0;
        memcpy(&value, data, sizeof(value));
        return static_cast<double>(value);
    }

    /** @brief char(n) 是零填充的定长字段，比较时忽略尾部的填充零。 */
    static std::string_view text_at(const char* data, int len) {
        return std::string_view{data, strnlen(data, static_cast<size_t>(len))};
    }

    /**
     * @brief 比较两个字段取值。
     * @note 长度不同的 char(n)（如 char(8) 与 char(16)）按去掉填充零后的字符串比较，
     *       这样判等结果与嵌套循环连接一致。
     */
    static int compare_cells(ColType left_type,
                             const char* left,
                             int left_len,
                             ColType right_type,
                             const char* right,
                             int right_len) {
        if (is_numeric(left_type) && is_numeric(right_type)) {
            const double left_value = number_at(left_type, left);
            const double right_value = number_at(right_type, right);
            return left_value < right_value ? -1 : (left_value > right_value ? 1 : 0);
        }
        if (left_type == TYPE_STRING && right_type == TYPE_STRING) {
            const int result = text_at(left, left_len).compare(text_at(right, right_len));
            return result < 0 ? -1 : (result > 0 ? 1 : 0);
        }
        throw InternalError("MergeJoinExecutor: incompatible column types in join condition");
    }

    static bool compare_ok(int result, CompOp op) {
        switch (op) {
            case OP_EQ:
                return result == 0;
            case OP_NE:
                return result != 0;
            case OP_LT:
                return result < 0;
            case OP_GT:
                return result > 0;
            case OP_LE:
                return result <= 0;
            case OP_GE:
                return result >= 0;
        }
        return false;
    }

    int compare_join_key(const char* left, const char* right) const {
        return compare_cells(left_key_.type, left + left_key_.offset, left_key_.len, right_key_.type,
                             right + right_key_.offset, right_key_.len);
    }

    int compare_left_to_key(const char* record) const {
        return compare_cells(left_key_.type, record + left_key_.offset, left_key_.len, left_key_.type, key_.data(),
                             static_cast<int>(key_.size()));
    }

    int compare_right_to_key(const char* record) const {
        return compare_cells(right_key_.type, record + right_key_.offset, right_key_.len, left_key_.type, key_.data(),
                             static_cast<int>(key_.size()));
    }

    /** @brief 把左右两条记录拼成一条输出记录（左在前、右在后）。 */
    std::unique_ptr<RmRecord> join_records(const RmRecord& left, const RmRecord& right) const {
        auto record = std::make_unique<RmRecord>(static_cast<int>(len_));
        memcpy(record->data, left.data, left_->tuple_len());
        memcpy(record->data + left_->tuple_len(), right.data, right_->tuple_len());
        return record;
    }

    /** @brief 检查除归并键之外的其他连接条件。 */
    bool passes_residual(const RmRecord& joined) const {
        for (const Condition& cond : residual_conds_) {
            const ColMeta& lhs = *get_col(cols_, cond.lhs_col);
            const char* lhs_data = joined.data + lhs.offset;
            int result = 0;
            if (cond.is_rhs_val) {
                const Value& value = cond.rhs_val;
                if (is_numeric(lhs.type) && is_numeric(value.type)) {
                    const double lhs_value = number_at(lhs.type, lhs_data);
                    const double rhs_value = value.type == TYPE_INT ? static_cast<double>(value.int_val)
                                                                    : static_cast<double>(value.float_val);
                    result = lhs_value < rhs_value ? -1 : (lhs_value > rhs_value ? 1 : 0);
                } else if (lhs.type == TYPE_STRING && value.type == TYPE_STRING) {
                    const int compared = text_at(lhs_data, lhs.len).compare(value.str_val);
                    result = compared < 0 ? -1 : (compared > 0 ? 1 : 0);
                } else {
                    throw InternalError("MergeJoinExecutor: incompatible value type in join condition");
                }
            } else {
                const ColMeta& rhs = *get_col(cols_, cond.rhs_col);
                result = compare_cells(lhs.type, lhs_data, lhs.len, rhs.type, joined.data + rhs.offset, rhs.len);
            }
            if (!compare_ok(result, cond.op)) {
                return false;
            }
        }
        return true;
    }

    /** @brief 取出左孩子的下一条记录；孩子读完时返回 false。 */
    bool fetch_left() {
        if (left_->is_end()) {
            return false;
        }
        left_cur_ = left_->next();
        if (left_cur_ == nullptr) {
            throw InternalError("MergeJoinExecutor: left child returned a null record");
        }
        left_->next_tuple();
        return true;
    }

    bool fetch_right() {
        if (right_->is_end()) {
            return false;
        }
        right_cur_ = right_->next();
        if (right_cur_ == nullptr) {
            throw InternalError("MergeJoinExecutor: right child returned a null record");
        }
        right_->next_tuple();
        return true;
    }

    /**
     * @brief 推进到下一组可以输出的结果，成功的批次放在 pending_ 中。
     * @return 是否找到了至少一条结果；false 表示任意一侧已经耗尽且再无匹配。
     *
     * 两侧都可能出现连接键相同的多条记录，而孩子只能向前读、不能回退，所以键相等时
     * 先把两侧各"同键组"的整组记录缓冲下来，再输出两两组合，最后一起越过这一组。
     */
    bool advance_group() {
        pending_.clear();
        pending_pos_ = 0;

        while (true) {
            if (left_cur_ == nullptr && !fetch_left()) {
                return false;
            }
            if (right_cur_ == nullptr && !fetch_right()) {
                return false;
            }

            const int compared = compare_join_key(left_cur_->data, right_cur_->data);
            if (compared < 0) {
                left_cur_.reset();
                continue;
            }
            if (compared > 0) {
                right_cur_.reset();
                continue;
            }

            // 键相等：记下这个键，把两侧同键的整组记录各收进一个组。
            key_.assign(left_cur_->data + left_key_.offset, left_cur_->data + left_key_.offset + left_key_.len);
            left_group_.clear();
            right_group_.clear();

            while (true) {
                if (left_cur_ == nullptr && !fetch_left()) {
                    break;
                }
                if (compare_left_to_key(left_cur_->data) != 0) {
                    break;
                }
                left_group_.push_back(std::move(left_cur_));
            }
            while (true) {
                if (right_cur_ == nullptr && !fetch_right()) {
                    break;
                }
                if (compare_right_to_key(right_cur_->data) != 0) {
                    break;
                }
                right_group_.push_back(std::move(right_cur_));
            }

            for (const auto& left : left_group_) {
                for (const auto& right : right_group_) {
                    auto record = join_records(*left, *right);
                    if (passes_residual(*record)) {
                        pending_.push_back(std::move(record));
                    }
                }
            }

            if (!pending_.empty()) {
                return true;
            }
            // 这一组全被附加条件过滤掉，继续找下一组。
        }
    }

public:
    /**
     * @param conds conds[0] 为归并键（列与列的 OP_EQ，lhs 来自左孩子、rhs 来自右孩子），其余为附加条件。
     * @throws InternalError conds 为空或 conds[0] 不是列与列的等值条件。
     */
    MergeJoinExecutor(std::unique_ptr<AbstractExecutor> left,
                      std::unique_ptr<AbstractExecutor> right,
                      std::vector<Condition> conds) {
        if (conds.empty() || conds.front().is_rhs_val || conds.front().op != OP_EQ) {
            throw InternalError("MergeJoinExecutor requires a column equality as its first condition");
        }
        left_ = std::move(left);
        right_ = std::move(right);
        len_ = left_->tuple_len() + right_->tuple_len();
        cols_ = left_->cols();
        auto right_cols = right_->cols();
        for (auto& col : right_cols) {
            col.offset += static_cast<int>(left_->tuple_len());
        }
        cols_.insert(cols_.end(), right_cols.begin(), right_cols.end());

        merge_cond_ = conds.front();
        left_key_ = *get_col(left_->cols(), merge_cond_.lhs_col);
        right_key_ = *get_col(right_->cols(), merge_cond_.rhs_col);
        residual_conds_.assign(std::make_move_iterator(conds.begin() + 1), std::make_move_iterator(conds.end()));
    }

    void begin_tuple() override {
        left_cur_.reset();
        right_cur_.reset();
        left_group_.clear();
        right_group_.clear();
        pending_.clear();
        pending_pos_ = 0;
        // 每个孩子只从头部扫描一次，之后只向前推进。
        left_->begin_tuple();
        right_->begin_tuple();
        end_ = !advance_group();
    }

    void next_tuple() override {
        if (end_) {
            return;
        }
        ++pending_pos_;
        if (pending_pos_ >= pending_.size()) {
            end_ = !advance_group();
        }
    }

    std::unique_ptr<RmRecord> next() override {
        if (end_ || pending_pos_ >= pending_.size()) {
            throw InternalError("MergeJoinExecutor::next called after the end");
        }
        const RmRecord& current = *pending_[pending_pos_];
        return std::make_unique<RmRecord>(current.size, current.data);
    }

    bool is_end() const override { return end_; }

    size_t tuple_len() const override { return len_; }

    const std::vector<ColMeta>& cols() const override { return cols_; }

    ColMeta get_col_offset(const TabCol& target) override { return *get_col(cols(), target); }

    std::string executor_type() override { return "MergeJoinExecutor"; }

    Rid& rid() override { return abstract_rid_; }
};
