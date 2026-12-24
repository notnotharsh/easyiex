#pragma once

#include <arrow/api.h>
#include <arrow/io/api.h>
#include <gtest/gtest.h>
#include <parquet/arrow/reader.h>
#include <unistd.h>

#include <filesystem>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "book/order_book.h"

namespace test_helpers {
struct TempDir {
    std::filesystem::path path;
    explicit TempDir(const std::string& name)
        : path(std::filesystem::temp_directory_path() / ("easyiex_" + name + "_" + std::to_string(getpid()))) {
        std::filesystem::remove_all(path);
        std::filesystem::create_directories(path);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};
inline std::pair<std::shared_ptr<arrow::Table>, int> ReadParquet(const std::filesystem::path& path) {
    auto infile = arrow::io::ReadableFile::Open(path.string()).ValueOrDie();
    auto reader = parquet::arrow::OpenFile(infile, arrow::default_memory_pool()).ValueOrDie();
    return {reader->ReadTable().ValueOrDie()->CombineChunks().ValueOrDie(),
            reader->parquet_reader()->metadata()->num_row_groups()};
}
template <typename ArrayT>
std::shared_ptr<ArrayT> ColumnAs(const arrow::Table& table, const std::string& name) {
    auto col = table.GetColumnByName(name);
    if (!col || col->num_chunks() == 0) throw std::runtime_error("Missing or empty column: " + name);
    auto typed = std::dynamic_pointer_cast<ArrayT>(col->chunk(0));
    if (!typed) throw std::runtime_error("Unexpected array type for column: " + name);
    return typed;
}
inline void ExpectSchema(const arrow::Schema& actual, const std::vector<std::string>& names,
                         const std::vector<arrow::Type::type>& types) {
    ASSERT_EQ(actual.num_fields(), static_cast<int>(names.size()));
    for (size_t i = 0; i < names.size(); ++i) {
        EXPECT_EQ(actual.field(static_cast<int>(i))->name(), names[i]);
        EXPECT_EQ(actual.field(static_cast<int>(i))->type()->id(), types[i]) << names[i];
    }
}
inline void ExpectBase(const arrow::Table& t, int64_t r, uint64_t ts, const char* sym, uint8_t session) {
    EXPECT_EQ(ColumnAs<arrow::UInt64Array>(t, "timestamp")->Value(r), ts);
    EXPECT_EQ(ColumnAs<arrow::StringArray>(t, "symbol")->GetString(r), sym);
    EXPECT_EQ(ColumnAs<arrow::UInt8Array>(t, "session")->Value(r), session);
}
inline void ExpectQuoteRow(const arrow::Table& t, int64_t r, uint64_t ts, const char* sym, uint32_t bid_sz,
                           int64_t bid_px, int64_t ask_px, uint32_t ask_sz, uint8_t flags, uint8_t session) {
    ExpectBase(t, r, ts, sym, session);
    EXPECT_EQ(ColumnAs<arrow::UInt32Array>(t, "bid_size")->Value(r), bid_sz);
    EXPECT_EQ(ColumnAs<arrow::Int64Array>(t, "bid_price")->Value(r), bid_px);
    EXPECT_EQ(ColumnAs<arrow::Int64Array>(t, "ask_price")->Value(r), ask_px);
    EXPECT_EQ(ColumnAs<arrow::UInt32Array>(t, "ask_size")->Value(r), ask_sz);
    EXPECT_EQ(ColumnAs<arrow::UInt8Array>(t, "flags")->Value(r), flags);
}
inline void ExpectTradeRow(const arrow::Table& t, int64_t r, uint64_t ts, const char* sym, uint32_t size, int64_t price,
                           int64_t trade_id, uint8_t flags, uint8_t session) {
    ExpectBase(t, r, ts, sym, session);
    EXPECT_EQ(ColumnAs<arrow::UInt32Array>(t, "size")->Value(r), size);
    EXPECT_EQ(ColumnAs<arrow::Int64Array>(t, "price")->Value(r), price);
    EXPECT_EQ(ColumnAs<arrow::Int64Array>(t, "trade_id")->Value(r), trade_id);
    EXPECT_EQ(ColumnAs<arrow::UInt8Array>(t, "sale_condition_flags")->Value(r), flags);
}
inline void ExpectDeepTradeRow(const arrow::Table& t, int64_t r, uint64_t seq_num, uint64_t ts, const char* sym,
                               uint32_t size, int64_t price, int64_t trade_id, uint8_t flags, uint8_t session) {
    EXPECT_EQ(ColumnAs<arrow::UInt64Array>(t, "seq_num")->Value(r), seq_num);
    ExpectTradeRow(t, r, ts, sym, size, price, trade_id, flags, session);
}
inline void ExpectOfficialRow(const arrow::Table& t, int64_t r, uint64_t ts, const char* sym, uint8_t price_type,
                              int64_t price, uint8_t session) {
    ExpectBase(t, r, ts, sym, session);
    EXPECT_EQ(ColumnAs<arrow::UInt8Array>(t, "price_type")->Value(r), price_type);
    EXPECT_EQ(ColumnAs<arrow::Int64Array>(t, "price")->Value(r), price);
}
inline void ExpectDeepOfficialRow(const arrow::Table& t, int64_t r, uint64_t seq_num, uint64_t ts, const char* sym,
                                  uint8_t price_type, int64_t price, uint8_t session) {
    EXPECT_EQ(ColumnAs<arrow::UInt64Array>(t, "seq_num")->Value(r), seq_num);
    ExpectOfficialRow(t, r, ts, sym, price_type, price, session);
}
inline void ExpectPriceLevelRow(const arrow::Table& t, int64_t r, uint64_t seq_num, uint64_t ts, const char* sym,
                                uint8_t side, int64_t price, uint32_t size, uint8_t event_flags, uint8_t session) {
    ExpectBase(t, r, ts, sym, session);
    EXPECT_EQ(ColumnAs<arrow::UInt64Array>(t, "seq_num")->Value(r), seq_num);
    EXPECT_EQ(ColumnAs<arrow::UInt8Array>(t, "side")->Value(r), side);
    EXPECT_EQ(ColumnAs<arrow::Int64Array>(t, "price")->Value(r), price);
    EXPECT_EQ(ColumnAs<arrow::UInt32Array>(t, "size")->Value(r), size);
    EXPECT_EQ(ColumnAs<arrow::UInt8Array>(t, "event_flags")->Value(r), event_flags);
}
inline void ExpectBookL2Row(const arrow::Table& t, int64_t r, size_t depth, uint64_t seq_num, uint64_t ts,
                            const char* sym, std::span<const PriceLevel> bids, std::span<const PriceLevel> asks,
                            uint8_t session) {
    ExpectBase(t, r, ts, sym, session);
    EXPECT_EQ(ColumnAs<arrow::UInt64Array>(t, "seq_num")->Value(r), seq_num);
    auto check_side = [&](const char* side, std::span<const PriceLevel> levels) {
        for (size_t i = 0; i < depth; ++i) {
            const auto px = ColumnAs<arrow::Int64Array>(t, std::string(side) + "_px_" + std::to_string(i));
            const auto sz = ColumnAs<arrow::UInt32Array>(t, std::string(side) + "_sz_" + std::to_string(i));
            if (i < levels.size()) {
                ASSERT_FALSE(px->IsNull(r)) << side << "_px_" << i;
                ASSERT_FALSE(sz->IsNull(r)) << side << "_sz_" << i;
                EXPECT_EQ(px->Value(r), levels[i].price) << side << "_px_" << i;
                EXPECT_EQ(sz->Value(r), levels[i].size) << side << "_sz_" << i;
            } else {
                EXPECT_TRUE(px->IsNull(r)) << side << "_px_" << i;
                EXPECT_TRUE(sz->IsNull(r)) << side << "_sz_" << i;
            }
        }
    };
    check_side("bid", bids);
    check_side("ask", asks);
}

}  // namespace test_helpers
