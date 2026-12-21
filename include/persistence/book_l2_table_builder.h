#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "book/order_book.h"
#include "persistence/table_builder_base.h"

struct BookL2Row {
    uint64_t seq_num;
    uint64_t timestamp;
    uint16_t symbol_id;
    std::span<const PriceLevel> bids;
    std::span<const PriceLevel> asks;
    uint8_t session;
};

class BookL2TableBuilder : public TableBuilderBase {
public:
    BookL2TableBuilder(const std::vector<std::string>& ids_to_symbols, const std::string& filename, size_t depth = 10,
                       size_t flush_threshold = 1'000'000);
    void AddRow(const BookL2Row& row);
    void Close();
    size_t Depth() const noexcept { return depth_; }

private:
    static std::shared_ptr<arrow::Schema> BuildSchema(size_t depth);
    void Flush();

    size_t depth_;
    std::shared_ptr<arrow::Schema> schema_;

    arrow::UInt64Builder seq_nums_builder_;
    arrow::UInt64Builder timestamps_builder_;
    arrow::UInt16Builder symbol_ids_builder_;
    std::deque<arrow::Int64Builder> bid_px_builders_;
    std::deque<arrow::UInt32Builder> bid_sz_builders_;
    std::deque<arrow::Int64Builder> ask_px_builders_;
    std::deque<arrow::UInt32Builder> ask_sz_builders_;
    arrow::UInt8Builder session_builder_;
};
