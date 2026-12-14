# Decoder secret options (private-channel keys)

A plugin option that holds a secret - the lora plugin's Meshtastic
private-channel keys - is a SECRET option (`kp::Option::secret`,
`plugins/SDK.md` *Secret options and private output*). Its entries never
travel as an option value: a value would be echoed to every page
(`sync_cmd`), saved per VFO in `doa_settings.json` (`DECIMATORS:`), copied
into every IQ recording's `.sigmf-meta` (`krakensdr:vfos`) and Send IQ, and
shown to the AI assistant (`get_decoder` / `decimator_info`). They have a
path of their own.

The rule (`kraken_doa_v2/CLAUDE.md` *Decoders*): decrypt only with published
default keys or keys the user entered themselves through this store; never
guess, derive, recover or brute-force a key.

## Requirements (2026-12-04, Carl)

- R1 a key is a secret: never logged, masked on the page, never sent back to
  any browser, not in config exports, recordings' metadata or uploads, not
  visible to the AI assistant, not in screenshots (the page never holds a
  stored key).
- R2 decoding is scoped to the channels with the user's keys; no key
  recovery or guessing.
- R3 the page says it is for AUTHORIZED private channels and never recovers
  or brute-forces keys - in the option's `?` (the plugin's `Option::help`).
- R4 decoded private traffic is shown live only, unless the user switched on
  Keep for that entry (default off): only then is it logged or given to the
  assistant.

## Store

`secrets/decoder_secrets.json` under kraken_doa's cwd (Docker:
`/data/kraken_doa/secrets/`), receiver-wide (not per VFO): every VFO running
the plugin gets every entry. The folder is the unit of protection:
`decsecret::load` creates it 0700 at startup, before any plugin can start,
also when there are no keys; the AI sandbox of an untrusted plugin masks
the whole folder (bwrap: a tmpfs on it; macOS: a `subpath` deny; the
assistant's own shell: `SECRETS` in `ai/kraken_ai.py`). A mask on the file
itself would not do: bwrap puts `/dev/null` over a file that exists at the
plugin's start, so a store created later, or replaced by the save's rename,
was readable by the plugin (found by review; the folder's tmpfs hides
whatever the real folder holds, created or renamed later).

```json
{"version":1,"options":{"lora.keys":[{"label":"Ops","value":"<key>","keep":false}]}}
```

- Written owner-only and atomically: `tlscert::write_private_file` (mode
  0600 whatever the umask; Windows a DACL of the user, SYSTEM, the
  Administrators - the server.key pattern) to `secrets/decoder_secrets.json.tmp`,
  then `fs_replace`, then `fs_fsync_dir` (as the settings store; on the uWS
  loop thread - a rare user action, a few ms). A failed write: in use, "not
  saved" on the page.
- Read once at startup (`decsecret::load`, after the plugin scan), never
  through a symlink (`O_NOFOLLOW`), only a regular file of this user, made
  0600 before it is read; an entry that isn't valid is dropped with a count,
  never printed.
- A store that exists but can't be used - not readable, a symlink, not a
  regular file of this user, the folder a symlink or someone else's - is
  left as it is and BLOCKS every change: one line on stderr, the pages get
  `"decoder_secrets_unusable":"<why>"` and the keys block shows "Store
  unreadable" (its add row off); never silently replaced. A file that is
  not JSON is moved aside, owner-only, to
  `secrets/decoder_secrets.json.corrupt-<UTC time>` with one stderr line,
  and a fresh store starts.
- Limits (`kp::wire`): label 1-64 bytes of text (`clean_text`; the page
  counts bytes too), value 1-1024 printable ASCII, 16 entries per option.
- In memory: `dig::secrets` (`src/digital/dig_secrets.cpp`, no file or
  network code so the offline tools that link `src/digital/` have it),
  a generation that moves with every change.
- Kept out of: `doa_settings.json` (a `DIGITAL_OPT` on a secret key is
  refused; `options_from_string` - `DECIMATORS:` - and trunk systems'
  options drop secret keys), `dig::Options` (so `decimator_info`,
  `status_json`, recordings' metadata and Send IQ never see them), git
  (`.gitignore` - `secrets/` and a copy named `*decoder_secrets*.json*` in
  any letter case, in both -, and `.githooks/pre-push` blocks the same plus
  anything under `kraken_doa_v2/secrets/`; the sources `decoder_secrets.cpp`
  / `.hpp` pass), the assistant's shell and untrusted plugins
  (`SECRETS` in `src/ai_sandbox.cpp` and `ai/kraken_ai.py`: the folder).
- Memory: the copies that held a value are zeroed after use where it is one
  line (the file buffer, the `SECRETS` payload on both ends, a dropped
  entry); the pages' view copies labels and Keep only. The process is not
  made non-dumpable: a core dump of kraken_doa or of a plugin can hold keys.
- Downgrade: an older `kraken_ai.py` / `ai_sandbox.cpp` does not name the
  folder, so with an older build the store is not masked from the
  assistant's shell or an untrusted plugin.

## Commands (page only)

`decoder_secrets.cpp`, taken in `ControlHandler::apply_command` before
anything prints the command:

```
DIGITAL_SECRET:<plugin>.<key>:set:<label>:<value>   add, or replace that label's value (Keep stays; off for a new one)
DIGITAL_SECRET:<plugin>.<key>:del:<label>
DIGITAL_SECRET:<plugin>.<key>:keep:<label>:0|1
```

label and value percent-encoded (`%XX`; the page encodes every byte).
`set` and `keep:1` work for an installed plugin's secret option; `del` and
`keep:0` for anything stored, so the entries of a plugin since removed (or
an option renamed) can be removed - every decoder tab lists them under
"Keys of decoders not installed", each with its trash button.

As `POWER:` / `ANT_BIAS:` / `SUBMIT_*`: only from a page's socket
(`handle_page_message`), never the settings replay, a scanner, the web
mapper, the assistant or a test transmission's commands; refused while a
playback runs. "A page" is any WebSocket client that passes the Host /
Origin checks and, if one is set, the API token - a client that sends no
Origin header (a script on the LAN) counts too when no API token is set.
Set the API token on a receiver others can reach. Never echoed (no
`sync_cmd`), never persisted with the settings.

What is printed of one is `decsecret::log_form`, made only of what was
validated: `DIGITAL_SECRET:<plugin>.<key>:<op>` where the option is an
installed plugin's secret option or a stored one and the op is set / del /
keep - anything else is the literal `<malformed>`, never a piece of the
command (a value can sit in any position). The same for a refused,
malformed or caught command (`apply_command`'s handlers, the trunk and
playback refusals) and a `DIGITAL_OPT` on a secret key
(`DIGITAL_OPT:<vfo>:<key>:<withheld>`). The assistant's commands are
printed through `decsecret::ai_log_form`. Every `DIGITAL_OPT` - the page's,
the assistant's, a refused one - is printed with its value only for a
declared, non-secret option of an installed plugin, else `:<withheld>` (a
near miss such as `KEYS`, `keys` or `x.Keys` may hold what the user typed
or gave the assistant as a key).

To the pages, on every change and to a connecting page
(`get_connect_sync_messages`): labels and Keep only -

```json
{"decoder_secrets":{"lora.keys":[{"label":"Ops","keep":false}]},"decoder_secrets_test":true}
```

(`decoder_secrets_test` only while a playback's test keys are in use,
`decoder_secrets_unusable` while the store can't be used), and after a
refusal `{"decoder_secrets_notice":"<why>"}`.

## To the plugins

Wire `SECRETS` (10, host -> plugin): `key\0` then `label\0value\0` per
entry, the whole list of one option; sent by the engine's `send_settings`
after a (re)start and whenever the generation moved, the buffer zeroed
after. A plugin running sandboxed because the assistant changed it and the
user hasn't trusted it (`aisandbox::must_sandbox_exe`) gets empty lists;
its status says `secrets_withheld` and the page shows "Withheld"; it gets
its entries once it is trusted through the normal path (`kraken_ai.py
trust <id>`, which rewrites `ai/state/sandboxed_plugins.json`) and its
decoder restarts. A plugin
drops an `OPTION` for a secret key (SDK). Keys travel only in the pipe:
never in the plugin's argv or environment.

## Private output (R4)

The plugin wraps output decoded with a secret entry in
`kp::PrivateScope` (wire `PRIVATE` 49: the entries' labels joined by `\n`,
"" = scope ends; sent only on a change). `dig::secrets::parse_scope` reads
the payload; the invariant of `dig::secrets::kept`: **true only if the full,
untruncated label list was parsed and every label is an entry of one of the
plugin's secret options with Keep on**. Every doubt fails closed - a
payload over 4096 bytes, over 32 labels, an empty label, one `clean_text`
would change (control characters, invalid UTF-8): the scope is private and
never kept; an unknown label is not kept. The engine asks per item, so
switching Keep on counts for the next item, no restart.

Where it is decided: the engine's `may_leave(r)` (= not `hide(r)`), passed
to every `deliver_*` that hands something on beyond the page's live view -
`deliver_record` (the decoder log), `deliver_message` (incidents),
`deliver_voice_tap` (Voice to Text), `deliver_record_voice` (the
recorder's voice track), `deliver_brg_voice` (the bearing audio, written
to its store; `bearing-audio.md`) - which drop the item when it may not
leave;
trunk reports in such a scope are not followed. The consumers know nothing
of the rule. Talker spans carry `label_private` for the DF consumers.

Hidden (shown live on the page, nothing else):

| output | page | withheld from |
|---|---|---|
| event | yes (`status_json`) | decoder log record; the assistant's `get_decoder`, `wait_for` (`status_json(..., withhold_private)`) |
| table row / detail | yes | the assistant's `get_decoder` tables - the whole row (a row with clear and private cells is not split; its last update decides) |
| map point | yes (`map_json`) | decoder log position; the assistant's `get_map_points`, `get_decoder` |
| raw frame | - | decoder log (Log All) |
| text message | - | incidents and the decoder log message record |
| talker label | yes (DF panel, rdf status) | the assistant's `get_bearings` (`rdfmap::status_message(.., true)`); Voice to Text's transcript label (the talker's ID only) |
| audio sent in the scope | played live | Voice to Text, the recorder's voice track, the bearing audio (no audio stored for that transmission; by the same gate as the recorder's, not tested end to end) |
| trunk report | - | the trunk follower (not followed) |
| talker / packet position | - | array calibration samples (cleared at the source; `array_cal.cpp` untouched) |

The talker ID stays (it comes from the clear header). `rdf_session.bin`
and the bearing history store only the ID: the bearing history gets a
talker's label through `tdoa::history_label` (`talker_doa.hpp`), "" when
the frame's `TalkerFrame::label_private` is set - carried from the span,
packet or spatial report that named the talker (`TalkerDoa::update`) -,
and an empty label leaves the directory's as it was (one learned in the
clear stays; 2026-12-15, `bearing-history.md` "IDs in the history"). Talker IDs, bearings, sequence
numbers, packet counters and the facts' counts still show the assistant
THAT private traffic exists, and from whom - only its content is withheld.
Facts, `valid` and the plugin's log (stderr tail) are not scoped (SDK). The
web mapper forwards none of the decoders' output.

## Page

`kraken_doa.html` `digSecretsRender`: one block per decoder tab and secret
option, under the VFO rows (`#info-dec-secrets`) - not in each VFO's row,
because the store is the receiver's and the 4 Hz rebuild of the rows would
throw away a key being typed. The option's label with its `?` (the
plugin's `help`: authorized private channels only, never key recovery);
the entries - name, Keep (a button lit while on; title says what it does),
remove (trash, `uiConfirm` "Remove"); the add row - Name (64 bytes at
most, counted with `TextEncoder`), Key, Add; both fields emptied after Add.
The Key field is masked without being a password field where the browser
supports `-webkit-text-security` (`CSS.supports`: Chromium, Safari, Firefox
119+): `type="text"` with the disc mask, `autocomplete="off"`,
`data-1p-ignore` / `data-lpignore` / `data-bwignore` - so a browser's
password manager has no password field to offer to save (a copy of a
channel key outside the receiver). Elsewhere it falls back to
`type="password"` + `autocomplete="new-password"`. Checked in headless
Chromium (the mask applied, `type="text"`); Firefox and Safari's password
managers not checked. The add row is built once per tab, only the list is
redrawn. "Withheld" when a VFO runs the plugin untrusted, "Test keys"
during a playback with test keys, "Store unreadable" when the receiver's
store can't be used (the add row off in the last two).
An older page: the option is hidden (it reads the sixth field). An older
receiver: no `secret` flag - the option stays hidden.

## Debug playback

A catalogue entry (`plugins/<id>/tools/testsignals.json`) may carry invented
test keys:

```json
"vfo": {"secrets": {"keys": {"Test A": "<invented key>"}}}
```

No value reaches a page here either: the catalogue the Debug Playback box
gets (`{"playback":...}`, `catalogue_for_page`) has each entry's
`vfo.secrets` as its labels only (`{"keys": ["Test A"]}`) and no
`DIGITAL_SECRET` command - a user's own catalogue entry could hold a real
key.
`apply_session` puts the test keys in place of the user's store in memory for that
playback (`decsecret::playback_begin`; Keep off); the file is untouched and
the user's entries come back at stop (`playback_end`), or when an entry
without test keys or a recording is played - a played recording uses the
user's keys.

## Tests (2026-12-04, x86_64, no hardware)

A TEST receiver (a copy of the tree, ports moved, a fake heimdall streaming
a 5-channel UCA scene), headless Chromium (two pages: one driven with real
mouse and key events, one recording every WebSocket frame it received from
its connect), the MCP server called with its bearer token, and a scratch
plugin (not committed) with a secret option that reports the entries'
count and an FNV-1a hash of their values as a fact - never a value - and
sends events, table rows and details, map points, packet talkers with a
position, messages and raw frames inside a `PrivateScope` per entry.

- Leak hunt with a random marker as the key, entered through the page:
  the marker was in no frame the second page received (text or binary),
  in no file of the run folder but `secrets/decoder_secrets.json` (mode 0600), not
  in the verbose stdout / stderr - also after rejected and malformed
  `DIGITAL_SECRET`s, a `DIGITAL_OPT` on the secret key and two refused
  `set_decoder_option` calls -, not in the IQ recording's `.sigmf-meta`,
  in no MCP tool output (get_decoder, get_screen, list_decoders, wait_for,
  get_map_points, get_bearings, search_decoder_log), not in the plugin's
  `/proc/<pid>/cmdline` or `environ`; the plugin's hash matched.
- Live only: Keep off - the private events showed on the page, the decoder
  log (Log All) and the assistant's tools had only the public ones, no
  private talker label in get_bearings; Keep on (a click) - the next ones
  were logged and given to the assistant; Keep off again - new private
  ticks stopped reaching the log and the assistant while the page kept
  showing them. No restart.
- A second marker put as `kdmkhsecret.keys=` into the saved VFO
  (`doa_settings.json`): the replay dropped it (not in the VFO options, never
  sent to the plugin, in no frame, log or tool output).
- Untrusted (`ai/state/sandboxed_plugins.json`): the plugin got an empty
  list, its status `secrets_withheld`, the page "Withheld"; trusted again
  (the list rewritten without it, as `kraken_ai.py trust` does), the entry
  arrived after the decoder's restart. (Deleting the list file instead
  leaves the mark in memory - `ai_sandbox.cpp` keeps what it read when
  the file is gone - so the plugin stays withheld until the next start.)
- Debug playback with a catalogue entry's `vfo.secrets`: the plugin got the
  test key, the page "Test keys"; the entry's own `DIGITAL_SECRET` command
  and a page's during the playback were refused; the file kept the user's
  key; after stop the user's entry was back. A played recording kept the
  user's key and refused a page's Keep.
- UI: add (Name, masked Key, Add - the key field emptied), Keep, remove
  through the page's confirm dialog; the page never held the value (its
  state and DOM checked).
- Offline host: every summary section with a private label (talker
  packets, rows and details, map points, talker bearings) carries the
  `[private ...]` prefix (talker bearings lacked it at first - found by the
  lora plugin's tests; the array plugins' spatial section is fixed the same
  way, by code only).
- The live path of a private talker label (TalkerDoa -> the rdf status ->
  `get_bearings`): Keep off, the talker's ID with an empty label; Keep on,
  its label.

With the real `lora` plugin (`plugins/lora`, option `keys`; its scene
`scene_mesh_private`: Team AES-128, Field AES-256, a node with the same
channel hash and another key, one never entered, a public-key DM), the same
TEST receiver with the fake heimdall replaying the scene's cu8:

- Debug playback `lora-mesh-private` started from the page (Generate, Play):
  the plugin's fact named Team and Field, the page "Test keys"; Team / Field
  texts, NodeInfo and the position of !b2000003 in the events, the node
  table and the map; the entry's Check 8 / 8 within 5 deg; the other nodes
  header only. The page's catalogue had `"secrets":{"keys":["Team","Field"]}`.
  Stop brought the user's entries back.
- Keys typed into the page (real key events): Team only - its traffic
  decoded, Field header only; Field by pasting the channel URL; an invalid
  entry named "NOT USED" by its label in the fact; a wrong key under the
  name Team decoded only the node that uses it; removing the Field entry
  while streaming stopped its decoding at once. The node rows and talker
  labels already shown stay on the page and stay private: a removed label
  is unknown, so not kept - get_decoder kept the rows withheld and
  get_bearings gave the talkers an empty label.
- Keep off: the texts, names and position were on the page and in none of
  the decoder log, get_decoder (events, rows), get_map_points, get_bearings
  labels, wait_for, search_decoder_log; a private node's row is withheld
  whole. Keep on for Team: Team's content reached the log and the tools,
  Field's did not.
- Leak hunt with the real test strings (both keys as base64, unpadded, hex,
  raw bytes; the wrong key; the channel URL and its body): in no frame of
  the second page (catalogue included), no log, no MCP output, not in the
  plugin's facts or stderr tail, the recording's `.sigmf-meta`, the
  plugin's cmdline / environ; in files only in `secrets/decoder_secrets.json` (0600)
  and the plugin's own scene / catalogue.
- main's page against this receiver: no key control, the plugin's other
  options drawn, no console error.

### Review fixes (2026-12-04, round 3)

An independent review found an untrusted plugin reading the store, raw
key text in log lines, fail-open scopes and more. Each fix has a test on
the TEST receiver (the reviewer's proving sequence adapted, plus new
ones); the "before" results are the reviewer's on the same code:

- Untrusted plugin (the reviewer's "steal" plugin, the real bwrap path):
  started before the first key existed, then 4 rewrites of the store while
  it ran (2 keys added, a Keep toggle, a third key), and restarted with the
  store there - it never read a value (the folder it sees is empty: a tmpfs);
  before: it read every key after the first save.
- Malformed `DIGITAL_SECRET`s with a marker key in every position (no
  colon, as the op, as the option, after keep, in a `DIGITAL_OPT`'s VFO
  field) and the assistant's near-miss `DIGITAL_OPT`s: no 16-character piece
  of the marker in any log line; before: the whole key.
- Scopes: a randomized generator (300 000 label lists, 0-1000 labels,
  repeats, unknown and unclean labels at random positions, payloads around
  4096 bytes): no list kept that holds a non-Keep label or was cut (a model
  of the old code kept 94 925 of them); live, the reviewer's fuzz plugin's
  11 cases: only the exact Keep scope reached the log and the assistant.
- The store: corrupt (moved aside 0600, a fresh store), a symlink, mode
  000, the folder a symlink - each blocked, left as it was, the page told.
- Audio in a scope, the recorder's voice track: Keep off silence, Keep on
  the tone. Voice to Text's label: by code only (no whisper model here).
- An entry of a plugin not installed: listed in the decoder tab, removed
  with its trash button; `set` / `keep:1` on it refused.
- The page: the key field a text field with the disc mask in headless
  Chromium, no password field; a 30-character / 90-byte name refused.
- A plugin throwing on every block for 12 s: one line, with the message
  type, nothing of the exception's text.
- The hook and `.gitignore` in a scratch repository: 11 names of the store
  and its copies blocked and ignored, the sources not.

Not run here: the MinGW / zig syntax checks (not installed), a real
KrakenSDR, Windows' DACL path of `write_private_file`, macOS.
