# GUC plan: settings by who writes them and who reads them

This plan moves the GUC variables into the control blocks
([`CODE.md`](CODE.md) §3, `src/include/utils/control_block.h`).
It moves a variable only when a change needs it. It never moves
all of them in one operation.

## 1. State today

- The build has 210 settings: 12 `INTERNAL`, 23 `POSTMASTER`,
  39 `SIGHUP`, 3 `BACKEND`, 2 `SU_BACKEND`, 29 `SUSET` and 102
  `USERSET`.
- Each thread builds its own table and variables with
  `InitializeGUCOptions()`.
- A new session gets its spawner's non-default settings as text
  (`write_nondefault_variables_to()` and
  `read_nondefault_variables_from()`).
- Each session re-reads the config file on `INTERRUPT_RELOAD`
  (`ProcessConfigFile()` in `postgres.c`). The postmaster
  signals the sessions to do so.
- The `POSTMASTER` settings are in `pcb_t`, or in
  `postmaster_tcb_t` if only the main thread reads them
  (`publish_postmaster_settings()` in `guc_tables.c`). The
  `INTERNAL` settings have no field: the build fixes them.
- The six file-logger settings are in `logfile_state_t`, in
  `shmem_t`, guarded by `shmem->log.mutex`
  (`log_file_settings()`).

## 2. The three groups

| Group | Block | Who writes | Who reads |
|---|---|---|---|
| 1 | `pcb`, or `postmaster_tcb` if only the postmaster reads it | the postmaster | the postmaster; any thread, for a constant |
| 2 | `shmem` | the postmaster, on a reload | the postmaster and the other threads |
| 3 | `tcb`, in `tcb->guc` | each thread | that thread alone |

- **Group 1** is what the postmaster reads and writes. A
  constant, fixed after startup, may be read by other threads.
- **Group 2** changes after the first thread starts. It lives
  in `shmem_t`, which already holds such state (the TLS
  context, the roles). Guard each member with an atomic, or
  with an immutable snapshot, a `std::shared_ptr<const T>`,
  that the postmaster swaps under a mutex. A reader copies the
  pointer under the mutex and cannot change what it points to.
  Only the function that publishes the settings swaps the
  pointer, so the types keep the postmaster the only writer.
- **Group 3** is every setting a session can `SET`. It lives
  in a `tcb->guc` struct, one field for each variable.
- **Classify by reader, not by context.** A `SIGHUP` setting
  goes to group 1 if only the postmaster reads it. It goes to
  group 2 if a session reads it.

### 2.1 Where each setting goes

| Group | Settings |
|---|---|
| 1 | The 23 `POSTMASTER` and 11 `INTERNAL` settings (done). The `SIGHUP` settings only the postmaster reads: `ssl_ca_file`, `ssl_cert_file`, `ssl_crl_dir`, `ssl_crl_file`, `ssl_dh_params_file`, `ssl_key_file`, `ssl_groups`, `ssl_min_protocol_version`, `ssl_max_protocol_version`, `ssl_passphrase_command`, `ssl_passphrase_command_supports_reload`, `send_abort_for_crash`, `send_abort_for_kill`. |
| 2 | `log_line_prefix`, `syslog_facility`, `syslog_ident`, `syslog_sequence_numbers`, `syslog_split_messages` (`elog.c` reads them in every thread). The six file-logger settings (done: in `logfile_state_t`, under `log.mutex`). `ssl`, `log_hostname`, `authentication_timeout`, `allow_alter_system`, `oauth_validator_libraries`. |
| 3 | The 105 `USERSET`, 31 `SUSET`, 2 `BACKEND` and 2 `SU_BACKEND` settings. `log_connections`, `log_disconnections`, `post_auth_delay` and `ignore_system_indexes` are here because the session reads them at connect or disconnect. |
| No reader found | `ssl_ciphers`, `ssl_prefer_server_ciphers`, `ssl_tls13_ciphers`, `krb_server_keyfile`, `krb_caseins_users`, `gss_accept_delegation`, `pre_auth_delay`. They are compiled out, not removed ([`CODE.md`](CODE.md) §7): keep them, in group 1. |

- The `SIGHUP` and `BACKEND` rows come from a search for
  readers. Check each setting again when it moves.
  `authentication_timeout`, for one, is read in `postinit.c`
  and in `be-secure-openssl.c`.

## 3. Why this is correct

- **Group 1 has no data race.** The postmaster writes a
  constant before it starts a thread. The creation of a thread
  orders that write before every read in it.
- **Group 2 is safe because of its guard.** The postmaster
  rewrites it while threads read it. An atomic covers one
  value. A snapshot covers a set that must agree, such as the
  `ssl_*` settings.
- **Group 3 matches PostgreSQL.** A forked backend inherits the
  postmaster's GUC state, with its source and `reset_val`. A
  thread that starts with a copy of its spawner's settings
  does the same.
- **The copy runs in the spawner's thread, before the child
  starts.** If the child read the postmaster's block from its
  own thread, it would race with a reload. A reload and a
  spawn run in the postmaster's thread, so a child sees the
  old settings or the new ones, never a mix.
  `session_thread_start()` works this way today.
- **A session needs no reload.** A `SIGHUP` setting cannot be
  `SET` by a session, so its own copy only repeats the
  postmaster's. A `USERSET` or `SUSET` setting is private to
  the session once it is set.

## 4. Behavior changes

- A reload no longer reaches a running session. Only a new
  connection sees the new defaults.
- `RESET` returns a setting to its value at session start.
- `SHOW` of a group 1 or group 2 setting in a session shows
  the value at session start.
- `pg_reload_conf()` still works, but it acts on the postmaster
  only. `pg_conf_load_time` and `pg_file_settings` become
  simpler, as only the postmaster applies the file.
- A thread that digres did not start (`session_thread_adopt()`,
  sm's index builders) has no spawner. It keeps the compiled-in
  defaults, as now.
- Record these changes in `DG-vs-PG.md`.

## 5. How a variable moves

The text copy at thread start stays, for every setting, moved
or not. This keeps one variable's move small.

1. Add the field to the right block, with a comment that names
   the file where the variable was defined.
   - **The field must start with the variable's value.** Copy
     the initializer of the old variable to the field. Never
     leave a field at zero, and never relax `check_GUC_init()`
     to accept zero.
   - A variable that began as

         static int xxxx = 1000;

     becomes a field with the same initializer:

         struct tcb_guc_t {
           ...
           int xxxx = 1000;
           ...
         };

     A `shmem_t` or `pcb_t` field follows the same rule.
   - The old variable may have no initializer. Then the field
     needs none, as C++ zeroes it. In that case, check that
     the boot value in the table is zero too.
   - The initial value of the field must equal the boot value
     in the table, for every type, enums too. The assertion in
     `check_GUC_init()` then holds without change.
   - **A string setting's field is a `std::string`**, in any
     block. A NULL boot value is `""`, as the field cannot be
     NULL. Read it with `.c_str()`, and test `.empty()` where
     the code tested for NULL. Never pass the `std::string`
     itself to a `%s`: g++ accepts it through `...`.
   - The table entry of a string setting is a
     `guc_string_var_t` (`guc_tables.h`) over a `std::string`.
     guc.c sets the field on each change; `reset_val` and the
     stack keep copies of their own
     (`src/backend/utils/misc/README`). No string setting has
     a `char *` variable: a file-scope variable and a custom
     setting (`DefineCustomStringVariable()`) are a
     `std::string` too, and a placeholder owns its value.
   - A string setting's check hook takes the new value as a
     `std::string &` and may change it; its assign hook takes a
     `const std::string &`. A NULL value is `""` to a hook:
     where a hook tested NULL, it tests `newval.empty()` and
     `source == PGC_S_DEFAULT`.
2. Bind the table entry. For group 3,
   `build_guc_variables()` sets the entry's `variable` pointer
   to `&tcb->guc.name` as it builds the thread's table.
   `tcb_init()` runs first, and the table lives as long as the
   `tcb`.
3. Change the read sites to read the field.
4. Remove the old `thread_local` variable, and its `extern`.
5. Run the test suite.

- A group 2 variable moves with the same steps, but its field
  is in `shmem_t` and it needs no table binding. The
  postmaster copies it from its GUC variable into `shmem` with a
  `publish_*()` function, at start and on each reload, and
  every reader reads `shmem`.
- The copy of the whole block, with the table metadata (source,
  `scontext`, `srole`, `reset_val` and the non-default list),
  would replace the text copy. It is possible only after every
  group 3 variable has moved. Decide then whether it is worth
  doing.
- Moving a group 3 variable adds a load of the `tcb` pointer
  on each read. Ask before you move a variable the planner or
  the executor reads in a hot loop ([`CLAUDE.md`](../CLAUDE.md)).

## 6. Steps

1. **Confirm the starting state.**
   - Run `DEBUG=1 make -C dg -j4 test` and save the log.
   - Check that every caller of `InitializeGUCOptions()` has a
     `tcb` first: `session_thread_main()`,
     `session_thread_adopt()`, `parse_tool.c` and the
     postmaster.
2. **Add an empty `tcb->guc` and the binding.** No variable
   moves yet.
3. **Move a variable when a change needs it**, as section 5
   says. Start with the first setting a change touches.
4. **Stop the sessions reloading, only when the gate below is
   met.**
   - **Gate:** every `SIGHUP` setting that a session reads is
     in `shmem` (group 2) and read from there. Until then a
     session must keep reloading. Without the gate, a session
     keeps the old value of a setting for its whole life:
     after `allow_alter_system = off`, a held session could
     still run `ALTER SYSTEM`, and `log_line_prefix` would stay
     old.
   - **Check the gate with the compiler:** make the variable of
     each `SIGHUP` setting `static` in `guc_tables.c`, as the
     `POSTMASTER` ones are. A file that still names it fails to
     build.
   - Remove the `INTERRUPT_RELOAD` handler and the
     `ConfigReloadPending` check in `postgres.c`.
   - Remove `SignalChildren(SIGHUP)` in `postmaster.c`.
   - Remove the code in `ProcessConfigFileInternal()` that
     skips the load time in a session thread.
   - Add a test: a held session keeps the old value of a
     `USERSET` setting after a reload, and a new session gets
     the new one. Add a second test: after
     `allow_alter_system = off` and a reload, a held session
     cannot run `ALTER SYSTEM`. Add both to `dg/test` and
     `server.sh`.
   - Change the `server.sh` check that expects the same load
     time in a held session and a new one.
5. **Update the documents once**: [`CODE.md`](CODE.md) §3, the
   header of `control_block.h`, [`WORKNOTE.md`](WORKNOTE.md),
   `DG-vs-PG.md` and `src/backend/utils/misc/README`.

## 7. Order

- Moving the group 2 settings comes before the stop of session
  reloads, not after. The stop is the last code step.
- The group 2 settings to move before the gate: `ssl`,
  `log_hostname`, `log_line_prefix`, `syslog_facility`,
  `syslog_ident`, `syslog_sequence_numbers`,
  `syslog_split_messages`, `authentication_timeout`,
  `allow_alter_system` and `oauth_validator_libraries`. The
  six file-logger settings are read from `shmem` under
  `log.mutex` already, so they do not block the gate.

## 8. Target: three settings a day

- **Why:** so we can remove SIGHUP from the connection threads.
  A session may stop reloading only when no `SIGHUP` setting
  it reads is still its own copy. Each setting moved to
  `shmem` brings that day closer.
- **Rate:** move three settings a day, each by section 5, each
  with its own test run and its own commit.
- **Order:** by reader, so one day touches few files. Settings
  that `elog.c` reads go together.
- **Finish:** the day after the last group 2 setting moves, stop
  the session reloads (step 4 of section 6), which needs the
  gate.
- **Group 3:** the same rate applies after that, in the order
  changes touch the variables.

| Day | Settings | Reader |
|---|---|---|
| done | `log_line_prefix` | `elog.c` |
| 1, done | `log_hostname`, `authentication_timeout`, `allow_alter_system` | `backend_startup.c`, `postinit.c`, `be-secure-openssl.c`, ALTER SYSTEM |
| 2, done | `syslog_facility`, `syslog_ident`, `syslog_sequence_numbers`, `syslog_split_messages` (one snapshot) | `elog.c` |
| 3, done | `ssl` (into `postmaster_tcb`), `oauth_validator_libraries` (in `guc_tables.c`) | `postmaster.c`, `auth-oauth.c` |
| 4 | Stop the session reloads; update the documents | `postgres.c`, `postmaster.c` |

- Move a setting early if a change touches it first. Keep the
  table current: mark a setting done when it is committed.

## 9. Status

- **Group 1 and 2 are done.** The three Kerberos and GSSAPI
  settings are in `shmem`: a login session reads them, and a
  reload changes them. The code that reads them is compiled out,
  so the change to it is not compiled.
  - In `postmaster_tcb`: `ssl`, `send_abort_for_crash`,
    `send_abort_for_kill` and the `ssl_*` settings of the
    postmaster. `ssl_ciphers`, `ssl_tls13_ciphers`,
    `ssl_prefer_server_ciphers` and `ssl_passphrase_command*`
    were not "no reader": the TLS context reads them.
    `oauth_validator_libraries` stays `static thread_local` in
    `guc_tables.c` (its reader is compiled out).
  - In `shmem` as atomics: `pre_auth_delay`,
    `ssl_min_protocol_version` and `ssl_max_protocol_version`.
    A session reads these three, so they are not group 1.
- **The gate for stopping the session reloads is met.** Step 4
  of section 6 is not done: it changes behavior and waits for
  the owner.
- **Group 3 is mostly done.** 134 settings read
  `tcb->guc.name`. The table binds them as the thread builds it
  (the table's `&tcb->guc.name`, as `tcb_init()` runs first).
  Each field starts with its boot value, as step 1 of section 5
  says, in `tcb_guc_t`, `pcb_t` and `shmem_t`. The enum check
  in `check_GUC_init()` is as it is on `main`. That check
  accepts zero for a bool, int, real and string, so it does not
  find a field that starts at zero by mistake. Compare each new
  field with its boot value in the table.
- **`bytea_output`, `constraint_exclusion` and `IntervalStyle`
  are in `tcb->guc`.** An earlier note said `sq/` or `sm/` read
  them and the group 3 move could not reach them. That was
  wrong: only `dg/` reads each variable, and the hits in `sq/` and
  `sm/` are comments and parser option fields.
- **Four settings are gone, fixed at PostgreSQL's default:**
  `standard_conforming_strings` (on), `backslash_quote`
  (`safe_encoding`), `escape_string_warning` (on) and
  `xmloption` (content; XML is compiled out). A `SET` of one is
  an "unrecognized configuration parameter" error
  (`DG-vs-PG.md`).
- **`client_min_messages` and `trace_sort` are in `tcb->guc`.**
  `errstart()` reads the first on each message it may send, so
  the move adds a load of `tcb` there; that cost is not
  measured. `trace_sort` is read once for each sort event, not
  for each tuple, as an earlier note said.
- **Two settings are plain `thread_local` variables with
  external linkage:** `data_sync_retry`, which `fd.c` defines and
  reads, and `current_role_is_superuser`. `guc.h` declares the
  second, but only `guc_tables.c` names it.
- **The table binds 70 more settings to `static thread_local`
  variables of `guc_tables.c`.** No other file can read them.
  The values that other files read are copied for them:
  - `publish_postmaster_settings()` copies settings that change
    only with a restart, once, at startup. `cluster_name` goes to
    `pcb`, and `MaxConnections` to `postmaster_tcb`.
  - `publish_shared_settings()` copies settings that a reload can
    change, at startup and on each reload, to `shmem`, `pcb` or
    `postmaster_tcb`.
  - `log_file_settings()` gives the log file's settings to
    `logfile.c`, at startup and on each reload.
  - Assign hooks copy some others, as `log_timezone` to `pcb`.
  - `SelectConfigFiles()` copies `config_file` to `pcb`.
  - Nothing reads `oauth_validator_libraries` yet.
- **`log_min_messages` and `log_min_error_statement` are in
  `pcb`**, as atomic ints. They became `PGC_SIGHUP`, so a
  session cannot `SET` them (`DG-vs-PG.md`). The postmaster
  stores them in `publish_shared_settings()`, and `errstart()`
  reads `pcb`.
