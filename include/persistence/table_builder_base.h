#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <arrow/api.h>
#include <arrow/compute/type_fwd.h>
#include <arrow/io/api.h>
#include <parquet/arrow/writer.h>
#include <parquet/exception.h>

class TableBuilderBase {
protected:
    TableBuilderBase(const std::vector<std::string>& ids_to_symbols, const std::string& filename,
                     size_t flush_threshold, bool include_seq_num = false)
        : ids_to_symbols_(ids_to_symbols),
          filename_(filename),
          flush_threshold_(flush_threshold),
          include_seq_num_(include_seq_num) {
        // Warm Arrow singleton type fingerprints once before worker threads access them concurrently.
        static const bool arrow_types_warmed = [] {
            for (const auto& t :
                 {arrow::uint8(), arrow::uint16(), arrow::uint32(), arrow::uint64(), arrow::int64(), arrow::utf8()}) {
                (void)t->fingerprint();
            }
            (void)arrow::compute::GetFunctionRegistry();
            return true;
        }();
        (void)arrow_types_warmed;
    }

    void OpenWriter(const arrow::Schema& schema) {
        PARQUET_ASSIGN_OR_THROW(outfile_, arrow::io::FileOutputStream::Open(filename_));
        PARQUET_ASSIGN_OR_THROW(writer_,
                                parquet::arrow::FileWriter::Open(schema, arrow::default_memory_pool(), outfile_,
                                                                 parquet::WriterProperties::Builder().build(),
                                                                 parquet::ArrowWriterProperties::Builder().build()));
    }

    void CloseWriter() {
        auto outfile = std::move(outfile_);
        auto writer = std::move(writer_);
        if (writer) PARQUET_THROW_NOT_OK(writer->Close());
        if (outfile) PARQUET_THROW_NOT_OK(outfile->Close());
    }

    std::shared_ptr<arrow::Array> BuildSymbolColumn(std::shared_ptr<arrow::Array> symbol_ids) {
        const auto dict_type = arrow::dictionary(arrow::uint16(), arrow::utf8());
        arrow::StringBuilder dict_builder;
        std::shared_ptr<arrow::Array> symbols_dict, symbols;
        PARQUET_THROW_NOT_OK(dict_builder.AppendValues(ids_to_symbols_));
        PARQUET_ASSIGN_OR_THROW(symbols_dict, dict_builder.Finish());
        PARQUET_ASSIGN_OR_THROW(symbols, arrow::DictionaryArray::FromArrays(dict_type, symbol_ids, symbols_dict));
        return symbols;
    }

    std::shared_ptr<arrow::Schema> MaybeWithSeqNum(const std::shared_ptr<arrow::Schema>& schema) const {
        if (!include_seq_num_) return schema;
        PARQUET_ASSIGN_OR_THROW(auto out, schema->AddField(0, arrow::field("seq_num", arrow::uint64())));
        return out;
    }

    void AppendSeqNum(uint64_t seq_num) {
        if (include_seq_num_) PARQUET_THROW_NOT_OK(seq_nums_builder_.Append(seq_num));
    }

    arrow::ArrayVector WithSeqNumColumn(arrow::ArrayVector cols) {
        if (!include_seq_num_) return cols;
        std::shared_ptr<arrow::Array> seq_nums;
        PARQUET_THROW_NOT_OK(seq_nums_builder_.Finish(&seq_nums));
        cols.insert(cols.begin(), std::move(seq_nums));
        return cols;
    }

    const std::vector<std::string>& ids_to_symbols_;
    std::string filename_;
    size_t flush_threshold_;
    size_t row_count_ = 0;
    std::shared_ptr<arrow::io::FileOutputStream> outfile_;
    std::unique_ptr<parquet::arrow::FileWriter> writer_;

private:
    bool include_seq_num_ = false;
    arrow::UInt64Builder seq_nums_builder_;
};
