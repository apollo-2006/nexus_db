// Engine tests. `make test`.
//
// The crash tests fork: the child writes and then _exit()s, which skips every
// destructor, so nothing flushes the memtable on the way out. Whatever the parent
// can read back afterwards survived only because it was in the write-ahead log.
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>

#include "../include/bloom.hpp"
#include "../include/crc32c.hpp"
#include "../include/db.hpp"

namespace fs = std::filesystem;
static int failures = 0;

static void check(bool ok, const char* name) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", name);
    if (!ok) failures++;
}

static std::string fresh(const char* name) {
    std::string dir = "/tmp/nexus_db_test_" + std::to_string(getpid()) + "_" + name;
    fs::remove_all(dir);
    return dir;
}

// Logs are numbered, and several can exist at once: one per memtable that has
// not been flushed yet.
static std::vector<fs::path> wal_files(const std::string& dir) {
    std::vector<std::pair<unsigned long long, fs::path>> found;
    for (const auto& e : fs::directory_iterator(dir)) {
        const std::string name = e.path().filename().string();
        if (name.rfind("wal_", 0) != 0 || e.path().extension() != ".log") continue;
        found.emplace_back(std::stoull(name.substr(4)), e.path());
    }
    std::sort(found.begin(), found.end());
    std::vector<fs::path> paths;
    for (auto& [seq, path] : found) paths.push_back(path);
    return paths;
}

static uintmax_t wal_bytes(const std::string& dir) {
    uintmax_t total = 0;
    for (const auto& path : wal_files(dir)) total += fs::file_size(path);
    return total;
}

static uintmax_t sst_bytes(const std::string& dir) {
    uintmax_t total = 0;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.path().extension() == ".sst") total += e.file_size();
    return total;
}

// What a failing disk does: one byte comes back different from what was written.
static void flip_byte(const fs::path& path, std::streamoff offset) {
    std::fstream f(path, std::ios::in | std::ios::out | std::ios::binary);
    f.seekg(offset);
    char c = 0;
    f.get(c);
    f.seekp(offset);
    f.put(static_cast<char>(c ^ 0x40));
}

static std::vector<fs::path> sst_files(const std::string& dir) {
    std::vector<fs::path> paths;
    for (const auto& e : fs::directory_iterator(dir))
        if (e.path().extension() == ".sst") paths.push_back(e.path());
    std::sort(paths.begin(), paths.end());
    return paths;
}

// Stands in for libc's fdatasync, so a test can ask how much of a log was on the
// device at a given moment, which is all of it that a power cut has to leave.
static std::mutex synced_mu;
static std::map<ino_t, off_t> synced_bytes;

extern "C" int fdatasync(int fd) {
    struct stat st;
    if (fstat(fd, &st) == 0) {
        std::lock_guard<std::mutex> hold(synced_mu);
        synced_bytes[st.st_ino] = st.st_size;
    }
    return static_cast<int>(syscall(SYS_fdatasync, fd));
}

// And for fsync, so a test can have the next few fail. Directories are let through:
// the engine has nothing to do about one of those failing.
static std::atomic<int> failing_fsyncs{0};

extern "C" int fsync(int fd) {
    struct stat st;
    if (failing_fsyncs > 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
        failing_fsyncs--;
        errno = EIO;
        return -1;
    }
    return static_cast<int>(syscall(SYS_fsync, fd));
}

static off_t synced_size(const fs::path& path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0) return 0;
    std::lock_guard<std::mutex> hold(synced_mu);
    const auto it = synced_bytes.find(st.st_ino);
    return it == synced_bytes.end() ? 0 : it->second;
}

template <typename Fn>
static bool throws_corruption(Fn&& fn) {
    try {
        fn();
    } catch (const Corruption&) {
        return true;
    }
    return false;
}

static void crash_after(const std::string& dir, int n, size_t limit) {
    std::fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        std::freopen("/dev/null", "w", stdout);
        auto* db = new NexusDB(dir, limit);  // deliberately never deleted
        for (int i = 0; i < n; i++) db->put("k" + std::to_string(i), "v" + std::to_string(i));
        db->remove("k3");
        _exit(0);
    }
    int status;
    waitpid(pid, &status, 0);
}

int main() {
    {
        // The filter may say maybe about a key it has never seen, which costs a
        // wasted seek, but it may never say no about one it holds, which would
        // lose data.
        std::vector<std::string> keys;
        for (int i = 0; i < 10000; i++) keys.push_back("user_" + std::to_string(i));
        const BloomFilter filter = BloomFilter::build(keys);

        bool all_present = true;
        for (const auto& key : keys) all_present &= filter.maybe_contains(key);
        check(all_present, "every key that was added reads back as maybe present");

        int false_positives = 0;
        for (int i = 0; i < 100000; i++)
            if (filter.maybe_contains("absent_" + std::to_string(i))) false_positives++;
        // Ten bits per key puts the theoretical rate near 1%. The bound here is
        // loose enough to survive a different key distribution and tight enough
        // that a broken hash, which would drive it toward 100%, fails.
        check(false_positives < 3000, "fewer than 3% of absent keys are false positives");

        check(!BloomFilter::build({}).maybe_contains("anything"),
              "a filter built from no keys rules out every key");
    }

    {
        auto dir = fresh("basic");
        NexusDB db(dir);
        db.put("a", "1");
        db.put("a", "2");
        db.put("b", "3");
        db.remove("b");
        check(db.get("a") == std::optional<std::string>("2"), "overwrite returns the newest value");
        check(!db.get("b").has_value(), "a deleted key reads as missing");
        check(!db.get("never").has_value(), "a key that was never written reads as missing");
        auto t = db.get_traced("a");
        check(t.source == -1 && t.sstables_checked == 0, "a fresh key is answered from the memtable");
    }

    {
        // Level 0 only, so the read path can be watched with every flush still
        // sitting where it landed.
        auto dir = fresh("level0");
        NexusDB::Options opts;
        opts.memtable_limit = 4096;
        opts.background = false;
        opts.l0_compaction_trigger = 1000;  // no compaction in this test
        NexusDB db(dir, opts);
        for (int i = 0; i < 2000; i++) db.put("k" + std::to_string(i), std::string(40, 'x'));

        check(db.sstable_count() >= 10 && db.files_in_level(0) == db.sstable_count(),
              "a small memtable limit flushes many files, all into level 0");

        auto t = db.get_traced("k0");
        check(t.value && t.source > 0, "an old key is found below the newer files");
        check(t.sstables_skipped > 0 && t.sstables_checked <= 2,
              "the files that cannot hold it are skipped rather than read");

        auto miss = db.get_traced("k99999");
        check(!miss.value && miss.sstables_checked <= 1,
              "a missing key is ruled out of nearly every file without a read");
    }

    {
        auto dir = fresh("flush");
        {
            NexusDB db(dir, 4096);
            for (int i = 0; i < 2000; i++) db.put("k" + std::to_string(i), std::string(40, 'x'));
            db.remove("k5");
            db.put("k6", "newest");
            db.wait_for_background();
            check(db.flush_count() >= 10, "a small memtable limit flushes many times");
            check(db.compaction_count() > 0 && db.sstable_count() < db.flush_count(),
                  "compaction merges those flushes into fewer files");
            check(db.level_count() > 1 && db.files_in_level(1) > 0, "and moves them off level 0");
            check(db.get("k0") == std::optional<std::string>(std::string(40, 'x')),
                  "an old key survives the merge");
        }
        NexusDB db(dir, 4096);
        check(db.get("k1999") == std::optional<std::string>(std::string(40, 'x')), "reopen re-adopts SSTables");
        check(!db.get("k5").has_value(), "a tombstone still hides the older value after reopening");
        check(db.get("k6") == std::optional<std::string>("newest"), "the newest value wins across files");
    }

    {
        // Every key rewritten five times. Without compaction all six versions
        // stay on disk; with it only the newest survives the merge.
        auto dir = fresh("space");
        NexusDB::Options opts;
        opts.memtable_limit = 16 * 1024;
        opts.base_level_bytes = 64 * 1024;
        opts.target_file_bytes = 32 * 1024;
        NexusDB db(dir, opts);

        const std::string value(60, 'v');
        for (int round = 0; round < 6; round++)
            for (int i = 0; i < 2000; i++) db.put("key" + std::to_string(i), value);
        db.wait_for_background();

        const uintmax_t live = 2000 * (value.size() + 8);
        check(sst_bytes(dir) < 3 * live, "rewritten keys do not keep six copies on disk");
        check(db.get("key1999") == std::optional<std::string>(value), "and the newest version is the one that is read");

        for (int i = 0; i < 2000; i++) db.remove("key" + std::to_string(i));
        db.wait_for_background();
        bool all_gone = true;
        for (int i = 0; i < 2000; i++) all_gone &= !db.get("key" + std::to_string(i)).has_value();
        check(all_gone, "deleting every key reads back as empty");
        check(sst_bytes(dir) < live, "and the deletions release the space rather than adding to it");
    }

    {
        // Four readers against a tree that a writer and the worker are both
        // changing underneath them. Every key holds the same value throughout,
        // so any version a reader sees is the right one, and a missing key is
        // not.
        auto dir = fresh("threads");
        NexusDB::Options opts;
        opts.memtable_limit = 32 * 1024;
        opts.base_level_bytes = 128 * 1024;
        opts.target_file_bytes = 64 * 1024;
        NexusDB db(dir, opts);

        const std::string value(80, 'v');
        const int keys = 5000;
        for (int i = 0; i < keys; i++) db.put("key" + std::to_string(i), value);

        std::atomic<bool> stop{false};
        std::atomic<int> wrong{0};
        std::atomic<long> reads{0};
        std::vector<std::thread> readers;
        for (int t = 0; t < 4; t++) {
            readers.emplace_back([&, t] {
                std::mt19937 rng(static_cast<unsigned>(t) + 1);
                while (!stop.load()) {
                    auto value_read = db.get("key" + std::to_string(rng() % keys));
                    if (!value_read || *value_read != value) wrong++;
                    reads++;
                }
            });
        }
        for (int round = 0; round < 3; round++)
            for (int i = 0; i < keys; i++) db.put("key" + std::to_string(i), value);
        stop = true;
        for (auto& reader : readers) reader.join();

        check(wrong.load() == 0 && reads.load() > 0,
              "reads stay correct while a writer and the compactor work underneath them");
    }

    {
        // What a crash during a compaction leaves: outputs on disk that the
        // manifest does not name, and the inputs it does name still in place.
        auto dir = fresh("orphan");
        {
            NexusDB db(dir, 4096);
            for (int i = 0; i < 500; i++) db.put("k" + std::to_string(i), "v" + std::to_string(i));
            db.wait_for_background();
        }
        const uintmax_t before = sst_bytes(dir);
        { std::ofstream f(dir + "/data_99999.sst", std::ios::binary); f << std::string(4096, 'x'); }

        NexusDB db(dir, 4096);
        check(!fs::exists(dir + "/data_99999.sst"), "a file the manifest does not name is removed at open");
        check(sst_bytes(dir) == before, "and nothing it does name is touched");
        check(db.get("k499") == std::optional<std::string>("v499"), "the data is intact");
    }

    {
        // The engine used to store deletions as the literal value "@@TOMBSTONE@@",
        // so writing that string deleted the key instead of storing it.
        auto dir = fresh("tombstone_value");
        const std::string looks_like_a_tombstone = "@@TOMBSTONE@@";
        {
            NexusDB db(dir, 4096);
            db.put("marker", looks_like_a_tombstone);
            db.put("padding", std::string(8192, 'x'));  // forces a flush
            check(db.get("marker") == std::optional<std::string>(looks_like_a_tombstone),
                  "a value that looks like a tombstone is still a value");
        }
        NexusDB db(dir, 4096);
        check(db.get("marker") == std::optional<std::string>(looks_like_a_tombstone),
              "and it survives a flush and reopen");

        auto t = db.get_traced("marker");
        check(t.value.has_value() && !t.tombstone, "the read is not reported as a deletion");
    }

    {
        auto dir = fresh("foreign_sst");
        fs::create_directories(dir);
        { std::ofstream f(dir + "/data_0.sst", std::ios::binary); f << "not an sstable at all"; }
        NexusDB db(dir);
        db.put("k", "v");
        check(db.get("k") == std::optional<std::string>("v") && !db.get("other").has_value(),
              "a file that is not an SSTable is not parsed as one");
    }

    {
        auto dir = fresh("crash");
        crash_after(dir, 50, NexusDB::DEFAULT_MEMTABLE_LIMIT);
        check(wal_bytes(dir) > 0, "the crashed process left a WAL behind");
        NexusDB db(dir);
        check(db.wal_records_replayed() == 51, "all 50 puts and the delete are replayed");
        check(db.get("k49") == std::optional<std::string>("v49"), "a write that was never flushed survives the crash");
        check(!db.get("k3").has_value(), "a delete that was never flushed survives the crash");
    }

    {
        auto dir = fresh("crash_after_flush");
        crash_after(dir, 3000, 8192);
        NexusDB db(dir, 8192);
        bool all = true;
        for (int i = 0; i < 3000; i++) if (i != 3 && db.get("k" + std::to_string(i)) != std::optional<std::string>("v" + std::to_string(i))) all = false;
        check(all && db.sstable_count() > 0, "a crash after several flushes loses nothing: SSTables plus WAL");
    }

    {
        auto dir = fresh("torn");
        crash_after(dir, 10, NexusDB::DEFAULT_MEMTABLE_LIMIT);
        const auto wal = wal_files(dir).back();
        const auto whole = fs::file_size(wal);
        fs::resize_file(wal, whole - 3);  // the last record is cut mid-value
        {
            NexusDB db(dir);
            check(db.wal_records_replayed() == 10, "a torn final record is skipped, the rest replay");
            check(fs::file_size(wal) < whole - 3, "the torn tail is truncated off the log");
            db.put("after", "tear");
        }
        // A clean close flushes everything, so crash again to prove the log is readable
        // past the point where it was torn.
        crash_after(dir, 0, NexusDB::DEFAULT_MEMTABLE_LIMIT);
        NexusDB db(dir);
        check(db.get("after") == std::optional<std::string>("tear"), "writes after a torn tail are still readable");
    }

    {
        auto dir = fresh("garbage");
        fs::create_directories(dir);
        { std::ofstream f(dir + "/wal_0.log", std::ios::binary); f << "\xff\xff\xff\xff\xff\xff\xff\x7f garbage"; }
        NexusDB db(dir);
        check(db.wal_records_replayed() == 0 && fs::file_size(dir + "/wal_0.log") == 0,
              "a corrupt length is not allocated; the log is truncated to its last good record");
    }

    {
        // Keys spread over the memtable and several levels, with overwrites and
        // deletes on top, so a scan has to merge all of them to be right.
        auto dir = fresh("scan");
        NexusDB::Options opts;
        opts.background = false;
        opts.memtable_limit = 2048;
        opts.base_level_bytes = 8192;
        opts.target_file_bytes = 4096;
        NexusDB db(dir, opts);

        const auto key = [](int i) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "k%04d", i);
            return std::string(buf);
        };
        for (int i = 0; i < 1000; i++) db.put(key(i), "old");
        for (int i = 0; i < 1000; i += 2) db.put(key(i), "new");
        for (int i = 3; i < 1000; i += 10) db.remove(key(i));
        check(db.level_count() > 1 && db.memtable_bytes() > 0, "the keys are spread over levels and the memtable");

        const auto all = db.scan("");
        bool right = all.size() == 900;
        for (size_t n = 0; n < all.size() && right; n++) {
            const int i = std::stoi(all[n].first.substr(1));
            right = i % 10 != 3 && all[n].second == (i % 2 == 0 ? "new" : "old") &&
                    (n == 0 || all[n - 1].first < all[n].first);
        }
        check(right, "a scan returns every live key once, in order, with its newest value");

        const auto part = db.scan(key(100), key(200));
        check(part.size() == 90 && part.front().first == key(100) && part.back().first == key(199),
              "a range includes its start and stops before its end");

        const auto page = db.scan(key(100), "", 5);
        check(page.size() == 5 && page[3].first == key(104) && page[4].first == key(105),
              "a limit counts live keys, so a deleted one does not use up a place");

        check(db.scan(key(500), key(500)).empty() && db.scan("zzz").empty() && db.scan("", "a").empty(),
              "an empty range, and one outside every key, return nothing");
    }

    {
        // Random writes and deletes checked against a std::map that is given
        // the same ones, while flushes and compactions run underneath.
        auto dir = fresh("scan_model");
        NexusDB::Options opts;
        opts.memtable_limit = 4096;
        opts.base_level_bytes = 16 * 1024;
        opts.target_file_bytes = 8192;

        std::map<std::string, std::string> model;
        std::mt19937 rng(7);
        const auto matches = [&](NexusDB& db, const std::string& start, const std::string& end, size_t limit) {
            std::vector<std::pair<std::string, std::string>> expect;
            for (auto it = model.lower_bound(start); it != model.end() && expect.size() < limit; ++it) {
                if (!end.empty() && it->first >= end) break;
                expect.emplace_back(*it);
            }
            return db.scan(start, end, limit) == expect;
        };

        bool agree = true;
        {
            NexusDB db(dir, opts);
            for (int op = 0; op < 30000; op++) {
                const std::string k = "key" + std::to_string(rng() % 3000);
                if (rng() % 4 == 0) {
                    db.remove(k);
                    model.erase(k);
                } else {
                    const std::string v = "v" + std::to_string(op);
                    db.put(k, v);
                    model[k] = v;
                }
                if (op % 500 == 499) {
                    const std::string a = "key" + std::to_string(rng() % 3000);
                    const std::string b = "key" + std::to_string(rng() % 3000);
                    agree &= matches(db, a, "", 1 + rng() % 40);
                    agree &= matches(db, std::min(a, b), std::max(a, b), NexusDB::NO_LIMIT);
                }
            }
            agree &= matches(db, "", "", NexusDB::NO_LIMIT);
            check(db.compaction_count() > 0 && agree, "scans agree with a std::map through 30,000 random writes and deletes");
        }
        NexusDB db(dir, opts);
        check(matches(db, "", "", NexusDB::NO_LIMIT), "and still agree after a reopen");
    }

    {
        // A scan is one moment of the database. Every key here exists before the
        // scans start and is only ever rewritten with the same value, so a page
        // of 50 from any key has to be exactly the next 50 keys: one missing or
        // repeated means the scan saw a flush or a compaction half done.
        auto dir = fresh("scan_threads");
        NexusDB::Options opts;
        opts.memtable_limit = 16 * 1024;
        opts.base_level_bytes = 64 * 1024;
        opts.target_file_bytes = 32 * 1024;
        NexusDB db(dir, opts);

        const int keys = 2000;
        const std::string value(40, 's');
        const auto key = [](int i) {
            char buf[16];
            std::snprintf(buf, sizeof(buf), "key%05d", i);
            return std::string(buf);
        };
        for (int i = 0; i < keys; i++) db.put(key(i), value);

        std::atomic<bool> stop{false};
        std::atomic<int> wrong{0}, scans{0};
        std::vector<std::thread> scanners;
        for (int t = 0; t < 3; t++) {
            scanners.emplace_back([&, t] {
                std::mt19937 rng(static_cast<unsigned>(t) + 11);
                while (!stop) {
                    const int from = static_cast<int>(rng() % (keys - 50));
                    const auto page = db.scan(key(from), "", 50);
                    bool ok = page.size() == 50;
                    for (int n = 0; n < 50 && ok; n++) ok = page[n].first == key(from + n) && page[n].second == value;
                    if (!ok) wrong++;
                    scans++;
                }
            });
        }
        for (int round = 0; round < 4; round++)
            for (int i = 0; i < keys; i++) db.put(key(i), value);
        stop = true;
        for (auto& scanner : scanners) scanner.join();

        check(wrong.load() == 0 && scans.load() > 0 && db.compaction_count() > 0,
              "scans see one consistent moment while a writer and the compactor work underneath them");
    }

    {
        // The standard check value for CRC-32C, so the checksums in these files
        // are ones another implementation would agree with.
        check(crc32c(std::string("123456789")) == 0xE3069283u, "crc32c matches the published check value");
    }

    {
        auto dir = fresh("bad_block");
        {
            NexusDB db(dir);
            for (int i = 0; i < 200; i++) db.put("k" + std::to_string(1000 + i), "v" + std::to_string(i));
        }
        const fs::path file = sst_files(dir).front();
        std::string first, last;
        {
            SSTableReader reader(file.string());
            first = reader.min_key();
            last = reader.max_key();
        }
        flip_byte(file, static_cast<std::streamoff>(sst::HEADER_BYTES) + 12);  // inside the first record

        NexusDB db(dir);
        check(throws_corruption([&] { db.get(first); }),
              "a read that lands in a damaged block is refused, not answered as a miss");
        check(db.get(last) == std::optional<std::string>("v199"), "a block the damage did not touch still reads");
        check(throws_corruption([&] { SSTableReader(file.string()).read_all(); }),
              "reading the whole file reports the damage rather than returning part of it");
    }

    {
        auto dir = fresh("bad_index");
        {
            NexusDB db(dir);
            for (int i = 0; i < 200; i++) db.put("k" + std::to_string(i), "v" + std::to_string(i));
        }
        const fs::path file = sst_files(dir).front();
        flip_byte(file, static_cast<std::streamoff>(fs::file_size(file)) - 8);  // in the Bloom filter
        check(throws_corruption([&] { NexusDB db(dir); }),
              "a file with a damaged index or filter stops the open instead of leaving a hole in the tree");
        check(fs::exists(file), "and the damaged file is left on disk for whoever comes to repair it");
    }

    {
        auto dir = fresh("bad_manifest");
        {
            NexusDB db(dir, 4096);
            for (int i = 0; i < 500; i++) db.put("k" + std::to_string(i), "v" + std::to_string(i));
        }
        const auto before = sst_bytes(dir);
        fs::resize_file(dir + "/MANIFEST", 0);  // what a rename without an fsync leaves after a power cut
        check(throws_corruption([&] { NexusDB db(dir, 4096); }), "an empty manifest stops the open");
        check(before > 0 && sst_bytes(dir) == before, "and no SSTable is deleted for being unlisted");
    }

    {
        auto dir = fresh("bad_manifest_bit");
        {
            NexusDB db(dir, 4096);
            for (int i = 0; i < 500; i++) db.put("k" + std::to_string(i), "v" + std::to_string(i));
        }
        flip_byte(dir + "/MANIFEST", 20);  // in the file list
        check(throws_corruption([&] { NexusDB db(dir, 4096); }), "a manifest with one flipped bit fails its checksum");
    }

    {
        auto dir = fresh("bad_wal");
        crash_after(dir, 10, NexusDB::DEFAULT_MEMTABLE_LIMIT);
        // Every record here is 8 bytes of framing and 13 of payload. This lands
        // on the last byte of the value in the sixth one, k5.
        flip_byte(wal_files(dir).back(), static_cast<std::streamoff>(wal::HEADER_BYTES) + 21 * 5 + 20);
        NexusDB db(dir);
        check(db.wal_records_replayed() == 5, "replay stops at a record whose checksum fails");
        check(db.get("k4") == std::optional<std::string>("v4"), "everything before it is kept");
        check(!db.get("k5").has_value(), "and the damaged value is not replayed as if it had been written");
    }

    {
        auto dir = fresh("bad_compaction");
        NexusDB::Options options;
        options.background = false;
        options.memtable_limit = 4096;
        NexusDB db(dir, options);
        int i = 0;
        while (db.sstable_count() < 3) db.put("k" + std::to_string(i++), std::string(40, 'x'));
        const auto files = sst_files(dir);
        flip_byte(files.front(), static_cast<std::streamoff>(sst::HEADER_BYTES) + 12);

        // The fourth flush asks for a compaction of level 0, which has to read
        // the damaged file.
        for (int n = 0; n < 2000; n++) db.put("k" + std::to_string(i++), std::string(40, 'x'));
        check(!db.background_error().empty() && db.compaction_count() == 0,
              "a compaction that meets a damaged input stops and says why");
        bool kept = true;
        for (const auto& file : files) kept &= fs::exists(file);
        check(kept, "none of its inputs are deleted");
        check(db.get("k" + std::to_string(i - 1)) == std::optional<std::string>(std::string(40, 'x')),
              "and writes and reads carry on without it");
    }

    {
        auto dir = fresh("sync");
        NexusDB::Options options;
        options.sync_writes = true;
        {
            NexusDB db(dir, options);
            for (int i = 0; i < 20; i++) db.put("k" + std::to_string(i), "v" + std::to_string(i));
            db.remove("k3");
        }
        NexusDB db(dir, options);
        check(db.get("k19") == std::optional<std::string>("v19") && !db.get("k3").has_value(),
              "writes with sync_writes on read back after a reopen");
    }

    {
        // Cut a log at every byte of a batch. Replay must give back the write
        // before it and then all of the batch or none of it.
        auto dir = fresh("batch");
        std::fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            std::freopen("/dev/null", "w", stdout);
            auto* db = new NexusDB(dir);
            db->put("a", "old");
            db->write_batch({{"a", "new", false}, {"b", "1", false}, {"c", "2", false}, {"a2", "", true}}, true);
            _exit(0);
        }
        int status;
        waitpid(pid, &status, 0);
        const fs::path log = wal_files(dir).back();
        std::ifstream in(log, std::ios::binary);
        const std::string whole((std::istreambuf_iterator<char>(in)), {});
        in.close();

        bool atomic = true;
        int with = 0, without = 0;
        const size_t first_end = wal::HEADER_BYTES + 8 + 1 + 4 + 1 + 4 + 3;
        for (size_t cut = first_end; cut <= whole.size(); cut++) {
            const auto copy = fresh("batch_cut");
            fs::create_directories(copy);
            std::ofstream(copy + "/wal_0.log", std::ios::binary) << whole.substr(0, cut);
            NexusDB db(copy);
            const auto a = db.get("a"), b = db.get("b"), c = db.get("c");
            const bool all = a == "new" && b == "1" && c == "2";
            const bool none = a == "old" && !b && !c;
            atomic &= all || none;
            (all ? with : without)++;
        }
        check(atomic && with == 1 && without == static_cast<int>(whole.size() - first_end),
              "a batch cut short at any byte is not replayed at all");

        std::string v2 = whole.substr(0, first_end);
        v2[sizeof(wal::MAGIC)] = 2;
        const auto old = fresh("wal_v2");
        fs::create_directories(old);
        std::ofstream(old + "/wal_0.log", std::ios::binary) << v2;
        NexusDB db(old);
        check(db.get("a") == std::optional<std::string>("old"), "a log from before batches still replays");
    }

    {
        // A full disk takes part of a record and refuses the rest. The write must
        // fail, and the ones after it must not end up behind the torn half.
        auto dir = fresh("full");
        std::fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            std::freopen("/dev/null", "w", stdout);
            std::signal(SIGXFSZ, SIG_IGN);
            auto* db = new NexusDB(dir);
            db->put("before", "1");
            const rlim_t size = static_cast<rlim_t>(wal_bytes(dir));
            rlimit lim{size + 20, RLIM_INFINITY};
            setrlimit(RLIMIT_FSIZE, &lim);
            bool refused = false;
            try {
                db->put("during", std::string(100, 'x'));
            } catch (const std::exception&) {
                refused = true;
            }
            lim.rlim_cur = RLIM_INFINITY;
            setrlimit(RLIMIT_FSIZE, &lim);
            db->put("after", "2");
            _exit(refused ? 0 : 1);
        }
        int status;
        waitpid(pid, &status, 0);
        NexusDB db(dir);
        check(WIFEXITED(status) && WEXITSTATUS(status) == 0 && !db.get("during"),
              "a write the disk cut short is refused and does not come back");
        check(db.get("before") == std::optional<std::string>("1") && db.get("after") == std::optional<std::string>("2"),
              "and the writes on either side of it survive a crash");
    }

    {
        // SIGKILL at a random moment, over and over on one directory. The child
        // reports each batch after it returns; whatever it reported must be there.
        auto dir = fresh("kill");
        std::mt19937 rng(7);
        bool kept = true, paired = true;
        int acked = -1;
        for (int round = 0; round < 25; round++) {
            int fds[2];
            if (pipe(fds) != 0) return 1;
            std::fflush(stdout);
            pid_t pid = fork();
            if (pid == 0) {
                std::freopen("/dev/null", "w", stdout);
                NexusDB db(dir, 4096);  // small, so kills land in flushes and compactions too
                for (int i = acked + 1;; i++) {
                    const std::string v = std::to_string(i);
                    db.write_batch({{"left", v, false}, {"right", v, false}, {"n" + v, v, false}}, i % 4 == 0);
                    if (write(fds[1], &i, sizeof i) != sizeof i) _exit(0);
                }
            }
            close(fds[1]);
            std::thread killer([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(15 + rng() % 60));
                kill(pid, SIGKILL);
            });
            int i;
            while (read(fds[0], &i, sizeof i) == sizeof i) acked = i;
            killer.join();
            close(fds[0]);
            int status;
            waitpid(pid, &status, 0);

            NexusDB db(dir, 4096);
            const auto left = db.get("left"), right = db.get("right");
            paired &= left == right;
            if (acked >= 0) kept &= left.has_value() && std::stoi(*left) >= acked;
            for (int k = 0; k <= acked; k++) kept &= db.get("n" + std::to_string(k)) == std::to_string(k);
            if (left) acked = std::max(acked, std::stoi(*left));
        }
        check(kept && acked > 100, "25 kills at random moments lose no batch that had returned");
        check(paired, "and never leave half of one");
    }

    {
        // A power cut keeps what was synced and whatever else the kernel happened to
        // have written. The worst case is taken here: the newest log whole, and every
        // older one cut back to its last sync.
        const auto dir = fresh("power");
        const auto image = fresh("power_image");
        fs::create_directories(dir + "/data_0.sst");  // a flush cannot replace this, so both logs stay
        {
            NexusDB db(dir, 4096);
            int written = 0;
            while (wal_files(dir).size() < 2) db.put("k" + std::to_string(written++), std::string(100, 'x'));
            db.put("k" + std::to_string(written++), "in the new log");

            fs::create_directories(image);
            const auto logs = wal_files(dir);
            for (const auto& log : logs) {
                const fs::path copy = fs::path(image) / log.filename();
                fs::copy_file(log, copy);
                if (log != logs.back()) fs::resize_file(copy, static_cast<uintmax_t>(synced_size(log)));
            }
            NexusDB after(image);
            bool prefix = true;
            for (int i = 0; i < written; i++) prefix &= after.get("k" + std::to_string(i)).has_value();
            check(logs.size() == 2 && prefix, "a power cut cannot lose the end of one log and keep the next");
            fs::remove_all(dir + "/data_0.sst");
        }

        // Cut short anyway, an older log is damage rather than a crash.
        const auto damaged = fresh("power_damaged");
        fs::create_directories(damaged);
        {
            WriteAheadLog older(damaged + "/wal_0.log", false), newer(damaged + "/wal_1.log", false);
            older.append("a", "1", false);
            older.append("b", "2", false);
            newer.append("c", "3", false);
        }
        fs::resize_file(damaged + "/wal_0.log", fs::file_size(damaged + "/wal_0.log") - 1);
        check(throws_corruption([&] { NexusDB db(damaged); }),
              "a damaged log with newer ones after it stops the open");
    }

    {
        // The next log cannot be created. The write that needed it fails, and so do
        // the ones after it, until it can be.
        const auto dir = fresh("rotate");
        const auto attempt = [](NexusDB& db, const std::string& key) {
            try {
                db.put(key, std::string(100, 'x'));
                return true;
            } catch (const std::exception&) {
                return false;
            }
        };
        int written = 0;
        bool refused_again;
        {
            NexusDB db(dir, 4096);
            fs::create_directories(dir + "/wal_1.log");
            while (attempt(db, "k" + std::to_string(written++))) {
            }
            refused_again = !attempt(db, "k" + std::to_string(written++));
            fs::remove(dir + "/wal_1.log");
            check(refused_again && attempt(db, "k" + std::to_string(written++)),
                  "a log that cannot be created fails the write, and the next one recovers");
        }
        NexusDB db(dir, 4096);
        bool all = true;
        for (int i = 0; i < written; i++) all &= db.get("k" + std::to_string(i)).has_value();
        check(all, "and nothing that reached the old log is lost");
    }

    for (const bool background : {true, false}) {
        // The manifest cannot be replaced while flushes and compactions are due.
        // Whatever it still names, and whatever no file holds yet, has to stay.
        const auto dir = fresh("manifest_stuck");
        const auto image = fresh("manifest_stuck_image");
        NexusDB::Options options;
        options.memtable_limit = 4096;
        options.background = background;
        const auto put = [](NexusDB& db, int i) { db.put("k" + std::to_string(i % 70), std::to_string(i) + std::string(100, 'x')); };
        const auto newest = [](NexusDB& db, int written) {
            for (int i = written - 70; i < written; i++)
                if (db.get("k" + std::to_string(i % 70)) != std::to_string(i) + std::string(100, 'x')) return false;
            return true;
        };
        int written = 0;
        {
            // One flush short of a compaction.
            NexusDB db(dir, options);
            while (db.files_in_level(0) < options.l0_compaction_trigger - 1 || db.compaction_count() > 0) {
                put(db, written++);
                db.wait_for_background();
            }
        }
        {
            // Opened with a trigger of one less, so the compaction comes first.
            options.l0_compaction_trigger--;
            fs::create_directories(dir + "/MANIFEST.tmp");
            NexusDB db(dir, options);
            for (int i = 0; i < 45; i++) put(db, written++);
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            fs::copy(dir, image, fs::copy_options::recursive);  // what a kill would leave
            check(db.compaction_count() == 0 && db.flush_count() == 0 && newest(db, written),
                  "a manifest that cannot be replaced finishes no flush or compaction");
            fs::remove_all(dir + "/MANIFEST.tmp");
            for (int i = 0; i < 45; i++) put(db, written++);
            db.wait_for_background();
            check(db.compaction_count() > 0 && newest(db, written), "and both go through once it can be");
        }
        fs::remove_all(image + "/MANIFEST.tmp");
        {
            NexusDB db(image);
            check(newest(db, written - 45), "a kill in between loses nothing");
        }
        NexusDB db(dir, options);
        check(newest(db, written), "and neither does a clean close");
    }

    {
        // One memtable is stuck behind a failed flush and a newer one has started.
        // Closing fails the older flush again; the newer must not go ahead of it.
        const auto dir = fresh("close_stuck");
        NexusDB::Options options;
        options.memtable_limit = 4096;
        options.background = false;
        int written = 0;
        {
            NexusDB db(dir, options);
            failing_fsyncs = 1;
            while (failing_fsyncs > 0) db.put("k" + std::to_string(written++), std::string(100, 'x'));
            db.put("k" + std::to_string(written++), "newer");
            failing_fsyncs = 1;
        }
        const bool used = failing_fsyncs == 0;
        NexusDB db(dir, options);
        bool all = true;
        for (int i = 0; i < written; i++) all &= db.get("k" + std::to_string(i)).has_value();
        check(used && all, "closing with a flush stuck keeps the log it was for");
    }

    {
        const auto dir = fresh("locked");
        bool refused = false;
        {
            NexusDB first(dir);
            first.put("a", "1");
            try {
                NexusDB second(dir);
            } catch (const std::exception&) {
                refused = true;
            }
            first.write_batch({{"b", "2", false}}, true);
        }
        NexusDB again(dir);
        check(refused && again.get("a") == std::optional<std::string>("1") && again.get("b") == std::optional<std::string>("2"),
              "a directory opens once at a time, and again once it is closed");
    }

    // Every database above has been destroyed by now, so its final flush has run.
    const std::string prefix = "nexus_db_test_" + std::to_string(getpid()) + "_";
    for (const auto& e : fs::directory_iterator("/tmp"))
        if (e.path().filename().string().rfind(prefix, 0) == 0) fs::remove_all(e.path());

    std::printf("%s\n", failures ? "FAILED" : "all passed");
    return failures != 0;
}
