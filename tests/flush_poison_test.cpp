// A flush of the index that fails, or one of the pack or its directory over
// commits that wait for it: the handle that was told takes no
// further write, and the next open of the cache holds nothing of it. A
// commit that fails with a code of LMDB's own is not taken for a flush's
// and changes nothing. Linux only: the failures are made by interposed calls.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#ifdef __linux__
#include <dlfcn.h>
#include <fcntl.h>
#include <lmdb.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cerrno>
#include <cstdarg>
#include <fstream>
#include <functional>
#include <future>
#include <thread>

// interposes PackCas's openat() under libc's two names for it: the next
// one of the name `poison` fails with fail_mark
static int fail_mark = 0;
// runs, if set, when the mark is made
static std::function<void()> at_mark;
static int opened_at(int dir, const char *name, int flags, va_list args) {
  const mode_t mode = (flags & O_CREAT) != 0 ? va_arg(args, mode_t) : 0;
  if ((flags & O_CREAT) != 0 && std::string_view(name) == "poison" &&
      at_mark) {
    at_mark();
  }
  if (fail_mark != 0 && std::string_view(name) == "poison") {
    errno = fail_mark;
    fail_mark = 0;
    return -1;
  }
  return static_cast<int>(syscall(SYS_openat, dir, name, flags, mode));
}
extern "C" int openat_plain(int, const char *, int, ...) __asm__("openat");
extern "C" int openat_plain(int dir, const char *name, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const int res = opened_at(dir, name, flags, args);
  va_end(args);
  return res;
}
extern "C" int openat_large(int, const char *, int, ...) __asm__("openat64");
extern "C" int openat_large(int dir, const char *name, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const int res = opened_at(dir, name, flags, args);
  va_end(args);
  return res;
}

// the nth synchronous msync from now fails with EIO, after
// in_failed_msync, if set, has run
static int fail_msync = 0;
static std::function<void()> in_failed_msync;
extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if ((flags & MS_SYNC) != 0 && fail_msync > 0 && --fail_msync == 0) {
    if (in_failed_msync) {
      in_failed_msync();
    }
    errno = EIO;
    return -1;
  }
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}

// the next flush of the pack, or the next one of a directory, fails with EIO
static bool fail_pack = false;
static bool fail_dir = false;
// the next flush of the pack with this inode number fails too
static ino_t lost_pack = 0;
extern "C" __attribute__((visibility("default"))) int fdatasync(int fd) {
  struct stat info {};
  const bool lost =
      lost_pack != 0 && fstat(fd, &info) == 0 && info.st_ino == lost_pack;
  if (fail_pack || lost) {
    fail_pack = false;
    lost_pack = 0;
    errno = EIO;
    return -1;
  }
  return static_cast<int>(syscall(SYS_fdatasync, fd));
}
extern "C" __attribute__((visibility("default"))) int fsync(int fd) {
  struct stat info {};
  if (fail_dir && fstat(fd, &info) == 0 && S_ISDIR(info.st_mode)) {
    fail_dir = false;
    errno = EIO;
    return -1;
  }
  return static_cast<int>(syscall(SYS_fsync, fd));
}

// runs once, before the next try for a lock
static std::function<void()> before_lock;
// in a namespace, so that the name does not hide fcntl.h's struct flock
namespace interposed {
extern "C" __attribute__((visibility("default"))) int flock(int fd, int op) {
  if (before_lock && (op & LOCK_EX) != 0) {
    std::exchange(before_lock, nullptr)();
  }
  return static_cast<int>(syscall(SYS_flock, fd, op));
}
} // namespace interposed

// the next commit ends its transaction and returns a code of LMDB's own
static bool fail_commit = false;
extern "C" __attribute__((visibility("default"))) int
mdb_txn_commit(MDB_txn *txn) {
  static auto *const real = reinterpret_cast<int (*)(MDB_txn *)>(
      dlsym(RTLD_NEXT, "mdb_txn_commit"));
  if (fail_commit) {
    fail_commit = false;
    mdb_txn_abort(txn);
    return MDB_MAP_FULL;
  }
  return real(txn);
}

namespace {

const std::string kKept = "committed before the failure";

void check(bool ok, const std::string &what) {
  if (!ok) {
    fprintf(stderr, "FAIL: %s\n", what.c_str());
    std::abort();
  }
}

template <typename Call> auto throws(Call call) -> bool {
  try {
    call();
  } catch (const std::runtime_error &) {
    return true;
  }
  return false;
}

// whether another open file description gets the writer flock at once
auto writer_free(const std::string &dir) -> bool {
  const int fd = open((dir + "/lock").c_str(), O_RDWR | O_CLOEXEC);
  check(fd >= 0, "open lock");
  const bool got = flock(fd, LOCK_EX | LOCK_NB) == 0;
  close(fd);
  return got;
}

auto with_blob(const std::string &dir) -> std::unique_ptr<PackCas> {
  auto cas = PackCas::open(dir);
  (void)cas->put(kKept);
  cas->sync();
  return cas;
}

// `cas` was told of a failed flush
void resets(std::unique_ptr<PackCas> cas, const std::string &dir,
            const std::string &what) {
  check(throws([&] { cas->sync(); }),
        "the next sync() returned normally after a failed " + what);
  check(throws([&] { (void)cas->put("later"); }),
        "put() was taken after a failed " + what);
  check(throws([&] { cas->meta_put("later", "v"); }),
        "meta_put() was taken after a failed " + what);
  check(throws([&] { cas->meta_del("later"); }),
        "meta_del() was taken after a failed " + what);
  check(throws([&] { cas->compact([](std::string_view) { return true; }); }),
        "compact() was taken after a failed " + what);
  cas.reset();
  check(access((dir + "/poison").c_str(), F_OK) == 0,
        "the cache was not marked after a failed " + what);
  std::string why;
  std::getline(std::ifstream(dir + "/poison"), why);
  check(why == "txn_commit: Input/output error" ||
            why == "env_sync: Input/output error" ||
            why == "fdatasync pack: Input/output error" ||
            why == "fsync " + dir + ": Input/output error",
        "the mark does not say which flush failed: " + why);
  cas = PackCas::open(dir);
  check(!cas->has(blake3_hash(kKept)),
        "the next open kept the cache after a failed " + what);
}

template <typename Write>
void write_fails(const std::string &dir, int nth, const std::string &what,
                 Write write) {
  auto cas = with_blob(dir);
  cas->meta_put("key", "v");
  (void)cas->put("in the batch");
  cas->sync();
  bool failed = false;
  try {
    fail_msync = nth;
    write(*cas);
  } catch (const std::runtime_error &err) {
    failed = std::string_view(err.what()).find("Input/output") !=
             std::string_view::npos;
  }
  check(failed && fail_msync == 0, "no failed " + what);
  resets(std::move(cas), dir, what);
}

// A flush of the pack or its directory fails, `fail` says which, in a new
// handle's sync(). Over a commit that waits for that flush it is answered as
// one of the index; with no such commit it costs only the batch.
void pack_flush_fails(const std::string &dir, bool &fail,
                      const std::string &what) {
  (void)with_blob(dir);
  auto cas = PackCas::open(dir);
  (void)cas->put("in a batch that failed");
  fail = true;
  check(throws([&] { cas->sync(); }) && !fail, "no failed " + what);
  check(access((dir + "/poison").c_str(), F_OK) != 0,
        "the cache was marked after a failed " + what +
            " that no commit waited for");
  (void)cas->put("waits for a flush");
  cas->commit();
  auto late = PackCas::open(dir);
  (void)late->put("in the batch");
  fail = true;
  check(throws([&] { late->sync(); }) && !fail, "no second failed " + what);
  resets(std::move(late), dir, what + " over unsynced commits");
}

// The disk that fails the flush refuses a new file for the mark too. The
// marker that is there becomes the mark, so another handle's sync(), which is
// told of nothing, does not take it away.
void mark_without_room(const std::string &dir) {
  auto cas = with_blob(dir);
  (void)cas->put("waits for a flush");
  cas->commit();
  auto other = PackCas::open(dir);
  (void)cas->put("in the batch");
  fail_pack = true;
  fail_mark = ENOSPC;
  check(throws([&] { cas->sync(); }) && !fail_pack && fail_mark == 0,
        "no failed pack flush and mark");
  other->sync();
  other.reset();
  cas.reset();
  check(!PackCas::open(dir)->has(blake3_hash(kKept)),
        "the next open kept a cache whose mark had no room");
}

// Another handle commits without a sync between a compaction's sync() and its
// lock, and the kernel loses pages of that commit while they are copied. The
// compaction must hear of it from the pack that it copies from.
void lost_while_copied(const std::string &dir) {
  auto cas = with_blob(dir);
  auto other = PackCas::open(dir);
  before_lock = [&] {
    (void)other->put("waits for a flush");
    other->commit();
  };
  std::string error = "none";
  try {
    cas->compact([&](std::string_view) {
      struct stat pack {};
      check(stat((dir + "/pack.0").c_str(), &pack) == 0, "stat pack.0");
      lost_pack = pack.st_ino;
      return true;
    });
  } catch (const std::runtime_error &err) {
    error = err.what();
  }
  lost_pack = 0;
  check(!before_lock, "no commit between the sync() and the lock");
  check(error.starts_with("fdatasync pack: "),
        "a compaction copied lost pages unheard: " + error);
  resets(std::move(cas), dir, "flush of the pack that was copied");
}

// A batch that its caller keeps open over a failed pack flush is dropped
// where the handle takes no further write: the writer is free.
void refused_batch(const std::string &dir) {
  auto cas = with_blob(dir);
  (void)cas->put("waits for a flush");
  cas->commit();
  (void)cas->put("in its caller's batch");
  cas->keep_batch();
  fail_pack = true;
  check(throws([&] { cas->sync(); }) && !fail_pack, "no failed pack flush");
  check(writer_free(dir), "a refused handle kept a batch and the writer");
}

} // namespace
#endif

int main([[maybe_unused]] int argc, [[maybe_unused]] char **argv) {
#ifdef __linux__
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-flush-poison-test");
  alarm(60);
  const auto batch = [](PackCas &cas) {
    (void)cas.put("flushed late");
    cas.sync();
  };
  // a batch's commit flushes once, then its sync() flushes the index
  // the writer lock is held until the mark is made: another writer's sync()
  // in between would remove the marker of the commits that are lost
  std::string marking;
  at_mark = [&] {
    check(!writer_free(marking),
          "the writer lock was free when the mark was made");
  };
  marking = dir + "/sync";
  write_fails(marking, 2, "index flush of a batch", batch);
  marking = dir + "/commit";
  write_fails(marking, 1, "commit of a batch", batch);
  marking = dir + "/pack";
  pack_flush_fails(marking, fail_pack, "pack flush");
  marking = dir + "/dir";
  pack_flush_fails(marking, fail_dir, "directory flush");
  marking = dir + "/refused";
  refused_batch(marking);
  marking = dir + "/no-room";
  mark_without_room(marking);
  marking = dir + "/copied";
  lost_while_copied(marking);
  at_mark = nullptr;
  write_fails(dir + "/meta-put", 1, "commit of a meta_put",
              [](PackCas &cas) { cas.meta_put("other", "v"); });
  write_fails(dir + "/meta-del", 1, "commit of a meta_del",
              [](PackCas &cas) { cas.meta_del("key"); });
  write_fails(dir + "/compact", 1, "commit of a compaction", [](PackCas &cas) {
    cas.compact([](std::string_view) { return true; });
  });
  {
    // the commit that makes a new cache's index
    fail_msync = 1;
    check(throws([&] { (void)PackCas::open(dir + "/open"); }) &&
              fail_msync == 0,
          "no failed commit of an open");
    check(access((dir + "/open/poison").c_str(), F_OK) == 0,
          "the cache was not marked after a failed commit of an open");
  }
  {
    // the mark cannot be created: the error says both failures and is no
    // CorruptError, and the handle refuses all the same, promising no reset
    auto cas = with_blob(dir + "/unmarked");
    std::string error;
    try {
      fail_mark = EACCES;
      fail_msync = 2;
      batch(*cas);
    } catch (const CorruptError &) {
    } catch (const std::runtime_error &err) {
      error = err.what();
    }
    check(fail_mark == 0 && fail_msync == 0, "no failed flush and mark");
    check(error == "env_sync: Input/output error; the mark for a reset was "
                   "not created and flushed: Permission denied",
          "a failed flush's error does not say that the mark could not be "
          "made: " + error);
    try {
      error.clear();
      (void)cas->put("later");
    } catch (const std::runtime_error &err) {
      error = err.what();
    }
    check(!error.empty(),
          "put() was taken after a failed flush whose mark was not made");
    check(error.find("reset") == std::string::npos,
          "a refusal promises a reset where no mark was made: " + error);
  }
  {
    // Another thread of the handle begins a batch while a commit is
    // failing: its put() passed before the failure was known. Its sync()
    // is refused, and the refusal drops that batch, though its caller
    // keeps it open, and frees the writer.
    const std::string shared = dir + "/other-thread";
    auto cas = with_blob(shared);
    std::promise<void> told;
    std::thread other;
    bool refused = false;
    in_failed_msync = [&] {
      other = std::thread([&] {
        (void)cas->put("begun while a commit was failing");
        cas->keep_batch();
        told.get_future().wait();
        refused = throws([&] { cas->sync(); });
      });
      while (writer_free(shared)) {
        usleep(1000);
      }
    };
    fail_msync = 1;
    const bool failed = throws([&] { cas->meta_put("other", "v"); });
    in_failed_msync = nullptr;
    check(failed && other.joinable(), "no failed commit beside a thread");
    told.set_value();
    other.join();
    check(refused, "another thread's sync() was taken after a failed commit");
    check(writer_free(shared),
          "another thread's refused sync() kept its batch and the writer");
  }
  {
    auto cas = with_blob(dir + "/lmdb-code");
    fail_commit = true;
    check(throws([&] { cas->meta_put("key", "v"); }) && !fail_commit,
          "no commit failed with MDB_MAP_FULL");
    check(!throws([&] { batch(*cas); }),
          "the handle refused a write after MDB_MAP_FULL");
    cas.reset();
    check(PackCas::open(dir + "/lmdb-code")->has(blake3_hash(kKept)),
          "the cache was reset after MDB_MAP_FULL");
  }
  printf("flush poison ok\n");
#endif
  return 0;
}
