// TreeStore::batch(): the batch is committed and the writer lock released
// as by sync(). Without a boot identity the index is flushed once: its meta
// page is left to a later flush. With one the commit waits for no disk,
// after the marker that names the boot (marker_test).
#include "test_tmp.hpp"

#include "tree.hpp"

#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

#include <cassert>
#include <cstdarg>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef __linux__
#include <sys/mman.h>
#include <sys/syscall.h>

const char *const kBootId = "/proc/sys/kernel/random/boot_id";
// open() of kBootId fails, as on a system without procfs
static bool hide_boot = false;

// interposed: the pack's syncs, liblmdb's synchronous index flushes, and
// how many pack syncs had been made when the index was last flushed
static unsigned pack_syncs = 0;
static unsigned index_flushes = 0;
static unsigned pack_syncs_at_flush = 0;
extern "C" __attribute__((visibility("default"))) int fdatasync(int fd) {
  pack_syncs++;
  return static_cast<int>(syscall(SYS_fdatasync, fd));
}
extern "C" __attribute__((visibility("default"))) int
msync(void *addr, size_t len, int flags) {
  if ((flags & MS_SYNC) != 0) {
    index_flushes++;
    pack_syncs_at_flush = pack_syncs;
  }
  return static_cast<int>(syscall(SYS_msync, addr, len, flags));
}

// interposes PackCas's open(), under the name the headers give it here
extern "C" int open_large(const char *, int, ...) __asm__("open64");
extern "C" int open_large(const char *path, int flags, ...) {
  va_list args;
  va_start(args, flags);
  const mode_t mode = (flags & O_CREAT) != 0 ? va_arg(args, mode_t) : 0;
  va_end(args);
  if (hide_boot && strcmp(path, kBootId) == 0) {
    errno = ENOENT;
    return -1;
  }
  return static_cast<int>(syscall(SYS_openat, AT_FDCWD, path, flags, mode));
}
#endif

// one TreeStore::batch() of a batch that holds a blob and a touch, in a
// cache that a sync() made before
static void commit_once(const std::string &dir, bool boot) {
  TreeStore store(PackCas::open(dir), TreeStore::kDefaultTtl,
                  TreeStore::kDefaultGcInterval, TreeStore::Duration(0));
  const std::string root = store.putTree({});
  // a root stamped at the epoch: a touch shows whatever the clock reads
  store.cas().meta_put("R" + root, std::string(8, '\0'));
  store.sync();
  store.touchRoot(root); // pending until the next commit
  (void)store.putBlob("opens a batch");
#ifdef __linux__
  const unsigned pack = pack_syncs;
  const unsigned index = index_flushes;
#endif
  store.batch([] {});
  store.batch([] {}); // no batch is open: nothing to do
#ifdef __linux__
  if (boot) {
    // the commit waits for no disk, after the marker that names the boot:
    // neither pack nor index is flushed (marker_test)
    assert(pack_syncs == pack);
    assert(index_flushes == index);
  } else {
    // the pack is synced before the index flush that names its bytes, and
    // the index is flushed once: the touch joined the batch, none is forced
    assert(pack_syncs == pack + 1);
    assert(pack_syncs_at_flush == pack + 1);
    assert(index_flushes == index + 1);
  }
#else
  (void)boot;
#endif
  assert(store.roots_info().at(0).last_access != 0);
  const int lock = open((dir + "/lock").c_str(), O_RDWR);
  assert(lock >= 0 && flock(lock, LOCK_EX | LOCK_NB) == 0); // released
  close(lock);
}

int main(int argc, char **argv) {
  std::string dir = argc > 1 ? argv[1] : make_test_dir("packcas-commit-test");
#ifdef __linux__
  // procfs names the boot, as in the build sandbox
  assert(access(kBootId, R_OK) == 0);
  commit_once(dir + "/boot", true);
  hide_boot = true;
  commit_once(dir + "/no-boot", false);
  hide_boot = false;
#else
  commit_once(dir, false);
#endif
  printf("commit test ok\n");
  return 0;
}
