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

`decoder_secrets.json` in kraken_doa's cwd (Docker: `/data/kraken_doa`),
receiver-wide (not per VFO): every VFO running the plugin gets every entry.

```json
{"version":1,"options":{"lora.keys":[{"label":"Ops","value":"<key>","keep":false}]}}
```

- Written owner-only and atomically: `tlscert::write_private_file` (mode
  0600 whatever the umask; Windows a DACL of the user, SYSTEM, the
  Administrators - the server.key pattern) to `decoder_secrets.json.tmp`,
  then `fs_replace`. A failed write: in use, "not saved" on the page.
- Read once at startup (`decsecret::load`, after the plugin scan); an entry
  that isn't valid is dropped with a count, never printed; the file is
  chmod 0600 again.
- Limits (`kp::wire`): label 1-64 characters of text (`clean_text`), value
  1-1024 printable ASCII, 16 entries per option.
- In memory: `dig::secrets` (`src/digital/dig_secrets.cpp`, no file or
  network code so the offline tools that link `src/digital/` have it),
  a generation that moves with every change.
- Kept out of: `doa_settings.json` (a `DIGITAL_OPT` on a secret key is
  refused; `options_from_string` - `DECIMATORS:` - and trunk systems'
  options drop secret keys), `dig::Options` (so `decimator_info`,
  `status_json`, recordings' metadata and Send IQ never see them), git
  (`.gitignore`, `.githooks/pre-push` blocks it), the assistant's shell
  (`SECRETS` in `src/ai_sandbox.cpp` and `ai/kraken_ai.py`).

## Commands (page only)

`decoder_secrets.cpp`, taken in `ControlHandler::apply_command` before
anything prints the command:

```
DIGITAL_SECRET:<plugin>.<key>:set:<label>:<value>   add, or replace that label's value (Keep stays; off for a new one)
DIGITAL_SECRET:<plugin>.<key>:del:<label>
DIGITAL_SECRET:<plugin>.<key>:keep:<label>:0|1
```

label and value percent-encoded (`%XX`; the page encodes every byte). As
`POWER:` / `ANT_BIAS:` / `SUBMIT_*`: only from a page's own socket
(`handle_page_message`), never the settings replay, a scanner, the web
mapper, the assistant or a test transmission's commands; refused while a
playback runs. Never echoed (no `sync_cmd`), never persisted with the
settings. What is printed of one is `decsecret::log_form`:
`DIGITAL_SECRET:<plugin>.<key>:<op>` - also when refused, malformed or
caught by `apply_command`'s handlers, and for a `DIGITAL_OPT` on a secret
key (`...:<withheld>`).

To the pages, on every change and to a connecting page
(`get_connect_sync_messages`): labels and Keep only -

```json
{"decoder_secrets":{"lora.keys":[{"label":"Ops","keep":false}]},"decoder_secrets_test":true}
```

(`decoder_secrets_test` only while a playback's test keys are in use), and
after a refusal `{"decoder_secrets_notice":"<why>"}`.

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
"" = scope ends; sent only on a change). The engine asks per item
(`hide(r)`): the scope is not empty and not every label is an entry of the
plugin's secret options with Keep on (an unknown label: not kept). So
switching Keep on counts for the next item, no restart.

Hidden (shown live on the page, nothing else):

| output | page | withheld from |
|---|---|---|
| event | yes (`status_json`) | decoder log record; the assistant's `get_decoder`, `wait_for` (`status_json(..., withhold_private)`) |
| table row / detail | yes | the assistant's `get_decoder` tables - the whole row (a row with clear and private cells is not split; its last update decides) |
| map point | yes (`map_json`) | decoder log position; the assistant's `get_map_points`, `get_decoder` |
| raw frame | - | decoder log (Log All) |
| text message | - | incidents and the decoder log message record |
| talker label | yes (DF panel, rdf status) | the assistant's `get_bearings` (`rdfmap::status_message(.., true)`); Voice to Text's transcript label |
| talker / packet position | - | array calibration samples (cleared at the source; `array_cal.cpp` untouched) |

The talker ID stays (it comes from the clear header). `rdf_session.bin`
and the bearing history store only the ID. Facts, `valid`, audio and the
plugin's log (stderr tail) are not scoped (SDK). The web mapper forwards
none of the decoders' output.

## Page

`kraken_doa.html` `digSecretsRender`: one block per decoder tab and secret
option, under the VFO rows (`#info-dec-secrets`) - not in each VFO's row,
because the store is the receiver's and the 4 Hz rebuild of the rows would
throw away a key being typed. The option's label with its `?` (the
plugin's `help`: authorized private channels only, never key recovery);
the entries - name, Keep (a button lit while on; title says what it does),
remove (trash, `uiConfirm` "Remove"); the add row - Name, Key
(`type="password"`, `autocomplete="new-password"`, no spellcheck /
autocorrect), Add; both fields emptied after Add. The add row is built once
per tab, only the list is redrawn. "Withheld" when a VFO runs the plugin
untrusted, "Test keys" during a playback with test keys (the add row off).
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
  in no file of the run folder but `decoder_secrets.json` (mode 0600), not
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
  plugin's cmdline / environ; in files only in `decoder_secrets.json` (0600)
  and the plugin's own scene / catalogue.
- main's page against this receiver: no key control, the plugin's other
  options drawn, no console error.

Not run here: the MinGW / zig syntax checks (not installed), a real
KrakenSDR, Windows' DACL path of `write_private_file`, macOS.
