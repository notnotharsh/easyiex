#pragma once
#include "persistence/price_level_update_table_builder.h"
#include "processors/tops_workers/symbol_dict_worker.h"

class PriceLevelUpdateWorker : public SymbolDictWorker<PriceLevelUpdateTableBuilder> {
public:
    PriceLevelUpdateWorker(int shard_idx, const std::string& base_path) : SymbolDictWorker(shard_idx, base_path) {}

    void Process(const PriceLevelUpdateMsg& msg) {
        builder_.AddRow({msg.seq_num, msg.timestamp, ResolveSymbol(msg.raw_symbol), msg.side, msg.price, msg.size,
                         msg.event_flags, msg.session});
    }
};
