# Regression tests

```bash
tests/run.py            # quick: every change should pass it
tests/run.py full       # + every decoder signal, whole-system and page tests
tests/run.py final      # + the Windows, macOS and other Linux builds, last
tests/run.py -k NAME    # only suites whose name contains NAME, whatever their tier
tests/run.py --list
```

It builds both apps first (`--no-build` tests what is there), then runs the
suites side by side. Logs and scratch files: `tests/out/<suite>/`. A suite
that can't run here is reported as SKIPPED with the reason, never as passed.
No test uses a KrakenSDR, the live ports (8070 - 8092) or the live settings.

## Writing a suite

`tests/suites/<name>/suite.json`:

| Key | Meaning |
|---|---|
| `title` | one line for the list |
| `tier` | `quick` (under a minute), `full`, `final` |
| `cmd` | the command, run in the suite's folder; `python3` = one with numpy if there is one |
| `timeout_s` | the whole suite is stopped after this (300) |
| `cores` | how much of the machine it takes (1), or `"all"` |
| `build` | the apps it needs built: `heimdall_v2`, `kraken_doa_v2` |
| `tools`, `python` | programs / modules it needs; missing = skipped |
| `after` | suites that must have ended before it starts |

The command gets `KT_ROOT` (the checkout), `KT_OUT` (its scratch folder, empty
at the start), `KT_JOBS`, `KT_PORT` (the first of 99 free ports of its own)
and `KT_PYTHON`. It prints one line per check:

```
PASS name
FAIL name: what was expected and what came
SKIP name: why it can't run here
```

and exits 0, 1 (something failed) or 77 (all skipped). A suite without one
PASS line fails, so does a non-zero exit without a FAIL line.

Rules:
- Write into `KT_OUT` only. Start nothing named `heimdall` or `kraken_doa`
  (run.sh's sweep kills them): copy or link the executable as `kt_...`.
- Stop what you started by its pid, never by name.
- Show that a new check can fail: break the code it watches once and see it
  go red before you commit it.
- Wait for a state with a time limit, never a fixed sleep.
- Whole-system tests: `tests/rig/` runs the real heimdall on simulated dongles
  and a real kraken_doa behind it, on any ports (`tests/rig/README.md`).
