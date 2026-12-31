# EasyIEX

EasyIEX is a C++23 command-line parser that converts historical IEX market-data PCAP captures (TOPS 1.6 and DEEP 1.0 over IEX-TP) into symbol-sharded Apache Parquet datasets.

## Requirements

- C++23 compiler (GCC or Clang; the `fuzz` preset requires Clang)
- CMake 3.21 or later (`CMakePresets.json` requires 3.21)
- `libpcap`
- Apache Arrow and Apache Parquet C++ libraries
- Boost headers (`boost::lockfree::spsc_queue`)
- POSIX Threads
- GoogleTest (optional; required only when `EASYIEX_BUILD_TESTS=ON`, the default)

On Ubuntu 24.04, install the system dependencies and the official Apache Arrow packages:

```bash
sudo apt-get update
sudo apt-get install -y cmake g++ libpcap-dev libboost-dev libgtest-dev wget ca-certificates
wget -q https://apache.jfrog.io/artifactory/arrow/ubuntu/apache-arrow-apt-source-latest-noble.deb
sudo apt-get install -y ./apache-arrow-apt-source-latest-noble.deb
sudo apt-get update
sudo apt-get install -y libarrow-dev libparquet-dev
```

## Building

Configure and build the optimized executable (`build-release/main`) with CMake presets:

```bash
cmake --preset release
cmake --build --preset release -j"$(nproc)"
```

Available presets in `CMakePresets.json`:

| Preset | Build Directory | Purpose |
| --- | --- | --- |
| `release` | `build-release` | Optimized build (`-O3`) |
| `debug` | `build-debug` | Debug symbols and `compile_commands.json` |
| `asan-ubsan` | `build-asan` | AddressSanitizer and UndefinedBehaviorSanitizer |
| `tsan` | `build-tsan` | ThreadSanitizer |
| `fuzz` | `build-fuzz` | Clang libFuzzer targets (`EASYIEX_BUILD_FUZZERS=ON`) |
| `coverage` | `build-coverage` | Code coverage instrumentation |

To disable tests or benchmarks during configuration, pass `-DEASYIEX_BUILD_TESTS=OFF` or `-DEASYIEX_BUILD_BENCHMARKS=OFF`.

## Usage

```bash
./build-release/main [--feed tops|deep] [--book-depth N] [--no-deltas] <pcap_file>
```

Options may appear before or after `<pcap_file>`. Options with arguments accept both `--option value` and `--option=value` forms.

| Option | Default | Description |
| --- | --- | --- |
| `--feed <tops\|deep>` | Auto-detect | Override IEX-TP `protocol_id` detection (`0x8003` for TOPS, `0x8004` for DEEP) |
| `--book-depth <N>` | `10` | Number of bid and ask levels written to DEEP `book_l2` (`0` disables `book_l2`; ignored for TOPS) |
| `--no-deltas` | Off | Omit the DEEP `price_level_updates` table (ignored for TOPS) |
| `-h`, `--help` | — | Print usage information and exit with status `0` |

### Examples

Parse a TOPS or DEEP PCAP file using automatic feed detection:

```bash
./build-release/main data/20240102_IEXTP1_TOPS1.6.pcap
./build-release/main data/20240102_IEXTP1_DEEP1.0.pcap
```

Override feed detection (for example, on legacy TOPS protocol ID `0x8002`):

```bash
./build-release/main --feed tops data/legacy_tops.pcap
```

Parse a DEEP PCAP with 5 book levels and omit raw price-level deltas:

```bash
./build-release/main --book-depth 5 --no-deltas data/deep.pcap
```

Parse a DEEP PCAP with raw deltas only (disable `book_l2` snapshots):

```bash
./build-release/main --book-depth 0 data/deep.pcap
```

### Exit Codes

| Code | Meaning |
| --- | --- |
| `0` | Processing completed or `--help` requested |
| `1` | Runtime error (unreadable file, no valid IEX-TP packets, unsupported `protocol_id`, or I/O failure) |
| `2` | Invalid command-line arguments |

## Output Format

The parser writes Parquet datasets to `output/<pcap_stem>/` relative to the current working directory, where `<pcap_stem>` is the input filename without its extension. Worker threads shard records by symbol hash into files named `<table>/<table>_<shard>.parquet`. Empty shards do not create files.

### Directory Layout

TOPS output:

```text
output/<pcap_stem>/
  quotes/quotes_<shard>.parquet
  trades/trades_<shard>.parquet
  breaks/breaks_<shard>.parquet
  official_prices/official_prices_<shard>.parquet
  shard_map.json
```

DEEP output:

```text
output/<pcap_stem>/
  book_l2/book_l2_<shard>.parquet                         # omitted when --book-depth 0
  price_level_updates/price_level_updates_<shard>.parquet # omitted when --no-deltas
  trades/trades_<shard>.parquet
  breaks/breaks_<shard>.parquet
  official_prices/official_prices_<shard>.parquet
  shard_map.json
```

### Shard Map

`shard_map.json` maps each enabled table name to an object pairing each observed symbol with its integer shard index:

```json
{
  "quotes": {
    "AAPL": 3,
    "MSFT": 7
  },
  "trades": {
    "AAPL": 3
  },
  "breaks": {},
  "official_prices": {}
}
```

Use `shard_map.json` to open only the shard file containing a target symbol.

### Field Encodings

- `timestamp` (`uint64`): Nanoseconds (`ns`) since the Unix epoch in UTC.
- `symbol` (`dictionary<uint16, utf8>`): Ticker symbol with trailing ASCII spaces removed.
- Price columns (`int64`): Fixed-point integers scaled by 10 000 (`1 unit = 0.0001 USD`; divide by `10000` for USD).
- `session` (`uint8`): Market session tracked from IEX System Event (`0x53`) messages: `0` = pre-market, `1` = regular market hours, `2` = post-market.
- `seq_num` (`uint64`, DEEP only): 1-based monotonic sequence number assigned in wire order across all parsed IEX-TP messages.

### Parquet Table Schemas

#### TOPS Tables

| Table | IEX Message | Columns |
| --- | --- | --- |
| `quotes` | Quote Update (`0x51`) | `timestamp` (`uint64`), `symbol`, `bid_size` (`uint32`), `bid_price` (`int64`), `ask_price` (`int64`), `ask_size` (`uint32`), `flags` (`uint8`), `session` (`uint8`) |
| `trades` | Trade Report (`0x54`) | `timestamp` (`uint64`), `symbol`, `size` (`uint32`), `price` (`int64`), `trade_id` (`int64`), `sale_condition_flags` (`uint8`), `session` (`uint8`) |
| `breaks` | Trade Break (`0x42`) | Same columns as `trades` |
| `official_prices` | Official Price (`0x58`) | `timestamp` (`uint64`), `symbol`, `price_type` (`uint8`), `price` (`int64`), `session` (`uint8`) |

#### DEEP Tables

| Table | IEX Message | Columns |
| --- | --- | --- |
| `book_l2` | Price Level Update (`0x38`, `0x35`) | `seq_num` (`uint64`), `timestamp` (`uint64`), `symbol`, `bid_px_0..N-1` (`int64`), `bid_sz_0..N-1` (`uint32`), `ask_px_0..N-1` (`int64`), `ask_sz_0..N-1` (`uint32`), `session` (`uint8`) |
| `price_level_updates` | Price Level Update (`0x38`, `0x35`) | `seq_num` (`uint64`), `timestamp` (`uint64`), `symbol`, `side` (`uint8`: `0` = buy, `1` = sell), `price` (`int64`), `size` (`uint32`), `event_flags` (`uint8`), `session` (`uint8`) |
| `trades` | Trade Report (`0x54`) | `seq_num` (`uint64`), followed by TOPS `trades` columns |
| `breaks` | Trade Break (`0x42`) | `seq_num` (`uint64`), followed by TOPS `breaks` columns |
| `official_prices` | Official Price (`0x58`) | `seq_num` (`uint64`), followed by TOPS `official_prices` columns |

For `book_l2`, the parser emits a row only on `event_flags == 0x01` (event processing complete) when the top-`N` bid or ask levels change; absent levels contain `null`. The parser skips administrative and status messages (`D`, `H`, `I`, `O`, `P`, `A`, and `E` on DEEP), as well as truncated or unrecognized messages, and prints truncated or unrecognized message counts to stdout on completion.

## Testing and Benchmarking

Run the test suite under any CMake test preset (`debug`, `release`, `asan-ubsan`, `tsan`):

```bash
cmake --preset debug
cmake --build --preset debug -j"$(nproc)"
ctest --preset debug --output-on-failure
```

Generate a line and function coverage summary for `include/` and `src/`:

```bash
./scripts/coverage.sh
```

Build and run libFuzzer regression targets (requires Clang):

```bash
cmake --preset fuzz -DEASYIEX_BUILD_TESTS=OFF
cmake --build --preset fuzz -j"$(nproc)"
./build-fuzz/fuzz_iex_header -runs=0 tests/fuzz/corpus
./build-fuzz/fuzz_tops_packet -runs=0 tests/fuzz/corpus_tops
./build-fuzz/fuzz_deep_packet -runs=0 tests/fuzz/corpus_deep
```

Run the TOPS PCAP throughput benchmark on a real capture or synthetic packets:

```bash
./build-release/bench_tops_pcap --pcap data/tops.pcap --runs 3 --warmup 1
./build-release/bench_tops_pcap --synthetic-packets 10000 --json
```
