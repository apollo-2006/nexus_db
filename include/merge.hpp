#pragma once
#include <memory>
#include <string>
#include <vector>

#include "record.hpp"

// One sorted run of records: a memtable, a file, or a whole level.
struct RecordSource {
    virtual ~RecordSource() = default;
    virtual bool valid() const = 0;
    virtual const Record& head() const = 0;
    virtual void next() = 0;
};

// Records already in memory, which is what a memtable hands a scan.
class VectorSource : public RecordSource {
public:
    explicit VectorSource(std::vector<Record> records) : records_(std::move(records)) {}
    bool valid() const override { return pos_ < records_.size(); }
    const Record& head() const override { return records_[pos_]; }
    void next() override { pos_++; }

private:
    std::vector<Record> records_;
    size_t pos_ = 0;
};

// Several sorted runs read as one, with one version of each key.
//
// The sources are given newest first. When more than one holds a key, the
// earliest source wins and the others are stepped past it, which is the same
// rule a point read follows by stopping at the first file that answers. A scan
// and a compaction are both this loop: the scan drops the tombstones it meets,
// the compaction writes what comes out into new files.
//
// Only the head of each source is in memory at a time, so merging files costs a
// block per file however large the files are.
class MergeIterator {
public:
    explicit MergeIterator(std::vector<std::unique_ptr<RecordSource>> sources) : sources_(std::move(sources)) {
        pick();
    }

    bool valid() const { return winner_ < sources_.size(); }
    const Record& record() const { return sources_[winner_]->head(); }

    void next() {
        // Copied, because stepping the winner invalidates the record it held.
        const std::string key = record().key;
        for (auto& source : sources_) {
            if (source->valid() && source->head().key == key) source->next();
        }
        pick();
    }

private:
    // A linear pass rather than a heap: there is one source per level plus one
    // per level 0 file and memtable, around a dozen at most.
    void pick() {
        winner_ = sources_.size();
        for (size_t i = 0; i < sources_.size(); i++) {
            if (!sources_[i]->valid()) continue;
            // Strictly less, so a tie stays with the earlier, newer source.
            if (winner_ == sources_.size() || sources_[i]->head().key < sources_[winner_]->head().key) winner_ = i;
        }
    }

    std::vector<std::unique_ptr<RecordSource>> sources_;
    size_t winner_ = 0;
};
