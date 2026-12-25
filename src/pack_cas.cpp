#include "pack_cas.hpp"

#include <blake3.h>
#include <dirent.h>
#include <fcntl.h>
#include <lmdb.h>
#include <lz4.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <syslog.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

auto blake3_hash(std::string_view data) -> std::string {
  blake3_hasher hasher;
  blake3_hasher_init(&hasher);
  blake3_hasher_update(&hasher, data.data(), data.size());
  std::array<uint8_t, BLAKE3_OUT_LEN> digest{};
  blake3_hasher_finalize(&hasher, digest.data(), digest.size());
  return {digest.begin(), digest.end()};
}

namespace {

auto data_sync(int fd) -> int {
#ifdef __APPLE__
  return fcntl(fd, F_BARRIERFSYNC);
#else
  return fdatasync(fd);
#endif
}

constexpr size_t kMapSize = 1UL << 40;
constexpr size_t kIndexMapSize = 32UL << 30;
constexpr uint64_t kAutoSyncBytes = 256UL << 20;
constexpr size_t kCompactChunk = 4UL << 20;
constexpr size_t kHashLen = 32;
constexpr unsigned kNumDbs = 2;
constexpr mode_t kFileMode = 0644;
constexpr mode_t kDirMode = 0755;
constexpr auto kLockTimeout = std::chrono::minutes(10);
constexpr auto kLockPoll = std::chrono::milliseconds(50);
// a compaction can retire a generation between index lookup and mapping
constexpr int kMaxGenerationRetries = 8;
constexpr size_t kMinCompressSize = 64;
// the most of a poison's reason a reset reads and reports; not measured
constexpr size_t kPoisonReasonMax = 4096;
constexpr std::string_view kPackPrefix = "pack.";
// mismatch wipes the cache; bump when IndexEntry or the pack encoding changes
constexpr std::string_view kFormat = "2";
// names the boot of the commits made without a sync
constexpr const char *kMarker = "unsynced";
// the marker until its name is on disk: no commit relies on it yet
constexpr const char *kNewMarker = "unsynced.new";

[[noreturn]] void sys_err(const std::string &what) {
  throw std::system_error(errno, std::generic_category(), what);
}

void mdb_check(int res, const char *what) {
  // lmdb.h: the index is damaged
  if (res == MDB_INVALID || res == MDB_CORRUPTED || res == MDB_PAGE_NOTFOUND) {
    throw CorruptError(std::string(what) + ": " + mdb_strerror(res));
  }
  // lmdb.h: "the version of the LMDB library doesn't match the version that
  // created the database environment"; the index itself may be sound
  if (res == MDB_VERSION_MISMATCH) {
    throw std::runtime_error(
        std::string(what) + ": " + mdb_strerror(res) +
        " (the cache index was written by another LMDB build: use that "
        "build, or remove the cache directory to start a new cache)");
  }
  if (res != MDB_SUCCESS) {
    throw std::runtime_error(std::string(what) + ": " + mdb_strerror(res));
  }
}

// A process killed inside a read txn leaves its reader slot, and LMDB
// reuses no page freed after that reader's snapshot, so the index grows
// until MDB_MAP_FULL. Each write txn first clears dead readers' slots.
void begin_write(MDB_env *env, MDB_txn **txn) {
  mdb_check(mdb_reader_check(env, nullptr), "reader_check");
  mdb_check(mdb_txn_begin(env, nullptr, 0, txn), "txn_begin");
}

struct IndexEntry {
  uint64_t off;
  uint64_t len;
  uint64_t raw_len; // == len means stored raw

  [[nodiscard]] auto compressed() const -> bool { return raw_len != len; }
};
static_assert(sizeof(IndexEntry) == 3 * sizeof(uint64_t));

auto decode_entry(const MDB_val &val) -> IndexEntry {
  if (val.mv_size != sizeof(IndexEntry)) {
    throw CorruptError("corrupt index entry");
  }
  IndexEntry entry{};
  memcpy(&entry, val.mv_data, sizeof(entry));
  if (entry.off + entry.len < entry.off) {
    throw CorruptError("pack index out of bounds");
  }
  return entry;
}

void decompress(std::string_view stored, uint64_t raw_len, std::string &out) {
  if (raw_len > static_cast<uint64_t>(LZ4_MAX_INPUT_SIZE) ||
      stored.size() > static_cast<size_t>(INT32_MAX)) {
    throw CorruptError("corrupt index entry: blob too large");
  }
  out.resize(raw_len);
  const int produced = LZ4_decompress_safe(stored.data(), out.data(),
                                           static_cast<int>(stored.size()),
                                           static_cast<int>(raw_len));
  if (produced < 0 || std::cmp_not_equal(produced, raw_len)) {
    throw CorruptError("corrupt compressed blob");
  }
}

// aborts the txn unless it is the caller-owned write txn
class ReadTxn {
public:
  ReadTxn(MDB_env *env, MDB_txn *wtxn) : owned_(wtxn == nullptr), txn_(wtxn) {
    if (owned_) {
      mdb_check(mdb_txn_begin(env, nullptr, MDB_RDONLY, &txn_), "txn_begin");
    }
  }
  ~ReadTxn() {
    if (owned_) {
      mdb_txn_abort(txn_);
    }
  }
  ReadTxn(const ReadTxn &) = delete;
  ReadTxn(ReadTxn &&) = delete;
  auto operator=(const ReadTxn &) -> ReadTxn & = delete;
  auto operator=(ReadTxn &&) -> ReadTxn & = delete;
  [[nodiscard]] auto get() const -> MDB_txn * { return txn_; }

private:
  bool owned_;
  MDB_txn *txn_;
};

// commits or aborts an owned write txn; joins an open batch txn instead
class WriteTxn {
public:
  WriteTxn(MDB_env *env, MDB_txn *wtxn)
      : env_(env), owned_(wtxn == nullptr), txn_(wtxn) {
    if (owned_) {
      begin_write(env, &txn_);
    }
  }
  ~WriteTxn() {
    if (owned_ && txn_ != nullptr) {
      mdb_txn_abort(txn_);
    }
  }
  WriteTxn(const WriteTxn &) = delete;
  WriteTxn(WriteTxn &&) = delete;
  auto operator=(const WriteTxn &) -> WriteTxn & = delete;
  auto operator=(WriteTxn &&) -> WriteTxn & = delete;
  [[nodiscard]] auto get() const -> MDB_txn * { return txn_; }
  // LMDB's result: a caller checks it with Impl::check_flush
  [[nodiscard]] auto commit() -> int {
    if (owned_) {
      // synced, whatever a batch's commit set before
      mdb_check(mdb_env_set_flags(env_, MDB_NOSYNC, 0), "env_set_flags");
      MDB_txn *txn = txn_;
      txn_ = nullptr;
      return mdb_txn_commit(txn);
    }
    return MDB_SUCCESS;
  }

private:
  MDB_env *env_;
  bool owned_;
  MDB_txn *txn_;
};

} // namespace

namespace pack_cas_detail {

struct Mapping {
  char *base = static_cast<char *>(MAP_FAILED);
  int pack_fd = -1;
  uint64_t gen = 0;
  std::atomic<uint64_t> size{0};

  Mapping() = default;
  Mapping(const Mapping &) = delete;
  Mapping(Mapping &&) = delete;
  auto operator=(const Mapping &) -> Mapping & = delete;
  auto operator=(Mapping &&) -> Mapping & = delete;
  ~Mapping() {
    if (base != MAP_FAILED) {
      munmap(base, kMapSize);
    }
    if (pack_fd >= 0) {
      close(pack_fd);
    }
  }

  // bytes known to be committed; refreshes from the file once if needed
  auto view(uint64_t off, uint64_t len) -> std::string_view {
    if (off + len > kMapSize) {
      throw CorruptError("pack index out of bounds");
    }
    uint64_t known = size;
    if (off + len > known) {
      struct stat info{};
      if (fstat(pack_fd, &info) < 0) {
        sys_err("fstat pack");
      }
      known = static_cast<uint64_t>(info.st_size);
      size = known;
      if (off + len > known) {
        throw CorruptError("pack index out of bounds");
      }
    }
    return std::string_view(base, known).substr(off, len);
  }

  [[nodiscard]] auto file_size() const -> uint64_t {
    struct stat info{};
    if (fstat(pack_fd, &info) < 0) {
      sys_err("fstat pack");
    }
    return static_cast<uint64_t>(info.st_size);
  }
};

} // namespace pack_cas_detail

namespace {

using pack_cas_detail::Mapping;

void write_all(int out_fd, std::string_view data) {
  while (!data.empty()) {
    const ssize_t written = write(out_fd, data.data(), data.size());
    if (written < 0) {
      sys_err("write pack");
    }
    data.remove_prefix(static_cast<size_t>(written));
  }
}

void pwrite_all(int out_fd, std::string_view data, uint64_t off) {
  while (!data.empty()) {
    const ssize_t written =
        pwrite(out_fd, data.data(), data.size(), static_cast<off_t>(off));
    if (written < 0) {
      sys_err("pwrite pack");
    }
    data.remove_prefix(static_cast<size_t>(written));
    off += static_cast<uint64_t>(written);
  }
}

void pread_all(int in_fd, std::span<char> dst, uint64_t off) {
  while (!dst.empty()) {
    const ssize_t got =
        pread(in_fd, dst.data(), dst.size(), static_cast<off_t>(off));
    if (got < 0) {
      sys_err("pread pack");
    }
    if (got == 0) {
      throw CorruptError("pack truncated");
    }
    dst = dst.subspan(static_cast<size_t>(got));
    off += static_cast<uint64_t>(got);
  }
}

// LMDB takes non-const pointers even for reads
auto to_val(std::string_view str) -> MDB_val {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast)
  return {str.size(), const_cast<char *>(str.data())};
}

auto to_view(const MDB_val &val) -> std::string_view {
  return {static_cast<const char *>(val.mv_data), val.mv_size};
}

auto open_file(const std::string &path, int flags) -> int {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): open(2) is variadic
  return ::open(path.c_str(), flags, kFileMode);
}

auto open_at(int dir_fd, const std::string &name, int flags) -> int {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): openat(2) is variadic
  return ::openat(dir_fd, name.c_str(), flags, kFileMode);
}

// a small file's first line; closes fd
auto read_line(int fd) -> std::string {
  std::array<char, 64> buf{};
  const ssize_t got = read(fd, buf.data(), buf.size());
  close(fd);
  const std::string line(buf.data(), got > 0 ? static_cast<size_t>(got) : 0);
  return line.substr(0, line.find('\n'));
}

// names this boot of the system; empty where the kernel names none
auto boot_id() -> std::string {
  const int fd =
      open_file("/proc/sys/kernel/random/boot_id", O_RDONLY | O_CLOEXEC);
  return fd < 0 ? "" : read_line(fd);
}

// whether path still names the directory that dir_fd has open
auto names_dir(const std::string &path, int dir_fd) -> bool {
  struct stat named {};
  if (stat(path.c_str(), &named) != 0) {
    return false;
  }
  const auto is_named = [&named](int fd) {
    struct stat held {};
    return fstat(fd, &held) == 0 && held.st_dev == named.st_dev &&
           held.st_ino == named.st_ino;
  };
  if (is_named(dir_fd)) {
    return true;
  }
  // A difference is believed only if a descriptor of what the path names
  // now shows none. Where a descriptor and its path never agree, every
  // attempt would look replaced and open() would go round for ever.
  const int now = open_file(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  const bool believed = now >= 0 && is_named(now);
  if (now >= 0) {
    close(now);
  }
  return !believed;
}

// Removes a cache that was renamed to aside, the index first and from the
// disk: a power cut that undoes the rename must not leave it without its marks.
void remove_aside(const std::string &aside) {
  std::error_code err;
  std::filesystem::remove_all(aside + "/index", err);
  const int fd = open_file(aside, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  const bool gone = !err && fd >= 0 && fsync(fd) == 0;
  if (fd >= 0) {
    close(fd);
  }
  if (gone) {
    std::filesystem::remove_all(aside, err);
  }
}

} // namespace

struct PackCas::Impl {
  std::string dir;
  // The directory open() opened; the packs are named
  // through it. After a reset dir names another cache, whose writers this
  // handle's flock does not exclude, while a removed directory has no names
  // left to open or unlink.
  int dir_fd = -1;
  MDB_env *env = nullptr;
  MDB_dbi blobs{};
  MDB_dbi meta{};
  int lock_fd = -1;
  std::string boot = boot_id();
  // the last thing lock_writer() did was fail to get the lock
  mutable bool lock_denied = false;

  std::mutex map_mu;
  std::shared_ptr<Mapping> cur;
  std::vector<std::shared_ptr<Mapping>> retired;

  // writer state, valid while the flock is held. LMDB txns are bound
  // to one thread, so only the opener may join the batch.
  MDB_txn *wtxn = nullptr;
  std::thread::id writer_thread;

  [[nodiscard]] auto batch_txn() const -> MDB_txn * {
    return (wtxn != nullptr && writer_thread == std::this_thread::get_id())
               ? wtxn
               : nullptr;
  }
  uint64_t committed_end = 0; // pack size covered by committed index
  uint64_t end = 0;           // pack size including current batch
  uint64_t batch_bytes = 0;
  bool dir_synced = false; // by this handle, before its first commit
  // the batch was open when an ingest began: it is that caller's, and only a
  // failure that marks the cache ends it
  bool callers_batch = false;
  // a flush that commits rely on failed: this handle takes no further write
  std::atomic<bool> flush_failed{false};

  std::string compress_buf;
  std::function<void(std::string_view)> size_commit_hook;

  Impl() = default;
  Impl(const Impl &) = delete;
  Impl(Impl &&) = delete;
  auto operator=(const Impl &) -> Impl & = delete;
  auto operator=(Impl &&) -> Impl & = delete;
  ~Impl() {
    if (wtxn != nullptr) {
      abort_batch();
    }
    retired.clear();
    cur.reset();
    if (lock_fd >= 0) {
      close(lock_fd);
    }
    if (dir_fd >= 0) {
      close(dir_fd);
    }
    if (env != nullptr) {
      mdb_env_close(env);
    }
  }

  [[nodiscard]] static auto pack_name(uint64_t gen) -> std::string {
    return std::string(kPackPrefix) + std::to_string(gen);
  }

  [[nodiscard]] auto pack_path(uint64_t gen) const -> std::string {
    return dir + "/" + pack_name(gen);
  }

  [[nodiscard]] auto read_gen(MDB_txn *txn) const -> uint64_t {
    MDB_val key = to_val("gen");
    MDB_val val;
    const int res = mdb_get(txn, meta, &key, &val);
    if (res == MDB_NOTFOUND) {
      return 0;
    }
    mdb_check(res, "mdb_get gen");
    uint64_t gen = 0;
    if (val.mv_size != sizeof(gen)) {
      throw CorruptError("corrupt generation record");
    }
    memcpy(&gen, val.mv_data, sizeof(gen));
    return gen;
  }

  void write_gen(MDB_txn *txn, uint64_t gen) const {
    MDB_val key = to_val("gen");
    MDB_val val{sizeof(gen), &gen};
    mdb_check(mdb_put(txn, meta, &key, &val, 0), "mdb_put gen");
  }

  [[nodiscard]] auto map_pack(uint64_t gen, bool create) const
      -> std::shared_ptr<Mapping> {
    auto mapping = std::make_shared<Mapping>();
    mapping->gen = gen;
    const int flags = O_RDWR | O_CLOEXEC | (create ? O_CREAT : 0);
    mapping->pack_fd = open_at(dir_fd, pack_name(gen), flags);
    if (mapping->pack_fd < 0) {
      if (!create && errno == ENOENT) {
        return nullptr;
      }
      sys_err("open " + pack_path(gen));
    }
    mapping->size = mapping->file_size();
    void *base =
        mmap(nullptr, kMapSize, PROT_READ, MAP_SHARED, mapping->pack_fd, 0);
    if (base == MAP_FAILED) {
      sys_err("mmap pack");
    }
    mapping->base = static_cast<char *>(base);
    return mapping;
  }

  // never unmaps: in-flight views into old generations must stay valid
  auto mapping_for(uint64_t gen, bool create) -> std::shared_ptr<Mapping> {
    const std::scoped_lock lock(map_mu);
    if (cur && cur->gen == gen) {
      return cur;
    }
    for (auto &old : retired) {
      if (old->gen == gen) {
        return old;
      }
    }
    auto mapping = map_pack(gen, create);
    if (!mapping) {
      return nullptr;
    }
    if (!cur || gen > cur->gen) {
      if (cur) {
        retired.push_back(cur);
      }
      cur = mapping;
    } else {
      retired.push_back(mapping);
    }
    return mapping;
  }

  // Under the writer lock: the pack that the index names. It is made where the
  // index holds no blob; elsewhere new blobs would get the old ones' places.
  auto live_pack(MDB_txn *txn) -> std::shared_ptr<Mapping> {
    MDB_stat stats;
    mdb_check(mdb_stat(txn, blobs, &stats), "mdb_stat");
    auto mapping = mapping_for(read_gen(txn), stats.ms_entries == 0);
    if (!mapping) {
      throw CorruptError("the pack that the index names is missing");
    }
    return mapping;
  }

  auto current() -> std::shared_ptr<Mapping> {
    const std::scoped_lock lock(map_mu);
    return cur;
  }

  void lock_writer() const {
    (void)lock_writer([] { return false; });
  }

  // false, without the lock, once done() says there is no more need of it.
  // The lock is the writer's, or the one on another descriptor of the handle.
  template <typename Done>
  auto lock_writer(Done done, const int Impl::*fd = &Impl::lock_fd) const
      -> bool {
    for (std::chrono::milliseconds waited{0};; waited += kLockPoll) {
      lock_denied = false;
      if (done()) {
        return false;
      }
      if (flock(this->*fd, LOCK_EX | LOCK_NB) == 0) {
        return true;
      }
      lock_denied = true;
      if (errno != EWOULDBLOCK) {
        sys_err("flock");
      }
      if (waited >= kLockTimeout) {
        throw std::runtime_error("timed out waiting for the pack writer "
                                 "lock; is another process stuck?");
      }
      std::this_thread::sleep_for(kLockPoll);
    }
  }

  void unlock_writer() const { flock(lock_fd, LOCK_UN); }

  void check_live() const {
    if (!names_dir(dir, dir_fd)) {
      throw ReplacedError("the cache at " + dir +
                          " was reset after this process opened it");
    }
  }

  void begin_batch() {
    lock_writer();
    try {
      begin_write(env, &wtxn);
      writer_thread = std::this_thread::get_id();
      auto mapping = live_pack(wtxn);
      end = committed_end = mapping->file_size();
      mapping->size = end;
      batch_bytes = 0;
      callers_batch = false;
    } catch (...) {
      if (wtxn != nullptr) {
        mdb_txn_abort(wtxn);
        wtxn = nullptr;
      }
      unlock_writer();
      check_live();
      throw;
    }
  }

  // fsync(2): a file's own sync need not put its directory entry on disk.
  // Runs before the pack's data_sync, whose barrier on macOS then covers it.
  // Through dir_fd, the directory the packs are opened in: after a reset
  // dir names another cache's directory
  void sync_dir() { check_synced(fsync(dir_fd) == 0, "fsync " + dir); }

  // Linux reports lost pages once: over commits that wait for this flush the
  // next one would succeed and remove their marker.
  void check_synced(bool synced, const std::string &what) {
    if (synced) {
      return;
    }
    const int err = errno;
    if (faccessat(dir_fd, kMarker, F_OK, 0) == 0 || errno != ENOENT) {
      check_flush(err, what.c_str());
    }
    errno = err;
    sys_err(what);
  }

  // Durable: pack and index are on disk at return, with every earlier
  // commit. Not durable, on a system with a boot identity: the commit
  // waits for no disk, after a marker that names the boot. Not durable
  // without one: the pack is on disk, the index's meta page is not.
  // On a failure the flock is released, and the batch is discarded
  // unless its index commit was already done (a failed flush). Only a
  // failed flush before the commit of an ingest's caller's batch ends
  // nothing, unless the handle takes no further write.
  void commit_batch(bool durable) {
    auto mapping = current();
    const bool marking = !durable && !boot.empty();
    try {
      if (marking) {
        mark_unsynced();
      } else {
        if (!dir_synced) {
          sync_dir();
          dir_synced = true;
        }
        check_synced(data_sync(mapping->pack_fd) >= 0, "fdatasync pack");
      }
    } catch (...) {
      if (!callers_batch || flush_failed) {
        abort_batch();
      }
      throw;
    }
    // lmdb.h: "This flag may be changed at any time"; it is, under the
    // write txn of each commit
    mdb_check(mdb_env_set_flags(env, MDB_NOSYNC, marking ? 1 : 0),
              "env_set_flags");
    const int res = mdb_txn_commit(wtxn);
    wtxn = nullptr; // freed by LMDB, committed or not
    // the mark of a failed flush is made before another writer can sync
    try {
      check_flush(res, "txn_commit");
    } catch (...) {
      abort_batch();
      throw;
    }
    committed_end = end;
    mapping->size = end;
    // else the meta page waits for the index's next flush: until then a
    // crash may undo this commit, as it may a commit outside a batch
    const int synced = durable ? mdb_env_sync(env, 1) : 0;
    const bool unmark_failed = durable && synced == 0 && !unmark();
    const int err = errno;
    try {
      check_flush(synced, "env_sync");
    } catch (...) {
      unlock_writer();
      throw;
    }
    unlock_writer();
    if (unmark_failed) {
      errno = err;
      sys_err("unmark " + dir);
    }
    check_live();
  }

  // The result of a commit, of mdb_env_sync or, from check_synced, of a
  // flush of the pack or directory. A positive one is taken as a failed
  // flush: the cache is marked, this handle takes no further write, and the
  // next open resets the cache. A commit flushes too (lmdb.h, on
  // MDB_NOMETASYNC). LMDB's own codes are negative and change nothing here.
  // No list of errno values is kept: ENOMEM and EINTR are answered as EIO is.
  // Where a call of the mark fails too the handle still refuses, and the
  // error says both failures.
  void check_flush(int res, const char *what) {
    if (res > 0) {
      flush_failed = true;
      std::string both = std::string(what) + ": " + mdb_strerror(res);
      if (const int err = poison(both); err != 0) {
        both += "; the mark for a reset was not created and flushed: ";
        both += strerror(err);
        throw std::runtime_error(both);
      }
    }
    mdb_check(res, what);
  }

  // A batch that this thread began while another thread's commit was
  // failing is dropped here, so that the refusal leaves the writer free.
  void check_writable() {
    if (flush_failed) {
      if (batch_txn() != nullptr) {
        abort_batch();
      }
      throw std::runtime_error("a flush of the cache failed: this "
                               "handle takes no more writes");
    }
  }

  // The first line of a mark, nullopt only where there is none: one that
  // cannot be read must not pass for none.
  [[nodiscard]] auto read_mark(const char *name) const
      -> std::optional<std::string> {
    const int fd = open_at(dir_fd, name, O_RDONLY | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT) {
      return std::nullopt;
    }
    std::string text(kPoisonReasonMax, '\0');
    const ssize_t got = fd < 0 ? -1 : read(fd, text.data(), text.size());
    const int err = errno;
    if (fd >= 0) {
      close(fd);
    }
    if (got < 0) {
      errno = err;
      sys_err("read " + dir + "/" + name);
    }
    text.resize(static_cast<size_t>(got));
    return text.substr(0, text.find('\n'));
  }

  // The marker is on disk before it gets the name that a batch trusts. The
  // last rename needs no flush, as open() judges both names.
  void mark_unsynced() const {
    if (read_mark(kMarker) == boot) {
      return;
    }
    const std::string tmp = std::string(kMarker) + ".tmp";
    const int fd =
        open_at(dir_fd, tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC);
    if (fd < 0) {
      sys_err("open " + dir + "/" + tmp);
    }
    const bool written = write(fd, boot.data(), boot.size()) ==
                             static_cast<ssize_t>(boot.size()) &&
                         fsync(fd) == 0;
    close(fd);
    if (!written || renameat(dir_fd, tmp.c_str(), dir_fd, kNewMarker) < 0 ||
        fsync(dir_fd) < 0 ||
        renameat(dir_fd, kNewMarker, dir_fd, kMarker) < 0) {
      sys_err("mark " + dir);
    }
  }

  // a marker of this boot is there, under either name; one of another boot is
  // open()'s
  [[nodiscard]] auto marked() const -> bool {
    return !boot.empty() &&
           (read_mark(kMarker) == boot || read_mark(kNewMarker) == boot);
  }

  // false, with errno, if a marker may be left on disk
  [[nodiscard]] auto unmark() const -> bool {
    bool gone = false;
    for (const char *name : {kNewMarker, kMarker}) {
      if (unlinkat(dir_fd, name, 0) == 0) {
        gone = true;
      } else if (errno != ENOENT) {
        return false;
      }
    }
    return !gone || fsync(dir_fd) == 0;
  }

  void abort_batch() {
    if (wtxn != nullptr) {
      mdb_txn_abort(wtxn);
      wtxn = nullptr;
    }
    // drop appended-but-uncommitted bytes; we still hold the flock
    auto mapping = current();
    if (ftruncate(mapping->pack_fd, static_cast<off_t>(committed_end)) == 0) {
      end = committed_end;
    }
    mapping->size = end;
    unlock_writer();
  }

  auto lookup(std::string_view hash, IndexEntry &entry, uint64_t *gen_out) const
      -> bool {
    if (hash.size() != kHashLen) {
      throw std::invalid_argument("bad hash length");
    }
    const ReadTxn txn(env, batch_txn());
    if (gen_out != nullptr) {
      *gen_out = read_gen(txn.get());
    }
    MDB_val key = to_val(hash);
    MDB_val val;
    const int res = mdb_get(txn.get(), blobs, &key, &val);
    if (res == MDB_NOTFOUND) {
      return false;
    }
    mdb_check(res, "mdb_get");
    entry = decode_entry(val);
    return true;
  }

  // entry and its mapping from a consistent generation
  auto locate(std::string_view hash, IndexEntry &entry,
              std::shared_ptr<Mapping> &mapping) -> bool {
    for (int attempt = 0; attempt < kMaxGenerationRetries; attempt++) {
      uint64_t gen = 0;
      if (!lookup(hash, entry, &gen)) {
        return false;
      }
      mapping = mapping_for(gen, false);
      if (mapping) {
        return true;
      }
    }
    check_live();
    throw std::runtime_error("pack generation churn");
  }

  void check_format(MDB_txn *txn) const {
    MDB_val key = to_val("format");
    MDB_val val;
    const int res = mdb_get(txn, meta, &key, &val);
    if (res == MDB_SUCCESS) {
      if (to_view(val) != kFormat) {
        throw CorruptError("unsupported cache format");
      }
      return;
    }
    if (res != MDB_NOTFOUND) {
      mdb_check(res, "mdb_get format");
    }
    MDB_stat stats;
    mdb_check(mdb_stat(txn, blobs, &stats), "mdb_stat");
    if (stats.ms_entries != 0) {
      throw CorruptError("cache predates format versioning");
    }
    val = to_val(kFormat);
    mdb_check(mdb_put(txn, meta, &key, &val, 0), "mdb_put format");
  }

  // only safe with the writer lock. Lists and unlinks through the
  // descriptor, as the packs are opened: after a reset dir names another
  // cache, whose live pack may have another number.
  void cleanup_orphans(uint64_t live_gen) const {
    DIR *entries =
        fdopendir(open_at(dir_fd, ".", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (entries == nullptr) {
      return;
    }
    while (const dirent *entry = readdir(entries)) {
      const std::string_view name = entry->d_name;
      if (!name.starts_with(kPackPrefix)) {
        continue;
      }
      const auto num = std::string_view(name).substr(kPackPrefix.size());
      uint64_t gen = 0;
      const char *num_end = std::to_address(num.end());
      auto [last, err] =
          std::from_chars(std::to_address(num.begin()), num_end, gen);
      if (err != std::errc{} || last != num_end) {
        continue;
      }
      if (gen != live_gen) {
        unlinkat(dir_fd, entry->d_name, 0);
      }
    }
    closedir(entries);
  }

  // The file's name is the mark. Each call writes `why` and a newline at
  // its start in one write, so its first line is the last call's reason,
  // which the reset reports. It is created through the descriptor, so a
  // handle of a cache that a reset removed cannot mark the new one, and
  // the file and then the directory are flushed, as fsync(2) asks for a
  // new name. Returns 0, or the errno of one of the four calls that
  // failed, which also goes to the system log unless it is a removed
  // cache's ENOENT.
  [[nodiscard]] auto poison(std::string_view why) const noexcept -> int {
    const auto said = [this](int err) {
      if (err != 0) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): it is variadic
        syslog(LOG_WARNING, "nix-tarmac: poisoning the cache %s failed: %s",
               dir.c_str(), strerror(err));
      }
      return err;
    };
    // A disk that failed a flush may refuse a new file too, and the marker is
    // there already. Under either name it is a reset after a power cut, so
    // what fails below costs only the reason.
    const bool renamed = renameat(dir_fd, kMarker, dir_fd, "poison") == 0;
    const int fd = open_at(dir_fd, "poison", O_WRONLY | O_CREAT | O_CLOEXEC);
    if (fd < 0 && renamed) {
      return 0;
    }
    if (fd < 0) {
      // ENOENT: a reset removed this handle's cache, and nothing is left
      // to mark
      return errno == ENOENT ? ENOENT : said(errno);
    }
    char newline = '\n';
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast): writev reads it
    const std::array<iovec, 2> line{{{const_cast<char *>(why.data()),
                                      why.size()},
                                     {&newline, 1}}};
    const int wrote = writev(fd, line.data(), line.size()) < 0 ? errno : 0;
    const int file = fsync(fd) < 0 ? errno : wrote;
    close(fd);
    const int name = fsync(dir_fd) < 0 ? errno : 0;
    return renamed ? 0 : said(file != 0 ? file : name);
  }
};

PackCas::PackCas(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

// A batch left open is dropped; what this handle, or a killed writer of
// this boot, committed without a sync is on disk once it closes.
PackCas::~PackCas() {
  if (impl_->wtxn != nullptr) {
    impl_->abort_batch();
  }
  try {
    sync();
  } catch (...) { // NOLINT(bugprone-empty-catch)
  }
}

auto PackCas::open(const std::string &spelled) -> std::unique_ptr<PackCas> {
  // the resolved directory: a reset renames it, so a symlink to the cache
  // still names the cache after one. A reset that takes the name between
  // the two calls asks for both again, as in open_once.
  std::string dir;
  try {
    std::error_code err;
    do {
      std::filesystem::create_directories(spelled);
      dir = std::filesystem::canonical(spelled, err).string();
    } while (err == std::errc::no_such_file_or_directory);
    if (err) {
      throw std::filesystem::filesystem_error("canonical", spelled, err);
    }
  } catch (const std::exception &failure) {
    throw std::runtime_error("cache " + spelled + ": " + failure.what());
  }
  for (bool reset = false;;) {
    auto impl = std::make_unique<Impl>();
    try {
      open_once(dir, impl.get());
    } catch (const std::exception &failure) {
      // Another process's reset removed the directory this attempt had
      // opened, so its pack was not found there. The path may name that
      // process's new cache by now, and the failure says nothing about it:
      // open again and remove nothing. While the descriptor is open, no new
      // directory gets the old one's inode number.
      if (impl->dir_fd >= 0 && !names_dir(dir, impl->dir_fd)) {
        continue;
      }
      // A wait for the writer lock that failed says nothing about the cache
      // either, which is the lock's holder's to write: remove nothing.
      if (reset || impl->lock_denied) {
        throw;
      }
      if (dynamic_cast<const CorruptError *>(&failure) == nullptr) {
        // any other failure says nothing about the cache's content: the cache
        // stays, and the error says where it is
        throw std::runtime_error("cache " + spelled + ": " + failure.what());
      }
      // Openers that found this directory's index damaged take turns on a
      // lock of the directory, which no writer takes. The first takes the
      // name from it with one rename and removes it under a name that no
      // open() uses, after what a reset that was killed left there; the
      // others find that the path names it no more, and open what is there.
      // The lock goes with the attempt's descriptor; a wait for it ends as a
      // wait for the writer lock ends, and its error is thrown. A directory
      // that cannot be locked or renamed is left as it is: handles that have
      // it open would take a cache made in it for their own.
      const auto gone = [&] { return !names_dir(dir, impl->dir_fd); };
      const std::string aside = dir + ".reset";
      try {
        if (!impl->lock_writer(gone, &Impl::dir_fd) || gone()) {
          continue;
        }
        remove_aside(aside);
        // an older plugin's reset renames without this lock
        if (gone()) {
          continue;
        }
        if (rename(dir.c_str(), aside.c_str()) < 0) {
          sys_err("rename to " + aside);
        }
      } catch (const std::system_error &err) {
        throw std::runtime_error(
            "cache " + spelled + ": " + failure.what() +
            "; it cannot be reset (" + err.what() +
            "): end the processes that use it, then remove the directory "
            "or its content");
      }
      reset = true;
      // the cache is lost: say why, on stderr and in the system log
      const std::string line =
          "nix-tarmac: resetting the cache " + dir + ": " + failure.what();
      std::fputs((line + "\n").c_str(), stderr);
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): it is variadic
      syslog(LOG_WARNING, "%s", line.c_str());
      remove_aside(aside);
      continue;
    }
    // The index was opened by path after the directory. A reset in between
    // took the name from the directory: its packs are not the ones of the
    // index at the path.
    if (names_dir(dir, impl->dir_fd)) {
      return std::unique_ptr<PackCas>(new PackCas(std::move(impl)));
    }
  }
}

void PackCas::open_once(const std::string &dir, Impl *impl) {
  impl->dir = dir;
  // Before the index, whose damage is answered through this descriptor. A
  // reset that takes the name between the two calls asks for both again.
  do {
    std::filesystem::create_directories(dir);
    impl->dir_fd = open_file(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  } while (impl->dir_fd < 0 && errno == ENOENT);
  if (impl->dir_fd < 0) {
    sys_err("open " + dir);
  }
  // its name alone is the mark: what cannot be read is only the reason
  if (faccessat(impl->dir_fd, "poison", F_OK, 0) == 0) {
    std::string why;
    try {
      why = impl->read_mark("poison").value_or("");
    } catch (const std::system_error &) { // NOLINT(bugprone-empty-catch)
    }
    throw CorruptError("the cache is marked for a reset" +
                       (why.empty() ? "" : ": " + why));
  }
  if (errno != ENOENT) {
    sys_err("look for " + dir + "/poison");
  }
  // Commits without a sync of another boot may be lost or torn, so the
  // index is not read. Without a boot identity which boot it was is not
  // known: the cache is left as it is.
  for (const char *name : {kNewMarker, kMarker}) {
    const auto marker = impl->read_mark(name);
    if (!marker) {
      continue;
    }
    if (impl->boot.empty()) {
      throw std::runtime_error("commits without a sync of an unknown boot");
    }
    if (*marker != impl->boot) {
      throw CorruptError("commits without a sync of another boot");
    }
  }
  const std::string idx_dir = dir + "/index";
  if (mkdir(idx_dir.c_str(), kDirMode) < 0 && errno != EEXIST) {
    sys_err("mkdir " + idx_dir);
  }

  mdb_check(mdb_env_create(&impl->env), "env_create");
  mdb_check(mdb_env_set_mapsize(impl->env, kIndexMapSize), "set_mapsize");
  mdb_check(mdb_env_set_maxdbs(impl->env, kNumDbs), "set_maxdbs");
  // NOMETASYNC flushes a commit's pages before its meta page: a crash may
  // undo the last commit but cannot corrupt the index
  mdb_check(mdb_env_open(impl->env, idx_dir.c_str(),
                         MDB_NOMETASYNC | MDB_WRITEMAP | MDB_NOTLS, kFileMode),
            "env_open");
  // LMDB opens its other fds with O_CLOEXEC but leaves it off the data
  // file's, for a caller to close after fork() (lmdb.h, mdb_env_get_fd):
  // without it each program the process execs holds data.mdb open
  mdb_filehandle_t data_fd = -1;
  mdb_check(mdb_env_get_fd(impl->env, &data_fd), "env_get_fd");
  // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg): fcntl(2) is variadic
  if (const int fd_flags = fcntl(data_fd, F_GETFD);
      fd_flags < 0 || fcntl(data_fd, F_SETFD, fd_flags | FD_CLOEXEC) < 0) {
    sys_err("set close-on-exec on " + idx_dir + "/data.mdb");
  }
  // NOLINTEND(cppcoreguidelines-pro-type-vararg)
  MDB_txn *txn = nullptr;
  begin_write(impl->env, &txn);
  uint64_t gen = 0;
  try {
    // The main database holds nothing but the two names created here, and
    // its flags are never set: for a sound index mdb_dbi_open cannot return
    // these two codes. Elsewhere MDB_INCOMPATIBLE is a caller's error.
    const auto open_dbi = [&](const char *name, MDB_dbi *dbi) {
      const int res = mdb_dbi_open(txn, name, MDB_CREATE, dbi);
      if (res == MDB_INCOMPATIBLE || res == MDB_PAGE_FULL) {
        throw CorruptError(std::string("dbi_open: ") + mdb_strerror(res));
      }
      mdb_check(res, "dbi_open");
    };
    open_dbi("blobs", &impl->blobs);
    open_dbi("meta", &impl->meta);
    impl->check_format(txn);
    gen = impl->read_gen(txn);
  } catch (...) {
    mdb_txn_abort(txn);
    throw;
  }
  impl->check_flush(mdb_txn_commit(txn), "txn_commit");

  // the lock of the directory whose packs are cleaned up below
  impl->lock_fd = open_at(impl->dir_fd, "lock", O_RDWR | O_CREAT | O_CLOEXEC);
  if (impl->lock_fd < 0) {
    sys_err("open " + dir + "/lock");
  }

  // A pack is created under the writer lock alone, here as in a batch and a
  // compaction, so that no two handles on one lock file create one name at
  // once. An open that does not get the lock waits for it, or for the pack
  // that its holder creates.
  if (flock(impl->lock_fd, LOCK_EX | LOCK_NB) < 0 && !impl->lock_writer([&] {
        return impl->mapping_for(gen, false) != nullptr;
      })) {
    return;
  }
  // a compaction may have retired `gen` before we took the flock
  const ReadTxn live(impl->env, nullptr);
  impl->cleanup_orphans(impl->read_gen(live.get()));
  impl->live_pack(live.get());
  impl->unlock_writer();
}

auto PackCas::put(std::string_view data) -> std::string {
  std::string hash = blake3_hash(data);
  auto &impl = *impl_;
  impl.check_writable();
  if (impl.wtxn == nullptr) {
    impl.begin_batch();
  } else if (impl.batch_txn() == nullptr) {
    throw std::logic_error(
        "pack write batch is open in another thread; serialize writers");
  }
  IndexEntry entry{};
  if (impl.lookup(hash, entry, nullptr)) {
    return hash;
  }
  std::string_view stored = data;
  std::string &cbuf = impl.compress_buf;
  if (data.size() >= kMinCompressSize &&
      data.size() <= static_cast<size_t>(LZ4_MAX_INPUT_SIZE)) {
    // capacity < input: LZ4 fails instead of producing a larger blob
    cbuf.resize(data.size() - 1);
    const int packed = LZ4_compress_default(data.data(), cbuf.data(),
                                            static_cast<int>(data.size()),
                                            static_cast<int>(cbuf.size()));
    if (packed > 0) {
      stored = {cbuf.data(), static_cast<size_t>(packed)};
    }
  }
  pwrite_all(impl.current()->pack_fd, stored, impl.end);
  entry = {impl.end, stored.size(), data.size()};
  MDB_val key = to_val(hash);
  MDB_val val{sizeof(entry), &entry};
  mdb_check(mdb_put(impl.wtxn, impl.blobs, &key, &val, MDB_NOOVERWRITE),
            "mdb_put");
  impl.end += stored.size();
  impl.batch_bytes += stored.size();
  if (impl.batch_bytes >= kAutoSyncBytes) {
    if (impl.size_commit_hook) {
      impl.batch_bytes = 0; // the hook's own puts do not come back here
      impl.size_commit_hook(hash);
    }
    sync();
  }
  return hash;
}

void PackCas::on_size_commit(std::function<void(std::string_view)> hook) {
  impl_->size_commit_hook = std::move(hook);
}

// pread: immune to truncation, unlike the mmap
auto PackCas::get(std::string_view hash, std::string &out) -> bool {
  IndexEntry entry{};
  std::shared_ptr<Mapping> mapping;
  if (!impl_->locate(hash, entry, mapping)) {
    return false;
  }
  if (!entry.compressed()) {
    out.resize(entry.len);
    pread_all(mapping->pack_fd, out, entry.off);
    return true;
  }
  std::string stored(entry.len, '\0');
  pread_all(mapping->pack_fd, stored, entry.off);
  decompress(stored, entry.raw_len, out);
  return true;
}

auto PackCas::get_view(std::string_view hash, std::string &scratch,
                       std::string_view &out) -> bool {
  IndexEntry entry{};
  std::shared_ptr<Mapping> mapping;
  if (!impl_->locate(hash, entry, mapping)) {
    return false;
  }
  const std::string_view stored = mapping->view(entry.off, entry.len);
  if (!entry.compressed()) {
    out = stored;
    return true;
  }
  decompress(stored, entry.raw_len, scratch);
  out = scratch;
  return true;
}

auto PackCas::size(std::string_view hash, uint64_t &out) -> bool {
  IndexEntry entry{};
  if (!impl_->lookup(hash, entry, nullptr)) {
    return false;
  }
  out = entry.raw_len;
  return true;
}

auto PackCas::has(std::string_view hash) -> bool {
  IndexEntry entry{};
  return impl_->lookup(hash, entry, nullptr);
}

void PackCas::sync() {
  impl_->check_writable();
  if (impl_->wtxn == nullptr) {
    if (!impl_->marked()) {
      return;
    }
    impl_->begin_batch();
  }
  impl_->commit_batch(true);
}

void PackCas::commit() {
  impl_->check_writable();
  if (impl_->wtxn != nullptr) {
    impl_->commit_batch(false);
  }
}

void PackCas::check_live() const { impl_->check_live(); }

void PackCas::abort() noexcept {
  if (impl_->batch_txn() != nullptr) {
    impl_->abort_batch();
  }
}

auto PackCas::in_batch() const -> bool { return impl_->batch_txn() != nullptr; }

void PackCas::keep_batch() { impl_->callers_batch = true; }

auto PackCas::poison(std::string_view why) noexcept -> int {
  return impl_->poison(why);
}

auto PackCas::pack_size() -> uint64_t { return impl_->current()->file_size(); }

void PackCas::compact(const std::function<bool(std::string_view)> &live,
                      const std::function<bool()> &mark) {
  auto &impl = *impl_;
  sync();
  impl.lock_writer();
  int new_fd = -1;
  std::string new_name;
  try {
    if (mark && !mark()) {
      impl.unlock_writer();
      return;
    }
    WriteTxn txn(impl.env, nullptr);
    const uint64_t gen = impl.read_gen(txn.get());
    auto mapping = impl.live_pack(txn.get());
    mapping->size = mapping->file_size();

    new_name = Impl::pack_name(gen + 1);
    new_fd =
        open_at(impl.dir_fd, new_name, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC);
    if (new_fd < 0) {
      sys_err("open " + impl.pack_path(gen + 1));
    }

    MDB_cursor *cursor = nullptr;
    mdb_check(mdb_cursor_open(txn.get(), impl.blobs, &cursor), "cursor_open");
    std::vector<std::pair<std::string, IndexEntry>> keep;
    std::string buf;
    buf.reserve(kCompactChunk);
    uint64_t new_off = 0;
    MDB_val key;
    MDB_val val;
    int res = 0;
    while ((res = mdb_cursor_get(cursor, &key, &val, MDB_NEXT)) ==
           MDB_SUCCESS) {
      const IndexEntry entry = decode_entry(val);
      const std::string_view hash = to_view(key);
      if (!live(hash)) {
        continue;
      }
      buf += mapping->view(entry.off, entry.len);
      keep.emplace_back(hash, IndexEntry{new_off, entry.len, entry.raw_len});
      new_off += entry.len;
      if (buf.size() >= kCompactChunk) {
        write_all(new_fd, buf);
        buf.clear();
      }
    }
    if (res != MDB_NOTFOUND) {
      mdb_check(res, "cursor_get");
    }
    mdb_cursor_close(cursor);
    write_all(new_fd, buf);
    // unsynced commits may have lost pages of the old pack before the copy
    impl.check_synced(data_sync(mapping->pack_fd) >= 0, "fdatasync pack");
    impl.sync_dir();
    if (data_sync(new_fd) < 0) {
      sys_err("fdatasync new pack");
    }

    mdb_check(mdb_drop(txn.get(), impl.blobs, 0), "mdb_drop");
    for (auto &[hash, entry] : keep) {
      MDB_val new_key = to_val(hash);
      MDB_val new_val{sizeof(entry), &entry};
      mdb_check(mdb_put(txn.get(), impl.blobs, &new_key, &new_val, 0),
                "mdb_put");
    }
    impl.write_gen(txn.get(), gen + 1);
    impl.check_flush(txn.commit(), "txn_commit");
    // the index names the new pack now: a failed flush must not remove it
    close(new_fd);
    new_fd = -1;
    impl.check_flush(mdb_env_sync(impl.env, 1), "env_sync");

    unlinkat(impl.dir_fd, Impl::pack_name(gen).c_str(), 0);
    // a reset may have removed it since: it is not made again
    if (!impl.mapping_for(gen + 1, false)) {
      throw CorruptError("the pack that the index names is missing");
    }
    impl.committed_end = impl.end = new_off;
    impl.unlock_writer();
  } catch (...) {
    if (new_fd >= 0) {
      close(new_fd);
      unlinkat(impl.dir_fd, new_name.c_str(), 0);
    }
    impl.unlock_writer();
    impl.check_live();
    throw;
  }
}

void PackCas::meta_put(std::string_view key, std::string_view val) {
  meta_put({{std::string(key), std::string(val)}});
}

void PackCas::meta_put(
    const std::vector<std::pair<std::string, std::string>> &records) {
  if (records.empty()) {
    return;
  }
  auto &impl = *impl_;
  impl.check_writable();
  WriteTxn txn(impl.env, impl.batch_txn());
  for (const auto &[key, val] : records) {
    MDB_val mkey = to_val(key);
    MDB_val mval = to_val(val);
    mdb_check(mdb_put(txn.get(), impl.meta, &mkey, &mval, 0), "mdb_put meta");
  }
  impl.check_flush(txn.commit(), "txn_commit");
  if (impl.batch_txn() == nullptr) {
    impl.check_live();
  }
}

auto PackCas::meta_get(std::string_view key, std::string &out) -> bool {
  auto &impl = *impl_;
  const ReadTxn txn(impl.env, impl.batch_txn());
  MDB_val mkey = to_val(key);
  MDB_val mval;
  const int res = mdb_get(txn.get(), impl.meta, &mkey, &mval);
  if (res == MDB_NOTFOUND) {
    return false;
  }
  mdb_check(res, "mdb_get meta");
  out = to_view(mval);
  return true;
}

void PackCas::meta_del(std::string_view key) {
  meta_del(std::vector<std::string>{std::string(key)});
}

void PackCas::meta_del(const std::vector<std::string> &keys) {
  if (keys.empty()) {
    return;
  }
  auto &impl = *impl_;
  impl.check_writable();
  WriteTxn txn(impl.env, impl.batch_txn());
  for (const auto &key : keys) {
    MDB_val mkey = to_val(key);
    const int res = mdb_del(txn.get(), impl.meta, &mkey, nullptr);
    if (res != MDB_NOTFOUND) {
      mdb_check(res, "mdb_del meta");
    }
  }
  impl.check_flush(txn.commit(), "txn_commit");
  if (impl.batch_txn() == nullptr) {
    impl.check_live();
  }
}

void PackCas::meta_scan(
    std::string_view prefix,
    const std::function<bool(std::string_view, std::string_view)> &callback) {
  auto &impl = *impl_;
  const ReadTxn txn(impl.env, impl.batch_txn());
  MDB_cursor *cursor = nullptr;
  mdb_check(mdb_cursor_open(txn.get(), impl.meta, &cursor), "cursor_open");
  MDB_val mkey = to_val(prefix);
  MDB_val mval;
  int res = mdb_cursor_get(cursor, &mkey, &mval, MDB_SET_RANGE);
  while (res == MDB_SUCCESS) {
    const std::string_view key = to_view(mkey);
    if (!key.starts_with(prefix) || !callback(key, to_view(mval))) {
      break;
    }
    res = mdb_cursor_get(cursor, &mkey, &mval, MDB_NEXT);
  }
  mdb_cursor_close(cursor);
  if (res != MDB_SUCCESS && res != MDB_NOTFOUND) {
    mdb_check(res, "cursor_get");
  }
}
