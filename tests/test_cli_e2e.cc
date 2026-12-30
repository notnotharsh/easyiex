#include <gtest/gtest.h>
#include <poll.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "test_parquet_helpers.h"

extern char** environ;

namespace {

namespace fs = std::filesystem;

struct ProcessResult {
    bool exited = false;
    int exit_code = -1;
    int term_signal = 0;
    std::string stdout_output;
    std::string stderr_output;
};

template <typename T>
void AppendLE(std::vector<uint8_t>& buf, T v) {
    const auto u = static_cast<std::make_unsigned_t<T>>(v);
    for (size_t i = 0; i < sizeof(T); ++i)
        buf.push_back(static_cast<uint8_t>((u >> (8 * i)) & 0xFF));
}

void AppendSymbol(std::vector<uint8_t>& buf, std::string_view sym) {
    for (size_t i = 0; i < 8; ++i)
        buf.push_back(static_cast<uint8_t>(i < sym.size() ? sym[i] : ' '));
}

void AppendBlock(std::vector<uint8_t>& dst, const std::vector<uint8_t>& body) {
    AppendLE<uint16_t>(dst, static_cast<uint16_t>(body.size()));
    dst.insert(dst.end(), body.begin(), body.end());
}

void WriteSamplePcap(const fs::path& path, uint64_t ts0, uint16_t protocol_id = 0x8003, bool deep_messages = false) {
    std::vector<uint8_t> payload;
    // System Event ('R': Start of Regular Market Hours)
    std::vector<uint8_t> sys = {0x53, 0x52};
    AppendLE<uint64_t>(sys, ts0);
    AppendBlock(payload, sys);

    if (deep_messages) {
        // Price Level Update Buy ('8')
        std::vector<uint8_t> plu = {0x38, 0x01};
        AppendLE<uint64_t>(plu, ts0 + 100);
        AppendSymbol(plu, "AAPL");
        AppendLE<uint32_t>(plu, 200);
        AppendLE<int64_t>(plu, 1502500);
        AppendBlock(payload, plu);
    } else {
        // Quote Update ('Q')
        std::vector<uint8_t> quote = {0x51, 0x00};
        AppendLE<uint64_t>(quote, ts0 + 100);
        AppendSymbol(quote, "AAPL");
        AppendLE<uint32_t>(quote, 200);
        AppendLE<int64_t>(quote, 1502500);
        AppendLE<int64_t>(quote, 1503500);
        AppendLE<uint32_t>(quote, 300);
        AppendBlock(payload, quote);
    }

    // Trade Report ('T') and Trade Break ('B')
    for (auto [type, flags, offset] :
         std::vector<std::tuple<uint8_t, uint8_t, uint64_t>>{{0x54, 0x80, 200}, {0x42, 0x00, 300}}) {
        std::vector<uint8_t> trade = {type, flags};
        AppendLE<uint64_t>(trade, ts0 + offset);
        AppendSymbol(trade, "MSFT");
        AppendLE<uint32_t>(trade, 100);
        AppendLE<int64_t>(trade, 3105000);
        AppendLE<int64_t>(trade, 777);
        AppendBlock(payload, trade);
    }

    // Official Price ('X')
    std::vector<uint8_t> official = {0x58, 0x51};
    AppendLE<uint64_t>(official, ts0 + 400);
    AppendSymbol(official, "AAPL");
    AppendLE<int64_t>(official, 1500000);
    AppendBlock(payload, official);

    std::vector<uint8_t> frame(42, 0x00);
    frame[14] = 0x45;  // IPv4 IHL=5
    frame[23] = 17;    // UDP
    frame.push_back(1);
    frame.push_back(0);
    AppendLE<uint16_t>(frame, protocol_id);
    AppendLE<uint32_t>(frame, 1);
    AppendLE<uint32_t>(frame, 1);
    AppendLE<uint16_t>(frame, static_cast<uint16_t>(payload.size()));
    AppendLE<uint16_t>(frame, 5);
    AppendLE<uint64_t>(frame, 0);
    AppendLE<uint64_t>(frame, 1);
    AppendLE<uint64_t>(frame, ts0);
    frame.insert(frame.end(), payload.begin(), payload.end());

    std::vector<uint8_t> file;
    AppendLE<uint32_t>(file, 0xa1b2c3d4u);
    AppendLE<uint16_t>(file, 2);
    AppendLE<uint16_t>(file, 4);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 0);
    AppendLE<uint32_t>(file, 65535);
    AppendLE<uint32_t>(file, 1);
    AppendLE<uint32_t>(file, 1507200000u);
    AppendLE<uint32_t>(file, 0u);
    AppendLE<uint32_t>(file, static_cast<uint32_t>(frame.size()));
    AppendLE<uint32_t>(file, static_cast<uint32_t>(frame.size()));
    file.insert(file.end(), frame.begin(), frame.end());

    std::ofstream out(path, std::ios::binary);
    ASSERT_TRUE(out.is_open());
    out.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size()));
}

std::shared_ptr<arrow::Table> ReadSingleShard(const fs::path& dir) {
    std::vector<fs::path> files;
    for (const auto& entry : fs::directory_iterator(dir)) {
        if (entry.path().extension() == ".parquet") files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    EXPECT_EQ(files.size(), 1u) << dir;
    if (files.size() != 1u) return nullptr;
    auto [table, row_groups] = test_helpers::ReadParquet(files[0]);
    EXPECT_EQ(row_groups, 1) << files[0];
    return table;
}

std::vector<std::string> BuildChildEnv(const fs::path& working_dir) {
    std::vector<std::string> env;
    for (char** ep = environ; ep != nullptr && *ep != nullptr; ++ep)
        env.emplace_back(*ep);
#if defined(__SANITIZE_THREAD__)
    const fs::path supp_path = working_dir / ".tsan_suppressions";
    std::ofstream(supp_path) << "race:libarrow.so\nrace:libparquet.so\n"
                             << "race:parquet::default_writer_properties\nrace:arrow::detail::Fingerprintable\n";
    auto upsert = [&](const std::string& key, const std::string& val, bool append_colon) {
        const std::string prefix = key + "=";
        for (auto& entry : env) {
            if (entry.rfind(prefix, 0) == 0) {
                entry = (append_colon && entry.size() > prefix.size()) ? (entry + ":" + val) : (prefix + val);
                return;
            }
        }
        env.push_back(prefix + val);
    };
    upsert("TSAN_OPTIONS", "suppressions=" + supp_path.string(), true);
    upsert("ARROW_DEFAULT_MEMORY_POOL", "system", false);
#else
    (void)working_dir;
#endif
    return env;
}

ProcessResult RunMain(const std::vector<std::string>& args, const fs::path& working_dir) {
    ProcessResult res;
    const std::string bin_path = EASYIEX_MAIN_BIN;
    const std::string cwd_str = working_dir.string();

    std::vector<std::string> arg_storage = {bin_path};
    arg_storage.insert(arg_storage.end(), args.begin(), args.end());
    std::vector<char*> argv_ptrs;
    for (auto& a : arg_storage)
        argv_ptrs.push_back(a.data());
    argv_ptrs.push_back(nullptr);

    std::vector<std::string> env_storage = BuildChildEnv(working_dir);
    std::vector<char*> envp_ptrs;
    for (auto& e : env_storage)
        envp_ptrs.push_back(e.data());
    envp_ptrs.push_back(nullptr);

    int out_pipe[2]{-1, -1}, err_pipe[2]{-1, -1};
    if (pipe(out_pipe) != 0 || pipe(err_pipe) != 0) {
        if (out_pipe[0] >= 0) close(out_pipe[0]), close(out_pipe[1]);
        ADD_FAILURE() << "pipe() failed";
        return res;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        close(out_pipe[0]), close(out_pipe[1]), close(err_pipe[0]), close(err_pipe[1]);
        ADD_FAILURE() << "fork() failed";
        return res;
    }
    if (pid == 0) {
        close(out_pipe[0]), close(err_pipe[0]);
        if (dup2(out_pipe[1], STDOUT_FILENO) < 0 || dup2(err_pipe[1], STDERR_FILENO) < 0) _exit(125);
        close(out_pipe[1]), close(err_pipe[1]);
        if (chdir(cwd_str.c_str()) != 0) _exit(126);
        execve(bin_path.c_str(), argv_ptrs.data(), envp_ptrs.data());
        _exit(127);
    }

    close(out_pipe[1]), close(err_pipe[1]);
    pollfd fds[2] = {{out_pipe[0], POLLIN, 0}, {err_pipe[0], POLLIN, 0}};
    std::string* bufs[2] = {&res.stdout_output, &res.stderr_output};
    int open_fds = 2;
    char chunk[4096];
    while (open_fds > 0) {
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < 2; ++i) {
            if (fds[i].fd < 0 || (fds[i].revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
            const ssize_t n = read(fds[i].fd, chunk, sizeof(chunk));
            if (n > 0) {
                bufs[i]->append(chunk, static_cast<size_t>(n));
            } else if (n == 0 || errno != EINTR) {
                close(fds[i].fd);
                fds[i].fd = -1;
                --open_fds;
            }
        }
    }
    for (auto& pfd : fds) {
        if (pfd.fd >= 0) close(pfd.fd);
    }

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    if (WIFEXITED(status)) {
        res.exited = true;
        res.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        res.term_signal = WTERMSIG(status);
    }
    return res;
}

TEST(CliE2ETest, MissingAndExtraArgsPrintUsageAndExitTwo) {
    test_helpers::TempDir tmp("cli_e2e_bad_args");
    for (const auto& args : std::vector<std::vector<std::string>>{{}, {"a.pcap", "b.pcap"}}) {
        const ProcessResult res = RunMain(args, tmp.path);
        ASSERT_TRUE(res.exited) << "terminated by signal " << res.term_signal;
        EXPECT_EQ(res.exit_code, 2);
        EXPECT_TRUE(res.stdout_output.empty()) << res.stdout_output;
        EXPECT_NE(res.stderr_output.find("Usage:"), std::string::npos) << res.stderr_output;
        EXPECT_NE(res.stderr_output.find(EASYIEX_MAIN_BIN), std::string::npos) << res.stderr_output;
    }
}

TEST(CliE2ETest, HelpFlagsPrintUsageAndExitZero) {
    test_helpers::TempDir tmp("cli_e2e_help");
    for (const char* flag : {"--help", "-h"}) {
        const ProcessResult res = RunMain({flag}, tmp.path);
        ASSERT_TRUE(res.exited) << flag << " terminated by signal " << res.term_signal;
        EXPECT_EQ(res.exit_code, 0) << flag;
        EXPECT_TRUE(res.stderr_output.empty()) << flag << ": " << res.stderr_output;
        EXPECT_NE(res.stdout_output.find("Usage:"), std::string::npos) << flag << ": " << res.stdout_output;
        EXPECT_NE(res.stdout_output.find("--feed"), std::string::npos) << flag << ": " << res.stdout_output;
        EXPECT_NE(res.stdout_output.find("--book-depth"), std::string::npos) << flag << ": " << res.stdout_output;
        EXPECT_NE(res.stdout_output.find("--no-deltas"), std::string::npos) << flag << ": " << res.stdout_output;
        EXPECT_NE(res.stdout_output.find(EASYIEX_MAIN_BIN), std::string::npos) << flag << ": " << res.stdout_output;
    }
}

TEST(CliE2ETest, InvalidFeedArgsAndUnknownFlagsExitTwo) {
    test_helpers::TempDir tmp("cli_e2e_bad_feed");
    const std::vector<std::vector<std::string>> bad_invocations = {
        {"--feed"},
        {"--feed", "tops"},
        {"--feed", "invalid", "a.pcap"},
        {"--feed=TOPS", "a.pcap"},
        {"--feed=", "a.pcap"},
        {"--unknown", "a.pcap"},
        {"--no-deltas"},
        {"--no-deltas=true", "a.pcap"},
        {"--book-depth"},
        {"--book-depth", "10"},
        {"--book-depth", "-1", "a.pcap"},
        {"--book-depth=-1", "a.pcap"},
        {"--book-depth=", "a.pcap"},
        {"--book-depth", "abc", "a.pcap"},
        {"--book-depth=10x", "a.pcap"},
        {"--book-depth", "+5", "a.pcap"},
        {"--book-depth=99999999999999999999999999999", "a.pcap"},
        {"a.pcap", "--book-depth"},
        {"a.pcap", "--feed"},
    };
    for (const auto& args : bad_invocations) {
        const ProcessResult res = RunMain(args, tmp.path);
        ASSERT_TRUE(res.exited) << "terminated by signal " << res.term_signal;
        EXPECT_EQ(res.exit_code, 2);
        EXPECT_TRUE(res.stdout_output.empty()) << res.stdout_output;
        EXPECT_NE(res.stderr_output.find("Usage:"), std::string::npos) << res.stderr_output;
    }
}

TEST(CliE2ETest, NonexistentPcapPrintsDiagnosticAndExitsOne) {
    test_helpers::TempDir tmp("cli_e2e_nonexistent");
    const fs::path missing = tmp.path / "does_not_exist.pcap";
    const ProcessResult res = RunMain({missing.string()}, tmp.path);

    ASSERT_TRUE(res.exited) << "terminated by signal " << res.term_signal;
    EXPECT_EQ(res.exit_code, 1);
    EXPECT_NE(res.stderr_output.find("error:"), std::string::npos) << res.stderr_output;
    EXPECT_NE(res.stderr_output.find("does_not_exist.pcap"), std::string::npos) << res.stderr_output;
}

TEST(CliE2ETest, ValidSyntheticPcapGeneratesExpectedParquetOutputs) {
    test_helpers::TempDir tmp("cli_e2e_valid_pcap");
    const fs::path pcap_path = tmp.path / "cli_sample.pcap";
    constexpr uint64_t kTs0 = 1507209000000000000ULL;
    WriteSamplePcap(pcap_path, kTs0);

    const ProcessResult res = RunMain({pcap_path.string()}, tmp.path);
    ASSERT_TRUE(res.exited) << "terminated by signal " << res.term_signal;
    EXPECT_EQ(res.exit_code, 0) << "stderr: " << res.stderr_output;
    EXPECT_TRUE(res.stderr_output.empty()) << res.stderr_output;

    const fs::path out_dir = tmp.path / "output" / "cli_sample";
    const auto quotes = ReadSingleShard(out_dir / "quotes");
    ASSERT_NE(quotes, nullptr);
    ASSERT_EQ(quotes->num_rows(), 1);
    test_helpers::ExpectQuoteRow(*quotes, 0, kTs0 + 100, "AAPL", 200, 1502500, 1503500, 300, 0x00, 1);

    const auto trades = ReadSingleShard(out_dir / "trades");
    ASSERT_NE(trades, nullptr);
    ASSERT_EQ(trades->num_rows(), 1);
    test_helpers::ExpectTradeRow(*trades, 0, kTs0 + 200, "MSFT", 100, 3105000, 777, 0x80, 1);

    const auto breaks = ReadSingleShard(out_dir / "breaks");
    ASSERT_NE(breaks, nullptr);
    ASSERT_EQ(breaks->num_rows(), 1);
    test_helpers::ExpectTradeRow(*breaks, 0, kTs0 + 300, "MSFT", 100, 3105000, 777, 0x00, 1);

    const auto official = ReadSingleShard(out_dir / "official_prices");
    ASSERT_NE(official, nullptr);
    ASSERT_EQ(official->num_rows(), 1);
    test_helpers::ExpectOfficialRow(*official, 0, kTs0 + 400, "AAPL", 0x51, 1500000, 1);
}

TEST(CliE2ETest, FeedFlagOverridesAutoDetectionAndValidatesProtocolId) {
    test_helpers::TempDir tmp("cli_e2e_feed_flag");
    constexpr uint64_t kTs0 = 1507209000000000000ULL;

    const fs::path legacy_pcap = tmp.path / "legacy_tops.pcap";
    WriteSamplePcap(legacy_pcap, kTs0, 0x8002);

    // Without --feed, unsupported protocol_id 0x8002 fails with diagnostic.
    {
        const ProcessResult res = RunMain({legacy_pcap.string()}, tmp.path);
        ASSERT_TRUE(res.exited);
        EXPECT_EQ(res.exit_code, 1);
        EXPECT_NE(res.stderr_output.find("0x8002"), std::string::npos) << res.stderr_output;
    }

    // With --feed tops (both space and '=' forms, before or after path), override succeeds.
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"--feed", "tops", legacy_pcap.string()},
             {"--feed=tops", legacy_pcap.string()},
             {legacy_pcap.string(), "--feed", "tops"},
         }) {
        fs::remove_all(tmp.path / "output");
        const ProcessResult res = RunMain(args, tmp.path);
        ASSERT_TRUE(res.exited);
        EXPECT_EQ(res.exit_code, 0) << "stderr: " << res.stderr_output;
        const auto quotes = ReadSingleShard(tmp.path / "output" / "legacy_tops" / "quotes");
        ASSERT_NE(quotes, nullptr);
        EXPECT_EQ(quotes->num_rows(), 1);
    }

    // Auto-detecting DEEP (0x8004) and explicit --feed deep both run DeepProcessor.
    const fs::path deep_pcap = tmp.path / "deep_sample.pcap";
    WriteSamplePcap(deep_pcap, kTs0, 0x8004, /*deep_messages=*/true);
    for (const auto& [args, stem, expect_empty_stdout] :
         std::vector<std::tuple<std::vector<std::string>, std::string, bool>>{
             {{deep_pcap.string()}, "deep_sample", true},
             {{"--feed", "deep", legacy_pcap.string()}, "legacy_tops", false},
             {{"--feed=deep", legacy_pcap.string()}, "legacy_tops", false},
         }) {
        fs::remove_all(tmp.path / "output");
        const ProcessResult res = RunMain(args, tmp.path);
        ASSERT_TRUE(res.exited) << "terminated by signal " << res.term_signal;
        EXPECT_EQ(res.exit_code, 0) << "stderr: " << res.stderr_output;
        EXPECT_TRUE(res.stderr_output.empty()) << res.stderr_output;
        if (expect_empty_stdout) {
            EXPECT_TRUE(res.stdout_output.empty()) << res.stdout_output;
        }
        const fs::path out_dir = tmp.path / "output" / stem;
        EXPECT_FALSE(fs::exists(out_dir / "quotes"));
        const auto trades = ReadSingleShard(out_dir / "trades");
        ASSERT_NE(trades, nullptr);
        ASSERT_EQ(trades->num_rows(), 1);
        test_helpers::ExpectDeepTradeRow(*trades, 0, 3, kTs0 + 200, "MSFT", 100, 3105000, 777, 0x80, 1);

        const auto breaks = ReadSingleShard(out_dir / "breaks");
        ASSERT_NE(breaks, nullptr);
        ASSERT_EQ(breaks->num_rows(), 1);
        test_helpers::ExpectDeepTradeRow(*breaks, 0, 4, kTs0 + 300, "MSFT", 100, 3105000, 777, 0x00, 1);

        const auto official = ReadSingleShard(out_dir / "official_prices");
        ASSERT_NE(official, nullptr);
        ASSERT_EQ(official->num_rows(), 1);
        test_helpers::ExpectDeepOfficialRow(*official, 0, 5, kTs0 + 400, "AAPL", 0x51, 1500000, 1);

        if (stem == "deep_sample") {
            const auto deltas = ReadSingleShard(out_dir / "price_level_updates");
            ASSERT_NE(deltas, nullptr);
            ASSERT_EQ(deltas->num_rows(), 1);
            test_helpers::ExpectPriceLevelRow(*deltas, 0, 2, kTs0 + 100, "AAPL", 0, 1502500, 200, 0x01, 1);

            const auto book = ReadSingleShard(out_dir / "book_l2");
            ASSERT_NE(book, nullptr);
            ASSERT_EQ(book->num_columns(), 44);
            ASSERT_EQ(book->num_rows(), 1);
            const std::vector<PriceLevel> expected_bids{{1502500, 200}};
            test_helpers::ExpectBookL2Row(*book, 0, 10, 2, kTs0 + 100, "AAPL", expected_bids, {}, 1);
        }
    }

    // --book-depth configures book_l2 schema depth (space and '=' forms, before or after path).
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"--book-depth", "2", deep_pcap.string()},
             {"--book-depth=2", deep_pcap.string()},
             {deep_pcap.string(), "--book-depth", "2"},
         }) {
        fs::remove_all(tmp.path / "output");
        const ProcessResult res = RunMain(args, tmp.path);
        ASSERT_TRUE(res.exited) << "terminated by signal " << res.term_signal;
        EXPECT_EQ(res.exit_code, 0) << "stderr: " << res.stderr_output;
        EXPECT_TRUE(res.stderr_output.empty()) << res.stderr_output;
        EXPECT_TRUE(res.stdout_output.empty()) << res.stdout_output;

        const fs::path out_dir = tmp.path / "output" / "deep_sample";
        const auto book = ReadSingleShard(out_dir / "book_l2");
        ASSERT_NE(book, nullptr);
        ASSERT_EQ(book->num_columns(), 12);
        ASSERT_EQ(book->num_rows(), 1);
        const std::vector<PriceLevel> expected_bids{{1502500, 200}};
        test_helpers::ExpectBookL2Row(*book, 0, 2, 2, kTs0 + 100, "AAPL", expected_bids, {}, 1);
    }

    // --book-depth 0 disables book_l2 output and shard_map entry while keeping price_level_updates.
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"--book-depth", "0", deep_pcap.string()},
             {"--book-depth=0", deep_pcap.string()},
         }) {
        fs::remove_all(tmp.path / "output");
        const ProcessResult res = RunMain(args, tmp.path);
        ASSERT_TRUE(res.exited) << "terminated by signal " << res.term_signal;
        EXPECT_EQ(res.exit_code, 0) << "stderr: " << res.stderr_output;
        EXPECT_TRUE(res.stderr_output.empty()) << res.stderr_output;
        EXPECT_TRUE(res.stdout_output.empty()) << res.stdout_output;

        const fs::path out_dir = tmp.path / "output" / "deep_sample";
        EXPECT_FALSE(fs::exists(out_dir / "book_l2"));
        const auto deltas = ReadSingleShard(out_dir / "price_level_updates");
        ASSERT_NE(deltas, nullptr);
        ASSERT_EQ(deltas->num_rows(), 1);
        std::ifstream sm(out_dir / "shard_map.json");
        const std::string shard_map((std::istreambuf_iterator<char>(sm)), std::istreambuf_iterator<char>());
        EXPECT_EQ(shard_map.find("\"book_l2\""), std::string::npos) << shard_map;
        EXPECT_NE(shard_map.find("\"price_level_updates\""), std::string::npos) << shard_map;
    }

    // --no-deltas skips price_level_updates output for DEEP while keeping book_l2 and other tables intact.
    for (const auto& args : std::vector<std::vector<std::string>>{
             {"--no-deltas", deep_pcap.string()},
             {deep_pcap.string(), "--no-deltas"},
             {"--feed", "deep", "--no-deltas", deep_pcap.string()},
         }) {
        fs::remove_all(tmp.path / "output");
        const ProcessResult res = RunMain(args, tmp.path);
        ASSERT_TRUE(res.exited) << "terminated by signal " << res.term_signal;
        EXPECT_EQ(res.exit_code, 0) << "stderr: " << res.stderr_output;
        EXPECT_TRUE(res.stderr_output.empty()) << res.stderr_output;
        EXPECT_TRUE(res.stdout_output.empty()) << res.stdout_output;

        const fs::path out_dir = tmp.path / "output" / "deep_sample";
        EXPECT_FALSE(fs::exists(out_dir / "price_level_updates"));
        const auto book = ReadSingleShard(out_dir / "book_l2");
        ASSERT_NE(book, nullptr);
        ASSERT_EQ(book->num_rows(), 1);
        const auto trades = ReadSingleShard(out_dir / "trades");
        ASSERT_NE(trades, nullptr);
        ASSERT_EQ(trades->num_rows(), 1);
        std::ifstream sm(out_dir / "shard_map.json");
        const std::string shard_map((std::istreambuf_iterator<char>(sm)), std::istreambuf_iterator<char>());
        EXPECT_EQ(shard_map.find("\"price_level_updates\""), std::string::npos) << shard_map;
        EXPECT_NE(shard_map.find("\"book_l2\""), std::string::npos) << shard_map;
    }

    // --book-depth 0 --no-deltas skips both L2 outputs while keeping trades/breaks/official_prices.
    {
        fs::remove_all(tmp.path / "output");
        const ProcessResult res = RunMain({"--book-depth", "0", "--no-deltas", deep_pcap.string()}, tmp.path);
        ASSERT_TRUE(res.exited);
        EXPECT_EQ(res.exit_code, 0) << "stderr: " << res.stderr_output;
        const fs::path out_dir = tmp.path / "output" / "deep_sample";
        EXPECT_FALSE(fs::exists(out_dir / "book_l2"));
        EXPECT_FALSE(fs::exists(out_dir / "price_level_updates"));
        EXPECT_EQ(ReadSingleShard(out_dir / "trades")->num_rows(), 1);
    }

    // --no-deltas and --book-depth are accepted as no-ops on TOPS feeds.
    {
        fs::remove_all(tmp.path / "output");
        const ProcessResult res =
            RunMain({"--feed", "tops", "--no-deltas", "--book-depth", "5", legacy_pcap.string()}, tmp.path);
        ASSERT_TRUE(res.exited);
        EXPECT_EQ(res.exit_code, 0) << "stderr: " << res.stderr_output;
        const auto quotes = ReadSingleShard(tmp.path / "output" / "legacy_tops" / "quotes");
        ASSERT_NE(quotes, nullptr);
        EXPECT_EQ(quotes->num_rows(), 1);
    }

    // Empty PCAP fails auto-detection cleanly.
    const fs::path empty_pcap = tmp.path / "empty.pcap";
    std::vector<uint8_t> empty_hdr;
    AppendLE<uint32_t>(empty_hdr, 0xa1b2c3d4u);
    AppendLE<uint16_t>(empty_hdr, 2);
    AppendLE<uint16_t>(empty_hdr, 4);
    AppendLE<uint32_t>(empty_hdr, 0);
    AppendLE<uint32_t>(empty_hdr, 0);
    AppendLE<uint32_t>(empty_hdr, 65535);
    AppendLE<uint32_t>(empty_hdr, 1);
    std::ofstream(empty_pcap, std::ios::binary)
        .write(reinterpret_cast<const char*>(empty_hdr.data()), static_cast<std::streamsize>(empty_hdr.size()));

    const ProcessResult empty_res = RunMain({empty_pcap.string()}, tmp.path);
    ASSERT_TRUE(empty_res.exited);
    EXPECT_EQ(empty_res.exit_code, 1);
    EXPECT_NE(empty_res.stderr_output.find("error:"), std::string::npos) << empty_res.stderr_output;
}

}  // namespace
