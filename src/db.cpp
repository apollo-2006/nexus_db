#include "../include/db.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <utility>

#include "../include/crc32c.hpp"
#include "../include/durable.hpp"
#include "../include/encoding.hpp"
#include "../include/merge.hpp"

namespace fs = std::filesystem;

namespace {

// The manifest names every file that belongs to the tree, and at which level.
//
// It is the difference between a crash during a compaction being recoverable and
// not: the outputs of a half-finished merge are on disk but not listed, so the
// next open deletes them and reads the inputs, which are still listed. Writing a
// fresh copy and renaming it over the old one makes each update atomic.
//
//     magic "NXMANIF", version u8, next_seq u64, count u32,
//     count * [level u32][seq u64], crc u32 over everything before it
//
// Version 1 is the same without the checksum, and is still read.
constexpr char MANIFEST_MAGIC[7] = {'N', 'X', 'M', 'A', 'N', 'I', 'F'};
constexpr uint8_t MANIFEST_VERSION = 2;

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

// Whether two key ranges touch. Compaction rewrites everything a merge could
// change, which is every file one level down that overlaps its inputs.
bool ranges_overlap(const std::string& a_lo, const std::string& a_hi, const std::string& b_lo,
                    const std::string& b_hi) {
    return !(a_hi < b_lo || b_hi < a_lo);
}

// One file as a sorted run. Holding the pointer is what keeps the file on disk
// while this is inside it: a compaction may retire it at any moment.
class FileSource : public RecordSource {
public:
    explicit FileSource(SSTableFilePtr file, const std::string* from = nullptr)
        : file_(std::move(file)), it_(file_->reader) {
        if (from) {
            it_.seek(*from);
        } else {
            it_.seek_to_first();
        }
    }
    bool valid() const override { return it_.valid(); }
    const Record& head() const override { return it_.record(); }
    void next() override { it_.next(); }

private:
    SSTableFilePtr file_;
    SSTableReader::Iterator it_;
};

// A level below 0 as one sorted run. Its files are disjoint and in key order,
// so they are read one after another and only one is open at a time.
class LevelSource : public RecordSource {
public:
    LevelSource(std::vector<SSTableFilePtr> files, const std::string& from) : files_(std::move(files)) {
        open(&from);
    }
    bool valid() const override { return current_ && current_->valid(); }
    const Record& head() const override { return current_->head(); }
    void next() override {
        current_->next();
        if (!current_->valid()) {
            index_++;
            open(nullptr);
        }
    }

private:
    void open(const std::string* from) {
        current_.reset();
        while (index_ < files_.size()) {
            current_ = std::make_unique<FileSource>(files_[index_], from);
            if (current_->valid()) return;
            index_++;
        }
        current_.reset();
    }

    std::vector<SSTableFilePtr> files_;
    size_t index_ = 0;
    std::unique_ptr<FileSource> current_;
};

}  // namespace

SSTableFile::~SSTableFile() {
    // The last owner removes the file. A compaction marks its inputs obsolete
    // while reads may still be inside them; unlinking there would turn a read
    // that was about to open one into a spurious miss.
    if (obsolete.load()) {
        std::error_code ec;
        fs::remove(reader.path(), ec);
    }
}

NexusDB::NexusDB(const std::string& directory, size_t memtable_limit) {
    options_.memtable_limit = memtable_limit;
    open(directory);
}

NexusDB::NexusDB(const std::string& directory, Options options) : options_(options) { open(directory); }

void NexusDB::open(const std::string& directory) {
    db_dir_ = directory;
    fs::create_directories(db_dir_);
    dir_lock_ = std::make_unique<DirLock>(db_dir_);
    active_ = std::make_unique<MemTable>();
    levels_.resize(static_cast<size_t>(std::max(2, options_.max_levels)));
    compact_cursor_.resize(levels_.size());

    load_manifest();

    // Everything written since the last flush is in a log and nowhere else, so
    // this is what makes a crash lose nothing that reached one.
    replayed_records_ = replay_wals();
    wal_ = std::make_unique<WriteAheadLog>(wal_path(wal_seq_), options_.sync_writes);

    if (replayed_records_ > 0) {
        std::cout << "[NexusDB] Replayed " << replayed_records_ << " WAL record(s)\n";
    }

    if (options_.background) worker_ = std::thread(&NexusDB::background_loop, this);
}

NexusDB::~NexusDB() {
    {
        std::unique_lock<std::shared_mutex> lock(mu_);
        shutdown_ = true;
    }
    work_cv_.notify_all();
    idle_cv_.notify_all();
    if (worker_.joinable()) worker_.join();

    std::unique_lock<std::shared_mutex> lock(mu_);
    // Whatever the worker did not reach. A clean close leaves nothing that only
    // a log holds, which is what the reopen tests rely on.
    if (immutable_) flush_immutable_locked(lock);
    // If that flush failed, the logs still hold both memtables and the next open
    // replays them. Flushing the newer one now would delete the older one's log.
    if (!immutable_ && active_->byte_size() > 0) {
        immutable_ = std::move(active_);
        active_ = std::make_unique<MemTable>();
        immutable_wal_seq_ = wal_seq_;
        wal_.reset();  // the flush deletes this log once its records are in a file
        flush_immutable_locked(lock);
    }
}

// ---------------------------------------------------------------- recovery

void NexusDB::load_manifest() {
    const std::string path = db_dir_ + "/MANIFEST";
    std::vector<std::pair<int, uint64_t>> listed;  // level, seq

    if (fs::exists(path)) {
        // A manifest that exists but cannot be trusted stops the open. Carrying
        // on would mean guessing which files belong to the tree, and the guess
        // this engine used to make was that none did: every SSTable was then
        // taken for the leftovers of an unfinished write and deleted.
        const auto refuse = [&](const char* why) {
            return Corruption(path + " " + why + "; refusing to open rather than guess which files are live");
        };

        const std::string bytes = read_file(path);
        const size_t head = sizeof(MANIFEST_MAGIC) + 1;
        if (bytes.size() < head || std::memcmp(bytes.data(), MANIFEST_MAGIC, sizeof(MANIFEST_MAGIC)) != 0) {
            throw refuse("is not a manifest");
        }
        const uint8_t version = static_cast<uint8_t>(bytes[sizeof(MANIFEST_MAGIC)]);
        if (version != 1 && version != MANIFEST_VERSION) throw refuse("is from a version this build cannot read");

        size_t body_end = bytes.size();
        if (version >= 2) {
            if (bytes.size() < head + 4) throw refuse("is truncated");
            body_end -= 4;
            ByteReader tail(bytes.data() + body_end, 4);
            uint32_t crc = 0;
            tail.u32(crc);
            if (crc != crc32c(bytes.data(), body_end)) throw refuse("fails its checksum");
        }

        ByteReader in(bytes.data() + head, body_end - head);
        uint32_t count = 0;
        if (!in.u64(next_seq_) || !in.u32(count)) throw refuse("is truncated");
        for (uint32_t i = 0; i < count; i++) {
            uint32_t level;
            uint64_t seq;
            if (!in.u32(level) || !in.u64(seq)) throw refuse("is truncated");
            listed.emplace_back(static_cast<int>(level), seq);
        }
    }

    std::vector<uint64_t> adopted;
    for (const auto& [level, seq] : listed) {
        SSTableReader reader(sst_path(seq));
        if (!reader.ok()) {
            // The file is part of the tree and something is wrong with it.
            // Skipping it would open a database with a hole in it, and older
            // versions of its keys would show through from the levels below.
            throw Corruption("MANIFEST lists " + sst_path(seq) +
                             ", which is missing, damaged, or from a version this build cannot read");
        }
        const int lvl = std::min(level, static_cast<int>(levels_.size()) - 1);
        levels_[lvl].push_back(std::make_shared<SSTableFile>(std::move(reader), lvl, seq));
        adopted.push_back(seq);
        next_seq_ = std::max(next_seq_, seq + 1);
    }

    adopt_orphan_sstables(adopted);

    // Level 0 is searched newest first; every level below it is disjoint and
    // searched by key range.
    std::sort(levels_[0].begin(), levels_[0].end(),
              [](const SSTableFilePtr& a, const SSTableFilePtr& b) { return a->seq < b->seq; });
    for (size_t i = 1; i < levels_.size(); i++) {
        std::sort(levels_[i].begin(), levels_[i].end(), [](const SSTableFilePtr& a, const SSTableFilePtr& b) {
            return a->reader.min_key() < b->reader.min_key();
        });
    }

    size_t total = 0;
    for (const auto& level : levels_) total += level.size();
    if (total > 0) std::cout << "[NexusDB] Recovered " << total << " SSTable(s) from " << db_dir_ << "\n";
}

void NexusDB::adopt_orphan_sstables(const std::vector<uint64_t>& listed) {
    const bool have_manifest = fs::exists(db_dir_ + "/MANIFEST");

    for (const auto& entry : fs::directory_iterator(db_dir_)) {
        if (!entry.is_regular_file()) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind("data_", 0) != 0 || entry.path().extension() != ".sst") continue;

        const std::string digits = name.substr(5, name.size() - 5 - 4);
        if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) continue;
        uint64_t seq;
        try {
            seq = std::stoull(digits);
        } catch (const std::exception&) {
            continue;  // not one of ours; leave it alone
        }
        if (std::find(listed.begin(), listed.end(), seq) != listed.end()) continue;

        if (have_manifest) {
            // A file the manifest does not name is the output of a compaction or
            // flush that did not finish. Nothing refers to it, and its contents
            // are still in the files that do.
            std::cout << "[NexusDB] Removing " << name << ", left by an unfinished write\n";
            std::error_code ec;
            fs::remove(entry.path(), ec);
            continue;
        }

        // No manifest at all: a database from before there was one. Take every
        // file as level 0, oldest first, which is how it was being read.
        SSTableReader reader(entry.path().string());
        if (!reader.ok()) {
            std::cerr << "[NexusDB] Ignoring " << name << ": not an SSTable this build can read\n";
            continue;
        }
        levels_[0].push_back(std::make_shared<SSTableFile>(std::move(reader), 0, seq));
        next_seq_ = std::max(next_seq_, seq + 1);
    }
}

size_t NexusDB::replay_wals() {
    // A log written before logs were numbered.
    const std::string legacy = db_dir_ + "/active.wal";
    if (fs::exists(legacy) && !fs::exists(wal_path(0))) {
        std::error_code ec;
        fs::rename(legacy, wal_path(0), ec);
    }

    std::vector<uint64_t> seqs;
    for (const auto& entry : fs::directory_iterator(db_dir_)) {
        if (!entry.is_regular_file()) continue;
        const std::string name = entry.path().filename().string();
        if (name.rfind("wal_", 0) != 0 || entry.path().extension() != ".log") continue;
        const std::string digits = name.substr(4, name.size() - 4 - 4);
        if (digits.empty() || digits.find_first_not_of("0123456789") != std::string::npos) continue;
        seqs.push_back(std::stoull(digits));
    }

    // Oldest first: a later log holds the newer version of any key both mention.
    std::sort(seqs.begin(), seqs.end());

    size_t records = 0;
    for (uint64_t seq : seqs) {
        const std::string path = wal_path(seq);
        const std::string bytes = read_file(path);

        size_t good_end = 0;
        const auto apply = [&](const Record& r) {
            active_->put(r.key, r.value, r.tombstone);
            records++;
        };

        const bool framed = bytes.size() >= wal::HEADER_BYTES &&
                            std::memcmp(bytes.data(), wal::MAGIC, sizeof(wal::MAGIC)) == 0 &&
                            static_cast<uint8_t>(bytes[sizeof(wal::MAGIC)]) >= wal::OLDEST_VERSION &&
                            static_cast<uint8_t>(bytes[sizeof(wal::MAGIC)]) <= wal::VERSION;
        if (framed) {
            ByteReader in(bytes.data() + wal::HEADER_BYTES, bytes.size() - wal::HEADER_BYTES);
            good_end = wal::HEADER_BYTES;
            for (;;) {
                uint32_t crc, len;
                std::string_view payload;
                if (!in.u32(crc) || !in.u32(len) || !in.raw(len, payload)) break;
                // Replay stops at the first record that is not what was written,
                // whether the crash cut it short or the disk changed it. Nothing
                // after it can be trusted to be in order, so nothing after it is
                // applied.
                if (crc32c(payload.data(), payload.size()) != crc) break;
                // Parse the whole batch before applying any of it.
                ByteReader body(payload.data(), payload.size());
                std::vector<Record> batch;
                Record r;
                while (body.left() > 0 && read_record(body, r)) batch.push_back(r);
                if (batch.empty() || body.left() != 0) break;
                for (const Record& one : batch) apply(one);
                good_end = bytes.size() - in.left();
            }
        } else {
            // A log from before records were framed: no header, no checksums.
            ByteReader in(bytes);
            for (;;) {
                Record r;
                if (!read_record(in, r)) break;
                apply(r);
                good_end = bytes.size() - in.left();
            }
        }

        // A crash during an append leaves a partial record. Cut it off, so the
        // log on disk is exactly the records that were replayed.
        if (good_end < bytes.size()) {
            // Only the newest log can end that way: a log is synced whole before
            // the next one is started. In an older one it is damage, and replaying
            // the logs after it would leave a hole in the middle of the history.
            if (seq != seqs.back()) {
                throw Corruption(path + " is damaged and newer logs follow it; refusing to open with a hole in the history");
            }
            std::cout << "[NexusDB] Dropping " << (bytes.size() - good_end) << " byte(s) from the end of "
                      << fs::path(path).filename().string() << " that are not whole, checksummed records\n";
            fs::resize_file(path, static_cast<std::uintmax_t>(good_end));
        }
        // The process that wrote this may have died before syncing it. A synced
        // write made from here on promises everything before it, this included.
        if (!sync_file(path)) throw std::runtime_error("cannot sync " + path);
        wal_seq_ = std::max(wal_seq_, seq + 1);
    }

    // The replayed records are held only by these logs and the memtable, so they
    // stay until the flush that writes them into a file.
    return records;
}

bool NexusDB::write_manifest_locked() {
    const std::string path = db_dir_ + "/MANIFEST";
    const std::string tmp = path + ".tmp";
    std::string bytes(MANIFEST_MAGIC, sizeof(MANIFEST_MAGIC));
    append_u8(bytes, MANIFEST_VERSION);
    append_u64(bytes, next_seq_);

    uint32_t count = 0;
    for (const auto& level : levels_) count += static_cast<uint32_t>(level.size());
    append_u32(bytes, count);

    for (size_t level = 0; level < levels_.size(); level++) {
        for (const auto& file : levels_[level]) {
            append_u32(bytes, static_cast<uint32_t>(level));
            append_u64(bytes, file->seq);
        }
    }
    append_u32(bytes, crc32c(bytes));

    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out) {
            std::cerr << "[NexusDB] Cannot write " << tmp << "\n";
            return false;
        }
    }

    // The order is what makes this safe across a power cut: the new copy is on
    // the device before the rename puts it in place, and the rename is on the
    // device before anything acts on it. A rename of a file that was never
    // synced is how a manifest comes back zero bytes long.
    if (!sync_file(tmp)) {
        std::cerr << "[NexusDB] Cannot sync " << tmp << "\n";
        return false;
    }
    std::error_code ec;
    fs::rename(tmp, path, ec);
    if (ec) {
        std::cerr << "[NexusDB] Cannot install " << path << ": " << ec.message() << "\n";
        return false;
    }
    sync_parent_dir(path);
    return true;
}

std::string NexusDB::wal_path(uint64_t seq) const {
    return db_dir_ + "/wal_" + std::to_string(seq) + ".log";
}

std::string NexusDB::sst_path(uint64_t seq) const {
    return db_dir_ + "/data_" + std::to_string(seq) + ".sst";
}

// ------------------------------------------------------------- write path

void NexusDB::put(const std::string& key, const std::string& value) { write(key, value, false); }

void NexusDB::remove(const std::string& key) {
    // A deletion is an ordinary write carrying the tombstone flag. The key may
    // live in a file this write cannot afford to rewrite, so the delete travels
    // the same path as a value and wins by being newer.
    write(key, "", true);
}

void NexusDB::write(const std::string& key, const std::string& value, bool tombstone) {
    std::unique_lock<std::shared_mutex> lock(mu_);

    wal_->append(key, value, tombstone);
    active_->put(key, value, tombstone);

    if (active_->byte_size() >= options_.memtable_limit) rotate_memtable_locked(lock);
}

void NexusDB::write_batch(const std::vector<Record>& batch, bool sync) {
    if (batch.empty() && !sync) return;
    std::unique_lock<std::shared_mutex> lock(mu_);

    // A synced write promises that everything before it is down too. Some of that
    // may be in the previous log, waiting on a flush that has not finished.
    if (sync && immutable_wal_) immutable_wal_->sync();

    if (batch.empty()) {
        wal_->sync();
        return;
    }
    wal_->append_batch(batch, sync);
    for (const Record& r : batch) active_->put(r.key, r.value, r.tombstone);

    if (active_->byte_size() >= options_.memtable_limit) rotate_memtable_locked(lock);
}

void NexusDB::rotate_memtable_locked(std::unique_lock<std::shared_mutex>& lock) {
    if (options_.background) {
        // One memtable may be waiting to be flushed. A second would mean writes
        // are outrunning the flusher, so the writer waits here rather than
        // letting memory grow without a bound.
        idle_cv_.wait(lock, [&] { return immutable_ == nullptr || shutdown_; });
        if (shutdown_) return;
    } else if (immutable_) {
        // An earlier flush failed. Until it goes through, this memtable keeps
        // growing: replacing the waiting one would drop records from every read.
        flush_immutable_locked(lock);
        if (immutable_) return;
    }

    // Writes from here on go to a new log, so the old one can be deleted whole
    // once its records are in a file. The old one is synced first. The kernel
    // writes files back in any order, so a power cut could otherwise keep writes
    // in the new log and lose older ones from the end of this one.
    //
    // Both steps can fail, so they come before anything is moved: a database that
    // could not rotate is left as it was, and the next write tries again.
    wal_->sync();
    auto next_memtable = std::make_unique<MemTable>();
    auto next_wal = std::make_unique<WriteAheadLog>(wal_path(wal_seq_ + 1), options_.sync_writes);

    immutable_ = std::exchange(active_, std::move(next_memtable));
    immutable_wal_ = std::exchange(wal_, std::move(next_wal));
    immutable_wal_seq_ = wal_seq_;
    wal_seq_++;

    if (options_.background) {
        work_cv_.notify_all();
        return;
    }

    flush_immutable_locked(lock);
    while (compaction_needed_locked() && compact_once_locked(lock)) {
    }
}

// -------------------------------------------------------------- read path

std::optional<std::string> NexusDB::get(const std::string& key) { return get_traced(key).value; }

NexusDB::ReadTrace NexusDB::get_traced(const std::string& key) {
    ReadTrace trace;
    std::vector<SSTableFilePtr> files;
    {
        // The lock is held for the memtable lookup and for taking a reference to
        // the files to search, and released before any of them is opened. A read
        // that has to go to disk therefore blocks neither writers nor each other.
        std::shared_lock<std::shared_mutex> lock(mu_);
        if (read_memtables_locked(key, trace)) return trace;
        files = search_order_locked(key);
    }

    // Holding a reference is what makes this safe: a compaction may retire any
    // of these files while the search is inside them, and the file is removed
    // from disk only once the last reference to it is gone.
    int position = 0;
    for (const auto& file : files) {
        // A file whose key range or Bloom filter rules the key out is never
        // opened, which is what keeps a miss from costing a pass over the tree.
        if (!file->reader.may_hold(key)) {
            trace.sstables_skipped++;
            position++;
            continue;
        }
        trace.sstables_checked++;
        auto record = file->reader.get(key);
        if (record) {
            trace.source = position;
            trace.level = file->level;
            trace.file = fs::path(file->reader.path()).filename().string();
            trace.tombstone = record->tombstone;
            if (!record->tombstone) trace.value = std::move(record->value);
            return trace;
        }
        position++;
    }

    return trace;
}

std::vector<std::pair<std::string, std::string>> NexusDB::scan(const std::string& start, const std::string& end,
                                                               size_t limit) {
    std::vector<std::pair<std::string, std::string>> out;
    if (limit == 0 || (!end.empty() && end <= start)) return out;

    const auto in_range = [&](const SSTableFilePtr& file) {
        if (file->reader.record_count() == 0 || file->reader.max_key() < start) return false;
        return end.empty() || file->reader.min_key() < end;
    };

    // Newest first, which is the order the merge breaks ties in.
    std::vector<std::unique_ptr<RecordSource>> sources;
    std::vector<SSTableFilePtr> level0;
    std::vector<std::vector<SSTableFilePtr>> deeper;
    {
        // Everything the scan will read is pinned under one hold of the lock:
        // the memtables' part of the range is copied out and the files are
        // referenced. That is what makes the result a single moment. A flush
        // that finishes a second later moves records from a memtable into a
        // file, and a scan that looked at the two at different times could see
        // those records twice or not at all.
        std::shared_lock<std::shared_mutex> lock(mu_);
        sources.push_back(std::make_unique<VectorSource>(active_->range(start, end, limit)));
        // The memtable being flushed is not the newest data, so a deletion in
        // the active one can hide its entries and the limit cannot bound it.
        if (immutable_) sources.push_back(std::make_unique<VectorSource>(immutable_->range(start, end, NO_LIMIT)));

        for (auto it = levels_[0].rbegin(); it != levels_[0].rend(); ++it)
            if (in_range(*it)) level0.push_back(*it);
        for (size_t level = 1; level < levels_.size(); level++) {
            std::vector<SSTableFilePtr> files;
            for (const auto& file : levels_[level])
                if (in_range(file)) files.push_back(file);
            if (!files.empty()) deeper.push_back(std::move(files));
        }
    }

    // Opening and seeking is file I/O, so it happens with the lock released.
    for (auto& file : level0) sources.push_back(std::make_unique<FileSource>(std::move(file), &start));
    for (auto& files : deeper) sources.push_back(std::make_unique<LevelSource>(std::move(files), start));

    for (MergeIterator merged(std::move(sources)); merged.valid() && out.size() < limit; merged.next()) {
        const Record& r = merged.record();
        if (!end.empty() && r.key >= end) break;
        // The newest version of this key is a deletion, and the merge has
        // already stepped past the older versions it covers.
        if (r.tombstone) continue;
        out.emplace_back(r.key, r.value);
    }
    return out;
}

bool NexusDB::read_memtables_locked(const std::string& key, ReadTrace& trace) const {
    // The memtables hold the newest version of anything written since the last
    // flush, so a hit there ends the search whether it is a value or a deletion.
    for (const MemTable* table : {active_.get(), immutable_.get()}) {
        if (table == nullptr) continue;
        if (auto entry = table->get(key)) {
            trace.source = -1;
            trace.tombstone = entry->tombstone;
            if (!entry->tombstone) trace.value = std::move(entry->value);
            return true;
        }
    }
    return false;
}

std::vector<SSTableFilePtr> NexusDB::search_order_locked(const std::string& key) const {
    std::vector<SSTableFilePtr> files;

    // Level 0 files overlap, so any of them can hold the key and the newest has
    // to be consulted first.
    files.insert(files.end(), levels_[0].rbegin(), levels_[0].rend());

    // Below that a level is disjoint, so at most one of its files can hold it.
    for (size_t level = 1; level < levels_.size(); level++) {
        const auto& candidates = levels_[level];
        auto it = std::upper_bound(
            candidates.begin(), candidates.end(), key,
            [](const std::string& k, const SSTableFilePtr& f) { return k < f->reader.min_key(); });
        if (it == candidates.begin()) continue;
        --it;
        if (key > (*it)->reader.max_key()) continue;
        files.push_back(*it);
    }

    return files;
}

// --------------------------------------------------------- the background

void NexusDB::background_loop() {
    std::unique_lock<std::shared_mutex> lock(mu_);
    for (;;) {
        worker_idle_ = true;
        idle_cv_.notify_all();
        work_cv_.wait(lock, [&] { return shutdown_ || immutable_ != nullptr || compaction_needed_locked(); });
        if (shutdown_) return;

        worker_idle_ = false;
        if (immutable_) {
            flush_immutable_locked(lock);
            continue;
        }
        if (compaction_needed_locked()) compact_once_locked(lock);
    }
}

void NexusDB::flush_immutable_locked(std::unique_lock<std::shared_mutex>& lock) {
    if (!immutable_ || immutable_->byte_size() == 0) {
        immutable_.reset();
        idle_cv_.notify_all();
        return;
    }

    const std::vector<Record> records = immutable_->entries();
    const uint64_t seq = next_seq_;
    const std::string path = sst_path(seq);

    // The write itself is the slow part and touches nothing shared, so it runs
    // with the lock released: reads and writes carry on against the memtables.
    lock.unlock();
    bool ok = SSTableWriter::write(path, records);
    SSTableReader reader(path);
    ok = ok && reader.ok();
    lock.lock();

    const uint64_t file_bytes = reader.file_bytes();
    if (ok) {
        levels_[0].push_back(std::make_shared<SSTableFile>(std::move(reader), 0, seq));
        next_seq_ = seq + 1;
        ok = write_manifest_locked();
        if (!ok) {
            // A file the manifest does not name is deleted at the next open, so
            // until it is named the log is still the only copy that counts.
            levels_[0].pop_back();
            next_seq_ = seq;
        }
    }

    if (!ok) {
        // The memtable and its log stay exactly as they were. Dropping either
        // would lose records nothing else holds.
        std::cerr << "[NexusDB] Flush to " << path << " failed; keeping the memtable\n";
        std::error_code ec;
        fs::remove(path, ec);
        work_cv_.wait_for(lock, std::chrono::milliseconds(100));
        return;
    }

    immutable_.reset();
    flushed_bytes_ += file_bytes;
    flushes_++;

    // The records are in a file now, so every log up to the one this memtable
    // was filled from has nothing left to protect.
    for (uint64_t s = 0; s <= immutable_wal_seq_; s++) {
        std::error_code ec;
        fs::remove(wal_path(s), ec);
    }
    immutable_wal_.reset();

    std::cout << "[NexusDB] Flushed MemTable to disk: " << path << "\n";
    idle_cv_.notify_all();
}

uint64_t NexusDB::level_budget(int level) const {
    uint64_t budget = options_.base_level_bytes;
    for (int i = 1; i < level; i++) budget *= 10;
    return budget;
}

NexusDB::LevelStats NexusDB::level_stats_locked(int level) const {
    LevelStats stats;
    for (const auto& file : levels_[static_cast<size_t>(level)]) {
        stats.bytes += file->reader.file_bytes();
        stats.records += file->reader.record_count();
        stats.tombstones += file->reader.tombstone_count();
    }
    return stats;
}

int NexusDB::deepest_level_locked() const {
    int deepest = 0;
    for (size_t level = 0; level < levels_.size(); level++)
        if (!levels_[level].empty()) deepest = static_cast<int>(level);
    return deepest;
}

// A level earns a compaction by being over its byte budget, or by being thick
// with deletions. The second rule is what makes a delete give back the space it
// covers: a tombstone only releases anything once it is merged with the value it
// deletes, and the value is always further down.
bool NexusDB::level_wants_compaction_locked(int level) const {
    const LevelStats stats = level_stats_locked(level);
    // Level 0 is measured in files rather than bytes: what makes it expensive is
    // that its files overlap, so a read has to consult every one of them.
    if (level == 0) {
        if (levels_[0].size() >= options_.l0_compaction_trigger) return true;
    } else if (stats.bytes > level_budget(level)) {
        return true;
    }
    // Deletions are only worth chasing downward while the values they cover are
    // still below. At the deepest level there is nothing left to cancel.
    if (level >= deepest_level_locked()) return false;
    return stats.records > 0 && stats.tombstones * 4 > stats.records;
}

bool NexusDB::compaction_needed_locked() const {
    if (!background_error_.empty()) return false;
    for (size_t level = 0; level + 1 < levels_.size(); level++)
        if (level_wants_compaction_locked(static_cast<int>(level))) return true;
    return false;
}

bool NexusDB::compact_once_locked(std::unique_lock<std::shared_mutex>& lock) {
    // Which level is over its budget by the most. Level 0 is counted in files
    // rather than bytes, because what makes it expensive is that a read has to
    // consult every one of them.
    int from = -1;
    if (level_wants_compaction_locked(0)) {
        from = 0;
    } else {
        double worst = 0.0;
        for (size_t level = 1; level + 1 < levels_.size(); level++) {
            if (!level_wants_compaction_locked(static_cast<int>(level))) continue;
            const LevelStats stats = level_stats_locked(static_cast<int>(level));
            const double ratio =
                static_cast<double>(stats.bytes) / static_cast<double>(level_budget(static_cast<int>(level)));
            if (ratio > worst) {
                worst = ratio;
                from = static_cast<int>(level);
            }
        }
    }
    if (from < 0 || from + 1 >= static_cast<int>(levels_.size())) return false;
    const int to = from + 1;

    // Inputs, newest first. All of level 0, since its files overlap each other
    // and a merge of some of them could leave an older version on top of a newer
    // one. One file otherwise, taken from where the last compaction of this
    // level stopped so that the level is swept rather than rewritten at one end.
    std::vector<SSTableFilePtr> inputs;
    if (from == 0) {
        inputs.assign(levels_[0].rbegin(), levels_[0].rend());
    } else {
        const auto& files = levels_[from];
        auto pick = std::find_if(files.begin(), files.end(), [&](const SSTableFilePtr& f) {
            return f->reader.min_key() > compact_cursor_[from];
        });
        inputs.push_back(pick == files.end() ? files.front() : *pick);
    }
    if (inputs.empty()) return false;

    std::string lo = inputs.front()->reader.min_key();
    std::string hi = inputs.front()->reader.max_key();
    for (const auto& file : inputs) {
        lo = std::min(lo, file->reader.min_key());
        hi = std::max(hi, file->reader.max_key());
    }

    std::vector<SSTableFilePtr> overlap;
    for (const auto& file : levels_[to]) {
        if (ranges_overlap(lo, hi, file->reader.min_key(), file->reader.max_key())) overlap.push_back(file);
    }

    // A tombstone may only be dropped once nothing below can still hold an older
    // version of that key, or the delete would uncover it.
    bool anything_below = false;
    for (size_t level = to + 1; level < levels_.size(); level++) anything_below |= !levels_[level].empty();
    const bool drop_tombstones = !anything_below;

    uint64_t seq = next_seq_;
    const uint64_t target_bytes = options_.target_file_bytes;

    // Sources in priority order: the inputs newest first, then the level below,
    // which holds the oldest version of anything they share.
    std::vector<SSTableFilePtr> sources = inputs;
    sources.insert(sources.end(), overlap.begin(), overlap.end());

    lock.unlock();

    std::vector<SSTableFilePtr> outputs;
    std::vector<Record> buffer;
    uint64_t buffer_bytes = 0;
    bool failed = false;
    std::string damage;

    const auto emit = [&](bool force) {
        if (buffer.empty() || (!force && buffer_bytes < target_bytes)) return true;
        const std::string path = sst_path(seq);
        if (!SSTableWriter::write(path, buffer)) {
            std::cerr << "[NexusDB] Compaction output " << path << " failed to write\n";
            return false;
        }
        SSTableReader reader(path);
        if (!reader.ok()) {
            std::cerr << "[NexusDB] Compaction wrote " << path << " but cannot read it back\n";
            return false;
        }
        outputs.push_back(std::make_shared<SSTableFile>(std::move(reader), to, seq));
        seq++;
        buffer.clear();
        buffer_bytes = 0;
        return true;
    };

    // The inputs are streamed: each holds one block in memory, and the output is
    // buffered one file at a time. What a merge needs is therefore a block per
    // input plus one output file, whatever the inputs add up to.
    try {
        std::vector<std::unique_ptr<RecordSource>> runs;
        runs.reserve(sources.size());
        for (const auto& file : sources) runs.push_back(std::make_unique<FileSource>(file));

        // The first source holding a key is the newest, and every older copy of
        // it is dropped: that is what reclaims the space an overwrite costs.
        for (MergeIterator merged(std::move(runs)); merged.valid(); merged.next()) {
            const Record& newest = merged.record();
            if (newest.tombstone && drop_tombstones) continue;
            buffer_bytes += newest.key.size() + newest.value.size() + 9;
            buffer.push_back(newest);
            if (!emit(false)) {
                failed = true;
                break;
            }
        }
        if (!failed && !emit(true)) failed = true;
    } catch (const Corruption& e) {
        damage = e.what();
        failed = true;
    }

    lock.lock();

    if (!failed) {
        auto& upper = levels_[static_cast<size_t>(from)];
        auto& lower = levels_[static_cast<size_t>(to)];
        const auto upper_before = upper;
        const auto lower_before = lower;

        const auto drop = [](std::vector<SSTableFilePtr>& files, const std::vector<SSTableFilePtr>& merged) {
            files.erase(std::remove_if(files.begin(), files.end(),
                                       [&](const SSTableFilePtr& f) {
                                           return std::find(merged.begin(), merged.end(), f) != merged.end();
                                       }),
                        files.end());
        };
        drop(upper, inputs);
        drop(lower, overlap);
        lower.insert(lower.end(), outputs.begin(), outputs.end());
        std::sort(lower.begin(), lower.end(), [](const SSTableFilePtr& a, const SSTableFilePtr& b) {
            return a->reader.min_key() < b->reader.min_key();
        });

        const uint64_t seq_before = std::exchange(next_seq_, seq);
        if (!write_manifest_locked()) {
            upper = upper_before;
            lower = lower_before;
            next_seq_ = seq_before;
            failed = true;
        }
    }

    if (failed) {
        // The tree is exactly as it was, and so is the manifest. The outputs are
        // not in it, so they go: the next open would remove them anyway.
        for (const auto& file : outputs) file->obsolete.store(true);
        if (!damage.empty()) {
            // A merge writes its outputs from what it read and then deletes the
            // inputs. Retrying would fail the same way, and merging what could be
            // read would throw away the rest. So compaction stops here, with
            // every file where it was, and reads and writes carry on.
            background_error_ = damage;
            std::cerr << "[NexusDB] Compaction stopped: " << damage << "\n";
            idle_cv_.notify_all();
            return false;
        }
        work_cv_.wait_for(lock, std::chrono::milliseconds(100));
        return false;
    }

    // Only now does nothing on disk name the inputs, so they can be deleted.
    for (const auto& file : sources) file->obsolete.store(true);
    for (const auto& file : outputs) compacted_bytes_ += file->reader.file_bytes();
    compact_cursor_[static_cast<size_t>(from)] = hi;
    compactions_++;

    std::cout << "[NexusDB] Compacted " << inputs.size() << " file(s) from L" << from << " and "
              << overlap.size() << " from L" << to << " into " << outputs.size() << " file(s)\n";
    return true;
}

void NexusDB::wait_for_background() {
    std::unique_lock<std::shared_mutex> lock(mu_);
    if (!options_.background) return;
    idle_cv_.wait(lock, [&] {
        return shutdown_ || (worker_idle_ && immutable_ == nullptr && !compaction_needed_locked());
    });
}

// ------------------------------------------------------------------ stats

std::string NexusDB::background_error() {
    std::shared_lock<std::shared_mutex> lock(mu_);
    return background_error_;
}

size_t NexusDB::sstable_count() {
    std::shared_lock<std::shared_mutex> lock(mu_);
    size_t total = 0;
    for (const auto& level : levels_) total += level.size();
    return total;
}

size_t NexusDB::memtable_bytes() {
    std::shared_lock<std::shared_mutex> lock(mu_);
    return active_->byte_size() + (immutable_ ? immutable_->byte_size() : 0);
}

int NexusDB::level_count() {
    std::shared_lock<std::shared_mutex> lock(mu_);
    int highest = 0;
    for (size_t level = 0; level < levels_.size(); level++)
        if (!levels_[level].empty()) highest = static_cast<int>(level);
    return highest + 1;
}

size_t NexusDB::files_in_level(int level) {
    std::shared_lock<std::shared_mutex> lock(mu_);
    if (level < 0 || level >= static_cast<int>(levels_.size())) return 0;
    return levels_[static_cast<size_t>(level)].size();
}

std::vector<NexusDB::FileInfo> NexusDB::files() {
    std::shared_lock<std::shared_mutex> lock(mu_);
    std::vector<FileInfo> out;
    for (size_t level = 0; level < levels_.size(); level++) {
        for (const auto& file : levels_[level]) {
            out.push_back(FileInfo{fs::path(file->reader.path()).filename().string(), static_cast<int>(level),
                                   file->reader.file_bytes(), file->reader.record_count(),
                                   file->reader.tombstone_count(), file->reader.min_key(), file->reader.max_key()});
        }
    }
    return out;
}

uint64_t NexusDB::bytes_in_level(int level) {
    std::shared_lock<std::shared_mutex> lock(mu_);
    if (level < 0 || level >= static_cast<int>(levels_.size())) return 0;
    uint64_t bytes = 0;
    for (const auto& file : levels_[static_cast<size_t>(level)]) bytes += file->reader.file_bytes();
    return bytes;
}
