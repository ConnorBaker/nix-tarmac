# The `integration` branch

This branch is upstream `main` (Mic92/nix-tarmac) with this fork's draft pull requests merged into it, one `git merge --no-ff` per head, in the order below, then the follow-up drafts that restore behaviour the earlier integration had. It is what the farm builds and runs; it is not meant to go upstream as a whole.

A stacked draft is merged once, at the top of its stack; the drafts it carries are named in "Carries". When two drafts touch the same lines, the merge of the later one resolves it, and that merge commit's message names the files.

Base `main` commit: `7b58282f9b0d382598b5beddea7325a8fa4fb663`; `dd45a30fd9` (Nix 2.37) is merged on top.

Rows 1 to 42 are the history; "What became of each row" says what of them is still here.

## Merged drafts

| Merge order | Branch | Head sha merged | Draft | Carries | Description |
| --- | --- | --- | --- | --- | --- |
| 1 | `clear-dead-readers` | `2d27a4f4c5560f84c221e12479cfcd8e820d3640` | #31 |  | pack_cas: clear dead readers' slots before each write txn |
| 2 | `is-derivation-file-name` | `d399cd6a11269f54f82416679ca081dd8c37f6c4` | #39 |  | store: check a derivation file name without nix::isDerivation |
| 3 | `open-rereads-generation-under-flock` | `e8a1a51c95a937d39b6411d01da0cd1cf8e9e63e` | #40 |  | pack_cas: read the live generation under the writer flock |
| 4 | `crash-test-kill-after-logged-batches` | `11f0cac4ca41720fb43326f2a78d294cfb259a4d` | #41 |  | tests/crash_test: kill crash_recovery's writers after logged batches |
| 5 | `tests-compare-bytes-read-back` | `d37e48e4e4f369d3d07bbdd63c4148a29723caca` | #42 |  | tests: compare blobs read back with the bytes stored, not their presence |
| 6 | `flake-lock-nixpkgs-89db5ee` | `6a44ecab5a194089ed1c328e01d1940fdc2ef091` | #43 |  | flake.lock: bump nixpkgs to 89db5ee, which packages Nix 2.36 |
| 7 | `compact-keeps-new-pack` | `9ef3ab2a948329d69b56b7e452f100070f1afdee` | #44 |  | pack_cas: keep the new pack when compact()'s flush fails after commit |
| 8 | `store-key-resolved-path` | `cd51176529f0786947e70cea7ab89c4d334c74df` | #45 |  | plugin: key the per-directory store on the resolved path |
| 9 | `gc-keep-set-under-lock` | `8eb5edc6b9d4d54a62fe60c9ae6672517ac010c9` | #46 |  | gc: decide the keep-set under the writer lock |
| 10 | `dir-fsync-before-index` | `13d442fa94f734b17d618f980ec5dddf5f20a5e3` | #47 |  | pack_cas: fsync the directory before an index names a new pack |
| 11 | `root-records-one-transaction` | `3ec6944489800491341b233131f70195f0188458` | #49 |  | tree: write root records a transaction at a time, not a root at a time |
| 12 | `index-data-file-cloexec` | `338f889c3eb04352262ff5e19ccc50134e9c66b0` | #50 |  | pack_cas: set close-on-exec on the index's data file |
| 13 | `model-test-no-sync-wait` | `a99f6805ff426b02d4d462fd9a30744763f14ffd` | #51 |  | tests/model_test: stop waiting for syncs nothing here can observe |
| 14 | `nix-filename-dir-entries` | `20975539ace81110638e76a7633311208357ed1f` | #52 |  | plugin: name directory entries with nix::Filename where Nix does |
| 15 | `tree/root-committed-pieces` | `7cc855c2a98f4b1c78d6b27bd458bcd906e9c45f` | #61 |  | tree: root each committed piece of a large ingest |
| 16 | `tests-watchdog-budget` | `1738f34f41580ddefc76c737c26ab1d83723c956` | #65 |  | tests: end a test after 3400 s of running time, under a watchdog |
| 17 | `tests/count-eval-store-index-flushes` | `88cf8ba9166ca1c42d04674bb9a94c7e82b07a82` | #59 | #55, #57 | tests: count the index flushes of an eval-store write |
| 18 | `fetch-download-archive-to-file` | `ce4a394bb17f789fc16ad40e68e13f1c260d1795` | #68 | #48 | tarmac: write a tarball download to a file before ingesting it |
| 19 | `pack-cas/stale-handle-says-replaced` | `d348870c17cefa8ae8f4ffc38aecf896e09c74b4` | #62 |  | pack_cas: say that the cache was replaced where a stale handle fails |
| 20 | `poison-cache-on-index-flush-failure` | `481345172bf0d9c17740adba13ae6ee978be845b` | #64 | #44, #53, #54, #60, #63 | pack_cas: poison the cache when an index flush fails |
| 21 | `pack-cas-refuse-replaced-cache` | `8523eb3297a3efedef9ea087fc2383eb652d19b2` | #66 | #62 | Refuse writes and valid lookups in a cache a reset replaced |
| 22 | `store-fail-at-exit-after-reset` | `999adaf4baa33a4217a1efbbbe4891f46baa3e03` | #67 | #62 | store: fail at exit when a reset replaced the cache a path came from |
| 23 | `store-boot-marker-unsynced-eval-commits` | `dd7128ec1546b050b8afe7b0a9d0eaf4ca00e332` | #69 | #53, #54, #63 | an eval-only cache commits without a sync, after a marker naming the boot |

#57 and #69 both added `PackCas::commit()`, which is `batch()` since #88. Both are kept: on a system with a boot identity a batch takes #69's path (the marker, no wait for the disk), and without one it takes #57's (the pack synced, the index's meta page not). That choice is G9(c). The union also has these changes, which no single draft has: (a) a failed directory sync or marker write ends the batch the way a failed pack sync does; (b) `batch()` refuses writes on a poisoned handle the way `sync()` does; (d) the directory is synced through the descriptor the packs are opened by, not by path; (e) commit_test runs with and without a boot id; (f) marker_test allows the directory sync before a handle's first unmarked commit; (g) a commit reports a failed flush before a replaced cache.

## Merged follow-ups

Each follow-up is a draft stacked on the draft named, restoring behaviour the earlier integration had.

| Merge order | Branch | Head sha merged | Follow-up | Stacked on | Description |
| --- | --- | --- | --- | --- | --- |
| 24 | `store-refuse-hash-part-after-reset` | `39e66fbe4e1dd6f60ae6a4de665b79fe5ed525fd` | G1 (#71) | #66 | a lookup by hash part refuses a path of a replaced cache; C API check |
| 25 | `tests-pack-fdatasynced-before-index` | `c831d0b6c59d2eccc31c8620b13bf864fbe5ce13` | G3 (#73) | #47 | test: the pack is on disk before an index names it |
| 26 | `pack-cas-keep-cache-other-lmdb-build` | `07af9e33fb1f83393a717c27e35c15b881359335` | G4 (#70) | #54 | an index written by another LMDB build keeps the cache and names the remedy |
| 27 | `one-cache-check-symlinked-reset` | `26d22389cc324ebc09f6b38bc9cbb82d418631b0` | G6 (#72) | #45 | one-cache: a symlinked cache reset during the run |
| 28 | - | `69dfff33bdcb79d1f58d5bb5cf2f2c6bcee297ab` | G2 (first tip) | #64 | a reset says why; superseded by merges 32 and 38 |
| 29 | - | `18cab94d1ff6f66b4fb803f034c09b2f0dfc5083` | G8 (first tip) | #69 | every cache commits without a sync behind the boot marker; superseded by merge 39 |
| 30 | `readme-one-handle-per-cache` | `00efd15ea598eac774c16a2ac77c1bba0c88ac92` | G11 (#75) | #45 | README: when two paths to a cache share one handle |
| 31 | `tests-cloexec-after-compaction` | `8b3567579fe4f7409393341a865d3982151ba0a9` | G14 (#74) | #50 | cloexec_test probes once a compaction has mapped its pack |
| 32 | - | `b89bb41b64612b3fb78f5bffdb04de70263d5c38` | G2 (second tip) | #64 | superseded by merge 38 |
| 33 | `store-keep-failing-status-at-exit` | `1bf2ae2a66f66b5039896ad8bcca155d87e4a748` | G5 (#76) | merge of #71 into #67 | the exit check keeps a failing process's status |
| 34 | - | `fb0e5353579ce7254b42ff0e67a73ba163873319` | G10 (first tip) | #63 | superseded by merge 37 |
| 35 | - | `ff8dd713b203b21eea5c157471b17d36ddfe3584` | G9(e), G9(f) | - | test glue: commit_test and marker_test count as the union commits |
| 36 | `tests-eval-store-count-under-boot-marker` | `d98cf516be5e7f3427906c1711c90af330afc114` | G16 (#78) | merge of #69 into #59 | eval-store counts no index flush per object behind the boot marker |
| 37 | `pack-cas-open-symlinked-cache-dir` | `94959536cd5a701deb88776429b9507c9d06ad00` | G10 (#77) | #63 | open() opens the directory a symlinked cache path names, retrying the resolve while a reset races it |
| 38 | `pack-cas-say-why-reset-drops-cache` | `3984f139c6d72eed701f147508cd16aaffe5ad59` | G2 (#79) | #64 | a reset says why, on stderr and in the system log; a failed poison step is logged; the `tests-clang` check |
| 39 | `store-commit-without-sync-every-cache` | `20ef6acb29a7af432380829bd80ee9ce58013fb9` | G8 (#80) | #69 | every cache commits without a sync behind the boot marker |
| 40 | - | `1bb5597caebfc33c4b45d8257048917b01ef192f` | G9(e) | - | test glue: commit_test hides the boot id to run #57's count |
| 41 | - | `c981b8819f02c4b7c1f7c2783d4deb3eb1374b80` | - | - | tests-clang builds with Clang 22 (llvmPackages_22), as the earlier integration's check did |
| 42 | `store-sync-marker-on-close` | `8a811823701a5764f113a57d20f2e9a496a882e1` | G17 (#81) | #80 | a sync() without a batch, and every close, syncs and removes a marker of this boot that a killed writer left |

Rows 35, 40 and 41 are commits of the union, not merges. So is `78733c242552e4ecf8c03069af6f8c1ce5e6ca57`, G9(d), made after merge 23. G9(a), (b), (c) and (g) are in merge 23's resolution.

Where a follow-up's later tip does not descend from its earlier one, the merge of the later tip resolves to the earlier merge's result plus the difference between the two tips.

Deliberate changes from the earlier integration: an opener without a boot identity that finds a marker throws and leaves the cache (#69, G8), where the earlier integration reset it, because a reset there could remove a store that another process is using. The open-path resolve is retried while a reset races it (G10), where the earlier integration's `cache_key` threw.

## Deploy effects

When the hosts switch, and also when they roll back, end the running evaluators and restart the daemon: a process with an older plugin should not use a cache beside one with this. Older plugins trust a marker before it is on disk, and make a missing pack again, empty.

The merge of 2026-12-25 changes the following:
- A due collection (once a day) waits for the writer lock even if nothing has expired. While it runs, other processes cannot open the cache or write to it; the walk over the kept trees is now part of that.
- A large tarball is one batch: until it is committed, other processes cannot open the cache or write to it. The download is not part of that.
- A marker that a killed process left as `unsynced.new` resets its cache at the next boot, unless a handle closed or synced the cache in between.
- A program that uses Nix through its C API and does not load libnixfetchers itself gets no Tarmac (since main's Nix 2.37 support). It prints `nix-tarmac: failed to load '.../nix-tarmac.so': ... undefined symbol ... falling back to the builtin fetcher` and goes on; opening a `tarmac://` store then fails with `don't know how to open Nix store with scheme 'tarmac'`.

Deploying this branch over the earlier integration changes the following on the farm:
- An empty boot marker now resets its cache, where the earlier integration kept the cache. G8 writes the marker by rename, so new code never leaves one empty; an old cache holding one resets once.
- Commits without a boot identity no longer flush the index's meta page (#57's form). Linux hosts have a boot identity and take the marker path.
- Directories that an earlier reset left as `<dir>.reset.<pid>.<time>` are no longer swept (#63 removes only its own `<dir>.reset`). Remove them by hand once after deploy.
- The fetcher's cache key is now "tarmac2" (upstream main), so each tarball is downloaded again once. A zip now has Nix's narHash: a lock entry that the older plugin wrote for a zip with executables or symlinks has to be updated. `fetchTree` also gives `lastModified`.
- A cache that cannot be renamed (a mount point, a parent that is not writable) is not emptied in place; the earlier integration did not do so either. After damage, or a power cut or a reboot with the boot marker there, every open fails until somebody removes the directory, or what is in it, while no process uses it.
- A tarball download is written to a file before it is ingested (#68), so the transfer no longer overlaps the ingest.

## Merged bundles

Merged on 2026-12-25. The branch's own commits before them are on the boot marker, resets and missing packs; those after them join the bundles with these. Where a bundle and its source draft differ, the bundle's form is the one here.

| Merge order | Branch | Head sha merged | Bundle | Carries |
| --- | --- | --- | --- | --- |
| 43 | `bundle-small-fixes` | `72adb65b93f310e6ba0d704284a3764b680de7af` | #86 | #31 #41 #42 #45 #48 #50 #75 |
| 44 | `bundle-fetch-tree-check` | `a5a4cd63f4cab5b6e94af7ef120175b3b788a6bd` | #87 | #43 #55 |
| 45 | `bundle-write-batch` | `92f88d396326a7ebebdc2f44ba7b381a51887f57` | #88 | #44 #47 #57 #60 #61 |
| 46 | `bundle-gc-lock` | `01b077fa81c7b56031fb902c8b270993b541f410` | #89 | #40 #46 #49 |

## What became of each row

| Rows | Source | Now | Why |
| --- | --- | --- | --- |
| rows 1, 4, 5, 12 | #31 #41 #42 #50 | replaced by #86 | same behaviour, less code; the dead-reader and close-on-exec tests stay |
| rows 8, 30 | #45 #75 | replaced by #86 | one map by the resolved directory. What is at a cache's path and is no directory is an error, no longer replaced |
| row 18 (its #48) | #48 | stays | the download goes to a file first (#68), which reports the download's error as #86 does |
| row 6 | #43 | replaced by #87 | a newer nixpkgs |
| row 17 (its #55) | #55 | replaced by #87 | `fetch-tree` runs under every Nix; the warm read and the listings stay as `fetch-tree-warm` |
| rows 2, 14 | #39 #52 | replaced by main | main has both; `readTree` still refuses a bad name |
| rows 7, 10 | #44 #47 | replaced by #88 | same behaviour; here the directory's descriptor is also the one the marker and the resets use |
| row 15 | #61 | replaced by #88 | an ingest is one batch: no pieces, so nothing to root in between; its test went. A large ingest holds the writer lock to its end |
| row 20 (its #60) | #60 | changed by #88 | a batch that fails is dropped, also where its caller had opened it |
| rows 17 (its #57), 36 | #57 #78 | changed by #88 | `batch()` instead of `commit()`; the tests count the same flushes |
| rows 23, 39, 42 | #69 #80 #81 | changed | a `batch()` takes the marker's path; a fetch ends in `sync()`, which makes no marker; the marker's name is proven before it is trusted |
| row 3 | #40 | replaced by #89 | same behaviour; its test stays |
| row 9 | #46 | changed by #89 | the keep-set is decided in the batch that sweeps. A due pass (once a day) takes the writer lock even if nothing has expired; that test went |
| row 11 | #49 | replaced by #89 | touched roots in one transaction; broken roots go in the sweep's |
| rows 20, 28, 32, 38 | #53 #54 #63 #64 #79 | changed | a failed flush of the pack marks the cache too; a cache is reset only by a rename, never emptied in place, and loses its index first; a missing pack is damage |
| rows 19, 21, 22, 33 | #62 #66 #67 #76 | stay | - |
| row 24 | #71 | changed by main | the plugin is no longer linked against Nix's libraries, so a C API client has to load libnixfetchers itself, as the check's client now does; see "Deploy effects" |
| rows 13, 16, 17, 18, 25, 26, 27, 31, 37 | #51 #65 #59 #68 #73 #70 #72 #74 #77 | stay | - |
| rows 35, 40, 41 | glue | stay | - |
| rows 29, 34 | - | - | superseded before |

## Not merged

- #90 (do not hold the writer lock while downloading) and #91 (resets), drafts: not decided. #68 does #90's job here; its commit 41aa051d4 is taken.
- G11b (the README sentence on a bind mount of a cache): held by the boundary.
- G7 (plugin-git check under the git-pinned Nix): waits on upstream's nix-git bump.

Dropped from the earlier integration: `nix-git-re2c` (#43's nixpkgs gives nix-expr re2c).

`maintainers/integration-status.sh [remote]` compares each row with the remote: branch head, and whether that head is merged here.
