#include <charconv>
#include <cstddef>
#include <exception>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "processors/deep_processor.h"
#include "processors/iex_tp_processor.h"
#include "processors/tops_processor.h"

namespace {

void PrintUsage(std::ostream& out, std::string_view prog) {
    out << "Usage: " << prog << " [--feed tops|deep] [--book-depth N] [--no-deltas] <pcap_file>\n"
        << "Options:\n"
        << "  --feed <tops|deep>  Override IEX-TP protocol_id auto-detection\n"
        << "  --book-depth <N>    DEEP book_l2 depth (default 10, 0 disables book_l2)\n"
        << "  --no-deltas         Skip writing DEEP price_level_updates Parquet table\n"
        << "  -h, --help          Show this help message and exit\n";
}

std::optional<size_t> ParseBookDepth(std::string_view val) noexcept {
    if (val.empty() || val.front() < '0' || val.front() > '9') return std::nullopt;
    size_t depth = 0;
    const auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), depth);
    if (ec != std::errc{} || ptr != val.data() + val.size()) return std::nullopt;
    return depth;
}

}  // namespace

int main(int argc, char* argv[]) {
    const std::string_view prog = (argc > 0 && argv[0] != nullptr && argv[0][0] != '\0') ? argv[0] : "easyiex";

    std::optional<IexFeed> feed_override;
    std::optional<std::string> pcap_path;
    bool no_deltas = false;
    size_t book_depth = 10;
    auto usage_error = [&](std::string_view msg = {}) {
        if (!msg.empty()) std::cerr << prog << ": error: " << msg << '\n';
        PrintUsage(std::cerr, prog);
        return 2;
    };

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            PrintUsage(std::cout, prog);
            return 0;
        }
        if (arg == "--no-deltas") {
            no_deltas = true;
        } else if (arg == "--book-depth" || arg.starts_with("--book-depth=")) {
            std::string_view val;
            if (arg == "--book-depth") {
                if (++i >= argc) return usage_error("missing value for --book-depth");
                val = argv[i];
            } else {
                val = arg.substr(13);
            }
            const auto parsed = ParseBookDepth(val);
            if (!parsed) {
                return usage_error("invalid book depth '" + std::string(val) + "' (expected non-negative integer)");
            }
            book_depth = *parsed;
        } else if (arg == "--feed" || arg.starts_with("--feed=")) {
            std::string_view val;
            if (arg == "--feed") {
                if (++i >= argc) return usage_error("missing value for --feed");
                val = argv[i];
            } else {
                val = arg.substr(7);
            }
            const auto parsed = ParseIexFeed(val);
            if (!parsed) return usage_error("invalid feed '" + std::string(val) + "' (expected tops or deep)");
            feed_override = parsed;
        } else if (arg.starts_with('-')) {
            return usage_error("unknown option: " + std::string(arg));
        } else if (pcap_path) {
            return usage_error();
        } else {
            pcap_path = std::string(arg);
        }
    }

    if (!pcap_path) return usage_error();

    try {
        const IexFeed feed = feed_override ? *feed_override : DetectIexFeed(*pcap_path);
        if (feed == IexFeed::Tops) {
            TopsProcessor tops_processor{*pcap_path};
            tops_processor.InitialPass();
        } else {
            DeepProcessor deep_processor{*pcap_path, "output",
                                         DeepOptions{.write_deltas = !no_deltas, .book_depth = book_depth}};
            deep_processor.InitialPass();
        }
    } catch (const std::exception& e) {
        std::cerr << prog << ": error: " << e.what() << '\n';
        return 1;
    } catch (...) {
        std::cerr << prog << ": error: unknown exception\n";
        return 1;
    }

    return 0;
}
