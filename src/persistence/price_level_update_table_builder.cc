#include "persistence/price_level_update_table_builder.h"

PriceLevelUpdateTableBuilder::PriceLevelUpdateTableBuilder(const std::vector<std::string>& ids_to_symbols,
                                                           const std::string& filename, size_t flush_threshold)
    : TableBuilderBase(ids_to_symbols, filename, flush_threshold) {}

void PriceLevelUpdateTableBuilder::AddRow(const PriceLevelUpdate& row) {
    PARQUET_THROW_NOT_OK(seq_nums_builder_.Append(row.seq_num));
    PARQUET_THROW_NOT_OK(timestamps_builder_.Append(row.timestamp));
    PARQUET_THROW_NOT_OK(symbol_ids_builder_.Append(row.symbol_id));
    PARQUET_THROW_NOT_OK(sides_builder_.Append(static_cast<uint8_t>(row.side)));
    PARQUET_THROW_NOT_OK(prices_builder_.Append(row.price));
    PARQUET_THROW_NOT_OK(sizes_builder_.Append(row.size));
    PARQUET_THROW_NOT_OK(event_flags_builder_.Append(row.event_flags));
    PARQUET_THROW_NOT_OK(session_builder_.Append(row.session));
    if (++row_count_ >= flush_threshold_) Flush();
}

void PriceLevelUpdateTableBuilder::Flush() {
    if (row_count_ == 0) return;
    if (!writer_) OpenWriter(*schema_);

    std::shared_ptr<arrow::Array> seq_nums, timestamps, symbol_ids, sides, prices, sizes, event_flags, session;
    PARQUET_THROW_NOT_OK(seq_nums_builder_.Finish(&seq_nums));
    PARQUET_THROW_NOT_OK(timestamps_builder_.Finish(&timestamps));
    PARQUET_THROW_NOT_OK(symbol_ids_builder_.Finish(&symbol_ids));
    PARQUET_THROW_NOT_OK(sides_builder_.Finish(&sides));
    PARQUET_THROW_NOT_OK(prices_builder_.Finish(&prices));
    PARQUET_THROW_NOT_OK(sizes_builder_.Finish(&sizes));
    PARQUET_THROW_NOT_OK(event_flags_builder_.Finish(&event_flags));
    PARQUET_THROW_NOT_OK(session_builder_.Finish(&session));

    auto table = arrow::Table::Make(
        schema_, {seq_nums, timestamps, BuildSymbolColumn(symbol_ids), sides, prices, sizes, event_flags, session});
    PARQUET_THROW_NOT_OK(writer_->WriteTable(*table, row_count_));
    row_count_ = 0;
}

void PriceLevelUpdateTableBuilder::Close() {
    Flush();
    CloseWriter();
}
