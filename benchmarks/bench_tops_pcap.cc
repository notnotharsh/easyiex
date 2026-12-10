#include <parquet/file_reader.h>
#include <parquet/metadata.h>
#include <sys/resource.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <numeric>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "processors/pcap_processor.h"
#include "processors/tops_processor.h"

#if defined(__SANITIZE_THREAD__)
// System libarrow/libparquet shared libraries are uninstrumented, causing false-positive TSan
// reports on internal synchronization and memory pool reuse across worker threads.
extern "C" const char* __tsan_default_suppressions() {
    return "race:libarrow.so\n"
           "race:libparquet.so\n"
           "race:parquet::default_writer_properties\n"
           "race:arrow::detail::Fingerprintable\n";
}
#endif

namespace {

namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;

struct Options {
    std::string pcap_path;
    size_t synthetic_packets = 0;
    size_t runs = 3;
    size_t warmup = 1;
    bool json = false;
    bool help = false;
};

struct TimingStats {
    double min_sec = 0.0, median_sec = 0.0, mean_sec = 0.0;
};

struct MemoryStats {
    uint64_t ru_maxrss_kb = 0, vm_hwm_kb = 0;
    double PeakRssMb() const { return static_cast<double>(std::max(ru_maxrss_kb, vm_hwm_kb)) / 1024.0; }
};

class DecodeOnlyProcessor : public PcapProcessor<DecodeOnlyProcessor> {
public:
    explicit DecodeOnlyProcessor(std::string pcap_name) : PcapProcessor(std::move(pcap_name)) {}
    void ProcessPacket(std::span<const std::byte> block) {
        ++messages_;
        payload_bytes_ += block.size();
    }
    void WriteToParquet() {}
    uint64_t messages() const { return messages_; }
    uint64_t payload_bytes() const { return payload_bytes_; }

private:
    uint64_t messages_ = 0;
    uint64_t payload_bytes_ = 0;
};

struct WorkDirGuard {
    fs::path orig_cwd{fs::current_path()};
    fs::path dir{fs::temp_directory_path() / ("easyiex_bench_" + std::to_string(getpid()) + "_" +
                                              std::to_string(Clock::now().time_since_epoch().count()))};
    WorkDirGuard() { fs::create_directories(dir); }
    ~WorkDirGuard() {
        std::error_code ec;
        fs::current_path(orig_cwd, ec);
        fs::remove_all(dir, ec);
    }
};

struct CoutRedirectGuard {
    std::streambuf* prev = nullptr;
    explicit CoutRedirectGuard(bool enable) {
        if (enable) prev = std::cout.rdbuf(std::cerr.rdbuf());
    }
    ~CoutRedirectGuard() {
        if (prev) std::cout.rdbuf(prev);
    }
};

size_t ParseSize(const std::string& val, const char* flag, size_t min_val) {
    size_t pos = 0;
    unsigned long long parsed = 0;
    try {
        if (val.empty() || val[0] == '-') throw std::invalid_argument("negative");
        parsed = std::stoull(val, &pos, 10);
    } catch (...) {
        throw std::invalid_argument(std::string("Invalid value for ") + flag + ": " + val);
    }
    if (pos != val.size() || parsed < min_val) {
        throw std::invalid_argument(std::string("Invalid value for ") + flag + ": " + val);
    }
    return static_cast<size_t>(parsed);
}

Options ParseArgs(int argc, char* argv[]) {
    Options opts;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg(argv[i]);
        auto next_val = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) throw std::invalid_argument(std::string("Missing value for ") + flag);
            return argv[++i];
        };
        if (arg == "-h" || arg == "--help") {
            opts.help = true;
            return opts;
        } else if (arg == "--pcap") {
            opts.pcap_path = next_val("--pcap");
        } else if (arg == "--synthetic-packets") {
            opts.synthetic_packets = ParseSize(next_val("--synthetic-packets"), "--synthetic-packets", 1);
        } else if (arg == "--runs") {
            opts.runs = ParseSize(next_val("--runs"), "--runs", 1);
        } else if (arg == "--warmup") {
            opts.warmup = ParseSize(next_val("--warmup"), "--warmup", 0);
        } else if (arg == "--json") {
            opts.json = true;
        } else {
            throw std::invalid_argument("Unknown option: " + std::string(arg));
        }
    }
    if (opts.pcap_path.empty() == (opts.synthetic_packets == 0)) {
        throw std::invalid_argument("Specify exactly one of --pcap <path> or --synthetic-packets <N>");
    }
    return opts;
}

template <typename T>
void AppendLE(std::vector<uint8_t>& buf, T val) {
    auto u = static_cast<std::make_unsigned_t<T>>(val);
    for (size_t i = 0; i < sizeof(T); ++i)
        buf.push_back(static_cast<uint8_t>((u >> (8 * i)) & 0xFF));
}

void AppendSymbol(std::vector<uint8_t>& buf, std::string_view sym) {
    for (size_t i = 0; i < 8; ++i)
        buf.push_back(static_cast<uint8_t>(i < sym.size() ? sym[i] : ' '));
}

void WriteSyntheticTopsPcap(const fs::path& path, size_t num_packets) {
    static constexpr std::array<std::string_view, 8> kSyms = {"AAPL", "MSFT", "GOOG", "AMZN",
                                                              "NVDA", "META", "SPY",  "BRK.B"};
    std::ofstream out(path, std::ios::binary);
    if (!out) throw std::runtime_error("Failed to create synthetic PCAP: " + path.string());

    std::vector<uint8_t> buf;
    AppendLE<uint32_t>(buf, 0xa1b2c3d4u);
    AppendLE<uint16_t>(buf, 2);
    AppendLE<uint16_t>(buf, 4);
    AppendLE<uint32_t>(buf, 0);
    AppendLE<uint32_t>(buf, 0);
    AppendLE<uint32_t>(buf, 65535);
    AppendLE<uint32_t>(buf, 1);
    out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));

    std::vector<uint8_t> payload;
    uint64_t seq = 1;
    constexpr uint64_t kBaseTs = 1507200000000000000ULL;

    for (size_t i = 0; i < num_packets; ++i) {
        payload.clear();
        uint16_t msg_count = 0;
        const uint64_t ts = kBaseTs + static_cast<uint64_t>(i) * 1000ULL;
        auto start_msg = [&](uint16_t len, uint8_t type, uint8_t b1, uint64_t t, std::string_view sym) {
            AppendLE<uint16_t>(payload, len);
            payload.push_back(type);
            payload.push_back(b1);
            AppendLE<uint64_t>(payload, t);
            if (!sym.empty()) AppendSymbol(payload, sym);
            ++msg_count;
        };

        if (i == 0) start_msg(10, 0x53, 0x52, ts, {});  // System Event: Regular Hours ('R')
        for (size_t q = 0; q < 2; ++q) {
            const int64_t px = 1500000 + static_cast<int64_t>((i + q) % 500) * 100;
            start_msg(42, 0x51, 0x40, ts + q + 1, kSyms[(i + q) % kSyms.size()]);
            AppendLE<uint32_t>(payload, static_cast<uint32_t>(100 + (i % 5) * 100));
            AppendLE<int64_t>(payload, px);
            AppendLE<int64_t>(payload, px + 100);
            AppendLE<uint32_t>(payload, static_cast<uint32_t>(200 + (i % 4) * 100));
        }

        const auto sym = kSyms[i % kSyms.size()];
        const int64_t px = 1500050 + static_cast<int64_t>(i % 500) * 100;
        start_msg(38, 0x54, 0x80, ts + 3, sym);
        AppendLE<uint32_t>(payload, static_cast<uint32_t>(50 + (i % 10) * 10));
        AppendLE<int64_t>(payload, px);
        AppendLE<int64_t>(payload, static_cast<int64_t>(10000 + i));

        if (i % 10 == 0) {
            start_msg(38, 0x42, 0x00, ts + 4, sym);
            AppendLE<uint32_t>(payload, 50);
            AppendLE<int64_t>(payload, px);
            AppendLE<int64_t>(payload, static_cast<int64_t>(10000 + i));
            start_msg(26, 0x58, 0x51, ts + 5, sym);
            AppendLE<int64_t>(payload, px);
        }

        const uint32_t frame_len = static_cast<uint32_t>(14 + 20 + 8 + 40 + payload.size());
        buf.clear();
        AppendLE<uint32_t>(buf, 1507200000u);
        AppendLE<uint32_t>(buf, static_cast<uint32_t>(i % 1000000u));
        AppendLE<uint32_t>(buf, frame_len);
        AppendLE<uint32_t>(buf, frame_len);
        buf.insert(buf.end(), 14, 0x00);
        const size_t ip_off = buf.size();
        buf.insert(buf.end(), 20, 0x00);
        buf[ip_off] = 0x45;
        buf[ip_off + 9] = 17;  // IPv4 + UDP
        buf.insert(buf.end(), 8, 0x00);
        buf.push_back(1);
        buf.push_back(0);
        AppendLE<uint16_t>(buf, 0x8003);  // TOPS 1.6
        AppendLE<uint32_t>(buf, 1);
        AppendLE<uint32_t>(buf, 1);
        AppendLE<uint16_t>(buf, static_cast<uint16_t>(payload.size()));
        AppendLE<uint16_t>(buf, msg_count);
        AppendLE<uint64_t>(buf, 0);
        AppendLE<uint64_t>(buf, seq);
        AppendLE<uint64_t>(buf, ts);
        buf.insert(buf.end(), payload.begin(), payload.end());
        out.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        seq += msg_count;
    }
    if (!out) throw std::runtime_error("Failed writing synthetic PCAP: " + path.string());
}

TimingStats Summarize(std::vector<double> samples) {
    std::sort(samples.begin(), samples.end());
    const size_t n = samples.size();
    const double sum = std::accumulate(samples.begin(), samples.end(), 0.0);
    const double med = (n % 2 == 1) ? samples[n / 2] : 0.5 * (samples[n / 2 - 1] + samples[n / 2]);
    return {samples.front(), med, sum / static_cast<double>(n)};
}

double SafeRate(double amount, double seconds) {
    return seconds > 0.0 ? amount / seconds : 0.0;
}

uint64_t CountParquetRows(const fs::path& dir) {
    if (!fs::exists(dir)) return 0;
    uint64_t rows = 0;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() != ".parquet") continue;
        auto reader = parquet::ParquetFileReader::OpenFile(entry.path().string(), /*memory_map=*/false);
        rows += static_cast<uint64_t>(reader->metadata()->num_rows());
    }
    return rows;
}

MemoryStats ReadMemoryStats() {
    MemoryStats stats;
    rusage usage{};
    if (getrusage(RUSAGE_SELF, &usage) == 0 && usage.ru_maxrss > 0) {
#if defined(__APPLE__)
        stats.ru_maxrss_kb = static_cast<uint64_t>(usage.ru_maxrss) / 1024ULL;
#else
        stats.ru_maxrss_kb = static_cast<uint64_t>(usage.ru_maxrss);
#endif
    }
    std::ifstream status("/proc/self/status");
    for (std::string line; std::getline(status, line);) {
        if (line.rfind("VmHWM:", 0) == 0) {
            std::istringstream iss(line.substr(6));
            uint64_t kb = 0;
            if (iss >> kb) stats.vm_hwm_kb = kb;
            break;
        }
    }
    return stats;
}

std::string EscapeJson(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') out.push_back('\\');
        if (c >= 0x20) out.push_back(static_cast<char>(c));
    }
    return out;
}

}  // namespace

int main(int argc, char* argv[]) {
    try {
        const Options opts = ParseArgs(argc, argv);
        if (opts.help) {
            std::cout << "Usage: " << argv[0]
                      << " (--pcap <path> | --synthetic-packets <N>) [--runs <N>] [--warmup <N>] [--json]\n";
            return 0;
        }

        WorkDirGuard work;
        fs::path pcap_path;
        if (opts.synthetic_packets > 0) {
            pcap_path = work.dir / "synthetic_tops.pcap";
            WriteSyntheticTopsPcap(pcap_path, opts.synthetic_packets);
        } else {
            pcap_path = fs::absolute(opts.pcap_path);
            if (!fs::exists(pcap_path) || !fs::is_regular_file(pcap_path)) {
                throw std::runtime_error("PCAP file not found: " + pcap_path.string());
            }
        }

        const uint64_t input_bytes = fs::file_size(pcap_path);
        const double input_mb = static_cast<double>(input_bytes) / (1024.0 * 1024.0);
        const fs::path out_dir = work.dir / "output" / pcap_path.stem();
        fs::current_path(work.dir);

        auto run_decode = [&](uint64_t& msgs_out) {
            const auto t0 = Clock::now();
            DecodeOnlyProcessor proc(pcap_path.string());
            proc.InitialPass();
            msgs_out = proc.messages();
            return std::chrono::duration<double>(Clock::now() - t0).count();
        };
        auto run_e2e = [&]() {
            std::error_code ec;
            fs::remove_all(out_dir, ec);
            CoutRedirectGuard redirect(opts.json);
            const auto t0 = Clock::now();
            TopsProcessor proc(pcap_path.string());
            proc.InitialPass();
            return std::chrono::duration<double>(Clock::now() - t0).count();
        };

        uint64_t total_messages = 0;
        for (size_t i = 0; i < opts.warmup; ++i) {
            run_decode(total_messages);
            run_e2e();
        }
        std::vector<double> decode_times, e2e_times;
        decode_times.reserve(opts.runs);
        e2e_times.reserve(opts.runs);
        for (size_t i = 0; i < opts.runs; ++i)
            decode_times.push_back(run_decode(total_messages));
        for (size_t i = 0; i < opts.runs; ++i)
            e2e_times.push_back(run_e2e());

        const TimingStats dec = Summarize(decode_times);
        const TimingStats e2e = Summarize(e2e_times);

        std::array<std::pair<const char*, uint64_t>, 4> tables = {
            {{"quotes", 0}, {"trades", 0}, {"breaks", 0}, {"official_prices", 0}}};
        uint64_t total_rows = 0;
        for (auto& [name, rows] : tables) {
            rows = CountParquetRows(out_dir / name);
            total_rows += rows;
        }

        const MemoryStats mem = ReadMemoryStats();
        const double pipeline_sec = std::max(0.0, e2e.median_sec - dec.median_sec);
        const double dec_share_pct = e2e.median_sec > 0.0 ? 100.0 * dec.median_sec / e2e.median_sec : 0.0;
        const double msgs_d = static_cast<double>(total_messages);
        const double rows_d = static_cast<double>(total_rows);

        if (opts.json) {
            std::cout << std::fixed << std::setprecision(6) << "{\n"
                      << "  \"pcap\": \"" << EscapeJson(pcap_path.string()) << "\",\n"
                      << "  \"synthetic_packets\": " << opts.synthetic_packets << ",\n"
                      << "  \"input_bytes\": " << input_bytes << ",\n"
                      << "  \"runs\": " << opts.runs << ",\n"
                      << "  \"warmup\": " << opts.warmup << ",\n"
                      << "  \"total_messages\": " << total_messages << ",\n"
                      << "  \"decode_only\": { \"min_sec\": " << dec.min_sec << ", \"median_sec\": " << dec.median_sec
                      << ", \"mean_sec\": " << dec.mean_sec
                      << ", \"input_mb_per_sec\": " << SafeRate(input_mb, dec.median_sec)
                      << ", \"msgs_per_sec\": " << SafeRate(msgs_d, dec.median_sec) << " },\n"
                      << "  \"end_to_end\": { \"min_sec\": " << e2e.min_sec << ", \"median_sec\": " << e2e.median_sec
                      << ", \"mean_sec\": " << e2e.mean_sec
                      << ", \"input_mb_per_sec\": " << SafeRate(input_mb, e2e.median_sec)
                      << ", \"msgs_per_sec\": " << SafeRate(msgs_d, e2e.median_sec)
                      << ", \"rows_per_sec\": " << SafeRate(rows_d, e2e.median_sec) << " },\n"
                      << "  \"stage_breakdown\": { \"decode_median_sec\": " << dec.median_sec
                      << ", \"pipeline_and_parquet_median_sec\": " << pipeline_sec
                      << ", \"decode_share_pct\": " << dec_share_pct << " },\n"
                      << "  \"tables\": {\n";
            for (size_t i = 0; i < tables.size(); ++i) {
                std::cout << "    \"" << tables[i].first << "\": { \"rows\": " << tables[i].second
                          << ", \"rows_per_sec\": " << SafeRate(static_cast<double>(tables[i].second), e2e.median_sec)
                          << " }" << (i + 1 < tables.size() ? "," : "") << "\n";
            }
            std::cout << "  },\n  \"total_rows\": " << total_rows << ",\n"
                      << "  \"memory\": { \"ru_maxrss_kb\": " << mem.ru_maxrss_kb
                      << ", \"vm_hwm_kb\": " << mem.vm_hwm_kb << ", \"peak_rss_mb\": " << mem.PeakRssMb() << " }\n}\n";
        } else {
            std::cout << std::fixed << std::setprecision(4) << "TOPS PCAP Benchmark\n"
                      << "  PCAP:            " << pcap_path.string() << " (" << input_bytes << " bytes, " << input_mb
                      << " MiB)\n"
                      << "  Runs / Warmup:   " << opts.runs << " / " << opts.warmup
                      << "  |  IEX Messages: " << total_messages << "\n"
                      << "  Decode-Only (s): min=" << dec.min_sec << " median=" << dec.median_sec
                      << " mean=" << dec.mean_sec << " (" << SafeRate(input_mb, dec.median_sec) << " MiB/s, "
                      << SafeRate(msgs_d, dec.median_sec) << " msgs/s)\n"
                      << "  End-to-End  (s): min=" << e2e.min_sec << " median=" << e2e.median_sec
                      << " mean=" << e2e.mean_sec << " (" << SafeRate(input_mb, e2e.median_sec) << " MiB/s, "
                      << SafeRate(msgs_d, e2e.median_sec) << " msgs/s, " << SafeRate(rows_d, e2e.median_sec)
                      << " rows/s)\n"
                      << "  Stage Breakdown: decode=" << dec.median_sec << "s (" << dec_share_pct
                      << "%)  pipeline+parquet=" << pipeline_sec << "s\n"
                      << "  Parquet Rows:    total=" << total_rows << "\n";
            for (const auto& [name, rows] : tables) {
                std::cout << "    " << std::left << std::setw(16) << name << std::right << rows << " ("
                          << SafeRate(static_cast<double>(rows), e2e.median_sec) << " rows/s)\n";
            }
            std::cout << "  Peak RSS:        " << mem.PeakRssMb() << " MiB (ru_maxrss=" << mem.ru_maxrss_kb
                      << " KiB, VmHWM=" << mem.vm_hwm_kb << " KiB)\n";
        }
        return 0;
    } catch (const std::exception& ex) {
        std::cerr << "Error: " << ex.what() << "\n";
        return 2;
    }
}
