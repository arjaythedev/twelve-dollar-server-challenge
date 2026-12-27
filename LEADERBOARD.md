# Leaderboard

Every submission, scored on the same box with the same load test. New PRs are benchmarked as they come in and
added here, so this is the only leaderboard.

**The machine.** A **Synteq 1 vCPU / 2 GB VPS** (KVM, Xeon Platinum 8260 @ 2.4 GHz with AVX-512, 1,967 MB RAM, no
swap, Ubuntu 24.04, kernel 6.8), stock: no UFW (so no conntrack table) and no kernel tuning.

**How each entry is scored.** Built from source with its own install.sh (root) / build.sh (user `deploy`), started by
systemd as `deploy` with LimitNOFILE=65535 and CAP_NET_BIND_SERVICE on a fresh copy of the seed, and checked with the
42-check test suite before any load. Load comes from separate 16-core load generators in the same datacenter (0.25 ms
RTT) running the `bench/load.js` user model (feed → think → post → think → 15 % like, 2 % post). Search: 2-minute probes
doubling, then bisecting to ~5 %, then a 5-minute hold, stepping down 5 % until one passes. **Score = most users that
passed a 5-minute hold** with p95 < 500 ms, p99 < 1 s, errors < 1 %. Every probe restarts the app on a fresh database.

**Commits scored.** Each PR's head at the time of its run. zig-iouring-marler8997 #125 was updated afterwards, and
its merged code is newer than what was scored (`a08923d`). go-epoll-MegaPanchamZ is scored at its follow-up PR #144
(`e66a931`, not merged yet); its earlier #72 run (`9df7449`) held 165,000. c-iouring-meros is scored at its follow-up PR #199 (`097ef9b`, not
merged yet); its merged #137 code (`b2a5207`) held 235,000. fsharp-kestrel-delneg is scored at its follow-up PR #201
(`a8bf27f`); its earlier #142 run (`45ebea5`) held 260,000. c-iouring-moneebullah25 is scored at its follow-up PR
#244 (`aad9c34`); its #228 run (`f07f17f`) held 228,000, its #203 run (`3f0c2c1`) 230,000 and its earlier #156 run
(`065c235`) 209,000. v-epoll-i098
is scored at its follow-up PR #191 (`47a4cbb`); its earlier #113 run held 100,000. crystal-rayo-faustinoaq is scored at
its follow-up PR #218 (`15b3d62`); its earlier #202 run (`cc1105c`) held 60,000 (it refused connections past ~60k at
30 % CPU). asm-epoll-HauLTCE is scored at its follow-up PR #207
(`d273c86`); its earlier #130 run (`8c3c277`) held 120,000. ada-native-visseranalytics is scored at its follow-up PR
#237 (`7ce1623`, the same code as #216's `ee683db`; 260,000 and 280,000 failed the 2-minute probe on p99 at 0 % errors);
its #229 run (`f0fb733`) held 232,000, its #216 run (`ee683db`) and #211 run (`7ff01df`) 270,000, its #223 run
(`5eebfe2`) 257,000 and its earlier #198 run (`bb6aee1`) 226,000. dexlang-iouring-ensamuel7 is scored at its follow-up PR #251
(`c53ff1f`); its #236 run (`9ed9f2e`) held 157,000, its #226 run (`a343a03`) held 140,000 and its earlier #205 run (`6271ee8`) held 133,000. c-iouring-shivanshthapliyal is scored at its follow-up PR
#250 (`051f03c`); its #230 run (`b32c4ee`) held 270,000 and its earlier #214 run (`9844f31`) held 238,000. sql-sqlite3cli-public is scored at its follow-up PR
#232 (`1319a07`); its earlier #219 run (`3f7cab9`) held 6,000. c-iouring-pavlyhalim is scored at its follow-up PR #245
(`7387a31`); its earlier #233 run (`3f5c305`) held 270,000. Its later follow-up #278 (`088cc44`, `db.h` tuning; held,
not merged: it didn't beat the merged row) scored 290,000 (27,513 req/s, p95 78 / p99 345 ms, 0 err, 87 % CPU, 28 µs/req,
654 MB, 2026-11-02; 300,000 failed the 2-minute probe on p99 4.0 s). rust-iouring-kensac is scored at its follow-up PR #264
(`4298101`, merged 2026-11-04 as the same folder rebased to `e69dbb6`); its earlier merged #248 code (`3bd2352`, merged as rebased `551ff3a`) held 270,000 and its
#247 run (`d42783b`) 257,000. Its later follow-up #634 by nelsonramosua (`d5e257e`, oldest-first ready queue, 10 ms
write window, read-only `users` page walk for author lookups; held, not merged: it didn't beat the merged row) scored
247,000 (23,870 req/s, p95 33.0 / p99 184.3 ms, 0 err, 71 % CPU, 27 µs/req, 1,026 MB, 2026-12-21; 260,000 passed 2 min
but failed 5 min on p95/p99 585 ms / 1.82 s). php-symfony-gnugat is scored at its follow-up PR #338 (`9c22b83`); its
merged #256 code (`4a11a5d`) held 18,500 and its earlier #136 run (`48e3783`) 15,500. mojo-iouring-oh-meh is scored at its follow-up PR #257 (`a9df151`); its merged
#224 code (`ef45beb`) held 280,000, and its earlier #224 runs held 280,000 (`29024f3`) and 290,000 (`1f4eb0b`). Its later follow-up #319 (`396de83`, bounded reads after a burst;
held, not merged: it didn't beat the merged row) scored 280,000 (26,667 req/s, p95 206 / p99 812 ms, 0 err, 84 % CPU,
28 µs/req, 676 MB, 2026-11-05; 290,000 failed the 2-minute probe on p99 1.21 s). Re-run at #319's newer head `3e15bc5`
(group commit, per-feed-position B-tree cursors, 2026-12-13): 300,000 (28,417 req/s, p95 71.6 / p99 519 ms, 0 err, 83 % CPU,
26 µs/req, 1,534 MB; 310,000 failed the 2-minute probe on p99 1.28 s), still not above 304,000, so not merged.
java-jdkhttpserver-razorree is scored at its follow-up PR #262 (`d1268e6`); its merged #209 code (`89e75e0`) held 38,000
(0.89 % dropped writes below full CPU) and its earlier #209 run (`d2286fa`) 9,500. rust-native-M3M0KA is scored at
#265 (`412c71a`), which replaces its closed #222; the #222 run (`13151f2`) held 135,000. rust-native-scooter1337 is scored at its follow-up PR #267 (`908ea75`); its
earlier #238 run (`9cbd120`) held 210,000. wat-wasmedge-delneg is scored at its follow-up PR #288 (`a5c516a`);
its earlier #288 run (`df9da40`) and merged #272 code (`7792fa9`) held 200,000, its earlier #272 runs 247,000 (`c193a82`)
and 270,000 (`f220565`), and its #259 code (`48942ac`) 60,000.
wat-sqlite-ext-delneg is scored at its follow-up PR #466 (`9f62209`, io_uring fixed-file accepts with no fd per
connection); its merged #445 code (`1cfb96a`) held 71,000 at the fd limit (0.93 % connect timeouts, 96 % CPU).
lean-verified-soonhokong is scored at #286 (`e7acdcc`, merged), which replaces its closed #271; the earlier #286 runs
held 290,000 (`6d5b097`) and 280,000 (`fe89683`, `307205a`), and the #271 run (`30d259c`) 290,000. c-iouring-unorig-username is scored at its follow-up PR #290 (`97d0470`); its earlier #184 run (`e157f0c`) held
250,000. kotlin-trikeshed-jnorthrup is scored at its follow-up PR #298 (`61ddd97`); its merged #128 code (`2fb010a`) held
175,000 and its earlier #128 run (`87b974c`) 71,000. c-iouring-fajarreza-gif #302 is scored at `87b9134` (merged); its
earlier runs held 144,000 (`00d6c13`), 108,000 (`81d94f1`), 95,000 (`df2f032`), 115,000 (`4845c30`), 64,000 (`d7a2e70`) and 71,000 (`1441393`, fd cap).
java-nio-stohirov keeps its merged #88 row (102,000); its follow-up PR #303 (`bf4ef5f`, io_uring + SQLite B-tree reads;
held, not merged: open copies question, see the rule flags) scored 195,000 (19,187 req/s, p95 12.6 / p99 98.5 ms, 0 err,
60 % CPU, 29 µs/req, 1,249 MB, 2026-11-04; 200,000 failed the 2-minute probe on p99 6.1 s). rust-iouring-tbsvttr is scored at its follow-up PR #323
(`53cf87c`, merged); its merged #313 code (`bfc4be0`) held 250,000 and its earlier #313 run (`7effd5c`) 71,000.
rust-iouring-not-my-segfault is scored at its follow-up PR #401 (`4881ff1`, merged); its merged #356 code (`f53ec18`) held
220,000. Its later follow-up #426 (`dffecfb`, ring-0 work-based waits, PGO removed; held, not merged: it didn't beat the
merged row) scored 250,000 (24,097 req/s, p95 102.5 / p99 493.6 ms, 0 err, 79 % CPU, 30 µs/req, 1,305 MB, 2026-11-13;
260,000 failed the 2-minute probe on p99 1.12 s). c-iouring-PROGABBOMALA is scored at its follow-up PR #430 (`24a47f4`, merged); its merged #406 code (`740ab89`)
held 250,000 and its merged #399 code (`bab1010`) 220,000. Its later follow-up #439 (`7d8b606`, checkpoint policy rework;
held, not merged: it didn't beat the merged row) scored 230,000 (22,383 req/s, p95 10.5 / p99 34.0 ms, 0 err, 63 % CPU,
26 µs/req, 674 MB, 2026-11-14; 240,000 failed the 2-minute probe on p99 1.39 s); its next commit `3be2728` (log restarts
spaced by hold length) scored 280,000 (26,693 req/s, p95 197.6 / p99 539.9 ms, 0 err, 76 % CPU, 26 µs/req, 860 MB,
2026-11-14; 290,000 failed the 2-minute probe on p99 2.03 s), the same as the merged row, so it isn't merged either; its
next commit `2e1163d` (512 answers per pass, newest waiting requests first in a backlog) scored 270,000 (25,871 req/s,
p95 20.4 / p99 122.6 ms, 0 err, 72 % CPU, 25 µs/req, 1,041 MB, 2026-11-16; 280,000 failed the 2-minute probe on p99
2.09 s), below the merged row, so it isn't merged either. asm-raw-StefanoC90 is scored at its follow-up PR #431 (`8b2c9f2`, merged); its merged
#414 code (`7c9e722`, thread per connection behind Nginx) held 24,000. zig-iouring-harshitkhandelwal208 is scored at
its follow-up PR #460 (`b118b95`, merged: 8 io_uring rings, SQLite B-tree cursor reads, #264's shim credited, PGO
profile recorded on the box; that step fell back to the plain Zig build on the box, so it was scored without PGO;
its earlier `122da96` held 260,000 and `7c2ebfb` 219,000); its first merged #454 code (`ede8d01`) held 65,000
(connection-capped, see ᶜ). Its later follow-up #488 (`4b2fc29`; held, not merged: it didn't beat the merged row)
scored 219,000, its next commit `68c90b7` 270,000 and `4ba3152` 257,000 (see ᶜ). java-nio-giandinhthai is scored at its
follow-up PR #575 (`e9e09a5`, merged: 10 ms write window, ring creation retried); its merged #574 code (`e14f105`,
writer-thread passive checkpoints, rings set up at start) held 175,000, its merged #565 code
(`3f673cd`, raw io_uring with fixed-file slots, SQLite B-tree cursor reads) held 172,000, its merged #561
code (`b796c05`, stops accepting just below the fd limit) held 100,000 and its #560 code (`dba62f1`) 71,000 at the fd
limit (0.93 % connect timeouts, see ᶠ). Its later follow-up #579 (`5f64852`, feed reads step to the previous row;
held, not merged: it tied the merged row) also held 200,000 (19,633 req/s, p95 92.8 / p99 699.3 ms, 0 err, 72 % CPU,
34 µs/req, 936 MB, 2026-12-07). julia-iouring_btree-amanica is scored at its follow-up PR #608 (`67ad5af`, merged:
checkpoint tail hold only once the WAL reaches 16,384 frames, rings opened at startup); its merged #573 code
(`f208587`, 20 ms write window, `unix-excl` VFS, nice-19 checkpoint thread) held 266,000, its earlier #573 commit
(`064cade`) 270,000 and its merged #572 code (`416ac19`) 210,000. Earlier commits of #608 scored below the #573 row and
weren't merged: `92eb652` (opt-in WAL write-back kick and pre-opened rings, both off by default) held 253,000 (24,377 req/s,
p95 46.2 / p99 325.0 ms, 0 err, 73 % CPU, 27 µs/req, 1,137 MB, 2026-12-10; 266,000 failed the 5-minute hold on 55 %
connection-refused errors); its next commit `b95afc8` (rings opened at startup) held 230,000 (22,350 req/s, p95 23.3 /
p99 366.2 ms, 0 err, 68 % CPU, 28 µs/req, 751 MB, 2026-12-10; 240,000 failed the 2-minute probe on p99, 1.04 s), also
below the merged row, so still not merged; its next commit `76a296c` (optional feed-tail and listener options, off by
default) held 250,000 (24,106 req/s, p95 65.5 / p99 474.4 ms, 0 err, 76 % CPU, 29 µs/req, 1,095 MB, 2026-12-12; 260,000
failed the 2-minute probe on p99, 1.35 s). Its later follow-up #614 (`fb69c08`, buffered WAL-write VFS shim, SQLite
built `-march=x86-64-v3` with a bigger lookaside; held, not merged: it scored below the merged row) held 230,000
(22,325 req/s, p95 26.7 / p99 933.2 ms, 0 err, 72 % CPU, 30 µs/req, 806 MB, 2026-12-13; 240,000 failed the 2-minute
probe on p99, 2.03 s); its next commit `89feb6d` (WAL-write shim off by default, SQLite back to `-O2`) held 238,000
(23,047 req/s, p95 43.6 / p99 438.1 ms, 0 err, 73 % CPU, 29 µs/req, 811 MB, 2026-12-16; 250,000 failed the 5-minute
hold on p99, 4.72 s), also below the merged row, so still not merged; its next commit `d0e1469` (one-pass header
parser) held 260,000 (24,941 req/s, p95 214.0 / p99 442.5 ms, 0 err, 85 % CPU, 31 µs/req, 910 MB, 2026-12-17; 270,000
failed the 2-minute probe on p99, 1.20 s), still below the merged row, so not merged. c-epoll-festoinc is scored at
its follow-up PR #578 (`3d28dbd`, merged: batched writes, two-phase checkpoint, PGO trained on the box); its merged #577
code (`e2f113a`) held 147,000 and its merged #542 code 135,000. Its later follow-up #581 (`61b0254`, 4 workers with
4 SO_REUSEPORT listeners each; held, not merged: it scored below the merged row) held 200,000 (19,621 req/s, p95 151.1 /
p99 474.4 ms, 0 err, 87 % CPU, 41 µs/req, 740 MB, 2026-12-07); re-run at its new head `0c91f10` (3 workers, GET fast
path; also held, not merged) it held 200,000 again (19,373 req/s, p95 108.8 / p99 214.0 ms, 0.20 % err, 74 % CPU,
36 µs/req, 968 MB, 2026-12-07).

**Re-runs.** The first submissions (#2–#29) were scored on a DigitalOcean $12 droplet, which is about 2× slower for
CPU-bound servers, so those numbers aren't comparable. All of them have now been re-run on this box (finished
2026-10-27). The old numbers are in [`benchmarks/batch-1.md`](benchmarks/batch-1.md).

## Results

CPU % and µs/request are the app's own cgroup over the scored hold (µs = app CPU time ÷ requests). RAM = app cgroup peak.

| # | Submission | PR | Language | Users held 5 min | req/s | p95 ms | p99 ms | err % | CPU % | µs/req | RAM MB | Scored |
|---|---|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---|
| 1 | ficshscript-iouring-32bitx64bit | #621 | FicshScript (io_uring, SQLite B-tree reads) | **320,000** ᵜ | 30,062 | 35.7 | 742.3 | 0.00 | 79 | 23 | 811 | 2026-12-17 |
| 2 | rust-iouring-kensac | #264 | Rust (io_uring, SQLite B-tree reads) | **310,000** | 29,284 | 62 | 190 | 0.00 | 82 | 25 | 1,114 | 2026-11-02 |
| 2 | fsharp-uring-delneg | #437 | F# (.NET 11, io_uring, SQLite B-tree reads) | **310,000** ᴱ | 29,243 | 35.7 | 483.9 | 0.00 | 83 | 25 | 823 | 2026-11-18 |
| 4 | mojo-iouring-oh-meh | #257 | Mojo (io_uring, SQLite B-tree reads) | **304,000** | 28,705 | 159 | 545 | 0.00 | 82 | 26 | 726 | 2026-11-01 |
| 4 | holyphp-io-uring-elifoxcoder | #640 | HolyPHP (io_uring, SQLite B-tree reads) | **304,000** ᵘ | 28,674 | 274.4 | 620.6 | 0.00 | 79 | 25 | 867 | 2026-12-22 |
| 6 | rust-iouring-rkkautsar | #355 | Rust (io_uring, SQLite B-tree reads) | **300,000** ᴿ | 28,417 | 107.7 | 345.0 | 0.00 | 96 | 30 | 1,159 | 2026-11-09 |
| 6 | swift-iouring-akbashev | #376 | Swift (io_uring, SQLite B-tree reads) | **300,000** ᴬ | 28,183 | 112.1 | 942.5 | 0.00 | 92 | 29 | 1,240 | 2026-11-09 |
| 6 | c-iouring-jowinjestine | #486 | C (io_uring, SQLite B-tree reads) | **300,000** ᴸ | 28,394 | 199.6 | 425.2 | 0.00 | 83 | 26 | 1,503 | 2026-11-17 |
| 6 | nish-std-amritk | #607 | Nish (TypeScript subset → LLVM native, io_uring, SQLite B-tree reads, PGO) | **300,000** ᶲ | 28,460 | 26.2 | 168.5 | 0.00 | 72 | 23 | 876 | 2026-12-13 |
| 10 | c-iouring-pavlyhalim | #245 | C (io_uring, SQLite B-tree reads) | **295,000** | 28,013 | 28 | 117 | 0.00 | 81 | 26 | 1,536 | 2026-11-01 |
| 10 | cpp-io_uring-0329-at | #526 | C++ (io_uring, SQLite B-tree reads) | **295,000** ᴹ | 28,011 | 21.1 | 178.9 | 0.00 | 74 | 24 | 1,135 | 2026-11-30 |
| 12 | rust-native-scooter1337 | #267 | Rust (io_uring, SQLite B-tree reads) | **290,000** | 27,580 | 26.5 | 514 | 0.00 | 80 | 26 | 1,035 | 2026-11-02 |
| 12 | objc-uring-delneg | #326 | Objective-C (GNUstep, io_uring, SQLite B-tree reads) | **290,000** ᵋ | 27,547 | 43 | 614 | 0.00 | 81 | 26 | 658 | 2026-11-06 |
| 14 | lean-derive-hargup | #153 | Lean 4 (generated C, io_uring) | **280,000** | 26,683 | 141 | 316 | 0.00 | 92 | 31 | 836 | 2026-10-28 |
| 14 | c-iouring-unorig-username | #290 | C (io_uring, SQLite B-tree reads) | **280,000** ᴺ | 26,688 | 56.4 | 713 | 0.00 | 78 | 26 | 1,357 | 2026-11-03 |
| 14 | csharp-kestrel-btree-mbobka | #317 | C# (.NET 10 ReadyToRun, Kestrel host, io_uring, SQLite B-tree reads) | **280,000** | 26,686 | 190 | 385 | 0.00 | 83 | 28 | 854 | 2026-11-05 |
| 14 | asm-btree-ninhnv | #388 | x86-64 asm (NASM, io_uring, SQLite B-tree reads) | **280,000** ᴮ | 26,699 | 195.7 | 396.6 | 0.00 | 82 | 28 | 794 | 2026-11-10 |
| 14 | c-uring-willwang | #403 | C (io_uring, SQLite B-tree reads) | **280,000** ᵁ | 26,747 | 33.0 | 146.6 | 0.00 | 82 | 28 | 1,485 | 2026-11-12 |
| 14 | c-iouring-PROGABBOMALA | #430 | C (io_uring, SQLite B-tree reads) | **280,000** | 26,712 | 151.1 | 479.1 | 0.00 | 78 | 26 | 1,550 | 2026-11-14 |
| 14 | zig-iouring-harshitkhandelwal208 | #460 | Zig (io_uring, SQLite B-tree reads) | **280,000** | 26,674 | 114.3 | 369.9 | 0.00 | 90 | 30 | 910 | 2026-11-16 |
| 14 | go-iouring-DblD | #498 | Go (io_uring, SQLite B-tree reads) | **280,000** ᵉ | 26,707 | 32.0 | 803.8 | 0.00 | 80 | 27 | 738 | 2026-11-17 |
| 22 | c-iouring-shivanshthapliyal | #250 | C (io_uring, SQLite B-tree reads) | **276,000** | 26,403 | 23 | 147 | 0.00 | 77 | 26 | 638 | 2026-11-01 |
| 22 | go-iouring-huykn | #369 | Go (io_uring, SQLite B-tree reads) | **276,000** ⁿ | 26,338 | 95.6 | 578.8 | 0.00 | 93 | 32 | 933 | 2026-11-09 |
| 24 | c-iouring-public | #158 | C (io_uring, SQLite B-tree reads) | **275,000** ᵇ | 26,227 | 128 | 672 | 0.00 | 80 | 28 | 625 | 2026-10-31 |
| 25 | crystal-epoll-faustinoaq | #193 | Crystal (io_uring) | **270,000** | 25,693 | 348 | 879 | 0.00 | 92 | 32 | 1,160 | 2026-10-29 |
| 25 | lexlean-iouring-humuhumu33 | #287 | C (LexLean/Lean 4-generated core, io_uring, SQLite B-tree reads) | **270,000** | 25,873 | 40.2 | 206 | 0.00 | 78 | 27 | 1,067 | 2026-11-03 |
| 25 | goose-iouring-ahmadsh2007 | #291 | Goose (compiles to C, io_uring, SQLite B-tree reads) | **270,000** ᴳ | 25,770 | 261 | 906 | 0.00 | 79 | 28 | 1,106 | 2026-11-04 |
| 25 | lean-verified-soonhokong | #286 | Lean 4 (verified handlers, io_uring, SQLite B-tree reads) | **270,000** | 25,856 | 40.2 | 282.8 | 0.00 | 74 | 26 | 954 | 2026-11-05 |
| 25 | rust-iouring-tbsvttr | #323 | Rust (io_uring, SQLite B-tree reads) | **270,000** ᵟ | 25,818 | 97.5 | 294.2 | 0.00 | 81 | 28 | 1,307 | 2026-11-05 |
| 25 | fortran-iouring-oh-meh | #332 | Fortran (io_uring, SQLite B-tree reads) | **270,000** | 25,823 | 189.9 | 720.5 | 0.00 | 85 | 30 | 1,041 | 2026-11-06 |
| 25 | go-iouring-trungdlp | #343 | Go (io_uring, cgo SQLite B-tree reads) | **270,000** ᶿ | 25,841 | 99.5 | 246.0 | 0.00 | 81 | 28 | 736 | 2026-11-07 |
| 25 | go-iouring-davidefrageri | #354 | Go (io_uring, cgo SQLite B-tree reads) | **270,000** ᴰ | 25,841 | 62.9 | 328.3 | 0.00 | 78 | 27 | 1,214 | 2026-11-08 |
| 25 | c-iouring-Londopy | #438 | C (io_uring, SQLite B-tree reads and writes) | **270,000** ᶫ | 25,837 | 173.6 | 392.7 | 0.00 | 82 | 29 | 863 | 2026-11-15 |
| 25 | goose-iouring-anthknee | #473 | Goose (compiles to C, io_uring, SQLite B-tree reads) | **270,000** ᶹ | 25,802 | 142.3 | 749.7 | 0.00 | 81 | 28 | 1,354 | 2026-11-17 |
| 25 | julia-iouring_btree-amanica | #608 | Julia (juliac AOT, io_uring, SQLite B-tree reads, PGO) | **270,000** | 25,868 | 39.4 | 178.9 | 0.00 | 80 | 28 | 1,298 | 2026-12-13 |
| 25 | blood-iouring-oh-meh | #645 | Blood (io_uring, SQLite B-tree reads) | **270,000** ᵗ | 25,874 | 45.8 | 263.7 | 0.00 | 79 | 28 | 981 | 2026-12-23 |
| 37 | rust-epoll-scooter1337 | #82 | Rust (io_uring) | **264,000** ˣ | 25,147 | 259 | 499 | 0.00 | 84 | 30 | 630 | 2026-10-21 |
| 38 | csharp-kestrel-mbobka | #316 | C# (.NET 10 ReadyToRun, Kestrel host, io_uring) | **260,000** | 24,980 | 134 | 286 | 0.00 | 82 | 30 | 692 | 2026-11-05 |
| 38 | julia-iouring-amanica | #609 | Julia (juliac AOT, io_uring, SQLite, PGO) | **260,000** ᶰ | 25,014 | 20.2 | 35.0 | 0.00 | 75 | 27 | 825 | 2026-12-13 |
| 40 | v-epoll-i098 | #191 | V (io_uring, SQLite B-tree reads) | **257,000** ᵂ | 24,766 | 13.5 | 29 | 0.00 | 74 | 27 | 732 | 2026-10-30 |
| 40 | c-iouring-oix7 | #296 | C (io_uring, SQLite B-tree reads) | **257,000** | 24,654 | 239 | 796 | 0.00 | 76 | 28 | 905 | 2026-11-04 |
| 40 | swift-iouring-c2p-cmd | #314 | Swift (io_uring, SQLite B-tree reads) | **257,000** ⁱ | 24,737 | 55.9 | 163.6 | 0.00 | 76 | 28 | 675 | 2026-11-05 |
| 40 | cider-iouring-pomilon-v6 | #557 | Cider (native x86-64, io_uring, SQLite B-tree reads) | **257,000** | 24,667 | 146.6 | 306.2 | 0.04 | 91 | 34 | 789 | 2026-11-28 |
| 44 | asm-iouring-unorig-username | #206 | x86-64 asm (io_uring) | **250,000** ᶽ | 24,053 | 141 | 397 | 0.00 | 91 | 34 | 1,486 | 2026-10-30 |
| 44 | ada-native-visseranalytics | #237 | Ada (GNAT, io_uring) | **250,000** | 24,119 | 84 | 286 | 0.00 | 77 | 29 | 1,169 | 2026-11-01 |
| 44 | c-rawuring-thehimalayanleo | #269 | C (io_uring, SQLite B-tree reads) | **250,000** | 24,014 | 220 | 359 | 0.00 | 79 | 30 | 970 | 2026-11-02 |
| 44 | rust-iouring-not-my-segfault | #401 | Rust (io_uring, SQLite B-tree reads) | **250,000** | 24,071 | 138.1 | 678.7 | 0.00 | 79 | 30 | 1,297 | 2026-11-12 |
| 44 | luajit-iouring-asxpi | #436 | LuaJIT (io_uring, SQLite B-tree reads) | **250,000** ᴵ | 24,064 | 149.6 | 460.4 | 0.00 | 78 | 30 | 1,187 | 2026-11-14 |
| 49 | fsharp-kestrel-delneg | #201 | F# (Kestrel, io_uring) | **247,000** | 23,884 | 14 | 72 | 0.00 | 71 | 27 | 750 | 2026-10-30 |
| 49 | lisp-sbcl-heyitstony97-max | #283 | Common Lisp (SBCL, io_uring, SQLite B-tree reads) | **247,000** | 23,772 | 251 | 596 | 0.00 | 79 | 30 | 1,187 | 2026-11-03 |
| 51 | asm-epoll-umitaltintas | #152 | x86-64 asm (io_uring) | **240,000** | 22,985 | 366 | 633 | 0.00 | 83 | 33 | 545 | 2026-10-28 |
| 51 | cider-iouring-pomilon-v5 | #273 | Cider (native x86-64, io_uring, SQLite B-tree reads) | **240,000** | 23,198 | 145 | 236 | 0.02 | 92 | 36 | 706 | 2026-11-02 |
| 51 | c-rawsqlite-larvance | #210 | C (io_uring, SQLite B-tree reads) | **240,000** | 23,237 | 118 | 280 | 0.00 | 84 | 33 | 1,153 | 2026-11-05 |
| 51 | java-iouring-davidhsv | #393 | Java (FFM, io_uring, SQLite B-tree reads) | **240,000** | 23,198 | 80.7 | 961.5 | 0.00 | 74 | 29 | 1,458 | 2026-11-11 |
| 55 | c-iouring-meros | #199 | C (io_uring) | **238,000** | 22,796 | 417 | 750 | 0.00 | 78 | 31 | 1,567 | 2026-10-30 |
| 55 | c-epoll-patrickryankenneth | #289 | C (io_uring, epoll fallback, SQLite B-tree reads) | **238,000** | 23,026 | 163.6 | 508.6 | 0.00 | 81 | 32 | 711 | 2026-11-08 |
| 57 | zig-iouring-unorig-username | #190 | Zig (io_uring) | **235,000** ᶾ | 22,785 | 34 | 160 | 0.00 | 80 | 32 | 1,019 | 2026-10-29 |
| 57 | cider-iouring-pomilon-v4 | #249 | Cider (native x86-64, io_uring, SQLite B-tree reads) | **235,000** | 22,817 | 10.5 | 29 | 0.00 | 88 | 35 | 908 | 2026-11-01 |
| 59 | c-uring-curvynes | #217 | C (io_uring, SQLite B-tree reads) | **230,000** | 22,287 | 259 | 374 | 0.00 | 82 | 34 | 773 | 2026-10-30 |
| 59 | c-iouring-moneebullah25 | #244 | C (io_uring, SQLite B-tree reads) | **230,000** | 22,289 | 51 | 470 | 0.00 | 67 | 28 | 828 | 2026-11-01 |
| 59 | rust-native-M3M0KA | #265 | Rust (no crates, epoll/io_uring, 5 worker processes, SQLite B-tree reads) | **230,000** ʳ | 22,304 | 150 | 352 | 0.00 | 90 | 37 | 1,350 | 2026-11-02 |
| 59 | nelua-iouring-tbsvttr | #281 | Nelua (io_uring, SQLite B-tree reads) | **230,000** | 22,379 | 11.8 | 49.6 | 0.00 | 69 | 28 | 938 | 2026-11-02 |
| 59 | nexium-iouring-Londopy | #465 | Nexium (compiles to C, io_uring, SQLite B-tree reads and writes) | **230,000** ᶫ | 22,308 | 263.7 | 584.6 | 0.00 | 72 | 30 | 668 | 2026-11-16 |
| 59 | cider-iouring-pomilon-v7 | #562 | Cider (native x86-64, io_uring, SQLite B-tree reads) | **230,000** | 22,381 | 16.8 | 117.8 | 0.00 | 87 | 36 | 547 | 2026-11-29 |
| 59 | python-goroutines-iouring-v3-h0rv | #625 | Python (free-threaded CPython 3.15, TonIO goroutines on io_uring, SQLite B-tree reads, PGO) | **230,000** | 22,335 | 70.9 | 412.7 | 0.03 | 82 | 34 | 1,138 | 2026-12-18 |
| 59 | python-goroutines-iouring-v5-h0rv | #638 | Python (free-threaded CPython 3.15, TonIO goroutines on io_uring, SQLite B-tree reads, PGO) | **230,000** | 22,351 | 31.4 | 345.0 | 0.00 | 79 | 32 | 1,120 | 2026-12-22 |
| 67 | cider-iouring-pomilon-v3 | #234 | Cider (native x86-64, io_uring, SQLite B-tree reads) | **228,000** | 21,945 | 370 | 853 | 0.00 | 86 | 36 | 668 | 2026-10-31 |
| 67 | lean-derive-drain-hargup | #462 | Lean 4 (generated C, io_uring, SQLite B-tree reads) | **228,000** | 22,147 | 94.6 | 455.9 | 0.00 | 76 | 32 | 698 | 2026-11-15 |
| 69 | dexlang-iouring-tuned-ensamuel7 | #279 | DexLang (generated C, io_uring, SQLite B-tree reads) | **226,000** ᵝ | 21,876 | 297 | 633 | 0.00 | 84 | 35 | 873 | 2026-11-02 |
| 69 | kotlin-native-3x3xX3N0N | #553 | Kotlin (Kotlin/Native, io_uring, SQLite B-tree reads, PGO) | **226,000** | 22,015 | 20.2 | 121.4 | 0.00 | 64 | 27 | 562 | 2026-11-28 |
| 71 | wat-wasmedge-delneg | #288 | WebAssembly (hand-written WAT, WasmEdge AOT, io_uring, SQLite B-tree reads) | **220,000** ᵒ | 21,464 | 21.9 | 263.7 | 0.00 | 72 | 31 | 913 | 2026-11-04 |
| 71 | c-iouring-le0nvfx | #352 | C (io_uring, SQLite B-tree reads) | **220,000** ᵡ | 21,431 | 142.3 | 633.1 | 0.00 | 82 | 35 | 702 | 2026-11-07 |
| 71 | goose-iouring-davidhsv | #384 | Goose (compiles to C, io_uring, SQLite B-tree reads, PGO) | **220,000** | 21,486 | 11.4 | 101.5 | 0.00 | 59 | 25 | 820 | 2026-11-10 |
| 71 | cpp-uring-lyjlcbhtq | #612 | C++ (io_uring, SQLite B-tree reads) | **220,000** | 21,412 | 25.7 | 844.8 | 0.00 | 75 | 32 | 1,111 | 2026-12-13 |
| 75 | swift-iouring-Tabonx | #173 | Swift (io_uring, SQLite) | **219,000** ᶻ | 21,284 | 135 | 352 | 0.00 | 80 | 35 | 1,128 | 2026-10-29 |
| 75 | lean-derive-batched-hargup | #451 | Lean 4 (generated C, io_uring, SQLite B-tree reads) | **219,000** | 21,366 | 40.6 | 234.0 | 0.00 | 74 | 32 | 1,059 | 2026-11-15 |
| 77 | cpp-eastl-io_uring-pgo-hendy643 | #32 | C++ (io_uring, EASTL) | **210,000** | 20,436 | 322 | 672 | 0.00 | 73 | 33 | 633 | 2026-10-26 |
| 77 | csharp-epoll-gichamba | #174 | C# (Native AOT, io_uring) | **210,000** | 20,411 | 277 | 853 | 0.00 | 76 | 35 | 632 | 2026-10-29 |
| 77 | c-epoll-unorig-username | #183 | C (epoll) | **210,000** | 20,425 | 300 | 713 | 0.00 | 95 | 43 | 808 | 2026-10-29 |
| 77 | cider-iouring-pomilon-v2 | #225 | Cider (native x86-64, io_uring) | **210,000** | 20,404 | 348 | 504 | 0.00 | 86 | 39 | 611 | 2026-10-31 |
| 77 | kotlin-trikeshed-jnorthrup | #298 | Kotlin (Kotlin/Native, io_uring, SQLite B-tree reads) | **210,000** ᵚ | 20,566 | 61.7 | 207.7 | 0.00 | 69 | 31 | 579 | 2026-11-04 |
| 77 | python-goroutines-iouring-v2-h0rv | #624 | Python (free-threaded CPython 3.15, TonIO goroutines on io_uring, SQLite B-tree reads) | **210,000** | 20,525 | 98.5 | 556.2 | 0.12 | 83 | 37 | 627 | 2026-12-18 |
| 83 | csharp-iouring-jit-gichamba | #175 | C# (JIT, io_uring) | **209,000** | 20,265 | 366 | 735 | 0.00 | 84 | 38 | 633 | 2026-10-31 |
| 83 | c-epoll-festoinc | #578 | C (epoll, SQLite B-tree reads) | **209,000** | 19,459 | 121.4 | 844.8 | 0.70 | 80 | 38 | 425 | 2026-12-07 |
| 83 | python-goroutines-iouring-v4-h0rv | #626 | Python (free-threaded CPython 3.15, TonIO goroutines on io_uring, SQLite B-tree reads) | **209,000** | 20,468 | 27.8 | 143.7 | 0.00 | 73 | 33 | 909 | 2026-12-18 |
| 86 | go-iouring-quananh2503 | #327 | Go (io_uring, cgo SQLite B-tree reads) | **208,000** | 20,388 | 15.2 | 165.2 | 0.00 | 91 | 41 | 1,118 | 2026-11-06 |
| 87 | zig-epoll-unorig-username | #189 | Zig (epoll) | **200,000** | 19,661 | 54 | 154 | 0.00 | 94 | 44 | 1,155 | 2026-10-29 |
| 87 | crystal-rayo-faustinoaq | #218 | Crystal (Rayo, io_uring, SQLite B-tree reads) | **200,000** | 19,615 | 236 | 596 | 0.00 | 82 | 39 | 1,198 | 2026-10-31 |
| 87 | lean-derive-lowmem-hargup | #434 | Lean 4 (generated C, io_uring, SQLite B-tree reads) | **200,000** | 19,673 | 55.3 | 189.9 | 0.00 | 72 | 34 | 1,222 | 2026-11-14 |
| 87 | goose-plod-kaitk | #448 | Goose (Plod, io_uring) | **200,000** | 19,664 | 25.7 | 246.0 | 0.00 | 74 | 35 | 755 | 2026-11-15 |
| 87 | java-nio-giandinhthai | #575 | Java 21 (FFM io_uring, SQLite B-tree reads) | **200,000** | 19,677 | 26.5 | 182.5 | 0.00 | 75 | 35 | 841 | 2026-12-06 |
| 92 | dexlang-iouring-ensamuel7 | #251 | DexLang (generated C, io_uring) | **199,000** | 19,425 | 316 | 579 | 0.00 | 89 | 43 | 713 | 2026-11-01 |
| 93 | cider-mither-pomilon | #558 | Cider (native x86-64, io_uring, SQLite B-tree reads) | **195,000** | 19,199 | 11.5 | 114.3 | 0.00 | 81 | 39 | 1,186 | 2026-11-28 |
| 93 | c-uring-festoinc | #610 | C++20 (io_uring, SQLite B-tree reads) | **195,000** ᶷ | 19,172 | 41.4 | 197.6 | 0.00 | 80 | 39 | 1,255 | 2026-12-12 |
| 95 | sql-oneselect-grMLEqomlkkU5Eeinz4brIrOVCUCkJuN | #243 | SQL (one SELECT over a virtual table, C io_uring) | **190,000** | 18,653 | 129 | 573 | 0.00 | 94 | 47 | 1,205 | 2026-11-02 |
| 96 | csharp-iouring-oswaldosierra | #157 | C# (Native AOT, io_uring) | **189,000** | 18,592 | 20 | 51 | 0.00 | 88 | 44 | 1,176 | 2026-10-28 |
| 96 | csharp-iouring-AlexandruLT | #196 | C# (Native AOT, io_uring) | **189,000** | 18,599 | 19.5 | 212 | 0.00 | 84 | 42 | 693 | 2026-10-29 |
| 98 | cider-mither-pomilon-v2 | #559 | Cider (native x86-64, io_uring, SQLite B-tree reads) | **186,000** | 18,307 | 7.6 | 62.3 | 0.00 | 82 | 42 | 1,182 | 2026-11-28 |
| 99 | go-epoll-MegaPanchamZ | #144 | Go (raw epoll) | **185,000** | 18,086 | 288 | 479 | 0.00 | 99 | 51 | 1,286 | 2026-10-28 |
| 99 | c-modular-ascendnoosphere | #333 | C (io_uring, SQLite B-tree reads) | **185,000** | 18,127 | 178.9 | 294.2 | 0.00 | 79 | 41 | 397 | 2026-11-06 |
| 101 | cpp-iouring-smolblackhole | #318 | C++ (io_uring, SQLite B-tree reads) | **181,000** | 17,809 | 18.0 | 51.1 | 0.00 | 73 | 38 | 437 | 2026-11-05 |
| 102 | go-epoll-kaikegm | #151 | Go (raw epoll, cgo SQLite) | **175,000** | 16,616 | 37 | 253 | 0.61 | 98 | 55 | 749 | 2026-10-28 |
| 103 | c-iouring-raoz | #26 | C (io_uring) | **172,000** | 16,875 | 98 | 125 | 0.00 | 69 | 38 | 419 | 2026-10-27 |
| 103 | vyto-iouring-emuthomi | #647 | Vyto (compiled to C99, io_uring) | **172,000** | 16,882 | 157.2 | 524.0 | 0.00 | 82 | 45 | 727 | 2026-12-23 |
| 105 | asm-nasm-melroy89 | #86 | x86-64 asm (io_uring) | **171,000** | 16,777 | 87 | 142 | 0.00 | 78 | 43 | 358 | 2026-10-21 |
| 106 | python-goroutines-iouring-h0rv | #622 | Python (free-threaded CPython 3.15, TonIO goroutines on io_uring, SQLite B-tree reads) | **170,000** | 16,539 | 469.7 | 870.4 | 0.16 | 82 | 46 | 1,016 | 2026-12-17 |
| 107 | go-epoll-unorig-username | #186 | Go (raw epoll, cgo SQLite) | **165,000** | 16,020 | 479 | 952 | 0.00 | 97 | 56 | 665 | 2026-10-29 |
| 108 | asm-epoll-HauLTCE | #207 | x86-64 asm (epoll, forked workers) | **160,000** ᵃ | 15,682 | 291 | 757 | 0.61 | 95 | 56 | 1,307 | 2026-10-30 |
| 108 | ruby-cring-cicloid | #309 | Ruby (C io_uring extension, SQLite B-tree reads) | **160,000** | 15,628 | 266 | 699 | 0.01 | 84 | 50 | 1,017 | 2026-11-04 |
| 108 | rust-iouring-viniciusvidaldev | #548 | Rust (raw io_uring) | **160,000** | 15,666 | 256.0 | 678.7 | 0.00 | 72 | 43 | 519 | 2026-12-01 |
| 111 | java-uring-crux | #170 | Java (FFM io_uring, C row formatter) | **158,000** | 15,531 | 137 | 312 | 0.00 | 72 | 43 | 1,139 | 2026-10-29 |
| 112 | asm-epoll-unorig-username | #181 | x86-64 asm (epoll) | **155,000** | 15,256 | 14 | 55 | 0.00 | 87 | 53 | 858 | 2026-10-29 |
| 112 | python-pypy-iouring-kiwamizamurai | #284 | PyPy (io_uring, SQLite B-tree reads) | **155,000** | 15,201 | 120 | 277 | 0.00 | 80 | 49 | 525 | 2026-11-03 |
| 112 | ruby-btreereads-cicloid | #308 | Ruby (io_uring, SQLite B-tree reads) | **155,000** | 15,121 | 274 | 545 | 0.00 | 87 | 53 | 791 | 2026-11-04 |
| 112 | wat-sqlite-ext-delneg | #466 | WebAssembly (hand-written WAT, WasmEdge AOT, loaded as an extension by the stock sqlite3 shell, io_uring) | **155,000** | 15,116 | 384.9 | 652.2 | 0.00 | 76 | 47 | 521 | 2026-11-15 |
| 112 | brainfuck-iouring-harshitkhandelwal208 | #493 | Brainfuck (self-hosted BF compiler, C io_uring runtime) | **155,000** ᶴ | 15,165 | 250.9 | 567.4 | 0.00 | 77 | 47 | 487 | 2026-11-17 |
| 117 | c-iouring-ssmurfgg04-gif | #112 | C (io_uring) | **150,000** | 14,611 | 385 | 524 | 0.00 | 78 | 50 | 413 | 2026-10-21 |
| 118 | rust-iouring-WyattAu | #601 | Rust (io_uring, SQLite B-tree reads) | **145,000** ᶧ | 14,104 | 309.2 | 550.7 | 0.00 | 87 | 57 | 208 | 2026-12-14 |
| 119 | c-ammarserver-AmmarkoV | #54 | C (AmmarServer, io_uring) | **135,000** | 13,239 | 95 | 470 | 0.00 | 76 | 53 | 320 | 2026-10-27 |
| 119 | go-epoll-brady1408 | #111 | Go (raw epoll, cgo SQLite) | **135,000** | 13,169 | 366 | 962 | 0.00 | 100 | 70 | 296 | 2026-10-27 |
| 119 | cider-iouring-pomilon | #208 | Cider (native x86-64, io_uring) | **135,000** | 13,168 | 256 | 489 | 0.00 | 88 | 62 | 425 | 2026-10-30 |
| 122 | odin-odinhttp-wanderingaura | #139 | Odin (odin-http) | **130,000** | 12,644 | 429 | 924 | 0.00 | 82 | 60 | 624 | 2026-10-28 |
| 122 | ruby-uring-cicloid | #197 | Ruby (io_uring) | **130,000** ᵛ | 12,625 | 366 | 573 | 0.00 | 90 | 66 | 679 | 2026-10-29 |
| 124 | c-iouring-fajarreza-gif | #302 | C (io_uring) | **128,000** | 12,592 | 60 | 80 | 0.04 | 55 | 41 | 316 | 2026-11-05 |
| 124 | go-epoll-champ3oy | #76 | Go (io_uring) | **128,000** | 12,604 | 3 | 23 | 0.00 | 77 | 57 | 385 | 2026-10-21 |
| 126 | cobol-gnucobol-unorig-username | #185 | COBOL (GnuCOBOL, epoll) | **126,000** | 12,398 | 34 | 125 | 0.00 | 93 | 70 | 607 | 2026-10-29 |
| 127 | cpp-uwebsockets-v2-tbsvttr | #15 | C++ (uWebSockets) | **125,000** | 12,188 | 204 | 306 | 0.00 | 89 | 68 | 182 | 2026-10-26 |
| 127 | go-epoll-Antheurus | #65 | Go (raw epoll, 3 processes) | **125,000** | 12,274 | 116 | 665 | 0.00 | 98 | 74 | 292 | 2026-10-27 |
| 127 | go-lowlevel-janso123 | #91 | Go (io_uring, PGO + ThinLTO) | **125,000** | 12,284 | 68 | 261 | 0.00 | 95 | 72 | 500 | 2026-10-27 |
| 127 | java-nio-unorig-username | #187 | Java (NIO, FFM SQLite) | **125,000** | 12,303 | 9.2 | 49 | 0.00 | 88 | 66 | 1,038 | 2026-10-29 |
| 127 | asm-raw-StefanoC90 | #431 | x86-64 asm (NASM, epoll, 4 SO_REUSEPORT processes) | **125,000** | 12,200 | 388.8 | 596.4 | 0.00 | 91 | 69 | 1,336 | 2026-11-14 |
| 132 | kotlin-nio-3x3xX3N0N | #83 | Kotlin (NIO, 2 JVMs) | **120,000** ᴷ | 11,759 | 246 | 524 | 0.00 | 100 | 79 | 1,380 | 2026-10-21 |
| 132 | rust-iouring-unorig-username | #188 | Rust (io_uring) | **120,000** | 11,799 | 12 | 144 | 0.00 | 46 | 36 | 543 | 2026-10-29 |
| 134 | cpp-uwebsockets-tbsvttr | #6 | C++ (uWebSockets) | **115,000** | 10,940 | 261 | 652 | 0.00 | 87 | 74 | 215 | 2026-10-26 |
| 135 | d-iouring-cyrusmsk | #163 | D (io_uring, during) | **114,000** | 11,158 | 248 | 567 | 0.00 | 87 | 73 | 475 | 2026-11-01 |
| 136 | zig-usockets-tbsvttr | #25 | Zig (uSockets) | **110,000** | 10,442 | 335 | 721 | 0.00 | 90 | 80 | 188 | 2026-10-26 |
| 136 | lua-neovim-unorig-username | #443 | Lua (Neovim, libuv, LuaJIT FFI SQLite) | **110,000** ⱽ | 10,785 | 68.1 | 154.1 | 0.00 | 89 | 77 | 425 | 2026-11-14 |
| 138 | c-epoll-TheFirstIstari | #64 | C (epoll) | **107,000** | 10,493 | 212 | 409 | 0.94 | 78 | 69 | 169 | 2026-10-21 |
| 139 | python-goroutines-btree-h0rv | #620 | Python (free-threaded CPython 3.15, TonIO goroutines, SQLite B-tree reads) | **105,000** | 10,296 | 143.7 | 483.9 | 0.00 | 85 | 77 | 302 | 2026-12-16 |
| 139 | vyto-epoll-emuthomi | #643 | Vyto (compiled to C99, epoll) | **105,000** | 10,306 | 246.0 | 567.4 | 0.00 | 76 | 68 | 813 | 2026-12-23 |
| 141 | java-nio-stohirov | #88 | Java (FFM epoll) | **102,000** | 10,023 | 86 | 128 | 0.85 | 66 | 61 | 555 | 2026-10-21 |
| 142 | saad-web-jakobsaadbye | #389 | Saad (native via LLVM, 4 SO_REUSEPORT processes) | **100,000** ᴶ | 9,838 | 35.0 | 160.4 | 0.00 | 93 | 88 | 703 | 2026-11-10 |
| 142 | c-iouring-Pranjay-kumar | #424 | C (io_uring) | **100,000** | 9,843 | 19.6 | 91.9 | 0.00 | 93 | 88 | 591 | 2026-11-13 |
| 142 | python-alphaapi-amogus-gggy | #571 | Python (AlphaAPI, rsloop, SQLite B-tree reads) | **100,000** | 9,844 | 11.6 | 123.8 | 0.00 | 97 | 92 | 300 | 2026-12-03 |
| 145 | d-eventcore-cyrusmsk | #165 | D (eventcore) | **98,000** | 9,610 | 109 | 750 | 0.00 | 85 | 82 | 475 | 2026-11-01 |
| 146 | node-uwebsockets-zahidcakici | #102 | Node (uWebSockets) | **97,000** | 9,471 | 264 | 484 | 0.00 | 92 | 90 | 336 | 2026-10-21 |
| 147 | typescript-bun-xxmohamed012 | #3 | Bun | **90,000** | 8,826 | 140 | 359 | 0.00 | 83 | 87 | 301 | 2026-10-21 |
| 147 | scala-netty-jacksonhoran | #107 | Scala (Netty) | **90,000** ʸ | 8,801 | 484 | 757 | 0.00 | 87 | 92 | 825 | 2026-10-21 |
| 147 | python-pypy-epoll-pranavds-codes | #84 | PyPy (epoll) | **90,000** | 8,801 | 280 | 474 | 0.00 | 89 | 94 | 270 | 2026-10-21 |
| 147 | java-springboot-bogdan-blaj | #124 | Java (Spring Boot, Netty, FFM SQLite) | **90,000** | 8,804 | 342 | 888 | 0.00 | 85 | 90 | 1,172 | 2026-10-28 |
| 151 | lua-openresty-yar0slav | #94 | Lua (OpenResty) | **88,000** | 8,477 | 434 | 591 | 0.04 | 92 | 101 | 267 | 2026-10-21 |
| 151 | asm-epoll-FlavouredTux | #75 | x86-64 asm (epoll) | **88,000** | 8,628 | 170 | 438 | 0.00 | 85 | 92 | 189 | 2026-10-27 |
| 151 | go-gnet-kaikegm | #180 | Go (gnet) | **88,000** ⁿ | 8,633 | 236 | 363 | 0.00 | 77 | 83 | 313 | 2026-10-29 |
| 154 | archbtw-epoll-BlueFill | #200 | ArchBTW (transpiled to C, epoll) | **85,000** | 8,284 | 349 | 562 | 0.02 | 88 | 99 | 525 | 2026-10-30 |
| 155 | python-goroutines-h0rv | #617 | Python (free-threaded CPython 3.15, TonIO goroutines) | **80,000** | 7,823 | 229.4 | 602.3 | 0.00 | 91 | 108 | 202 | 2026-12-15 |
| 156 | rust-axum-tbsvttr | #17 | Rust (Axum) | **76,000** | 7,434 | 280 | 551 | 0.00 | 85 | 106 | 1,118 | 2026-10-26 |
| 157 | python-stdlib-shawal-mbalire | #118 | Python (stdlib, PGO CPython) | **75,000** | 7,327 | 342 | 514 | 0.00 | 90 | 114 | 326 | 2026-10-27 |
| 158 | zig-iouring-marler8997 ᵖ | #125 | Zig (io_uring) | **71,000** ᶠ | 6,559 | 1.0 | 1.5 | 0.93 | 31 | 44 | 199 | 2026-10-21 |
| 158 | typescript-deno-JakeAve | #119 | Deno | **71,000** ᶠ | 6,558 | 5.6 | 13 | 0.93 | 47 | 67 | 412 | 2026-10-21 |
| 158 | dart-rawsocket-C-Hatton | #46 | Dart | **71,000** ᶠ | 6,550 | 34 | 80 | 0.93 | 94 | 134 | 475 | 2026-10-21 |
| 158 | cpp-epoll-khalefa-ow | #8 | C++ (epoll) | **71,000** ᶠ | 6,558 | 19 | 37 | 0.93 | 94 | 134 | 184 | 2026-10-21 |
| 158 | go-fib-sirkostya009 | #34 | Go (fib, epoll) | **71,000** ᶠ | 6,552 | 109 | 248 | 0.93 | 61 | 87 | 674 | 2026-10-26 |
| 158 | cpp-epoll_inmem-khalefa-ow | #9 | C++ (epoll) | **71,000** ᶠ | 6,555 | 30 | 148 | 0.93 | 92 | 131 | 353 | 2026-10-26 |
| 158 | c-h2o-einhornimmond | #39 | C (H2O) | **71,000** ᶠ | 6,558 | 0.8 | 4.9 | 0.93 | 39 | 56 | 331 | 2026-10-26 |
| 158 | c-epoll-benclawbot | #42 | C (epoll) | **71,000** ᶠ | 6,555 | 29 | 53 | 0.93 | 94 | 134 | 409 | 2026-10-26 |
| 158 | go-stdlib-vkrishna03 | #44 | Go (stdlib, epoll) | **71,000** ᶠ | 6,547 | 74 | 251 | 0.93 | 38 | 54 | 231 | 2026-10-26 |
| 158 | php-swoole-mattsplat | #24 | PHP (Swoole) | **71,000** ᶠ | 6,552 | 45 | 103 | 0.93 | 66 | 94 | 1,025 | 2026-10-26 |
| 158 | go-epoll-damianoneill | #52 | Go (raw epoll) | **71,000** ᶠ | 6,551 | 50 | 78 | 0.93 | 41 | 59 | 157 | 2026-10-26 |
| 158 | c-iouring-einhornimmond | #55 | C (io_uring) | **71,000** ᶠ | 6,556 | 2.7 | 10 | 0.92 | 36 | 51 | 190 | 2026-10-27 |
| 158 | php-swoole-tzimpel | #28 | PHP (Swoole) | **71,000** ᶠ | 6,552 | 17 | 175 | 0.93 | 71 | 101 | 325 | 2026-10-27 |
| 158 | c-iouring-27bhd | #68 | C (io_uring) | **71,000** ᶠ | 6,554 | 30 | 44 | 0.93 | 84 | 120 | 186 | 2026-10-27 |
| 158 | go-nethttp-mattn-vedic | #100 | Go (raw epoll, cgo SQLite) | **71,000** ᶠ | 6,552 | 36 | 50 | 0.93 | 55 | 78 | 332 | 2026-10-27 |
| 158 | rust-axum-mjc | #114 | Rust (Axum) | **71,000** ᶠ | 6,556 | 2.2 | 3.5 | 0.93 | 40 | 57 | 1,551 | 2026-10-27 |
| 158 | java-micronaut-Clickin | #116 | Java (Micronaut, JDBC SQLite) | **71,000** ᶠ | 6,546 | 78 | 148 | 0.93 | 85 | 121 | 1,293 | 2026-10-27 |
| 158 | c-libco-ssmurfgg04-gif | #121 | C (libco coroutines, epoll) | **71,000** ᶠ | 6,546 | 141 | 210 | 0.93 | 52 | 74 | 717 | 2026-10-27 |
| 158 | java-springboot-reactor-mohkamfer | #138 | Java (Spring Boot, Reactor Netty, FFM SQLite) | **71,000** ᶠ | 6,555 | 11 | 56 | 0.93 | 62 | 88 | 503 | 2026-10-28 |
| 158 | rust-axum-connorw-dev | #140 | Rust (Axum) | **71,000** ᶠ | 6,554 | 6.1 | 11 | 0.93 | 52 | 74 | 1,131 | 2026-10-28 |
| 158 | bun-yatta-psrockstar098 | #179 | Bun (Yatta JS, bun:sqlite) | **71,000** ᶠ ᵠ | 6,545 | 54 | 133 | 0.93 | 91 | 130 | 213 | 2026-10-29 |
| 158 | rust-mqbridge-marcomq | #253 | Rust (mq-bridge, sqlx SQLite) | **71,000** ᶠ | 6,548 | 72 | 106 | 0.93 | 76 | 109 | 1,409 | 2026-11-01 |
| 158 | c-iouring-marwanabdelhameed | #270 | C (io_uring) | **71,000** ᶠ | 6,558 | 0.8 | 3.4 | 0.93 | 39 | 56 | 1,448 | 2026-11-02 |
| 158 | typescript-tinyjs-animuni-express | #410 | TypeScript (TinyJS on Bun) | **71,000** ᶠ ᵀ | 6,534 | 184.3 | 524.0 | 0.93 | 92 | 132 | 219 | 2026-11-14 |
| 158 | tex-luatex-unorig-username | #468 | TeX (LuaTeX: TeX macro loop, Lua 5.3, lsqlite3, epoll C module) | **71,000** ᶠ ᵅ | 6,546 | 76.8 | 116.6 | 0.93 | 93 | 133 | 238 | 2026-11-15 |
| 158 | prolog-swipl-unorig-username | #471 | Prolog (SWI-Prolog, SQLite C binding, epoll C module) | **71,000** ᶠ ᴴ | 6,548 | 79.9 | 117.8 | 0.93 | 84 | 120 | 684 | 2026-11-16 |
| 158 | rust-axum-sham-404 | #524 | Rust (Axum) | **71,000** ᶠ ᶭ | 6,165 | 112.1 | 238.8 | 0.99 | 69 | 104 | 1,587 | 2026-11-19 |
| 158 | rust-epoll-fexaop | #550 | Rust (epoll, one SQLite worker thread) | **71,000** ᶠ | 6,551 | 105.6 | 203.6 | 0.93 | 100 | 143 | 162 | 2026-11-28 |
| 158 | trux-http-claudioscheer | #145 | Trux (io_uring) | **71,000** ᶠ | 6,552 | 2.5 | 231.7 | 0.93 | 54 | 77 | 1,041 | 2026-12-10 |
| 158 | c-fio-tbsvttr | #5 | C (facil.io) | **71,000** | 6,959 | 130 | 621 | 0.00 | 81 | 108 | 646 | 2026-10-26 |
| 158 | ruby-async-cicloid | #71 | Ruby (async, YJIT) | **71,000** | 6,967 | 121 | 349 | 0.00 | 83 | 111 | 362 | 2026-10-27 |
| 158 | forth-gforth-FantasticForth | #171 | Forth (gforth, epoll) | **71,000** | 6,916 | 291 | 765 | 0.00 | 92 | 124 | 318 | 2026-10-29 |
| 190 | python-fastapi-granian-shawal-mbalire | #41 | Python (FastAPI, Granian) | **70,000** | 6,801 | 465 | 862 | 0.00 | 94 | 129 | 1,192 | 2026-10-26 |
| 190 | fortran-microhttpd-tbsvttr | #16 | Fortran (libmicrohttpd) | **70,000** | 6,866 | 141 | 401 | 0.00 | 89 | 120 | 1,134 | 2026-10-26 |
| 192 | fsharp-oxpecker-delneg | #108 | F# (Oxpecker) | **65,000** ᵍ | 6,392 | 84 | 229 | 0.00 | 55 | 80 | 1,255 | 2026-10-21 |
| 192 | go-gnet-Haris0059 | #38 | Go (gnet) | **65,000** ⁿ | 6,396 | 39 | 54 | 0.00 | 42 | 61 | 350 | 2026-10-26 |
| 192 | kotlin-ktor-C-Hatton | #45 | Kotlin (Ktor, Netty, FFM SQLite) | **65,000** | 6,374 | 198 | 713 | 0.00 | 65 | 95 | 1,273 | 2026-10-26 |
| 192 | go-fasthttp-b3nhard | #56 | Go (fasthttp, cgo SQLite) | **65,000** ⁿ | 6,399 | 4.8 | 19 | 0.00 | 77 | 112 | 547 | 2026-10-27 |
| 192 | cpp-drogon-hendy643 | #29 | C++ (Drogon) | **65,000** | 6,398 | 36 | 60 | 0.00 | 52 | 76 | 814 | 2026-10-27 |
| 192 | java-netty-lfeagan | #63 | Java (Netty, FFM SQLite) | **65,000** | 6,401 | 1.9 | 28 | 0.00 | 62 | 90 | 1,494 | 2026-10-27 |
| 192 | csharp-aspnetcore-vijay-highlo | #77 | C# (ASP.NET Core, Native AOT) | **65,000** | 6,389 | 87 | 319 | 0.00 | 56 | 82 | 1,278 | 2026-10-27 |
| 192 | node-net-barrard | #78 | Node (node:net, node:sqlite) | **65,000** | 6,383 | 133 | 312 | 0.00 | 75 | 109 | 483 | 2026-10-28 |
| 192 | cpp-iouring-edwin-2024 | #98 | C++ (io_uring) | **65,000** ˢ | 6,399 | 33 | 55 | 0.00 | 30 | 44 | 200 | 2026-10-27 |
| 192 | java-raw-agrison | #101 | Java (raw NIO, FFM SQLite) | **65,000** | 6,387 | 99 | 443 | 0.00 | 81 | 118 | 731 | 2026-10-27 |
| 192 | lean-c-iouring-loafecho | #239 | C (io_uring, SQLite B-tree reads) | **65,000** ᶜ | 6,399 | 32 | 56 | 0.00 | 28 | 41 | 605 | 2026-11-01 |
| 192 | go-fasthttp-savak1990 | #106 | Go (fasthttp, cgo SQLite) | **65,000** ⁿ | 6,397 | 45 | 66 | 0.00 | 66 | 96 | 875 | 2026-11-05 |
| 204 | bun-elysia-shashishsoni | #59 | Bun (Elysia) | **64,000** | 6,300 | 14 | 75 | 0.00 | 89 | 131 | 1,507 | 2026-10-27 |
| 205 | csharp-aspnetcore-maks-march | #27 | C# (ASP.NET Core) | **63,000** | 6,136 | 417 | 757 | 0.00 | 87 | 131 | 925 | 2026-10-27 |
| 205 | csharp-aspnetcore-devv-guru | #195 | C# (ASP.NET Core, Native AOT) | **63,000** | 6,156 | 202 | 679 | 0.00 | 79 | 119 | 1,081 | 2026-10-29 |
| 207 | pypy-twisted-perkinslr | #79 | PyPy (Twisted) | **62,000** | 6,017 | 474 | 757 | 0.00 | 73 | 113 | 563 | 2026-10-27 |
| 208 | go-fasthttp-riyaz-ali | #344 | Go (fasthttp, cgo SQLite) | **61,000** ᶳ | 5,984 | 243.6 | 836.5 | 0.00 | 79 | 123 | 1,162 | 2026-11-07 |
| 209 | python-uvloop-btree-h0rv | #619 | Python (free-threaded CPython 3.15, uvloop, SQLite B-tree reads) | **60,000** | 5,903 | 48.6 | 328.3 | 0.00 | 85 | 134 | 258 | 2026-12-16 |
| 210 | java-netty-itsnaveenk | #57 | Java (Netty) | **58,000** | 5,665 | 349 | 519 | 0.00 | 83 | 136 | 879 | 2026-10-27 |
| 211 | typescript-bun-tbsvttr | #4 | Bun | **57,000** | 5,593 | 103 | 291 | 0.00 | 86 | 143 | 301 | 2026-10-25 |
| 211 | java-quarkus-panama-raisinsfried | #73 | Java (Quarkus, FFM SQLite) | **57,000** | 5,607 | 9.6 | 359 | 0.00 | 60 | 100 | 725 | 2026-10-27 |
| 211 | typescript-fastify-melroy89 | #51 | TypeScript (Fastify, Node) | **57,000** | 5,582 | 212 | 614 | 0.00 | 77 | 128 | 1,072 | 2026-10-30 |
| 214 | haskell-warp-staticfx | #104 | Haskell (Warp) | **55,000** | 5,411 | 2.5 | 198 | 0.00 | 62 | 107 | 1,587 | 2026-10-21 |
| 214 | go-nethttp-fi5HiE | #99 | Go (net/http) | **55,000** | 5,382 | 425 | 679 | 0.00 | 90 | 156 | 1,465 | 2026-10-21 |
| 214 | java-jdkhttpserver-razorree | #262 | Java (JDK HttpServer, virtual threads) | **55,000** | 5,384 | 306 | 862 | 0.00 | 92 | 159 | 1,291 | 2026-11-02 |
| 214 | ecko-stdhttp-sn | #334 | Ecko (std.http) | **55,000** | 5,403 | 68.1 | 227.2 | 0.00 | 81 | 139 | 582 | 2026-11-06 |
| 218 | go-nethttp-tbsvttr | #18 | Go (net/http) | **53,000** | 5,165 | 374 | 659 | 0.00 | 93 | 168 | 624 | 2026-10-26 |
| 218 | python-pyrustapi-rajboopathiking | #147 | Python (PyRustAPI, Rust/Hyper core) | **53,000** | 5,185 | 294 | 429 | 0.00 | 90 | 162 | 1,232 | 2026-10-28 |
| 220 | koru-orisha-denstad | #310 | Koru (Orisha, io_uring, native-compiled) | **50,000** | 4,913 | 66 | 125 | 0.00 | 52 | 98 | 166 | 2026-11-05 |
| 221 | csharp-aspnetcore-andrexx | #20 | C# (ASP.NET Core) | **49,000** | 4,815 | 84 | 234 | 0.00 | 88 | 170 | 846 | 2026-10-26 |
| 221 | rust-hyper-dannie203 | #178 | Rust (hyper) | **49,000** | 4,820 | 34 | 370 | 0.00 | 86 | 166 | 1,254 | 2026-11-04 |
| 221 | c-epoll-Pranjay-kumar | #421 | C (epoll) | **49,000** ᴾ | 4,823 | 37.1 | 76.0 | 0.00 | 35 | 67 | 1,507 | 2026-11-13 |
| 224 | python-fastapi-tejasnafde | #10 | Python (FastAPI) | **48,000** | 4,701 | 303 | 465 | 0.00 | 89 | 176 | 583 | 2026-10-21 |
| 224 | swift-hummingbird-denizak ᵖ | #43 | Swift (Hummingbird) | **48,000** | 4,700 | 210 | 300 | 0.00 | 97 | 191 | 1,269 | 2026-10-21 |
| 226 | java-helidon-dglynch | #159 | Java (Helidon) | **46,000** | 4,525 | 76 | 121 | 0.00 | 84 | 173 | 1,579 | 2026-10-29 |
| 227 | python-granian-tbsvttr | #13 | Python (Granian) | **45,000** | 4,400 | 202 | 812 | 0.00 | 93 | 197 | 709 | 2026-10-26 |
| 227 | go-nethttp-NaveedZahoorKhan | #129 | Go (net/http, cgo SQLite) | **45,000** ᵏ | 4,429 | 33 | 303 | 0.00 | 67 | 141 | 1,507 | 2026-10-28 |
| 229 | node-fastify-gmr458 | #61 | TypeScript (Fastify, Node) | **44,000** | 4,285 | 489 | 915 | 0.00 | 86 | 187 | 812 | 2026-10-27 |
| 230 | ruby-iodine-tbsvttr | #14 | Ruby (iodine) | **43,000** | 4,223 | 89 | 175 | 0.00 | 86 | 189 | 1,096 | 2026-10-26 |
| 230 | tcl-tclsh-unorig-username | #470 | Tcl (tclsh 8.7 event loop on its epoll notifier, SQLite Tcl binding) | **43,000** ᶦ | 4,220 | 113.2 | 685.5 | 0.00 | 85 | 187 | 564 | 2026-11-15 |
| 230 | elixir-gentcp-auryn31 | #555 | Elixir (OTP :socket, esqlite) | **43,000** ᶥ | 4,229 | 54.8 | 325.0 | 0.00 | 79 | 174 | 1,212 | 2026-11-28 |
| 230 | rust-laravel-gnugat | #629 | Rust (Laravel Rust ORM) | **43,000** ᶵ | 4,215 | 288.4 | 639.4 | 0.00 | 89 | 196 | 664 | 2026-12-19 |
| 234 | php-pype-dayne-valourite | #337 | PHP 8.3 (pype framework, OpenSwoole) | **37,000** | 3,626 | 250.9 | 573.1 | 0.00 | 90 | 231 | 329 | 2026-11-06 |
| 235 | swift-vapor-Tabonx | #299 | Swift (Vapor 4, GRDB) | **35,000** | 3,409 | 297.2 | 498.6 | 0.00 | 100 | 273 | 475 | 2026-11-05 |
| 236 | d-vibe-http-cyrusmsk | #162 | D (vibe.d) | **33,000** | 3,233 | 300 | 579 | 0.00 | 85 | 244 | 1,663 | 2026-10-29 |
| 237 | java-spring-boot-nb-99 | #33 | Java (Spring Boot WebFlux) | **32,000** | 3,151 | 9.9 | 27 | 0.00 | 81 | 239 | 763 | 2026-10-26 |
| 237 | goose-native-tbsvttr | #143 | Goose (native, epoll) | **32,000** | 3,150 | 0.6 | 148 | 0.00 | 15 | 44 | 384 | 2026-11-02 |
| 239 | php-symfony-reactphp-gnugat | #616 | PHP (Symfony, ReactPHP) | **30,000** | 2,946 | 105.6 | 234.0 | 0.00 | 88 | 278 | 580 | 2026-12-14 |
| 240 | java-quarkus-wolches | #67 | Java (Quarkus) | **29,000** ᵈ | 2,838 | 306 | 451 | 0.00 | 50 | 164 | 542 | 2026-10-21 |
| 240 | go-iouring-pmatteo | #168 | Go (io_uring, PGO) | **29,000** ʲ | 2,857 | 2.2 | 42 | 0.00 | 21 | 68 | 326 | 2026-10-29 |
| 242 | erlang-cowboy-tbsvttr | #11 | Erlang (Cowboy) | **28,000** | 2,751 | 76 | 174 | 0.00 | 85 | 287 | 1,214 | 2026-10-26 |
| 242 | php-symfony-swoole-gnugat | #615 | PHP (Symfony, Swoole) | **28,000** | 2,726 | 352.0 | 513.7 | 0.00 | 93 | 316 | 287 | 2026-12-14 |
| 244 | go-gin-lincolng4 | #103 | Go (Gin) | **27,000** ᵐ | 2,658 | 1.2 | 4.8 | 0.00 | 42 | 147 | 1,600 | 2026-10-27 |
| 245 | java-flash-relism | #133 | Java (Flash) | **25,000** | 2,449 | 280 | 991 | 0.00 | 38 | 144 | 1,464 | 2026-10-28 |
| 246 | lua-lunet-simbo1905 | #126 | Lua (lunet), behind Nginx | **24,000** ˡ | 2,362 | 20 | 38 | 0.93 | 93 | 366 | 38 | 2026-10-28 |
| 246 | crystal-kemal-faustinoaq | #194 | Crystal (Kemal), behind Nginx | **24,000** ʷ | 2,362 | 24 | 70 | 0.96 | 51 | 201 | 126 | 2026-10-29 |
| 246 | jww-fiber | #328 | Go (Fiber, fasthttp), behind Nginx | **24,000** ᵞ | 2,361 | 28.4 | 76.0 | 0.94 | 49 | 193 | 85 | 2026-11-05 |
| 246 | elisp-emacs-unorig-username | #444 | Emacs Lisp (GNU Emacs, built-in SQLite), behind Nginx | **24,000** ᴼ | 2,359 | 41.0 | 234.0 | 0.96 | 76 | 300 | 108 | 2026-11-14 |
| 246 | go-nethttp-DblD | #475 | Go (net/http, mattn/go-sqlite3), behind Nginx | **24,000** ᶞ | 2,364 | 2.0 | 4.3 | 0.90 | 61 | 240 | 50 | 2026-11-16 |
| 246 | rust-axum-DblD | #476 | Rust (axum, rusqlite), behind Nginx | **24,000** ᶞ | 2,362 | 1.6 | 2.7 | 0.89 | 55 | 217 | 51 | 2026-11-16 |
| 252 | typescript-effect-SeeThruHead | #49 | TypeScript (Effect, Node) | **23,000** | 2,229 | 413 | 765 | 0.00 | 96 | 399 | 623 | 2026-10-26 |
| 253 | d-arsd-hybridcgi-cyrusmsk | #160 | D (arsd hybrid cgi) | **22,000** ʰ | 2,167 | 10 | 97 | 0.00 | 37 | 159 | 1,688 | 2026-10-29 |
| 254 | php-symfony-pklebba | #40 | PHP (Symfony, FrankenPHP) | **21,000** | 2,061 | 186 | 274 | 0.00 | 95 | 428 | 915 | 2026-10-26 |
| 255 | pascal-horse-viniabreu | #134 | Pascal (Horse) | **20,000** | 1,966 | 81 | 111 | 0.00 | 90 | 426 | 270 | 2026-10-28 |
| 256 | c-iouring-Elephantpanda6 | #478 | C (io_uring, SQLite B-tree reads) | **19,500** | 1,921 | 0.4 | 0.6 | 0.00 | 13 | 63 | 109 | 2026-11-16 |
| 257 | csharp-aspnetcore-larsholm | #47 | C# (ASP.NET Core) | **19,000** | 1,854 | 381 | 943 | 0.00 | 57 | 286 | 439 | 2026-10-26 |
| 257 | crystal-kemal-krthr | #146 | Crystal (Kemal) | **19,000** ᵐ | 1,869 | 27 | 153 | 0.00 | 24 | 119 | 1,631 | 2026-10-28 |
| 257 | php-symfony-gnugat | #338 | PHP (Symfony, FrankenPHP) | **19,000** ᵔ | 1,863 | 253 | 608 | 0.00 | 92 | 459 | 1,090 | 2026-11-06 |
| 260 | octave-sockets-unorig-username | #458 | GNU Octave (interpreted server.m, C++ oct-file for epoll sockets + SQLite) | **18,500** | 1,806 | 352.0 | 639.4 | 0.00 | 95 | 488 | 117 | 2026-11-15 |
| 261 | kotlin-springboot-Mindstorm1750 | #66 | Kotlin (Spring Boot, Tomcat, virtual threads) | **18,000** | 1,760 | 397 | 870 | 0.00 | 61 | 323 | 792 | 2026-10-27 |
| 262 | go-laravel-gnugat | #605 | Go (Laravel Go ORM) | **16,000** | 1,567 | 236.4 | 602.3 | 0.00 | 88 | 522 | 721 | 2026-12-09 |
| 262 | python-litestar-przwr | #23 | Python (Litestar) | **16,000** | 1,569 | 259 | 788 | 0.00 | 66 | 391 | 256 | 2026-10-26 |
| 264 | python-fastapi-still-rollin | #461 | Python (FastAPI, uvicorn), behind Nginx | **15,000** | 1,473 | 49.1 | 692.4 | 0.00 | 93 | 587 | 112 | 2026-11-15 |
| 265 | kotlin-ktor-jvm-syorito-hatsuki | #36 | Kotlin (Ktor, JVM) | **14,000** | 1,370 | 370 | 728 | 0.00 | 79 | 536 | 603 | 2026-10-26 |
| 266 | kotlin-ktor-graalvm-noamm9 | #53 | Kotlin (Ktor, GraalVM native) | **10,500** | 1,027 | 356 | 906 | 0.00 | 79 | 715 | 314 | 2026-10-26 |
| 267 | php-codeigniter-melroy89 | #50 | PHP (CodeIgniter, FrankenPHP) | **9,500** | 926 | 332 | 456 | 0.00 | 99 | 995 | 626 | 2026-10-30 |
| 267 | scala-http4s-sideeffffect | #172 | Scala (http4s Ember, Cats Effect), behind Nginx | **9,500** | 934 | 7.0 | 179 | 0.00 | 50 | 498 | 1,392 | 2026-11-01 |
| 269 | ruby-rails-gambitboy | #2 | Ruby (Rails), behind Nginx | **9,000** | 876 | 322 | 443 | 0.00 | 97 | 1,031 | 257 | 2026-10-25 |
| 269 | ruby-rails-tbsvttr | #12 | Ruby (Rails) | **9,000** | 875 | 409 | 562 | 0.00 | 98 | 1,043 | 305 | 2026-10-26 |
| 271 | zsh-ztcp-unorig-username | #459 | Zsh (zsh 5.9 ztcp/zselect loop, small SQLite module), behind Nginx | **8,500** | 833 | 94.6 | 942.5 | 0.00 | 92 | 1,026 | 35 | 2026-11-15 |
| 272 | sql-sqlite3cli-public | #232 | SQL (sqlite3 CLI, Bash accept), behind Nginx | **7,000** | 688 | 167 | 309 | 0.80 | 96 | 1,298 | 258 | 2026-10-31 |
| 273 | c-dreamcast-public | #221 | C (KallistiOS on an emulated Dreamcast in Flycast, SQLite on the SH-4), behind Nginx | **6,000** | 590 | 26.5 | 97.5 | 0.04 | 64 | 1,008 | 319 | 2026-11-02 |
| 274 | bash-socat-framegrace | #89 | Bash (socat, behind Nginx) | **3,500** | 344 | 18 | 43 | 0.00 | 64 | — | 107 | 2026-10-21 |
| 275 | php-laravel-gnugat | #603 | PHP (Laravel 13, Octane on FrankenPHP) | **2,500** | 246 | 54.8 | 97.5 | 0.00 | 86 | 3,250 | 348 | 2026-12-09 |
| 276 | r-plumber2-josiahparry | #242 | R (plumber2), behind Nginx | **2,000** | 195 | 300 | 924 | 0.00 | 86 | 4,103 | 279 | 2026-11-01 |
| 277 | spice-ngspice-public | #220 | SPICE (ngspice + Verilog chip, SQLite in the network card), behind Nginx | **500** | 49 | 246 | 519 | 0.00 | 82 | 15,675 | 29 | 2026-11-01 |
| — | nim-io_uring-NioHast | #132 | Nim (io_uring) | **failed** (hangs) | | | | | | | | 2026-10-21 |
| — | v-fasthttp-ulises-jeremias | #69 | V (fasthttp) | **failed** (install OOM) | | | | | | | | 2026-10-27 |
| — | v-epoll-quaesitor-scientiam | #166 | V (io_uring) | **failed** (install timeout) | | | | | | | | 2026-10-30 |
| — | d-arsd-threadedcgi-cyrusmsk | #161 | D (arsd threaded cgi) | **failed** (0: timeouts at 500 users) | | | | | | | | 2026-10-31 |

ˣ **Rust #82 ran out of load generators first.** One target IP × 4 load generators caps at ~240,000 connections (source
ports). It passed 240,000 at 79 % CPU, so it was re-searched with 3 extra IPv4s on the box and a 5th load generator
(cap ~1.2M): 300,000 failed on latency (p99 888 ms 2-min, CPU 89 %), 293,000/278,000 failed the 5-minute hold on p99,
**264,000 passed**. 360k/480k probes got the app OOM-killed (2 GB box). The 240,000 run on the original setup is consistent
(23,166 req/s, 31 µs/req). Its follow-up **#141** (`b1efee9`, background WAL checkpoints; held, not merged: it
conflicts with the merged #82 folder) scored **230,000** on the standard 4-source-IP setup (22,384 req/s, p95 14 / p99
62 ms, 0 err, 91 % CPU, 37 µs/req, 931 MB, 2026-10-28) and is CPU-bound, not source-port-bound: 240,000 failed at 95 % CPU
(p99 1.5 s). The row above stays on #82's merged code until #141 is rebased and merged.

ᵗ **Blood** is scored at **#645** (`06cab59`, merged 2026-12-23). Its follow-up **#646** (`8ff27b3`, spare provided
buffers after ENOBUFS, capped receive dispatch per pass, oldest-first re-arms; open, not merged because it scored
lower) held **266,000** (25,526 req/s, p95 41.0 / p99 253.4 ms, 0 err, 78 % CPU, 28 µs/req, 1,449 MB, 2026-12-23);
280,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (381 ms / 1.1 s, 85 % CPU), 290,000 failed
the 2-minute probe on p95/p99 (389 ms / 1.2 s), 300,000 on p95/p99 (627 ms / 1.3 s) and 320,000 on p95/p99 (1.8 /
2.5 s, 95 % CPU).

ᵘ **HolyPHP** is scored at its follow-up **#640** at commit **`2d77cfb`** (HolyPHP source re-pinned to `4058fd2`,
2-bit CLOCK page-cache eviction, huge-page response arena, a `raw_cmp` builtin, smaller buffer ring; merged
2026-12-22, above #636's 285,000 row). The 304,000 hold had 0 errors (32,073 req/s during the hold); 320,000 passed
the 2-minute probe but failed the 5-minute hold on p95/p99 (971 ms / 2.6 s, 85 % CPU), 330,000 failed the 2-minute
probe on p95/p99 (1.6 / 3.5 s, 0 err) and 340,000 on errors (11.6 %, connection refused). Its follow-up **#641**
(`bb4e367`, HolyPHP source re-pinned to `8906f43`, `iarr_sort3` builtin; closed by its author mid-run in favour of
#642, not merged) held **300,000** (28,304 req/s, p95 474.4 / p99 990.6 ms, 0 err, 77 % CPU, 24 µs/req, 879 MB,
2026-12-22); 310,000 failed the 2-minute probe on p95/p99 (1.2 / 1.5 s, 86 % CPU) and 320,000 on p95/p99 (804 ms /
1.3 s, 84 % CPU). Its follow-up **#642** (`cf33fc9`, HolyPHP source re-pinned to `334debe`, fused `sb_kv_*` and
`bt_records_check_mono` builtins; not merged because it scored lower, then closed by its author) held **240,000** (23,266 req/s, p95 14.6 /
p99 47.2 ms, 0 err, 58 % CPU, 23 µs/req, 660 MB, 2026-12-22); 250,000, 260,000 and 280,000 failed the 2-minute probe
on p99 (1.6–5.8 s, 0 err) at only 66–80 % CPU. Its follow-up **#644** (`58dca13`, HolyPHP source re-pinned to
`3639cc9`, #642's builtins; open, not merged because it scored lower) held **290,000** (27,547 req/s, p95 154.1 / p99
493.6 ms, 0 err, 74 % CPU, 24 µs/req, 798 MB, 2026-12-23); 300,000 failed the 2-minute probe on p95/p99 (627 ms /
1.0 s, 76 % CPU) and 320,000 on p95/p99 (1.1 / 2.3 s, 85 % CPU); at its newer commit **`1017b65`** (same pin, start.sh
defaults only: head-of-line SLO salvage on, 64 MiB page cache) it held **280,000** (26,666 req/s, p95 22.1 / p99
614.4 ms, 0 err, 70 % CPU, 24 µs/req, 680 MB, 2026-12-23); 290,000, 300,000 and 320,000 failed the 2-minute probe on
p99 (2.0–3.0 s, 0 err, 77–82 % CPU); at its newer commit **`91c61c3`** (HolyPHP source re-pinned to `41a78b9`, SLO
salvage off again) it held **280,000** (26,734 req/s, p95 44.0 / p99 297.2 ms, 0 err, 71 % CPU, 24 µs/req, 666 MB,
2026-12-23); 290,000 and 300,000 failed the 2-minute probe on p95/p99 (0.6–0.8 / 1.0–2.6 s, 78–84 % CPU) and
320,000 on p95/p99 (1.2 / 2.1 s, 87 % CPU); at its newer commit **`89c8fa2`** (same pin, page cache back to 150 MiB)
it held **270,000** (25,880 req/s, p95 22.6 / p99 165.2 ms, 0 err, 68 % CPU, 24 µs/req, 1,068 MB, 2026-12-23);
280,000 failed the 2-minute probe on p95/p99 (686 ms / 1.1 s, 77 % CPU) and 320,000 on p95/p99 (2.5 / 3.2 s, 95 %
CPU); at its newer commit **`e805b37`** (HolyPHP source re-pinned to `deda7f4`, answer budget 384) it held **300,000**
(28,339 req/s, p95 362.6 / p99 713.3 ms, 0 err, 77 % CPU, 24 µs/req, 1,339 MB, 2026-12-23); 310,000 failed the
2-minute probe on p95/p99 (1.4 / 1.6 s, 82 % CPU) and 320,000 on p95/p99 (1.2 / 1.9 s, 88 % CPU); at its newer
commit **`91febda`** (HolyPHP source re-pinned to `8f2734a`, `posix_fadvise(DONTNEED)` on its own checkpoint
slices/WAL) it held **280,000** (26,675 req/s, p95 236.4 / p99 573.1 ms, 0 err, 73 % CPU, 25 µs/req, 822 MB,
2026-12-23); 290,000 and 300,000 failed the 2-minute probe on p95/p99 (236 / 393 ms, 1.2 / 4.5 s, 76–80 % CPU) and
320,000 on p95/p99 (991 ms / 1.4 s, 82 % CPU); at its newer commit **`963c3de`** (HolyPHP source re-pinned to
`5f8fd26`, start.sh tuning: TCP quick-ack, answer budget 192, write batch cap 96, 64 MiB page cache) it held
**270,000** (25,892 req/s, p95 17.3 / p99 78.3 ms, 0 err, 66 % CPU, 23 µs/req, 698 MB, 2026-12-23); 280,000 failed
the 2-minute probe on p95/p99 (692 ms / 1.1 s, 70 % CPU) and 320,000 on p95/p99 (1.3 / 2.5 s, 89 % CPU); at its newer
commit **`0b1dcf7`** (HolyPHP source re-pinned to `2110186`, deferred compaction, quick-ack off, 96 MiB page cache,
warmup query tweaks) it held **219,000** (21,377 req/s, p95 18.9 / p99 309.2 ms, 0 err, 63 % CPU, 27 µs/req, 564 MB,
2026-12-23); 230,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (261 ms / 3.3 s, 63 % CPU),
240,000 failed the 2-minute probe on p95/p99 (447 ms / 1.7 s, 69 % CPU) and 320,000 on p95/p99 (3.5 / 4.7 s, 95 %
CPU); at its newer commit **`c2b8e5a`** (HolyPHP source re-pinned back to `5f8fd26`, full warmup, 150 MiB page cache,
no deferred compaction, write batch cap 192) it held **199,000** (19,554 req/s, p95 16.9 / p99 620.6 ms, 0 err, 56 %
CPU, 27 µs/req, 1,158 MB, 2026-12-23); 220,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99
(16 ms / 1.8 s, 58 % CPU), as did 209,000 (16 ms / 1.3 s), and 230,000, 240,000 and 320,000 failed the 2-minute
probe on p95/p99 (83 ms / 2.3 s, 924 ms / 2.9 s, 1.1 / 1.5 s); at its newer commit **`aa26ee7`** (HolyPHP source
re-pinned to `e70bf38`, quick-ack export dropped) it held **230,000** (22,350 req/s, p95 16.9 / p99 408.6 ms, 0 err,
59 % CPU, 24 µs/req, 1,261 MB, 2026-12-23); 240,000 failed the 2-minute probe on p95/p99 (229 ms / 1.5 s, 65 % CPU)
and 320,000 on p95/p99 (4.3 / 5.0 s, 94 % CPU); at its newer commit **`23576d2`** (full `mlock` fix, libc re-pin)
it held **230,000** (22,379 req/s, p95 13.9 / p99 31.1 ms, 0 err, 58 % CPU, 24 µs/req, 1,197 MB, 2026-12-23);
240,000 failed the 2-minute probe on p95/p99 (51 ms / 1.2 s, 62 % CPU) and 320,000 on p95/p99 (2.1 / 2.7 s, 87 %
CPU). Before that
it was scored at
**#636** at commit **`ad9e7d2`** (**285,000**, HolyPHP source re-pinned to `31acfdc`,
150 MiB custom page cache, index warmup at startup, the periodic full-DB page-cache drop off by default; merged
2026-12-22, above #490's 270,000 row). The 285,000 hold had 0 errors (30,093 req/s during the hold); 300,000 passed
the 2-minute probe but failed the 5-minute hold on p95/p99 (1.4 / 2.2 s, 85 % CPU), 310,000 failed the 2-minute probe
on p95/p99 (713 ms / 1.3 s) and 320,000 on p95/p99 (1.2 / 1.3 s, 91 % CPU). Its follow-up **#637** (`db514a6`,
HolyPHP source re-pinned to `fb89d9c`, record parsing on B-tree cursor payloads, larger checkpoint hold, 12 ms write
window; not merged: not above 285,000) held **270,000** (25,885 req/s, p95 20.4 / p99 142.3 ms, 0 err, 68 % CPU,
24 µs/req, 887 MB, 2026-12-22); 280,000 failed the 2-minute probe on p95/p99 (345 ms / 1.1 s, 74 % CPU) and 320,000
on p95/p99 (2.2 / 3.5 s, 88 % CPU). Its next follow-up **#639** (`bbfacfa`, HolyPHP source re-pinned to `ab3572c`,
no mid-run `MADV_COLLAPSE`; not merged: not above 285,000) also held **270,000** (25,869 req/s, p95 24.5 / p99
303.2 ms, 0 err, 68 % CPU, 24 µs/req, 938 MB, 2026-12-22); 280,000 failed the 2-minute probe on p95/p99 (117 ms /
1.1 s, 74 % CPU) and 320,000 on p95/p99 (1.7 / 2.2 s, 93 % CPU). Before that it was scored at **#490** at
commit **`bcf0061`** (**270,000**, 25,816 req/s, p95 234.0 / p99 584.6 ms, 84 % CPU, 29 µs/req, 1,325 MB,
2026-11-17; mixed-ring loop again, larger response-buffer and send-chunk pools, circular FIFOs, SQLite opened through
the built-in `unix-excl` VFS by default; merged 2026-11-17, above #447's 260,000 row). That 270,000 hold had 0 errors (28,515 req/s during the hold); 280,000
failed the 2-minute probe on p95/p99 (788 / 933 ms, 88 % CPU) and 320,000 on p95/p99 (2.5 / 3.4 s, 99 %). Its
follow-up **#497** (`08da156`, `start.sh` defaults, opt-in eventfd mode; not merged: not above 270,000) held
**257,000** (24,746 req/s, p95 79.9 / p99 220.5 ms, 0 err, 78 % CPU, 29 µs/req, 1,048 MB, 2026-11-17); 270,000 passed
the 2-minute probe but failed the 5-minute hold on p95/p99 (348.5 ms / 1.1 s, 83 % CPU), 280,000 failed the 2-minute
probe on p95/p99 (943 ms / 1.5 s) and 320,000 on p95/p99 (2.2 / 3.0 s). Its follow-up **#510** (`9deb265`, feed tail
walk and 1 ms group commit; not merged: not above 270,000) held **266,000** (25,457 req/s, p95 234.0 / p99 685.5 ms,
0 err, 82 % CPU, 29 µs/req, 1,202 MB, 2026-11-18); 280,000 passed the 2-minute probe but failed the 5-minute hold on
p95/p99 (828 ms / 1.2 s, 88 % CPU), 290,000 failed the 2-minute probe on p99 (1.6 s) and 300,000 on p95/p99
(1.1 / 1.9 s). Its follow-up **#511** (`82f5a50`, 16 KiB receive buffers and kernel-default send buffers; not
merged: ties 270,000, not above it) held **270,000** (25,849 req/s, p95 138.1 / p99 359.0 ms, 0 err, 84 % CPU,
29 µs/req, 911 MB, 2026-11-18); 280,000 failed the 2-minute probe on p95/p99 (567 / 845 ms, 87 % CPU) and 320,000 on
p95/p99 (2.6 / 2.8 s). Its follow-up **#513** (`28a35be`, #511's buffers plus #510's feed tail walk and 1 ms
group commit; not merged: not above 270,000) held **266,000** (25,506 req/s, p95 131.4 / p99 297.2 ms, 0 err, 80 % CPU,
28 µs/req, 1,537 MB, 2026-11-18); 280,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (413 ms /
1.0 s, 85 % CPU), 290,000 failed the 2-minute probe on p95/p99 (804 ms / 1.0 s) and 300,000 on p95/p99 (1.9 / 4.4 s).
Its follow-up **#515** (`12aa203`, checkpoint worker at nice 10; not merged: not above 270,000) held **257,000**
(24,730 req/s, p95 97.5 / p99 282.8 ms, 0 err, 77 % CPU, 28 µs/req, 727 MB, 2026-11-18); 270,000 passed the 2-minute
probe but failed the 5-minute hold on p95/p99 (742 ms / 1.7 s, 82 % CPU), 280,000 failed the 2-minute probe on p95/p99
(991 ms / 1.9 s) and 320,000 on p95/p99 (2.8 / 3.5 s). Its follow-up **#541** (`6a20200`, memory-model compiler,
SQLite binding split out, `HPHP_BATCH_N` 256; not merged: not above 270,000) held **209,000** (20,476 req/s, p95 17.1 /
p99 328.3 ms, 0 err, 63 % CPU, 29 µs/req, 582 MB, 2026-11-28); 220,000 passed the 2-minute probe but failed the
5-minute hold on p99 (5.8 s), 230,000 failed the 2-minute probe on p99 (2.5 s), 240,000 on p95/p99 (2.5 / 5.2 s) and
320,000 on p95/p99 (5.3 / 6.7 s, 100 % CPU). Its follow-up **#631** (`facd44b`, HolyPHP v2 native compiler from
the pinned HolyPHP source, SQLite 3.54.1, on-box PGO; not merged: ties 270,000, not above it) held **270,000**
(25,849 req/s, p95 27.8 / p99 469.7 ms, 0 err, 73 % CPU, 26 µs/req, 936 MB, 2026-12-21); 280,000 failed the 2-minute
probe on p99 (2.8 s) and 320,000 on p95/p99 (2.1 / 7.5 s). Its follow-up **#632** (`5a8193f`, HolyPHP source
re-pinned to `04543bc`, hot-path linker script and LTO bundle; not merged: ties 270,000, not above it) held **270,000**
(25,854 req/s, p95 24.9 / p99 455.9 ms, 0 err, 71 % CPU, 25 µs/req, 757 MB, 2026-12-21); 280,000 failed the 2-minute
probe on p95/p99 (374 ms / 4.2 s) and 320,000 on p95/p99 (2.1 / 7.8 s). Its follow-up **#635** (`5f5bf90`, HolyPHP
source re-pinned to `8956534`, new PGO training and `start.sh` defaults; not merged: not above 270,000) held
**260,000** (25,014 req/s, p95 18.9 / p99 97.5 ms, 0 err, 66 % CPU, 24 µs/req, 535 MB, 2026-12-22); 270,000 failed
the 2-minute probe on p95/p99 (551 ms / 1.2 s), 280,000 on p95/p99 (134 ms / 1.2 s) and 320,000 on p95/p99
(1.4 / 1.8 s).
Before that
it was scored at **#447** at commit **`4c0adfb`** (**260,000**, 24,961 req/s, p95 154.1 / p99 658.8 ms, 79 % CPU, 29
µs/req, 782 MB, 2026-11-16; per-ring receive-recovery FIFO, buffer reserve fix, pooled multi-seek result structs on
top of the shim VFS and per-batch B-tree cursors; merged 2026-11-16, above #418's 250,000 row). That 260,000 hold had
0 errors; 270,000 failed the 2-minute probe on p95/p99 (812 ms / 2.0 s, 82 % CPU), 280,000 on p95/p99 (1.2 / 2.3 s, 89
%) and 320,000 on p95/p99 (2.6 / 3.0 s, 97 %). Its follow-up **#481** (`4f268f4`, deferred submits and forced enter
on by default, batch 256, larger response-buffer pool; not merged: not above 260,000, later closed by its author)
held **257,000** (24,702 req/s, p95 222.7 / p99 479.1 ms, 0
err, 85 % CPU, 31 µs/req, 737 MB, 2026-11-17); 270,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99
(3.2 / 4.3 s, 90 % CPU), 280,000 failed the 2-minute probe on p95/p99 (757 ms / 1.3 s, 90 %) and 320,000 on p95 (2.4 s,
96 %). Before that it was scored at **#418** at commit **`0dde0df`** (**250,000**, 24,124 req/s, p95 91.9 / p99
297.2 ms, 82 % CPU, 31 µs/req, 1,334 MB, 2026-11-13; restarts the SQLite WAL after background checkpoints; merged
2026-11-13, above #336's 244,000 row). That 250,000 hold had 0 errors; 260,000 failed the 2-minute
probe on p95/p99 (728 / 879 ms, 85 % CPU), 280,000 on p95 (1.2 s, 93 %) and 320,000 on p95 (2.8 s, 100 %). Its later
follow-up **#420** (`f1f8d45`, `unix-excl` VFS + WAL-write-coalescing shim VFS; held, not merged: not above 250,000)
held **230,000** (22,342 req/s, p95 84.8 / p99 483.9 ms, 0 err, 74 % CPU, 30 µs/req, 653 MB, 2026-11-13); 240,000
failed the 2-minute probe on p95/p99 (529 / 742 ms, 77 % CPU) and 320,000 on p95 (4.2 s, 100 %). Re-run at
`71bd2c7` (`start.sh` back to the default VFS, runtime speedups kept; held, not merged: ties 250,000, not above it) it
held **250,000** (24,106 req/s, p95 149.6 / p99 300.2 ms, 0 err, 82 % CPU, 31 µs/req, 1,282 MB, 2026-11-13); 260,000
failed the 2-minute probe on p95/p99 (1.6 / 2.9 s, 87 % CPU). Its next follow-up **#447** (`aa6f126`, shim VFS for WAL
write coalescing on by default, B-tree cursors reused per batch; held, not merged: not above 250,000) held **240,000**
(23,257 req/s, p95 39.0 / p99 182.5 ms, 0 err, 73 % CPU, 29 µs/req, 770 MB, 2026-11-14); 250,000 and 260,000 failed the
2-minute probe on p95/p99 (1.3 / 5.4 s at 79 % CPU, 9.0 / 10.3 s at 89 %), 280,000 on p95/p99 (1.6 / 2.2 s, 88 %) and
320,000 on p95 (2.9 s, 100 %). Before that
it was scored at **#336** at commit **`4758859`** (**244,000**, 23,557 req/s, p95 128.8 / p99 735.0 ms, 81 % CPU, 31
µs/req, 907 MB, 2026-11-07; forced PASSIVE checkpoint through `sqlite3_wal_checkpoint_v2`, extended error codes; merged
2026-11-07, above the 230,000 row). That 244,000 hold had 0 errors; 257,000 and 270,000 passed the 2-minute probe but failed the 5-minute hold on p95 (4.6 / 13.8 s), 280,000 failed
the 2-minute probe on p95 (9.4 s, 76 % CPU) and 320,000 on p95 (2.9 s, 100 % CPU). Its later follow-up **#348**
(`8dabf64`, shim WAL-coalescing VFS; held, not merged: not above 244,000) held **238,000** (23,050 req/s, p95 46.2 /
p99 258.5 ms, 0 err, 81 % CPU, 32 µs/req, 1,366 MB, 2026-11-07); 250,000 passed the 2-minute probe but failed the
5-minute hold on p95 (2.7 s), and 260,000 / 280,000 failed the 2-minute probe (p99 1.9 s / p95 1.0 s). Before that it was scored at #336 at
**`94645de`** (**230,000**, 22,367 req/s, p95 28.4 / p99 231.7 ms, 81 % CPU, 33 µs/req, 1,069 MB; 1 ms write wait, small
socket buffers on its own listeners; above #321's 228,000, but not merged: the head moved to `4dec92c` and then `21703ba` during the run, and
`21703ba` is queued). The 230,000 hold had 0.89 % errors (73,737 HTTP 500s, all on `POST /posts/:id/like` and
`POST /posts`, about 12 % of writes), under the 1 % limit; 240,000 failed the 2-minute probe on p95/p99 (9.4 / 10.0 s,
71 % CPU) and 320,000 on p95 (2.8 s, 100 % CPU), 0 errors in both. #336 at **`7d59dc9`** (inline post-record decode
from the cursor, BUSY retry) held **226,000** (22,013 req/s, p95 21.1 / p99 123.8 ms, 0 err, 79 % CPU, 33 µs/req,
1,064 MB, 2026-11-07), not above 230,000, so the row stays at `94645de`; 250,000 passed the 2-minute probe but 250,000
and 238,000 failed the 5-minute hold on p95 (14.3 / 10.7 s). The head then moved to `4758859`, scored above. Before
that it was scored at its merged follow-up
**#321** (`b3e1e26`, single-ring accept handover by default, merged
2026-11-06; above #307's 210,000). The 228,000 hold had 0.46 % errors (37,386 HTTP 500s, all on `POST /posts/:id/like`
and `POST /posts`, about 6 % of writes), under the 1 % limit; 240,000 passed the 2-minute probe but failed the 5-minute
hold on p95 (10.6 s), and 250,000–320,000 failed the 2-minute probe. Before that it was scored at **#307** (`5cf1f18`,
**210,000**, merged 2026-11-04; replaces closed #306/#304:
INSERT…RETURNING reset before rollback, 6 rings by default, accept depth 512). 220,000 failed the 2-minute probe on
refused connections (68.5 % errors, 35 % CPU) and 240,000 on p95/p99 (8.2 / 8.8 s, 73 % CPU, 0 errors). Its later
follow-up **#312** (`64d470e`, 8 SO_REUSEPORT listeners; not merged: not above 210,000) held **200,000** (19,683
req/s, p95 11.9 / p99 85.7 ms, 0 err, 73 % CPU, 34 µs/req, 1,125 MB, 2026-11-05); 210,000 and 220,000 failed the
2-minute probe on refused connections (43 % / 64 % errors) and 240,000 on p95/p99 (9.7 / 10.4 s). Its next
follow-up **#321** (`bf6fdd2`, reuseport listener group + accept rearm; not merged: not above 210,000) also held
**200,000** (19,683 req/s, p95 10.5 / p99 50.1 ms, 0 err, 74 % CPU, 35 µs/req, 1,306 MB, 2026-11-05); 210,000 passed
the 2-minute probe but failed the 5-minute hold on refused connections (68 % errors), 220,000 failed the 2-minute probe
on refused connections and 240,000 on p95 (8.5 s). Re-run at its newer head **`b92dd52`** (JSON parser memory-leak
fix; not merged: not above 210,000) it held **179,000** (17,618 req/s, p95 5.8 / p99 18.3 ms, 0 err, 67 % CPU, 35 µs/req,
1,218 MB, 2026-11-05); 200,000–230,000 passed the 2-minute probe, but every 5-minute hold from 230,000 down to 188,000
failed (p95 8–11 s at 230k/208k, 40–70 % refused connections at 219k/198k/188k). Re-run at **`d24b07f`** (bitfield-packed
connection state, 1,024 provided buffers; not merged: not above 210,000; newer head `a358963` queued) it held **190,000**
(18,698 req/s, p95 7.5 / p99 36.8 ms, 0 err, 70 % CPU, 35 µs/req, 1,185 MB, 2026-11-06); 200,000 passed the 2-minute
probe but failed the 5-minute hold on refused connections (89 % errors), 210,000/220,000 failed the 2-minute probe on
p95 (6.2 / 2.6 s) and 240,000 on refused connections (74 %). Re-run at **`a358963`** (7-bit send-queue counter; not
merged: not above 210,000; newer head `ef334b5` queued) it held **167,000** (16,441 req/s, p95 5.0 / p99 15.9 ms, 0.002 %
err, 63 % CPU, 36 µs/req, 1,145 MB, 2026-11-06); 180,000–195,000 passed the 2-minute probe, but the 5-minute holds at
195,000/185,000 failed on refused connections (17 % / 70 %) and 176,000 on p95 (4.7 s). Its earlier
follow-up **#304** (`cbdb08d`, `-O3 -march=native -flto`, background checkpoint
thread, batched B-tree reads, default unix VFS; not merged: its head moved to `d9aace0` during the run and #304 was then
closed unmerged) scored **179,000** (17,574 req/s, p95 91.9 / p99 401 ms, 0 err, 65 % CPU, 34 µs/req, 1,172 MB,
2026-11-04). 188,000–230,000 failed the 5-minute hold: from 198,000 up on HTTP 500s (1.5–5.7 %),
and 188,000 on refused connections (36 % errors, 60 % CPU). #304's earlier head `7f2a823` scored 135,000 (below). Its
merged #280 code (`b074068`, generic io_uring runtime, merged 2026-11-02) held **152,000** (14,892 req/s, p95 208 / p99
672 ms, 0 err, 62 % CPU, 39 µs/req, 703 MB, 2026-11-02; 160,000 failed the 5-minute hold on p99 2.96 s at 64 % CPU,
0 errors), which replaced the merged #235 row (`1569472`, 145,000,
2026-11-01), which replaced the merged #204 row (epoll, 76,000, 2026-10-30). #235: 150,000 failed the 2-minute probe on
p95 (567 ms, 93 % CPU, 0 errors). Earlier follow-up heads (#213 / #227): `7a3f61e` scored 135,000 and `8ee9c5a` 130,000 (2026-10-31),
`c935dfe` 64,000 (timeouts at ~70 % CPU) and `96aa4f5` 110,000 (2026-10-30). Its later follow-up **#268**
(`56b5187`, CQE batching + epoll overflow + C record decoding; held, not merged: it didn't beat the merged row) scored
**100,000** (9,755 req/s, p95 421 / p99 943 ms, 0 err, 80 % CPU, 76 µs/req, 346 MB, 2026-11-02). 105,000–120,000 failed
the 2-minute probe on p95/p99 (83–94 % CPU, 0 errors). #268's next head `28db5bb` (generic io_uring runtime: direct
descriptors, multishot accept/recv, 5 rings) scored **157,000** (15,401 req/s, p95 198 / p99 352 ms, 0 err, 65 % CPU,
39 µs/req, 711 MB, 42/42, 2026-11-02; 165,000 failed the 5-minute hold on p99 1.23 s), but #268 was closed unmerged
during the run; #280 replaced it. #304's first head `7f2a823` (same changes, unix-excl VFS) scored
**135,000** (13,248 req/s, p95 24.5 / p99 646 ms, 0.59 % err = HTTP 500 on 23,480 likes and 4,500 posts, 55 % CPU,
39 µs/req, 1,244 MB, 2026-11-04). 140,000 failed the 2-minute probe on p95/p99 (2.15 / 2.68 s, 53 % CPU, 0 errors);
160,000 failed with 1.33 % HTTP 500s. Its later follow-up **#336** (`e5dd49f`, low-overhead SQLite build defaults +
JSON1 batched group-commit writes; not merged: not above 228,000; newer head `e19285b` queued) held **147,000** (14,473
req/s, p95 3.3 / p99 8.8 ms, 0 err, 51 % CPU, 33 µs/req, 803 MB, 42/42, 2026-11-06); 155,000 passed the 2-minute probe
but failed the 5-minute hold on refused connections (84 % errors), 160,000 failed the 2-minute probe the same way (83 %).
Re-run at **`e19285b`** (low-overhead SQLite build defaults only; not merged: not above 228,000) it held **208,000**
(20,392 req/s, p95 11.0 / p99 104.5 ms, 0 err, 72 % CPU, 33 µs/req, 1,118 MB, 42/42, 2026-11-06); 220,000/230,000 passed
the 2-minute probe, but the 5-minute holds at 230,000/219,000 failed on p95 (7.5 / 6.9 s, with a few hundred HTTP 500s),
240,000 failed the 2-minute probe on p95 (7.0 s) and 320,000 on p95 (13.7 s).

ʸ **scala-netty-jacksonhoran** stays on its merged #107 row. Its follow-up **#149** (`4430836`, rejects tokens
without `exp`; held, not merged: it didn't beat the merged row) scored **83,000** (8,128 req/s, p95 325 / p99 627 ms,
0 err, 85 % CPU, 97 µs/req, 820 MB, 2026-11-01). CPU-bound: 85,000 failed the 2-minute probe on p95 (665 ms, 88 % CPU).

ʳ **rust-native-M3M0KA** stays on its merged #265 row. Its follow-up **#266** (`6257d92`, off-loop WAL checkpointer;
held, not merged: it didn't beat the merged row) scored **155,000** (15,143 req/s, p95 389 / p99 820 ms, 0 err, 96 % CPU,
59 µs/req, 1,326 MB, 2026-11-02). CPU-bound: 200,000 passed the 2-minute probe but the 5-minute holds from 200,000 down to
163,000 all failed on p95/p99 at 96 % CPU. Its follow-up **#275** (`c520aa0`, one `SO_REUSEPORT` listener per worker,
rebase of #274; held, not merged: it didn't beat the merged row) scored **209,000** (20,445 req/s, p95 110 / p99 256 ms,
0 err, 89 % CPU, 40 µs/req, 1,176 MB, 2026-11-02). CPU-bound: 220,000 passed the 2-minute probe but failed the 5-minute
hold (p95 470 / p99 1,094 ms at 91 % CPU). Its follow-up **#276** (`5dc0b21`, POSTs on a dedicated SQLite writer thread;
held, not merged: it didn't beat the merged row) scored **220,000** (21,374 req/s, p95 208 / p99 665 ms, 0 err, 91 % CPU,
39 µs/req, 1,351 MB, 2026-11-02). CPU-bound: 230,000 failed the 2-minute probe on p95/p99 (509 ms / 1.43 s at 93 % CPU).
Its follow-up **#282** (`54ef366`, bounded writer queue on a second SQLite connection; held, not merged: it didn't beat
the merged row) scored **64,000** (6,096 req/s, p95 0.5 / p99 2.9 ms, 0.47 % err, 31 % CPU, 47 µs/req, 609 MB,
2026-11-03). Connection-capped, not CPU-bound: from 67,000 up the probes failed on TCP connect timeouts at ~31 % CPU.
Its follow-up **#285** (`f3d9412`, io_uring transport fixes on top of #282; held, not merged: it didn't beat the merged
row) scored **143,000** (14,074 req/s, p95 5.0 / p99 41 ms, 0 err, 69 % CPU, 46 µs/req, 1,359 MB, 2026-11-03).
Connection-capped, not CPU-bound: 150,000 passed the 2-minute probe but failed the 5-minute hold, and 155,000/160,000
failed the 2-minute probe, on refused connections at ~70 % CPU.
Its follow-up **#429** (`659f445`, bounded epoll input-buffer pool, 6 workers; held, not merged: it didn't beat the
merged row) scored **185,000** (18,160 req/s, p95 125 / p99 335 ms, 0 err, 91 % CPU, 47 µs/req, 1,354 MB, 2026-11-14).
CPU-bound: 195,000 passed the 2-minute probe but failed the 5-minute hold (p95 393 / p99 1,083 ms at 92 % CPU). (Its
first run was discarded: the target's disk filled up during its holds.)
Its follow-up **#449** (`8bb2212`, bounds completed epoll input buffers; held, not merged: it didn't beat the merged
row) scored **175,000** (17,202 req/s, p95 73.8 / p99 216 ms, 0 err, 87 % CPU, 47 µs/req, 1,328 MB, 2026-11-15).
CPU-bound: 180,000 failed the 2-minute probe on p95/p99 (1.04 s / 1.87 s at 92 % CPU). Its WAL grew past 4 GB during
the 5-minute hold (not checkpointed under load), which nearly filled the target's disk; the hold itself was clean.
Its follow-up **#525** (`7d359e1`, single-owner multi-ring io_uring, off-loop WAL checkpointer; held, not merged: it
didn't beat the merged row) scored **209,000** (20,463 req/s, p95 96.5 / p99 198 ms, 0 err, 77 % CPU, 35 µs/req, 514 MB,
2026-11-19). 220,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (256 ms / 1.22 s at 82 % CPU);
230,000 failed the 2-minute probe on refused connections (74 % err at 96 % CPU).
Its replacement **#539** (`e6eccd8`, supersedes #525: io_uring error recovery, deeper accept queue, off-loop WAL
checkpointer; held, not merged: it didn't beat the merged row) scored **200,000** (19,680 req/s, p95 9.3 / p99 159 ms,
0 err, 74 % CPU, 35 µs/req, 501 MB, 2026-11-27). 210,000 failed the 2-minute probe on p95/p99 (2.26 s / 11.1 s at 81 %
CPU); 220,000 failed it on refused connections (70 % err at 99 % CPU).

ᶻ **swift-iouring-Tabonx** stays on its merged #173 row. Its follow-up **#293** (`38868fc`; held, not merged: it
didn't beat the merged row, it tied it) also held **219,000** (21,352 req/s, p95 16.9 / p99 567 ms, 0 err, 63 % CPU,
27 µs/req, 692 MB, 2026-11-05). 230,000 passed the 2-minute probe but failed the 5-minute hold on p99 (1.21 s at 67 % CPU,
0 errors); 240,000 failed the 2-minute probe on p99 (3.6 s).

ᵝ **dexlang-iouring-tuned-ensamuel7** stays on its merged #279 row. Its follow-up **#324** (`77d6003`, dex v0.9.31,
leaner JSON writer, like-index fast path; held, not merged: it didn't beat the merged row) scored **190,000** (18,631
req/s, p95 225 / p99 338 ms, 0 err, 76 % CPU, 38 µs/req, 649 MB, 2026-11-05). 200,000 passed the 2-minute probe but
failed the 5-minute hold on p99 (2.2 s at 81 % CPU, 0 errors); 210,000 failed the 2-minute probe on p99 (2.8 s) and
220,000 / 240,000 on refused connections (68 % / 1.3 % errors). Re-run at `8f633c4` (dex pinned back to v0.9.26):
**195,000** (19,107 req/s, p95 244 / p99 349 ms, 0 err, 79 % CPU, 38 µs/req, 1,221 MB, 2026-11-05); 200,000 failed the
2-minute probe on p99 (2.4 s), 240,000 on refused connections (81 % errors), so still not above the merged row.
Control run at `439fb17` (code byte-identical to the merged #279 version, README only): **190,000** (18,611 req/s, p95
256 / p99 679 ms, 0 err, 78 % CPU, 39 µs/req, 1,137 MB, 2026-11-06); 195,000 and 200,000 failed the 2-minute probe on
p99 (1.3 s / 1.8 s, 0 errors), 240,000 on refused connections (42 % errors). Re-run at `f4be994` (dex v0.9.32,
`http.gather`): **175,000** (17,144 req/s, p95 248 / p99 425 ms, 0 err, 68 % CPU, 37 µs/req, 805 MB, 2026-11-08);
180,000 and 200,000 failed the 2-minute probe on p99 (1.2 s / 1.7 s, 0 errors), 240,000 on refused connections (72 %
errors). Re-run at `28151db` (checkpointer sync before RESTART, 64 MB chunk size, `http.gather(64, 250)`): **190,000**
(18,665 req/s, p95 43 / p99 804 ms, 0 err, 72 % CPU, 36 µs/req, 1,317 MB, 2026-11-08); 195,000 failed the 2-minute
probe on p99 (2.1 s, 0 errors), 200,000 / 240,000 on refused connections (76 % / 82 % errors). Re-run at `bb2b6c2`
(dex v0.9.33, busy handler, reads don't wait for the checkpoint restart, writes parked with `http.later`): **185,000**
(18,210 req/s, p95 4.9 / p99 32 ms, 0 err, 68 % CPU, 35 µs/req, 1,230 MB, 2026-11-08); 190,000 and 200,000 failed the
2-minute probe on p99 (1.0 s / 3.0 s, 0 errors), 240,000 on refused connections (65 % errors). Re-run at `17fdb72`
(dex v0.9.40, one multishot receive per connection, program unchanged): **195,000** (19,173 req/s, p95 12.8 / p99 535
ms, 0 err, 73 % CPU, 35 µs/req, 831 MB, 2026-11-12); 200,000 failed the 2-minute probe on p99 (1.2 s, 0 errors),
240,000 / 320,000 on refused connections (71 % / 59 % errors).

ᵟ **rust-iouring-tbsvttr** stays on its merged #323 row. Its follow-up **#325** (`f87f432`, PCACHE2 max-key truncate
filter, coalescing WAL shim VFS, interpolated B-tree descent for /feed; held, not merged: it didn't beat the merged row)
scored **250,000** (24,128 req/s, p95 36.4 / p99 158.8 ms, 0 err, 70 % CPU, 26 µs/req, 1,225 MB, 2026-11-05). 260,000
and 280,000 failed the 2-minute probe on p99 (2.26 s at 76 % CPU / 3.30 s at 85 % CPU, 0 errors).
Re-run at `f4aa4cb` (drops the PCACHE2 filter and shim VFS for plain `unix-excl`, monotonic B-tree steps for
consecutive ids): **270,000** (25,827 req/s, p95 82.3 / p99 243.6 ms, 0 err, 81 % CPU, 28 µs/req, 1,003 MB,
2026-11-06), the same as the merged row, so not merged; 280,000 failed the 2-minute probe on p99 (1.16 s at 85 % CPU,
0 errors). Re-run at `6bd89a6` (WAL checkpoint tail hold cap, direct user lookup, SHA-NI JWT): **250,000** (24,128
req/s, p95 54.8 / p99 165.2 ms, 0 err, 74 % CPU, 28 µs/req, 1,293 MB, 2026-11-06), below the merged row, so not
merged; 260,000 failed the 2-minute probe on p99 (2.03 s at 75 % CPU, 0 errors).

ᵋ **objc-uring-delneg** is scored at its follow-up PR **#326** (`1baccb2`, merged: 64 answers per pass, 10 ms
group-commit window, TCP_DEFER_ACCEPT); 300,000 failed the 2-minute probe on p99 (8.0 s at 87 % CPU, 0 errors). Its
merged #154 code (`1fe6941`, stock SQLite 3.54.1) held 280,000 (26,741 req/s, p95 35 / p99 227 ms, 79 % CPU,
2026-10-31) and its earlier #154 run (`10067c1`, with a SQLite source patch) 240,000. Earlier #326 runs all held
**280,000**: `197ad57` (PCACHE2 page cache, newest-first answers once a backlog builds; 26,714 req/s, p95 189.9 / p99
348.5 ms, 2026-11-05), `2b4d6d8` (`--lifocap` tuning; 26,702 req/s, p95 82.3 / p99 567.4 ms, 2026-11-05) and `1ae8cff`
(shim WAL VFS, PCACHE2 on huge pages, per-feed-position B-tree cursors; 26,731 req/s, p95 25.4 / p99 236.4 ms,
2026-11-06); 290,000 failed the 2-minute probe each time.

ᵠ **bun-yatta-psrockstar098** stays on its merged #179 row. Its follow-up **#329** (`ebc7969`, Bun.CryptoHasher JWT
verify, local JSON helper, ASCII length fast path; held, not merged: it didn't beat the merged row, it tied it) also held
**71,000** (6,551 req/s, p95 51.6 / p99 73.8 ms, 0.93 % err = connect timeouts, 91 % CPU, 130 µs/req, 212 MB,
2026-11-06). 75,000 passed the 2-minute probe but failed the 5-minute hold on connect timeouts (1.59 % at 91 % CPU);
78,000 and 80,000 failed the 2-minute probe the same way (1.36 % / 1.68 %). The next follow-up **#330** (`e7cc30b`,
#329 plus `wal_autocheckpoint = 50000`; held, not merged: it tied the merged row too) also held **71,000** (6,556 req/s,
p95 2.7 / p99 107.7 ms, 0.93 % err = connect timeouts, 100 % CPU, 143 µs/req, 409 MB, 2026-11-06), with the same
75,000 5-minute failure (1.59 % timeouts).

ᵡ **c-iouring-le0nvfx** is scored at its follow-up PR **#352** at commit **`3e10490`** (bigger recv/drain batches, PCACHE2
truncate-skip wrapper); above the merged #341's 210,000, but not merged: the head moved during the run. The newer head
**`db02644`** held **200,000** (19,683 req/s, p95 12.9 / p99 85.7 ms, 0 errors, 71 % CPU, 875 MB, 2026-11-07; 210,000
and 220,000 failed their 2-minute probes on p99, 2.31 / 1.27 s), below this row, so it isn't merged. **`5318219`** restores the `3e10490` tree unchanged and held
**210,000** (20,573 req/s, p95 21.7 / p99 256.0 ms, 0 errors, 78 % CPU, 670 MB, 2026-11-08; 220,000 failed its 2-minute
probe on p95/p99, 0.55 / 1.75 s), not above this row or the merged 210,000, so it isn't merged either. The next head
**`9748f27`** (README-only change on top of `5318219`) held **209,000** (20,438 req/s, p95 49.6 / p99 608.4 ms, 0 errors,
78 % CPU, 700 MB, 2026-11-08; 220,000 passed its 2-minute probe but failed the 5-minute hold on p95/p99, 2.93 / 6.63 s),
so it isn't merged either. **`66aff42`** (README-only change, same server code) held **209,000**
(20,477 req/s, p95 18.7 / p99 218.3 ms, 0 errors, 76 % CPU, 681 MB, 2026-11-08; 220,000 passed its 2-minute probe but
failed the 5-minute hold on p99, 1.40 s), so it isn't merged either. **`806aaa6`** (WAL checkpoint in a
separate helper process, credits #289) held **210,000** (20,565 req/s, p95 77.6 / p99 246.0 ms, 0 errors, 72 % CPU,
736 MB, 2026-11-08; 220,000 failed its 2-minute probe on p95/p99, 1.00 / 2.15 s), not above this row, so it isn't
merged either. **`0012110`** (reverts `806aaa6`; same server code as `3e10490`) held **200,000**
(19,684 req/s, p95 12.1 / p99 46.2 ms, 0 errors, 74 % CPU, 636 MB, 2026-11-08; 210,000 failed its 2-minute probe on
p95/p99, 0.20 / 1.99 s), so it isn't merged either. The next head **`3949a1a`** (README-only change, same server
code) held **219,000** (21,366 req/s, p95 69.5 / p99 231.7 ms, 0 errors, 81 % CPU, 1,185 MB, 2026-11-08; 230,000
passed its 2-minute probe but failed the 5-minute hold on p99, 1.08 s), above the merged 210,000 but not this row, so
it is held for the organizer. The next head **`4ea8223`** (WAL checkpoint tail tuning, credits #354) held
**210,000** (20,531 req/s, p95 143.7 / p99 713.3 ms, 0 errors, 80 % CPU, 667 MB, 2026-11-08; 220,000 failed its
2-minute probe on p99, 1.32 s), not above this row or the merged 210,000, so it isn't merged. The next head
**`5e0cb7e`** (drops `4ea8223`'s bulk checkpoint rounds and fdatasyncs, keeps nice 5 and 64 MiB chunks) held
**210,000** (20,586 req/s, p95 17.1 / p99 58.7 ms, 0 errors, 78 % CPU, 648 MB, 2026-11-08; 220,000 failed its
2-minute probe on p95/p99, 0.50 / 2.35 s), not above this row or the merged 210,000, so it isn't merged. The current
head **`0e8a332`** (ring-0 wait on the other rings' eventfds, precomputed HMAC pad states; credits #245/#264) held
**219,000** (21,380 req/s, p95 24.7 / p99 157.2 ms, 0 errors, 77 % CPU, 948 MB, 2026-11-08; 230,000 passed its
2-minute probe but failed the 5-minute hold on p99, 2.90 s), above the merged 210,000 but not this row, so it is held
for the organizer like `3949a1a`. The 220,000 hold had 0 errors; 230,000 failed the 2-minute probe on p95/p99 (0.60 / 2.07 s, 85 %
CPU) and 240,000 on p95 (3.8 s, 93 % CPU). The merged code is #341 (`abcc24a`, SQLite `cache_size` 8 → 64 MiB), which
held **210,000** (20,594 req/s, p95 14.0 / p99 63.6 ms, 76 % CPU, 605 MB, 2026-11-07); 220,000 failed its 2-minute probe
on p99 (1.95 s at 80 % CPU, 0 errors). Its merged #340 code (`a0443a9`) held **195,000** (19,189 req/s, p95 12.6 / p99
139.5 ms, 73 % CPU, 2026-11-06).

ᵂ **v-epoll-i098** stays on its merged #191 row. Its follow-up **#342** (`4c2205c`, C row JSON straight from B-tree
pages, 4 ms batch window, smaller socket buffers; held, not merged: it didn't beat the merged row) scored **240,000**
(23,181 req/s, p95 103.5 / p99 735.0 ms, 0 err, 77 % CPU, 30 µs/req, 686 MB, 2026-11-07). 250,000 failed the 2-minute
probe on p99 (9.96 s at 83 % CPU, 0 errors); 260,000 / 280,000 / 320,000 collapsed on refused connections (58 % / 21 % /
74 % errors). Re-run at `37d7790` (transport tuning: per-ring SO_REUSEPORT listeners, output-block pool, request
budget per pass) scored **244,000** (23,593 req/s, p95 23.7 / p99 706.3 ms, 0 err, 69 % CPU, 27 µs/req, 679 MB,
2026-11-28); 270,000 passed the 2-minute probe but 270,000 and 257,000 failed the 5-minute hold on p95/p99 (780 / 1,695
ms and 837 / 1,432 ms, 0 errors). Still below the merged row: not merged.

ᶿ **go-iouring-trungdlp** is scored at its follow-up PR **#343** (`39efd02`, merged: PCACHE2 page-cache wrapper,
per-request C JSON, build flags, 1 ms batch window); 280,000 failed the 2-minute probe on p99 (2.73 s at 86 % CPU,
0 errors). Its merged #339 code held **260,000** (24,933 req/s, p95 104.5 / p99 280.0 ms, 82 % CPU, 2026-11-06).
Its follow-up **#346** (`96a03ad`, asm trampoline instead of cgo calls) also held **270,000** (25,827 req/s, p95 98.5 /
p99 348.5 ms, 81 % CPU, 911 MB, 2026-11-07); 280,000 failed the 2-minute probe on p99 (3.30 s at 86 % CPU). Not above
the merged row, so #346 is not merged and the row stays at #343. Its follow-up **#350** (`3029679`, #346 plus
`answersPerPass` 2048 → 256) held **230,000** (22,374 req/s, p95 16.9 / p99 127.6 ms, 0 err, 69 % CPU, 28 µs/req,
572 MB, 2026-11-07); 240,000 failed the 2-minute probe on p99 (1.20 s at 71 % CPU) and 320,000 on refused connections.
Not above the merged row, so #350 is not merged either. Re-run at the author's request at `05ac13b` (empty commit, same
code): **230,000** again (22,368 req/s, p95 16.4 / p99 136.8 ms, 0 err, 67 % CPU, 28 µs/req, 603 MB, 2026-11-07);
240,000 failed the 2-minute probe on p99 (9.67 s at 77 % CPU, 0 errors).

ᶳ **go-fasthttp-riyaz-ali #344 is scored at `aea8b28`** (one shared SQLite connection with EXCLUSIVE locking,
keep-alive shedding near the fd limit). 70,000 passed the 2-minute probe, but the 5-minute holds failed on p95 at 70,000
(1.68 s), 67,000 (897 ms) and 64,000 (509 ms) before 61,000 held (p95 243.6 ms, 79 % CPU, 1.16 GB). Earlier heads:
`e95e747` held 45,000 (5-minute holds at 52,000 and 49,000 failed on refused connections); `3159a41` held 37,000 with a
one-line build patch (ᵖ below).

ᴰ **go-iouring-davidefrageri** is scored at its follow-up PR **#354** (`7ffa625`, merged: four-ring latency, accept
cancel on spill, real fallocate, checkpoint thread at nice 5); 280,000 failed the 2-minute probe on p99 (4.77 s at 83 %
CPU, 0 errors). Its merged #351 code (`07004d1`) held **250,000** (24,053 req/s, p95 94.6 / p99 271.7 ms, 78 % CPU,
2026-11-07). An earlier #354 head (`6de54ca`, checkpoint-thread priority change) held 230,000 (22,348 req/s, p95 31.1 /
p99 128.8 ms, 69 % CPU, 2026-11-08).

ᴿ **rust-iouring-rkkautsar** is scored at its follow-up **#355** at commit **`2daf238`** (one B-tree read transaction
reused across passes), merged 2026-11-09 after the author reverted the PR to that commit. The re-run there held
**300,000** again with 0 errors; 310,000 failed the 2-minute probe on p95/p99 (393 ms / 1.03 s at 97 % CPU, 0 errors) and
320,000 on p95/p99 (679 ms / 1.60 s at 99 % CPU). The first `2daf238` run (2026-11-08) also held 300,000 (28,343 req/s,
p95 189.9 / p99 961.5 ms, 97 % CPU, 31 µs/req, 778 MB) but wasn't merged then because the head moved during the run. It
replaces the merged #353 row (`80d0e95`, **260,000**, 24,969 req/s, p95 135.4 / p99 429.4 ms, 93 % CPU, 34 µs/req,
627 MB, 2026-11-07). Earlier #355 heads: `9762a8d` (`SHARDS` 8 → 6, queued
reads drained before the next poll wait; not merged: it didn't beat the merged row) also held **260,000**
(24,986 req/s, p95 106.6 / p99 331.6 ms, 0 err, 93 % CPU, 34 µs/req, 609 MB, 2026-11-08). 270,000 failed the 2-minute
probe on p95/p99 (804 / 1,322 ms at 94 % CPU, 0 errors) and 280,000 on p95/p99 (614 / 1,417 ms at 96 % CPU).
Re-run at `aafffb5` (feed responses submitted before the post batch): **260,000** again (24,999 req/s, p95 90.9 / p99
250.9 ms, 0 err, 95 % CPU, 35 µs/req, 603 MB, 2026-11-08); 270,000 failed the 2-minute probe on p95/p99 (562 / 981 ms
at 96 % CPU, 0 errors) and 280,000 on p95/p99 (943 / 1,613 ms at 97 % CPU). Not merged (ties the row).
Re-run at `27343ac` (`-C target-cpu=native`): **257,000** (24,730 req/s, p95 115.5 / p99 303.2 ms, 0 err, 95 % CPU,
35 µs/req, 638 MB, 2026-11-08); 270,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (529 /
1,062 ms at 96 % CPU, 0 errors), 280,000 failed the 2-minute probe (529 / 1,417 ms at 97 % CPU). Not merged (below the
row). Re-run at `dbacabd` (one transaction per pass for reads and writes): **257,000** (24,452 req/s, p95 469.7 / p99
672.0 ms, 0 err, 88 % CPU, 33 µs/req, 754 MB, 2026-11-08); 270,000 passed the 2-minute probe but failed the 5-minute
hold on p95/p99 (556 / 804 ms at 90 % CPU, 0 errors), 280,000 failed the 2-minute probe (721 / 2,308 ms at 92 % CPU).
Not merged (below the merged row). Re-run at `b4c3f61` (the `2daf238` read design opened through SQLite's `unix-excl`
VFS): **238,000** (23,073 req/s, p95 18.5 / p99 152.6 ms, 0 err, 90 % CPU, 36 µs/req, 619 MB, 2026-11-09); 250,000
passed the 2-minute probe but failed the 5-minute hold on p95/p99 (692 / 1,209 ms at 94 % CPU, 0 errors), 260,000
failed the 2-minute probe (465 / 1,376 ms at 96 % CPU). Not merged (below the merged row). Follow-up **#365**
(`30ca8b6`, `/feed` read in index order with `sqlite3BtreePrevious`, like pairs bound directly): **280,000** (26,728
req/s, p95 78.3 / p99 328.3 ms, 0 err, 95 % CPU, 32 µs/req, 1,014 MB, 2026-11-09); 290,000 and 300,000 failed the
2-minute probe on connection refused (77 % / 74 % errors). Not merged (below the merged row). Follow-up **#367**
(`437252d`, #365 plus `READ_CACHE_MB` 64 → 256): **270,000** (25,819 req/s, p95 180.7 / p99 652.2 ms, 0 err, 95 % CPU,
33 µs/req, 892 MB, 2026-11-09); 280,000 failed the 2-minute probe on p95/p99 (499 / 1,233 ms, 0 errors) and 320,000 on
connection refused (74 % errors). Not merged (below the merged row). Follow-up **#368** (`af24316`, #355's `2daf238` without the
mid-pass `submit_rings` in `apply_reads`): **257,000** (24,700 req/s, p95 107.7 / p99 474.4 ms, 0 err, 93 % CPU,
34 µs/req, 729 MB, 2026-11-09); 270,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (421 /
2,931 ms at 95 % CPU, 0 errors), 280,000 failed the 2-minute probe (1,116 / 2,048 ms at 97 % CPU) and 320,000 on
connection refused (75 % errors). Not merged (below the merged row). Follow-up **#374** (`ea5d642`,
`wal_autocheckpoint` default 10,000 → 100,000 pages): **280,000** (26,738 req/s, p95 31.1 / p99 199.6 ms, 0 err, 97 % CPU,
33 µs/req, 981 MB, 2026-11-09); 290,000 failed the 2-minute probe on p95/p99 (451 / 1,031 ms at 92 % CPU, 0 errors),
300,000 on p95/p99 (1,185 / 9,021 ms at 89 % CPU, 0 errors) and 320,000 on connection refused (74 % errors). Not merged
(below the merged row). Re-run at `6eae36e` (read snapshot ended each pass so checkpoints complete, autocheckpoint back
to 10,000): **280,000** (26,684 req/s, p95 157.2 / p99 652.2 ms, 0 err, 96 % CPU, 32 µs/req, 1,198 MB, 2026-11-10);
290,000 failed the 2-minute probe on p95/p99 (1,221 / 3,402 ms at 97 % CPU, 0 errors), 300,000 on connection refused
(75 % errors) and 320,000 on p95/p99 (1,836 / 2,844 ms at 99 % CPU, 0 errors). Not merged (below the merged row).
Follow-up **#381** (`43b79c7`, 30 ms group-commit window by default): **219,000** (21,373 req/s, p95 46.7 / p99 381.1 ms,
0 err, 78 % CPU, 34 µs/req, 1,385 MB, 2026-11-10); 230,000 passed the 2-minute probe but failed the 5-minute hold on
p99 (10.5 s, writes stalled ~12–14 s at 81 % CPU, 0 errors), 240,000 failed the 2-minute probe on p95/p99 (214 /
2,378 ms at 84 % CPU) and 320,000 on connection refused (74 % errors). Not merged (below the merged row).
Follow-up **#385** (`390df4e`, writer `wal_autocheckpoint=0` plus a passive `wal_checkpoint` after each pass once the WAL
passes 64 MiB): **250,000** (24,064 req/s, p95 224.9 / p99 803.8 ms, 0 err, 95 % CPU, 36 µs/req, 962 MB, 2026-11-10);
260,000 failed the 2-minute probe on p95/p99 (524 / 1,139 ms at 98 % CPU, 0 errors), 280,000 on p95/p99 (3,989 /
8,932 ms at 94 % CPU) and 320,000 on connection refused (74 % errors). Not merged (below the merged row).
Follow-up **#386** (`6d929d2`, the database opened through SQLite's `unix-excl` VFS): **280,000** (26,703 req/s, p95
140.9 / p99 412.7 ms, 0 err, 96 % CPU, 32 µs/req, 756 MB, 2026-11-10); 290,000 failed the 2-minute probe on p95/p99
(1,782 / 3,505 ms at 97 % CPU, 0 errors), 300,000 on connection refused (74 % errors) and 320,000 on p95/p99 (1,197 /
2,285 ms at 99 % CPU). Not merged (below the merged row).
Follow-up **#387** (`5ae3b71`, writes held up to 5 ms so they share a commit): **260,000** (25,006 req/s, p95 47.2 / p99
216.1 ms, 0 err, 91 % CPU, 33 µs/req, 877 MB, 2026-11-10); 270,000 failed the 2-minute probe on p95/p99 (545 / 1,270 ms
at 91 % CPU, 0 errors), 280,000 on p95/p99 (971 / 4,868 ms at 92 % CPU) and 320,000 on connection refused (75 % errors).
Not merged (below the merged row).
Follow-up **#391** (`19312b5`, rings set up with `SINGLE_ISSUER|DEFER_TASKRUN|TASKRUN_FLAG` instead of `COOP_TASKRUN`):
**247,000** (23,843 req/s, p95 182.5 / p99 460.4 ms, 0 err, 90 % CPU, 34 µs/req, 653 MB, 2026-11-11); 260,000 passed the
2-minute probe but failed the 5-minute hold on p99 (1,185 ms at 94 % CPU, 0 errors), 270,000 failed the 2-minute probe on
p95/p99 (728 / 1,185 ms at 96 % CPU), 280,000 on p95/p99 (2,761 / 5,377 ms at 98 % CPU) and 320,000 on connection refused
(79 % errors). Not merged (below the merged row). Re-run at `6cd7a1d` (the `DEFER_TASKRUN` drain moved to idle passes):
**230,000** (22,366 req/s, p95 28.4 / p99 186.2 ms, 0 err, 88 % CPU, 36 µs/req, 640 MB, 2026-11-11); 240,000 failed the
2-minute probe on p95/p99 (1,001 / 4,820 ms at 91 % CPU, 0 errors) and 320,000 on connection refused (78 % errors). Not
merged (below the merged row).
Follow-up **#397** (`c882e4f`, held read snapshot ended every 20 ms for a passive `wal_checkpoint` after writer commits):
**220,000** (21,322 req/s, p95 243.6 / p99 539.9 ms, 0 err, 77 % CPU, 33 µs/req, 803 MB, 2026-11-11); 230,000 failed the
2-minute probe on p95/p99 (773 / 1,505 ms at 82 % CPU, 0 errors), 240,000 on p95/p99 (540 / 1,173 ms at 83 % CPU) and
320,000 on connection refused (80 % errors). Not merged (below the merged row).
Follow-up **#405** (`bb9d938`, `READ_MMAP_MB` default 0 → 128, i.e. `mmap_size` on the read connection): **238,000**
(23,042 req/s, p95 85.7 / p99 318.6 ms, 0 err, 95 % CPU, 38 µs/req, 618 MB, 2026-11-12); 250,000 passed the 2-minute
probe but failed the 5-minute hold on p95/p99 (393 / 2,873 ms at 97 % CPU, 0 errors), 260,000 failed the 2-minute probe on
p95/p99 (1,712 / 4,586 ms at 98 % CPU), 280,000 on p95/p99 (1,968 / 4,451 ms at 97 % CPU) and 320,000 on connection
refused (80 % errors). Not merged (below the merged row).
Follow-up **#407** (`38928a9`, cached `BEGIN IMMEDIATE`/`COMMIT` statements, writer Vec reuse, fewer clones): **250,000**
(24,074 req/s, p95 203.6 / p99 652.2 ms, 0 err, 94 % CPU, 36 µs/req, 1,253 MB, 2026-11-12); 260,000 failed the 2-minute
probe on p95/p99 (1,011 / 1,490 ms at 96 % CPU, 0 errors), 280,000 and 320,000 on connection refused (79 % errors). Not
merged (below the merged row).
Follow-up **#411** (`869ad3d`, `/feed` emitted in index order, no 20-id sort or staging buffer): **250,000**
(24,101 req/s, p95 131.4 / p99 388.8 ms, 0 err, 93 % CPU, 35 µs/req, 1,268 MB, 2026-11-12); 260,000 failed the 2-minute
probe on p95/p99 (757 / 1,695 ms at 95 % CPU, 0 errors), 280,000 on p95/p99 (991 / 2,240 ms at 97 % CPU) and 320,000 on
connection refused (73 % errors). Not merged (below the merged row).
Follow-up **#416** (`be75c12`, #411's index-order `/feed` plus direct like binding, cached transaction statements and
the `unix-excl` VFS): **250,000** (24,082 req/s, p95 99.5 / p99 961.5 ms, 0 err, 93 % CPU, 35 µs/req, 1,297 MB,
2026-11-12); 260,000 failed the 2-minute probe on p95/p99 (567 / 962 ms at 95 % CPU, 0 errors), 280,000 and 320,000 on
connection refused (77 % / 76 % errors). Not merged (below the merged row).

ᴺ **c-iouring-unorig-username** stays on its merged #290 row. Its follow-up **#362** (`177f00e`, parked requests served
newest first with an 8 s age cap, `journal_size_limit=0`, read-only segments `mlock`ed; held, not merged: it didn't beat
the merged row, it tied it) also held **280,000** (26,658 req/s, p95 44.9 / p99 749.7 ms, 0 err, 78 % CPU, 26 µs/req,
710 MB, 2026-11-08). 290,000 and 300,000 failed the 2-minute probe on p99 (1.04 s / 2.79 s, 0 errors) and 320,000 on
p95/p99 (1.03 / 6.50 s at 93 % CPU). Its next commit `34b739a` (parked requests older than 200 ms go first, oldest
first; held, not merged: below the merged row) held **270,000** (25,845 req/s, p95 37.1 / p99 556.2 ms, 0 err, 77 % CPU,
27 µs/req, 871 MB, 2026-11-11); 280,000 failed the 2-minute probe on p99 (1.35 s, 0 errors). Its next commit `3d2dfaf`
(writes group-committed at most every 20 ms; held, not merged: it tied the merged row) held **280,000** (26,728 req/s,
p95 34.6 / p99 315.5 ms, 0 err, 77 % CPU, 26 µs/req, 1,057 MB, 2026-11-12); 290,000 and 300,000 failed the 2-minute
probe on p99 (1.11 s / 2.01 s, 0 errors) and 320,000 on p95/p99 (3.99 / 5.76 s at 92 % CPU). Its next commit `96387b0`
(checkpoint worker starts at 1,024 WAL frames, POSTs held at most 1 s past the log limit; held, not merged: below the
merged row) held **270,000** (25,825 req/s, p95 52.6 / p99 811.9 ms, 0 err, 80 % CPU, 28 µs/req, 1,034 MB,
2026-11-13); 280,000 failed the 2-minute probe on p99 (1.13 s, 0 errors) and 320,000 on p95/p99 (2.76 / 4.68 s). Its
next commit `fefd71a` (no time limit on POSTs held past the log limit; held, not merged: below the merged row) held
**260,000** (24,964 req/s, p95 43.6 / p99 508.6 ms, 0 err, 75 % CPU, 27 µs/req, 576 MB, 2026-11-14); 270,000 and
280,000 failed the 2-minute probe on p99 (2.45 s / 2.99 s, 0 errors) and 320,000 on p95/p99 (1.45 / 6.00 s). Its
next commit `7a4605b` (checkpoint worker starts at 8,192 WAL frames, `journal_size_limit` ≈ 32 MB; held, not merged: it
tied the merged row) held **280,000** (26,665 req/s, p95 41.4 / p99 961.5 ms, 0 err, 78 % CPU, 26 µs/req, 680 MB,
2026-11-14); 290,000 and 300,000 failed the 2-minute probe on p99 (4.28 s / 1.58 s, 0 errors) and 320,000 on p95/p99
(1.46 / 5.02 s at 92 % CPU). Its next commit `7991d71` (every POST hold capped at 250 ms, also past the log limit;
held, not merged: below the merged row) held **270,000** (25,862 req/s, p95 28.4 / p99 269.0 ms, 0 err, 73 % CPU,
26 µs/req, 1,033 MB, 2026-11-19); 280,000 failed the 2-minute probe on p99 (1.09 s, 0 errors) and 320,000 on p95/p99
(1.66 / 6.31 s at 90 % CPU). Its next commit `98d3a84` (POSTs held only for the 250 ms tail pass, checkpoint cycles
start at 4,096 WAL frames with a PASSIVE backstop at 65,536, WAL writeback kicked every 8 MB; held, not merged: below
the merged row) held **270,000** (25,841 req/s, p95 30.7 / p99 315.5 ms, 0 err, 74 % CPU, 26 µs/req, 898 MB,
2026-11-20); 280,000 failed the 2-minute probe on p99 (7.69 s, 0 errors) and 320,000 on p95/p99 (5.27 / 8.58 s at
87 % CPU). Its next commit `cae940e` (the WAL writeback kick every 8 MB moved into io_uring, never waited on; held, not
merged: it tied the merged row) held **280,000** (26,685 req/s, p95 54.2 / p99 764.8 ms, 0 err, 79 % CPU, 27 µs/req,
1,334 MB, 2026-11-20); 290,000 and 300,000 failed the 2-minute probe on p99 (3.51 s / 3.80 s, 0 errors) and 320,000 on
p95/p99 (4.72 / 8.17 s at 95 % CPU).

ᴷ **kotlin-nio-3x3xX3N0N** stays on its merged #83 row. Its follow-up **#377** (`9ab23cc`, rejects tokens without a
numeric `exp`, two-step /feed, checkpointer thread through `PRAGMA wal_checkpoint`, 2 ms group-commit window, 3 workers;
held, not merged: it didn't beat the merged row) scored **110,000** (10,812 req/s, p95 85.7 / p99 331.6 ms, 0 err, 95 %
CPU, 82 µs/req, 636 MB, 2026-11-10). CPU-bound: 115,000 and 120,000 failed the 2-minute probe on p95/p99 (627 / 1,041 ms
and 591 / 1,221 ms at 97–98 % CPU, 0 errors). Its next commit `c0f58b9` (faster header parser) scored **115,000**
(11,292 req/s, p95 165.2 / p99 539.9 ms, 0 err, 96 % CPU, 79 µs/req, 996 MB, 2026-11-10); still below the merged row,
so not merged. 120,000 failed the 2-minute probe on p95/p99 (943 / 1,662 ms at 99 % CPU, 0 errors). Its next commit
`0bac7e0` (header parser that checks the first character and a fixed-offset colon) scored **110,000** (10,795 req/s, p95
214.0 / p99 469.7 ms, 0 err, 95 % CPU, 82 µs/req, 654 MB, 2026-11-28); still below the merged row, so not merged. 115,000
and 120,000 failed the 2-minute probe on p95/p99 (1,403 / 1,764 ms and 1,335 / 1,520 ms at 98–100 % CPU, 0 errors).

ᴳ **goose-iouring-ahmadsh2007** stays on its merged #291 row. Its follow-up **#395** (`f963d02`, rings made at startup,
≤1,024 connections answered per pass, newest first for 15 s after a loop stall, 4 ms pass wait; held, not merged: it
didn't beat the merged row) scored **230,000** (22,354 req/s, p95 32.6 / p99 285.6 ms, 0 err, 67 % CPU, 28 µs/req,
999 MB, 2026-11-11). 240,000 failed the 2-minute probe on p95/p99 (241 / 1,475 ms at 72 % CPU, 0 errors) and 320,000
on p95/p99 (2,285 / 2,524 ms at 97 % CPU).

ᴸ **c-iouring-jowinjestine** is scored at its follow-up PR **#486** (`5b6bfd3`, merged 2026-11-17: #484's code plus a
governor that shrinks the receive buffers of newly accepted connections on its own listeners when its cgroup reports
memory pressure): 300,000 held at 83 % CPU, 0 errors; 310,000 failed the 2-minute probe on p95/p99 (2.09 / 2.90 s at
89 % CPU) and 320,000 on p95/p99 (1.35 / 1.61 s at 96 % CPU), all with 0 errors. Until then the row was its follow-up
PR **#404** (`1e7fb4d`, merged 2026-11-12: the tail checkpoint thread restarts the log itself, `BEGIN IMMEDIATE`
batches, WAL-coalescing shim fix, rings created at startup), which held **290,000** (27,567 req/s, p95 77.6 / p99
271.7 ms, 0 err, 80 % CPU, 26 µs/req, 1,146 MB, 2026-11-12); the follow-ups below up to #485 were compared with that
row. #404's 300,000 failed the 2-minute probe on p99 (3.83 s at 83 % CPU), 320,000 on
p99 (21.7 s at 89 % CPU). Its first merged code, #396 (`c3fdb10`), held **270,000** (25,692 req/s, p95 114.3 / p99
550.7 ms, 0 err, 77 % CPU, 27 µs/req, 904 MB, 2026-11-12). Its follow-up **#402** was scored at commit
**`f2f9227`** (held, not merged: it didn't beat the merged row): **253,000** (24,302 req/s, p95 285.6 / p99 665.4 ms,
0 err, 73 % CPU, 27 µs/req, 1,216 MB, 2026-11-12). 280,000 passed the 2-minute probe but failed the 5-minute hold on
p99 (1.76 s at 83 % CPU, 0 errors), 266,000 failed the 5-minute hold on p99 (3.47 s at 79 % CPU), and 320,000 failed the 2-minute probe (0.59 % connection
refused, 94 % CPU). #402's head moved to `9caa0a5` during the run; that commit was then scored too: **270,000**
(25,718 req/s, p95 366.2 / p99 961.5 ms, 0 err, 78 % CPU, 27 µs/req, 1,482 MB, 2026-11-12), level with the merged
row, so not merged (280,000 failed the 2-minute probe on p99, 1.68 s at 80 % CPU). The head moved again to `42abbf3`
during that run; `42abbf3` was then scored too: **270,000** (25,859 req/s, p95 52.6 / p99 178.9 ms, 0 err, 74 % CPU,
26 µs/req, 1,314 MB, 2026-11-12), again level with the merged row, so not merged (280,000 failed the 2-minute probe on
p99, 1.40 s at 78 % CPU; 320,000 failed it on p99, 7.39 s at 96 % CPU). #402 stays open, unmerged. An earlier head of
#404, **`90e3bf6`**, held **270,000** (25,879 req/s, p95 29.5 / p99 146.6 ms, 0 err, 73 % CPU, 26 µs/req, 1,004 MB,
2026-11-12), level with the merged row, so not merged (280,000 failed the 2-minute probe on p99, 1.31 s at 75 % CPU;
320,000 failed it with 76 % connection refused). A later follow-up, **#415** (`297c8ea`: group commit across batches,
a second WAL write-shim fix, kernel counters), held **270,000** (25,863 req/s, p95 40.6 / p99 160.4 ms, 0 err, 75 %
CPU, 26 µs/req, 798 MB, 2026-11-12), below the merged row, so not merged (280,000 failed the 2-minute probe on p99,
4.19 s at 79 % CPU; 320,000 failed it on p99, 20.4 s at 86 % CPU). On the box its PGO training client hit its own
300-second timeout, so `build.sh` fell back to a plain (non-PGO) build for that run. #415's next head, **`2703df3`**
(small batches commit at once, group-commit wake timer, 900-second training timeout; PGO build worked), held
**244,000** (23,616 req/s, p95 24.5 / p99 143.7 ms, 0 err, 66 % CPU, 26 µs/req, 771 MB, 2026-11-13), below the merged
row, so not merged: 270,000 and 260,000 passed the 2-minute probe, but the 5-minute holds failed on p99 at 270,000
(11.7 s at 77 % CPU) and 257,000 (1.91 s at 72 % CPU), all with 0 errors; 280,000 failed the 2-minute probe on p99
(2.63 s at 81 % CPU). #415's head then moved to **`09b27be`** (batch wait 64 / 2 ms, the urgent bulk checkpoint thread
removed; PGO build worked), which held **260,000** (24,973 req/s, p95 36.0 / p99 216.1 ms, 0 err, 73 % CPU, 27 µs/req,
1,245 MB, 2026-11-13), below the merged row, so not merged: 270,000 failed the 2-minute probe on p99 (2.15 s at 78 %
CPU), 280,000 on p99 (4.23 s at 78 % CPU) and 320,000 on p99 (12.7 s at 92 % CPU), all with 0 errors. Its next head,
**`f4ec9c5`** (batch window back to 1 ms; PGO build worked), held **280,000** (26,670 req/s, p95 94.6 / p99 328.3 ms,
0 err, 78 % CPU, 26 µs/req, 1,369 MB, 2026-11-13), still below the merged row, so not merged: 290,000 failed the
2-minute probe on p99 (1.32 s at 81 % CPU), 300,000 on p99 (3.83 s at 84 % CPU) and 320,000 on p99 (12.2 s at 92 %
CPU), all with 0 errors. Its next head, **`594fc37`** (a second ring sweep per batch, 2 ms batch window, readahead of
the database file when memory allows; PGO build worked), held **280,000** (26,718 req/s, p95 82.3 / p99 318.6 ms,
0 err, 76 % CPU, 26 µs/req, 856 MB, 2026-11-13), still below the merged row, so not merged: 290,000 failed the
2-minute probe on p99 (2.38 s at 81 % CPU), 300,000 on p99 (2.93 s at 82 % CPU) and 320,000 on p99 (3.80 s at 97 %
CPU), all with 0 errors. Its next head, **`5d2fa6b`** (checkpoint holds capped at 250 ms whatever the log's length;
PGO build worked), held **270,000** (25,865 req/s, p95 39.0 / p99 211.9 ms, 0 err, 73 % CPU, 26 µs/req, 1,420 MB,
2026-11-13), still below the merged row, so not merged: 280,000 failed the 2-minute probe on p99 (1.07 s at 75 % CPU)
and 320,000 on p99 (5.07 s at 89 % CPU), all with 0 errors. Its next head, **`ca5743b`** (bulk checkpoint thread at
nice 12, checkpoint hold limit back to 400 ms and growing with the log; PGO build worked), held **270,000** (25,861
req/s, p95 36.0 / p99 297.2 ms, 0 err, 73 % CPU, 26 µs/req, 1,308 MB, 2026-11-13), still below the merged row, so not
merged: 280,000 failed the 2-minute probe on p99 (1.87 s at 79 % CPU) and 320,000 on p99 (5.49 s at 88 % CPU), all
with 0 errors. Its next head, **`2f08e6d`** (the merged row's checkpoint policy: 4,096-frame checkpoints, 250 ms hold
limit, checkpoint thread at nice 19, no database warm-up; PGO build worked), held **280,000** (26,676 req/s, p95 171.9 /
p99 757.2 ms, 0 err, 79 % CPU, 27 µs/req, 860 MB, 2026-11-13), still below the merged row, so not merged: 290,000
failed the 2-minute probe on p99 (1.34 s at 84 % CPU), 300,000 on p99 (1.70 s at 88 % CPU) and 320,000 on p99 (5.38 s
at 96 % CPU), all with 0 errors. #415 stays open. A later follow-up, **#432** (`11a7ef5`: the merged #404 build with a
WAL write-shim fix; PGO build worked), held **257,000** (24,743 req/s, p95 39.0 / p99 177.1 ms, 0 err, 71 % CPU,
26 µs/req, 766 MB, 2026-11-14), below the merged row, so not merged: 270,000 passed the 2-minute probe but failed the
5-minute hold on p99 (6.56 s at 77 % CPU), 280,000 failed the 2-minute probe on p99 (2.90 s at 79 % CPU) and 320,000
on p99 (6.06 s at 97 % CPU), all with 0 errors. #432 stays open. Its companion **#433** (`58b9ffc`: #432's shim fix
plus `TCP_DEFER_ACCEPT` on the listeners; PGO build worked) held **270,000** (25,874 req/s, p95 39.4 / p99 140.9 ms,
0 err, 74 % CPU, 26 µs/req, 1,138 MB, 2026-11-14), below the merged row, so not merged: 280,000 failed the 2-minute
probe on p99 (3.17 s at 78 % CPU) and 320,000 on p99 (11.2 s at 96 % CPU), all with 0 errors. #433 stays open.
**#435** (`b686fea`: #432's shim fix plus admission at the door, a 64-connection listen backlog and no accepting while
the loop is behind) held **280,000** (26,722 req/s, p95 68.8 / p99 220.5 ms, 0 err, 77 % CPU, 26 µs/req, 907 MB; TCP
connect p99 1,031 ms, which k6 counts outside request latency; 2026-11-14), below the merged row, so not merged:
290,000 failed the 2-minute probe on p99 (4.11 s at 83 % CPU), 300,000 on p99 (3.24 s at 86 % CPU) and 320,000 on p99
(8.58 s, 0.1 % timeouts, 97 % CPU). #435 stays open; whether connect-time waits should count is a question for Arjay.
**#441** (`e3070c5`: #432's shim fix plus 4,096-frame checkpoints; PGO build worked on the second attempt) held
**260,000** (25,001 req/s, p95 40.6 / p99 157.2 ms, 0 err, 73 % CPU, 27 µs/req, 1,432 MB, 2026-11-14), below the
merged row, so not merged: 270,000 failed the 2-minute probe on p99 (4.19 s at 78 % CPU), 280,000 on p99 (16.2 s at
84 % CPU) and 320,000 on p99 (11.2 s at 93 % CPU), all with 0 errors. Its next head, **`e487a70`** (#452's code with
the tail-restart off and the entry's own database file dropped from the page cache every 2 s) held **285,000** (27,118
req/s, p95 75.3 / p99 446.9 ms, 0 err, 78 % CPU, 26 µs/req, 1,066 MB, 2026-11-16), still below the merged row, so not
merged: 300,000 passed the 2-minute probe but failed the 5-minute hold on p99 (1.26 s at 83 % CPU), 310,000 failed the
2-minute probe on p95/p99 (1.40 / 2.82 s at 87 % CPU) and 320,000 on p95/p99 (1.32 / 2.07 s at 94 % CPU), all with
0 errors. Its next head, **`7adce28`** (`e487a70` with the checkpoint cycle, urgent and hold-growth thresholds doubled)
held **250,000** (24,137 req/s, p95 19.6 / p99 145.2 ms, 0 err, 67 % CPU, 25 µs/req, 1,220 MB, 2026-11-17), still
below the merged row, so not merged: 260,000 failed the 2-minute probe on p99 (2.63 s at 69 % CPU), 280,000 on p95/p99
(1.01 / 2.17 s at 77 % CPU) and 320,000 on p95/p99 (1.76 / 3.08 s at 95 % CPU), all with 0 errors. #441 stays open.
**#450** (`86768ad`: the ramp-end backlog is answered before new arrivals are reaped, more answers per pass, more
receive buffers; PGO build worked) held **280,000** (26,698 req/s, p95 60.5 / p99 706.3 ms, 0 err, 75 % CPU,
25 µs/req, 1,256 MB, 2026-11-15), below the merged row, so not merged: 290,000 failed the 2-minute probe on p99
(1.55 s at 80 % CPU, 0 errors), 300,000 on p95/p99 (3.24 / 4.41 s at 84 % CPU, 0 errors) and 320,000 collapsed (73 %
errors, nearly all `connection refused`). Its next head, **`e508cc0`** (#441's `e487a70` code with the ring-0 wait
defaults changed to 256 completions / 1 ms) held **270,000** (25,883 req/s, p95 29.3 / p99 186.2 ms, 0 err, 73 % CPU,
26 µs/req, 1,087 MB, 2026-11-16), below the merged row, so not merged: 280,000 failed the 2-minute probe on p95/p99
(2.43 / 3.02 s at 86 % CPU) and 320,000 on p95/p99 (2.50 / 3.40 s at 92 % CPU), all with 0 errors. #450 stays open.
**#452** (`8193037`: #450's code plus own `mmap` arenas, a smaller buffer pool and freed wait buffers) held
**280,000** (26,710 req/s, p95 120.2 / p99 341.6 ms, 0 err, 77 % CPU, 26 µs/req, 810 MB, 2026-11-15), below the
merged row, so not merged: 290,000 failed the 2-minute probe on p99 (2.22 s at 78 % CPU), 300,000 on p95/p99
(1.07 / 2.93 s at 83 % CPU) and 320,000 on p95/p99 (2.15 / 2.71 s at 94 % CPU), all with 0 errors and no refused
connections. Its newer commit `91da0e6` (reaping during long passes, 16 MB checkpoint cycles, the loop restarts the
log, a WAL write-shim fix) held **266,000** (25,520 req/s, p95 42.7 / p99 207.7 ms, 0 err, 74 % CPU, 26 µs/req,
1,387 MB, 2026-11-15), also below the merged row, so not merged: 280,000 passed the 2-minute probe but failed the
5-minute hold on p99 (1.20 s at 79 % CPU), and 290,000, 300,000 and 320,000 failed the 2-minute probe on p99 (3.68 s,
2.11 s and 2.73 s), all with 0 errors. Its next head, **`482a49e`** (64 MB checkpoint cycles with the tail thread
restarting the log, a third checkpoint thread at nice 10 past 128 MB, 64-completion / 2 ms ring-0 wait) held
**280,000** (26,671 req/s, p95 99.5 / p99 828.2 ms, 0 err, 78 % CPU, 26 µs/req, 1,150 MB, 2026-11-16), still below
the merged row, so not merged: 290,000 failed the 2-minute probe on p95/p99 (1.71 / 5.27 s at 81 % CPU), 300,000 on
p99 (1.45 s at 84 % CPU) and 320,000 on p95/p99 (3.08 / 3.76 s at 92 % CPU), all with 0 errors. #452 stays open.
**#479** (`b18b184`: #441's `e487a70` code plus multishot poll for idle sockets, an eventfd wake for the other rings,
512-byte receives and ready backlogs over 1,024 sliced to the next batch) held **230,000** (22,378 req/s, p95 9.2 /
p99 96.5 ms, 0 err, 57 % CPU, 23 µs/req, 1,336 MB, 2026-11-17), below the merged row, so not merged: 240,000 failed
the 2-minute probe on p95/p99 (231.7 ms / 1.66 s at 61 % CPU, 0 errors) and 320,000 collapsed (76 % errors, nearly
all `connection refused`). #479 stays open. **#480** (`c272794`: #479's code plus a 16-word rolling SHA-256 schedule,
with SHA-256/HMAC test vectors checked on the box at build time) held **270,000** (25,866 req/s, p95 36.8 / p99
334.9 ms, 0 err, 71 % CPU, 25 µs/req, 816 MB, 2026-11-17), below the merged row, so not merged: 280,000 failed the
2-minute probe on p95/p99 (1.16 / 2.73 s at 74 % CPU) and 320,000 on p95/p99 (1.75 / 2.26 s at 92 % CPU), all with
0 errors. #480 stays open. **#482** (`5f61662`: #480's code with #441's checkpoint settings and the network switches
off by default) held **290,000** (27,570 req/s, p95 71.6 / p99 288.4 ms, 0 err, 81 % CPU, 26 µs/req, 767 MB,
2026-11-17), level with the merged row, so not merged: 300,000 failed the 2-minute probe on p99 (2.38 s at 83 % CPU)
and 320,000 on p95/p99 (1.25 / 1.89 s at 92 % CPU), all with 0 errors. #482 stays open. **#484** (`e87c43a`: #482
with responses capped at 2,048 per pass by default) held **270,000** (25,851 req/s, p95 81.5 / p99 345.0 ms, 0 err,
73 % CPU, 26 µs/req, 1,287 MB, 2026-11-17), below the merged row, so not merged: 280,000 failed the 2-minute probe on
p95/p99 (1.40 / 1.71 s at 76 % CPU) and 320,000 on p95/p99 (1.25 / 1.53 s at 93 % CPU), all with 0 errors. #484 stays
open. **#485** (`b9c606f`: #484 with a latency-debt scheduler that adapts the per-pass answer cap) held **276,000**
(26,342 req/s, p95 69.5 / p99 645.8 ms, 0 err, 77 % CPU, 26 µs/req, 739 MB, 2026-11-17), below the merged row, so not
merged: 290,000 passed the 2-minute probe but failed the 5-minute hold on p99 (1.47 s at 79 % CPU), 300,000 failed the
2-minute probe on p95/p99 (0.71 / 1.47 s at 80 % CPU) and 320,000 on p95/p99 (1.52 / 1.78 s at 93 % CPU), all with 0
errors. #485 stays open. **#495** (`5265020`: #486 with the per-pass answer cap raised from 2,048 to 16,384) held
**280,000** (26,712 req/s, p95 78.3 / p99 297.2 ms, 0 err, 77 % CPU, 26 µs/req, 1,533 MB, 2026-11-17), below #486's
300,000, so not merged: 290,000 failed the 2-minute probe on p99 (1.14 s at 81 % CPU), 300,000 on p99 (1.00 s at 83 %
CPU) and 320,000 on p95/p99 (1.63 / 2.22 s at 94 % CPU), all with 0 errors. #495 stays open. **#496** (`8fb6e9a`:
#486 with a fixed 8 KiB receive buffer on its listeners instead of the pressure governor) held **280,000** (26,731
req/s, p95 29.8 / p99 248.4 ms, 0 err, 76 % CPU, 26 µs/req, 744 MB, 2026-11-17), below #486's 300,000, so not merged:
290,000 failed the 2-minute probe on p95/p99 (0.52 / 1.08 s at 82 % CPU), 300,000 on p95 (0.63 s at 86 % CPU) and
320,000 on p95/p99 (2.05 / 2.99 s at 93 % CPU), all with 0 errors. #496 stays open. **#499** (`d2f631d`:
#486 with a fixed 16 KiB receive buffer on its listeners instead of the pressure governor) held **270,000** (25,865
req/s, p95 35.0 / p99 199.6 ms, 0 err, 74 % CPU, 26 µs/req, 971 MB, 2026-11-17), below #486's 300,000, so not merged:
280,000 failed the 2-minute probe on p95/p99 (0.57 / 1.21 s at 77 % CPU) and 320,000 on p95/p99 (1.18 / 1.55 s at
91 % CPU), all with 0 errors. #499 stays open. **#500** (`d8c4e02`: #486 with the memory governor's cgroup threshold
lowered from 85 % to 70 %) held **300,000** (28,338 req/s, p95 288.4 / p99 980.8 ms, 0 err, 84 % CPU, 27 µs/req,
1,284 MB, 2026-11-18), level with #486's 300,000, so not merged: 310,000 failed the 2-minute probe on p95/p99 (1.68 /
2.40 s at 85 % CPU) and 320,000 on p95/p99 (1.35 / 1.66 s at 92 % CPU), all with 0 errors. #500 stays open.
**#501** (`d5774f0`: #486 with the memory governor's cgroup threshold raised from 85 % to 95 %) held **280,000**
(26,721 req/s, p95 67.5 / p99 253.4 ms, 0 err, 76 % CPU, 26 µs/req, 1,509 MB, 2026-11-18), below #486's 300,000, so
not merged: 290,000 failed the 2-minute probe on p95/p99 (0.52 / 0.85 s at 79 % CPU), 300,000 on p95/p99 (0.60 /
2.26 s at 84 % CPU) and 320,000 on p95/p99 (1.31 / 2.05 s at 93 % CPU), all with 0 errors. #501 stays open.
**#502** (`372dba4`: #486 with the memory governor sampling every 500 ms instead of every 2 s) held **285,000**
(27,098 req/s, p95 203.6 / p99 529.2 ms, 0 err, 78 % CPU, 26 µs/req, 1,125 MB, 2026-11-18), below #486's 300,000, so
not merged: 300,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (0.58 / 1.58 s at 84 % CPU),
310,000 failed the 2-minute probe on p95/p99 (0.77 / 1.34 s at 87 % CPU) and 320,000 on p95/p99 (1.61 / 2.26 s at
91 % CPU), all with 0 errors. #502 stays open. **#503** (`44a48e8`: #486 with a socket-memory growth predictor
added to the memory governor) held **280,000** (26,689 req/s, p95 115.5 / p99 493.6 ms, 0 err, 77 % CPU, 26 µs/req,
772 MB, 2026-11-18), below #486's 300,000, so not merged: 290,000 failed the 2-minute probe on p95/p99 (0.61 / 0.96 s
at 81 % CPU), 300,000 on p95/p99 (0.68 / 1.11 s at 84 % CPU) and 320,000 on p95/p99 (1.70 / 2.01 s at 94 % CPU), all
with 0 errors. #503 stays open. **#504** (`ae94623`: #486 with a WAL-growth forecast that starts the PASSIVE
checkpoint early) held **270,000** (25,836 req/s, p95 58.1 / p99 772.5 ms, 0 err, 74 % CPU, 26 µs/req, 889 MB,
2026-11-18), below #486's 300,000, so not merged: 280,000 failed the 2-minute probe on p95/p99 (0.46 / 1.06 s at 78 %
CPU) and 320,000 on p95/p99 (1.57 / 1.95 s at 96 % CPU), all with 0 errors. #504 stays open. **#505** (`29cfa02`:
#486 with `io_uring_enter` submissions split into ≤128-SQE calls and every ring entered each 128 answers) held
**266,000** (25,515 req/s, p95 36.8 / p99 205.7 ms, 0 err, 73 % CPU, 26 µs/req, 1,343 MB, 2026-11-18), below #486's
300,000, so not merged: 280,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (0.20 / 1.76 s at
79 % CPU), 290,000 failed the 2-minute probe on p95/p99 (0.77 / 2.68 s at 79 % CPU), 300,000 on p95/p99 (1.05 / 2.52 s
at 88 % CPU) and 320,000 on p95/p99 (1.16 / 1.58 s at 93 % CPU), all with 0 errors. #505 stays open. **#506**
(`a0ef18d`: #486 with opt-in `PROFILE_STAGES` stage timing; the default path is unchanged) held **290,000** (27,507
req/s, p95 236.4 / p99 645.8 ms, 0 err, 82 % CPU, 27 µs/req, 805 MB, 2026-11-18), below #486's 300,000, so not merged:
300,000 failed the 2-minute probe on p95/p99 (0.74 / 1.47 s at 83 % CPU) and 320,000 on p95/p99 (1.61 / 2.55 s at
95 % CPU), all with 0 errors. #506 stays open. **#507** (`f7378cf`: #486 with completions reaped every 256 ready
answers instead of 512) held **290,000** (27,474 req/s, p95 442.5 / p99 652.2 ms, 0 err, 86 % CPU, 28 µs/req,
1,042 MB, 2026-11-18), below #486's 300,000, so not merged: 300,000 failed the 2-minute probe on p95/p99 (1.20 /
2.79 s at 91 % CPU) and 320,000 on p95/p99 (2.84 / 3.34 s at 90 % CPU), all with 0 errors. #507 stays open. **#508** (`9444fad`: #486 answering up to 4,096
ready requests per pass instead of 2,048) held **280,000** (26,706 req/s, p95 76.0 / p99 545.3 ms, 0 err, 77 % CPU,
26 µs/req, 806 MB, 2026-11-18), below #486's 300,000, so not merged: 290,000 failed the 2-minute probe on p99 (1.14 s
at 79 % CPU), 300,000 on p95/p99 (0.74 / 1.45 s at 84 % CPU) and 320,000 on p95/p99 (1.93 / 3.14 s at 93 % CPU), all
with 0 errors. #508 stays open. **#509** (`730eba5`: #486 with 750 µs ready-backlog time slicing on by default)
held **270,000** (25,861 req/s, p95 50.6 / p99 288.4 ms, 0 err, 73 % CPU, 26 µs/req, 1,069 MB, 2026-11-18), below
#486's 300,000, so not merged: 280,000 failed the 2-minute probe on p95/p99 (757 / 981 ms at 76 % CPU) and 320,000 on
p95/p99 (1.45 / 1.80 s at 92 % CPU), all with 0 errors. #509 stays open. **#519** (`953c8af`: #486 with `IDLE_POLL`
demand-driven poll receive on by default) held **270,000** (25,876 req/s, p95 29.5 / p99 197.6 ms, 0 err, 72 % CPU,
25 µs/req, 896 MB, 2026-11-19), below #486's 300,000, so not merged: 280,000 failed the 2-minute probe on p95/p99
(438 ms / 1.01 s at 76 % CPU) and 320,000 on p95/p99 (1.95 / 2.50 s at 98 % CPU), all with 0 errors. #519 stays open.
**#520** (`022d7f3`: #486 with `READ_BACKLOG_LIMIT` 1024, backlog-aware read admission, on by default) held **280,000**
(26,705 req/s, p95 122.6 / p99 396.6 ms, 0 err, 78 % CPU, 26 µs/req, 1,396 MB, 2026-11-19), below #486's 300,000, so
not merged: 290,000 failed the 2-minute probe on p95/p99 (1.80 / 2.99 s at 81 % CPU) and 300,000 on p95/p99 (1.47 /
2.71 s at 83 % CPU), all with 0 errors. #520 stays open. **#521** (`e9f04b4`: #486 with live `SO_RCVBUF` updates for
already-accepted connections, on by default) held **270,000** (25,837 req/s, p95 57.5 / p99 534.5 ms, 0 err, 75 % CPU,
26 µs/req, 1,043 MB, 2026-11-19), below #486's 300,000, so not merged: 280,000 failed the 2-minute probe on p95/p99
(862 ms / 1.23 s at 76 % CPU) and 320,000 on p95/p99 (1.34 / 1.55 s at 91 % CPU), all with 0 errors. #521 stays open.
**#527** (`9cc14c4`: #486 with a one-time `posix_fadvise` DONTNEED on the database file at startup) held **290,000**
(27,481 req/s, p95 425.2 / p99 887.9 ms, 0 err, 80 % CPU, 26 µs/req, 870 MB, 2026-11-20), below #486's 300,000, so not
merged: 300,000 failed the 2-minute probe on p99 (1.68 s at 84 % CPU) and 320,000 on p95/p99 (1.58 / 1.85 s at 91 %
CPU), all with 0 errors. #527 stays open. **#528** (`826357e`: #527 plus a bulk checkpoint thread under `SCHED_IDLE`
and a `WAL_KICK_KB` writeback knob) held **270,000** (25,868 req/s, p95 33.0 / p99 248.4 ms, 0 err, 72 % CPU, 25 µs/req,
985 MB, 2026-11-20), below #486's 300,000, so not merged: 280,000 failed the 2-minute probe on p95/p99 (686 ms / 1.17 s
at 80 % CPU) and 320,000 on p95/p99 (1.52 / 2.07 s at 90 % CPU), all with 0 errors. #528 stays open. **#529**
(`7c4456c`: #486 with an adaptive completion-queue wait, `ADAPTIVE_CQ_WAIT`, on by default) held **290,000** (27,520
req/s, p95 216.1 / p99 685.5 ms, 0 err, 79 % CPU, 26 µs/req, 761 MB, 2026-11-20), below #486's 300,000, so not merged:
300,000 failed the 2-minute probe on p95/p99 (1.45 / 2.07 s at 84 % CPU) and 320,000 on p95/p99 (1.84 / 2.15 s at 93 %
CPU), all with 0 errors. #529 stays open. **#530** (`93bc381`: #486 with an adaptive per-pass answer budget,
`ADAPTIVE_ANSWER_BUDGET`, on by default) held **270,000** (25,865 req/s, p95 33.3 / p99 222.7 ms, 0 err, 74 % CPU,
26 µs/req, 797 MB, 2026-11-20), below #486's 300,000, so not merged: 280,000 failed the 2-minute probe on p95/p99
(788 ms / 2.24 s at 75 % CPU) and 320,000 on p95/p99 (1.68 / 2.15 s at 92 % CPU), all with 0 errors. #530 stays open.
**#531** (`26e4f6c`: #486 with opt-in pressure-gated page-cache drops, `DB_DROP_PRESSURE_ONLY`, off by default) held
**290,000** (27,553 req/s, p95 87.4 / p99 645.8 ms, 0 err, 79 % CPU, 26 µs/req, 849 MB, 2026-11-20), below #486's
300,000, so not merged: 300,000 failed the 2-minute probe on p95/p99 (551 ms / 1.82 s at 81 % CPU) and 320,000 on
p95/p99 (1.26 / 1.89 s at 93 % CPU), all with 0 errors. #531 stays open. **#532** (`a667373`: #486 with the `pad`
field dropped from the connection struct, checked at 32 bytes by a `_Static_assert`) held **285,000** (27,118 req/s,
p95 122.6 / p99 285.6 ms, 0 err, 78 % CPU, 26 µs/req, 939 MB, 2026-11-20), below #486's 300,000, so not merged: 300,000
passed the 2-minute probe but failed the 5-minute hold on p95/p99 (672 ms / 1.34 s at 84 % CPU), 310,000 failed the
2-minute probe on p95/p99 (665 ms / 1.06 s at 86 % CPU) and 320,000 on p95/p99 (1.71 / 2.93 s at 94 % CPU), all with 0
errors. #532 stays open. **#533** (`2380f62`: #486 with opt-in io_uring writeback of the WAL file,
`URING_WAL_WRITEBACK`, off by default) held **280,000** (26,666 req/s, p95 146.6 / p99 942.5 ms, 0 err, 77 % CPU,
26 µs/req, 800 MB, 2026-11-20), below #486's 300,000, so not merged: 290,000 failed the 2-minute probe on p95/p99
(1.04 / 1.95 s at 79 % CPU), 300,000 on p95/p99 (862 ms / 2.55 s at 84 % CPU) and 320,000 on p95/p99 (1.85 / 2.55 s at
92 % CPU), all with 0 errors. #533 stays open. **#534** (`7220a38`: #486 with live receive-buffer updates on
already-accepted connections, `TCP_LIVE_RCVBUF`, on by default) held **270,000** (25,863 req/s, p95 44.4 / p99
331.6 ms, 0 err, 74 % CPU, 26 µs/req, 1,152 MB, 2026-11-20), below #486's 300,000, so not merged: 280,000 failed the
2-minute probe on p95/p99 (2.71 / 3.11 s at 82 % CPU) and 320,000 on p95/p99 (1.49 / 2.20 s at 94 % CPU), all with 0
errors. #534 stays open. **#537** (`dfa7ed8`: #486 with the read sweep capped at `FAIRNESS_READ_BUDGET`, 4,096, while
1,024 or more ready requests are backlogged) held **270,000** (25,879 req/s, p95 27.3 / p99 163.6 ms, 0 err, 73 % CPU,
26 µs/req, 971 MB, 2026-11-20), below #486's 300,000, so not merged: 280,000 failed the 2-minute probe on p95/p99
(264 ms / 1.80 s at 77 % CPU) and 320,000 on p95/p99 (1.57 / 1.97 s at 90 % CPU), all with 0 errors. #537 stays open.
**#538** (`010d5a2`: #486 with `LATENCY_TRACE` instrumentation, per-phase event-loop timing and read counters logged
every 10 s, on by default) held **280,000** (26,734 req/s, p95 36.0 / p99 201.6 ms, 0 err, 76 % CPU, 26 µs/req,
1,520 MB, 2026-11-20), below #486's 300,000, so not merged: 290,000 failed the 2-minute probe on p95/p99 (750 ms /
1.68 s at 80 % CPU), 300,000 on p95/p99 (319 ms / 1.40 s at 81 % CPU) and 320,000 on p95/p99 (1.26 / 1.63 s at 93 %
CPU), all with 0 errors. #538 stays open. **#540** (`18fbe7c`: #486 with newest-first pass order, `TCP_QUICKACK`
restored through io_uring setsockopt, connection limits sized from `/proc/meminfo`, and `BT_HOLD`, which keeps a
batch's `users` leaf-page references until its cursors close) held **266,000** (25,525 req/s, p95 18.1 / p99 88.3 ms,
0 err, 67 % CPU, 24 µs/req, 1,359 MB, 2026-11-28), below #486's 300,000, so not merged: 280,000 passed the 2-minute
probe but failed the 5-minute hold on p99 (7.77 s at 72 % CPU); 290,000 failed the 2-minute probe on p99 (3.83 s at
76 % CPU), 300,000 on p95/p99 (1.00 / 6.83 s at 81 % CPU) and 320,000 on p99 (3.58 s at 79 % CPU), all with 0 errors.
#540 stays open. **#585** (`bc6e93c`: #486 with `STALL_DIAG` event-loop stage timing logged to stderr, on by default)
held **290,000** (27,509 req/s, p95 220.5 / p99 795.9 ms, 0 err, 73 % CPU, 24 µs/req, 879 MB, 2026-12-07), below
#486's 300,000, so not merged: 300,000 failed the 2-minute probe on p95/p99 (335 ms / 1.75 s at 72 % CPU) and 320,000
on p95/p99 (1.05 / 1.27 s at 82 % CPU), all with 0 errors. #585 stays open. **#586** (`6e74248`: #486 with
`BT_LOOKUP` rowid leaf probes, verified against the cell's rowid with an interpolation-search fallback, on by default)
held **285,000** (27,121 req/s, p95 38.3 / p99 529.2 ms, 0 err, 68 % CPU, 23 µs/req, 1,191 MB, 2026-12-07), below
#486's 300,000, so not merged: 300,000 passed the 2-minute probe but failed the 5-minute hold on p99 (3.11 s at 73 %
CPU); 310,000 failed the 2-minute probe on p95/p99 (1.68 / 3.17 s at 78 % CPU) and 320,000 on p95/p99 (812 ms / 1.21 s
at 87 % CPU), all with 0 errors. #586 stays open. **#587** (`bcb1b37`: #486 with `BT_HOLD` keeping up to 1,024 extra
`users` pager references until the transaction ends, on by default) held **290,000** (27,584 req/s, p95 34.0 / p99
303.2 ms, 0 err, 71 % CPU, 23 µs/req, 851 MB, 2026-12-08), below #486's 300,000, so not merged: 300,000 failed the
2-minute probe on p99 (2.31 s at 74 % CPU) and 320,000 on p95/p99 (706 ms / 1.53 s at 81 % CPU), all with 0 errors.
#587 stays open. **#588** (`56c180a`: #486 with `READ_TX_REUSE` keeping a read-only transaction open for up to 20 ms
across passes while checkpoints are idle, on by default) held **295,000** (27,995 req/s, p95 35.3 / p99 366.2 ms, 0
err, 73 % CPU, 23 µs/req, 1,522 MB, 2026-12-08), below #486's 300,000, so not merged: 310,000 passed the 2-minute
probe but failed the 5-minute hold on p95/p99 (639 ms / 2.57 s at 82 % CPU); 320,000 failed the 2-minute probe on
p95/p99 (1.08 / 1.91 s at 82 % CPU), all with 0 errors. #588 stays open. **#589** (`cf8ea91`: #486 with
`HELD_ANSWERS` releasing at most 1,024 held write connections at the start of a pass, on by default) held **295,000**
(27,972 req/s, p95 56.4 / p99 438.1 ms, 0 err, 73 % CPU, 23 µs/req, 1,477 MB, 2026-12-08), below #486's 300,000, so
not merged: 310,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (504 ms / 1.38 s at 80 % CPU);
320,000 failed the 2-minute probe on p95/p99 (1.65 / 2.29 s at 84 % CPU), all with 0 errors. #589 stays open.
**#590** (`ed7b844`: #486 with `CKPT_PACE_MIB` pacing bulk checkpoint database writes to 64 MiB/s, on by default)
held **270,000** (25,886 req/s, p95 17.6 / p99 102.5 ms, 0 err, 67 % CPU, 23 µs/req, 912 MB, 2026-12-08), below
#486's 300,000, so not merged: 280,000 failed the 2-minute probe on p99 (1.20 s at 71 % CPU) and 320,000 on p95/p99
(765 ms / 1.07 s at 84 % CPU), all with 0 errors. #590 stays open. **#591** (`65ad7d6`: #486 with `FRESH_FIRST`
reserving a quarter of each 2,048-answer pass for older ready-queue work before fresh completions, on by default) held
**285,000** (27,136 req/s, p95 63.6 / p99 309.2 ms, 0 err, 72 % CPU, 24 µs/req, 1,198 MB, 2026-12-08), below #486's
300,000, so not merged: 300,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99 (1.43 / 2.73 s at
81 % CPU); 310,000 failed the 2-minute probe on p95/p99 (796 ms / 1.06 s at 83 % CPU), all with 0 errors. #591 stays
open. **#594** (`daf9a0b`: #486 with `TASKRUN_HARVEST` zero-SQE harvest enters before each completion reap and
COOP_TASKRUN on deferred rings, on by default) held **300,000** (28,410 req/s, p95 90.9 / p99 596.4 ms, 0 err, 74 % CPU,
23 µs/req, 1,291 MB, 2026-12-08), level with #486's 300,000, so not merged: 310,000 failed the 2-minute probe on
p95/p99 (962 ms / 1.73 s at 77 % CPU) and 320,000 on p95/p99 (585 ms / 1.49 s at 85 % CPU), all with 0 errors. #594
stays open. **#595** (`f7d5b04`: #486 with `WAL_RECLAIM` advising away the page cache of the checkpointed WAL prefix
after each checkpoint, on by default) held **276,000** (26,380 req/s, p95 31.7 / p99 122.6 ms, 0 err, 70 % CPU,
24 µs/req, 1,039 MB, 2026-12-08), below #486's 300,000, so not merged: 290,000 passed the 2-minute probe but failed the
5-minute hold on p95/p99 (335 ms / 1.00 s at 78 % CPU); 300,000 failed the 2-minute probe on p95/p99 (633 ms / 1.32 s
at 82 % CPU) and 320,000 on p95/p99 (2.05 / 2.29 s at 93 % CPU), all with 0 errors. #595 stays open. **#596**
(`863b8dc`: #486 with `CHECKPOINT_STREAM` buffering the checkpoint's main-database writes into larger runs and
flushing and evicting each clean 1 MiB slice, on by default) held **295,000** (27,992 req/s, p95 35.7 / p99 341.6 ms,
0 err, 74 % CPU, 24 µs/req, 1,518 MB, 2026-12-08), below #486's 300,000, so not merged: 310,000 passed the 2-minute
probe but failed the 5-minute hold on p99 (3.40 s at 79 % CPU, 1 connection reset); 320,000 failed the 2-minute probe
on p95/p99 (1.28 / 1.52 s at 88 % CPU) with 0 errors. #596 stays open. **#597** (`7ad5859`: #486 with `ring_enter`
recomputing the outstanding count from the kernel's SQ head after a short submission and publishing the tail only for
new entries) held **290,000** (27,588 req/s, p95 31.1 / p99 274.4 ms, 0 err, 70 % CPU, 23 µs/req, 716 MB,
2026-12-08), below #486's 300,000, so not merged: 300,000 failed the 2-minute probe on p95/p99 (971 ms / 1.58 s at
76 % CPU) and 320,000 on p95/p99 (1.00 / 2.20 s at 87 % CPU), all with 0 errors. #597 stays open. **#598**
(`f0ae4f8`: #486 with `FAIR_CQ_REAP`, on by default, serving busy completion rings in 64-entry turns from a rotating
start ring when a burst exceeds the answer budget) held **300,000** (28,383 req/s, p95 199.6 / p99 692.4 ms, 0 err,
76 % CPU, 24 µs/req, 1,659 MB, 2026-12-08), level with #486's 300,000, so not merged: 310,000 failed the 2-minute
probe on p95/p99 (735 ms / 2.71 s at 81 % CPU) and 320,000 on p95/p99 (1.16 / 2.07 s at 83 % CPU), all with 0
errors. #598 stays open. **#599** (`5f6e460`: #486 with `AUTHOR_CURSORS`, on by default, reusing 32 SQLite users-table
cursors chosen by post id within each transaction) held **266,000** (25,479 req/s, p95 19.8 / p99 905.8 ms, 0 err,
63 % CPU, 22 µs/req, 674 MB, 2026-12-08), below #486's 300,000, so not merged: 280,000 passed the 2-minute probe but
failed the 5-minute hold on p99 (1.95 s at 68 % CPU); 290,000 failed the 2-minute probe on p99 (1.71 s at 68 % CPU),
300,000 on p95/p99 (639 ms / 1.46 s at 72 % CPU) and 320,000 on p95/p99 (1.00 / 2.17 s at 83 % CPU), all with 0
errors. #599 stays open.

**Connection collapses in scored entries' failing probes.** v-epoll-i098 #191: 270,000 passed the 2-minute probe but
failed the 5-minute hold with 60 % errors, nearly all `connection refused` from mid-hold on (an earlier attempt at
`0ed86bf` hit the 1-hour install timeout). c-iouring-moneebullah25 #244: 240,000 failed the 2-minute probe on p99
(2.6 s at 70 % CPU, 0 errors) and 320,000 collapsed (78 % errors, nearly all `connection refused`); its earlier #228
run: 240,000 passed the 2-minute probe but failed
the 5-minute hold with 70 % errors, nearly all `connection refused` from mid-hold on; 250k–320k 2-minute probes failed
the same way. crystal-rayo #218: CPU-bound, 210,000 failed the 5-minute hold on p99 (1.2 s at 87 %); the 320,000
2-minute probe collapsed (85 % errors, mostly connection refused).

ᶠ **The 65,535 file-descriptor limit, not speed.** These twenty-five serve 65,535 keep-alive users and the rest wait in the
listen queue until mload's 60 s timeout. Each scored run shows exactly ~21,900 timeouts = 0.93 % of requests, just under the
1 % rule — so 71,000 is "full fd table + 1 % slack", and the same number for a C++ server at 94 % CPU and a Zig one at 31 %
(Go fib #34: 61 % CPU, flat from 70k to 78k users while timeouts grow; C H2O #39: 39 % CPU, 4.9 ms p99, and its README
says it doesn't shed connections at the limit; C epoll #42: 39 % CPU at 60k, 93 % from 70k as it accepts and closes
the connections past the limit; Go stdlib #44: 38 % CPU, flat from 70k to 78k users, and its README says accept
pauses at the limit; PHP Swoole #24: 66 % CPU, flat from 75k to 78k users while timeouts grow; Go epoll #52: 41 % CPU, 78 ms p99, it
stops accepting at the limit and never closes idle keep-alives; C io_uring #55: 36 % CPU, 10 ms p99, request latency
flat from 20k to 78k users while connect timeouts grow; PHP Swoole #28: 71 % CPU, flat from 75k to 78k users while
timeouts grow; C io_uring #68: 84 % CPU from 70k, 44 ms p99, request latency flat from 70k to 80k users while connect
timeouts grow; Go epoll #100: 55 % CPU, 50 ms p99, CPU and req/s flat from 70k to 78k users while timeouts grow; Rust Axum #114: 40 % CPU, 3.5 ms p99, CPU and request
latency flat from 70k to 80k users while connect timeouts grow; Java Micronaut #116: 85 % CPU, 148 ms p99, CPU and req/s
flat from 70k to 78k users while timeouts grow; C libco #121: 52–54 % CPU, 210 ms p99, CPU and req/s flat from 70k to 80k
users while timeouts grow; Java Reactor Netty #138: 62–65 % CPU, 56 ms p99, CPU and req/s flat from 70k to 78k users
while timeouts grow; Rust Axum #140: 52–54 % CPU, 11 ms p99, CPU and req/s flat from 70k to 80k users while timeouts grow; Bun Yatta #179:
65 % CPU at 60k, 91 % from 70k, req/s flat from 70k to 78k users while timeouts grow; Rust mq-bridge #253: 73–76 % CPU, 106 ms p99, CPU and
req/s flat from 70k to 80k users while timeouts grow; C io_uring #270: 36–39 % CPU, 3.4 ms p99, CPU and req/s flat from
70k to 78k users while connect timeouts grow; Rust Axum #524: 69–71 % CPU, 239 ms p99, CPU and req/s flat from 70k to
78k users while timeouts grow; Trux #145: 52–54 % CPU, 232 ms p99, CPU and req/s flat from 70k to 80k users while
timeouts grow).
Zig (1.5 ms p99) and Deno (13 ms p99, 47 % CPU) would go much further without the rule-mandated limit. Worth considering a
rules note: the < 1 % error budget lets an fd-capped server "hold" ~8 % more users than it can actually connect.

Entries above 71,000 get there by closing idle keep-alive connections (`Connection: close` or RST near the limit) so the
client reconnects — c-epoll, Java NIO and V show this as EOF/reset errors under 1 %; the io_uring entries manage up to
~524k fixed-file slots/rings.

ᵈ **Disk-bound, not CPU-bound.** Quarkus never sets `synchronous`, so SQLite defaults to FULL: an fsync per commit, one
commit per request — 26–39 % iowait during its probes (37 % over the scored hold).

ᵍ **F# crashes past ~65k connections.** At 68,000 and 70,000 users the .NET runtime aborts (`PAL_SEHException`, core dump)
about a minute into the ramp, as connections pass the 65,535 fd limit, and every later connection is refused (86 % errors).
Not disk-bound: iowait was 1–6 %; it sets `wal_autocheckpoint = 0` and checkpoints on its own thread (Db.fs:123).
*(Corrected 2026-10-22: an earlier version of this report misread the monitor columns — it reported idle time as iowait —
and blamed F#'s limit on auto-checkpoint I/O.)*

ⁿ **Go gnet #38 and #48 exit at the fd limit.** When `accept` fails with "too many open files", gnet v2.10.0 shuts the
engine down and `gnet.Run` returns, so the process exits (journal, 80k probe) and every later connection is refused
(86–90 % errors at 68k/70k/80k, 6–10 % CPU). At 65,000 both were clean at 42 % CPU. Go fasthttp #56 does the same
(`accept4: too many open files`, exit status 1, at 68k/70k/80k); at 65,000 it was clean at 77 % CPU, 19 ms p99.
Go fasthttp #106 stops the same way past the fd limit (86–90 % connection refused at 68k/70k/80k, 4–6 % CPU); at 65,000
it was clean at 66 % CPU, 66 ms p99.
Go io_uring #359 (`f3b7993`) exits the same way (`too many open files`, exit status 1, at 68k/70k/80k: 86–90 % connection
refused, 5–7 % CPU); at 65,000 it was clean at 32 % CPU, 4.6 ms p99. It is now scored at its follow-up #360
(`7471803`, was 65,000 at #359): when `accept` hits the fd limit it retires idle keep-alive connections and backs off
10 ms instead of exiting, so 69,000 held at 38 % CPU (0.29 % errors, EOF on retired keep-alives); 75k (2 min) failed
on p99 (1.91 s) and 73k (5 min) failed with mass connection refused. It is now scored at its follow-up #363 (`d7cbb14`,
was 69,000 at #360): a local io_uring binding with multi-ring direct descriptors and provided buffers (transport adapted
from go-iouring-trungdlp, credited) held **247,000** at 79 % CPU, 0 errors; 260k (5 min) failed on p99 (1.66 s). It is
now scored at its follow-up #364 (`14cdc3c`, was 247,000 at #363): the ring waits for the first completion instead of
256, so **270,000** held at 91 % CPU, 0 errors; 280k (2 min) failed on p99 (1.75 s). It is now scored at its follow-up
#369 (`4d85716`, merged 2026-11-09, was 270,000 at #364): the pipeline is bounded per pass, SQLite is built with
`SQLITE_OMIT_*` flags and an explicit `sqlite3_initialize`, and the no-op lock-table calls are gone, so **276,000** held
at 93 % CPU, 0 errors; 290k passed the 2-minute probe but failed the 5-minute hold on p99 (1.58 s). Follow-up #370
(`9fd80b9`, 2026-11-09: header-name length check, b-tree reader helpers; the SSE2 feed path is off in the default build)
held **250,000** at 88 % CPU (24,098 req/s, p99 470 ms, 0 errors; 260k/280k failed the 2-minute probe on p99). That is
below #369's 276,000, so it is not merged and the row stays at #369. Re-run at `f74a600` (2026-11-09: SSE2 feed
serializer on amd64, smaller non-feed buffers, queued requests first) held **271,000** at 86 % CPU (25,943 req/s, p99
269 ms, 0 errors; 300k passed the 2-minute probe but 300k and 285k failed the 5-minute hold on p99, 12.8 s / 1.46 s).
Still below 276,000, so the row stays at #369. Re-run at `7fb41dd` (2026-11-10: background WAL checkpoints start at
4,096 frames instead of 8,192) held **260,000** at 88 % CPU (24,946 req/s, p99 621 ms, 0 errors; 270k and 280k failed
the 2-minute probe on p99, 3.72 s / 1.36 s). Still below 276,000, so the row stays at #369. Re-run at `1ca0c03`
(2026-11-10: adaptive passive-checkpoint budget of 8,192–16,384 pages) held **266,000** at 90 % CPU (25,444 req/s, p99
608 ms, 0 errors; 280k passed the 2-minute probe but failed the 5-minute hold on p99, 11.2 s; 290k failed the 2-minute
probe). Still below 276,000, so the row stays at #369. Re-run at `a898775` (2026-11-10: bulk/tail checkpoint split with
POSTs held up to 250 ms during the tail, checkpoint worker at nice 5, 64 MiB WAL chunk size) held **260,000** at 91 % CPU
(24,999 req/s, p99 316 ms, 0 errors; 270k and 280k failed the 2-minute probe on p99, 812 ms / 1.22 s). Still below
276,000, so the row stays at #369. Re-run at `9b938fb` (2026-11-10: #369's code plus the `a898775` checkpoint change)
held **270,000** at 92 % CPU (25,867 req/s, p99 118 ms, 0 errors; 280k failed the 2-minute probe on p99, 2.99 s).
Still below 276,000, so the row stays at #369. Re-run at `8777f61` (2026-11-10: checkpoint trigger 8,192 → 10,240
frames) held **155,000** at 59 % CPU (15,263 req/s, p99 8.9 ms, 0 errors); 160k failed the 2-minute probe on p99
(1.31 s) at only 60 % CPU with TCP-connect p99 1.03 s, so the limit in this run was not CPU. Still below 276,000, so the
row stays at #369. Re-run at `5cb9710` (2026-11-11: checkpoint trigger back to 8,192, SSE2 feed path on amd64) held
**260,000** at 91 % CPU (24,942 req/s, p99 246 ms, 0 errors; 270k and 280k failed the 2-minute probe on p99, 3.21 s /
4.77 s). Still below 276,000, so the row stays at #369. Re-run at `420e718` (2026-11-11: secondary io_uring rings are
only entered when they have work) held **260,000** at 89 % CPU (24,993 req/s, p99 177 ms, 0 errors; 270k and 280k
failed the 2-minute probe on p99, 1.66 s / 5.88 s). Still below 276,000, so the row stays at #369. Re-run at `9a20ada`
(2026-11-11: idle ring completions batched, wait target capped by open connections) held **250,000** at 80 % CPU
(24,094 req/s, p99 291 ms, 0 errors; 260k and 280k failed the 2-minute probe on p99, 19.0 s / 3.27 s). Still below
276,000, so the row stays at #369. Re-run at `4d2921a` (2026-11-11: server code back to #369's, plus a README note and
a test file) held **240,000** at 86 % CPU (23,220 req/s, p99 545 ms, 0 errors; 250k, 260k and 280k failed the 2-minute
probe on p99, 1.80 s / 2.71 s / 25.6 s). Still below 276,000, so the row stays at #369. Re-run at `a9552cf`
(2026-11-12: ring-0 wait target 1 → 4, capped by open connections) held **240,000** at 81 % CPU (23,188 req/s, p99
562 ms, 0 errors; 250k, 260k and 280k failed the 2-minute probe on p99, 1.46 s / 1.87 s / 5.02 s). Still below 276,000,
so the row stays at #369. Re-run at `d57b119` (2026-11-12: ring-0 wait target 4 → 2) held **238,000** at 83 % CPU
(23,047 req/s, p99 335 ms, 0 errors; 250k passed the 2-minute probe but failed the 5-minute hold on p99, 1.21 s; 260k
and 280k failed the 2-minute probe on p99, 3.17 s / 8.09 s). Still below 276,000, so the row stays at #369. Re-run at
`890d528` (2026-11-12: ring-0 wait target 2 → 4, checkpoint diagnostics behind a build tag that is off by default) held
**250,000** at 85 % CPU (24,090 req/s, p99 602 ms, 0 errors; 260k and 280k failed the 2-minute probe on p99, 2.09 s /
4.72 s). Still below 276,000, so the row stays at #369.
go-gnet-kaikegm is now scored at its follow-up #180 (`372538d`, was 65,000 at #48): it closes the oldest idle
connections past 55k open, so it no longer hits the limit at 80–93k (88,000 held at 77 % CPU, CPU-bound: 93k failed the
5-minute hold on p99), but a fast ramp to 120k/160k still fills the fd table and the process exits the same way (89–94 %
connection refused).

ˢ **C++ io_uring #98 stalls at the fd limit.** At 65,000 it was clean at 30 % CPU (55 ms p99). At 68k/70k/80k it went to
100 % CPU and timed out 21–30 % of requests (~1,780 req/s), likely because a failed accept (EMFILE) ends the multishot
accept and the loop re-arms it straight away, so it spins on accept errors (server.cpp:281–326).

ᵐ **Go Gin #103 is memory-bound.** Latency stays low (4.8 ms p99 at 42 % CPU), but memory grows with users: 1.6 GB at
27,000. At 28,000+ (5-minute hold) and 29k/30k/40k it was OOM-killed and later connections were refused (50–75 %
errors). Its first run, before the rig capped the app at 1,750 MB, used all 2 GB at ~28k and froze the box.
Crystal Kemal #146 is the same: 27 ms p95 / 153 ms p99 at 24 % CPU, but 1.6 GB at 19,000; at 20,000+ (including the
20,000 5-minute hold) the app was OOM-killed and restarted every 1–4 minutes, and connections in between were refused
(40–93 % errors at 4–21 % CPU).

ˡ **Lua lunet #126's errors are writes cut off near full CPU.** The 0.93 % in its scored hold (93 % CPU) are EOFs
(connection closed with no response), almost all on POSTs: 12 % of likes and 10 % of new posts failed, 0 reads. They
grow with load (0.26 % at 23k, 1.45 % at 25k); at 30k+ Nginx also returns 502/504s.

ʷ **Crystal Kemal #194's errors are dropped writes at half CPU.** The 0.96 % in its scored hold (51 % CPU) are EOFs, all
on POSTs: 13 % of likes and 10 % of new posts failed, 0 reads. They grow with load (0.27 % at 23k, 1.44 % at 25k, 5.5 %
at 40k) while CPU stays at 50–79 %, so the write path, not CPU, is the limit.

ᵞ **Go Fiber #328's errors are dropped writes at half CPU.** The 0.94 % in its scored hold (49 % CPU) are EOFs, all
on POSTs: 13 % of likes and 11 % of new posts failed, 0 reads. They grow with load (0.25 % at 23k, 1.37 % at 25k, 5.5 %
at 40k) while CPU stays at 48–79 %, so the write path, not CPU, is the limit.

ᴼ **Emacs Lisp #444's errors are dropped writes at three-quarters CPU.** The 0.96 % in its scored hold (76 % CPU) are
EOFs, all on POSTs: 13 % of likes and 11 % of new posts failed, 0 reads. They grow with load (0.29 % at 23k, 1.38 % at
25k); at 30k+ Nginx also returns 502/504s (7.8 % errors at 96 % CPU). Its follow-up **#464** (`80e2dd4`, serves
direct on :80, keeps 32 connections alive and answers the rest with `Connection: close`, constant-time JWT signature
compare; held, not merged: open question for Arjay, see the rule flags) held **35,000** (3,434 req/s, p95 90.0 /
p99 209.8 ms, 0 err, 92 % CPU, 249 µs/req, 111 MB, 2026-11-15), 42/42 tests. CPU-bound: the 37,000 5-minute hold
failed on p95/p99 (596 / 971 ms, 0 errors, 96 % CPU). The row stays at #444's merged score until that's answered.

ᶞ **Go net/http #475's errors are dropped writes at 61 % CPU.** The 0.90 % in its scored hold are EOFs, all on POSTs:
12 % of likes and 10 % of new posts failed, 0 reads. They grow with load (0.24 % at 23k, 1.31 % at 25k, 5.5 % at 40k)
while CPU stays at 60–74 % below 40k, so the write path, not CPU, is the limit. Its Rust (axum) counterpart **#476**
(`c4ec089`) shows the same pattern at 55 % CPU: 0.89 % EOFs in its scored hold, all on POSTs (12 % of likes and 9 % of
new posts failed, 0 reads), rising to 1.34 % at 25k and 5.5 % at 40k.

ᴴ **Prolog went from Nginx to direct.** Its merged #455 code (`dfc07fc`), behind Nginx, held 24,000 (2,362 req/s, p95 49.1 /
p99 111.0 ms, 73 % CPU, 287 µs/req, 84 MB, 2026-11-15) with 0.95 % errors: EOFs, all on POSTs (13 % of likes and 11 % of
new posts, 0 reads), growing with load (0.26 % at 23k, 1.37 % at 25k, 3.3 % at 30k, 7.0 % at 40k) at 73–100 % CPU. Its
follow-up #471 (`469b5f4`, merged) serves the port itself and holds every keep-alive connection on an epoll set (a
64-line C foreign library, `epoll4pl.c`; HTTP, JWT, SQL and the serve loop stay in Prolog). It sits at the fd limit at
84 % CPU from 70k up, and the 0.93 % in the scored hold are connect timeouts past 65,535 connections (75,000 passed the
2-minute probe but failed the 5-minute hold at 1.59 %; 78,000 and 80,000 failed the 2-minute probe at 1.35 % / 1.68 %).

ᶦ **Tcl went from Nginx to direct.** Its merged #456 code (`4a106ce`), behind Nginx, held 24,000 (2,364 req/s, p95 6.3 /
p99 99.5 ms, 59 % CPU, 232 µs/req, 83 MB, 2026-11-15) with 0.97 % errors: EOFs, all on POSTs (13 % of likes and 11 % of
new posts, 0 reads), growing with load (0.26 % at 23k, 1.35 % at 25k, 3.3 % at 30k, 5.5 % at 40k) at 57–87 % CPU. Its
follow-up #470 (`b81f018`, merged) serves the port itself on a Tcl 8.7a5 it builds from the release tarball, with a
126-line patch to Tcl's epoll notifier, and keeps every keep-alive connection. It is CPU-bound with 0 errors in the
scored hold: 45,000 failed the 2-minute probe on p99 (1.28 s at 91 % CPU) and 50,000 on p99 plus 0.43 % timeouts (95 %).
On the rig its `install.sh` exited 100 (the box already had a newer `libsqlite3-tcl`, 3.45.1-1ubuntu2.9, than the
pinned 3.45.1-1ubuntu2, and apt won't downgrade without `--allow-downgrades`); every package it needs was already
installed, so the run went ahead unpatched on that newer binding. Follow-up #477 (`8a0b1a8`, 2026-11-16, open) adds
`--allow-downgrades` to that install and changes nothing else; it held the same 43,000 (4,222 req/s, p95 59.9 / p99
201.6 ms, 0 errors, 86 % CPU, 189 µs/req, 703 MB; 42/42; 45,000 failed the 2-minute probe on p99), so the row stays at
#470's run.

ᵅ **TeX went from Nginx to direct.** Its merged #457 code (`3734a94`), behind Nginx, held 24,000 (2,362 req/s, p95 28.4 /
p99 88.3 ms, 62 % CPU, 244 µs/req, 80 MB, 2026-11-15) with 0.96 % errors: EOFs, all on POSTs (13 % of likes and 11 % of
new posts, 0 reads), growing with load (0.24 % at 23k, 1.41 % at 25k, 3.3 % at 30k, 5.5 % at 40k) at 55–88 % CPU. Its
follow-up #468 (`10138e1`, merged) serves the port itself and holds every keep-alive connection on an epoll set (a
~100-line C module, `evio.c`; HTTP, JWT, SQL and the serve loop stay in Lua/TeX). It is CPU-bound at the fd limit: 93 %
CPU from 70k up, and the 0.93 % in the scored hold are connect timeouts past 65,535 connections (75,000 passed the
2-minute probe but failed the 5-minute hold at 1.59 %; 78,000 and 80,000 failed the 2-minute probe at 1.36 % / 1.69 %).

ᴾ **C epoll #421 is memory-bound.** At 49,000 it was clean at 35 % CPU (76 ms p99), but its cgroup peaked at 1.5 GB
(1.6 GB at 52k). From 52k up (52k-5m, 53k/55k/60k/80k-2m) the box ran out of memory and rebooted itself mid-probe
(journal silent), so most connections were refused (73–92 % errors).

ᵏ **Go net/http #129 is memory-bound.** At 45,000 it was clean at 67 % CPU (303 ms p99), but its cgroup peaked at 1.5 GB.
At 47k/48k/50k/60k/80k it was OOM-killed during the ramp (kernel log) and most later connections were refused (54–93 %
errors, 6–36 % CPU).

ʰ **D arsd hybrid #160 is connection-capped, not CPU-bound.** At 22,000 it ran at 37 % CPU (97 ms p99). From 23,000
up most new connections were refused (28 % errors at 23k, 32 % at 25k, 76–84 % at 30k/40k) while CPU stayed at
40–44 %, with no OOM kill in the kernel log.

ᵃ **asm-epoll #207's errors are rolled-back writes near full CPU.** It is the follow-up to #130 (120,000 at `8c3c277`),
scored at `d273c86`. The 0.61 % in its scored hold (95 % CPU) are all HTTP 500s (34,684), only on POSTs: 8 % of likes
and 8 % of new posts failed, 0 reads. Its group commit answers 500 when a batch rolls back. The 165k/170k 2-minute
probes had 0 errors but failed on p99 (3.9 s / 1.8 s). At 180,000 the app stopped mid-probe (73 % `connection
refused`, app cgroup memory down to 0).

ʲ **Go io_uring #168 stalls on open connections, not CPU.** At 29,000 it ran at 21 % CPU (2.2 ms p95, 42 ms p99, 326 MB).
Above that, requests on already-open connections hit mload's 60 s timeout while CPU stayed at 24–35 % and TCP connects
stayed fast (0.3 ms p99): 1.8 % timeouts in the 33,000 and 1.7 % in the 31,000 5-minute holds, 4.9 % at 35,000 (2-min),
and a 1.6 s p99 at 40,000.

ᶜ **C io_uring #239 is connection-capped at ~65k, not CPU-bound.** At 65,000 it ran at 28 % CPU (32 ms p95, 56 ms p99,
0 errors). From 68,000 up, connections past the cap got EOF / `connection reset by peer` (5.2 % at 68k, 9.1 % at 70k,
24.6 % at 80k) while CPU stayed at 37–51 %. Its fixed-file table is sized from `RLIMIT_NOFILE` (server.c:1117), one slot
per connection. **C++ io_uring #412** (`7315af0`) is capped at the same point: at 65,000 it ran at 31 % CPU (109 ms
p95, 221 ms p99, 0 errors, 401 MB); 68,000, 70,000 and 80,000 failed on EOF / `connection reset by peer` (5.5 %, 9.3 %,
24.8 %) at 37–56 % CPU. `7315af0` widened the completion tag's slot to 24 bits, but the connection table is still sized
from `RLIMIT_NOFILE` minus 128 (main.cpp:643), and systemd gives 65,535. Its earlier `2598291` run also held 65,000.
Its follow-up #442 replaced the #412 row (see ᴹ); its merged `ef421d0` is capped at about 131,000 connections, and
follow-up #483 (merged at `a77a5bb`) now replaces that row.
**Zig io_uring #454** (`ede8d01`) is capped at the same point: at 65,000 it ran at 34 % CPU (33.6 ms p95, 57.0 ms
p99, 0 errors, 258 MB); 68,000, 70,000 and 80,000 failed on `connection reset by peer` (5.2 %, 9.1 %, 24.6 %) at
41–59 % CPU. Its direct-descriptor table has one slot per connection, at most 65,535 (main.zig:55).
Its follow-up #460 (`7c2ebfb`, 8 rings with their own descriptor tables) is no longer capped and replaces the #454 row:
it held **219,000** (21,373 req/s, p95 20.6 / p99 396.6 ms, 0 errors, 79 % CPU, 34 µs/req, 566 MB, 2026-11-15). 230,000
passed the 2-minute probe but failed the 5-minute hold on p99 (1.01 s, 0 errors, 82 % CPU); 240,000 failed on p99
(13.2 s, 0 errors) and 320,000 on `connection refused` (80.7 %). Its later commit `122da96` held **260,000** (25,010 req/s, p95 39.4 / p99 163.6 ms, 0 errors, 80 %
CPU, 29 µs/req, 638 MB, 2026-11-15); 270,000 and 280,000 failed the 2-minute probe on p99 (2.35 s,
2.65 s) and 320,000 on p95 (38 s). Its merged commit `b118b95` (all 8 rings accepting from the start, larger response
pool, shorter idle wait) held **280,000** (26,674 req/s, p95 114.3 / p99 369.9 ms, 0 errors, 90 % CPU, 30 µs/req,
910 MB, 2026-11-16) and is the row now; 290,000 failed the 2-minute probe on p99 (4.45 s) and 300,000 on p95 (22.8 s).
Its follow-up **#488** (`4b2fc29`: 6 rings started on demand, 64 MiB page cache, single-pass `/posts/:id`, smaller
response pool; the clang PGO build compiled on the box this time; held, not merged: below the merged row) held
**219,000** (21,378 req/s, p95 16.6 / p99 98.5 ms, 0 errors, 63 % CPU, 27 µs/req, 797 MB, 2026-11-17); 230,000 passed
the 2-minute probe but failed the 5-minute hold on p99 (8.33 s, 69 % CPU), 240,000 failed the 2-minute probe on p99
(1.25 s) and 320,000 on p95 (36.0 s). Its next commit `68c90b7` (a short wait that rotates across rings once more
than one is active) held **270,000** (25,836 req/s, p95 63.6 / p99 291.3 ms, 0 errors, 86 % CPU, 30 µs/req, 915 MB,
2026-11-17), still below the merged row, so it isn't merged either; 280,000 failed the 2-minute probe on p99 (3.76 s)
and 320,000 on p95 (37.1 s). Its commit `4ba3152` held **257,000** (24,754 req/s, p95 22.4 / p99 148.1 ms, 0 errors,
69 % CPU, 25 µs/req, 854 MB, 2026-11-20); 270,000 passed the 2-minute probe but failed the 5-minute hold on p99
(16.2 s), 280,000 failed the 2-minute probe on p99 (2.15 s) and 320,000 on p95 (19.0 s). Also below the merged row,
and it writes SQLite's private cursor fields (see the open questions below), so it isn't merged.

ᴹ **C++ io_uring #442** (`8512d44`, follow-up to the merged #412's 65,000 ᶜ: rewrite into `src/`, PASSIVE checkpoints on
a second connection) held **199,000** (19,576 req/s, p95 15.0 / p99 80.7 ms, 0 errors, 64 % CPU, 30 µs/req, 1,170 MB,
2026-11-14). The 2-minute probes passed up to 220,000 (230,000 failed on p99 1.07 s), but the 5-minute holds at
220,000 and 209,000 failed on HTTP 500s on every route (2.41 % and 1.06 %) that never showed in a 2-minute probe. The
head moved to `3c73fa6` during that run. `3c73fa6` (the 20 feed authors read in one pass
over the `users` B-tree pages, below the cursor API; dropped again in `ef421d0`) held **219,000** (21,372 req/s, p95 29.8 / p99 154.1 ms, 0.48 %
errors, 71 % CPU, 31 µs/req, 1,130 MB, 2026-11-14). The 2-minute probes passed up to 230,000 (240,000 failed on p99
2.47 s); the 5-minute hold at 230,000 failed on HTTP 500s again (3.35 %, with connect p99 7.2 s), and the 219,000 hold
still had 37,218 HTTP 500s (0.48 %, under the 1 % line). **The row is now scored at `0d958c4`** (eventfd wakeups,
COMMIT retry on BUSY, RESTART checkpoints through `sqlite3_wal_checkpoint_v2` that keep the WAL small): it held
**220,000** (21,320 req/s, p95 341.6 / p99 465.0 ms, 0 errors, 71 % CPU, 31 µs/req, 777 MB, 2026-11-15), so the HTTP
500s are gone. 230,000 and 240,000 failed the 2-minute probe on p99 (1.91 s and 2.40 s, 0 errors); 320,000 failed on
`connection refused` (79.4 %). A newer head, `3651f8f` (WAL write-coalescing shim VFS, PASSIVE checkpoints with
POSTs held while the WAL is long), held **200,000** (19,691 req/s, p95 7.1 / p99 36.8 ms, 0 errors, 69 % CPU,
33 µs/req, 1,021 MB, 2026-11-15); its 5-minute hold at 210,000 failed on latency (p95 513.7 ms / p99 1.84 s, 0 errors,
75 % CPU), so the row stayed at `0d958c4`. **The row is now the merged commit `ef421d0`** (the feed authors read
through B-tree cursors again, a `SQLITE_CONFIG_PCACHE2` wrapper credited to #245, rings grown on demand): it held
**125,000** (12,306 req/s, p95 1.5 / p99 7.5 ms, 0 errors, 43 % CPU, 32 µs/req, 326 MB, 2026-11-16). 130,000, 140,000
and 160,000 failed the 2-minute probe on `connection refused` (1.09 %, 11.1 %, 26.2 %, all on GET /feed, each new
connection's first request) at 45–52 % CPU: the server starts at most 2 rings × 65,535 slots, so it can't take more
than about 131,000 connections. It replaces the unmerged `0d958c4` row (220,000) because only `ef421d0` was merged.
Follow-up #483's first run, at `c3bd5f3` (ring count follows a 400,000-connection target, up to 16 rings; the process
raises its own `RLIMIT_NOFILE` to `fs.nr_open`), held **209,000** (20,476 req/s, p95 17.3 / p99 266.4 ms, 0 errors,
66 % CPU, 30 µs/req, 602 MB, 2026-11-17), so the 131,000-connection cap is gone; 220,000 failed the 5-minute hold on
`connection refused` (78.2 %, 98 % CPU). The head moved during that run. **The row is now #483's merged commit
`a77a5bb`** (answer cap of 2,048 per pass with an oldest-first queue for deferred reads, feed like counts decoded from
the index cursor's page, credited to #264): it held **220,000** (21,447 req/s, p95 24.9 / p99 614.4 ms, 0 errors, 64 %
CPU, 28 µs/req, 804 MB, 2026-11-17). 230,000 and 240,000 failed the 2-minute probe on p99 (3.54 s, 5.07 s, 0 errors)
and 320,000 on `connection refused` (78.1 %). Follow-up #492 (`4de4148`: 8 `SO_REUSEPORT` listeners credited to #264,
LIFO ready queue with 8 s aging) held **210,000** (20,578 req/s, p95 13.3 / p99 127.6 ms, 0 errors, 61 % CPU, 27 µs/req,
674 MB, 2026-11-17); 220,000 and 240,000 failed the 2-minute probe on p99 (4.28 s, 2.82 s, 0 errors) and 320,000 on
`connection refused` (78.6 %). That is below the merged 220,000, so the row stays at `a77a5bb` and #492 isn't merged.
#492's next head `6eb10bb` (`malloc_trim` when idle, checkpoint copying while writes are held, WAL gate 4,096 frames)
held **220,000** (21,444 req/s, p95 17.3 / p99 561.8 ms, 0 errors, 63 % CPU, 27 µs/req, 756 MB, 2026-11-17); 230,000
failed the 2-minute probe on p99 (3.08 s, 0 errors), 240,000 and 320,000 on `connection refused` (80.3 %, 78.6 %). That
ties the merged 220,000 without beating it, so the row stays at `a77a5bb` and #492 isn't merged. **The row is now
#492's merged commit `e1696c8`** (drain budget 2,048 completions per ring per pass, aged backlog entries answered every
other slot instead of all at once): it held **260,000** (25,008 req/s, p95 49.1 / p99 182.5 ms, 0 errors, 75 % CPU,
27 µs/req, 670 MB, 2026-11-18). 270,000 and 280,000 failed the 2-minute probe on p99 (1.53 s, 2.07 s, 0 errors) and
320,000 on p99 14.8 s with 0.068 % timeouts. It beats the merged 220,000, so #492 is merged and replaces #483's row.
**The row is now follow-up #514 at `b76816c`** (feed id-span fast path widened from 64 to 512 posts, idea credited to
#264): it held **270,000** (25,812 req/s, p95 103.5 / p99 567.4 ms, 0 errors, 79 % CPU, 28 µs/req, 1,097 MB,
2026-11-18). 280,000 failed the 2-minute probe on p99 (2.52 s, 0 errors) and 320,000 on p99 14.5 s with 0.29 %
timeouts. The head moved during that run, so #514 isn't merged yet, and the merged code is still #492's `e1696c8`
(260,000). #514's next head `caef8ce` (`IORING_OP_SEND_ZC` for responses of 4 KB and up, a `std::pmr` pool for
deferred buffers, PGO built on the box) scored **0** (2026-11-18): it passed the tests, but every probe from 20,000
down to 500 users lost requests to 60 s timeouts at almost idle CPU (37.9 % at 20,000, 22.7 % at 500, with every like
and a third of `/feed` requests unanswered), so it isn't merged and the row stays at `b76816c`. #514's next head
`0e3f5fd` (fix for the zero-copy send deadlock, listener receive buffer capped at 16 KiB) held **270,000** (25,846
req/s, p95 80.7 / p99 277.2 ms, 0 errors, 77 % CPU, 27 µs/req, 1,214 MB, 2026-11-19); 280,000 failed the 2-minute
probe on p99 (2.26 s, 0 errors) and 320,000 on p99 10.8 s with 0.051 % timeouts. That ties `b76816c`, and the head
moved during the run (to `7bac38a`, now queued), so it isn't merged and the row stays at `b76816c`. **The row is
now #514's merged commit `7bac38a`** (a receive-buffer governor for new connections driven by the box's TCP memory
pressure, credited to #486, and a 16 s aging tier, credited to #326): it held **270,000** (25,867 req/s, p95 69.5 /
p99 218.3 ms, 0 errors, 76 % CPU, 27 µs/req, 1,085 MB, 2026-11-19). 280,000 failed the 2-minute probe on p99 (38.6 s,
0.51 % timeouts) and 320,000 on p99 12.8 s with 0.060 % timeouts. It beats the merged 260,000 (`e1696c8`), so #514 is
merged and the row moves to `7bac38a`. Follow-up #522 (`cefdf9b`: ready-queue backpressure at 65,536,
`M_ARENA_MAX=1`, trimming during backlog, the `std::pmr` pool reverted) held **260,000** (24,894 req/s, p95 107.7 / p99
672.0 ms, 0 errors, 77 % CPU, 28 µs/req, 952 MB, 2026-11-19); 270,000 and 280,000 failed the 2-minute probe on
`connection refused` (73.6 %, 55.9 %) and 320,000 on p99 10.5 s with 0.008 % timeouts. That is below the merged
270,000, so #522 isn't merged and the row stays at `7bac38a`. **The row is now #522 at `d3ab60c`** (the backpressure
reverted, accepting resumed once the ring drains, credited to #264): it held **310,000** (29,278 req/s, p95 61.1 /
p99 234.0 ms, 0 errors, 82 % CPU, 25 µs/req, 853 MB, 2026-11-19). 320,000 failed the 2-minute probe on p99 13.0 s with
0.33 % timeouts. The head moved during that run (to `656946e`), so `d3ab60c` was never merged. **The row is now
#522's merged commit `656946e`** (`d3ab60c` with the accept depth cut from 2,048 to 1,024): it held
**290,000** (27,526 req/s, p95 79.9 / p99 678.7 ms, 0 errors, 79 % CPU, 26 µs/req, 773 MB, 2026-11-19). 300,000 failed
the 2-minute probe on p99 (4.45 s, 0 errors) and 320,000 on p99 (4.50 s, 0 errors). It beats the merged 270,000
(`7bac38a`), so #522 is merged and the row moves to `656946e`, replacing the unmerged `d3ab60c` (310,000).
Follow-up #526 (`d4886c4`: accept depth back to 2,048) held **270,000** (25,866 req/s, p95 62.3 / p99 205.7 ms,
0 errors, 77 % CPU, 27 µs/req, 959 MB, 2026-11-20); 280,000 failed the 2-minute probe on p99 (5.60 s, 0 errors) and
320,000 on p99 15.4 s with 0.24 % timeouts. That is below the merged 290,000, so #526 isn't merged and the row stays
at `656946e`. #526 at `635e01a` (accept depth 2,048, 64 answers per pass, 64 MB page cache, `TCP_QUICKACK` off on the
listeners) held **280,000** (26,698 req/s, p95 47.2 / p99 442.5 ms, 0 errors, 78 % CPU, 26 µs/req, 884 MB,
2026-11-20); 290,000 failed the 2-minute probe on p99 (1.08 s, 0 errors), 300,000 on p99 (1.95 s, 0 errors) and
320,000 on p99 11.0 s with 0.37 % timeouts. Still below the merged 290,000, so #526 isn't merged and the row stays
at `656946e`. #526 at `89861f2` (256 answers per pass instead of 64) held **290,000** (27,550 req/s, p95 45.3 / p99
493.6 ms, 0 errors, 81 % CPU, 26 µs/req, 853 MB, 2026-11-20); 300,000 failed the 2-minute probe on p99 (2.09 s,
0 errors) and 320,000 on p99 12.5 s with 0.19 % timeouts. That ties the merged 290,000, so #526 isn't merged and the
row stays at `656946e`. #526 at `883b902` (per-slot author cursors, bound `created_at`, SHA-256 through libcrypto)
held **285,000** (27,141 req/s, p95 38.3 / p99 328.3 ms, 0 errors, 76 % CPU, 25 µs/req, 1,329 MB, 2026-11-20); 300,000
passed the 2-minute probe but failed the 5-minute hold on p99 (1.23 s, 0 errors), 310,000 failed the 2-minute probe on
p99 (4.63 s, 0 errors) and 320,000 on p99 3.58 s with 0.004 % timeouts. Below the merged 290,000, so #526 isn't merged
and the row stays at `656946e`. #526 at `2c7f2b2` (accept depth fixed at 512 per ring, `posix_fadvise` on its own WAL
after a full checkpoint) held **280,000** (26,680 req/s, p95 86.5 / p99 503.6 ms, 0 errors, 77 % CPU, 26 µs/req, 671 MB,
2026-11-28); 290,000 failed the 2-minute probe on p99 (8.58 s, 0 errors), 300,000 on p99 11.9 s and 320,000 on p99
11.8 s with 0.218 % timeouts. Below the merged 290,000, so #526 isn't merged and the row stays at `656946e`.
#526 at `65709b8` (the like/author caches removed) held **210,000** (20,560 req/s, p95 27.8 / p99 79.9 ms, 0 errors,
61 % CPU, 27 µs/req, 848 MB, 2026-11-29); 220,000 failed the 2-minute probe on p99 (1.34 s, 0 errors), 240,000 on p99
5.65 s and 320,000 on 43.4 % errors (connection refused). Below the merged 290,000, so #526 isn't merged and the row
stays at `656946e`. #526 at `c752e4d` (checkpoint boundary/backoff, ring count from the actual slots, sparse like
seeks) held **266,000** (25,394 req/s, p95 51.1 / p99 853.3 ms, 0 errors, 71 % CPU, 25 µs/req, 987 MB, 2026-11-29);
280,000 passed the 2-minute probe but failed the 5-minute hold on p99 (3.68 s, 0 errors), 290,000 failed on p99 6.69 s
and 300,000 on p99 8.41 s. Below the merged 290,000, so #526 isn't merged and the row stays at `656946e`. The head moved
to `9fe8bd3` during that run; it is queued for its own run. #526 at `9fe8bd3` (request scheduler with age-based
fairness, group-commit response epochs, half-close handling) held **253,000** (24,330 req/s, p95 22.8 / p99 359.0 ms,
0 errors, 66 % CPU, 25 µs/req, 1,091 MB, 2026-11-29); 280,000 passed the 2-minute probe but failed the 5-minute hold
on p99 (8.93 s, 0 errors), 266,000 failed the hold on p99 1.27 s, 290,000 failed the 2-minute probe on p99 8.67 s and
300,000 on p99 9.39 s. Below the merged 290,000, so #526 isn't merged and the row stays at `656946e`. #526 at
`0ed5217` (the merged tree with `kAcceptDepth` 2048) held **220,000** (21,476 req/s, p95 16.8 / p99 155.6 ms, 0 errors,
62 % CPU, 27 µs/req, 609 MB, 2026-11-29); 230,000 failed the 2-minute probe on p99 (7.69 s, 0 errors), 240,000 on p99
1.80 s and 320,000 on 81.0 % errors (mostly connection refused). Below the merged 290,000, so #526 isn't merged and the
row stays at `656946e`. #526 at `18012a0` (idle response pool capped at 16 MiB, exact feed JSON sizing, single-post
like count by the leaf-page walk) held **244,000** (23,601 req/s, p95 19.6 / p99 193.7 ms, 0 errors, 61 % CPU,
24 µs/req, 1,377 MB, 2026-11-29); 270,000 passed the 2-minute probe but failed the 5-minute hold on p99 (8.41 s,
0 errors), 257,000 failed the hold on p99 3.27 s, 280,000 failed the 2-minute probe on p99 1.32 s and 320,000 on p99
8.84 s. Below the merged 290,000, so #526 isn't merged and the row stays at `656946e`. #526 at `7ef4ee1` (normal
checkpoints no longer hold writes, a bounded tail hold only near a WAL size limit) held **250,000** (24,091 req/s,
p95 24.0 / p99 231.7 ms, 0 errors, 66 % CPU, 25 µs/req, 1,033 MB, 2026-11-29); 260,000 failed the 2-minute probe on
p99 (2.07 s, 0 errors), 280,000 on p99 9.29 s and 320,000 on p99 10.6 s. Below the merged 290,000, so #526 isn't
merged and the row stays at `656946e`. #526 at `98622cf` (accept depth 2,048, a held-write recovery budget between
requests, opt-in `READY_FIFO` off) held **235,000** (22,801 req/s, p95 18.1 / p99 136.8 ms, 0 errors, 58 % CPU,
23 µs/req, 1,256 MB, 2026-11-29); 260,000 passed the 2-minute probe but failed the 5-minute hold on p99 (3.30 s,
0 errors), 247,000 failed the hold on p99 3.21 s, 270,000 failed the 2-minute probe on p99 2.13 s, 280,000 on p99
2.40 s and 320,000 on p99 9.29 s. Below the merged 290,000, so #526 isn't merged and the row stays at `656946e`.
#526 at `55b7c5f` (bulk checkpoint gate 4,096 frames, WAL soft cap 32 MiB, checkpoint hold 400 ms) held **266,000**
(25,502 req/s, p95 34.3 / p99 508.6 ms, 0 errors, 66 % CPU, 23 µs/req, 1,414 MB, 2026-11-29); 280,000 passed the
2-minute probe but failed the 5-minute hold on p99 (3.37 s, 0 errors), 290,000 failed the 2-minute probe on 78.7 %
errors (connection refused: the server stopped answering mid-probe), 300,000 on p99 5.71 s and 320,000 on p99 14.1 s.
Below the merged 290,000, so #526 isn't merged and the row stays at `656946e`. #526 at `8392fe2` (FIFO ready queue,
2,048 answers per pass) held **250,000** (24,138 req/s, p95 20.4 / p99 152.6 ms, 0 errors, 61 % CPU, 23 µs/req, 683 MB,
2026-11-29); 260,000 failed the 2-minute probe on p99 2.73 s, 280,000 on p99 3.87 s and 320,000 on p99 24.4 s. Below the
merged 290,000, so #526 isn't merged and the row stays at `656946e`. **The row is now #526 at `343346c`** (256 answers
per pass, a commit every pass instead of a 20 ms window, checkpoint hold 250 ms, LIFO ready queue with 8 s aging): it held
**295,000** (28,011 req/s, p95 21.1 / p99 178.9 ms, 0 errors, 74 % CPU, 24 µs/req, 1,135 MB, 2026-11-30). 310,000
passed the 2-minute probe but failed the 5-minute hold on p99 (3.68 s, 0 errors) and 320,000 failed the 2-minute probe
on p99 7.10 s. It beats the merged 290,000 (`656946e`), so #526 is merged and the row moves to `343346c`.
Follow-up #564 (`327ec3a`: lazily opened author cursors, galloping like counts, a commit and checkpoint kick at pass
start) held **230,000** (22,385 req/s, p95 11.3 / p99 82.3 ms, 0 errors, 61 % CPU, 25 µs/req, 670 MB, 2026-11-30);
240,000 failed the 2-minute probe on p99 5.12 s and 320,000 on p99 8.17 s. Below the merged 295,000, so #564 isn't
merged and the row stays at `343346c`. #564 at `f64ab22` (mostly back to `343346c`, keeping the lazy cursors and an
escape table) held **257,000** (24,701 req/s, p95 21.1 / p99 236.4 ms, 0 errors, 67 % CPU, 25 µs/req, 978 MB,
2026-11-30); 270,000 passed the 2-minute probe but failed the 5-minute hold on p99 (6.06 s, 0 errors), 280,000 failed
the 2-minute probe on p99 7.69 s and 320,000 on p99 5.94 s. Below the merged 295,000, so #564 isn't merged and the row
stays at `343346c`. #564 at `09500fc` (author cursors opened eagerly again as in `343346c`, feed text copied verbatim
when nothing needs escaping) held **253,000** (24,365 req/s, p95 18.9 / p99 182.5 ms, 0 errors, 67 % CPU, 25 µs/req,
1,277 MB, 2026-11-30); 266,000 failed the 5-minute hold on p99 1.22 s, 280,000 passed the 2-minute probe but failed the
5-minute hold on p99 4.45 s (0 errors), 290,000 failed the 2-minute probe on p99 5.07 s and 300,000 on p99 1.32 s. Below the merged 295,000,
so #564 isn't merged and the row stays at `343346c`.

ⁱ **Swift io_uring #314 is scored at `952fd62`**, which spills connections to extra rings when a ring's
direct-descriptor table nears full: 257,000 held at 76 % CPU (28 µs/req, 675 MB, 0 err); 270,000 passed the 2-minute
probe but failed the 5-minute hold on p99 (2.8 s), 280,000 failed on p99 (2.7 s). Its first run at `44dfa26` held only
67,000: `GET /feed` timed out at 23 % CPU (0.34 % err at 67k, 1.78 % at 80k), the problem the new commit targets.

ᴬ **swift-iouring-akbashev** is scored at its follow-up PR **#376** (`77d91a7`, merged 2026-11-09: checkpointer at
nice 5, bulk PASSIVE checkpoints with the database file synced before writes are held, 64 MiB
`SQLITE_FCNTL_CHUNK_SIZE`): 300,000 held at 92 % CPU, 0 errors; 310,000 failed the 2-minute probe on p99 (19.4 s,
98 % CPU) and 320,000 on p99 (7.1 s). Its open follow-up **#380** (`e520dc0`: feed off the posts table's tail, fewer
header checks) held **240,000** (23,241 req/s, p95 41.0 / p99 152.6 ms, 0 errors, 81 % CPU, 657 MB, 2026-11-10;
250,000–280,000 failed the 2-minute probe on p99), below the merged row, so it isn't merged. Its open follow-up
**#383** (`9133a4d`: release build with Swift's checks on) also held **240,000** (23,222 req/s, p95 92.8 / p99 222.7 ms,
0 errors, 86 % CPU, 748 MB, 2026-11-10; 250,000 and 260,000 failed the 2-minute probe on p99, 1.05 s / 1.03 s), below
the merged row, so it isn't merged. Its open follow-up **#419** (`292888a`: byte loops in bulk, seed-layout claims
read as words, SHA-256 rounds written out) held **260,000** (24,941 req/s, p95 105.6 / p99 412.7 ms, 0 errors, 91 %
CPU, 675 MB, 2026-11-13; 270,000 and 280,000 failed the 2-minute probe on p99, 12.3 s / 3.8 s), below the merged
row, so it isn't merged. Its #371 code (`bd715b2`: full LTO, checkpointer tuning, like counts stepped
entry by entry through `sqlite3BtreeNext`) held **270,000** (25,841 req/s, p95 87.4 / p99 216.1 ms, 89 % CPU,
2026-11-09). An earlier #371 run (`a04c2ad`) held 280,000 but wrote SQLite's private `BtCursor.ix` field (ruling 8),
so it wasn't merged; `bd715b2` dropped that write. Its merged #361 code (`e417d34`: io_uring in pure Swift over syscalls, B-tree reads through SQLite's
own `sqlite3Btree*` functions on the unmodified amalgamation, checkpointer through public APIs, lighter Swift install)
held **250,000** (24,108 req/s, p95 83.2 / p99 222.7 ms, 85 % CPU, 2026-11-09) and its #297 code (`e3d25b3`)
**210,000** (20,571 req/s, p95 22.4 / p99 149.6 ms, 75 % CPU, 2026-11-05). Its first follow-up, #349 (`250251a`,
reopened as #361), couldn't be scored: the box ran out of disk unpacking the Swift toolchain, not the entry's fault.

ᴮ **asm-btree-ninhnv** is scored at its follow-up PR **#388** (`1960322`, merged 2026-11-10: checkpoint rounds only
while the WAL is short and still gaining, 1 ms loop wait instead of 4 ms): 280,000 held at 82 % CPU, 0 errors;
290,000 failed the 2-minute probe on p99 (735 ms), 300,000 on p99 (1.78 s). Its merged #373 code held **260,000**
(24,997 req/s, p95 27.6 / p99 59.3 ms, 72 % CPU, 2026-11-10). Follow-up #390 (`8a8c4e1`, 2026-11-11: bulk-thread
checkpoint rounds and the explicit WAL sync removed, one passive checkpoint per cycle) held **230,000** at 64 % CPU
(22,374 req/s, p95 17.3 / p99 155.6 ms, 0 errors; 240k failed the 2-minute probe on p99 1.16 s). Its next head
`4853419` (2026-11-11: #388's bounded checkpoint rounds back, `journal_size_limit` 1 MB) held **260,000** at 77 % CPU
(24,995 req/s, p95 76.0 / p99 250.9 ms, 0 errors, 659 MB; 270k failed the 2-minute probe on p99 1.84 s, 280k on p99
3.17 s). Head `73c09c9` (2026-11-12: both checkpoint threads at nice 5, database file grown in 64 MiB chunks) held
**240,000** at 70 % CPU (23,221 req/s, p95 29.8 / p99 853.3 ms, 0 errors, 617 MB; 250k failed the 2-minute probe on
p99 1.25 s, 260k on p99 1.05 s, 280k on p99 1.85 s). All three are below #388's 280,000, so #390 is not merged and the
row stays at #388. PR **#400** (`2451eae`, 2026-11-13, by Pranjay-kumar: loop wait `WAIT_NS` 1 ms → 125 µs) held
**244,000** at 78 % CPU (23,626 req/s, p95 16.1 / p99 117.8 ms, 0 errors, 631 MB; 270k and 257k failed the 5-minute
hold on p99 2.11 s / 1.87 s), also below 280,000, so #400 is not merged either.

ᴱ **fsharp-uring-delneg** is scored at its follow-up PR **#437** (`da7cf01`, merged 2026-11-18: #427's `a46ab62`
plus `TCP_QUICKACK` off on its own listeners and the checkpoint thread at nice 19, `CKNICE`): 310,000 held at 83 % CPU,
0 errors, 823 MB; 320,000 failed the 2-minute probe on p99 (2.03 s). Before that it was scored at its follow-up PR
**#398** (`8921ed9`, merged 2026-11-13: the write window
`WWIN` raised from 10 to 20 ms on top of the shim VFS, `SQLITE_CONFIG_PCACHE2` wrapper and read-transaction carry-over
of its earlier heads): 300,000 held at 82 % CPU, 0 errors, 1,347 MB; 310,000 failed the 2-minute probe on p99 (4.36 s),
320,000 on p99 (3.72 s). Its previous merged follow-up **#394** (`bbc1c39`, 2026-11-11: held writes in their
own queue, drained in bulk after a hold; `CKPASS` 4000 and `HOLD` 16384, checkpoint thread at nice 19) held 290,000
at 87 % CPU, 0 errors; 300,000 failed the 2-minute probe on p99 (1.38 s), 320,000 on p99 (4.5 s). An earlier head of
#394 (`e6763f4`) held **230,000** (22,379 req/s, p95 11.5 / p99 84.0 ms, 69 % CPU). Its merged #392 code held
**280,000** (26,687 req/s, p95 39.8 / p99 742.3 ms, 86 % CPU, 2026-11-11). Its next follow-up **#398** (`389ae2a`,
2026-11-11: checkpoint passes every 16,000 frames, short holds only once a pass has caught up) held **280,000** at
82 % CPU (26,733 req/s, p95 22.8 / p99 222.7 ms, 0 errors, 1,228 MB; 290k failed the 2-minute probe on p99 8.09 s,
300k on p99 3.76 s). A newer head of #398 (`5425165`, 2026-11-12: a shim VFS that writes each commit's WAL frames in
one `pwrite`, a `SQLITE_CONFIG_PCACHE2` wrapper around pcache1's `xRekey`, `CKPASS` back to 4000) held **266,000** at
78 % CPU (25,523 req/s, p95 20.2 / p99 189.9 ms, 0 errors, 1,291 MB; the 280k 5-minute hold failed on p99 8.01 s, 290k
failed the 2-minute probe on p99 8.67 s, 300k on p99 1.09 s). The next head (`fb7a386`, 2026-11-12: the database
file's page cache is dropped only after a checkpoint pass that copied the whole WAL) held **290,000** at 83 % CPU
(27,570 req/s, p95 43.1 / p99 408.6 ms, 0 errors, 720 MB; 300k failed the 2-minute probe on p99 3.72 s, 320k on p99
3.30 s). Its latest head (`9296b9a`, 2026-11-13: a read-only pass keeps its read transaction open for the next pass
until the WAL is fully backfilled) held **276,000** at 77 % CPU (26,371 req/s, p95 29.0 / p99 291.3 ms, 0 errors,
663 MB; the 290k 5-minute hold failed on p99 4.59 s, 300k failed the 2-minute probe on p99 1.52 s, 320k on p99 8.01 s).
None of those earlier #398 heads was above #394's 290,000 (`fb7a386` tied it); `8921ed9` is, so #398 was merged there.
Its next follow-up **#427** (`229fa4a`, 2026-11-13: `HOLDMS` raised from 250 to 700 ms) held **285,000** at 80 % CPU
(27,130 req/s, p95 39.8 / p99 429.4 ms, 0 errors, 1,165 MB; the 300k 5-minute hold failed on p99 1.66 s, 310k failed
the 2-minute probe on p99 2.82 s, 320k on p99 4.15 s), below #398's 300,000, so #427 is not merged. Its newer head
(`2d786ca`, 2026-11-14: no `TCP_DEFER_ACCEPT`, `HOLDMS` back to 250 ms) held **300,000** at 81 % CPU (28,393 req/s,
p95 57.5 / p99 534.5 ms, 0 errors, 1,158 MB; 310k failed the 2-minute probe on p99 6.12 s, 320k on p99 2.15 s), which
ties #398's 300,000 and is not above it, so #427 is still not merged. Its follow-up **#437** (`0e2c166`, 2026-11-14:
a checkpoint hold may ride up to 1.5 s, `HOLDRIDE`) held **300,000** at 81 % CPU (28,373 req/s, p95 59.9 / p99
764.8 ms, 0 errors, 1,480 MB; 310k failed the 2-minute probe on p99 3.40 s, 320k on p99 2.40 s), which also ties
#398's 300,000, so #437 is not merged. Its newer head (`6a1c5fb`, 2026-11-14: `HOLDRIDE` plus no
`TCP_DEFER_ACCEPT`) held **300,000** at 81 % CPU (28,376 req/s, p95 58.7 / p99 914.8 ms, 0 errors, 1,421 MB; 310k
failed the 2-minute probe on p99 2.35 s, 320k on p99 4.36 s), again a tie, so #437 is still not merged. #437's next
head (`10ad775`, 2026-11-14: admission at the door as in #435, no accepting while the loop is behind, plus an adaptive
checkpoint hold and accept on handshake) held **290,000** at 79 % CPU (27,591 req/s, p95 38.3 / p99 271.7 ms, 0
errors, 707 MB; TCP connect p99 1,052 ms, which k6 counts outside request latency; 300k failed the 2-minute probe on
p99 2.09 s, 320k on p99 2.57 s), below #398's 300,000, so #437 is still not merged. Whether connect-time waits should
count is the same open question for Arjay as on #435. The follow-up **#427** (`af73d3d`, 2026-11-14: the same code as
`10ad775` with the admission thresholds halved, `ADMITHI` 25 ms and `ADMITLO` 5 ms) held **300,000** at 83 % CPU
(28,399 req/s, p95 57.0 / p99 633.1 ms, 0 errors, 1,301 MB; TCP connect p99 3,111 ms; 310k failed the 2-minute probe on
p99 2.20 s, 320k on p99 3.14 s), the same as #398's 300,000 and not above it, so #427 is not merged either. #437's
latest head (`d0cf229`, 2026-11-14: admission at the door removed again; the loop yields 200 µs per pass while a hold
waits on a checkpoint pass, `HOLDYIELD`) held **300,000** at 81 % CPU (28,397 req/s, p95 38.6 / p99 400.6 ms, 0
errors, 1,540 MB; 310k failed the 2-minute probe on p99 1.42 s, 320k on p99 3.76 s), once more a tie with #398's
300,000 and not above it, so #437 is still not merged. #427's latest head (`045b645`, 2026-11-14: `d0cf229` without
`HOLDYIELD`, checkpoint thread at nice 10 instead of 19, `CKNICE`) held **290,000** at 78 % CPU (27,593 req/s, p95
27.6 / p99 220.5 ms, 0 errors, 695 MB; 300k failed the 2-minute probe on p99 1.40 s, 320k on p99 3.40 s), below #398's
300,000, so #427 is still not merged. #437's newest head (`6831f93`, 2026-11-15: `d0cf229` with `HOLDYIELD` raised
from 200 to 400 µs and `HOLDYIELDAFTER` lowered from 20 to 10 ms) held **290,000** at 77 % CPU (27,577 req/s, p95
28.4 / p99 241.1 ms, 0 errors, 1,212 MB; 300k failed the 2-minute probe on p99 1.23 s, 320k on p99 5.43 s), below
#398's 300,000, so #437 is still not merged. #427's newest head (`6c4ce12`, 2026-11-15: `045b645` plus the 200 µs
`HOLDYIELD`, i.e. checkpoint thread at nice 10 and the hold yield together) held **300,000** at 80 % CPU (28,410
req/s, p95 39.4 / p99 396.6 ms, 0 errors, 1,088 MB; 310k failed the 2-minute probe on p99 2.09 s, 320k on p99 4.07 s),
a tie with #398's 300,000 and not above it, so #427 is still not merged. #427's next head (`172dd74`, 2026-11-15:
`6c4ce12` plus admission at the door as in #435, 64-connection listen queues and no accepting while the oldest waiting
request is 25 ms old) held **300,000** at 81 % CPU (28,437 req/s, p95 41.4 / p99 345.0 ms, 0 errors, 1,545 MB; TCP
connect p99 1,062 ms; 310k failed the 2-minute probe on p99 2.84 s, 320k on p99 2.65 s), again a tie with #398's
300,000 and not above it, so #427 is still not merged; admission at the door is also still the open question for
Arjay from #435. #437's next head (`abe1931`, 2026-11-15: `172dd74` with admission paused on backlog length instead,
no accepting while 512 parsed requests wait, and non-feed requests answered before feeds in a backlog) held
**290,000** at 77 % CPU (27,581 req/s, p95 28.4 / p99 238.8 ms, 0 errors, 761 MB; TCP connect p99 1,041 ms; 300k
failed the 2-minute probe on p99 2.52 s, 320k on p99 3.21 s), below #398's 300,000, so #437 is still not merged; it
also falls under the same open admission question. #427's newest head (`36bd2df`, 2026-11-16: admission at the
door removed, listen backlog back to 65,535, 256 answers per pass, oldest request first) held **290,000** at 79 % CPU
(27,519 req/s, p95 263.7 / p99 820.0 ms, 0 errors, 922 MB; 300k failed the 2-minute probe on p99 1.02 s, 320k on p99
1.93 s), below #398's 300,000, so #427 is still not merged. #437's newest head (`95e0a3e`, 2026-11-16: `36bd2df`
with 2,048 answers per pass) held **280,000** at 76 % CPU (26,684 req/s, p95 158.8 / p99 861.8 ms, 0 errors,
1,501 MB; 290k failed the 2-minute probe on p99 1.65 s, 300k on p99 1.38 s, 320k on p99 3.02 s), below #398's
300,000, so #437 is still not merged. #437's latest head (`66a0732`, 2026-11-17: the page-cache drop limited to its
own `out/` folder, per rule 11) held **290,000** at 76 % CPU (27,608 req/s, p95 24.2 / p99 201.6 ms, 0 errors, 709 MB;
300k failed the 2-minute probe on p99 2.38 s, 320k on p99 3.72 s), below #398's 300,000, so #437 is still not merged.
#427's latest head (`10ade5b`, 2026-11-17: the same rule-11 fix, page-cache drop limited to its own `out/` folder) held
**300,000** at 82 % CPU (28,402 req/s, p95 44.9 / p99 556.2 ms, 0 errors, 1,255 MB; 310k failed the 2-minute probe on
p99 3.65 s, 320k on p99 3.44 s), a tie with #398's 300,000 and not above it, so #427 is still not merged.
#437's newest head (`c0385b9`, 2026-11-17: writes no longer held for checkpoints, the WAL left to grow up to 4 GB or
half the free disk before one held pass rewinds it, the page-cache drop limited to `$SQLITE_PATH`) held **290,000** at
77 % CPU (27,577 req/s, p95 23.7 / p99 248.4 ms, 0 errors, 962 MB; 300k failed the 2-minute probe on p99 5.07 s, 320k
on p99 2.96 s), below #398's 300,000, so #437 is still not merged.
#427's newest head (`a46ab62`, 2026-11-17: `CACHE_KB` lowered from 256,000 to 64,000 plus the same checkpoint change as
#437's `c0385b9`) held **300,000** at 80 % CPU (28,379 req/s, p95 27.0 / p99 303.2 ms, 0 errors, 1,236 MB; 310k failed
the 2-minute probe on p99 3.68 s, 320k on p99 2.63 s), a tie with #398's 300,000 and not above it, so #427 is still not
merged.
#437's newest head (`1a0a677`, 2026-11-17: the checkpoint thread paces its own database writes through a shim VFS, plus
admission at the door on by default as in #435) held **300,000** at 80 % CPU (28,406 req/s, p95 32.3 / p99 377.3 ms,
0 errors, 1,369 MB; TCP connect p95 1.05 s / p99 3.11 s; 310k failed the 2-minute probe on p99 1.15 s, 320k on p99
1.06 s), a tie with #398's 300,000 and not above it, so #437 is still not merged.
#427's newest head (`bbc6546`, 2026-11-17: the checkpoint thread paces its own database writes through a shim VFS, as
#437's `1a0a677` without the admission filter) held **290,000** at 77 % CPU (27,597 req/s, p95 21.9 / p99 184.3 ms,
0 errors, 784 MB; 300k failed the 2-minute probe on p99 3.65 s, 320k on p99 4.63 s), below #398's 300,000, so #427 is
still not merged.
#437's newest head (`1c982c3`, 2026-11-17: admission at the door also closes while the loop's CPU is under 5 % idle)
failed conformance (17 checks passed, then `POST /posts` with `alg=none` and with an expired token got no response and
the suite hung until its timeout), so it wasn't load tested and #437 is still not merged.
#437's newest head (`8f726e4`, 2026-11-18: #427's `a46ab62` plus `TCP_QUICKACK` off on its own listeners) held
**300,000** at 81 % CPU (28,410 req/s, p95 30.4 / p99 381.1 ms, 0 errors, 1,429 MB; 310k failed the 2-minute probe on
p99 8.01 s, 320k on p99 2.31 s), a tie with #398's 300,000 and not above it, so #437 is still not merged.
#437's next head (`da7cf01`, 2026-11-18: `8f726e4` with the checkpoint thread at nice 19 instead of 10) held
**310,000** (29,243 req/s, p95 35.7 / p99 483.9 ms), above #398's 300,000, so #437 was merged there.
#427's newest head (`76af661`, 2026-11-18: `GET /posts/:id` reads through one of 32 B-tree cursor pairs chosen by post
id instead of one shared pair) held **285,000** at 77 % CPU (27,145 req/s, p95 22.4 / p99 191.8 ms, 0 errors, 1,083 MB;
the 300k 5-minute hold failed on p99 3.40 s, 310k failed the 2-minute probe on p99 1.20 s, 320k on p99 7.32 s), below
#437's 310,000, so #427 is not merged.
The follow-up **#516** (`b2c9bdb`, 2026-11-18: back to the `d0cf229` line, i.e. without the page moves, startup
truncate, checkpoint fdatasync and growing-WAL bound, plus `TCP_QUICKACK` off) held **270,000** at 72 % CPU (25,880
req/s, p95 20.2 / p99 138.1 ms, 0 errors, 827 MB; 280k failed the 2-minute probe on p99 2.07 s, 320k on p99 5.71 s),
below #437's 310,000, so #516 is not merged.
#427's newest head (`933290d`, 2026-11-18: `76af661` with the read transaction and schema-cookie check done once per
read transaction instead of per request) held **300,000** at 81 % CPU (28,417 req/s, p95 28.7 / p99 359.0 ms, 0 errors,
1,295 MB; 310k failed the 2-minute probe on p99 1.65 s, 320k on p99 2.79 s), below #437's 310,000, so #427 is not merged.
#516's next head (`a23d3fd`, 2026-11-18: `da7cf01` with feeds answered after other requests in a backlog, `CHEAPFIRST`)
held **280,000** at 75 % CPU (26,737 req/s, p95 23.7 / p99 134.1 ms, 0 errors, 1,403 MB; 290k failed the 2-minute probe
on p99 1.20 s, 300k on p99 6.96 s, 320k on p99 3.65 s), below #437's 310,000, so #516 is not merged. Its head moved to
`9707a46` during the run; that commit is queued.
#516's next head (`9707a46`, 2026-11-18: `da7cf01` with the old end's share of the backlog from 20 s and `TCP_QUICKACK`
set off again after a late answer) held **295,000** at 78 % CPU (28,009 req/s, p95 22.6 / p99 148.1 ms, 0 errors, 802 MB;
the 310k 5-minute hold failed on p99 2.15 s, 320k failed the 2-minute probe on p99 3.72 s), below #437's 310,000, so
#516 is not merged.
#427's newest head (`1101bd0`, 2026-11-18: `da7cf01` with `GET /posts/:id` through 32 cursor pairs, the once-per-read-
transaction check, the old end's share from 20 s and `TCP_QUICKACK` off again after a late answer) held **300,000** at
76 % CPU (28,469 req/s, p95 20.2 / p99 69.5 ms, 0 errors, 1,224 MB; 310k failed the 2-minute probe on p99 16.7 s, 320k on
p99 2.65 s), below #437's 310,000, so #427 is not merged.
#516's next head (`8add040`, 2026-11-19: `9707a46` with the growing-WAL bound raised from 4.3 to 8.6 GB) held
**300,000** at 80 % CPU (28,372 req/s, p95 31.4 / p99 742.3 ms, 0 errors, 1,529 MB; 310k failed the 2-minute probe on
p99 1.42 s, 320k on p99 3.68 s), below #437's 310,000, so #516 is not merged.
#516's next head (`36e318d`, 2026-11-19: `8add040` with the database file's kernel cache dropped once at startup,
`DROPDB`) held **290,000** at 78 % CPU (27,595 req/s, p95 21.9 / p99 186.2 ms, 0 errors, 791 MB; 300k failed the
2-minute probe on p99 2.45 s, 320k on p99 1.15 s), below #437's 310,000, so #516 is not merged.
#516's next head (`9134fa5`, 2026-11-19: `36e318d` with WAL writeback started every 8 MB of new WAL, `WALKICK_MB`)
held **310,000** at 82 % CPU (29,221 req/s, p95 32.6 / p99 513.7 ms, 0 errors, 825 MB; 320k failed the 2-minute probe
on p99 2.01 s), which ties #437's 310,000 and is not above it, so #516 is not merged.
#516's next head (`864f8b9`, 2026-11-19: `9134fa5` with the checkpoint thread in the idle scheduling class,
`SCHED_IDLE`) held **300,000** at 80 % CPU (28,445 req/s, p95 26.7 / p99 203.6 ms, 0 errors, 1,508 MB; 310k failed the
2-minute probe on p99 3.91 s, 320k on p99 3.37 s), below #437's 310,000, so #516 is not merged.
#427's newest head (`ac64f72`, 2026-11-19: `1101bd0` with the old end's share from 30 s, `DROPDB`, `WALKICK_MB` 8 and
the hold cap raised to 2,097,152) held **289,000** at 78 % CPU (27,474 req/s, p95 26.7 / p99 328.3 ms, 0 errors,
775 MB; the 304k and 320k 5-minute holds failed on p99 3.87 s and 4.32 s), below #437's 310,000, so #427 is not merged.
#427's newest head (`44ac677`, 2026-11-20: cursors remember their position and step Next/Previous for runs of posts,
the feed read backwards, likes looked up from `sqlite3BtreeLast`) held **300,000** at 79 % CPU (28,435 req/s, p95 28.4 /
p99 312.3 ms, 0 errors, 1,436 MB; 310k failed the 2-minute probe on p99 1.52 s, 320k on p99 4.41 s), below #437's
310,000, so #427 is not merged.
#516's next head (`de65c58`, 2026-11-20: #427's `44ac677` read path with the old end's share from 20 s and without
`SCHED_IDLE`) held **300,000** at 79 % CPU (28,425 req/s, p95 26.7 / p99 325.0 ms, 0 errors, 898 MB; 310k failed the
2-minute probe on p99 3.91 s, 320k on p99 1.42 s), below #437's 310,000, so #516 is not merged.
#427's newest head (`27b05d8`, 2026-11-28: back to #516's `9134fa5` code, PASSIVE checkpoint passes put off while
requests wait, `CKDEFER` 500 ms / `CKDEFERMAX` 4, the old end's share from 20 s) held **270,000** at 69 % CPU (25,886
req/s, p95 18.9 / p99 53.7 ms, 0 errors, 1,124 MB; 280k failed the 2-minute probe on p99 4.63 s, 320k on p99 3.80 s),
below #437's 310,000, so #427 is not merged.
#516's newest head (`6b0997f`, 2026-11-28: `de65c58` with PASSIVE checkpoint passes put off while requests wait,
`CKDEFER` 500 ms / `CKDEFERMAX` 4) held **257,000** at 64 % CPU (24,758 req/s, p95 17.1 / p99 42.7 ms, 0 errors,
1,195 MB; 270k failed the 5-minute hold on p99 1.63 s, 280k the 2-minute probe on p99 2.01 s, 320k on p99 3.40 s),
below #437's 310,000, so #516 is not merged.

ᴶ **saad-web-jakobsaadbye** is scored at its follow-up PR **#389** (`a46a663`, merged 2026-11-10: Saad compiler pinned
to `4e4439f`, LLVM build at `-O3`): 100,000 held at 93 % CPU, 0 errors; 105,000 passed the 2-minute probe but failed
the 5-minute hold on p99 (2.15 s), 110,000 failed the 2-minute probe on p99 (933 ms). Its merged #375 code held
**93,000** (9,114 req/s, p95 218.3 / p99 590.5 ms, 95 % CPU, 2026-11-09).

ᵒ **wat-wasmedge-delneg** is scored at its follow-up **#288** (`a5c516a`, shim VFS + checkpointer through public
SQLite APIs; merged 2026-11-04): 220,000 held at 72 % CPU (31 µs/req, 913 MB); 230,000 and 240,000 failed the 2-minute
probe on p99 (1.0 s / 2.5 s, 0 err, 73–80 % CPU), 320,000 on `connection refused`. An earlier #288 run (`df9da40`,
smaller checkpoint batches, code pages `mlock`ed) tied the then-merged row at 200,000 (19,619 req/s, p95 229 / p99
356 ms, 0 err, 68 % CPU, 2026-11-03). Its merged **#272** code (`7792fa9`, io_uring transport, no writes to SQLite
internals) held **200,000** (19,678 req/s, p95 13.1 / p99 190 ms, 63 % CPU, 2026-11-03); from 210,000 up every probe
failed on `connection refused` while CPU stayed at 53–56 %. The earlier #272 runs `c193a82` held 247,000 (79 % CPU) and
`f220565` 270,000 (88 % CPU), both with writes to SQLite internals (`nBackfill`, `PCache1.iMaxKey`). Its **#259** code (`48942ac`,
epoll) held **60,000** (5,905 req/s, p95 3.1 / p99 204 ms, 0 err, 23 % CPU, 2026-11-01) and was not CPU-bound: from
63,000 up its probes failed on EOFs (1.5 % at 63k to 2.7 % at 80k) at 43–55 % CPU, because it closes sockets idle for
1.5 s or more once it holds over 60,000 (README) and requests landed on those closed keep-alive sockets.

c-epoll-patrickryankenneth is scored at its follow-up PR **#289** (`8b39451`, merged; SQLite B-tree reads, WAL
checkpoints in a helper process): 250,000 passed the 2-minute probe but failed the 5-minute hold on p99 (1.25 s, 0 err).
Its merged #246 code (`f9cf266`) held 200,000 and its earlier #289 run (`faf709c`) 175,000.

ᵇ **c-iouring-public** is scored at its merged #158 code (`68bb947`). Its follow-up **#252** (`2535aa5`, reads through
cursed-sqlite-turbo on stock SQLite; held, not merged: it scored below the merged row, and its own bytecode executor is
an open rule 2 / ruling 8 question for Arjay) held **270,000** (25,856 req/s, p95 40.2 / p99 332 ms, 0 err, 75 % CPU,
26 µs/req, 876 MB, 2026-11-04): 280,000 failed on p99 (8.2 s, 0 err, 82 % CPU) and 320,000 on `connection refused`.

ᵛ **ruby-uring-cicloid** is scored at its merged #197 code (`b5ab6fb`). Its follow-up **#301** (`1d34d47`, `URING_RINGS`
2 → 4; held, not merged: it scored below the merged row) held **120,000** (11,712 req/s, p95 272 / p99 627 ms, 0 err,
90 % CPU, 71 µs/req, 672 MB, 2026-11-04): 125,000 and 130,000 failed on p99 (1.2 s / 2.8 s, 0 err, 90–91 % CPU), 140,000
on p99 (4.0 s) and 160,000 on timeouts (1.6 % err).

ᵁ **c-uring-willwang** is scored at its merged #403 code (`0142ba2`). Its follow-up **#409** (`3bee708`, an optional
AF_XDP + lwIP transport behind `start.sh --bypass`, which the rig doesn't use, so the benchmarked binary is #403's code;
the PR was closed by its author during the run, so it can't be merged) held **270,000** (25,882 req/s, p95 31.4 / p99
266.4 ms, 0 err, 80 % CPU, 28 µs/req, 1,467 MB, 2026-11-12): 280,000 failed the 2-minute probe on p99 (1.08 s at 82 %
CPU, 0 errors) and 320,000 on p95/p99 (1.30 / 2.31 s at 93 % CPU). Its follow-up **#428** (`9970034`, a public
`SQLITE_CONFIG_PCACHE2` wrapper + batched registration; not merged, below the row) held **257,000** (24,756 req/s, p95
27.3 / p99 177.1 ms, 0 err, 76 % CPU, 28 µs/req, 815 MB, 2026-11-13), 42/42 tests: 270,000 failed the 5-minute hold on
p99 (2.45 s at 80 % CPU) and 280,000 the 2-minute probe (p99 1.55 s at 81 %).

ᵀ **typescript-tinyjs-animuni-express** is scored at its merged follow-up **#410** (`048312f`, a native `Bun.serve`
transport feeding TinyJS's handler, rebased on `main`), 42/42 tests: 75,000 failed the 5-minute hold on timeouts (1.59 %
err) and 78,000 the 2-minute probe (1.36 %). Its first version, #382 (`e6a08ba`), held 43,000 (4,219 req/s, p95 138.1 /
p99 584.6 ms, 0 err, 86 % CPU, 2026-11-11); #410's earlier head `3b3c64f` also held 71,000 (2026-11-12). The open
follow-up **#467** (`65b50f0`, closes idle keep-alive connections after 3 s; held, not merged) scored **0**
(2026-11-15), 42/42 tests: every 2-minute probe from 20,000 down to 500 users failed on about 7 % errors (EOF on
`POST` requests sent on a connection the server had just closed; `GET`s had no failures) at 3–37 % CPU. Its next head
`12fa452` (120 s keep-alive again; sends `Connection: close` while its open-fd count is ≥ 75 % of its own limit) held
**58,000** (5,698 req/s, p95 82.3 / p99 121.4 ms, 0 err, 80 % CPU, 131 µs/req, 226 MB, 2026-11-16), 42/42 tests:
60,000 failed the 2-minute probe on p99 (1.75 s at 89 % CPU). Below #410's 71,000, so the row stays (not merged).

ᶫ **c-iouring-Londopy #438** (`04f764d`, new entry; held, not merged: its B-tree *writes* are an open question for
Arjay, see the rule flags below) held **270,000** (25,837 req/s, p95 173.6 / p99 392.7 ms, 0 err, 82 % CPU, 29 µs/req,
863 MB, 2026-11-15), 42/42 tests. 280,000 and 320,000 failed the 2-minute probe on latency (p99 788 ms / 8.5 s, 0
errors). Its first head `0aa265c` also held 270,000 (25,755 req/s, p95 222.7 / p99 980.8 ms, 0 err, 83 % CPU, 1,105 MB,
2026-11-14); there 280,000 and 320,000 failed on `connection refused`, which `04f764d` fixes.
**nexium-iouring-Londopy #465** (`4c525a4`, new entry by the same author: a port of #438 to their own language,
Nexium, whose compiler `build.sh` bootstraps from source; held, not merged, for the same B-tree-writes question) held
**230,000** (22,308 req/s, p95 263.7 / p99 584.6 ms, 0 err, 72 % CPU, 30 µs/req, 668 MB, 2026-11-16), 42/42 tests.
240,000 and 320,000 failed the 2-minute probe on latency (p99 1.31 s / 12.3 s, 0 errors). Its earlier head `c0d988b`
(with the loop's wait-for-checkpoint, removed in `4c525a4`) held 210,000 (20,574 req/s, p95 76.8 / p99 205.7 ms,
65 % CPU, 504 MB).

ᴵ **luajit-iouring-asxpi** stays on its merged #436 row. Its follow-up **#453** (`5124d8f`, reads answered first,
writes committed at most every 10 ms, kept read transactions, a public `SQLITE_CONFIG_PCACHE2` wrapper; not merged: it
scored below the merged row) held **230,000** (22,288 req/s, p95 76.8 / p99 207.7 ms, 0 err, 69 % CPU, 29 µs/req,
1,078 MB, 2026-11-15), 42/42 tests: 240,000 failed the 2-minute probe on p99 (1.07 s at 72 % CPU, 0 errors) and 320,000
on p95/p99 (4.45 / 26.4 s, 0.34 % timeouts, 92 % CPU).

ⱽ **lua-neovim-unorig-username** stays on its merged #443 row. Its follow-up **#463** (`4dbd5cf`, constant-time JWT
signature compare, reads on a second SQLite connection, its own copy of Ubuntu's `libsqlite3.so.0`; not merged: it
scored below the merged row) held **100,000** (9,826 req/s, p95 54.2 / p99 122.6 ms, 0 err, 88 % CPU, 83 µs/req,
489 MB, 2026-11-15), 42/42 tests. CPU-bound: 105,000 and 110,000 failed the 2-minute probe on p95/p99 (1.66 / 4.32 s
and 1.80 / 3.05 s at 93 % CPU, 0 errors).

ᶰ **julia-iouring-amanica** is scored at its newer PR **#609** at commit **`a8c89ca`** (WAL checkpoint holds through
`sqlite3_wal_checkpoint_v2` on its own niced thread, SQLite's built-in `unix-excl` VFS; credits #264/#606; merged
2026-12-13, above #518's 257,000 row): **260,000** (25,014 req/s, p95 20.2 / p99 35.0 ms, 0 err, 75 % CPU, 27 µs/req,
825 MB, 2026-12-13), 42/42 tests: 270,000 failed the 2-minute probe on p95/p99 (303 ms / 1.20 s at 78 % CPU, 0 errors),
280,000 with 49 % connection refused and 320,000 with 74 % connection refused.
Its merged #518 code (`1040330`, writes wait while the last write commit is under 20 ms old so they share one commit)
held **257,000** (24,728 req/s, p95 83.2 / p99 341.6 ms, 0 err, 81 % CPU, 30 µs/req, 1,064 MB, 2026-12-04): 270,000
failed the 5-minute hold on p95/p99 (608 ms / 1.70 s at 88 % CPU, 0 errors). Its merged #472 code (`5d66db3`) held **220,000**
(21,436 req/s, p95 95.6 / p99 811.9 ms, 91 % CPU, 2026-11-16). Earlier #518 runs (none merged, all below 220,000):
`a19d62f` (AOT `juliac` build on the box, one read transaction per pass) held **210,000** (20,575 req/s, p95 35.0 /
p99 189.9 ms, 0 err, 87 % CPU, 39 µs/req, 658 MB, 2026-11-19), 42/42 tests: 220,000 failed the 2-minute probe on p95/p99
(788 ms / 1.80 s at 89 % CPU, 0 errors), 240,000 on p95/p99 (1.01 / 2.24 s at 94 % CPU) and 320,000 with 69 % connection
refused. Re-run at `e4b4d12` (`PRAGMA mmap_size=0`; not merged: it scored below the merged row): **219,000** (21,381
req/s, p95 29.5 / p99 180.7 ms, 0 err, 86 % CPU, 37 µs/req, 1,065 MB, 2026-11-20), 42/42 tests: 230,000 failed the
5-minute hold on p99 (1.58 s at 90 % CPU, 0 errors) and 240,000 the 2-minute probe on p95/p99 (596 ms / 1.53 s at 92 % CPU).
Re-run at `b51ffb3` (profile-guided SQLite build recorded by `build.sh` on a scratch database; not merged: it scored below
the merged row): **199,000** (19,560 req/s, p95 17.1 / p99 590.5 ms, 0 err, 78 % CPU, 37 µs/req, 659 MB, 2026-11-28), 42/42
tests: 209,000 and 220,000 failed the 5-minute hold on p95/p99 (633 ms / 1.34 s at 83 % CPU; 261 ms / 1.15 s at 85 % CPU,
0 errors) and 230,000 the 2-minute probe (p95/p99 3.24 / 8.33 s at 91 % CPU).
Re-run at `70e14b0` (each pass waits for up to 64 completions or 1 ms, SWAR JSON escaping; not merged: it scored below the
merged row): **208,000** (20,390 req/s, p95 11.4 / p99 58.1 ms, 0 err, 71 % CPU, 32 µs/req, 651 MB, 2026-12-03), 42/42
tests: 230,000 and 219,000 failed the 5-minute hold on p99 (1.95 s at 79 % CPU; 3.40 s at 77 % CPU, 0 errors) and 240,000
the 2-minute probe on p95/p99 (567 ms / 1.23 s at 80 % CPU).
An earlier #609 run at `40d727f` (five io_uring rings opened at startup, optional skip of idle rings; not merged: it
scored below the merged row) held **230,000** (22,364 req/s, p95 24.9 / p99 160.4 ms, 0 err, 73 % CPU, 30 µs/req, 707 MB,
2026-12-12), 42/42 tests: 240,000 failed the 2-minute probe on p95/p99 (672 ms / 2.26 s at 77 % CPU, 0 errors) and
320,000 with 70 % connection refused.
Its follow-up **#618** (`4b3e950`, optional "jr-wal" VFS that coalesces a commit's WAL frame writes, off by default; not
merged: it scored below the merged row) held **230,000** (22,367 req/s, p95 21.7 / p99 71.6 ms, 0 err, 73 % CPU, 30 µs/req,
742 MB, 2026-12-16), 42/42 tests: 240,000 failed the 2-minute probe on p95/p99 (338 ms / 1.00 s at 82 % CPU, 0 errors) and
320,000 with 81 % errors (mostly connection refused).

ᵉ **go-iouring-DblD** stays on its merged #498 row. Its follow-up **#523** (`a0a8a72`, profile-guided build recorded by
`build.sh` on a scratch database, a look ahead at connections, faster JSON writers; not merged: it scored below the merged
row) held **266,000** (25,524 req/s, p95 21.1 / p99 191.8 ms, 0 err, 72 % CPU, 26 µs/req, 1,348 MB, 2026-11-19), 42/42
tests: the 280,000 5-minute hold failed on p99 (1.07 s at 77 % CPU, 0 errors) after passing the 2-minute probe; 290,000,
300,000 and 320,000 failed the 2-minute probe on p99 (1.02 / 1.40 / 3.83 s, 0 errors). Re-run at its newer head
`a3c80ab` (adds the program's own code on a 2 MB page) it held **280,000** (26,714 req/s, p95 25.4 / p99 811.9 ms, 0 err,
76 % CPU, 26 µs/req, 740 MB, 2026-11-20), 42/42 tests, equal to the merged row, so not merged; 290,000 failed the
2-minute probe on p99 (1.12 s, 0 errors). Re-run at its newer head `71c43da` (a WAL write-batching VFS shim, 32 MB page
cache, cheaper io_uring polling) it held **244,000** (23,600 req/s, p95 18.0 / p99 178.9 ms, 0 err, 63 % CPU, 24 µs/req,
680 MB, 2026-11-28), 42/42 tests, below the merged row, so not merged: the 270,000 and 257,000 5-minute holds failed on
p99 (6.96 / 3.54 s, 0 errors) and 280,000 failed the 2-minute probe (p99 2.40 s).

ᶴ **brainfuck-iouring-harshitkhandelwal208** stays on its merged #493 row. Its follow-up **#535** (`398c007`, growable
response buffers, JSON escaping, replies held until the batch commits, profile-guided build recorded by `build.sh` on a
scratch database; not merged: it scored below the merged row) held **150,000** (14,724 req/s, p95 98.5 / p99 160.4 ms,
0 err, 76 % CPU, 48 µs/req, 616 MB, 2026-11-20), 42/42 tests: 155,000 failed the 2-minute probe on p95/p99 (413 ms /
4.15 s at 77 % CPU, 0 errors) and 160,000 on p95/p99 (1.05 / 3.61 s at 80 % CPU).

ᶭ **rust-axum-sham-404** stays on its merged #524 row. Its follow-up **#536** (`6407a0f`, `Connection: close` once the
open-connection count nears the fd limit; not merged: it scored below the merged row) held **65,000** (6,371 req/s,
p95 182.5 / p99 469.7 ms, 0 err, 92 % CPU, 134 µs/req, 1,084 MB, 2026-11-20), 42/42 tests. CPU-bound before the fd
limit: 68,000 and 70,000 failed the 2-minute probe on p95/p99 (370 ms / 1.45 s at 94 % CPU and 456 ms / 1.93 s at
96 % CPU, 0 errors), 80,000 on p95/p99 (4.87 / 5.76 s at 98 % CPU).

ᶾ **zig-iouring-unorig-username** stays on its merged #190 row. Its follow-up **#545** (`3b4ac89`, a Zig port of the
same author's c-iouring-unorig-username design: SQLite B-tree reads, group commit, checkpoint worker; not merged: it
scored below the merged row) held **220,000** (21,480 req/s, p95 14.6 / p99 81.5 ms, 0 err, 63 % CPU, 27 µs/req,
1,155 MB, 2026-11-28), 42/42 tests: 230,000 failed the 2-minute probe on p95/p99 (108 ms / 2.65 s at 72 % CPU, 0
errors) and 240,000 on p99 (2.09 s at 71 % CPU).

ᶽ **asm-iouring-unorig-username** stays on its merged #206 row. Its follow-up **#546** (`db3a2d9`, a fix for a slot
leaked on every close plus a port of the same author's c-iouring-unorig-username design: SQLite B-tree reads, group
commit, checkpoint thread; not merged: it scored below the merged row) held **240,000** (23,212 req/s, p95 33.6 / p99
189.9 ms, 0 err, 72 % CPU, 28 µs/req, 624 MB, 2026-11-28), 42/42 tests: 250,000 failed the 2-minute probe on p99
(1.43 s at 77 % CPU, 0 errors) and 260,000 on p95/p99 (2.40 / 8.41 s at 87 % CPU).

ᶹ **goose-iouring-anthknee** stays on its merged #473 row. Its follow-up **#552** (`179b060`, shim VFS buffering page
writes during FULL checkpoints, batched author lookups and a second likes-index cursor to skip empty like scans; not
merged: it scored below the merged row) held **250,000** (24,111 req/s, p95 37.5 / p99 596.4 ms, 0 err, 70 % CPU,
26 µs/req, 1,132 MB, 2026-11-28), 42/42 tests: 260,000 failed the 2-minute probe on p95/p99 (144 ms / 2.40 s at 72 %
CPU, 0 errors) and 280,000 on p99 (2.31 s at 83 % CPU). Its next head `1ad04ea` (passive checkpoints with a RESTART
at 65,536 frames, VFS write grouping removed, bounded write batches) held **210,000** (20,589 req/s, p95 13.7 / p99
41.4 ms, 0 err, 56 % CPU, 25 µs/req, 696 MB, 2026-11-28), 42/42 tests: 220,000 failed the 2-minute probe on p99
(3.83 s at 64 % CPU, 0 errors) and 240,000 on p99 (1.95 s at 65 % CPU). Also not merged.

ᵚ **kotlin-trikeshed-jnorthrup** stays on its merged #298 row. Its follow-up **#554** (`1c3383b`, mmap off, a 48 MiB
page cache, a larger WAL checkpoint gate, a lower-priority checkpoint thread and `mlock` of its own code pages; not
merged: it scored below the merged row) held **155,000** (15,257 req/s, p95 33.3 / p99 67.5 ms, 0 err, 49 % CPU,
30 µs/req, 729 MB, 2026-11-28), 42/42 tests: 160,000 failed the 2-minute probe on p99 (2.99 s at 55 % CPU, 0 errors).
Its second follow-up **#556** (`5d3b404`, build-time GCC PGO of feedbt.c/SQLite trained on a scratch database; not
merged: it scored below the merged row) held **195,000** (19,179 req/s, p95 53.7 / p99 151.1 ms, 0 err, 62 % CPU,
30 µs/req, 1,023 MB, 2026-11-28), 42/42 tests: 200,000 failed the 2-minute probe on p95/p99 (1.38 / 4.07 s at 72 %
CPU, 0 errors) and 240,000 on connection refusals. #554 re-run at **`b50b1db`** (checkpoint thread at nice 1 instead
of 10; not merged: it scored below the merged row) held **195,000** (19,178 req/s, p95 55.3 / p99 139.5 ms, 0 err,
63 % CPU, 31 µs/req, 801 MB, 2026-12-03), 42/42 tests: 200,000 failed the 2-minute probe on p95/p99 (567 ms / 1.53 s
at 69 % CPU, 0 errors) and 240,000 on connection refusals. #554 re-run at **`e9308a7`** (the checkpoint thread repeats
its passive checkpoint while it makes progress; not merged: it tied the merged row) held **210,000** (20,561 req/s, p95
52.6 / p99 584.6 ms, 0 err, 65 % CPU, 29 µs/req, 643 MB, 2026-12-04), 42/42 tests: 220,000 failed the 2-minute probe
on p95/p99 (991 ms / 2.60 s at 70 % CPU, 0 errors) and 320,000 on connection refusals. #554 re-run at **`dddd6af`**
(per-wake body memo removed, in-place request parsing, page cache sized at run time; not merged: it scored below the
merged row) held **189,000** (18,559 req/s, p95 130.1 / p99 408.6 ms, 0 err, 63 % CPU, 32 µs/req, 1,030 MB,
2026-12-04), 42/42 tests: 230,000 failed the 2-minute probe on p95/p99 (971 ms / 1.93 s at 74 % CPU, 0 errors), and
the 5-minute holds at 220,000, 209,000 and 199,000 failed on p95/p99. #554 re-run at **`3a71f0e`** (WAL gate 65536, a
PCACHE2 wrapper over the default page cache that skips no-op truncate scans, mmap off and a 48 MiB cache; not merged:
it scored below the merged row) held **147,000** (14,351 req/s, p95 318.6 / p99 720.5 ms, 0 err, 51 % CPU, 33 µs/req,
427 MB, 2026-12-04), 42/42 tests: 160,000 failed the 2-minute probe on p95/p99 (962 ms / 11.9 s at 56 % CPU, 0
errors), and the 5-minute hold at 155,000 failed on p99 (1.46 s).

ᶥ **elixir-gentcp-auryn31** stays on its merged #555 row. Its follow-up **#563** (`6cf4442`, idle connections
hibernated between requests, 2 KiB receive buffers, `wal_autocheckpoint=10000`; not merged: it scored below the merged
row) held **39,000** (3,803 req/s, p95 469.7 / p99 678.7 ms, 0 err, 94 % CPU, 230 µs/req, 470 MB, 2026-11-30), 42/42
tests: 40,000 failed the 2-minute probe on p95/p99 (1.21 / 4.15 s at 94 % CPU, 0.018 % connection resets).

ᶧ **rust-iouring-WyattAu: the row is now #601 at `2ac2da7`** (direct-descriptor mode off by default: plain ring with
multishot accept, PGO profile recorded on the box in `build.sh`, 2026-12-14): it held **145,000** (14,104 req/s, p95
309.2 / p99 550.7 ms, 0 err, 87 % CPU, 57 µs/req, 208 MB), 42/42 tests; 160,000 and 150,000 failed the 2-minute probe
on p95/p99. It beats the merged #576 (`c304744`, 143,000), so #601 is merged at `2ac2da7`. Before that, the row was
#576 at `c304744` (per-call row arena on the read path, 2026-12-09): it held **143,000** (13,827 req/s, p95 325.0 /
p99 639.4 ms, 0 err, 85 % CPU, 57 µs/req, 151 MB), 42/42 tests; 160,000 and 155,000 failed the 2-minute probe on
p95/p99, and 150,000 passed it but failed the 5-minute hold on p99 (1.04 s). It beat the merged #570 (`6e658da`,
115,000), so #576 was merged at `c304744`. Its follow-up **#601** (`84fdd63`,
`TCP_NODELAY` on accepted sockets; not merged: it scored below the merged row) held **130,000** (12,698 req/s, p95
231.7 / p99 366.2 ms, 0 err, 81 % CPU, 59 µs/req, 159 MB, 2026-12-09), 42/42 tests; 135,000 failed the 2-minute probe
on p95/p99 (584.6 ms / 2.0 s, 0.015 % timeouts), 140,000 on p95/p99 and 160,000 on p95/p99 and errors. #601 at
`f361928` (4 `SO_REUSEPORT` listeners, 2026-12-10; not merged: below the merged row) held **120,000** (11,722 req/s,
p95 218.3 / p99 545.3 ms, 0 err, 81 % CPU, 64 µs/req, 150 MB), 42/42 tests; 125,000 and 130,000 failed the 2-minute
probe on p99 (~1.0 s), 140,000 on p95/p99 and 160,000 on p95/p99 and errors. #601 at `5dee23b` (whole DB resident,
adaptive `cache_size`, 2026-12-10; not merged: below the merged row) held **125,000** (12,160 req/s, p95 384.9 / p99
735.0 ms, 0 err, 82 % CPU, 63 µs/req, 164 MB), 42/42 tests; 130,000 failed the 2-minute probe on p99 (1.23 s), 140,000
on p95/p99 and 160,000 on p95/p99 and errors. #601 at `207dc7a` (direct descriptors, ring-setup ladder, uring-kit
0.1.7, 2026-12-10; not merged: below the merged row) held **63,000** (6,180 req/s, p95 44.4 / p99 139.5 ms, 0 err,
29 % CPU, 44 µs/req, 433 MB), 42/42 tests; 65,000, 70,000 and 80,000 failed the 2-minute probe on errors (1.1 %,
11.1 % and 26.2 % EOF / connection resets, all on `GET /feed`, at 32–56 % CPU). #601 at `dd1b7bc` (no idle sweep in
direct-descriptor mode, own `RLIMIT_NOFILE` raised to the hard limit, 2026-12-10; not merged: below the merged row) held
**63,000** again (6,188 req/s, p95 46.2 / p99 186.2 ms, 0 err, 26 % CPU, 39 µs/req, 433 MB), 42/42 tests; 65,000,
70,000 and 80,000 again failed the 2-minute probe on errors (1.1 %, 11.2 % and 26.3 % EOF / connection resets, all on
`GET /feed`, at 29–54 % CPU). #601 at `6c4afc4` (multishot accept, recv-buffer pool, keep-alive only with a ≥100k-slot
direct-file table, uring-kit 0.1.8, 2026-12-11; not merged: below the merged row) held **122,000** (11,938 req/s, p95
175.4 / p99 455.9 ms, 0 err, 76 % CPU, 59 µs/req, 211 MB), 42/42 tests; 140,000 and 160,000 failed the 2-minute probe
on p95/p99, 135,000 passed it but failed the 5-minute hold on p95/p99 (2.90 / 4.50 s), and 128,000 failed the 5-minute
hold on errors (81.8 %, connection refused). #601 at `fa5361b` (direct-file tables under 100k slots fall back to a
plain ring, 2026-12-11; not merged: below the merged row) held **133,000** (12,978 req/s, p95 318.6 / p99 861.8 ms,
0 err, 80 % CPU, 57 µs/req, 178 MB), 42/42 tests; 150,000, 145,000 and 160,000 failed the 2-minute probe (p95/p99;
160,000 also 0.08 % timeouts), and 140,000 passed it but failed the 5-minute hold on p99 (1.18 s). #601 at `d522fa3`
(`/feed` assembled in SQL with `json_group_array` first, 2026-12-11; not merged: below the merged row) held **6,000**
(578 req/s, p95 392.7 / p99 639.4 ms, 0 err, 89 % CPU, 1,431 µs/req, 80 MB), 42/42 tests; 6,500, 7,500, 10,000 and
20,000 failed the 2-minute probe on p95/p99 at 92–100 % CPU. #601 at `cd1a516` (B-tree shim `/feed` first again, SQL
feed second, 2026-12-11; not merged: below the merged row) held **135,000** (13,194 req/s, p95 231.7 / p99 678.7 ms,
0 err, 81 % CPU, 57 µs/req, 175 MB), 42/42 tests; 140,000 and 160,000 failed the 2-minute probe on p95/p99 (160,000
also 0.005 % EOF). #601 at `db6bf68` (PGO profile recorded on the box in `build.sh`, 2026-12-12; not merged: below
the merged row, and the head moved to `9885b0a` during the run, which is queued) held **126,000** (12,330 req/s, p95
146.6 / p99 488.8 ms, 0 err, 77 % CPU, 58 µs/req, 177 MB), 42/42 tests; 160,000, 150,000 and 145,000 failed the
2-minute probe on p95/p99 (160,000 also 0.02 % timeouts), and 140,000 and 133,000 passed it but failed the 5-minute
hold on p95/p99. #601 at `9885b0a` (PGO training fixes in `build.sh`, profile recorded on the box, 2026-12-12; not
merged: below the merged row) held **130,000** (12,704 req/s, p95 246.0 / p99 764.8 ms, 0 err, 79 % CPU, 58 µs/req,
176 MB), 42/42 tests; 160,000, 140,000 and 135,000 failed the 2-minute probe on p95/p99 (160,000 also 3 EOF). #601 at
`0e58903` (per-listener fixed slots, uring-kit 0.1.12, 2026-12-13; not merged: below the merged row) **confirmed no
level**, 42/42 tests: the 2-minute probe passed at 20,000, 30,000 and 31,000 (2,418 req/s, p95 31.1 / p99 59.9 ms), but
the box hard-reset about 3 minutes into every 5-minute hold from 31,000 down to 25,000 (61–71 % connection refused;
app memory climbing to ~640 MB). Before
that, #576 at `35ac7b4` (queued
`POST /posts` own their bytes instead of pointing into the per-pass scratch arena, env flags read once at startup,
2026-12-07) held **125,000** (12,160 req/s, p95 421.0 / p99 692.4 ms, 0 err, 77 % CPU, 59 µs/req, 153 MB), 42/42
tests; 130,000, 140,000 and 160,000 failed the 2-minute probe on p95 (524 ms at 130,000). It beat the merged #570, but
the merge was blocked by merge conflicts with `main`. Re-run at #576's new head `37a843b` (a merge of `main`;
the folder is byte-identical to `35ac7b4`, 2026-12-07): **115,000** (11,229 req/s, p95 312.3 / p99 645.8 ms, 0 err,
72 % CPU, 60 µs/req, 150 MB), 42/42 tests; 120,000 and 160,000 failed the 2-minute probe on p95. That ties the merged
#570 rather than beating it, so per the follow-up rule #576 is not merged at `37a843b`. Before that, #570 at `6e658da` (idle-connection timeout cut from 3 s to 500 ms,
2026-12-05) held **115,000** (11,284 req/s, p95 56.4 / p99 315.5 ms, 0.99 % err, all HTTP 500s on
`POST /posts/:id/like` and `POST /posts` (about 1 in 7 writes), 73 % CPU, 60 µs/req, 145 MB), 42/42 tests; 120,000
failed the 2-minute probe on p95 (201.6 ms) and errors (1.01 %), 160,000 on p95 and errors. It beats the merged #569
(`3b801a1`, 65,000), so #570 is merged at `6e658da`. Its follow-up **#576** (`cb0ce78`, fd-wall safety net,
idle-scan fix, amalgamation `-O3`; not merged: it scored below the merged row) held **114,000** (11,182 req/s, p95
67.5 / p99 331.6 ms, 0.99 % err, all HTTP 500s on writes, 74 % CPU, 62 µs/req, 133 MB, 2026-12-06), 42/42 tests;
120,000 passed the 2-minute probe but failed the 5-minute hold on errors (1.06 %), and 125,000–160,000 failed the
2-minute probe on p95 and errors. Re-run at #576's new head `6e8ff3c` (`BEGIN IMMEDIATE`, COMMIT retry, busy stats;
2026-12-06): **109,000** (10,649 req/s, p95 303.2 / p99 474.4 ms, 0.106 % err, all HTTP 500s on `POST /posts` (about 1
in 9 creates), 73 % CPU, 64 µs/req, 147 MB), 42/42 tests; 115,000 passed the 2-minute probe but failed the 5-minute
hold on p95 (508.6 ms), 120,000 and 160,000 failed the 2-minute probe on p95. Still below the merged row, so not
merged. Before that, #570 at `ccc6e3d` (`Connection: close` on every
response, 2026-12-05) held **103,000** (10,118 req/s, p95 40.2 / p99 140.9 ms, 0.88 % err, all HTTP 500s on `POST /posts/:id/like` and
`POST /posts` (about 1 in 9 writes), 65 % CPU, 60 µs/req, 135 MB), 42/42 tests; 108,000, 114,000 and 120,000 failed the
5-minute hold on errors (1.00–1.04 % HTTP 500s) and 125,000–160,000 the 2-minute probe on p95 and errors. It beats the
merged #569 (`3b801a1`, 65,000), but the head moved during the run (to `6e658da`), so `ccc6e3d` wasn't merged. Earlier history: rust-iouring-WyattAu stayed on its merged #569 row. Its follow-up **#570** (`0532183`, SWAR JSON escaping,
uninitialised scratch buffers, 2-digit itoa; not merged: it tied the merged row) held **65,000** (6,398 req/s, p95 3.2 /
p99 7.2 ms, 0 err, 100 % CPU, 145 µs/req, 1,453 MB, 2026-12-03), 42/42 tests: 68,000 failed the 2-minute probe with
6.3 % connection resets and 70,000 with 7.5 % (both at 100 % CPU). Re-run at #570's new head `852cf15` (2026-12-03):
**65,000** again (6,399 req/s, p95 2.7 / p99 6.4 ms, 0.001 % err, 100 % CPU, 145 µs/req, 1,454 MB), 42/42 tests; 68,000
failed with 6.3 % connection resets and 70,000 with 7.5 %, so it still ties the merged row and isn't merged. Re-run at
`1b6ea51` (idle-scan throttle, 2026-12-03): **65,000** again (6,400 req/s, p95 1.3 / p99 3.5 ms, 0 err, 57 % CPU,
83 µs/req, 1,433 MB), 42/42 tests; 68,000 failed with 6.3 % connection resets and 70,000 with 10.1 % (CPU well below
100 %), so it ties again and isn't merged. Re-run at `36ba5f5` (cached write statements, cache/mmap pragmas,
`wal_autocheckpoint` 4000, 2026-12-03): **60,000** (5,898 req/s, p95 14.9 / p99 62.3 ms, 0 err, 38 % CPU, 60 µs/req,
1,401 MB), 42/42 tests; 63,000 and 65,000 failed the 2-minute probe on p99 (1.09 / 1.42 s) and 70,000 with 3.9 %
connection resets, so it scores below the merged row and isn't merged. Re-run at `23b5654` (fd in the io_uring token,
24-bit generations, uring-kit 0.1.4, 2026-12-03): **60,000** (5,899 req/s, p95 14.4 / p99 70.2 ms, 0 err, 36 % CPU,
57 µs/req, 1,401 MB), 42/42 tests; 63,000 and 65,000 failed the 2-minute probe on p99 (1.28 / 2.01 s, `GET /feed`
stalls) and 70,000 with 3.6 % connection resets, so it's below the merged row and isn't merged. Re-run at `2eeac93`
(`wal_autocheckpoint` 1000, 2026-12-03): **60,000** (5,900 req/s, p95 14.3 / p99 59.3 ms, 0 err, 36 % CPU, 57 µs/req,
1,410 MB), 42/42 tests; 63,000 and 65,000 failed the 2-minute probe on p99 (1.30 / 2.35 s, `GET /feed` stalls) and
70,000 with 4.4 % connection resets, so it's below the merged row and isn't merged. Re-run at `c8e2b8d` (writer mmap
off, body-buffer free-list, 2026-12-04): **60,000** (5,877 req/s, p95 16.8 / p99 222.7 ms, 0.001 % err, 40 % CPU,
63 µs/req, 1,445 MB), 42/42 tests; 63,000 and 65,000 failed the 2-minute probe on p99 (1.91 / 4.07 s, `GET /feed`
stalls) and 70,000 with 3.4 % connection resets, so it's below the merged row and isn't merged. Re-run at `bdd569f`
(`wal_autocheckpoint` 0, 2026-12-04): **65,000** (6,399 req/s, p95 1.3 / p99 3.5 ms, 0 err, 57 % CPU, 83 µs/req,
1,494 MB), 42/42 tests; 68,000 failed the 2-minute probe with 6.3 % connection resets and 70,000 with 10.2 %, so it
ties the merged row and isn't merged. Re-run at `306f4f0` (reader-free `wal_checkpoint(TRUNCATE)` window, 16 MB WAL
gate, 2026-12-04): **65,000** (6,392 req/s, p95 100.5 / p99 207.7 ms, 0.041 % err (949 HTTP 500s on `POST /posts`),
56 % CPU, 81 µs/req, 405 MB), 42/42 tests; 68,000 failed the 2-minute probe with 6.4 % connection resets and 70,000
with 10.1 %, so it ties the merged row and isn't merged. The head moved to `9d54994` during this run; that commit is
queued. Re-run at `9d54994` (checkpoint thread v3, `wal_checkpoint(TRUNCATE)` every 2 s, 2026-12-04): **65,000**
(6,395 req/s, p95 63.6 / p99 158.8 ms, 0.086 % err (1,985 HTTP 500s on `POST /posts/:id/like` and `POST /posts`),
57 % CPU, 83 µs/req, 411 MB), 42/42 tests; 68,000 failed the 2-minute probe with 6.4 % connection resets and 70,000
with 10.2 %, so it ties the merged row again and isn't merged. Re-run at `71a547a` (checkpoint sidecar reading
`$SQLITE_PATH`, 2026-12-04): **65,000** (6,392 req/s, p95 77.6 / p99 188.0 ms, 0.109 % err (2,504 HTTP 500s on
`POST /posts/:id/like` and `POST /posts`), 57 % CPU, 83 µs/req, 414 MB), 42/42 tests; 68,000 failed the 2-minute probe
with 6.4 % connection resets and 70,000 with 10.2 %, so it ties the merged row again and isn't merged. The head moved
to `1352319` during this run; that commit is queued. Re-run at `1352319` (20 ms pass-batching window, 2026-12-04):
**65,000** (6,383 req/s, p95 64.2 / p99 162.0 ms, 0.358 % err (8,230 HTTP 500s on `POST /posts/:id/like` and
`POST /posts`), 27 % CPU, 39 µs/req, 418 MB), 42/42 tests; 68,000 failed the 2-minute probe with 6.7 % errors
(connection resets / EOF) and 70,000 with 10.5 %, so it ties the merged row again and isn't merged. Re-run at
`a4d88f8` (keep-alive idle close 65 s → 3 s, uring-kit 0.1.5, 2026-12-04): **0**, 42/42 tests; every 2-minute probe from
20,000 down to 500 users failed with a steady ~6.7 % errors (`EOF` on `POST /posts/:id/like` and `POST /posts`, which
the client sends on kept-alive connections the server had already closed after 3 s idle), so it's below the merged row
and isn't merged. The head moved to `24e767d` during this run; that commit is queued. Re-run at `24e767d`
(`Connection: close` on a connection idle ≥ 2 s, 2026-12-04): **0**, 42/42 tests; every 2-minute probe from 20,000 down
to 500 users failed with ~52.9 % errors (every `GET /posts/:id` answered HTTP 400, plus `EOF` and "bad status line" on
`POST /posts/:id/like` and `POST /posts`), so it's below the merged row and isn't merged. The head moved to `39993e2`
during this run; that commit is queued. Re-run at `39993e2` (close decision uses the idle time at arrival, 2026-12-05):
**0**, 42/42 tests; every 2-minute probe from 20,000 down to 500 users failed with ~52.9 % errors (every
`GET /posts/:id` still answered HTTP 400, plus `EOF` and "bad status line" on the POSTs; 500 users: 45 req/s, p95 10.4 /
p99 14.0 ms, 4 % CPU, 35 MB), so it's below the merged row and isn't merged. Re-run at `0fd823e` (prepared
BEGIN/COMMIT, `journal_size_limit` 4 MB, shim `mmap_size = 0`, checkpoint sidecar back, 2026-12-05): **0**, 42/42 tests;
every 2-minute probe from 20,000 down to 500 users failed with ~52.8 % errors (every `GET /posts/:id` still answered
HTTP 400, plus `EOF` and "bad status line" on the POSTs; 500 users: 45 req/s, p95 10.6 / p99 14.6 ms, 3 % CPU, 46 MB),
so it's below the merged row and isn't merged. Re-run at `f9170f8` (`\r\n` after Content-Length restored, 2026-12-05):
**0**, 42/42 tests; the HTTP 400s are gone, but every 2-minute probe from 20,000 down to 500 users still failed with
~5.7 % errors (`EOF` on `POST /posts/:id/like` and `POST /posts`, a few HTTP 500s; 500 users: 45 req/s, p95 10.3 / p99
13.7 ms, 4 % CPU, 48 MB), so it's below the merged row and isn't merged. Re-run at `b420cc2` (profiled hot path, buffer
pools, 2026-12-05): **0**, 42/42 tests; every 2-minute probe from 20,000 down to 500 users still failed with ~5.6 %
errors (`EOF` on `POST /posts/:id/like` and `POST /posts`, a few HTTP 500s; 500 users: 45 req/s, p95 10.1 / p99 13.6 ms,
3 % CPU, 48 MB), so it's below the merged row and isn't merged.

ᵜ **ficshscript-iouring-32bitx64bit** is scored at its follow-up PR **#621** (`bcb4c21`, merged 2026-12-17: FicshScript
26.3.3.0, cursor-position hints for B-tree reads, WAL reused on rewind, PGO built on the box): 320,000 held at 79 % CPU,
0 errors, 811 MB; 330,000 failed the 2-minute probe on p99 (3.14 s). Before that it was scored at PR **#592**
(`7df841c`, merged 2026-12-08: streaming checkpoint VFS, 50 MiB THP page cache, split-phase `DEFER_TASKRUN`, LTO + PGO
built on the box): 310,000 held at 72 % CPU, 0 errors, 654 MB; 320,000 failed the 2-minute probe on p99 (3.99 s).
Before that it was scored at PR **#583**
(`6c92a20`, 2026-12-07): 300,000 held at 70 % CPU, 1,207 MB. Follow-up PR **#593** (`456ba17`, P99 tail fixes,
2026-12-08): **300,000** held 5 min (28,437 req/s, p95 22.4 / p99 236.4 ms, 69 % CPU, 0 errors, 709 MB; 310,000 failed
the 2-minute probe on p99 (2.87 s)), so it's below the merged row and isn't merged. Re-run at #593's next head
(`762c255`, pure-LIFO shield, bounded taskrun flush, 2026-12-08): **300,000** held 5 min (28,420 req/s, p95 21.1 / p99
89.2 ms, 69 % CPU, 0 errors, 1,122 MB; 310,000 failed the 2-minute probe on p99 (3.40 s)), still below the merged row,
so not merged. Re-run at #593's next head (`3e54fb9`, 3-tier SRPT/EDF scheduler, 2026-12-09): **304,000** held 5 min
(28,683 req/s, p95 29.3 / p99 652.2 ms, 68 % CPU, 0 errors, 757 MB; 320,000 passed the 2-minute probe but failed the
5-minute hold on p99 (4.77 s)), still below the merged row, so not merged.

ᵔ **php-symfony-gnugat** is scored at PR **#338** (`9c22b83`). Follow-up PR **#602** (`d42bc11`, Symfony 8.2.0 stable,
FrankenPHP 1.13.6, dependency updates, 2026-12-09): **18,000** held 5 min (1,770 req/s, p95 125.0 / p99 341.6 ms, 88 %
CPU, 0 errors, 1,044 MB; 18,500 and 19,000 failed the 2-minute probe on p95/p99), 42/42 tests, so it's below the merged
row and isn't merged.

ᶲ **nish-std-amritk** is scored at its follow-up PR **#607** at commit **`2284579`** (`WRITE_WIN_MS` default 0 → 5:
writes within 5 ms share one commit; merged 2026-12-13, above #606's 295,000 row): **300,000** (28,460 req/s, p95 26.2 /
p99 168.5 ms, 0 err, 72 % CPU, 23 µs/req, 876 MB, 2026-12-13), 42/42 tests: 310,000 failed the 2-minute probe on p99
(3.08 s at 75 % CPU, 0 errors) and 320,000 on p95/p99 (602 ms / 1.23 s at 77 % CPU, 0 errors).
Its merged #606 code (`093ee80`) held **295,000** (28,026 req/s, p95 17.8 / p99 103.5 ms, 0 err, 73 % CPU, 23 µs/req,
918 MB, 2026-12-10). Earlier #607 heads: `248d1f8` (Nish 0.62.2 → 0.63.0,
2026-12-10): **280,000** held 5 min (26,667 req/s, p95 258.5 / p99 780.2 ms, 75 % CPU, 0 errors, 949 MB; 290,000 and
300,000 failed the 2-minute probe on p99 (2.47 / 11.5 s)), 42/42 tests, so it's below the merged row and isn't merged.
Re-run at #607's new head `a922121` (compact connection rows, pooled partial buffers, pollWait retry, 2026-12-10):
**270,000** held 5 min (25,861 req/s, p95 45.8 / p99 451.4 ms, 74 % CPU, 0 errors, 954 MB; 280,000 failed the 2-minute
probe on p95/p99 (862 ms / 1.31 s)), 42/42 tests, still below the merged row, not merged.
Re-run at #607's head `6ad785f` (Nish 0.64.0, SLOTS 380000, WAIT_CHUNK 256, 2026-12-11): **257,000** held 5 min
(24,756 req/s, p95 18.1 / p99 195.7 ms, 71 % CPU, 0 errors, 927 MB; 270,000 passed 2 min but failed 5 min on p99
1.31 s, 280,000 failed the 2-minute probe on p95/p99 (397 ms / 1.23 s)), 42/42 tests, still below the merged row, not
merged.
Re-run at #607's head `b0d3055` (Nish 0.65.0, 2-tier rbuf cache, 2026-12-11): **270,000** held 5 min (25,859 req/s,
p95 87.4 / p99 331.6 ms, 77 % CPU, 0 errors, 972 MB; 280,000 failed the 2-minute probe on p95/p99 (1.34 / 3.37 s)),
42/42 tests, still below the merged row, not merged.
Re-run at #607's head `bacfa83` (BATCH_US 1000, SLOTS 350000, 2026-12-11): **290,000** held 5 min (27,525 req/s, p95
188.0 / p99 820.0 ms, 76 % CPU, 0 errors, 948 MB; 300,000 failed the 2-minute probe on p95/p99 (952 ms / 1.38 s)),
42/42 tests, still below the merged row, not merged.
Re-run at #607's head `c50c56d` (20 ms write-window group commit, read transaction kept open up to 20 ms, 2026-12-11):
**290,000** held 5 min (27,581 req/s, p95 93.7 / p99 309.2 ms, 74 % CPU, 0 errors, 913 MB; 300,000 failed the 2-minute
probe on p95/p99 (933 ms / 1.70 s)), 42/42 tests, still below the merged row, not merged.
Re-run at #607's head `f741056` (literal JSON keys, small-int fast path, 2026-12-12): **290,000** held 5 min (27,510
req/s, p95 294.2 / p99 573.1 ms, 77 % CPU, 0 errors, 976 MB; 300,000 failed the 2-minute probe on p95/p99 (780 ms /
1.25 s)), 42/42 tests, still below the merged row, not merged.
Re-run at #607's head `c7094cf` (Nish 0.66.0 with a WAL-coalescing VFS shim, x86-64-v3, CHECKPOINT_MS 2000,
2026-12-12): **266,000** held 5 min (25,470 req/s, p95 97.5 / p99 742.3 ms, 66 % CPU, 0 errors, 1,549 MB; 280,000
passed 2 min but failed 5 min on p99 4.03 s, 290,000 failed the 2-minute probe on p99 1.08 s), 42/42 tests, still below
the merged row, not merged.
Re-run at #607's head `52d17ab` (CHECKPOINT_MS 2000 → 250, 2026-12-12): **270,000** held 5 min (25,882 req/s, p95 23.3 /
p99 154.1 ms, 67 % CPU, 0 errors, 837 MB; 280,000 failed the 2-minute probe on p95/p99 (352 ms / 3.08 s)), 42/42 tests,
still below the merged row, not merged.
Re-run at #607's head `d42dcf4` (`RING_RESERVE` default 0 → 327680, 2026-12-12): **280,000** held 5 min (26,684 req/s,
p95 173.6 / p99 633.1 ms, 74 % CPU, 0 errors, 914 MB; 290,000 and 300,000 failed the 2-minute probe on p95/p99 (602 ms /
1.46 s, 692 ms / 1.26 s)), 42/42 tests, still below the merged row, not merged.
Re-run at #607's head `3c36ea2` (`WRITE_WIN_MS` and `KEEP_READ_MS` defaults 20 → 0, 2026-12-12): **290,000** held 5 min
(27,531 req/s, p95 218.3 / p99 416.8 ms, 78 % CPU, 0 errors, 924 MB; 300,000 failed the 2-minute probe on p95/p99
(1.18 / 1.93 s)), 42/42 tests, still below the merged row, not merged.
Re-run at #607's head `b1e58ba` (`RING_RESERVE` 327680 → 327000, array bounds guards, 2026-12-12): **250,000** held 5 min
(24,149 req/s, p95 10.7 / p99 51.1 ms, 63 % CPU, 0 errors, 1,175 MB; 260,000 failed the 2-minute probe on p95/p99
(514 ms / 1.21 s)), 42/42 tests, still below the merged row, not merged.
Re-run at #607's head `295f474` (checkpointer nice 19 → 10, 2026-12-12): **290,000** held 5 min (27,594 req/s, p95
32.6 / p99 227.2 ms, 74 % CPU, 0 errors, 884 MB; 300,000 failed the 2-minute probe on p95/p99 (316 ms / 1.02 s)), 42/42
tests, still below the merged row, not merged.
Follow-up PR **#613** (`f8df080`, overload queue served newest first past a backlog, 2026-12-13): **290,000** held 5 min
(27,546 req/s, p95 136.8 / p99 355.5 ms, 78 % CPU, 25 µs/req, 0 errors, 908 MB; 300,000 failed the 2-minute probe on
p99 3.47 s, 320,000 on p99 4.97 s), 42/42 tests, so it's below the merged row and isn't merged. Re-run at #613's head
`e380e05` (`RCVBUF` 16384 → 8192, overload queue off by default, 2026-12-14): **195,000** held 5 min (19,187 req/s, p95
7.3 / p99 19.3 ms, 54 % CPU, 26 µs/req, 0 errors, 989 MB; 200,000 failed the 2-minute probe on p99 1.34 s, 240,000 on
p99 1.66 s), 42/42 tests, still below the merged row, not merged. Re-run at #613's head `7e76e24` (no fixed
`SO_RCVBUF`, kernel default, 2026-12-14): **230,000** held 5 min (22,378 req/s, p95 11.4 / p99 95.6 ms, 60 % CPU,
25 µs/req, 0 errors, 765 MB; 240,000 failed the 2-minute probe on p99 3.05 s), 42/42 tests, still below the merged row,
not merged. Re-run at #613's head `2dca33f` (`SO_RCVBUF` default 32 KiB, 2026-12-14): **280,000** held 5 min (26,738
req/s, p95 31.7 / p99 253.4 ms, 72 % CPU, 24 µs/req, 0 errors, 866 MB; 290,000 failed the 2-minute probe on p99 4.45 s,
300,000 on p99 1.39 s), 42/42 tests, still below the merged row, not merged. Re-run at #613's head `4e1b244`
(`SO_RCVBUF` default back to 16 KiB, 2026-12-14): **290,000** held 5 min (27,574 req/s, p95 27.8 / p99 672.0 ms, 72 % CPU,
23 µs/req, 0 errors, 1,132 MB; 300,000 failed the 2-minute probe on p99 1.42 s), 42/42 tests, still below the merged
row, not merged. Re-run at #613's head `51de439` (read transaction kept across read-only passes, `KEEP_READ_MS=20`,
2026-12-14): **290,000** held 5 min (27,585 req/s, p95 24.9 / p99 345.0 ms, 71 % CPU, 23 µs/req, 0 errors, 810 MB;
300,000 failed the 2-minute probe on p99 1.78 s, 320,000 on p99 1.34 s), 42/42 tests, still below the merged row, not
merged. Re-run at #613's head `ef83655` (author cursors kept by post id, `ID_SLOTS=1`, 2026-12-15): **280,000** held
5 min (26,752 req/s, p95 18.5 / p99 126.3 ms, 68 % CPU, 23 µs/req, 0 errors, 789 MB; 290,000 failed the 2-minute probe
on p99 1.14 s, 300,000 on p99 1.30 s), 42/42 tests, still below the merged row, not merged. Re-run at #613's head
`f1996f9` (built with Nish 0.67.0, 2026-12-15): **276,000** held 5 min (26,370 req/s, p95 52.1 / p99 388.8 ms, 72 % CPU,
25 µs/req, 0 errors, 773 MB; 290,000 passed the 2-minute probe but failed the 5-minute hold on p99 1.14 s, 300,000 failed
the 2-minute probe on p99 1.27 s), 42/42 tests, still below the merged row, not merged. Re-run at #613's head `55a3c23`
(single posts read through the id-slot cursors, built with Nish 0.68.0, 2026-12-16): **290,000** held 5 min (27,577 req/s,
p95 99.5 / p99 309.2 ms, 76 % CPU, 25 µs/req, 0 errors, 1,045 MB; 300,000 failed the 2-minute probe on p99 1.91 s,
320,000 on p99 4.11 s), 42/42 tests, still below the merged row, not merged. Re-run at #613's head `b38d55a` (cheaper
record decoding and post writing, built with Nish 0.69.0, 2026-12-16): **300,000** held 5 min (28,390 req/s, p95 203.6 /
p99 529.2 ms, 78 % CPU, 25 µs/req, 0 errors, 1,666 MB; 310,000 failed the 2-minute probe on p95/p99 (828 ms / 2.09 s),
320,000 on p95/p99 (1.35 / 2.60 s)), 42/42 tests, equal to the merged row, not above it, so not merged. Re-run at
#613's head `817ac48` (malloc on transparent huge pages, built with Nish 0.70.0, 2026-12-17): **270,000** held 5 min
(25,880 req/s, p95 31.7 / p99 177.1 ms, 68 % CPU, 24 µs/req, 0 errors, 821 MB; 280,000 failed the 2-minute probe on
p95/p99 (465 ms / 1.95 s), 320,000 on p95/p99 (1.11 / 1.61 s)), 42/42 tests, still below the merged row, not merged.
Re-run at #613's head `ea8a52e` (huge-pages change reverted, built with Nish 0.69.0, 2026-12-17): **280,000** held 5 min
(26,736 req/s, p95 39.8 / p99 269.0 ms, 72 % CPU, 24 µs/req, 0 errors, 847 MB; 290,000 failed the 2-minute probe on p99
1.87 s, 300,000 on p95/p99 (924 ms / 1.55 s)), 42/42 tests, still below the merged row, not merged. Re-run at
#613's head `215cbec` (overload queue on by default, `LIFO_DEPTH=1024`, `LIFO_AGE_MS=35`, 2026-12-17): **266,000** held
5 min (25,466 req/s, p95 19.8 / p99 294.2 ms, 70 % CPU, 25 µs/req, 0 errors, 1,349 MB; 280,000 failed the 5-minute hold
on p99 3.83 s, 290,000 the 2-minute probe on p99 4.54 s, 300,000 on p99 1.36 s), 42/42 tests, still below the merged
row, not merged. Re-run at #613's head `b23bf4e` (built with Nish 0.71.0, overload queue off by default again,
2026-12-17): **290,000** held 5 min (27,557 req/s, p95 119.0 / p99 460.4 ms, 75 % CPU, 24 µs/req, 0 errors, 874 MB;
300,000 failed the 2-minute probe on p95/p99 (1.00 / 3.72 s), 320,000 on p95/p99 (991 ms / 1.55 s)), 42/42 tests, still
below the merged row, not merged. Re-run at #613's head `9ed8049` (built with Nish 0.72.0, 2026-12-18): **285,000** held
5 min (27,153 req/s, p95 31.1 / p99 214.0 ms, 70 % CPU, 23 µs/req, 0 errors, 1,612 MB; 300,000 passed the 2-minute probe
but failed the 5-minute hold on p95/p99 (223 ms / 1.03 s), 310,000 the 2-minute probe on p95/p99 (780 ms / 1.65 s)),
42/42 tests, still below the merged row, not merged. Re-run at #613's head `a399818` (built with Nish 0.73.0, checkpointed
pages dropped from `$SQLITE_PATH`, `journal_size_limit=0`, 50 MiB cache, 2026-12-19): **230,000** held 5 min (22,379
req/s, p95 13.2 / p99 58.7 ms, 63 % CPU, 26 µs/req, 0 errors, 814 MB; 240,000 failed the 2-minute probe on p95/p99
(1.18 / 2.96 s), 320,000 on p95/p99 (1.61 / 2.11 s)), 42/42 tests, still below the merged row, not merged. Re-run at
#613's head `b91101b` (page drop, WAL limit and 50 MiB cache off by default, 2026-12-20): **290,000** held 5 min (27,544
req/s, p95 203.6 / p99 529.2 ms, 76 % CPU, 25 µs/req, 0 errors, 988 MB; 300,000 failed the 2-minute probe on p95/p99
(509 ms / 1.82 s), 320,000 on p95/p99 (981 ms / 1.32 s)), 42/42 tests, still below the merged row, not merged. Re-run
at #613's head `002579d` (built with Nish 0.74.0, 2026-12-21): **271,000** held 5 min (25,893 req/s, p95 143.7 / p99
699.3 ms, 71 % CPU, 25 µs/req, 0 errors, 887 MB; 300,000 passed the 2-minute probe but failed the 5-minute hold on p99
1.95 s, 285,000 the 5-minute hold on p99 2.47 s, 310,000 the 2-minute probe on p95/p99 (1.52 / 2.26 s)), 42/42 tests,
still below the merged row, not merged. Re-run at #613's head `aab412e` (2 ms / 128-request batches, connection rows
warmed, post heads written in one go, 2026-12-23): **266,000** held 5 min (25,529 req/s, p95 21.7 / p99 160.4 ms, 68 %
CPU, 24 µs/req, 0 errors, 1,224 MB; 280,000 passed the 2-minute probe but failed the 5-minute hold on p99 1.01 s,
290,000 the 2-minute probe on p99 1.49 s, 300,000 on p95/p99 (489 ms / 2.03 s)), 42/42 tests, still below the merged
row, not merged.

ᶷ **c-uring-festoinc** stays on its merged #610 row. Follow-up PR **#611** (`e8d02d5`, multishot recv, direct JSON
serialization, HMAC ctx reuse, 2026-12-12): **150,000** held 5 min (14,763 req/s, p95 6.9 / p99 87.4 ms, 62 % CPU, 0
errors, 1,260 MB; 155,000 and 160,000 failed the 2-minute probe on p95/p99 (686 ms / 3.61 s, 1.16 / 9.77 s)), 42/42
tests, so it's below the merged row and isn't merged.

ᶵ **rust-laravel-gnugat** is scored at its follow-up PR **#629** (`072e283`, merged 2026-12-19: one SQL query each for
feed and show, like as one insert-or-ignore, typed serde responses, jemalloc, `mmap_size`/`cache_size` PRAGMAs; credits
#627): 43,000 held at 89 % CPU, 0 errors, 664 MB, 42/42 tests; 45,000 failed the 2-minute probe on p95/p99 (888 ms /
1.09 s at 99 % CPU). Before that it was scored at its merged #604 code: **22,000** (2,165 req/s, p95 4.0 / p99 11.7 ms,
0 err, 74 % CPU, 318 µs/req, 420 MB, 2026-12-09).

## Patches (ᵖ) and failures

Each patch is one line, doesn't touch runtime code, and was verified to build on the same Xeon first. All of them are
committed in this repo.

- **Zig #125** — build failed: `evaluation exceeded 10000 backwards branches` in `src/UringIo.zig` `clobbers()`. On an
  AVX-512 CPU it loops over 32 zmm registers at compile time (16 on AVX2, likely the author's machine). Patch:
  `@setEvalBranchQuota(10_000)` → `100_000`.
- **C# #74** — build failed: Native AOT `ilc` exits with `error : Vector256` when `IlcInstructionSet=native` on this
  AVX-512 Cascade Lake. Patch: `native` → `x86-64-v3` (AVX2) in Feed.csproj. Fixed by the author in the follow-up #174,
  whose 210,000 run was unpatched and replaced #74's row.
- **Swift #43** — install failed: the toolchain URL is missing the `swift-6.2.1-RELEASE/` folder → HTTP 404 (it can't have
  worked on a clean box). Patch: the corrected URL.
- **Nim #132 — failed, twice.** First run: passed /health, then wedged during the test suite — 0 s CPU, blocked in
  `io_uring_enter` (io_cqring_wait), 192 connections stuck in CLOSE-WAIT: its multishot accept stopped delivering. Retry
  (fresh build; its PGO build fell back to a plain build): stuck at the suite's first read. Kernel 6.8.0-117.
- **V #69 — install failed** (`913da3f`): `make v` bootstraps the V compiler from source, and its `v1` stage reached
  1.78 GB RSS and was OOM-killed on the 2 GB box (kernel log, exit 137), so `v` was never installed and the app
  couldn't build. CI passed on GitHub's bigger runner. Not patched (it isn't a one-line fix).
- **Goose #143 — install failed** (`1454fa6`): `install.sh` builds the pinned Goose compiler from source (cmake/ninja),
  and that build runs the 1 vCPU / 2 GB box out of memory: mu-c1 froze twice (07:47 and after the 09:02 re-run), and
  the install hit its 1-hour timeout, so the app never built (1/42 tests). Not patched. Re-run at `10667b8`
  (2026-11-02, compiler built with `--parallel 1` and lower GCC memory settings): install fit on the box, 42/42,
  scored 32,000 (row above). Above 32,768 connections it closes new sockets (`MAX_CONNECTIONS`), so 33,000+ fail.
- **V #166 — install failed** (`1bcfd37`): `install.sh` runs `make` on the pinned V checkout (bootstrap from source,
  like #69), and it ran the 1 vCPU / 2 GB box out of memory: mu-c1 stopped answering from 02:11 to 03:06 and the
  install hit its 1-hour timeout (exit 124), so the app never built (1/42 tests). Not patched. Re-run at `e872f75`
  (2026-10-30), which drops `make` and stops at `v2` (`vc/v.c` → `v1` → `v1 -no-parallel -gc none cmd/v`): no OOM kill
  and the box stayed up, but it was still compiling when the install hit the 1-hour timeout again (exit 124), so
  `/opt/twelve-v/v` was never installed (1/42 tests). Third try at `f120d65` (2026-10-30, V/vc fetched from upstream
  vlang by pinned commit, same `v1` → `v2` bootstrap): the install hit the 1-hour timeout again (exit 124), 1/42 tests.
- **Rust #178 — build failed** (`6aa144b`): `install.sh` installs Rust with rustup into root's `~/.cargo`, but
  `build.sh` runs as the `deploy` user, which has no `cargo` (exit 127), so the app never built (1/42 tests). CI passed
  because GitHub's runner has Rust preinstalled. Not patched. Re-run at `547ee25` (2026-11-04, Rust in `/opt/rust`):
  its pinned Rust 1.84.0 can't build the locked hyper-util 0.1.21 (needs edition 2024 / Rust ≥ 1.85; CI fails the same
  way), so the run used 1.90.0 (patched for the run only), but `build.sh` (as `deploy`) sets `CARGO_HOME=/opt/rust`,
  which is root-owned, so cargo couldn't write its registry: `Permission denied` (exit 101), 1/42 tests. Re-run at
  `5b73577` (2026-11-04, Rust 1.90.0 pinned, `CARGO_HOME` inside the build folder): installed and built unpatched,
  42/42, scored 49,000 (row above). CPU-bound: 52,000 passed the 2-minute probe but failed the 5-minute hold on p95/p99
  (1.0 / 1.27 s at 92 % CPU).
- **SPICE #220 — scored 0 at `f84ba73`, now scored 500 at `665f4ba`**: the first run installed, built and passed
  42/42, but no probe passed (100 % CPU with Nginx 504s, 93 % errors at the 500-user floor). `665f4ba` replaced
  socat/conn.sh with a network card (nic.c) inside ngspice and held 500 users for 5 minutes (row above).
- **D #161 — scored 0** (`0c25b60`, arsd `embedded_httpd_threads`, direct): installed, built and passed 42/42, but no
  probe passed. From 20,000 down to the 500-user floor the app sat at 1–2 % CPU while 75–99 % of requests timed out
  (500 users: 5 req/s, p50 60 s, 11 MB RAM): its fixed worker-thread pool is held by idle keep-alive connections, as
  its README warns. Its sibling #160 (hybrid cgi) is the one scored above.
- **TypeScript #382 — scored 0 at `a70aa8a`, now scored 43,000 at `e6a08ba`** (TinyJS on Bun, direct): the first run (TinyJS 0.1.1) installed, built and passed 42/42, but no
  probe passed. From 20,000 down to the 500-user floor a flat ~2.8–3.3 % of requests failed with `EOF` (connection
  closed with no response) at 5–65 % CPU, p99 ≤ 80 ms: ~40 % of `POST /posts/:id/like` and ~35 % of `POST /posts`, 0
  reads. Each user sends about one request every 11 s, just past Bun's default 10 s `idleTimeout`, so the POSTs likely
  land on keep-alive sockets the server has just closed (reads are retried by the client, POSTs aren't), as with Go #277.
  `e6a08ba` (TinyJS 0.1.2, keep-alive fix) had 0 errors and held 43,000 (row above); 45k failed the 2-minute probe on
  p95 (1.1 s at 93 % CPU).
- **Go #277 — scored 0 at `26d1785`, then 45,000 at `d9d93f3`, 60,000 at `70145d4`, now 62,000 at `a1d2732`** (net/http, direct): the first run passed 42/42,
  but no probe passed. From 20,000 down to the 500-user floor ~7 % of requests failed with `EOF` (connection closed with
  no response) at 4–45 % CPU: every `POST /posts/:id/like` and ~75–86 % of `POST /posts`, 0 reads. It closed keep-alive
  sockets idle for 1 s (`IDLE_TIMEOUT_MS=1000`), and the POSTs landed on sockets it had just closed (reads are retried by
  the client, POSTs aren't). `d9d93f3` raised the timeout to 65 s and held 45,000; at 47,000+ connections were refused
  (47k passed 2 min but failed the 5-minute hold with 21.7 % refused, at 61 % CPU). `70145d4` (connection caps, Go memory
  limit, mmap off) held 60,000; 63k–80k failed on p95 at 95–99 % CPU, 0 errors. `a1d2732` (prepared single-row INSERT
  for small create batches) held 62,000 (row above); 65k passed 2 min but failed the 5-minute hold on p95 573 ms (96 % CPU).
- **C #246 — tests hung at `65dda48`, now scored 200,000 at `f9cf266`**: the first run installed and built, then hung
  on its io_uring path and never answered the suite's first read (exit 124). `f9cf266` added a 1 ms io_uring_enter
  timeout and passed 42/42 (row above).
- **Go fasthttp #344** (`3159a41`) — CI test failed 41/42 (a like on a missing post got 201, not 404): `build.sh` sets
  `CGO_CFLAGS` (with `-DSQLITE_DEFAULT_FOREIGN_KEYS=1`) without `export`, so cgo never saw it and foreign keys stayed
  off. Patch: `export CGO_CFLAGS=…` (held 37,000). The author's `e95e747` fixes it and was re-run unpatched: 45,000;
  the row above is its later `aea8b28` (61,000, unpatched).
- **D #123** (vibe.d) — dropped before the run: fails test.sh (HTML default 404 body; a bad `sub` crashes with 500).
- **C #396 — build failed** (`34f1024`, direct): install was fine, but the build's PGO training step (`src/train.sh`)
  never finished. The instrumented `bin/server.inst` sat in `io_cqring_wait` and `bin/train … 60000` in `wait_woken` on
  its socket, both at ~0 % CPU for over an hour, so the client was waiting for a reply the server never sent. The build
  hit the rig's 90-minute timeout (exit 124) and the app never ran (1/42 tests). Not patched. The author's `c3fdb10`
  fixes the training client and was re-run unpatched: 270,000 (the row above).
- **Rust #547 — tests failed, now scored 16,000 at `376aea4`** (direct). `47ceca2` fixed the shim and passed 42/42 with
  no shim fallback in the log (16,000); `376aea4` no longer opens the mmap reader at all and scored the same 16,000 (row
  above). From 16,500 users connections are reset on `/feed` at only ~30–50 % CPU. Earlier: tests failed 39/42 (`f5449a7`, again at `69d252a` and `d5f6e5f`, direct): built and started, but logged `store: shim begin_pass
  failed; disabling shim` at startup, so reads fell back to its own mmap reader of the SQLite file (not allowed under
  ruling 2). `GET /feed`, `/posts/1` and `/posts/500000` failed the golden check: every `like_count` came back 0. Not
  load tested. At `5beea12` (tests 36/42) the shim still didn't start (`begin_read rc=26`, SQLITE_NOTADB) and reads went
  through its SQL fallback, which also returned wrong `like_count`s (`/posts/1` 0 instead of 11, a fresh post's count
  stayed 0 after a like). At `32d141b` (tests 37/42) the same `begin_read rc=26` and SQL fallback; a fresh post's like
  now reads back 1, but seeded counts are still wrong (`/posts/1` 1 instead of 11, a seeded post 0 instead of 12).
- **Cider #558** (`d6cc517`, direct) — install failed: `install.sh` also clones `github.com/Pomilon/Mither` and runs
  `cargo build`, but that repo is private (git asks for credentials, exit 128) and the box has no Rust; `build.sh`
  doesn't use Mither. Patch for the run: the Mither block removed from `install.sh`. With that it built, passed 42/42
  and held 208,000. `c55b4a4` drops the Mither block and was re-run unpatched: 195,000 (the row above).

## Rule flags from code review (nothing malicious found; please fix in a follow-up PR)

- **Tokens without `exp` accepted** (SPEC requires rejecting them): java-nio #88, quarkus #67 (SmallRye
  grace), kotlin #83, scala #107, node-uws #102, dart #46, go-champ3oy #76, pypy #84 (deliberately), bash #89,
  go-gnet #38, kotlin-ktor #36, python-fastapi-granian #41, go-stdlib #44, kotlin-ktor-C-Hatton #45, go-epoll-damianoneill #52,
  kotlin-ktor-graalvm #53, go-fasthttp #56, java-netty #57, bun-elysia #59, node-fastify #61, java-netty-lfeagan #63, c-iouring-27bhd #68, pypy-twisted #79, go-nethttp-mattn #100, java-raw #101, python-stdlib #118, java-springboot-reactor #138, r-plumber2 #242, c-iouring-marwanabdelhameed #270 (all held open until fixed). cpp-eastl #32 fixed it in `4d5e225`, spice-ngspice #220 in `23d5dd7`, c-iouring-meros #137 in `b2a5207`, python-pyrustapi #147 in `82abaab`, node-net #78 in `5e7080d`, typescript-fastify #51 in `7820a24`, java-jdkhttpserver #209 in `89e75e0`, c-epoll-patrickryankenneth #246 in `f9cf266`, kotlin-trikeshed #128 in `2fb010a`, rust-iouring-tbsvttr #313 in `bfc4be0`, cpp-io_uring-0329-at #412 in `7315af0`, trux-http #145 in `cc74e59`, asm-epoll #117 in its follow-up #152 (`ad7a72c`) and csharp-epoll #74 in its follow-up #174 (`51de5a6`) (re-scored and merged).
- **Kotlin Ktor #36 (and #53, based on it) commit `gradle/wrapper/gradle-wrapper.jar`**. Arjay ruled (2026-10-26) that
  the standard Gradle wrapper jar is fine and not a prebuilt binary under rule 10. Kotlin Ktor #36 also returned a few HTTP 500s on writes under load (1–5 per probe,
  0 in the scored hold); its StatusPages handler doesn't log the exception. kotlin-springboot #66 commits the same
  jar and was merged on that ruling.
- **Past ~327k connections, cpp-eastl #32 evicts the connection it just served** because "the think-time loop visits
  users in the same order every time" (its README) — tuned to the load test's order (rule 7 question). Its score
  (210k) is below that point, so it doesn't affect the number.
- **go-lowlevel #91 builds with committed PGO profiles** (`profiles/go.pprof`, `profiles/sqlite.profraw`, on by default)
  that the author trained on their own load runs. **Arjay's ruling (2026-11-15, rule 10):** profile-guided
  optimization is fine when `build.sh` records the profile on the box during the build (a training run on a scratch
  database); a committed profile recorded somewhere else is not. #91 was scored as submitted (125k) and stays held
  until the author generates the profile in `build.sh` or drops it; it gets re-run then.
  go-fasthttp-savak1990 #106 does the same (committed Go `default.pgo` + gcc `sqlite#sqlite3.gcda` from the author's
  own k6 runs, used by the default build); scored as submitted (65k, `71acb19`), held on the same ruling.
  zig-iouring-harshitkhandelwal208 #460 committed a clang profile at `122da96`; since `b118b95` build.sh records it
  on the box with a training run on a scratch database instead (settled, merged).
  go-gnet-kaikegm (merged #48 / #180, 88k) also carries a committed Go `default.pgo` "captured under realistic load"
  (its README), which `go build` picks up by default; it was merged before the ruling, and whether its row needs a
  re-run without the profile is open for Arjay.
- **Arjay's rulings on SQLite (2026-10-31).** Reading `/feed` and `/posts/:id` through SQLite's own B-tree/cursor API
  is allowed (rules 2/3), so the B-tree entries (lean-derive #153, mojo #224, v-epoll #191, c-uring-curvynes #217,
  crystal-rayo #218, c-iouring-moneebullah25 #244, rust-native #265 and others) carry no flag. Ordering routes or fast
  paths by observed traffic is fine too (rule 7), as long as every route works for any request, and so are SQLite's
public plugin APIs (a custom page cache through `SQLITE_CONFIG_PCACHE2`, a custom VFS). Not allowed (rule 2):
  - **an own engine for SQLite's file format**: none on the board now. c-rawsqlite-larvance #210 (`raw_sqlite.c`, no
    libsqlite3; scored 280k at `15e3271`) came off the board and is back since `d76e386`, which builds the stock SQLite
    3.54.1 amalgamation and reads through its B-tree cursor API (240k at `70d8fde`, row above).
  - **patching SQLite's source**: none on the board now. objc-uring-delneg #154 (dropped its patch in `1fe6941`) and
    c-iouring-public #158 (dropped its `pcache1-maxkey` patch in `68bb947`) were re-run on stock SQLite 3.54.1.
- **python-pyrustapi #147 serves its reads from the `pyrustapi` package's native SQL tier** (`sql=` route options),
  installed as a prebuilt PyPI wheel; the author says it's their own open-source framework and builds from source
  with `--no-binary` (rule 10 question). Scored as submitted (53k); held open for Arjay.
- **odin-odinhttp #139 drops the box's page cache at startup**: `pagecache.odin` walks /usr, /var, /etc (and its own
  folder) and calls `posix_fadvise(DONTNEED)` on each file. **Arjay's ruling (2026-11-15, rule 11):** nothing may act
  on the box outside the entry's own files; limiting the walk to the entry's folder and `$SQLITE_PATH` is fine.
  Scored as submitted (130k); held until the author drops or limits the walk, then re-run.
- **sql-oneselect #243 answers each batch of up to 256 requests with one SELECT** over an eponymous virtual table
  (`sqlite3_create_module`) that holds the parsed requests. Open question for Arjay: rule 3 (a virtual table as the
  request queue; probably covered by the public-plugin-API ruling). Since `57cf5b2` the `/feed` subquery is
  correlated, so each feed request does its own read (the earlier rule 5 question no longer applies). Scored as
  submitted (190k at `57cf5b2`); held open for Arjay.
- **go-iouring-rkkautsar #260 coalesces reads**: `GET /feed` and `GET /posts/:id` requests parked while a shard's
  previous read runs are answered together by one SQLite query (one feed query, or one `IN (...)` for the post ids),
  and nothing outlives the batch. `READ_COALESCE=0` turns it off. **Ruled 2026-11-15: read coalescing is not allowed**
  (rule 5: one query result shared by several requests is a cache across requests), so its row is **off the board**
  until it's re-run with coalescing off by default. It had scored
  230k at `d5d2a3f` (the current head again after the author reverted `0564d23`, which scored 219k; 220k at `a2bd826`, 195k at `81313ff`, 219k at `f404b06`, 210k at `26d0ab1`, 136k at `0062092`, 71k at `dfad91d`). The same author's go-nethttp #277 also
  coalesces `/feed` reads by default (`readGroup`, one read per write generation, 500 µs window; `READ_COALESCE=0`
  turns it off), and since `d9d93f3` also batches concurrent `/posts/:id` reads into one `IN` query by default
  (`POST_BATCH`), so its row is off the board the same way (it had scored 62k at `a1d2732`; 60k at `70145d4`, 45k at `d9d93f3`, 0 at `26d1785`, see failures).
  (The same author's rust-iouring #322 coalesced reads too at `188e078`, 230k; since `9d3aea1` each request does its own read, so it's no longer flagged; same for its follow-up #353 at `80d0e95`.)
- **lean-verified-soonhokong #286 (was #271) reuses c-iouring-pavlyhalim #245's B-tree helpers**: `runtime/db.c`'s record
  decoder, payload fetch, index seek and multi-key descent closely follow #245's `src/btree.h` (now credited in its
  README); the Lean handlers, HTTP/JWT/JSON code and the io_uring transport are new. Open question for Arjay: building
  on another entry vs. the copies rule. Arjay ruled 2026-11-04: credited reuse of helper code is fine, so it's its own
  entry; merged 2026-11-05 at `e7acdcc` (270k). Earlier runs: 290k at `6d5b097`; 280k at `307205a` and `fe89683`; 290k at `30d259c` as #271.
- **c-rawsqlite-larvance #210 reuses c-iouring-pavlyhalim #245's B-tree helpers**: since `d76e386`, `src/db.c`'s record
  decoder, index seek, cursor helpers and rootpage/keyinfo lookups (~150 of ~2,350 lines) closely follow #245's
  `src/btree.h` with renamed identifiers; the io_uring transport, HTTP, JSON and JWT code are the author's own (from
  before #245). Arjay ruled 2026-11-04: reusing another entry's helpers is fine when the README credits it; the README
  credits #245 since `76bb85b` → merged 2026-11-05 at `70d8fde` (240k). Earlier run: 260k at `d76e386`.
- **goose-iouring-ahmadsh2007 #291 builds on rust-iouring-kensac #264's design**: at `204b6b0` its `net.c` was a C port
  of #264's io_uring transport and `db.c` adapted #264's B-tree helpers and checkpoint logic (credited). Since `67ef830`
  those files are gone: new `uring.c` (kernel plumbing only) and `sqlite.c`, with the event loop, connection table and
  checkpoint policy in `app.goose` (the request path was already new Goose code). Arjay ruled 2026-11-04: credited
  reuse is fine → merged at `74d44c9`. Scored as submitted (260k at `204b6b0`, 270k at `67ef830` and `74d44c9`).
- **c-iouring-oix7 #296 writes SQLite's private B-tree cursor fields**: `db.c`'s `cur_seek` / `cur_count_likes_fast`
  descend pages with SQLite's internal helpers and set `BtCursor` fields (`ix`, `curFlags`, `info.nKey`, `info.nSize`)
  directly. Open question for Arjay: ruling 8 (no writing SQLite's internal state from outside) vs. the allowed
  B-tree cursor reads. Its layout and part of its generated C follow lean-derive-hargup #153 (credited in its README);
  `db.c`, JWT, JSON and the output code are new (same building-on vs. copies question as #271). Scored as submitted
  (257k at `5ab50e1`); held open for Arjay.
- **csharp-kestrel-btree-mbobka #317 writes SQLite's private B-tree cursor fields**: `shim.c`'s `td_count_likes`
  decodes leaf cells itself (`findCell`, `pg->nCell`) and sets `BtCursor` fields (`ix`, `info.nSize`, `curFlags`)
  before `sqlite3BtreeNext`. Same open question for Arjay as #296 (ruling 8 vs. the allowed B-tree cursor reads). Its
  B-tree layer and VFS-shim idea build on #264 / #245 (credited in its README); the rest is the same author's #316.
  Scored as submitted (280k at `894620a`); held open for Arjay.
- **cpp-iouring-smolblackhole #318 writes SQLite's private B-tree cursor fields**: `sqlite_read.c`'s
  `tds_like_counts` decodes leaf cells itself (`findCell`, `page->nCell`) and `tds_like_position` sets `BtCursor`
  fields (`ix`, `info.nSize`, `curFlags`). Same open question for Arjay as #296 / #317 (ruling 8 vs. the allowed B-tree
  cursor reads). Scored as submitted (181k at `bf31d5a`); held open for Arjay.
- **v-epoll-i098 #342 (follow-up to #191) writes SQLite's private B-tree cursor fields**: `td_sqlite.c`'s
  `table_moveto` reimplements `sqlite3BtreeTableMoveto` (moveToRoot / moveToChild / findCell) and sets `BtCursor`
  fields (`ix`, `curFlags`, `info.nKey`, `info.nSize`). Same open question for Arjay as #296 / #317 / #318. Scored 240k
  at `4c2205c` (below the merged #191 row, footnote ᵂ); held open.
- **zig-iouring-harshitkhandelwal208 #488 (follow-up to #460) writes SQLite's private B-tree cursor fields**: at
  `4ba3152`, `shim.c`'s `seek_author` does its own descent (moveToRoot / moveToChild / findCell) and sets `BtCursor`
  fields (`ix`, `info.nSize`, `info.nKey`, `curFlags`); `td_feed_ids` also clears `curFlags` / `info.nSize`. Same open
  question for Arjay as #296 / #317 / #318. Scored 257k at `4ba3152` (below the merged #460 row, footnote ᶜ); held open.
- **c-iouring-fajarreza-gif #302 reuses c-iouring-pavlyhalim #245's syscall layer**: `src/sys.h` (io_uring ABI/ring
  code, 415 lines) is byte-identical to #245's and `sha256.h` nearly so (credited in its README since `d7a2e70`);
  `server.c`, HTTP, JWT and the database code are new. Arjay ruled 2026-11-04: credited reuse is fine → merged at
  `87b9134`. Scored as submitted (128k at `87b9134`, 144k at `00d6c13`, 108k at `81d94f1`, 95k at `df2f032`, 115k at
  `4845c30`, 64k at `d7a2e70`, 71k at `1441393`).
- **java-nio-stohirov #303 (follow-up to #88) ports rust-iouring-kensac #264's SQLite layer**: `csrc/shim.c`'s B-tree
  helpers (open/layout/keyinfo/seek/count_likes/payload) and its checkpoint state machine closely follow #264's
  `shim.c` (credited in its README and the shim header); the Java io_uring server (FFM) is the author's own. Same
  building-on vs. copies question as #271. Scored as submitted (195k at `bf4ef5f`; it requires `exp`, fixing #88's
  flag); held open for Arjay, so #88's row (102k) stays.
- **swift-iouring-c2p-cmd #314 is a Swift port of rust-iouring-kensac #264** (credited in its README and PR):
  `Sources/CShim/shim.c` is #264's `csrc/shim.c` with only signature/cast changes; the liburing loop (C) and the Swift
  HTTP/JSON/JWT/record-decoder/feed code are new but follow #264's design closely. Open question for Arjay: credited
  reuse (ruling 9) vs. the copies rule for a translation. Scored as submitted (257k at `952fd62`); held open for Arjay.
- **c-iouring-le0nvfx #340 reuses c-iouring-pavlyhalim #245's B-tree helpers**: `src/btree_feed.h`
  (schema checks, KeyInfo setup, record decoder, likes range count, multi-key descent, feed plan) closely follows #245's
  `src/btree.h` with renamed identifiers; `server.c`, `ring.c`, the WAL shim VFS and the checkpoint thread are its own.
  Arjay ruled 2026-11-04 that reusing another entry's helpers is fine when the README credits it; `1d952d2` added the
  #245 credit (plus whitespace-only restores in the vendored stock sqlite3.c) → merged at `1d952d2`. Scored at
  `a0443a9` (195k); then at its merged follow-up #341 (`abcc24a`, 210k); now at follow-up #352 (`3e10490`, 220k, not
  merged yet).
- **c-iouring-Londopy #438 also writes through SQLite's B-tree API**: a new post or like is inserted with
  `sqlite3BtreeInsert` into the table and each of its indexes, with records built by the entry in SQLite's format and
  the constraints (body length, post exists, unique like) checked by its own code, inside SQLite's own transactions and
  WAL. Open question for Arjay: ruling 1 covers B-tree *reads* only (stock SQLite 3.54.1, no source patch, no private
  struct writes). `WRITES=sql` switches to prepared INSERTs. Scored as submitted (270k at `04f764d`); held open.
  The same author's **nexium-iouring-Londopy #465** writes the same way (230k at `4c525a4`); held open on the same
  question. Its compiler (`nx`) is built in `build.sh` from the author's repository at a pinned commit, starting from
  a ~9 MB generated-C seed that can't be reviewed line by line: also Arjay's call under rule 10.
- **zig-iouring-harshitkhandelwal208 #460 (follow-up to #454) reuses rust-iouring-kensac #264's SQLite shim**:
  `src/shim.c` (B-tree open/layout/seek/`td_count_likes` helpers and the checkpoint state machine) is adapted from
  #264's `csrc/shim.c`; the Zig server, HTTP, JSON and JWT code are the author's own. Arjay ruled 2026-11-04 that
  credited reuse is fine; the README says so plainly since `b118b95` → merged at `b118b95` (280k). Earlier runs:
  260k at `122da96`, 219k at `7c2ebfb`.
- **goose-iouring-anthknee #473 reuses goose-iouring-ahmadsh2007 #291's helpers (and through them #264's)**:
  `json.goose`, `jwt.goose`, `record.goose` and about half of `native/sqlite.c`
  (open, cursors, like counts, checkpoint thread, writes) match #291; the transport, database plan, HTTP, handlers,
  buffers, page cache and VFS shim are the author's own. Arjay ruled 2026-11-04 that reusing another entry's helpers
  is fine when the README credits it; the README credits #291 and #264 since `3c7cb6e` (same code as `63cc70f`) →
  merged at `3c7cb6e` (270k). Earlier run: 260k at `63cc70f`.
- **elisp-emacs-unorig-username #464 (follow-up to #444) closes every connection past the first 32**: it serves direct
  on :80, keeps 32 connections alive and answers everyone else with `Connection: close`, so nearly every request
  arrives on a new connection (1,235,237 dials for about 1.24 M requests in the scored hold; TCP connect time isn't
  part of request latency). Nothing detects the load test and it works for any client. Open question for Arjay
  (rules 7/9): is that an allowed way to serve direct? Scored as submitted (35k at `80e2dd4`); held open.
- **Reads can see uncommitted writes** in the same batch: Deno #119 (also serves a snapshot up to 20 ms stale), Zig #125.
- **start.sh restart loops** (the app restarts itself instead of letting systemd see a crash): Deno #119, c-epoll #64,
  c-iouring-raoz #26 (restarts after a signal exit), go-epoll-Antheurus #65 (worker 0 re-spawns dead workers).
- **Unchecksummed toolchain downloads in install/build**: Deno (curl | sh), Go #72, Haskell (ghcup), Swift, .NET SDK,
  rustup (#82, also writes /usr/local/bin wrappers), Zig (anyzig).
- Bash #89 builds SQL by string concatenation (quotes doubled) — works, fragile.
- c-iouring #112's README describes a different design than the code (THREADSAFE=2, per-write commit); it sheds load
  based on /proc/meminfo (c-iouring-raoz #26 also reads /proc/meminfo, server.c:1314; c-libco #121 reads it once to pick its process count). python-fastapi-granian #41 likewise reads the box-wide `/proc/self/net/sockstat` to send
  `Connection: close`; the load test reconnected ~4.5× per user even at 40k users (180k dials), with 0 errors.

## Crashes during probes that failed anyway

The app journal showed OOM kills only in probes that failed anyway: Rust #82 at 360k/480k, asm-nasm #86 at 200k/240k,
go-nethttp #99 at 57k, Haskell #104 at 58k, php-symfony #40 at 40k (FrankenPHP at 1.5 GB), rust-axum #17 at 160k/120k, go-nethttp-tbsvttr #18 at 80k, csharp-aspnetcore-andrexx #20 at 80k (.NET "Out of memory." abort), csharp-aspnetcore-maks-march #27 at 80k/70k (.NET `PAL_SEHException` abort past the fd limit, like F# ᵍ), cpp-eastl #32 at 320k, c-iouring-raoz #26 at
320k/240k/200k and in the 190k/181k 5-minute holds. Scored holds were all clean.
