#include "../include/db.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

// Benchmark: sequential writes, then point reads against keys that live in the
// memtable, keys that were flushed to SSTables, and keys that do not exist, then
// scans, then writes that wait for the device.
//
//   ./nexus_db [num_writes] [reads_per_kind]
//
// Always starts from an empty directory. The database re-adopts SSTables on
// open, so reusing the directory would stack each run on top of the last and
// make every read slower than the one before.

using Clock = std::chrono::steady_clock;

static std::string make_key(int i) { return "user_" + std::to_string(i); }

static std::string make_value(int i) {
    return "{\"name\": \"User" + std::to_string(i) + "\", \"tier\": \"premium\"}";
}

static double us_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::micro>(Clock::now() - t0).count();
}

static void report(const char* label, std::vector<double> lat) {
    std::sort(lat.begin(), lat.end());
    const auto pct = [&](double p) { return lat[static_cast<size_t>(p * (lat.size() - 1))]; };
    double sum = 0;
    for (double v : lat) sum += v;
    std::printf("  %-22s n=%-6zu mean %9.1f us   p50 %9.1f us   p99 %9.1f us\n",
                label, lat.size(), sum / lat.size(), pct(0.50), pct(0.99));
}

int main(int argc, char** argv) {
    const int num_writes = argc > 1 ? std::atoi(argv[1]) : 1000000;
    const int reads_per_kind = argc > 2 ? std::atoi(argv[2]) : 200;
    if (num_writes <= 0 || reads_per_kind <= 0) {
        std::cerr << "usage: " << argv[0] << " [num_writes] [reads_per_kind]\n";
        return 1;
    }

    const std::string dir = "./bench_db_data";
    std::filesystem::remove_all(dir);

    std::vector<std::string> keys, values;
    keys.reserve(num_writes);
    values.reserve(num_writes);
    for (int i = 0; i < num_writes; i++) {
        keys.push_back(make_key(i));
        values.push_back(make_value(i));
    }

    NexusDB db(dir);

    auto t0 = Clock::now();
    for (int i = 0; i < num_writes; i++) db.put(keys[i], values[i]);
    const double write_ms = us_since(t0) / 1000.0;

    // Flushes and compactions run on a worker thread, so the write loop can
    // finish with work still queued. Reads are measured against a settled tree.
    const auto settle = Clock::now();
    db.wait_for_background();
    const double settle_ms = us_since(settle) / 1000.0;

    size_t sst_count = 0, sst_bytes = 0;
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        if (e.path().extension() == ".sst") {
            sst_count++;
            sst_bytes += e.file_size();
        }
    }

    std::printf("writes: %d in %.0f ms (%.0f ops/s), then %.0f ms to settle\n",
                num_writes, write_ms, num_writes / (write_ms / 1000.0), settle_ms);
    uint64_t user_bytes = 0;
    for (int i = 0; i < num_writes; i++) user_bytes += keys[i].size() + values[i].size();
    std::printf("tree:   %zu SSTables, %.1f MB on disk, %zu flushes, %zu compactions\n",
                sst_count, sst_bytes / 1e6, db.flush_count(), db.compaction_count());
    std::printf("wrote:  %.1f MB flushed + %.1f MB compacted for %.1f MB of keys and values"
                " (%.1fx amplification)\n",
                db.flushed_bytes() / 1e6, db.compacted_bytes() / 1e6, user_bytes / 1e6,
                static_cast<double>(db.flushed_bytes() + db.compacted_bytes()) / static_cast<double>(user_bytes));
    for (int level = 0; level < db.level_count(); level++) {
        std::printf("          L%d: %2zu files, %6.1f MB\n", level, db.files_in_level(level),
                    db.bytes_in_level(level) / 1e6);
    }

    // The last few thousand writes are still in the memtable; the first ones are
    // in the oldest SSTable, which a newest-first read reaches last.
    std::mt19937 rng(42);
    const int tail = std::min(num_writes, 5000);
    std::uniform_int_distribution<int> recent(num_writes - tail, num_writes - 1);
    std::uniform_int_distribution<int> any(0, num_writes - 1);

    const auto time_reads = [&](const char* label, auto next_key, bool expect_hit) {
        std::vector<double> lat;
        lat.reserve(reads_per_kind);
        for (int i = 0; i < reads_per_kind; i++) {
            const std::string k = next_key();
            auto r0 = Clock::now();
            auto v = db.get(k);
            lat.push_back(us_since(r0));
            if (v.has_value() != expect_hit) {
                std::cerr << "wrong result for " << k << "\n";
                std::exit(1);
            }
        }
        report(label, std::move(lat));
    };

    std::printf("reads:\n");
    time_reads("recent key (memtable)", [&] { return keys[recent(rng)]; }, true);
    time_reads("random existing key", [&] { return keys[any(rng)]; }, true);
    time_reads("oldest key", [&] { return keys[0]; }, true);
    // Two kinds of miss. A key outside every file's range is ruled out by the
    // range check alone; one that sorts between real keys is what the Bloom
    // filters actually have to answer, so both are worth separating.
    time_reads("missing, outside range", [&] { return std::string("nope_") + std::to_string(rng()); }, false);
    time_reads("missing, inside range", [&] { return keys[any(rng)] + "_absent"; }, false);

    // A read holds the lock only while it looks at the memtables and takes
    // references to the files it will search, so reads of different keys do not
    // wait for each other.
    std::printf("concurrent reads, random existing keys:\n");
    for (int threads : {1, 2, 4, 8}) {
        const int per_thread = 20000;
        std::vector<std::thread> workers;
        const auto start = Clock::now();
        for (int t = 0; t < threads; t++) {
            workers.emplace_back([&, t] {
                std::mt19937 local(static_cast<unsigned>(t) + 1);
                std::uniform_int_distribution<int> pick(0, num_writes - 1);
                for (int i = 0; i < per_thread; i++) db.get(keys[pick(local)]);
            });
        }
        for (auto& worker : workers) worker.join();
        const double seconds = us_since(start) / 1e6;
        std::printf("  %d thread%s %s%9.0f reads/s\n", threads, threads == 1 ? " " : "s",
                    threads < 10 ? " " : "", threads * per_thread / seconds);
    }

    // A scan merges the memtable with every level. A page is the shape a key
    // browser asks for; the full scan is every key through the merge once.
    std::printf("scans:\n");
    {
        std::vector<double> lat;
        lat.reserve(reads_per_kind);
        for (int i = 0; i < reads_per_kind; i++) {
            const std::string& from = keys[any(rng)];
            auto s0 = Clock::now();
            auto page = db.scan(from, "", 100);
            lat.push_back(us_since(s0));
            if (page.empty() || page.front().first != from) {
                std::cerr << "wrong scan from " << from << "\n";
                std::exit(1);
            }
        }
        report("100 keys from a key", std::move(lat));

        auto s0 = Clock::now();
        const auto all = db.scan("");
        const double seconds = us_since(s0) / 1e6;
        if (all.size() != static_cast<size_t>(num_writes)) {
            std::cerr << "full scan returned " << all.size() << " keys\n";
            std::exit(1);
        }
        std::printf("  every key              n=%-6zu in %.0f ms (%.1fM keys/s)\n", all.size(), seconds * 1000.0,
                    all.size() / seconds / 1e6);
    }

    // The writes above return once the record is in the kernel's page cache.
    // These return once it is on the device, so each one waits for an fsync.
    {
        const std::string sync_dir = "./bench_db_data_sync";
        std::filesystem::remove_all(sync_dir);
        NexusDB::Options options;
        options.sync_writes = true;
        const int sync_writes = std::min(num_writes, 2000);
        std::vector<double> lat;
        lat.reserve(sync_writes);
        {
            NexusDB durable(sync_dir, options);
            for (int i = 0; i < sync_writes; i++) {
                auto w0 = Clock::now();
                durable.put(keys[i], values[i]);
                lat.push_back(us_since(w0));
            }
        }
        std::filesystem::remove_all(sync_dir);
        std::printf("writes with sync_writes on (an fsync each):\n");
        report("put", std::move(lat));
    }

    return 0;
}
