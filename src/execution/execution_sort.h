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
 * @brief 按单个字段对子算子的输出排序。
 *
 * 用于 ORDER BY，也作为排序归并连接两侧的输入。输出记录的字段布局与子算子完全相同。
 * 框架只支持单个排序键；如需多键排序，可自行扩展数据结构。
 *
 * 实现思路：子算子只能向前迭代，而排序必须先看到全部数据，因此 begin_tuple() 一次读完
 * 孩子的所有输出放进内存，排序后按位置逐个返回。孩子只会被 begin_tuple() 一次。
 */
class SortExecutor : public AbstractExecutor {
private:
    std::unique_ptr<AbstractExecutor> prev_;  // 子算子
    ColMeta sort_col_;                        // 排序字段在子算子输出记录中的位置和类型
    bool is_desc_;                            // 是否降序

    std::vector<std::unique_ptr<RmRecord>> records_;  // 已排好序的全部记录
    size_t position_ = 0;                             // 当前结果在 records_ 中的下标
    bool end_ = true;                                 // 是否已经没有结果

    /**
     * @brief 比较两条记录在排序字段上的取值。
     * @return 负数表示 lhs 排在 rhs 前面，0 表示相等，正数反之。
     * @note char(n) 按去掉尾部填充零后的字符串比较，与 SQL 的字符串语义一致。
     */
    int compare_at(const RmRecord& lhs, const RmRecord& rhs) const {
        const char* left = lhs.data + sort_col_.offset;
        const char* right = rhs.data + sort_col_.offset;
        switch (sort_col_.type) {
            case TYPE_INT: {
                int left_value = 0;
                int right_value = 0;
                memcpy(&left_value, left, sizeof(left_value));
                memcpy(&right_value, right, sizeof(right_value));
                return left_value < right_value ? -1 : (left_value > right_value ? 1 : 0);
            }
            case TYPE_FLOAT: {
                float left_value = 0;
                float right_value = 0;
                memcpy(&left_value, left, sizeof(left_value));
                memcpy(&right_value, right, sizeof(right_value));
                return left_value < right_value ? -1 : (left_value > right_value ? 1 : 0);
            }
            case TYPE_STRING: {
                const auto left_text = std::string_view{left, strnlen(left, static_cast<size_t>(sort_col_.len))};
                const auto right_text = std::string_view{right, strnlen(right, static_cast<size_t>(sort_col_.len))};
                const int result = left_text.compare(right_text);
                return result < 0 ? -1 : (result > 0 ? 1 : 0);
            }
            default:
                throw InternalError("SortExecutor: unsupported sort column type");
        }
    }

    /** @brief 读完孩子的全部输出并就地排序；孩子只被扫描一遍。 */
    void load_child() {
        records_.clear();
        for (prev_->begin_tuple(); !prev_->is_end(); prev_->next_tuple()) {
            auto record = prev_->next();
            if (record == nullptr) {
                throw InternalError("SortExecutor: child returned a null record");
            }
            records_.push_back(std::move(record));
        }

        const bool descending = is_desc_;
        std::stable_sort(records_.begin(), records_.end(),
                         [this, descending](const std::unique_ptr<RmRecord>& lhs, const std::unique_ptr<RmRecord>& rhs) {
                             const int result = compare_at(*lhs, *rhs);
                             return descending ? result > 0 : result < 0;
                         });

        position_ = 0;
        end_ = records_.empty();
    }

public:
    SortExecutor(std::unique_ptr<AbstractExecutor> prev, const TabCol& sel_cols, bool is_desc) {
        prev_ = std::move(prev);
        sort_col_ = *get_col(prev_->cols(), sel_cols);
        is_desc_ = is_desc;
    }

    void begin_tuple() override { load_child(); }

    void next_tuple() override {
        if (end_) {
            return;
        }
        ++position_;
        if (position_ >= records_.size()) {
            end_ = true;
        }
    }

    std::unique_ptr<RmRecord> next() override {
        if (end_ || position_ >= records_.size()) {
            throw InternalError("SortExecutor::next called after the end");
        }
        const RmRecord& current = *records_[position_];
        return std::make_unique<RmRecord>(current.size, current.data);
    }

    bool is_end() const override { return end_; }

    size_t tuple_len() const override { return prev_->tuple_len(); }

    const std::vector<ColMeta>& cols() const override { return prev_->cols(); }

    ColMeta get_col_offset(const TabCol& target) override { return *get_col(cols(), target); }

    std::string executor_type() override { return "SortExecutor"; }

    Rid& rid() override { return abstract_rid_; }
};
