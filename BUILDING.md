# Building digres

What digres needs, and how to build it: the debug build for
the tests, the release build for the benchmark, and the TSan
build. [`QUICKSTART.md`](QUICKSTART.md) has the short path,
from a fresh checkout to a query.

## Prerequisites

Developed on Ubuntu 24.04, aarch64. It also builds on x86_64,
and with GCC 15 (Ubuntu 26.10).

**`SETUP_NEW_MACHINE.sh`** starts from a new Ubuntu machine with
no checkout, a gcloud VM for one. Use Ubuntu 26.10, whose
`clang-format` is version 22, and a disk of 40 GB or more. Copy
the script there, and run it as yourself:

```
gcloud compute scp SETUP_NEW_MACHINE.sh NAME:
gcloud compute ssh NAME
./SETUP_NEW_MACHINE.sh
```

It asks for git's name and email. It makes an ssh key, prints
it, and waits until you add it to your GitHub account. Then it
clones digres into `~/p/digres`, runs `SETUP_UBUNTU_DEV.sh`, and
installs Claude Code.

**`./SETUP_UBUNTU_DEV.sh`** does all of this section on a
minimal Ubuntu machine. Each step is skipped once its result is
there, so it can be run again after a failure; `SRC=` sets where
it clones Janet, `~/p` by default. It does:

- **apt packages**: the list below, and `ca-certificates`.
- **Janet**: commit `86ca958e`, installed into `/usr/local`.
- **`PATH`**: `ext/pg18.6/install/bin` first, in `~/.profile`.

By hand, on Ubuntu:

```
sudo apt install build-essential cmake git wget flex bison python3 \
    clang-format libicu-dev \
    libsnappy-dev liblz4-dev libzstd-dev zlib1g-dev libbz2-dev \
    libreadline-dev libssl-dev openssl pkg-config bc \
    linux-tools-generic locales
sudo locale-gen de_DE.UTF-8 en_US.UTF-8
```

dg's tests set `lc_time` and `lc_numeric` to `de_DE.utf8`
and `en_US.utf8`. A minimal machine has only the C and POSIX
locales, so `locale-gen` makes these two.

`clang-format` must be version 22, which Ubuntu 26.10 has. On
an older Ubuntu, install `clang-format-22` from apt.llvm.org,
and put it on `PATH` as `clang-format`. Other versions lay out
some code differently, so `make format` stops on them.

`libssl-dev` is OpenSSL, which digres always links for TLS.
`wget` downloads `ext/`'s sources. `libsnappy-dev` to
`libbz2-dev` are RocksDB's compression libraries.
`libreadline-dev` and `pkg-config` are for building PostgreSQL
18.6, `openssl` for the certificates its TLS tests make, `bc`
for `bench/micro/colcursor.sh`. No package holds PostgreSQL or
RocksDB: `ext/` builds both, with the server, `psql`,
`pgbench` and `libpq`.

- **`ext/`: PostgreSQL 18.6 and RocksDB**, downloaded with
  `wget` and built there by `make` the first time
  ([`ext/Makefile`](ext/Makefile)); `make -j4 ext` builds them
  alone. Both take a while, once.
  - `ext/pg18.6`, PostgreSQL 18.6, the version digres forked,
    built in its source tree with OpenSSL and installed into
    its `install/`, optimized, with no `--enable-cassert`.
    pgregress, the isolation specs and the regression suite run
    its `psql`, `pg_regress` and isolation tester; its `psql`
    tests digres's TLS (`dg/test/tls.sh`); the benchmark compares
    digres with its server
    ([`bench/README.md`](bench/README.md#1-rules-for-every-run)
    §1).
    `PG18_SRC` names another tree.
  - `ext/rocksdb-11.13.2`, RocksDB, static: `release/`,
    `-O3 -DNDEBUG`, which the debug and release builds both link,
    and `tsan/`, built by `make tsan`. `ext/ext.mk` names the
    version; a new one is a new directory.
- **Janet**, for `sm/rel`, which embeds its interpreter: built
  from source and installed into `/usr/local`, where
  `sm/rel/Makefile` looks for `janet.h` and `libjanet`. The
  tests run on 1.43.0-dev, commit `86ca958e`.

  ```
  git clone https://github.com/janet-lang/janet.git
  cd janet && git checkout 86ca958e
  make -j4 && sudo make install && sudo ldconfig
  ```
- **`psql` and `pgbench`**, `ext/pg18.6`'s: digres serves
  PostgreSQL's own clients. Put them on `PATH` by hand: `export
  PATH=$HOME/p/digres/ext/pg18.6/install/bin:$PATH`, in
  `~/.profile` to keep it ([`RUNNING.md`](RUNNING.md)). dg's
  tests put them first themselves.

## Building

From the top, as each part's own Makefile is driven by the
one there (`Makefile`):

```
export DEBUG=1; make -j4    # debug: dg/build/digres
unset DEBUG; make -j4       # release: dg/build/digres-release
make -j4 tsan               # dg/build/digres-tsan, and its tests
make format                 # clang-format 22 on ty, sm, sq and aa
make clean
```

| Part | Debug, `DEBUG=1 make -j4` | Release, `make -j4` |
| --- | --- | --- |
| dg | `dg/build/digres`, `-O1 -g`, with `Assert()` | `dg/build/digres-release`, `-O2 -DNDEBUG` |
| sm | `sm/build/libsm.a`, `-O1 -g`, with `assert()` | `sm/build/release/libsm.a`, `-O3 -DNDEBUG` |
| aa | `aa/build/libaa.a`, `-O1 -g`, with `assert()` | `aa/build/release/libaa.a`, `-O3 -DNDEBUG` |
| sq | `sq/build/libsq.a`, `-O1 -g`, with `assert()` | `sq/build/libsq-release.a`, `-O2 -DNDEBUG` |
| ty | `ty/build/libty.a`, `-O1 -g` | `ty/build/libty-release.a`, `-O2 -DNDEBUG` |
| RocksDB 11.13.2 | `ext/`'s, `-O3 -DNDEBUG`, static | the same |
| For | the tests, and running by hand | the benchmark |

The debug build is `-O1`, not `-O0`: the tests of fx and dg run
two to ten times faster, and the assertions stay on. In a
debugger some variables show as optimized out. To step through a
part, build it with `OPTFLAGS="-O0 -g"` (`OPT="-O0 -g"` for dg
and sq) on the `make` line.

The TSan build, `dg/build/digres-tsan`, is digres under the
thread sanitizer, sm and RocksDB instrumented with it: for
changes to threads, latches, locks or shared state.

- **`make clean` keeps `ext/`**: it is outside every `build/`.
  `make -C ext clean` removes it, and the next `make` downloads
  and builds it again.
- **`digres --build` says how a binary was built**: the flags
  of digres, sq and sm, and which RocksDB it links. A release
  build shows `-DNDEBUG` on each, and RocksDB `static`.
- **Flags are not tracked** by the make of dg and sq: after
  changing them, delete `dg/build/rel` and `sq/build/rel` before
  building the release again.
- **An x86-64 build is for x86-64-v3**, whatever the compiler's
  default: [`arch.mk`](arch.mk) adds `-march=x86-64-v3` to every
  compile of ty, sm, sq, aa, dg and RocksDB. It needs AVX2, FMA
  and BMI2. Every Intel Xeon since 2020 has them, from Cooper
  Lake to Xeon 6, its E-cores included; so does every AMD EPYC
  since Zen 2. An older chip, such as a Xeon E5 v2, stops with
  an illegal instruction. An aarch64 build keeps the compiler's
  default. `ext/`'s PostgreSQL is not built with it: digres does
  not link it.
- **A part alone** builds in its own directory, as
  `make -C sm/sm1 -j4`, `DEBUG=1` or not.
- **`make format`** before a commit. dg is formatted by the
  lines a change touches ([`dg/CODE.md`](dg/CODE.md#8-style) §8).

## Limits of a debug build

- **A debug build has smaller limits for the Column Store**, so
  that the tests reach a seal, an RG compaction, an elimination
  and a second annex file with a few thousand rows. The table
  gives every limit of the Column Store
  ([`sm/COLSTORE.md`](sm/COLSTORE.md) §3, §7). A limit marked
  "the same" does not change with the build.

| Limit | Debug (`DEBUG=1`) | Release | Where |
| --- | --- | --- | --- |
| the rows of a row group | 1,000 | 10,000 | `sm3::rg_default_rows` |
| the most rows of a row group a test may set or a CG writer can write | 1,024 | 10,000 | `TY_CHUNK_ITEM_MAX`, `ty/include/ty_chunk.h`; `sm3::rg_max_rows` |
| the most rows a CG reader accepts with its build's magic | 10,000 | 10,000 | `TY_CHUNK_READ_MAX`, `ty/include/ty_chunk.h` |
| the bytes of a row group's values in place, before encoding | 1 MB | 128 MB | `sm3::rg_default_bytes` |
| the bytes in all of a row group: in place, and each annexed value's length | 16 MB | 4 GB | `sm3::rg_default_total_bytes` |
| the bytes of an annex file, its header not counted | 4 MB | 1 GB | `sm2::annex_file_bytes` |
| the longest value a CG holds in place; a longer one goes to the annex | 2,048 bytes, the same | 2,048 bytes | `sm3::col_max_value` |
| the longest value an annex holds | 1 GB, the same | 1 GB | `sm2::annex_max_value` |
| the min and max of a CG's zonemap, cut to | 32 bytes, the same | 32 bytes | `sm2::cg_minmax_max` |
| an exact filter, its keys in all at most; past it, a bloom filter | 4 KB, the same | 4 KB | `exact_max`, `ty/src/chunk.cc` |
| the markers that queue a fold into the validmap | 1% of the rows of a row group: 10 | 1%: 100 | `sealer_count_marks`, `sm3/src/colstore/sealer.cc` |
| the dead rows that queue an RG compaction | a fifth of the rows of a row group: 200 | a fifth: 2,000 | the same |
| the live rows under which a version is eliminated | half of version 0's rows | the same | `rg_plan`, `sm3/src/colstore/sealer.cc` |
| the versions of a row group | 0 to 3, the same | 0 to 3 | `sm1::fileset_last_ver` |
| the magic number of a CG file | `TYCD` | `TYC1` | `ty/src/chunk.cc` |
| the magic number of an annex file | `SAXD` | `SAX1` | `sm2/src/col/annex.cc` |

- **A test can set the three limits of a row group** for its
  catalog through `sm_set_rg_rows`, `sm_set_rg_bytes` and
  `sm_set_rg_total_bytes`. A `.rel` test can set rows and bytes
  in place with `set-rg-rows` and `set-rg-bytes`. The row
  limit depends on the build, as shown in the table. Either
  byte limit can go up to its release default in both builds.

- **The two builds do not share column store files.** Each CG
  file and each annex file has a magic number of its build:
  `TYC1` and `SAX1` from a release build, `TYCD` and `SAXD` from
  a debug build. A build that reads a file of the other build
  fails with `SM_ERR_CORRUPT`, "file made by a debug build" or
  "file made by a release build". So use a data directory with
  one build only.
