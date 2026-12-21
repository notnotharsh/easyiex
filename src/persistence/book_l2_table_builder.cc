#include "persistence/book_l2_table_builder.h"

#include <stdexcept>
#include <utility>

std::shared_ptr<arrow::Schema> BookL2TableBuilder::BuildSchema(size_t depth) {
    arrow::FieldVector fields;
    fields.reserve(4 + 4 * depth);
    fields.push_back(arrow::field("seq_num", arrow::uint64()));
    fields.push_back(arrow::field("timestamp", arrow::uint64()));
    fields.push_back(arrow::field("symbol", arrow::dictionary(arrow::uint16(), arrow::utf8())));
    for (size_t i = 0; i < depth; ++i)
        fields.push_back(arrow::field("bid_px_" + std::to_string(i), arrow::int64()));
    for (size_t i = 0; i < depth; ++i)
        fields.push_back(arrow::field("bid_sz_" + std::to_string(i), arrow::uint32()));
    for (size_t i = 0; i < depth; ++i)
        fields.push_back(arrow::field("ask_px_" + std::to_string(i), arrow::int64()));
    for (size_t i = 0; i < depth; ++i)
        fields.push_back(arrow::field("ask_sz_" + std::to_string(i), arrow::uint32()));
    fields.push_back(arrow::field("session", arrow::uint8()));
    return arrow::schema(std::move(fields));
}

BookL2TableBuilder::BookL2TableBuilder(const std::vector<std::string>& ids_to_symbols, const std::string& filename,
                                       size_t depth, size_t flush_threshold)
    : TableBuilderBase(ids_to_symbols, filename, flush_threshold),
      depth_(depth),
      schema_(BuildSchema(depth)),
      bid_px_builders_(depth),
      bid_sz_builders_(depth),
      ask_px_builders_(depth),
      ask_sz_builders_(depth) {
    if (depth_ == 0) {
        throw std::invalid_argument("book_l2 depth must be greater than 0");
    }
}

void BookL2TableBuilder::AddRow(const BookL2Row& row) {
    PARQUET_THROW_NOT_OK(seq_nums_builder_.Append(row.seq_num));
    PARQUET_THROW_NOT_OK(timestamps_builder_.Append(row.timestamp));
    PARQUET_THROW_NOT_OK(symbol_ids_builder_.Append(row.symbol_id));
    for (size_t i = 0; i < depth_; ++i) {
        if (i < row.bids.size()) {
            PARQUET_THROW_NOT_OK(bid_px_builders_[i].Append(row.bids[i].price));
            PARQUET_THROW_NOT_OK(bid_sz_builders_[i].Append(row.bids[i].size));
        } else {
            PARQUET_THROW_NOT_OK(bid_px_builders_[i].AppendNull());
            PARQUET_THROW_NOT_OK(bid_sz_builders_[i].AppendNull());
        }
        if (i < row.asks.size()) {
            PARQUET_THROW_NOT_OK(ask_px_builders_[i].Append(row.asks[i].price));
            PARQUET_THROW_NOT_OK(ask_sz_builders_[i].Append(row.asks[i].size));
        } else {
            PARQUET_THROW_NOT_OK(ask_px_builders_[i].AppendNull());
            PARQUET_THROW_NOT_OK(ask_sz_builders_[i].AppendNull());
        }
    }
    PARQUET_THROW_NOT_OK(session_builder_.Append(row.session));
    if (++row_count_ >= flush_threshold_) Flush();
}

void BookL2TableBuilder::Flush() {
    if (row_count_ == 0) return;
    if (!writer_) OpenWriter(*schema_);

    std::shared_ptr<arrow::Array> seq_nums, timestamps, symbol_ids, session;
    PARQUET_THROW_NOT_OK(seq_nums_builder_.Finish(&seq_nums));
    PARQUET_THROW_NOT_OK(timestamps_builder_.Finish(&timestamps));
    PARQUET_THROW_NOT_OK(symbol_ids_builder_.Finish(&symbol_ids));
    PARQUET_THROW_NOT_OK(session_builder_.Finish(&session));

    arrow::ArrayVector arrays;
    arrays.reserve(4 + 4 * depth_);
    arrays.push_back(std::move(seq_nums));
    arrays.push_back(std::move(timestamps));
    arrays.push_back(BuildSymbolColumn(std::move(symbol_ids)));

    auto append_finished = [&](auto& builders) {
        for (auto& builder : builders) {
            std::shared_ptr<arrow::Array> arr;
            PARQUET_THROW_NOT_OK(builder.Finish(&arr));
            arrays.push_back(std::move(arr));
        }
    };
    append_finished(bid_px_builders_);
    append_finished(bid_sz_builders_);
    append_finished(ask_px_builders_);
    append_finished(ask_sz_builders_);
    arrays.push_back(std::move(session));

    auto table = arrow::Table::Make(schema_, std::move(arrays));
    PARQUET_THROW_NOT_OK(writer_->WriteTable(*table, row_count_));
    row_count_ = 0;
}

void BookL2TableBuilder::Close() {
    Flush();
    CloseWriter();
}
