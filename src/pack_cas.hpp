#ifndef NIX_TARMAC_PACK_CAS_HPP
#define NIX_TARMAC_PACK_CAS_HPP

#include <cstdint>
#include <functional>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

auto blake3_hash(std::string_view data) -> std::string;

struct CorruptError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// The path no longer names the directory this PackCas opened: a reset
// replaced the cache. The handle still reads and writes the removed cache,
// where no later process finds what it writes.
struct ReplacedError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// LMDB index (BLAKE3 -> offset/length) plus an append-only packfile read
// through a shared mmap: lock-free reads from any process, writes batch
// under an flock. Blobs are LZ4-compressed when that shrinks them; hashes
// are over the raw content. compact() rewrites the pack as a new generation;
// readers remap, old mappings stay mapped until close.
class PackCas {
public:
  static auto open(const std::string &dir) -> std::unique_ptr<PackCas>;
  // throws ReplacedError unless dir still names the directory this PackCas
  // opened
  void check_live() const;
  ~PackCas();

  PackCas(const PackCas &) = delete;
  PackCas(PackCas &&) = delete;
  auto operator=(const PackCas &) -> PackCas & = delete;
  auto operator=(PackCas &&) -> PackCas & = delete;

  [[nodiscard]] auto put(std::string_view data) -> std::string;
  // put() commits a batch that has grown large and frees the writer lock.
  // hook(hash) runs before that commit and in its transaction, with the
  // blob just put, so the caller can root what the batch holds so far.
  void on_size_commit(std::function<void(std::string_view)> hook);
  [[nodiscard]] auto get(std::string_view hash, std::string &out) -> bool;
  // out points into the mmap (raw blobs) or into scratch (compressed)
  [[nodiscard]] auto get_view(std::string_view hash, std::string &scratch,
                              std::string_view &out) -> bool;
  [[nodiscard]] auto size(std::string_view hash, uint64_t &out) -> bool;
  [[nodiscard]] auto has(std::string_view hash) -> bool;
  void sync();
  // sync(), except: on a system with a boot identity it waits for no disk,
  // and the next open after an unclean shutdown empties the cache; without
  // one it does not force the index's meta page to disk, so a system crash
  // may undo the batch but cannot tear it
  void commit();
  // drops the batch this thread has open, if any: its blobs, its records
  // and the writer lock. For a write that failed part way.
  void abort() noexcept;
  // whether this thread has a batch open
  [[nodiscard]] auto in_batch() const -> bool;
  // the open batch is left open by a pack flush that fails, for a later
  // sync() to commit, unless the failure marks the cache
  void keep_batch();
  // marks the cache: the next open() of its directory resets it and says
  // the last call's `why`. Returns 0, or the errno of a call that failed,
  // which it also writes to the system log: the mark's creation, after
  // which there is no mark, its write or one of its two flushes. Where the
  // boot marker stands it becomes the mark, and only the reason can fail
  [[nodiscard]] auto poison(std::string_view why) noexcept -> int;

  auto pack_size() -> uint64_t;
  // rewrites the pack with the blobs `live` accepts. mark, if given, runs
  // first, under the writer lock that a batch holds from its first write
  // to its commit: a keep-set it decides covers every root committed
  // before the sweep. It returns false to leave the pack as it is.
  void compact(const std::function<bool(std::string_view)> &live,
               const std::function<bool()> &mark = {});

  // separate dbi; writes join an open batch
  void meta_put(std::string_view key, std::string_view val);
  // one write txn for all records: outside a batch, each txn is a flush
  void
  meta_put(const std::vector<std::pair<std::string, std::string>> &records);
  [[nodiscard]] auto meta_get(std::string_view key, std::string &out) -> bool;
  void meta_del(std::string_view key);
  void meta_del(const std::vector<std::string> &keys);
  void meta_scan(
      std::string_view prefix,
      const std::function<bool(std::string_view, std::string_view)> &callback);

private:
  struct Impl;
  // fills impl; after a failure impl holds what the attempt had opened
  static void open_once(const std::string &dir, Impl *impl);
  explicit PackCas(std::unique_ptr<Impl> impl);
  std::unique_ptr<Impl> impl_;
};

// Made while this thread has no batch open: drops the batch the thread
// has open when the scope is left, so a write that failed part way does
// not keep the writer until this process commits again or exits. Made
// while it has one: that batch is the caller's, the guard drops nothing
// when the scope is left, and a failed pack flush leaves that batch open
// unless it marks the cache.
class BatchGuard {
public:
  explicit BatchGuard(PackCas &cas) : cas_(cas.in_batch() ? nullptr : &cas) {
    if (cas_ == nullptr) {
      cas.keep_batch();
    }
  }
  ~BatchGuard() {
    if (cas_ != nullptr) {
      cas_->abort();
    }
  }
  BatchGuard(const BatchGuard &) = delete;
  BatchGuard(BatchGuard &&) = delete;
  auto operator=(const BatchGuard &) -> BatchGuard & = delete;
  auto operator=(BatchGuard &&) -> BatchGuard & = delete;

private:
  PackCas *cas_;
};

#endif
