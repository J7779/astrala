# Package `devtools` — the coding workbench

> Historical handoff of the Python app (round 5). The Python code it describes was removed on 2026-12-10; the C++
> state of this area is in `cpp/docs/status/` and the README.

Status: items 1–7 of the brief are built and tested. Page `#/workbench` (rail entry still hidden, see Requests),
Settings → "Coding tools".

## Files
- `astrala/gitops.py` (new) — hardened git wrapper, byte-exact unified-diff parser, per-hunk stage/unstage/discard,
  status, commit, branches, log/show, stash.
- `astrala/devtools.py` (new) — working directories (per account), path guard `resolve_in`, tree/viewer/search,
  byte-exact hunk engine (`text_hunks`, `apply_hunk`, `revert_hunk`), Review mode on checkpoints, project command
  detection, test-summary parser, regex outline, TODO list, settings.
- `astrala/terminal.py` (new) — command runner (argv, no shell), env scrubbing, permission decision, jobs.
- `astrala/features/devtools.py` (new) — routes, audit rows, model prompts.
- `static/js/pages/workbench.js`, `static/css/workbench.css` (new), `static/js/settings/devtools.js` (placeholder replaced).
- Tests: `tests/unit/test_gitops.py`, `tests/unit/test_devtools.py`, `tests/unit/test_devtools_routes.py`,
  `tests/integration/test_devtools_server.py`, `tests/ui/test_ui_workbench.py`.

## What works and how it was tested
1. **Files**: lazy tree (hides `.git`, follows `.gitignore` via `git check-ignore`, symlinks leaving the folder or
   into the data folder shown greyed and not followed), secrets files (`.env`, `*.pem`, `id_rsa*`, `.npmrc`, …)
   hidden behind "Show contents" (audited), viewer with the app's highlighter (md.js through a fenced block), line
   numbers, open at line, search (the agent's `grep_files`, results limited to the folder, secrets files skipped),
   outline dialog. Tests: `test_devtools.py::test_resolve_in_refuses_escapes`, `::test_tree_gitignore_and_secrets`,
   `::test_roots_are_per_account`; UI test opens a file, searches and jumps to a line.
2. **Git panel**: status, staged/unstaged diffs, per-hunk stage / unstage / discard (`git apply [--cached] [-R]` of a
   single hunk cut from git's own diff; stale diffs refused with 409 by a hash), per-file stage/unstage/discard
   (discard confirmed in the UI), commit (`--no-verify --no-gpg-sign`, message on stdin), "Write it for me" (staged
   diff → current model, style from settings), branch list/create/switch, log + commit diffs, stash push/pop/apply/drop.
   Folder that is not a repository (or is a sub-folder of one) gets a clear message. No push/pull/fetch (not built;
   `protocol.allow=never` is set). Tests: `test_gitops.py` (28: hunk round trips incl. CRLF, no newline at EOF,
   renames, binary, quoted paths, commit/branch/log/show/stash, 19 hostile ref names, hostile paths incl. symlink and
   pathspec magic, **hostile repository config**).
3. **Review mode**: per conversation, every file its checkpoints touched; base = the first checkpoint's bytes (or
   the base after accepted hunks, table `devtools_review`), unified or side-by-side, accept/reject per hunk, per file,
   all; reject restores the checkpoint bytes exactly (created files are deleted); "Explain" streams the model's
   explanation. Files over the checkpoint size cap are listed as not reviewable. Tests:
   `test_devtools.py::test_hunks_round_trip` (8 cases), `::test_hunks_random_round_trips` (60 random),
   `::test_review_accept_reject_restores_exact_bytes`, `::test_review_binary_whole_file_only`; UI per-hunk reject.
4. **Terminal**: `shlex.split` → `create_subprocess_exec` (no shell: `;`, `|`, `$()` are plain arguments), cwd =
   the working directory, scrubbed env (key/token/secret/password/auth/… names, cloud/vendor prefixes, URLs with
   credentials, `SSH_AUTH_SOCK`), time limit, output cap, stop (process group kill), 4 concurrent per account,
   history. Permission: deny rules for `run_command` refuse in every mode; Plan refuses; Auto runs; an allow rule
   runs; Ask needs a per-command confirmation (UI dialog). Every run is an audit row (`devtools.terminal`).
   "Send output to chat" opens a new chat with the output in the composer. Tests: `::test_scrub_env`,
   `::test_decide_rules_and_modes`, `::test_runner_argv_no_shell_stop_and_timeout`; route + UI `echo hello`.
5. **Project**: detects package.json scripts (npm/pnpm/yarn), pyproject/pytest/ruff, Makefile, Cargo, go.mod;
   "Run tests" through the same gate; parsed summary (pytest, jest/vitest, cargo, unittest, go); "Fix failures"
   starts a chat with the failing output; TODO/FIXME list (git ls-files or walk) opening at the line.
   Tests: `::test_detect_commands_and_outline_and_todos`, `::test_parse_summary` (6).
6. **Settings → Coding tools**: default working directory, parts on/off (terminal included; off = 409 on its
   routes), commit style, limits (command time, output kept, largest file shown). UI test saves it.
7. Counts (all run, all passing): unit 57 (`test_gitops` 28, `test_devtools` 26, `test_devtools_routes` 3),
   integration 2 (`test_devtools_server`), UI 3 (`test_ui_workbench`, incl. 390 px light/dark).

## Security decisions
- Every route is admin-only (`POLICY` + a handler check); the integration test calls all 31 routes as user,
  builder and anonymous (403/401). No agent tool is registered, so published agents cannot reach any of this.
- Working directories are per account: another admin gets 404 for someone else's id. Paths: relative only,
  resolved (symlinks, `..`), must stay inside the folder and outside the data folder.
- Hostile repositories: `-c core.hooksPath=/dev/null core.fsmonitor=false core.pager=cat core.editor=true
  core.sshCommand=false gpg.program=false commit.gpgSign=false protocol.allow=never credential.helper= …`, every
  `filter.*`/`diff.*`/`merge.*` driver named in the repository's config neutralized (`cat`/`false`/empty), `--no-pager
  --literal-pathspecs`, `--no-ext-diff --no-textconv`, minimal env with `GIT_TERMINAL_PROMPT=0`, `GIT_CONFIG_NOSYSTEM=1`.
  `test_hostile_repository_config_does_not_execute` plants hooks (both `.git/hooks` and a `core.hooksPath`),
  fsmonitor, pager, external diff, textconv, clean/smudge/process filters, merge driver, gpg, ssh, editor and
  aliases, proves plain `git status` runs them, then runs every workbench operation and asserts no marker file.
  Side effect: LFS-style filters are not applied by the workbench (pointer files are shown as they are).
- Refs: `valid_ref` (no leading `-`, `..`, `@{`, `.lock`, …) plus `git check-ref-format --branch`; commits by hex.

## Security round 5
- Git: every config override now travels in the environment (`GIT_CONFIG_COUNT` / `GIT_CONFIG_KEY_n` / `GIT_CONFIG_VALUE_n`, with `GIT_CONFIG_NOSYSTEM=1` and `GIT_CONFIG_GLOBAL=/dev/null`), so a filter / diff / merge driver is neutralised whatever its name is (a name containing "=" used to be skipped). Identity, ignore file and line-ending settings are still taken from the account's global config; nothing else is.
- Nested repositories are never entered: `--ignore-submodules=all` on status and every diff, paths inside a nested repository are refused, and stash is refused in a repository that records nested repositories (Git would run `git status` inside them under their own config).
- Git output is read as it arrives and Git is stopped at the cap (8 MB), instead of holding the whole output first.
- Review mode: a file with more than 20 000 lines on either side is not split into hunks (the exact line diff is quadratic); it is accepted or rejected as a whole. The page shows such a file without hunks; the explanatory note (`note`, `large: true` in the API) is not displayed yet (workbench page is not part of this change).
- Workbench terminal: deny rules are also compared with the resolved command (`/bin/rm`, `\rm`, `sh -c '…'`); a command whose program is not written out asks for confirmation in every mode.

## Not done / known issues
- No push/pull/fetch. No full TTY (interactive programs get no stdin). The Git panel works only at a repository's
  top folder. Outline is regex-based (no nested-scope accuracy). Highlighting falls back to plain text for files
  containing a Markdown fence or over 300 KB. Jobs are in memory (lost on restart).
- "Send to chat" fills the composer by DOM (`#composer-input`) after navigating; an official chat.js hook would be cleaner.

## Routes (all minimum role **admin**, POLICY `^/api/devtools(/|$)`)
GET/PUT `/api/devtools/settings`; GET/POST `/api/devtools/roots`; DELETE `/api/devtools/roots/{rid}`;
GET `/api/devtools/tree`, `/file`, `/search`, `/outline`; GET `/api/devtools/git/status`, `/git/diff`, `/git/branches`,
`/git/log`, `/git/show`, `/git/stash`; POST `/api/devtools/git/hunk`, `/git/file`, `/git/commit`, `/git/branch`,
`/git/stash`; GET `/api/devtools/review/sessions`, GET/POST `/api/devtools/review`; POST `/api/devtools/ask` (SSE);
POST/GET `/api/devtools/term`, GET `/api/devtools/term/{job_id}`, POST `/api/devtools/term/{job_id}/stop`;
GET `/api/devtools/project`, `/api/devtools/todos`; POST `/api/devtools/project/run`.

Tables: `devtools_roots`, `devtools_review`. KV: `devtools.settings`. No new dependencies.
