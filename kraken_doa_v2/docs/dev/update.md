# ⬇ Update from the web page

Added 2026-11-28 at the user's request: "a screen and button in the cog
settings menu that allows the user to automatically pull down the newest
code, and recompile it automatically on reboot. So users don't need to
manually do a git pull in a terminal ... an Update screen, and there would
be a check for updates button in that screen that checks GitHub to see if
there is anything newer."

Files: `src/updater.cpp`, `include/updater.hpp`, the dispatcher hook in
`src/control_handler.cpp` (next to `POWER:`), the hello
(`get_connect_sync_messages`), `src/ai_mcp.cpp` (refused), the page's
"⬇ UPDATE" section and Setup Settings' Update tab, `run.sh`
(`rebuild_restart`, `pane_env`, the headless loop).

## What it does

- **Setup Settings → Update** (the seventh tab, `download` icon): a card
  "Software update" - Installed (r number, hash, date; the subject in the
  title), From (the upstream, e.g. `origin/main`; the URL and branch in the
  title), Checked (the time of the last check, or Not yet).
- **Check for updates** (`UPDATE:check`): the receiver runs `git fetch` of
  just its branch's upstream into the remote-tracking ref - nothing in the
  work tree changes - and lists what is new: Available (r number, hash,
  date), the tab's count, and the new commits newest first (hash, date,
  subject; at most 50, "... and N more").
- **Update** (`UPDATE:apply:<full hash>`, after a confirmation): `git merge
  --ff-only` to exactly the commit the check showed. Then the card says
  Downloaded (Running = the commit this program started from), "Built and
  started at the next restart / start / build" with a `?` tip on how, and
  where the receiver can do it at once, **Restart and build** (Restart
  software, which then builds first) or **Reboot** (when Restart software
  doesn't build but the computer can be rebooted: run.sh builds at boot
  with the boot service).
- The build is run.sh's automatic build (`docs/dev/run-and-deploy.md`,
  *Automatic build*): any start of run.sh after a pull builds the changed
  apps with the progress page on 8070 / 8080 - so a reboot with the boot
  service ("recompile on reboot") needed nothing new. New: **Restart
  software from the page builds too** when the tree changed (below), so
  the update can be finished without a reboot.
- While a restart's or reboot's notice is up and the receiver is away, the
  page asks its own URL (`HEAD`, every 3 s) and when the answer carries
  `X-KrakenSDR-Build` (run.sh's progress page, `scripts/build_page.py`) it
  reloads into that page, which returns to the real UI by itself when the
  build is done (`pwBuildWatch`). The notice's second line says "The update
  is built first - this page shows its progress" when a downloaded update
  waits and the action builds it. This also helps a reboot that builds for
  another reason.

## Safety: nothing is ever lost

- Fast-forward only, to the commit the user saw: the page sends the full
  hash; the receiver checks it is a commit, on the upstream
  (`merge-base --is-ancestor <hash> <upstream>`) and ahead of HEAD
  (`--is-ancestor HEAD <hash>`), then `git merge --ff-only`. A commit pushed
  after the check is not taken (tested). Never a merge commit, a rebase, a
  reset or a stash.
- Local changes: git refuses a fast-forward that would overwrite a changed
  tracked file or an untracked file where the update adds one; the check
  says so first (`blocked`: the changed files the update changes too
  (`git diff --name-status HEAD <remote>` against the local changes), and
  untracked files at paths it adds). The page then has no Update button and
  says how to resolve it in a terminal. Other local changes are listed as
  kept, and are (tested).
- Commits of its own (`ahead` > 0) with something new upstream: no Update
  button, "update in a terminal (git pull)" - a merge needs a human. With
  nothing new there is nothing they hold back: "Up to date", no warning
  (fixed 2026-11-29 - it warned whenever `ahead` > 0).
- Local changes are found with `git --no-optional-locks diff --name-only -z
  HEAD` as the version indicator does (`docs/dev/version.md`: the clean
  filter, no index writes).
- git never prompts: `GIT_TERMINAL_PROMPT=0`, `GCM_INTERACTIVE=never`,
  stdin null, and `GIT_SSH_COMMAND="ssh -o BatchMode=yes"` unless the user
  set `GIT_SSH_COMMAND` / `core.sshCommand` (ssh would ask on the dashboard's
  terminal for a passphrase or a host key). Timeouts: fetch 120 s, merge 180
  s (an SD card), questions 15 s; the process group is killed at the
  timeout. `LC_ALL=C` so the messages are English.
- Credentials in a remote URL (`https://user:token@...`) are cut from the
  URL the pages get and from every git message (`strip_userinfo`; tested:
  neither the page nor the log has the token).
- Everything runs on worker threads (never git on the uWS loop); one
  request at a time ("a check is in progress"); the same request within 3
  s of the last one's end is refused ("too soon") - only the same one: an
  Update right after a check goes through (the first UI test clicked it
  within 3 s and was refused).

## Who may send it

As `POWER:` (`docs/dev/power.md`, *Who may send it*): only a page's own
WebSocket (`handle_page_message` -> `from_page`); the settings replay, the
AI assistant (also refused in `ai_mcp.cpp`'s `cmd()` with a message for the
model), the web mapper, the scanners and a debug-playback test
transmission's `commands` are refused. Not persisted, not echoed, not
replayed. With an API token set, only authenticated pages. A debug playback
doesn't block it: it is not a setting, sends nothing to heimdall, and the
fetch sends no data of the receiver's.

## Protocol

- Page -> receiver: `UPDATE:check` | `UPDATE:apply:<hash>` (7-64 lower-case
  hex; `UPDATE:apply` alone = the commit of the last check).
- Receiver -> pages: `{"update":{...}}` in the hello every connecting page
  gets, when the startup look is done, and on every change:

  | Key | Meaning |
  |---|---|
  | `available`, `why`, `why_detail` | `why`: `pending` (startup look running), `off` (`KRAKEN_NO_UPDATE`), `container`, `no_git`, `not_checkout` (not a git clone of the suite: no `heimdall_v2/` + `kraken_doa_v2/` at the top, as `version.md`), `no_branch` (detached HEAD), `no_upstream` |
  | `busy` | `""` \| `check` \| `apply` |
  | `restart_builds` | `KRAKEN_RESTART_BUILDS=1` from run.sh: Restart software builds a changed tree |
  | `branch`, `upstream`, `url`, `shallow` | the checkout (url without credentials) |
  | `local` | HEAD: `{hash, full, date, subject, count}` (`count` -1 on a shallow clone) |
  | `running`, `pending` | the commit this program started from (7 digits); `pending` = HEAD moved since (an update waits for the build) |
  | `checked` | a check succeeded since the start; then also `checked_ago_ms`, `ahead`, `behind`, `remote`, `commits` (at most 50), `more` |
  | `modified`, `modified_total`, `blocked` | local changes (at most 20 names), and the ones the update would overwrite |
  | `error`, `for` | a failure or refusal ("Refused: ..."), `for` = `check` / `apply` |
  | `note` | after an update: "Updated to r618 · 9c0ffee" |

  A page shows a refusal only when it asked (within 15 s); a real failure
  (no network, git refused) on every page, until the next request.
- Compatibility: an older receiver sends no `update` - the tab says the
  receiver is older than the page and gives `git pull` + `./run.sh` (the one
  manual update that brings this feature). An older page ignores the key.

## run.sh: Restart software builds a changed tree

Before, the supervisors restarted an app that exited with
`RESTART_EXIT` (75) at once, so a pull was built only by the next start of
run.sh. Now (`REBUILD_ON_RESTART`, on unless `NO_AUTOBUILD=1`):

- Both apps get `KRAKEN_RESTART_BUILDS=1` (supervisor `--rebuild
  heimdall|client`, headless mode's start lines) - the page's
  `restart_builds`.
- On exit 75 a supervisor runs `autobuild.sh check`; up to date -> the old
  1 s restart. A build needed -> `rebuild_restart`:
  - heimdall's pane (it exits first: power.cpp's restart asks heimdall, then
    kraken_doa exits) waits up to 60 s to be closed; if nothing happens
    (kraken_doa didn't exit) it starts heimdall again without a build.
  - the client pane waits (<= 20 s) until heimdall, the heimdall pane
    supervisor's child, has finished its shutdown (dongles released, 8070
    free for the progress page), then opens a window `build` running the
    start's own `__build_pane` with `REPLACE_WINDOW=<its window id>`. The
    build pane closes the old window first (both old panes, their waiting
    supervisors), builds with the progress page (`build_and_report`, the
    same failure policy as a start), then opens the stack's window
    (`launch_tmux_stack window`) and closes. If the window can't be opened,
    or doesn't take over within 30 s, the client starts again without a
    build.
  - The session never loses its last window, so the boot service
    (`Type=forking`, the tmux server is the main process) stays up. An
    outside `run.sh` start would replace the session: under the boot service
    the unit would stop when the old tmux server ends and its `ExecStop`
    would stop the new stack - why it is done inside the session.
- Headless: the loop that restarts after heimdall's 75 builds first when
  `check` fails (both apps are stopped there).
- `pane_env` (new): the settings every pane run.sh opens needs, as `env`
  arguments, shared by the build window of a start, the client pane and the
  rebuild's build window - with `TMUX_SESSION` always (the client pane did
  not get it before: with a non-default `TMUX_SESSION` its rebuild opened
  the new stack in a session named `krakensdr` - found by the run.sh test).
  The client pane also gets `EXT_NOISE`, `JOBS`, `RESTART_DELAY`, the page
  ports and the verbose-log switches now (it had a subset).
- A restart also builds a tree changed by hand (an edit, a `git pull` in a
  terminal) - what a start does anyway.
- Windows (`krakensdr.exe`) and Docker set no `KRAKEN_RESTART_BUILDS`: the
  page says how the build happens there (Windows: `build_windows.bat`;
  Docker: not available, the image is updated on the host).

## Environment

| Variable | Effect |
|---|---|
| `KRAKEN_NO_UPDATE=1` | no updates from the page (`why: off`); every `UPDATE:` refused |
| `KRAKEN_RESTART_BUILDS=1` | set by run.sh: a restart builds a changed tree (the page offers Restart and build) |
| `NO_AUTOBUILD=1` (run.sh) | no build at a start, and none on a restart (`KRAKEN_RESTART_BUILDS=0`) |

Log lines (information, stdout): `Updates from the page: main <- origin/main
(https://...), running r612 · 41a4f68; a restart builds a changed tree` at
the start (or `not available - <why>`), `Update: check requested ...`,
`Update: 2 new commits on origin/main`, `Update: fast-forwarding main from
41a4f68 to 9c0ffee`, `Update: Updated to r614 · 9c0ffee - it is built at
the next start`, refusals. Failures go to stderr (`Update: apply failed:
Your local changes to the following files would be overwritten ...`).

## Tests (2026-11-28, x86_64 dev box, TEST build on ports 2838x / 2839x)

The job's scratch tests (not committed): a fixture of three git repos - a
bare "upstream" standing in for GitHub, a dev clone that pushes commits, and
the receiver's clone with the TEST binary and the page in its
`kraken_doa_v2/` - and a small TLS WebSocket client.

- Receiver, 48 checks: the hello (available, branch, upstream, r1, not
  checked, url, running); check with nothing new; two pushed commits (count,
  order, a subject with quotes / `<b>` / UTF-8 intact, remote r3, the work
  tree untouched by a check); refusals (too soon, a bad hash, an unknown
  request, already up to date); apply (busy, note, pending, HEAD = the
  commit, files there, no merge commit, running unchanged); a second page's
  hello; a local change in a file the update changes (blocked, git refuses
  with its message, HEAD and the edit untouched); an unrelated local change
  (kept through the update); an untracked file where the update adds one
  (blocked, refused, file kept; removed -> updated); apply goes to exactly
  the checked commit although a newer one was pushed after the check; a
  local commit (ahead 1, refused, HEAD unchanged); a remote that doesn't
  exist and an https remote with a token in its URL (errors shown, the
  token in neither the page's state nor the log, no prompt, < 30 s); the log
  lines; after a restart `running` = HEAD, not pending, `restart_builds`;
  each reason: `KRAKEN_NO_UPDATE`, a container (`container=podman`), no git
  on PATH, detached HEAD, a branch without upstream, a folder that is no
  checkout, a git repository that is not the suite.
- Page, headless Chromium, real mouse events, 44 checks: the cog's title;
  the tab by mouse; the initial card (no Update button, no count); Check
  for updates -> "2 new", the rows newest first, a subject's `<b>` shown as
  text, the tab count 2; Update asks first (nothing changes before), then
  Downloaded + Running + Restart and build, the count gone, the checkout
  moved; Restart and build asks first, sends `POWER:restart` (dry run), the
  notice says the update is built first, then "nothing was done"; simulated
  states: ahead, blocked, modified (kept + Update), 80 new ("and 30 more"),
  busy (button disabled), an error, pending without a restart that builds
  (no button) and with Reboot offered (Reboot button), every reason, the
  startup look, an older receiver; phone 400x800 with touch: the dialog
  inside the screen, no sideways scroll, 40 px buttons; the build page
  hand-off: the notice up, the receiver stopped, `scripts/build_page.py` on
  the port -> the page loads the progress page; the receiver started again
  -> back to the real page; no JS errors. Screenshots looked at (desktop
  after a check, downloaded, the restart notice, phone).
- run.sh, 19 checks, on a copy (`stop_stale` stubbed, `TMUX_SESSION`
  `updtest67`, page ports 2837x, `--kerberos` so no convergence wait) in a
  fake tree: fake apps that log their starts and exit 75 on cue, a fake
  `autobuild.sh` whose `check` fails while a marker exists. tmux: both apps
  get `KRAKEN_RESTART_BUILDS=1`; tree changed + heimdall then kraken_doa
  exit 75 -> the build runs after both stopped, then both start once in a
  new `krakensdr` window, the old and the build window gone, one
  supervisor of each, no app killed; the same again in that new window;
  nothing changed -> the old plain restart, same window; heimdall alone
  exits with a changed tree -> started again after the 60 s wait, its pane
  says why; `stop`. `NO_AUTOBUILD=1`: `KRAKEN_RESTART_BUILDS=0`, a plain
  restart although the tree changed. Headless: the build between the stop
  and the new start, a plain restart when nothing changed, TERM -> exit 0.
  A start that needs a build (the `pane_env` refactor): build window, then
  the stack. `bash -n` (no shellcheck on the dev box).
- `tools/theme_palette.py --check`: OK.

Not tested: a real update from GitHub (the fetch was from local
repositories and an unreachable https URL), a Raspberry Pi (fetch and
merge times on an SD card, a real build after an update, the boot
service), the real heimdall / kraken_doa through `rebuild_restart` (fake
apps; the power restart itself is unchanged and tested in `power.md`),
Windows (no MinGW / zig on the dev box: `updater.cpp` compiled only for
Linux; it uses kproc, `std::filesystem` and `#ifdef __linux__` for the
container check only), macOS (bash 3.2: `rebuild_restart` avoids arrays and
bash 4 features, not run), an ssh remote (BatchMode not exercised).
