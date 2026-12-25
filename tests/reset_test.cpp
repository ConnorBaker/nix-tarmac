// A reset removes the cache directory, and the next open makes another at
// the same path with a lock file of its own. A process that still has the
// removed cache open holds the old lock, which excludes no writer of the
// new cache: it must not open, create or unlink a pack there.
#include "test_tmp.hpp"

#include "pack_cas.hpp"

#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#endif

#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {

// Seconds after which a process of this test is ended by SIGALRM: an open
// that never ends then fails the test instead of hanging the check.
constexpr unsigned kBound = 60;

// whether body returned true in a fresh process
template <typename Body> bool in_child(Body body) {
  const pid_t pid = fork();
  assert(pid >= 0);
  if (pid == 0) {
    alarm(kBound);
    _exit(body() ? 0 : 1);
  }
  int st;
  return waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0;
}

void store(PackCas &cas, const std::string &data) {
  (void) cas.put(data);
  cas.sync();
}

void compact(PackCas &cas) {
  // every blob that a test compacts
  cas.compact([] {
    return keep(blake3_hash, {"old", "fresh", "stale", "b1"});
  });
}

// whether call fails with ReplacedError; says what it did instead
template <typename Call> bool refused(const char *what, Call call) {
  try {
    call();
    fprintf(stderr, "%s: returned\n", what);
  } catch (const ReplacedError &) {
    return true;
  } catch (const std::exception &err) {
    fprintf(stderr, "%s: %s\n", what, err.what());
  }
  return false;
}

#ifdef __linux__
// this file is removed when a compaction unlinks pack.0
std::string lose_new_pack;
#endif

// Another process's open() finds the index damaged and resets the cache,
// stores "fresh" in the new one and compacts it up to pack.<gen>. Only the
// first meta page's magic is damaged: LMDB reads it when it opens an index
// and never again, so the process that has the cache open is not disturbed.
bool replace(const std::string &dir, int gen) {
  const int fd = open((dir + "/index/data.mdb").c_str(), O_WRONLY);
  assert(fd >= 0 && pwrite(fd, "junk", 4, 16) == 4);
  close(fd);
  return in_child([&] {
    auto cas = PackCas::open(dir);
    const bool reset = cas->pack_size() == 0;
    store(*cas, "fresh");
    for (int i = 0; i < gen; i++) {
      compact(*cas);
    }
    return reset;
  });
}

// whether a fresh process finds data in the cache; a pack that lost its
// bytes reads as corrupt
bool fresh_reads(const std::string &dir, const std::string &data) {
  return in_child([&] {
    std::string out;
    try {
      return PackCas::open(dir)->get(blake3_hash(data), out) && out == data;
    } catch (const CorruptError &) {
      return false;
    }
  });
}

// The old index names a generation that the old handle has not mapped, and
// the new cache's live pack has that number. The old handle's batch must
// not go into that pack: the old lock holds off no writer of the new cache,
// whose batch here lands between the old handle's two blobs.
void unmapped_generation(const std::string &dir) {
  auto stale = PackCas::open(dir);
  assert(in_child([&] {
    auto cas = PackCas::open(dir);
    store(*cas, "stale");
    compact(*cas);
    return true;
  }));
  assert(replace(dir, 1));
  const auto stale_put = [&](const char *data) {
    try {
      (void) stale->put(data);
    } catch (const ReplacedError &) {
    }
  };
  stale_put("a1");
  assert(in_child([&] {
    store(*PackCas::open(dir), "b1");
    return true;
  }));
  stale_put("a2");
  assert(fresh_reads(dir, "b1"));
  // a blob of the generation it cannot map is not read either
  assert(refused("get", [&] {
    std::string out;
    (void) stale->get(blake3_hash("stale"), out);
  }));
}

// The old handle compacts under the old lock, and the new cache's live
// pack, pack.<gen>, has a name the compaction uses. The reset comes before
// the compaction or inside it, run where it decides what to keep. Whether the
// new cache still has its blob afterwards.
bool compaction(const std::string &dir, bool inside, bool fails, int gen) {
  auto stale = PackCas::open(dir);
  store(*stale, "stale");
  bool replaced = !inside && replace(dir, gen);
  try {
    stale->compact([&] {
      replaced = replaced || replace(dir, gen);
      if (fails) {
        throw std::runtime_error("the keep-set failed");
      }
      return keep(blake3_hash, {"stale"});
    });
  } catch (const std::runtime_error &) {
  }
  assert(replaced);
  return fresh_reads(dir, "fresh");
}

// An open that fails for a reason of its own removes the cache once and
// then gives up.
bool open_fails(const std::string &dir) {
  try {
    (void) PackCas::open(dir);
  } catch (const std::exception &) {
    return true;
  }
  return false;
}

// A pack that is not the live one is unlinked by an open that gets the
// writer lock; the cache is not reset for it: what else is there stays.
bool stray_pack_removed(const std::string &dir) {
  std::filesystem::create_directories(dir + "/keep");
  const std::string stray = dir + "/pack.7";
  const int fd = open(stray.c_str(), O_WRONLY | O_CREAT, 0600);
  assert(fd >= 0 && close(fd) == 0);
  (void) PackCas::open(dir);
  return !std::filesystem::exists(stray) &&
         std::filesystem::exists(dir + "/keep");
}

// Another process resets the cache inside a handle's batch. The handle's
// writes inside the batch still return; the commit, which ends them in the
// removed cache, is refused, and leaves no batch and the writer lock free.
// A write by itself is then refused, and so is a compaction, which fails.
void replaced_named(const std::string &dir) {
  auto stale = PackCas::open(dir);
  (void) stale->put("old");
  const int lock = open((dir + "/lock").c_str(), O_RDWR);
  assert(replace(dir, 0));
  stale->meta_put("record", "new");
  stale->meta_del("record");
  assert(refused("sync", [&] { stale->sync(); }));
#ifdef __linux__
  assert(syscall(SYS_flock, lock, LOCK_EX | LOCK_NB) == 0);
#endif
  close(lock);
  assert(refused("meta_put", [&] { stale->meta_put("record", "new"); }));
  assert(refused("meta_del", [&] { stale->meta_del("record"); }));
  assert(refused("compact", [&] { compact(*stale); }));
  assert(refused("check_live", [&] { stale->check_live(); }));
}

// The pack that the index names is gone. It is not made again, empty, under
// the entries that name places in it: a batch fails, and an open resets.
void missing_pack(const std::string &dir) {
  auto cas = PackCas::open(dir);
  store(*cas, "old");
  compact(*cas);
  auto stale = PackCas::open(dir);
  store(*cas, "fresh");
  compact(*cas);
  assert(std::filesystem::remove(dir + "/pack.2"));
  // it has not mapped the pack
  bool batch_refused = false;
  try {
    (void)stale->put("in the old blobs' place");
  } catch (const CorruptError &) {
    batch_refused = true;
  }
  assert(batch_refused);
  assert(!std::filesystem::exists(dir + "/pack.2"));
  stale.reset();
  cas.reset();
  cas = PackCas::open(dir);
  const bool reset = !cas->has(blake3_hash("old"));
  assert(reset);
}

#ifdef __linux__
// A reset removes the new pack of a compaction whose index is committed. It is
// not made again, empty, for this handle's next blobs.
void missing_new_pack(const std::string &dir) {
  auto cas = PackCas::open(dir);
  store(*cas, "old");
  lose_new_pack = dir + "/pack.1";
  bool compaction_failed = false;
  try {
    compact(*cas);
  } catch (const CorruptError &) {
    compaction_failed = true;
  }
  assert(lose_new_pack.empty());
  const bool made_again = std::filesystem::exists(dir + "/pack.1");
  assert(!made_again);
  assert(compaction_failed);
}
#endif

// damages the index as replace() does, with no other process
void damage(const std::string &dir) {
  const int fd = open((dir + "/index/data.mdb").c_str(), O_WRONLY);
  assert(fd >= 0 && pwrite(fd, "junk", 4, 16) == 4);
  close(fd);
}

// A reset moves the damaged cache to <dir>.reset and removes it there. What
// a reset that was killed left under that name is removed first, so that
// the move can be made.
void stale_aside_removed(const std::string &dir) {
  std::filesystem::create_directories(dir + ".reset/left");
  store(*PackCas::open(dir), "old");
  damage(dir);
  assert(!PackCas::open(dir)->has(blake3_hash("old")));
  assert(!std::filesystem::exists(dir + ".reset/left"));
  assert(!std::filesystem::exists(dir + ".reset"));
}

// whether the open of a damaged cache fails, says what the damage is, why it
// was not reset and what to do, and leaves all of it there
bool left_alone(const std::string &dir, const std::string &why) {
  std::string error;
  try {
    (void)PackCas::open(dir);
  } catch (const std::exception &err) {
    error = err.what();
  }
  fprintf(stderr, "%s\n", error.c_str());
  return error.starts_with("cache " + dir + ": the cache is marked") &&
         error.contains(why) && error.contains("end the processes that use it") &&
         std::filesystem::exists(dir + "/index/data.mdb") &&
         std::filesystem::exists(dir + "/pack.0") &&
         std::filesystem::exists(dir + "/poison");
}

// A cache that cannot be renamed, here under a parent that is not writable,
// is not emptied in place: a handle that has it open would take the new one
// for its own. A process that may write anywhere renames it.
bool not_renamed(const std::string &parent) {
  const std::string dir = parent + "/cache";
  store(*PackCas::open(dir), "old");
  std::ofstream(dir + "/poison") << "test\n";
  std::filesystem::permissions(parent, std::filesystem::perms::owner_read |
                                           std::filesystem::perms::owner_exec);
  const bool left = left_alone(dir, "Permission denied");
  std::filesystem::permissions(parent, std::filesystem::perms::owner_all);
  assert(!PackCas::open(dir)->has(blake3_hash("old")));
  return left || geteuid() == 0;
}

#ifdef __linux__
// the cache that another process resets when flock() is next called
const std::string *overlap = nullptr;
// the cache that is moved to <dir>.reset then, and another made in its place
const std::string *moved = nullptr;
// the cache whose reset is looked at when it calls rename()
const std::string *moving = nullptr;
// directories that were flushed while they held no index
std::set<ino_t> emptied;
// how many marks were removed, and whether one was from another directory
int marks_removed = 0;
bool mark_before_index = false;
// the directory that flock() last locked; whether that rename found it
// locked, and found the cache whole under its new name
ino_t locked_dir = 0;
bool move_locked = false;
bool move_whole = false;
// the cache that is moved away when a leftover of it is next flushed, and
// another made in its place
const std::string *moved_late = nullptr;
// the cache whose name is taken when PackCas next opens its directory
const std::string *renamed = nullptr;
// flock() fails on a directory, as where a directory cannot be locked
bool no_dir_lock = false;
// the cache whose directory cannot be opened, as without a permission for
// it, and how often PackCas tried. The 100th try is let through, which ends
// an open that tries for ever.
const std::string *denied = nullptr;
int denials = 0;

// A second opener found the same cache damaged, and its reset comes when
// the first has made a new cache at the path: the first's reset is placed
// at the lock that the second's takes. The second must not remove the new
// cache: it opens it.
bool second_finder(const std::string &dir) {
  store(*PackCas::open(dir), "old");
  damage(dir);
  overlap = &dir;
  auto cas = PackCas::open(dir);
  assert(overlap == nullptr);
  return cas->has(blake3_hash("fresh")) && fresh_reads(dir, "fresh");
}

// A reset takes the name from the damaged cache with one rename, under a
// lock of its directory. When the rename has returned, the path names
// nothing and the cache is whole under the other name; the cache that
// another process makes at the path then is not touched by the removal.
bool moved_whole(const std::string &dir) {
  store(*PackCas::open(dir), "old");
  damage(dir);
  locked_dir = 0;
  moving = &dir;
  auto cas = PackCas::open(dir);
  return move_whole && cas->has(blake3_hash("fresh")) &&
         fresh_reads(dir, "fresh");
}

// The name is taken from the cache while an open is under way that has its
// directory, index and lock. The moved cache is whole and is not removed
// here, as after a reset that was killed. The open must not return a handle
// on it: the path names another cache.
bool moved_under_open(const std::string &dir) {
  store(*PackCas::open(dir), "old");
  moved = &dir;
  auto cas = PackCas::open(dir);
  assert(moved == nullptr);
  return cas->has(blake3_hash("fresh")) && !cas->has(blake3_hash("old"));
}

// Another process's reset lands inside an open that has opened the
// directory: its pack is not found there, and the path names the other
// process's new cache. The open must not remove that cache for a failure
// of its own, nor clean it up by the old cache's generation (compacted:
// the old cache's live pack is pack.1, the new one's pack.0); it opens what
// is at the path.
bool overlapped_open(const std::string &dir, bool compacted) {
  {
    auto old = PackCas::open(dir);
    store(*old, "old");
    if (compacted) {
      compact(*old);
    }
  }
  overlap = &dir;
  auto cas = PackCas::open(dir);
  assert(overlap == nullptr);
  return cas->has(blake3_hash("fresh")) && fresh_reads(dir, "fresh");
}

// how often fstat() misreported a directory's inode number; -1: it does not
int misreports = -1;

// Where a descriptor and its path never agree about a directory, open()
// must not take every failed attempt for one that a reset overlapped, and
// go round for ever. The pack's name is taken by a directory, so that the
// attempt fails after it has opened the cache directory. The open must end,
// with a new cache or with an error: the count in fstat() ends one that
// does not. That fstat() was reached is part of the row.
bool disagreeing_identities(const std::string &dir) {
  std::filesystem::create_directories(dir + "/pack.0");
  misreports = 0;
  const bool ended = in_child([&] {
    try {
      (void) PackCas::open(dir);
    } catch (const std::exception &) {
    }
    return misreports > 0;
  });
  misreports = -1;
  return ended;
}

// how often the open under test has called flock(); -1: not counted, and
// PackCas's waits between two calls are not cut short
int lock_calls = -1;
// so many of these calls, from open's try on, fail as if another process
// held the writer lock
int lock_busy = 0;
// 1: that process's batch creates the pack at the second call; 2: a
// directory takes the pack's name then
int lock_plant = 0;
// the first call at which lock_pack was there; 0: at none
int pack_since = 0;
std::string lock_pack;

void count_lock(const std::string &dir, int busy, int plant) {
  lock_pack = dir + "/pack.0";
  lock_busy = busy;
  lock_plant = plant;
  pack_since = 0;
  lock_calls = 0;
}

// A pack is created under the writer lock alone, by an open as by a batch:
// no two handles on one lock file create one name at once. Whether an open
// of dir called flock() this often, and first had its pack at the call since.
bool lock_use(const std::string &dir, int busy, bool plant, int calls,
              int since) {
  count_lock(dir, busy, plant);
  (void) PackCas::open(dir);
  const bool as_asked = lock_calls == calls && pack_since == since;
  lock_calls = -1;
  return as_asked;
}

// An open that waits for the writer lock as long as PackCas waits for it
// throws, and removes nothing: the cache is the lock's holder's to write.
bool wait_removes_nothing(const std::string &dir) {
  std::filesystem::create_directories(dir + "/keep");
  count_lock(dir, 1 << 30, 0);
  const bool threw = open_fails(dir);
  lock_calls = -1;
  return threw && std::filesystem::exists(dir + "/keep");
}

// A failure that is not the wait's is answered as without the wait: the
// pack's name is taken by a directory once a try for the lock has failed,
// and the open removes the cache and returns a new one. Under #54's rule it
// throws an error that begins with "cache ".
bool wait_keeps_reset(const std::string &dir, int busy) {
  std::filesystem::create_directories(dir + "/keep");
  count_lock(dir, busy, 2);
  bool as_before = false;
  try {
    (void) PackCas::open(dir);
    as_before = !std::filesystem::exists(dir + "/keep");
  } catch (const std::exception &err) {
    as_before = std::string_view(err.what()).starts_with("cache ");
  }
  lock_calls = -1;
  return as_before;
}

// An opener that found the damage waits for the directory's lock as long as
// PackCas waits for the writer lock, here behind a holder that never gives
// it back. Then it throws, and removes nothing.
bool reset_wait_ends(const std::string &dir) {
  store(*PackCas::open(dir), "old");
  damage(dir);
  std::filesystem::create_directories(dir + "/keep");
  count_lock(dir, 1 << 30, 0);
  const bool threw = open_fails(dir);
  lock_calls = -1;
  return threw && std::filesystem::exists(dir + "/keep");
}

// nor is one whose directory cannot be locked
bool not_locked(const std::string &dir) {
  store(*PackCas::open(dir), "old");
  std::ofstream(dir + "/poison") << "test\n";
  no_dir_lock = true;
  const bool left = left_alone(dir, "flock");
  no_dir_lock = false;
  assert(!PackCas::open(dir)->has(blake3_hash("old")));
  return left;
}

// A cache with both marks is reset, after one that a killed reset left
// aside. No mark goes before the index is gone from the disk: a power cut
// that undoes a rename then leaves the index with its marks, or none.
bool marks_last(const std::string &dir) {
  store(*PackCas::open(dir), "old");
  std::ofstream(dir + "/poison") << "test\n";
  std::ofstream(dir + "/unsynced") << "another boot";
  std::filesystem::copy(dir, dir + ".reset",
                        std::filesystem::copy_options::recursive);
  emptied.clear();
  marks_removed = 0;
  mark_before_index = false;
  auto cas = PackCas::open(dir);
  assert(marks_removed == 4);
  assert(!cas->has(blake3_hash("old")));
  return !mark_before_index;
}

// While this reset removes a leftover, an older plugin's, which does not take
// the directory's lock, resets the cache. Its new cache is not moved away.
void older_reset(const std::string &dir) {
  store(*PackCas::open(dir), "old");
  damage(dir);
  std::filesystem::create_directories(dir + ".reset/left");
  moved_late = &dir;
  auto cas = PackCas::open(dir);
  assert(moved_late == nullptr);
  const bool new_cache_kept = cas->has(blake3_hash("fresh"));
  assert(new_cache_kept);
}

// The name is taken from the cache between an open's create_directories and
// its open of the directory. The open does not fail: it makes a cache at
// the path.
bool renamed_before_open(const std::string &dir) {
  store(*PackCas::open(dir), "old");
  renamed = &dir;
  const bool threw = open_fails(dir);
  return renamed == nullptr && !threw &&
         !PackCas::open(dir)->has(blake3_hash("old"));
}

// The directory's lock is held, and its holder's reset takes the name from
// the cache while this opener waits for it: the rename and the new cache
// are placed at the opener's first try for the lock, which fails as every
// later one would. The wait ends at its next look, with no further try for
// that lock, and the open returns the new cache.
bool wait_ends_at_rename(const std::string &dir) {
  store(*PackCas::open(dir), "old");
  damage(dir);
  moved = &dir;
  count_lock(dir, 1 << 30, 0);
  std::unique_ptr<PackCas> cas;
  try {
    cas = PackCas::open(dir);
  } catch (const std::exception &) {
  }
  // the directory's lock once, and the new cache's writer lock once
  const bool at_once = lock_calls == 2;
  lock_calls = -1;
  return moved == nullptr && at_once && cas && cas->has(blake3_hash("fresh"));
}

// The directory is there and cannot be opened, for a reason that lasts. The
// open throws at the first failure: the two calls are made again only where
// no directory was found.
bool denied_dir_fails(const std::string &dir) {
  denied = &dir;
  denials = 0;
  const bool threw = open_fails(dir);
  denied = nullptr;
  return threw && denials == 1;
}
#endif

} // namespace

#ifdef __linux__
// interposes PackCas's fstat(), under the name the headers give it here.
// The count ends an open that believes the misreport and goes round.
extern "C" __attribute__((visibility("default"))) int
fstat(int fd, struct stat *out) noexcept {
  const int res = static_cast<int>(syscall(SYS_fstat, fd, out));
  if (res == 0 && misreports >= 0 && S_ISDIR(out->st_mode)) {
    assert(++misreports < 100);
    out->st_ino++;
  }
  return res;
}

// interposes PackCas's flock(): open() calls it once the index, the
// directory and the lock file are open, and maps the pack after it. In a
// namespace, so that the name does not hide fcntl.h's struct flock.
namespace interposed {
extern "C" __attribute__((visibility("default"))) int flock(int fd, int op) {
  if (overlap != nullptr) {
    const std::string &dir = *overlap;
    overlap = nullptr;
    assert(replace(dir, 0));
  }
  if (moved != nullptr) {
    const std::string &dir = *moved;
    moved = nullptr;
    std::filesystem::rename(dir, dir + ".reset");
    assert(in_child([&] {
      lock_calls = -1;
      store(*PackCas::open(dir), "fresh");
      return true;
    }));
  }
  struct stat held {};
  const bool is_dir =
      syscall(SYS_fstat, fd, &held) == 0 && S_ISDIR(held.st_mode);
  if (no_dir_lock && is_dir) {
    errno = ENOLCK;
    return -1;
  }
  if (lock_calls >= 0) {
    lock_calls++;
    if (pack_since == 0 && std::filesystem::exists(lock_pack)) {
      pack_since = lock_calls;
    }
    if (lock_plant == 1 && lock_calls == 2) {
      close(open(lock_pack.c_str(), O_WRONLY | O_CREAT, 0600));
    }
    if (lock_plant == 2 && lock_calls == 2) {
      mkdir(lock_pack.c_str(), 0700);
    }
    if (lock_calls <= lock_busy) {
      errno = EWOULDBLOCK;
      return -1;
    }
  }
  const int res = static_cast<int>(syscall(SYS_flock, fd, op));
  if (res == 0 && is_dir) {
    locked_dir = held.st_ino;
  }
  return res;
}
} // namespace interposed

// interposes the calls that flush a directory and remove a mark
extern "C" __attribute__((visibility("default"))) int fsync(int fd) {
  if (moved_late != nullptr) {
    const std::string &dir = *moved_late;
    moved_late = nullptr;
    std::filesystem::rename(dir, dir + ".older");
    assert(in_child([&] {
      store(*PackCas::open(dir), "fresh");
      return true;
    }));
  }
  const int res = static_cast<int>(syscall(SYS_fsync, fd));
  struct stat held {};
  if (res == 0 && syscall(SYS_fstat, fd, &held) == 0 &&
      S_ISDIR(held.st_mode) &&
      syscall(SYS_faccessat, fd, "index", F_OK) != 0) {
    emptied.insert(held.st_ino);
  }
  return res;
}
static void removing(int dir, const char *path) {
  const std::string name = std::filesystem::path(path).filename();
  if (name != "poison" && name != "unsynced") {
    return;
  }
  const std::string parent =
      (std::filesystem::path(path).parent_path() / ".").string();
  struct stat held {};
  if (syscall(SYS_newfstatat, dir, parent.c_str(), &held, 0) == 0) {
    marks_removed++;
    mark_before_index = mark_before_index || !emptied.contains(held.st_ino);
  }
}
extern "C" __attribute__((visibility("default"))) int
unlinkat(int dir, const char *path, int flags) noexcept {
  removing(dir, path);
  if (!lose_new_pack.empty() && std::string_view(path) == "pack.0") {
    assert(syscall(SYS_unlinkat, AT_FDCWD, lose_new_pack.c_str(), 0) == 0);
    lose_new_pack.clear();
  }
  return static_cast<int>(syscall(SYS_unlinkat, dir, path, flags));
}
extern "C" __attribute__((visibility("default"))) int
remove(const char *path) noexcept {
  removing(AT_FDCWD, path);
  const int res =
      static_cast<int>(syscall(SYS_unlinkat, AT_FDCWD, path, 0));
  return res != 0 && errno == EISDIR
             ? static_cast<int>(
                   syscall(SYS_unlinkat, AT_FDCWD, path, AT_REMOVEDIR))
             : res;
}

// interposes PackCas's open(), under the name the headers give it here: the
// one of the cache directory, which follows create_directories
static int opened(const char *path, int flags, va_list args) {
  const mode_t mode = (flags & O_CREAT) != 0 ? va_arg(args, mode_t) : 0;
  if (renamed != nullptr && *renamed == path && (flags & O_DIRECTORY) != 0) {
    const std::string dir = *renamed;
    renamed = nullptr;
    std::filesystem::rename(dir, dir + ".reset");
  }
  if (denied != nullptr && *denied == path && (flags & O_DIRECTORY) != 0 &&
      ++denials < 100) {
    errno = EACCES;
    return -1;
  }
  return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags, mode));
}
extern "C" int open_large(const char *, int, ...) __asm__("open64");
extern "C" int open_large(const char *path, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const int res = opened(path, flags, args);
  va_end(args);
  return res;
}

// interposes PackCas's rename(), under the name the headers give it here:
// the reset's own, of the cache directory
extern "C" __attribute__((visibility("default"))) int
rename(const char *from, const char *to) noexcept {
  struct stat named {};
  const bool looked =
      moving != nullptr && *moving == from && stat(from, &named) == 0;
  const int res =
      static_cast<int>(syscall(SYS_renameat2, AT_FDCWD, from, AT_FDCWD, to, 0));
  if (looked) {
    const std::string &dir = *moving;
    moving = nullptr;
    move_locked = named.st_ino == locked_dir;
    move_whole = res == 0 && !std::filesystem::exists(dir) &&
                 std::filesystem::exists(std::string(to) + "/index/data.mdb");
    assert(in_child([&] {
      store(*PackCas::open(dir), "fresh");
      return true;
    }));
  }
  return res;
}

// interposes the sleep between two of PackCas's tries for the writer lock,
// so that a counted open reaches the end of that wait at once
extern "C" __attribute__((visibility("default"))) int
nanosleep(const struct timespec *req, struct timespec *rem) {
  return lock_calls >= 0 ? 0
                         : static_cast<int>(syscall(SYS_nanosleep, req, rem));
}
#endif

int main(int argc, char **argv) {
  const std::string dir =
      argc > 1 ? argv[1] : make_test_dir("packcas-reset-test");
  alarm(kBound);
  unmapped_generation(dir + "/map");
  // the compaction creates pack.1, with O_TRUNC
  assert(compaction(dir + "/create", false, false, 1));
  // it unlinks pack.0 when it ends
  assert(compaction(dir + "/retire", true, false, 0));
  // and pack.1 when it fails
  assert(compaction(dir + "/fail", true, true, 1));
  // under a regular file no cache can be made
  assert(open_fails(dir + "/fail/lock/cache"));
  assert(stray_pack_removed(dir + "/stray"));
  replaced_named(dir + "/replaced");
  stale_aside_removed(dir + "/stale");
  missing_pack(dir + "/missing");
  assert(not_renamed(dir + "/parent"));
#ifdef __linux__
  missing_new_pack(dir + "/missing-new");
  assert(overlapped_open(dir + "/open", false));
  assert(overlapped_open(dir + "/compacted", true));
  assert(disagreeing_identities(dir + "/identities"));
  // an open that did not get the lock takes it, creates the pack, and
  // gives the lock back
  assert(lock_use(dir + "/creator", 1, false, 3, 3));
  // it does not wait for the lock where the pack is there
  assert(lock_use(dir + "/creator", 1, false, 1, 1));
  // an open that got the lock gives it back once the pack is there
  assert(lock_use(dir + "/winner", 0, false, 2, 2));
  // a wait for the lock ends when its holder has created the pack
  assert(lock_use(dir + "/waiter", 3, true, 2, 0));
  assert(wait_removes_nothing(dir + "/held"));
  assert(wait_keeps_reset(dir + "/other", 2));
  // one call fails, and the directory takes the pack's name at the second,
  // which gets the lock: the create fails after the wait got the lock
  assert(wait_keeps_reset(dir + "/got", 1));
  // the look under the lock; the lock and the rename; the look at the end
  assert(second_finder(dir + "/second"));
  assert(moved_whole(dir + "/moved"));
  assert(move_locked);
  assert(moved_under_open(dir + "/under"));
  assert(reset_wait_ends(dir + "/stopped"));
  assert(not_locked(dir + "/unlocked"));
  const bool index_first = marks_last(dir + "/aside");
  assert(index_first);
  older_reset(dir + "/older");
  assert(renamed_before_open(dir + "/early"));
  assert(wait_ends_at_rename(dir + "/renamed"));
  assert(denied_dir_fails(dir + "/denied"));
#endif
  printf("reset ok\n");
  return 0;
}
