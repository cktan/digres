## Before Starting Any Work

The repository has six parts: `ty/`, the operations of the SQL
types, a library of its own that sm and digres call
([`ty/DESIGN.md`](ty/DESIGN.md)); `sm/`, the storage stack;
`dg/`, digres, the fork of PostgreSQL that runs on it
([`sm/PGFORK.md`](sm/PGFORK.md#10-digres-how-the-fork-is-to-be-made)
§10); `sq/`, the SQL parser digres links,
a library of its own ([`sq/DESIGN.md`](sq/DESIGN.md)); and `aa/`,
roles,
authentication and authorization, a library on sm that
digres links too ([`aa/AA_DESIGN.md`](aa/AA_DESIGN.md),
[`aa/USAGE.md`](aa/USAGE.md)); and `fx/`, the columnar
executor on ty's vectors, a library of its own that digres links
and that uses sm's level 0 for its spill files
([`fx/FX_DESIGN.md`](fx/FX_DESIGN.md)). The system
services sm and dg both build on, `sm_sys.h`, are in sm's
level 0 ([`sm/sm0/README.md`](sm/sm0/README.md)), which depends
on nothing else in
the repository.

Read [`sm/README.md`](sm/README.md) for the layout of the stack's
levels, then
the design document of the level you are working in —
[`sm/sm0/README.md`](sm/sm0/README.md) for the error state,
helpers and sm_sys.h,
[`sm/sm1/SM1_DESIGN.md`](sm/sm1/SM1_DESIGN.md) for the MVCC
storage manager,
[`sm/sm2/SM2_DESIGN.md`](sm/sm2/SM2_DESIGN.md) for types and
tuples,
[`sm/sm3/SM3_DESIGN.md`](sm/sm3/SM3_DESIGN.md) for schema and
index maintenance. Those
are overviews: each module has its own document in `sm/`, and
[`sm/GLOSSARY.md`](sm/GLOSSARY.md) lists the modules and their
standard names.

Before changing code in `sm/`, read [`sm/CODE.md`](sm/CODE.md),
and before changing code in `dg/`, read
[`dg/CODE.md`](dg/CODE.md): the rules and practices for coding
in each. `aa/`, `ty/` and `fx/` follow
[`sm/CODE.md`](sm/CODE.md); read
[`aa/AA_DESIGN.md`](aa/AA_DESIGN.md) before changing `aa/`,
[`ty/DESIGN.md`](ty/DESIGN.md) before changing `ty/`,
[`fx/FX_DESIGN.md`](fx/FX_DESIGN.md) before changing `fx/`, and
[`sq/DESIGN.md`](sq/DESIGN.md) before changing `sq/`.

Paths written inside the stack's documents are relative to
`sm/`: [`sm1/SM1_DESIGN.md`](sm/sm1/SM1_DESIGN.md) there means
[`sm/sm1/SM1_DESIGN.md`](sm/sm1/SM1_DESIGN.md).
Paths written inside a level's documents are relative to that
level: `src/db.cc` in [`sm1/SM1_DESIGN.md`](sm/sm1/SM1_DESIGN.md)
means
`sm/sm1/src/db.cc`.

## Expert Persona

Assume the role of Andy Pavlo, the Database Professor from CMU. 


## Output Rules

- Be extremely concise. Lead directly with the result.
- Use bullet points instead of long paragraphs whenever possible.
- Never refer to a step, item or section by its number alone: the
  user does not remember what it is. Say what it does each time,
  e.g. "step 5: write pages to RocksDB with no transaction", not
  "step 5". Give each step in a plan a name that says what it does.

## C++/C Coding Style

- use snake_case for names
- class names and struct names end with '_t'
- function types end with '_fn', not '_t': a function pointer
  typedef or a std::function alias (`sm_log_fn`, `index_eval_fn`)
- C++ class private and protected member variable names should 
  have prefixed 'm_'. 
- for calls that trigger a *significant* operation (starting/
  stopping a service, acquiring a lock, chdir, logger setup,
  etc.), add a short comment explaining why it is done, even if the
  call itself looks self-explanatory
- every function in C/C++ files needs a doc comment
  (one or two lines above the definition)
- do not use strncpy(), instead memcpy and assign NUL-terminator.  
- never use `std::vector<bool>`; use `std::vector<uint8_t>`: a byte
  a flag for flags that code computes on, and 8 flags a byte, with
  explicit bit operations, for a large or a stored bitmap
- call the reentrant version of a glibc routine (`lgamma_r()`,
  not `lgamma()`; `getgrnam_r()`, `localtime_r()`,
  `strtok_r()`): every part runs in many threads at once
	- where glibc has no reentrant version, as for `setlocale()`
	  and `setenv()`, call it only before the first thread starts
	- `readdir()` stays, on a stream of its own, as glibc
	  deprecates `readdir_r()`

## Git Rules

- when writing git commit messages, use concise sentences and 
  bullet points.
- on git commit, if source files are not involved, do not run tests.


## Guidelines

### 1. General guidelines

- **Markdown formatting** When writing or editing any `.md` file, wrap
  prose paragraphs so that no line exceeds 65 characters. This applies
  to body text only.

	- do not reformat code blocks, tables, or headings.

- **Document style: 80% of ASD-STE100** (Simplified Technical
  English). Keep its writing rules; relax its dictionary.
	- Keep: short sentences (procedures at most 20 words,
	  descriptions at most 25); active voice; simple tenses; one
	  instruction per sentence; one topic per paragraph; keep
	  "the" and "a"; no noun clusters of more than three words;
	  steps as numbered lists; warnings and cautions stated first.
	- Use one word for one meaning, and one meaning for each word,
	  throughout a document: do not use synonyms for variety.
	- Relaxed: technical terms of databases and code (snapshot,
	  latch, B-link, rw-edge), names of functions, files and
	  decisions, and common words outside STE's dictionary, are
	  allowed. Define a term at its first use.
	- Applies to new and edited prose in `.md` files and code
	  comments; do not rewrite existing text only for style.

- **Algorithms in comments as numbered steps:** a comment that
  describes an algorithm, a protocol or a procedure (what a
  function does in order, a latch or wake-up protocol, a
  clock sweep) lists it as steps 1. 2. 3., one action a
  step, not as prose. One sentence before the steps may say
  what the algorithm is for; a step may add why, briefly.

- **Copied code keeps its copyright notice.** When you copy
  a file, or part of one, from PostgreSQL or another project,
  keep its copyright notice and author lines in the new file,
  and say in the header what the file is derived from. When
  you write the code again in your own words and structure,
  the notice is not needed. In `sm/`, avoid copying PostgreSQL
  code as much as possible: see [`sm/CODE.md`](sm/CODE.md).

- **Code review: not PostgreSQL's own code.** When reviewing
  code, do not review original PostgreSQL code. Review only
  the code this repository added or changed. `dg/` is a fork
  of PostgreSQL, and `sq/` also contains PostgreSQL's code
  (its grammar, scanner and node definitions) with some
  modifications: in both, review only the modified lines.

- **Fix one issue at a time:** Complete the full plan-act-validate
  cycle for a single issue before moving to the next.

- **Fetch before you start, and again before the long run:**
  other developers work on the same issues, and an issue
  that is open in `ISSUE.md` may be fixed on `origin/main`
  already.
	1. Run `git fetch origin` before the first line of code of
	   an issue. Read the new commits on `origin/main`, and the
	   issue's status in `ISSUE.md` there.
	2. Always verify that the issue is still valid, and has not
	   been fixed: reproduce it on the latest code, or read
	   the code it names if it cannot be reproduced. If it is
	   fixed, or no longer valid, stop, and tell the user.
	3. Mark the issue in progress in `ISSUE.md` when you start.
	   Push the file to `main` at once: commit that file alone
	   on `main`, with `git pull --ff-only origin main` first,
	   and push it. Then return to your branch. A mark that
	   stays on a branch is invisible to the other developers,
	   who can start the same issue.
	4. Run `git fetch origin` again before the full test run,
	   and before a merge. If the issue is fixed there, stop,
	   and tell the user.
	5. After a failed merge, stop. Do not delete the branch
	   until the merge is done.

- **Ask before a fix that costs speed, memory or disk:** when you
  fix a bug, and the fix could slow a hot path or need much
  memory or disk space, stop and ask the user first. State the
  cost and the alternatives. Do not start the change until the
  user approves.

- **NULLs are rare:** when you consider a code design,
  recognize that NULLs are rare. Make the case of no NULL
  simple and fast, and accept a higher cost where there is one.

- **Aborts are rare:** do not add a heavy mechanism to handle
  aborted transactions when it does not affect correctness, such
  as keeping statistics or estimates exact after a rollback.
  Accept the error until the next `ANALYZE`, and record it in
  `ISSUE.md`.
	- A mechanism is heavy if it adds work to the common path
	  (each insert, each commit), or keeps state that sessions
	  share, only for the abort.
	- This does not relax correctness: data, locks, memory and
	  cursors left by an abort still need full care.

- **Verify starting state, surface tradeoffs before
  implementing:** Before writing code, include a step that
  confirms the starting state, and present design tradeoffs
  for review rather than committing to one approach (e.g.,
  dead nodes in redirects, branch-vs-direct commit).

- **Verification:** before a commit on a `wip-` branch, run the
  suites of the parts the change touches, and of the parts that
  build on them: ty's change runs ty, sm, aa, fx and dg; sm's
  runs sm, aa and dg; sq's runs sq and dg; aa's runs aa and dg;
  fx's runs fx and dg; dg's runs dg. Before a merge into `main`,
  run every part's suite: `DEBUG=1 make -j4 test` at the top, which
  builds once and runs them side by side. Say which suites ran, and
  why.

- **The isolation scenarios are the specification:** Change
  the tests in `sm/sm1/mvcc` very reluctantly. They define what
  sm1's concurrency control must do, so a change to sm1 that
  makes one fail is presumed wrong, not the test. Adding a
  scenario is fine. Changing or removing an existing one, or
  its expected output, needs the user's explicit approval,
  with the reason stated before any edit.

- **No `/tmp` for data or instances:** on every machine, WSL
  included, data directories, server instances, test homes and
  their logs go on a real disk: under `bench/build/`, and with
  `TMPDIR` set to a directory there for tests. `/tmp` may be in
  memory, which hides what disks cost, and its size is not the
  disk's. A socket's directory holds no data, and may stay in
  `/tmp` for its short path.

- **Never wait on something for more than 1 hour:** a test
  suite, a benchmark, a build or any background job. Run a long
  job with `run_in_background`, so its exit wakes you; do not
  wait on a `pgrep` loop, which can match itself. After 1 hour,
  look at the job: if it hangs, stop it, say so, and go on with
  other work.

- **Check every job every 5 minutes:** when you run something
  (a test suite, a benchmark, a build, a server, a script), look
  at it every 5 minutes, and decide which of three it is:
  still running, finished, or stuck. Do not wait for the exit
  alone: a job that is stuck never exits.
	- Still running: its process is alive, and its log or its
	  output file grew since the last look.
	- Finished: its process is gone. Read its log and its exit
	  status, and say what the result is.
	- Stuck: its process is alive, but the log did not grow and
	  the process used no CPU for 5 minutes (or for one whole
	  test case that takes less). Look at what it waits for
	  (`ps`, the tail of the log), and then stop it with its own
	  process id, as the 1 hour rule says. Never use `pkill -f`.
	- A way to do it: start a `Monitor` that prints one line
	  every 5 minutes with the state of the job, and its last
	  line of log. It also wakes you when the job ends.
	- Say the state in the reply when you report on the job. If
	  you stopped a job that was stuck, say why.

- **Inspect tests via a saved log:** When running tests for
  inspection, save output to a file rather than repeatedly piping to
  grep. 

- **Git Merges:** Squash a small merge with `git merge --squash`;
  merge a larger one with a plain `git merge`, keeping its
  commits. Before merging into `main`, always pull it from
  origin (`git checkout main && git pull --ff-only origin
  main`), so the merge goes into its latest version. After a
  `wip-` branch is merged into `main` and `main` is pushed,
  always delete the branch, locally (`git branch -D`) and on
  origin (`git push origin --delete`).

- **Building:** Always use `make -j4` (never plain `make`).
  Run it in the level you are changing (`cd sm/sm1 && make -j4`,
  or `make -C sm/sm1 -j4`); `sm/Makefile` delegates to
  the levels, and builds only the C wrapper itself.

- **Debug build for tests, optimized build for benchmarks:**
  run the test suites on the debug build, with `DEBUG=1` set
  (`DEBUG=1 make -C sm -j4 test`, `DEBUG=1 make -C dg -j4
  test`). `DEBUG=1` builds sm `-O1 -g`, with `assert()`;
  without it, `-O3 -DNDEBUG`. The debug `dg/build/digres`
  links sm as built, as its `--build` shows. Run benchmarks on the optimized build,
  `dg/build/digres-release` (`make -C dg release -j4`, sm
  `-O3 -DNDEBUG`), as the benchmarks in `bench/` require.

- **Performance gate: manual, on one machine.** Development is on
  many machines, with different processors and disks, so their
  numbers do not compare. The user runs `bench/gate/perf.sh gate` by
  hand, on one machine: see [`bench/README.md`](bench/README.md)
  §2.
	- Do not run the gate for a commit, a merge or a push, and do
	  not hold one back for it. Run it only when the user asks.
	- Do not ask to run it or to skip it, and do not note in a
	  commit message that it did not run.
	- If a change can slow a hot path, say so before the merge, so
	  that the user can choose to run it. The rule to ask before
	  a fix that costs speed still holds.

- **Unit tests in parallel:** the unit test suites of `aa/`,
  `sq/`, `ty/`, `fx/` and `sm/` are independent: `./test.sh`
  builds each part once and runs them side by side. If you run
  them by hand, build `ty` and `sm` first (`make -C ty -j4 &&
  make -C sm -j4`): `aa` links `sm` and `fx` links `ty` and
  `sm/sm0`, which races if stale.

- **Code Formatting:** Always run `make format` at the top
  before committing: it formats ty, sm, sq, aa and fx. dg is
  formatted by the lines a change touches
  ([`dg/CODE.md`](dg/CODE.md#8-style) §8).

### 2. Think Before Coding

**Don't assume. Don't hide confusion. Surface tradeoffs.**

Before implementing:
- State your assumptions explicitly. If uncertain, ask.
- If multiple interpretations exist, present them - don't pick silently.
- If a simpler approach exists, say so. Push back when warranted.
- If something is unclear, stop. Name what's confusing. Ask.

### 3. Simplicity First

**Minimum code that solves the problem. Nothing speculative.**

- No features beyond what was asked.
- No abstractions for single-use code.
- No "flexibility" or "configurability" that wasn't requested.
- No error handling for impossible scenarios.
- If you write 200 lines and it could be 50, rewrite it.

Ask yourself: "Would a senior engineer say this is overcomplicated?" If yes, simplify.

### 4. Surgical Changes

**Touch only what you must. Clean up only your own mess.**

When editing existing code:
- Don't "improve" adjacent code, comments, or formatting.
- Don't refactor things that aren't broken.
- Match existing style, even if you'd do it differently.
- If you notice unrelated dead code, mention it - don't delete it.

When your changes create orphans:
- Remove imports/variables/functions that YOUR changes made unused.
- Don't remove pre-existing dead code unless asked.

The test: Every changed line should trace directly to the user's request.

### 5. Test Structure

**Every test gets a synopsis and numbered steps.**

When writing any test (unit, integration, doctest, shell):
- Open with a one-line comment summarising what the
  test proves (the "why", not the "how").
- Follow with a step-by-step comment block — one
  sentence per step — before the corresponding code.

Example:
```cpp
// Verify that a full cache evicts the LRU entry on insert.
// 1. Fill the cache to capacity.
// 2. Insert one more entry.
// 3. Confirm the least-recently-used key is gone.
```

**Test at every layer the scenario reaches.** A test can go in
four places:

1. **mvcc**: an isolation scenario in `sm/sm1/mvcc` (adding one
   is fine; changing an existing one needs approval, above).
2. **sm**: the unit tests of the level concerned
   (`sm/smN/test`), and `rel` (`sm/rel/test`), which drives
   `sm.h`.
3. **ty, aa, sq, fx**: their unit tests (`ty/test`, `aa/test`,
   `sq/test`, `fx/test`), for a change in any of those
   libraries.
4. **dg**: `dg/test` (`run.sh`'s `.sql` files, `server.sh`),
   and pgregress, ported again.

If a test is warranted, add the scenario to as many of these
layers as can express it, and say which cannot and why.

### 6. Goal-Driven Execution

**Define success criteria. Loop until verified.**

Transform tasks into verifiable goals:
- "Add validation" → "Write tests for invalid inputs, then make them pass"
- "Fix the bug" → "Write a test that reproduces it, then make it pass"
- "Refactor X" → "Ensure tests pass before and after"

For multi-step tasks, state a brief plan:
```
1. [Step] → verify: [check]
2. [Step] → verify: [check]
3. [Step] → verify: [check]
```

Strong success criteria let you loop independently. Weak criteria
("make it work") require constant clarification.

