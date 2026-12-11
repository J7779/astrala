# proc — status

Library `astrala_proc` (namespace `astrala::proc`), DEPS `base` (Json), frameworks IOKit + CoreFoundation.
Build: `cmake -S cpp -B cpp/build-proc -DASTRALA_ONLY="base;proc"`.

## Implemented (public headers)

### `astrala/proc/process.hpp`
- `UniqueFd`, `make_pipe()` (both ends CLOEXEC, numbered >= 3, write end F_SETNOSIGPIPE), `open_descriptor_count()`.
- `Environment`: `from_parent(allow-list)` (drops credential-like names and URL credentials even if allowed),
  `engine()` (PATH HOME TMPDIR LANG LC_ALL), `scrubbed_parent()` (= terminal.py `scrub_env`), `command()`
  (= tools.py `command_env`), `scrubbed(entries)`, `set/remove/inherit/get/contains/entries`, `harden_for_models()`
  (= modelsafety.py `harden_env`); invalid names/values recorded in `error()`, spawn refuses. Constants
  `kEngineEnvKeys`, `kToolEnvKeys`. `env_name_looks_secret`, `env_name_has_secret_prefix`,
  `env_value_has_url_credentials` (terminal.py SECRET_ENV / SECRET_PREFIX / URL regex).
- `is_safe_argument(value, ArgumentPolicy)`: valid UTF-8, no NUL/control chars (tab allowed), no leading `-` unless
  allowed, not empty unless allowed, <= 64 KiB.
- `resolve_executable(name, Lookup, PATH)`: absolute path required unless `Lookup::path_lookup`; lookup uses only
  absolute PATH entries of the child's environment.
- `Stdio` (null / pipe / file 0600 / inherit / to_stdout / fd), `Group` (new_session default / new_group / inherit),
  `ResourceLimits` (CPU soft+hard=soft+1, FSIZE, NOFILE, CORE 0, as interpreter.py), `SpawnOptions`
  (`kill_group_on_exit` default true).
- `Process`: `spawn` (posix_spawn, POSIX_SPAWN_CLOEXEC_DEFAULT, SETSIGDEF all, empty SETSIGMASK, SETSID/SETPGROUP,
  addchdir), `pid/pgid`, `take_stdin/stdout/stderr`, `try_wait`, `wait_for(timeout)` (kqueue NOTE_EXIT),
  `wait`, `running`, `signal`, `signal_group`, `kill_tree` (SIGSTOP the child and every descendant found by parent pid,
  then SIGKILL them and the group), `stop(grace)` (SIGTERM group → grace → kill_tree → reap), `peak_rss` (wait4
  ru_maxrss). Thread-safe; never signals a reaped pid. On reaping, the rest of the group is SIGKILLed *before* the
  zombie is collected (waitid WNOWAIT), so the group id cannot have been reused. Destructor: kill tree + reap.
  Limits through the exec-limits trampoline (guardian.hpp).
- `run_capture(options, CaptureLimits{timeout, head 20000, tail 10000, stdin_data}, stop)` → status, timed_out,
  cancelled, head, tail, total_bytes, omitted_bytes (tools.py run_command); timeout/cancel SIGKILL the group.
- `wrap_in_sandbox(options, profile, profile_path)`: writes the profile O_CREAT|O_EXCL|O_NOFOLLOW mode 0600, argv
  `{"/usr/bin/sandbox-exec","-f",profile,<resolved program>,args...}`.
- `pid_alive(pid)`.

### `astrala/proc/line_reader.hpp`
- `LineReader(fd, LineLimits{max_line=1 MiB, max_total, split_on_cr})::next(timeout, stop)` → line / end / error
  ("timeout" retryable, "cancelled", "limit", "io"); over-long lines cut and flagged `truncated`, the rest discarded;
  memory <= max_line + 64 KiB. `wait_readable`, `write_all` (non-blocking, timeout, stop).

### `astrala/proc/guardian.hpp`
- `run_builtin_mode(argc, argv)` — the server's `main()` calls it first: `--astrala-guardian <parent> <child>` and
  `--astrala-exec-limits <cpu|-> <fsize|-> <nofile|-> <0|-> -- <path> <argv0> <args...>`.
- `run_guardian(parent, child)` (guardian.py: kqueue NOTE_EXIT on both, fallback poll; SIGTERM 6 s, SIGKILL 2 s; the
  child's whole group if it leads one; ignores SIGINT/SIGHUP).
- `launch_guardian(child, exe)` (own session, no streams, empty environment), `current_executable()`.
- `parent_pid_from_env()` (ASTRALA_PARENT_PID: digits, > 1), `ParentWatch(pid, on_gone, poll=2 s)` (kqueue exit
  event or kill(0) poll; callback once on the watcher thread; destruction returns within ~100 ms).

### `astrala/proc/sysinfo.hpp`
- `system_memory()` (total, used per sysinfo.py, available, free, file_backed, wired, compressed, page_size),
  `memory_pressure()`, `process_memory(pid)` (footprint, resident, lifetime max footprint; `held()` = sysinfo.py
  `process_footprint`), `process_footprint(pid)`, `PeakMemoryWatch(pid, interval)`, `cpu_info()`, `os_version()`,
  `disk_space(path)`, `gpu_memory()` (IOAccelerator "In use system memory" / "Alloc system memory",
  `iogpu.wired_limit_mb`), `hardware_uuid()` (IOPlatformUUID).

### `astrala/proc/helper.hpp` — spec in `cpp/docs/HELPER_PROTOCOL.md`
- `parse_helper_line(line)` (strict validation, never crashes), `HelperConfig`, `CallOptions` (timeout, on_event,
  stop, on_ask), `HelperStatus` (running, pid, starts, crashes, last_error, hello, resident, peak_resident).
- `Helper`: `start`, `call(method, params, options)`, `shutdown`, `kill`, `status`, `temp_dir`.
  Lazy start; requests multiplexed by id; events and questions delivered on the caller's thread; per-call timeout and
  stop token send `{"cancel":id}`; restart with backoff (0.5 s doubling to 30 s, reset by a success) after exit,
  invalid JSON, wrong shape, over-long line, missing hello/heartbeats (20 s) or memory limit; strict hello-first;
  unknown ids ignored; stderr to a rotated log (.1 at start and over 10 MiB); private 0700 temp dir; orderly shutdown
  then group kill; optional guardian; optional resident-memory limit.
- Python side `cpp/helpers/astrala_helper.py`: `Helper(name, model_guard, max_workers, capabilities)`,
  `@helper.method()`, `Request.emit/check_cancelled/sleep/ask/temp_path/resolve_path`, `HelperError`, `Cancelled`,
  `load_model_guard()` (modelsafety.py by path, as tools/threed_worker.py `_model_guard()`; fails closed with exit 3),
  heartbeats thread, protocol stream on a private fd (fd 1 → stderr). Bounded ending (`HOST_GONE_GRACE` 5 s):
  on stdin EOF or a changed parent pid (`PARENT_POLL` 2 s) running requests are cancelled and the process
  `os._exit(0)`s within 5 s; on `{"shutdown":true}` running requests may finish within the 5 s first.
- `cpp/tests/proc/fixtures/demo_helper.py`: test fixture (moved out of `cpp/helpers/`, never shipped) (echo, stream, sleep, crash, huge_line, bad_json, garbage, raw,
  freeze, write_file, read_file, env, fail, coded, unpickle, stray_print, info, spawn_child, unknown_id, nan,
  big_result, ask_urls, hog; start modes --guard --no-hello --bad-hello --exit-at-start).

### `astrala/proc/locks.hpp`
- `HeavyGate` (gpu_jobs.py): `acquire(kind, label, timeout, stop)` FIFO by ticket, `try_acquire`, `status()` (busy,
  kind, label cut to 120 code points, seconds rounded to 0.1, waiting); `HeavyLease` RAII; `heavy_gate()` singleton.
- `FileLock` (tools/gpu_lock.py): `try_lock` ("busy"), `lock(path, mode, timeout, stop)` (100 ms poll),
  `write_owner(text)`, `unlock`; exclusive/shared; `gpu_lock_path(repo)`.

## Python modules matched
llamacpp.py (start/kill/guardian launch/log rotation), guardian.py, imagegen.py / videogen.py / threed.py
(child_env, start_new_session, _stop, _watch_memory, progress lines with \r), audiogen.py (_run_worker JSON lines,
limit 2**20), customtools.py (killpg SIGKILL), tools.py (command_env, run_command caps), terminal.py (scrub_env),
interpreter.py (rlimits, sandbox-exec), sysinfo.py, gpu_jobs.py, tools/gpu_lock.py, modelsafety.py, server.py
`_watch_parent`, tools/threed_worker.py `_model_guard`.

## Tests
- C++ `test_proc`: 70 tests (process 30, guardian 7, sysinfo 4, helper 22, locks 7), all passing in the debug
  (RelWithDebInfo), ASan+UBSan and Release builds (`ctest`: base, base_corpus, proc, proc_python — 4/4 in each), zero warnings.
  `-fsanitize=thread` build (`cpp/build-proc-tsan`, `-DCMAKE_CXX_FLAGS=-fsanitize=thread`): 70 tests, 0 failures, no
  ThreadSanitizer reports.
- Real children: /bin/echo, /bin/sleep, /bin/cat, /bin/pwd, /usr/bin/true, /usr/bin/touch under sandbox-exec,
  `.venv/bin/python -I cpp/tests/proc/scripts/child.py <mode>`, the test binary itself (guardian, trampoline, a
  "parent" mode that is SIGKILLed).
- Hostile cases: flood of one endless line (cut at 1 MiB, stopped at the 32 MiB total cap), flood of lines (8 MiB
  cap), child ignoring SIGTERM (killed after grace), grandchildren after the leader exits (group killed on reap),
  grandchildren ignoring SIGTERM, grandchildren that setsid away (found by parent pid), child closing stdout and
  living on, 200 rapid start/stop/drop cycles (descriptor count equal before/after, no child left), descriptor
  without CLOEXEC not visible in the child, environment scrubbing proven by the child printing its environment
  (test_exec12 canaries), argument injection (`;`, `$( )`, backticks, globs reach /bin/echo literally), signal
  dispositions reset in the child, guardian kills the grandchild after SIGKILL of its parent, write to a dead reader
  fails without SIGPIPE, concurrent wait/stop/try_wait from three threads.
- Protocol: truncation at every byte offset of 5 valid samples (≈ 330 cases), deterministic mutation loop of 20 000
  iterations (xorshift64*, seed 0x5eed1234abcd, flip/insert/delete 1–4 bytes) over `parse_helper_line`; live helper
  sending 12 random-byte lines and 13 truncated lines (each → restart, then the helper works); invalid JSON, over-long
  line, crash, missing heartbeats, no/bad hello, exit at start, backoff refusal, shutdown with a pending call and a
  grandchild, hard kill, memory limit (300 MiB against 150 MiB), ask/answer/deny.
- Python: `.venv/bin/python -I -m pytest cpp/tests/proc/python -q -p no:cacheprovider`: 19 passed (also ctest
  `proc_python`). Includes: host SIGKILLed while the helper runs a job that ignores cancellation (helper gone
  within the grace), host killed while another process holds the helper's stdin open (parent watch ends it within
  poll + grace), shutdown lets a 0.5 s request finish, shutdown cancels a 60 s request after the grace, stdin EOF
  with an uncancellable job.

## System information compared with astrala/sysinfo.py on this machine (ASTRALA_DATA=.test-data/cpp-proc/data)
- total memory: identical.
- used: within 0.5 % a moment apart (same formula, host_statistics64 instead of
  parsing vm_stat; the difference is the system changing between the two samples).
- process_footprint of the same /bin/sleep: identical (1 229 040).
- disk free of `/`: Python `shutil.disk_usage` and C++ statfs one 4 KiB block apart (
  sampled at different moments).
- Python has no CPU, OS version, pressure, GPU or UUID figures; C++: the CPU brand, logical and P / E core counts, hw.model,
  the macOS version (= sw_vers), memory pressure, GPU in use / allocated, the wired limit, all matching the system tools,
  IOPlatformUUID equal to `ioreg -rd1 -c IOPlatformExpertDevice`.

## Coordinator requests (ARCHITECTURE.md §8, §16)
1. Helper → core request/reply: **done** — `{"id","ask","question","data"}` / `{"answer","result"|"error"}`,
   `CallOptions::on_ask`, 64 queued per call at the core, 16 waiting per helper process, timeout (30 s default) or no
   handler or ended call = `denied`.
2. Resident-memory probe with optional kill limit: **done** — `HelperConfig::memory_limit` / `memory_poll`
   (proc_pid_rusage, max(footprint, resident) of the helper process), call error `limit`, `HelperStatus::resident` /
   `peak_resident`; generic `process_memory()` and `PeakMemoryWatch` for any process.
3. `sandbox-exec` argv only with a 0600 profile file written by the core: **done** — `wrap_in_sandbox()`.

## Not implemented / limits
- Metal `recommendedMaxWorkingSetSize`: Objective-C only; needs a `cpp/src/platform/` shim (not mine). `gpu_memory()`
  gives the IOKit figures instead.
- The memory probe measures the helper process only, not its children.
- `kill_tree` cannot find descendants that both left the group (setsid) and lost their parent (re-parented to launchd)
  before the call; the group kill and the guardian cover the rest.
- `kill_group_on_exit=false` lets group members survive the leader (documented opt-out).
- macOS does not enforce RLIMIT_AS; no address-space limit is offered (interpreter.py also relies on polling).
- Constants: kMaxArgs 4096, kMaxArgBytesTotal 512 KiB, kMaxEnvName 256, kMaxEnvValue 128 KiB, kDefaultGrace 5 s,
  kKillWait 5 s, kDefaultMaxLine 1 MiB, kReadChunk 64 KiB, kPollSlice 50 ms, kGuardianGrace 6 s, kGuardianKillWait
  2 s, kParentPollInterval 2 s, kHelperMaxLine 1 MiB, kHelperMaxLogBytes 10 MiB, kHelperMaxQueuedEvents 4096,
  kHelperMaxPendingAsks 64, kHeavyLabelMax 120, kFileLockPoll 100 ms, kMaxSandboxProfile 256 KiB, kMaxTree 4096.

## Files
- `cpp/include/astrala/proc/{process,line_reader,guardian,sysinfo,helper,locks}.hpp`
- `cpp/src/proc/{CMakeLists.txt,environment.cpp,process.cpp,line_reader.cpp,guardian.cpp,sysinfo.cpp,helper.cpp,locks.cpp}`
- `cpp/tests/proc/{main.cpp,common.hpp,process_test.cpp,guardian_test.cpp,sysinfo_test.cpp,helper_test.cpp,locks_test.cpp,scripts/child.py}`
- `cpp/helpers/astrala_helper.py` — the only file of mine in `cpp/helpers/`, and it ships
- `cpp/tests/proc/fixtures/demo_helper.py`, `cpp/tests/proc/python/test_astrala_helper.py` (test-only)
- `cpp/docs/HELPER_PROTOCOL.md`, `cpp/docs/status/proc.md`

## Follow-up (bounded helper exit, fixture moved)
- `astrala_helper.py`: `HOST_GONE_GRACE` 5 s and `PARENT_POLL` 2 s as above; the test-only `heartbeats_paused`
  hook was removed (the fixture stops heartbeats through the private `_stop`). `write_raw()` is kept because another
  package's fixture uses it (`cpp/tests/feat_helpers/fixtures/fake_helper.py`); no shipped helper calls it.
- Moved: `cpp/helpers/demo_helper.py` → `cpp/tests/proc/fixtures/demo_helper.py`, `cpp/helpers/tests/` →
  `cpp/tests/proc/python/`. Both set `sys.dont_write_bytecode` so no `__pycache__` appears in `cpp/helpers/`.
- No protocol message and no C++ signature changed.

## Requests for the lead
- The server's `main()` must call `astrala::proc::run_builtin_mode(argc, argv)` first (guardian and exec-limits modes);
  `launch_guardian` / `ResourceLimits` default to the running executable.
- Thread-sanitizer runs need a supported switch; today I passed `-DCMAKE_CXX_FLAGS=-fsanitize=thread
  -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread` in my own build folder. An `ASTRALA_TSAN` option in
  `cpp/cmake/Hardening.cmake` would make that standard.
- `cpp/src/platform/` shim for Metal `recommendedMaxWorkingSetSize` if the status area needs it.
