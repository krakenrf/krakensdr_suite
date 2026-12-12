# HTTPS certificate of the web UI (port 8080)

The page is HTTPS only (the browser needs a secure page for audio and the
microphone). Since the PR #5 follow-up (2026-11-23) each receiver has its
own small certificate authority (CA): users install the CA once per device,
and the server certificate it signs can then be re-issued at any time (new
address, expiry, update) without a warning or a new install. PR #5's first
version (one self-signed certificate, renewed in place) made everyone trust
it again after every renewal and rename, broke on OpenSSL 1.1.1 (two Basic
Constraints extensions: `ERR_CERT_INVALID`, no way to click through), never
picked up a new IP and overwrote users' own certificates.

This file is the contract `scripts/make-cert.sh` (Linux / macOS / Docker),
kraken_doa's in-process generator (`src/utils/tls_compat.cpp`, Windows and
any platform without the openssl CLI) and the page share. Sections marked
*(contract)* are fixed; change them in all three places at once.

## Files *(contract)*

In kraken_doa's working directory (`kraken_doa_v2/`, `/data/kraken_doa` in
Docker). All gitignored; only the CA certificate is ever served.

| File | What | Mode |
|---|---|---|
| `krakensdr-ca.key` | the receiver's CA key (RSA 3072) | 0600 |
| `krakensdr-ca.crt` | the CA certificate - what users install | 0644 |
| `server.key` | the server key (RSA 2048): created once, KEPT for every re-issue (the planned receiver mesh pins it; native apps may pin it) | 0600 |
| `server.crt` | the server certificate followed by the CA certificate (uSockets loads it with `SSL_CTX_use_certificate_chain_file`) | 0644 |
| `cert_options` | a line `scope=narrow` or `scope=wide` (Fine rule 5) and, while a new CA is asked for, a line `new_ca=1` (rule 29); written by kraken_doa (`CERT_SCOPE:`, `CERT_NEW_CA:`), read at the next start - `new_ca=1` is taken out once the new CA is made; missing = narrow | 0644 |
| `krakensdr-ca.YYYYMMDD.retired.crt` | a replaced CA's certificate (`-2`, `-3` ... the same day; rule 2; certificates only, rule 25) - lets the page name the CA devices should remove. Its key is deleted - unless the CA was not a receiver's (next row) | 0644 |
| `krakensdr-ca.key.retired-YYYYMMDD` | the key of a replaced CA without `O=KrakenSDR receiver` (a user's own CA put at our file names): kept, never deleted (rule 32) - a secret (rule 21), usually of an unconstrained CA | 0600 |
| `server.crt.replaced-YYYYMMDD` | a migrated (legacy) `server.crt`'s copy (rules 15, 25) | 0644 |
| `<file>.unreadable-YYYYMMDD` | a key that can't be used, or a certificate file that held a private key, moved aside (rules 12, 25, 27) - a secret | 0600 |

## Names *(contract)*

- `<host>`: the SYSTEM host name (Fine rules 6, 24): `KRAKEN_CERT_HOST`
  (Docker; trimmed and lowercased, not cut at a dot), else `hostname -s`; on
  macOS `scutil --get LocalHostName`; Windows `gethostname()` - each cut at
  the first dot and lowercased. Usable = one DNS label (1-63 of `a-z 0-9 -`,
  not starting or ending with `-`); else only `localhost` and (wide scope)
  IPs are named, the CN is `localhost`, and the page says why. The name avahi
  announces when it differs (an mDNS name conflict: the second `krakensdr`
  becomes `krakensdr-2`) is an EXTRA name, never `<host>` (rule 24).
- The wanted DNS names: `<host>`, `<host>.local`, avahi's other name and its
  `.local`, `<host>.<d>` only for a search domain `<d>` the Host allow-list
  trusts (`lan`, `home`, `localdomain`, `home.arpa`) on the LAST `search`
  line or the `domain` line of `/etc/resolv.conf` (Windows: the adapters' DNS
  suffixes; rule 30), `localhost`, and each name in `KRAKEN_CERT_NAMES`
  (comma- or space-separated, added; rule 4).
- The server certificate's DNS names: the wanted names the CA permits (one
  it doesn't is left out and reported, `names_not_covered`: rule 18) plus
  every exact name the CA permits (rule 35).

## Scope *(contract)*

| | narrow (default) | wide (opt-in on the page) |
|---|---|---|
| CA name constraints, DNS | exactly the wanted names (as they were when the CA was made) | those, plus every name under `local` and `lan` |
| CA name constraints, IP | `127.0.0.1/32`, `::1/128` only | `10.0.0.0/8`, `172.16.0.0/12`, `192.168.0.0/16`, `100.64.0.0/10`, `127.0.0.0/8`, `fc00::/7`, `::1/128` |
| server certificate's IPs | `127.0.0.1`, `::1` | those plus the current private IPv4 addresses (Fine rule 8) |
| opened by IP | the usual warning (click through) | trusted while the address is in a private range |
| risk if the CA key leaks | it can vouch only for this receiver's names, and only as a TLS server (Fine rule 16) | it can impersonate any `.local` / `.lan` name and any private IP (router, NAS) as a TLS server to devices that installed it |

An IP permitted subtree is required in narrow scope: with no iPAddress
entry at all, RFC 5280 leaves IP names UNconstrained. Every name in the
server certificate must lie inside the CA's constraints - one outside fails
the whole certificate, including its other names.

## The CA *(contract)*

- Subject `CN=KrakenSDR <host> CA <YYYY-MM-DD>, O=KrakenSDR receiver`
  (`<host>`'s first 40 characters, the date in UTC: Fine rules 1, 17; the
  date tells two CAs apart on a device).
- `basicConstraints = critical, CA:TRUE, pathlen:0`,
  `keyUsage = critical, keyCertSign, cRLSign`, subject key identifier,
  `extendedKeyUsage = serverAuth` (rule 16), `nameConstraints = critical,
  ...` per scope. Validity 3650 days.
- A NEW CA (new key; the old certificate kept as `.retired` - not a
  symlinked one -, its key deleted - unless the CA was not a receiver's: then
  the key is kept as `krakensdr-ca.key.retired-YYYYMMDD`, rule 32) when: there is
  none (or its key doesn't fit it, or it is no CA); `krakensdr-ca.key` can't
  be used (moved aside, rule 12); one of the host's OWN names (`<host>`,
  `<host>.local`) is outside its DNS constraints - a rename (rule 18; any
  other wanted name outside them - avahi's conflict name, another network's
  search domain, a `KRAKEN_CERT_NAMES` name added later - is left out of the
  server certificate instead); the scope in `cert_options` differs from the
  CA's, or it has no name constraints, no DNS or no IP subtree (rules 3,
  18); it isn't limited to serverAuth (rule 16); it expires within 365 days;
  it starts more than a day after a clock known to be synchronized (rule
  23); a re-issue is due while its key is missing (rule 31 - a date alone
  never is: rule 23); `--new-ca` or `new_ca=1` in `cert_options` (the
  page's New certificate authority, rule 29). Every device must then install
  the new one.
- Optional: the same CA on several receivers - copy `krakensdr-ca.key` /
  `.crt` from one to the others (before their first start, or later: the
  next start re-issues the server certificate from the copied CA - Fine
  rule 22); one install then covers them all, as long as each receiver's
  OWN names (`<host>`, `<host>.local`) are inside its constraints: make the
  CA on the first receiver with the others' host names in
  `KRAKEN_CERT_NAMES` and `--new-ca`. Wide scope alone is not enough - it
  permits `<host>.local` but not the bare `<host>`, so the receiver it is
  copied into makes a new CA of its own (Fine rule 18). Each receiver's
  server certificate then names the others too (every exact name the CA
  permits stays in it: rule 35) - nothing new: the shared key can sign them
  for any of them anyway.

## The server certificate *(contract)*

- Subject `CN=<host>, O=KrakenSDR receiver` (`CN=localhost` when there is no
  usable host name); `basicConstraints = critical, CA:FALSE`,
  `keyUsage = critical, digitalSignature, keyEncipherment`,
  `extendedKeyUsage = serverAuth`, authority / subject key identifiers,
  `subjectAltName` = the server certificate's DNS names (Names) + IPs per
  scope. Validity 824 days (one under the 825 Apple accepts for a server
  certificate trusted through a user-installed CA; Fine rule 33).
- Re-issued with the SAME key when: its DNS names, IPs or CN differ from the
  wanted ones; fewer than 60 days left (or expired); it does not verify
  against the current CA, or `server.crt` isn't exactly it followed by the
  CA certificate; it doesn't match `server.key`; `--force`; and - only when
  nothing else is due - it starts more than a day after a clock known to be
  synchronized (rule 23: never on a suspect clock, and never a reason for a
  new CA).

## Managed or not *(contract)*

- Managed: `server.crt` verifies (no time check: Fine rule 10) against
  `krakensdr-ca.crt`; or it is self-signed with a legacy subject (rule 15):
  `O=KrakenSDR receiver` (PR #5's) or exactly `CN=krakensdr` (install.sh /
  Docker / Windows before PR #5); or it was issued by an earlier CA of ours
  (rule 22: one of the folder's retired CAs, or by its names a deleted or
  replaced one). A legacy one is migrated (its copy kept as
  `server.crt.replaced-YYYYMMDD`): a CA is created and the server
  certificate issued with the EXISTING `server.key`.
- Anything else - a user's own certificate - and any `server.crt` /
  `server.key` that is a symlink: never touched ("not managed").

## Fine rules *(contract, settled 2026-11-23)*

The script and the in-process generator must agree on every detail, or
each re-issues what the other made. Where the two first implementations
differed, this is the rule both follow (the orchestrator's choice; a later
change goes into both and this list):

1. **Dates in UTC**: the CA's CN date and the retired-file date.
2. **Retired CA**: `krakensdr-ca.YYYYMMDD.retired.crt`, then `-2`, `-3` ...
   by which names exist; only a readable, non-symlink CA certificate is
   retired; its key is deleted.
3. **An existing CA's scope**: wide when its permitted IP subtrees include
   `10.0.0.0/8`; narrow when it has name constraints without that; a CA
   with NO name constraints is scope `none` and is always replaced by a new
   CA (an unconstrained CA is never kept).
4. **`KRAKEN_CERT_NAMES`**: split on commas and whitespace, lowercased,
   trailing dots removed; an entry that parses as an IPv4 / IPv6 address is
   dropped (browsers never match an address against a DNS name), as is an
   invalid DNS name - each with a note (stderr / the log).
5. **`cert_options`**: lines `scope=VALUE`, spaces around `=` allowed, key
   and value case-insensitive, the last such line wins; `wide` means wide,
   anything else narrow. kraken_doa writes exactly a line `scope=wide` /
   `scope=narrow`, then - while a new CA is asked for (rule 29) - a line
   `new_ca=1`, each with a newline.
6. **Host name**: `KRAKEN_CERT_HOST` trimmed of whitespace and lowercased,
   NOT cut at a dot (a dot makes it unusable); every other source cut at the
   first dot and lowercased. Usable = one DNS label, 1-63 of `a-z 0-9 -`,
   not starting or ending with `-`. Unusable -> `CN=localhost`, DNS names
   `localhost` + `KRAKEN_CERT_NAMES`.
7. **avahi**: busctl, then gdbus (2 s timeouts each, after avahi's GetState
   has settled, waiting at most 3 s for it), then `avahi-resolve -a` on a
   private IPv4 address accepting only a `.local` answer, then the system
   host name.
8. **Wide scope's addresses**: the IPv4 addresses of interfaces that are up,
   without `lo`, 127/8 and 169.254/16, and only those inside the CA's
   private ranges (10/8, 172.16/12, 192.168/16, 100.64/10); plus 127.0.0.1
   and ::1. Compared with the server certificate as a set.
9. **Validity**: notBefore = now - 1 h; notAfter = notBefore + 824 days
   (server; rule 33) / 3650 days (CA). Re-issue below 60 days left (or expired); a
   new CA below 365 days left.
10. **Verification** for "issued by our CA" / "managed": chain and signature
    WITHOUT the time check (`-no_check_time`); time is only the rule above.
11. **An unparseable `server.crt`** (the file exists, no certificate in it):
    failure - exit 1 / an error, every file untouched.
12. **An unreadable / unparseable key** (`server.key` or `krakensdr-ca.key`):
    never deleted or overwritten.
    - Permission denied (the file belongs to another user, e.g. after
      `sudo ./run.sh`): failure - exit 1 / an error naming the file and
      "check its owner", every file untouched; never a new CA because of it.
    - Readable but not a key we can use (encrypted, garbage): if
      `server.crt` is a user's own certificate - not managed, nothing
      touched. Otherwise the file is moved aside to
      `<name>.unreadable-YYYYMMDD` (`-2`, `-3` ...; UTC) and a new key is
      made (`issued`; for the CA key `ca-created`).
13. **Modes**: `server.key` and `krakensdr-ca.key` set to 0600 on every run
    and every path (`kept`, `issued`, `ca-created`), never following a
    symlink; on Windows the owner-only ACL likewise.
14. **Lock**: `<dir>/.make-cert.lock` (a directory holding its creation time;
    wait up to 10 s; a lock older than 120 s - or dated more than 60 s in
    the FUTURE: a clock set back - is taken over by renaming it away
    atomically first, so two waiters never both take it; removed on exit)
    - taken by the script AND by the in-process generator, so a manual run,
    install.sh and kraken_doa never write at the same time.
15. **Managed - legacy subjects only when self-signed**: the `O=KrakenSDR
    receiver` and exact `CN=krakensdr` rules of "Managed or not" apply only
    to a certificate that is self-issued AND verifies with its own key (PR
    #5's, the old install.sh / Docker / Windows ones). A certificate from any
    other CA is a user's own, whatever its subject. Before a managed
    `server.crt` is ever replaced by a migration, it is copied to
    `server.crt.replaced-YYYYMMDD` (`-2` ...; 0644).
16. **The CA is limited to TLS servers**: `extendedKeyUsage = serverAuth`
    on the CA certificate too (a "technically constrained" CA: a leaked key
    cannot sign code-signing, e-mail or client certificates); an existing CA
    without it is replaced (a new CA).
17. **The CA's CN** is `KrakenSDR <host> CA <YYYY-MM-DD>` with `<host>`
    shortened to its first 40 characters (X.509 limits a CN to 64).
18. **When a new CA, when only a narrower server certificate**: a new CA
    only for the triggers of "The CA" where the wanted name is one of the
    host's OWN names (`<host>`, `<host>.local`) - a rename - and for scope,
    expiry, no / partial constraints (a CA without a DNS subtree, rule 3),
    no serverAuth (rule 16) and `--new-ca`. Other wanted names outside the
    CA's constraints (a new search domain on another network, a VPN's DNS
    suffix, `KRAKEN_CERT_NAMES` added later) are LEFT OUT of the server
    certificate and reported (status notice `names_not_covered` with the
    names; the script prints them): moving between networks must not make
    every device install a new CA. `--new-ca` (or the page, later) takes
    them in.
19. **Download**: `/krakensdr-ca.crt` serves the CA certificate RE-ENCODED
    from the parsed certificate (PEM of the first certificate only) - never
    the file's bytes, which may hold a private key.
20. **Host allow-list**: kraken_doa adds to it the served certificate's
    names that are the host's own (`<host>`, `<host>.local`, avahi's name),
    `KRAKEN_CERT_HOST`'s and `KRAKEN_CERT_NAMES`' names, and `<host>.<d>`
    only for the search domains the allow-list already trusts (lan, home,
    localdomain, home.arpa) - not an arbitrary DHCP search domain (a
    network that sets `search attacker.example` must not open DNS
    rebinding from it).
21. **Secrets everywhere**: `krakensdr-ca.key`, every `*.unreadable-*`,
    `*.key.tmp`, the script's `.make-cert.*` folders are gitignored, blocked
    by `.githooks/pre-push`, and denied to the AI assistant
    (`kraken_doa_v2/ai/kraken_ai.py` `SECRETS`, its sandbox's denyRead),
    and masked in the plugin sandbox (`ai_sandbox.cpp`) - including rule
    32's `krakensdr-ca.key.retired-*` (usually an UNCONSTRAINED key) and any
    other `*.retired-*` key file. Wrapped children (plugins, playback
    generators) also lose the secrets in their ENVIRONMENT
    (`KRAKEN_API_TOKEN`, `KRAKEN_AI_MCP_TOKEN`).
22. **Managed also after the CA was replaced or deleted**: besides rule 15
    and "verifies against `krakensdr-ca.crt`", a `server.crt` is ours when it
    verifies (no time check) against one of the folder's
    `krakensdr-ca.*.retired.crt`, or when BOTH its subject and its issuer
    have `O=KrakenSDR receiver` and its issuer's CN starts `KrakenSDR ` and
    contains ` CA ` (a CA of ours that was deleted, or replaced by a copied
    one - sharing a CA, "The CA"). Such a pair is re-issued from the current
    CA (`issued`, or `ca-created` when there is none), keeping `server.key`.
23. **Clock**: a NEW pair is checked without the time check (the makers set
    the dates). A server certificate whose notBefore is more than one day
    ahead of the clock is re-issued ONLY when the clock is known to be
    synchronized (see below) - never on a suspect clock (it would be dated
    from the wrong time), and a notBefore ahead is never a reason for a new
    CA, also not with the CA key away (rule 31). A CA
    whose notBefore is more than one day ahead is replaced ONLY when the
    clock is known to be synchronized (Linux: `timedatectl show -p
    NTPSynchronized` = yes, or the kernel's adjtimex says synchronized;
    Windows / macOS: assume yes); otherwise it is kept and the status carries
    the notice `clock_suspect` (a Pi without a real-time clock boots with an
    old time - that must never make every device install a new CA). A CA
    whose notBefore is ahead never makes a run fail.
24. **avahi's conflict name** (`<hostname>-N` while another device has the
    name): the OWN names (rule 18) are the system host name's (`<hostname>`,
    `<hostname>.local`); the avahi name is an extra name - in the server
    certificate when the CA covers it, else reported by `names_not_covered`
    with a notice that suggests renaming the receiver. A conflict name that
    comes and goes never makes a new CA. kraken_doa allow-lists the avahi
    name (and its `.local`) directly - it is this device's own mDNS name,
    not a DNS-rebinding source - so the page still answers there (with a
    certificate warning when the CA does not cover it).
25. **Retired and saved copies hold certificates only**: when a CA
    certificate is retired, or a `server.crt` saved (`.replaced-`), only its
    CERTIFICATE blocks are written (0644); a private key found in such a file
    is moved aside like rule 12 (`<name>.unreadable-...`, 0600).
26. **The CA's SHA-256 out of band**: whenever a CA is created - and at every
    start - its SHA-256 fingerprint is printed where only the owner sees it:
    run.sh's / install.sh's terminal and log, the Docker log, kraken_doa's
    startup line; the page and README tell users to compare it with the one
    their device shows before trusting it.
27. **Keys uSockets can load**: a key is usable only as PEM (`-inform PEM`),
    unencrypted; any `ENCRYPTED PRIVATE KEY` / `Proc-Type: 4,ENCRYPTED` key,
    or a DER key, is "unparseable" in rule 12's sense (moved aside when
    `server.crt` is ours; a user's own pair: not managed).
28. **The generator on every start**: kraken_doa runs the in-process
    generator's full logic at EVERY start on every platform (normally after
    the script: then it says `kept`), so a receiver started without run.sh /
    the entrypoint, or without the openssl CLI, still renews and applies the
    scope / a new-CA request.
29. **A new CA on request**: `cert_options` may carry a line `new_ca=1`
    (written by kraken_doa's `CERT_NEW_CA:` - a page socket only, refused
    during a playback, like `CERT_SCOPE:`); the next run of either maker
    makes a new CA (taking in `names_not_covered`) and removes the line. The
    page offers it ("New certificate authority", with the reinstall warning
    in its `?` tip); notices point there, not at the script.
30. **Search domains**: `<host>.<d>` is a wanted name only for a search
    domain the Host allow-list trusts (lan, home, localdomain, home.arpa) -
    the same set as rule 20 - read from the LAST `search` line (what glibc
    uses) and the `domain` line. Any other (e.g. `fritz.box`) is named only
    through `KRAKEN_CERT_NAMES` (which rule 20 also allow-lists). A hostile
    `search com` thus never puts `krakensdr.com` in a CA.
31. **The CA key away**: a missing `krakensdr-ca.key` beside a present,
    valid CA certificate and a server certificate that needs nothing is
    `kept` (a key taken offline); only when a re-issue is due does the
    missing key make a new CA (`ca-created`, with that reason).
32. **A CA key not ours is never destroyed**: retiring a CA whose subject
    lacks `O=KrakenSDR receiver` (a user's own CA put at our file names)
    keeps its key as `krakensdr-ca.key.retired-YYYYMMDD` (0600) instead of
    deleting it.
33. **Validity 824 days** for the server certificate (one day under Apple's
    825 limit), notBefore = now - 1 h.
34. **Housekeeping**: a run sweeps the script's / generator's stage folders
    (`.make-cert.*`) older than one hour, under the lock;
    `names_not_covered` is not reported when the next start makes a new CA
    anyway.
35. **Names in the CA stay**: every EXACT DNS name the CA permits (its own
    names, the search-domain and `KRAKEN_CERT_NAMES` names it was made with)
    stays in the server certificate even when it is no longer wanted right
    now - a DHCP lease lost for a minute (no `search lan`) must not take
    `<host>.lan` out until the next start. The server certificate's DNS
    names = (wanted names the CA permits) + (the CA's exact permitted
    names). Seen on the test Pi 2026-11-23: an Ethernet lease renewal
    re-issued the certificate without `krakensdr.lan`.

## make-cert.sh *(contract)*

`scripts/make-cert.sh <dir> [--force] [--new-ca]` - exit 0 when a usable
pair is there; the last line of output is one of:

| Last line | Meaning | run.sh says |
|---|---|---|
| `kept` | nothing changed | nothing |
| `issued` | server certificate (re-)issued, CA unchanged: devices that installed the CA need nothing | an info line |
| `ca-created` | a new CA: every device must install it (and remove the retired one) | a warning |
| `not-managed` | a user's own certificate, left alone | an info line |

Failure: exit 1, a reason on stderr, the existing files untouched. Bash 3.2
(macOS), OpenSSL 1.1.1 / 3.x / LibreSSL: own config files (`-config` /
`-extfile`), never `-addext` on top of the system's `openssl.cnf`; names read
back with `x509 -text`, not `x509 -ext`.

## kraken_doa *(contract)*

- `GET /krakensdr-ca.crt` (and `/krakensdr.crt`, same response): the CA
  certificate, `application/x-x509-ca-cert`, no token (needed before the page
  can be trusted); without a CA (not managed) the server certificate's first
  certificate - re-encoded from the parsed certificate, never the file's
  bytes (Fine rule 19).
- `system_status.cert` (in the 2 Hz status, only fields that changed cost
  nothing extra - or on change): `{managed, scope, scope_next, ca: {name,
  sha256, not_after}, server: {names: [...], ips: [...], not_after,
  days_left}, names_not_covered: [...], host_conflict, new_ca_next,
  notices: [...]}` with notices `expires_soon` (< 30 days), `name_changed`
  (the host name is not in the served certificate), `addresses_changed`
  (wide scope: a current IPv4 address is not in it), `restart_pending`
  (scope changed, applied at the next start), `names_not_covered` (rule 18),
  `new_ca_pending` (rule 29) and `clock_suspect` (rule 23).
- `CERT_SCOPE:narrow|wide` writes `cert_options`; `CERT_NEW_CA:1|0` writes /
  takes back its `new_ca=1` line (rule 29). Both from a page's own socket
  only, refused during a playback and for a certificate of the user's own;
  the page shows the choice, the risk (help tip) and "applies at the next
  start; every device then installs the new certificate".
- The page: ⚙ Setup Settings → Certificate (`#cert-body`; a warning on the
  tab while a notice other than `restart_pending` / `new_ca_pending` is up)
  and `#cert-banner` over the top bar, whose click opens that tab. Until
  2026-12-06 the section was part of the Telemetry sheet.
- The Host allow-list gets the served certificate's names that are the
  host's own, `KRAKEN_CERT_NAMES`' and `<host>` + a trusted suffix (rule 20),
  and avahi's other name and its `.local` directly (rule 24).
- The in-process generator follows every rule above (same files, names,
  scope, triggers, managed check) and runs at every start on every platform
  (rule 28).

## Native apps

Pin the server key (SHA-256 of its SubjectPublicKeyInfo: it stays the same
across re-issues) or the CA certificate - never the server certificate's
fingerprint, which changes with every re-issue (`NATIVE_APP_API.md`).

## make-cert.sh: how it applies the contract

How the two makers - `scripts/make-cert.sh` and kraken_doa's generator
(`tlscert::ensure`, `src/utils/tls_compat.cpp`) - settle what the contract
and its Fine rules leave open. Each finds the other's files `kept`
(cross-tested, see *Tested*); change both together.

- **Host name** (rules 6, 7, 24): `KRAKEN_CERT_HOST`, trimmed (space, tab,
  CR, LF, VT, FF) and lowercased, not cut - a dot in it makes it unusable;
  else macOS `scutil --get LocalHostName`, else `hostname -s` / `hostname` /
  `uname -n` (the generator: `gethostname()`), cut at the first dot and
  trimmed. Lowercasing is ASCII only in both (the script runs under
  `LC_ALL=C`; lengths are bytes). The name avahi announces (Linux, without
  `KRAKEN_CERT_HOST`) is an EXTRA name when it differs (an mDNS conflict:
  `krakensdr-2`): `busctl call org.freedesktop.Avahi /
  org.freedesktop.Avahi.Server GetHostName`, else the same through `gdbus`,
  after waiting up to 3 s (6 polls, 0.5 s apart) while `GetState` says
  registering (1) / collision (3) - asked through busctl, or gdbus when
  there is no busctl; then `avahi-resolve -a <the first private IPv4
  address>` - only an answer ending in `.local` counts (on the dev box it
  answered with the router's `<host>.lan` name). It adds `<avahi>` and
  `<avahi>.local` to the wanted names; never one of the own names, so a
  conflict that comes and goes never makes a new CA.
- **DNS names** = labels of 1-63 `a-z 0-9 -` (not starting / ending with
  `-`) joined by dots, 253 characters at most. resolv.conf (rule 30): the
  words of the LAST `search` line and of the last `domain` line, lowercased,
  all trailing dots removed; of them only `lan`, `home`, `localdomain`,
  `home.arpa` give a name `<host>.<d>` (Windows: the adapters' DNS
  suffixes, the same filter); any other only through `KRAKEN_CERT_NAMES`.
- **`KRAKEN_CERT_NAMES`** (rule 4): split on commas and white space,
  lowercased, trailing dots removed. Left out, each with a note on stderr:
  an IPv4 address in `inet_pton`'s form (four decimal parts 0-255, no
  leading zero - written out in both makers, so every platform decides
  alike) or an IPv6 address (it has a `:`), and any other word that is no
  DNS name. `010.1.2.3` and `1.2.3` are no `inet_pton` address: they stay
  DNS names (valid labels).
- **Wide scope's addresses** (rule 8): the script `ip -4 -o addr show up`
  without the `lo` interface (macOS: `ifconfig -u` without loopback
  interfaces; else `hostname -I`); the generator `getifaddrs()` with
  `IFF_UP`, without `IFF_LOOPBACK` and without `lo` (an alias address's
  label `lo:1` counts as `lo`); Windows `GetAdaptersAddresses` (up, not the
  loopback adapter). Then without 127/8 and 169.254/16, and only those in
  10/8, 172.16/12, 192.168/16, 100.64/10 (a public address would fail the
  whole certificate: 8.8.8.8 under a wide CA is refused). `127.0.0.1`,
  `::1` always. `addresses_changed` uses the same filter.
- **`cert_options`** (rule 5): a line `scope = VALUE` - the key in any
  case, spaces / tabs around `=`, the value trimmed (a CR of a file edited
  on Windows too) and lowercased; the last such line wins (`scopes=...`
  and `scope wide` are no such lines). Not `wide` or `narrow`: a note,
  narrow.
- **The server certificate's names** (rule 18): the wanted DNS names the
  CA permits. A wanted name outside the CA's DNS subtrees that is one of the
  host's OWN names (`<host>`, `<host>.local` of the system's name - a
  rename) makes a new CA; any other (avahi's conflict name, a
  `KRAKEN_CERT_NAMES` name added later; `localhost` too, which our CAs
  always permit) is left out and reported: the script prints `not-covered:
  <names>` (and a note on stderr; the callers show a warning pointing at the
  page's New certificate authority), the generator a note on stderr, the
  status `names_not_covered` (below). A new CA (any trigger) takes every
  name in. Then (rule 35) every EXACT name the kept CA permits is added: its
  permitted DNS subtrees that are DNS names, but not the wide scope's `local`
  and `lan` (subtrees for any name under them, never a server name) - the
  names the CA was made with: `<host>.lan` from a `search lan` that is gone
  for a minute, a `KRAKEN_CERT_NAMES` name dropped later, a shared CA's other
  receivers' names (they are in its constraints: "The CA"). A new CA (rule
  31's too) adds nothing (its names are the wanted ones). Moving between two
  networks thus re-issues the server certificate at most (`issued`; with
  rule 35 `kept` when the other network only lacks a trusted search
  domain), never the CA.
- **"Names / IPs differ"**: the SAN set compared sorted, order-free, DNS
  names case-insensitively (`::1` is printed as `0:0:0:0:0:0:0:1`); an entry
  of another kind (e-mail, URI, an IP of another length) never matches. The
  subject's CN too (the script: the last `CN=` of its RFC 2253 subject, the
  generator the first CN entry - the same one): with the CA's names staying
  in, a rename inside the CA (a shared CA that lists the new name) or a host
  name that became unusable can leave the SAN as it was, and the CN must
  still follow the host name ("The server certificate").
- **The CA** - a new one (`ca-created`) when (in this order for the reason
  printed): `--new-ca`; `new_ca = 1` in `cert_options` (rule 29: key and
  value as `scope`'s, the last such line; taken out of the file - the other
  lines kept - once the new CA is in place); `krakensdr-ca.key` unusable
  (moved aside, rule 12); no CA certificate, a key that doesn't match it,
  or no `CA:TRUE` - but NO key at all beside a valid CA certificate is
  "taken offline" (rule 31): `kept` while nothing needs signing, and only a
  due re-issue (any reason below, `--force` - not a leaf dated ahead, rule
  23) then makes a new CA (reason "<the re-issue's>, and krakensdr-ca.key is
  missing"); fewer than 365 days
  left (`-checkend` / `X509_cmp_time`, the same test); scope `none`
  - no Name Constraints (rule 3); partial constraints - no permitted DNS
  subtree, or no permitted IP subtree (each half leaves those names
  unconstrained: rules 3, 18; the IP half is this implementation's reading
  of "partial"); `extendedKeyUsage` not exactly serverAuth (rule 16; the
  script: the line `TLS Web Server Authentication`, the generator: one OID,
  `NID_server_auth`); another scope (wide = a permitted IP subtree
  `10.0.0.0/255.0.0.0`); a CA starting more than a day after the clock
  (rule 23) - only when the clock is known to be synchronized: Linux
  `timedatectl show -p NTPSynchronized --value` = yes (the script; the
  generator the same, and the kernel's `adjtimex` only when timedatectl gives
  no answer - in a container without timedatectl the script then keeps what
  the generator replaces at kraken_doa's start), macOS / Windows yes; else
  kept with a note (`clock_suspect`); an own name outside it. A wanted DNS name is inside
  a permitted `DNS:c` when it is `c` or ends in `.c` (`.c`: only under it).
  The CA certificate's first certificate counts in both makers (the file may
  hold more - a key too: it is never served, rule 19).
- **Managed** (rules 10, 15): issued by the first certificate of
  `krakensdr-ca.crt` - `openssl verify -no-CApath -no-CAstore
  -no_check_time -purpose sslserver -CAfile <it>` / `X509_verify_cert` with
  `X509_V_FLAG_NO_CHECK_TIME`: chain, signature, constraints, purpose, no
  time - is ours (the script reuses that one verify for the re-issue check:
  the `kept` path costs six openssl calls, as before). Else only a legacy
  subject (`O=KrakenSDR receiver`, or exactly `CN=krakensdr`) that is
  self-signed: issuer = subject and its signature verifies with its own
  key. The script checks the signature by itself (`asn1parse` for the TBS
  and signature offsets, `dd`, `dgst -<md> -verify`; `openssl verify` would
  also judge the extensions - build_page.py's certificate has no
  keyCertSign), for RSA PKCS#1 and ECDSA with SHA-1 / SHA-2 - what every old
  installer made; the generator takes `X509_verify` for exactly those
  signature algorithms, so an RSA-PSS / Ed25519 legacy certificate is a
  user's own in both. Before a legacy (migrated) `server.crt` is replaced,
  it is copied to `server.crt.replaced-YYYYMMDD` (0644; the script prints
  `saved: <file>`). Else (rule 22) ours from a CA of ours that was replaced
  or deleted: subject and issuer each with an `O=KrakenSDR receiver` entry
  and an issuer CN starting `KrakenSDR ` and containing ` CA ` (any entry
  of the kind, in both makers; the script reads the RFC 2253 text), or
  issued - no time check - by the first certificate of one of the folder's
  `krakensdr-ca.*.retired.crt` (any name of that glob, not only the dated
  ones; one `openssl verify` per file, only reached for a certificate that is
  none of the above). Such a pair is re-issued from the current CA
  (`issued`, reason "issued by an earlier CA of this receiver"; with no
  usable CA `ca-created`, "the CA that issued server.crt is gone"), the key
  kept, no `.replaced-` copy (the old leaf was ours). Anything else - also
  a `CN=krakensdr` certificate from a home CA, a self-issued one signed by
  another key, a name that only looks like ours (no O in the subject, an
  issuer `Home CA` / `KrakenSDR rx` without ` CA ` / of another O) - is
  `not-managed` with every file untouched (it needs `server.key`; without it
  exit 1). Sharing a CA ("The CA"): the copied CA keeps this receiver's
  certificate only when it permits this receiver's OWN names (rule 18) -
  `KRAKEN_CERT_NAMES` with them on the first receiver, made with
  `--new-ca`; a wide CA alone doesn't (it permits `<host>.local`, not the
  bare `<host>`: checked - a new CA, the copied one retired).
- **Unreadable files** (rule 12): after the symlink check, a `server.crt`,
  `server.key`, `krakensdr-ca.crt` or `krakensdr-ca.key` this user may not
  read (script `test -r`, generator `fopen` failing with EACCES / EPERM) is a
  failure naming the file ("check its owner"), every file untouched - also
  `--new-ca`. A key that can be read but not used (encrypted - the script
  passes an empty `-passin`, the generator a callback giving no passphrase;
  and since rule 27 any key with `ENCRYPTED PRIVATE KEY` or `4,ENCRYPTED`
  in it, also one with an empty passphrase; a DER key - `pkey -inform PEM` /
  `PEM_read_bio_PrivateKey` read PEM only, as uSockets loads it - or
  garbage) is renamed to `<name>.unreadable-YYYYMMDD` (`-2` ...; made
  0600) right before its replacement goes into place; the script prints
  `moved: <file>`. With a user's own `server.crt` nothing is touched
  (`not-managed`). An EMPTY `server.crt` / `server.key` counts as missing in
  both (no certificate / key in it to lose: the generator also runs when one
  is empty) - this implementation's reading of rules 11 / 12.
- **Re-issue** (rules 9, 10): also when `server.crt` isn't exactly [leaf,
  current CA] (a leaf-only file), when it doesn't match `server.key` (the key
  is kept), when `server.key` is missing / unusable. Expiry by `-checkend`,
  read from its MESSAGE (OpenSSL 3.0.2 exits 0 for "Certificate will expire"
  too - PR #5's renewal check never fired there); the generator with
  `X509_cmp_time(notAfter, now + 60 d) < 0`, exactly `-checkend`'s test. A
  certificate not valid yet is kept up to a day ahead of the clock (no time
  check); beyond, it is re-issued only when nothing else is due (the last
  reason checked) and the clock is known to be synchronized (the same test
  as for the CA, below) - on a suspect clock it is kept with a note (the new
  one would be dated from that clock), and with the CA key away it is kept
  too (a note: a date never makes a new CA, rule 23 as amended at 1980d55).
  The script reads `Not Before` from the `x509 -text` it has anyway, the
  generator `X509_cmp_time` on notBefore. The new pair is checked without
  the time (the dates are ours), so a CA starting after a clock that is
  behind never fails a run.
- **Validity** (rules 9, 33): notBefore = now - 1 hour, notAfter = notBefore +
  824 / 3650 days exactly. The script signs with `openssl ca -startdate
  -enddate` (`-selfsign` for the CA, a throw-away database in the stage
  folder: the one way 1.1.1, 3.x and LibreSSL can all set the start), the
  generator takes one start time for both certificates (`ASN1_TIME_set`;
  UTCTime before 2050 in both). Serial numbers: 128 random bits (the
  generator 127, positive).
- **The CA certificate** gets `extendedKeyUsage = serverAuth` (rule 16) and
  `CN=KrakenSDR <host, its first 40 characters> CA <UTC date>` (rule 17;
  the server certificate's CN is the whole host name, 63 at most).
- **Dated names** (rules 1, 2, 12, 15, 25, 32): `krakensdr-ca.YYYYMMDD.retired.crt`,
  `<key>.unreadable-YYYYMMDD`, `server.crt.replaced-YYYYMMDD`,
  `<file>.unreadable-YYYYMMDD` for a certificate file that held a key,
  `krakensdr-ca.key.retired-YYYYMMDD`, then `-2`, `-3` ... by which names
  are taken - a dangling symlink takes one too (`-e || -L` / `lstat`); the
  date `date -u` / `gmtime`. Only a readable, non-symlink CA certificate is
  retired; the new CA key replaces the old one by rename (its key is gone) -
  unless the replaced CA's subject has no `O=KrakenSDR receiver` entry (a
  user's own CA put at our names): then its key is kept as
  `krakensdr-ca.key.retired-YYYYMMDD` (0600, rule 32), whatever
  `krakensdr-ca.crt` is - a symlink's CA too (its subject read through the
  link; the link itself is replaced by the new CA's file, its target left
  alone; no `.retired.crt` for it). A retired / saved
  copy is written from the file's CERTIFICATE blocks only (the same lines in
  both makers, 0644); a file with a private key in it (`PRIVATE KEY-----`)
  is then moved aside as `<file>.unreadable-YYYYMMDD` (0600, rule 25).
- **Modes** (rule 13): both keys 0600 at the end of every `kept` / `issued`
  / `ca-created` run (a symlinked key - not ours - is left alone, its
  target too); Windows: the generator gives an existing key the owner-only
  DACL again (this user, SYSTEM, Administrators; untested - no MinGW here).
- **Housekeeping** (rule 34): under the lock, a run removes the `.make-cert.*`
  folders (not the lock) older than an hour - a killed run's stage or
  stale-lock folder (the script `find -maxdepth 1 -type d -mmin +60`, the
  generator the same by `lstat`).
- **Lock** (rule 14): `<dir>/.make-cert.lock` (mkdir / `create_directory`;
  it holds `since`, Unix seconds), waited for up to 10 s, then exit 1 /
  an error ("another make-cert.sh or kraken_doa is writing the
  certificate"). A dead one - older than 120 s, dated more than 60 s ahead,
  or without its time after the wait - is renamed away to
  `.make-cert.stale.<pid>` (the generator `.make-cert.stale.<random>`):
  only one of two waiters' renames can succeed; the winner reads the renamed
  lock's time again - not the one judged dead (a live lock made meanwhile)
  -> renamed back. A read-only `<dir>` gets no lock (a dead lock that can't
  be renamed there neither). Removed on exit, also after TERM / INT (the
  script's trap; the generator's guard object). Known limit: with THREE
  makers at once, a third one's `mkdir` can fall between a waiter's two
  renames of a live lock it renamed by mistake (away and back) - then two
  hold "the" lock and the first to finish removes the other's. Two at once
  are safe (tested); three at the same moment on one dead lock are not
  covered (run.sh, install.sh and kraken_doa never start three makers).
- **Output** before the last line: `reason: <text>` (issued / ca-created /
  not-managed), `retired: <file>` (also a kept foreign CA key), `moved:
  <file>`, `saved: <file>`, `ca-sha256: <AB:CD:...>` (rule 26: on every
  `kept` / `issued` / `ca-created` - from the `x509` call it makes anyway,
  `-fingerprint -sha256`; LibreSSL's `x509` documents only `-md5` /
  `-sha1`, so there the DER through `dgst -sha256`), `not-covered: <names>`
  (also on `kept`); a fresh install says exactly
  `reason: first certificate` (callers word their message by it). Notes (bad
  `cert_options`, a name left out, an unusable host name, a key moved aside)
  go to stderr - the generator's as `HTTPS certificate: ...` lines.
- **Commit order** (each a rename in `<dir>`): a migrated `server.crt`'s
  copy, old CA certificate -> retired, unusable CA key -> aside, new CA key,
  new CA certificate, unusable server key -> aside, new server key,
  `server.crt`. An interruption leaves a state the next run repairs (a CA
  key without its certificate -> new CA; a key without its certificate ->
  re-issue).
- **kraken_doa's side**: `/krakensdr-ca.crt` is the parsed first
  certificate re-encoded (`PEM_write_bio_X509`; for a plain file the same
  bytes) - never the file (rule 19). `names_not_covered` in the status (and
  the notice of that name, the page's banner and section): the wanted names
  that are not own and outside the served CA's DNS subtrees - empty when the
  next start replaces the CA anyway (an own name outside, another scope, no
  DNS subtree). The host allow-list (rule 20) takes from the served
  certificate's names only `<host>`, `<host>.local`, `KRAKEN_CERT_NAMES`'
  and `<host>.lan` / `.home` / `.localdomain` / `.home.arpa` - and avahi's
  other name and its `.local` directly, whether the certificate has them or
  not (rule 24 as amended at 1980d55: after an mDNS conflict in narrow scope
  the page answered 403 at its own `.local` name). `tlscert::inspect` lists
  the retired CAs
  without exceptions (`increment(error_code)`, `u8string()`, a catch around
  it: a name MinGW can't convert must not crash `certstatus::init` at every
  start). Since rule 28 `verify_ssl_certificates` runs the generator at
  EVERY start on every platform (after run.sh / the entrypoint it says
  `kept`). `names_not_covered` is also empty for a CA the next start
  replaces for another reason (rule 34: no serverAuth / IP subtree, expiring
  within a year, `new_ca=1`). More status: `host_conflict` (avahi's other
  name; the page then suggests a rename instead of a new CA), `new_ca_next`
  and the notices `new_ca_pending` and `clock_suspect` (the served CA starts
  more than a day after the clock). `CERT_NEW_CA:1|0` (control_handler.cpp)
  writes / takes back `new_ca=1` - a page's own socket only, refused during
  a playback and for a certificate of the user's own, like `CERT_SCOPE:`
  (which now keeps a pending `new_ca=1`); the page's button "New
  certificate authority" (its `?` tip: every device must then install the
  new one; confirmed in a page dialog), the names_not_covered notice points
  there. The startup line prints the CA's SHA-256 (rule 26), and the
  install guide's first step is to compare it out of band.
- **The AI assistant's plugin sandbox** (ai_sandbox.cpp; also every debug
  playback generator while bwrap is there) masks the same secrets as
  `kraken_ai.py` (its SECRETS - the key patterns included, `*.retired-*`
  too - and HOME_SECRETS), those that exist when the plugin starts: bwrap
  `--ro-bind /dev/null <file>` / `--tmpfs <folder>` on the real paths (a
  symlink's target), macOS `(deny file-read* (literal|subpath ...))`. One
  difference: of `~/.config` and `~/.local/share` only the credential stores
  in them (gh, git's credentials, gcloud, rclone, the browsers' profiles,
  keyrings, wallets, ... - the list in ai_sandbox.cpp), not the whole
  folders - programs live there too (uv's and pipx's Pythons): with the
  folders masked a python3 from `~/.local/share/uv` didn't start and every
  test signal failed; the agent's own sandbox (kraken_ai.py) still masks the
  whole folders. The children also run without `KRAKEN_API_TOKEN`,
  `KRAKEN_AI_MCP_TOKEN` and `KRAKEN_MCP_TOKEN` in their environment (bwrap
  `--unsetenv`, macOS `env -u`; rule 21) and in their own PID namespace
  (`--unshare-pid`: their `/proc` holds their own processes only - before,
  every host process with its `cwd` / `root` / `environ` links; a cancelled
  generator's whole process tree ends with the namespace). A plugin the
  assistant changed thus can't read a key or token and hand it out through
  its output.
- **Odds and ends**: the http -> https redirect sends with `MSG_NOSIGNAL`
  (a client resetting mid-request ended kraken_doa with SIGPIPE when nothing
  else had ignored it; macOS: uSockets' SO_NOSIGPIPE). Windows'
  `is_symlink` counts only the reparse tags `IO_REPARSE_TAG_SYMLINK` /
  `MOUNT_POINT` - a OneDrive placeholder is a reparse point too and made a
  pair "not managed" forever (by code: no MinGW here).
- On macOS the script prefers Homebrew's `openssl@3`
  (`/opt/homebrew/opt/openssl@3/bin/openssl`, `/usr/local/opt/...`; install.sh
  installs it) over the system's LibreSSL; `OPENSSL` overrides. LibreSSL
  (its openssl(1) manual, man.openbsd.org): `verify` has no
  `-no_check_time`, `-no-CApath`, `-no-CAfile` or `-attime`; `x509` no
  `-sha256` fingerprint. The script then uses an empty `-CApath` folder
  (the system's trust store stays out), checks with the time ("issued by
  our CA" falls back to rule 22's names for an expired / not yet valid leaf
  of ours - re-issued either way), skips checking a new pair against a CA
  that starts after the clock (rule 23: never fail), and takes the
  fingerprint from `dgst -sha256`. Not tested here (no LibreSSL).
- Name constraints and extendedKeyUsage in the CA (the trust anchor) are
  what keeps a leaked key from vouching for other names; OpenSSL, NSS
  (Firefox), curl and Chromium (on the Pi: a constrained-out name refused)
  enforce them, but not necessarily every verifier - Java / Android's
  platform verifier, for one, applies a trust anchor's constraints only when
  they are passed to it explicitly.
- Callers (same messages in all three): run.sh's `cert_check` at every start
  (before the old stack is stopped) AND before every start of kraken_doa -
  the supervisor's (`supervise --before cert_check`: the page's Restart, a
  crash) and headless mode's. kraken_doa's generator applies the same rules
  at its every start too (rule 28) and then says `kept`; the script's run
  before it is what puts the messages - a new CA's warning, names left out,
  files kept aside, the CA's SHA-256 - on run.sh's terminal and in its log,
  where the owner sees them (kraken_doa's stdout is discarded when it isn't
  a terminal), and it is the maker wherever the openssl CLI is there; the
  tmux client pane gets `KRAKEN_CERT_HOST` / `KRAKEN_CERT_NAMES` from
  run.sh (`env`, removed when unset - the pane has the tmux server's
  environment). install.sh's
  `install_kraken_certs`; the Docker entrypoint's `ensure_cert` (the script
  is copied to `/opt/krakensdr/scripts/`; `iproute2` is in the image for
  `ip`). Nothing for `kept`; an info line for `issued` / `not-managed`; a
  warning for `ca-created` (fresh: install it once on every device; else:
  every device must install the new certificate and remove the old one -
  Setup Settings, Certificate; before a supervised start it stays 5 s
  on screen before kraken_doa's dashboard takes the pane); all three also
  warn for `not-covered:` names (pointing at the page's New certificate
  authority, and `--new-ca` / its `docker compose exec` form) and for files
  kept aside (`moved:` / `saved:`), and print the CA's SHA-256 (rule 26:
  an info line at every run, a warning with a new CA); a warning with the
  reason on failure, and the start goes on.
  `windows/build.sh` makes no certificate any more (kraken_doa's generator
  does, at every start); it only locks down `server.key` /
  `krakensdr-ca.key` already there (icacls).

## Tested

### OpenSSL 4 (2026-12-12, Windows / MSYS2; no hardware)

MSYS2 moved to OpenSSL 4.1, so a new MSYS2 install failed to build
kraken_doa ("invalid conversion from 'const X509_NAME*' to 'X509_NAME*'",
10 errors in `tls_compat.cpp`): OpenSSL 4 returns `X509_get_subject_name` /
`X509_get_issuer_name` const. The readers (`name_entry`, `any_entry`,
`old_managed_subject`) take `const X509_NAME*` (a `const_cast` only for
1.1.1's non-const `X509_NAME_get_index_by_NID`); the makers build the
subject apart (`X509_NAME_new`) and set it with `X509_set_subject_name` /
`X509_set_issuer_name` - one way for 1.1.1, 3.x and 4.x. A driver
(`tlscert::ensure` fresh, again, `force`; then `inspect`) built against
3.6.5 and 4.1.1: `ca-created`, `kept`, `issued`, managed with the CA; each
build reads the other's pair as `kept`; `openssl verify` OK; the names
encoded as before (CN then O, UTF8String). kraken_doa.exe builds and links
against 4.1.1. 1.1.1 not rebuilt.

The same day, the calls 4.x deprecates (removal candidates) were replaced,
each with one that works from 1.1.1 to 4.x: `X509_cmp_time` ->
`cmp_time` (`ASN1_TIME_cmp_time_t`, mapped to `X509_cmp_time`'s -1 / 1 / 0
contract; 68 times compared against `X509_cmp_time` on 3.6.5 and 4.1.1, no
difference), `ASN1_STRING_length` -> `asn1_len` (`ASN1_STRING_get_length`
from 4.1), `X509_STORE_get0_objects` -> `get1` from 3.3, and in
`geo_http.cpp` / `https_client.cpp` / `web_mapper.cpp` `SSL_set1_host` ->
`tls_set_peer_name` (`tls_compat.hpp`: an IP literal checked against the IP
entries, else the DNS names - OpenSSL 3's `SSL_set1_host`). Its verdicts,
through `SSL_connect`'s verify path on the driver's certificates, equal
`SSL_set1_host`'s on 3.6.5 and are the same on 4.1.1 (names, case, `.local`,
`127.0.0.1`, `::1`, mismatching name / IP) - except an empty host:
`SSL_set1_host` accepted it and checked no name at all; now the connection
is refused. The driver rounds above pass again with both builds and across
them; a clean kraken_doa.exe build against 4.1.1 has no deprecation
warning left in kraken_doa's code (uSockets' `PEM_read_DHparams` / `DH_free`
remain: the pinned library's).

### The final review's items (2026-11-23, polish; x86_64 dev box, no hardware)

Rules 21, 23, 24 and 32 as amended at 1980d55 and the new 35, both makers
changed together; each item's test fails on 1980d55 and passes now (the
counts: 1980d55 -> now):
- 24, the allow-list (`t_allow.sh`, the review's driver with the real
  `cert_status.cpp`; the review's `t_conflict.sh`): after an mDNS conflict
  `<host>-2.local`, `<host>-2` and `<HOST>-2.LOCAL.` allowed in narrow scope
  (the certificate leaves them out) and the bare name in wide; `-3.local`,
  `<host>-2.example.org`, `evil.example` refused, the name refused again
  once avahi says the system's, none with `KRAKEN_CERT_HOST` - 16 -> 20 / 20.
- 21 / 32, the guards (`t_guards.sh`: both `.gitignore` files through `git
  check-ignore --no-index`, `.githooks/pre-push` in a scratch repo):
  `krakensdr-ca.key.retired-*` (and `-2`, any `*.retired-*`) ignored in
  `kraken_doa_v2/`, `docker-data/`, the top and any folder and blocked by
  the hook; `krakensdr-ca.crt.unreadable-*` ignored in any folder (the top
  `.gitignore` had only `*.key.unreadable-*`); a retired CA CERTIFICATE
  (`krakensdr-ca.YYYYMMDD.retired.crt`) neither - 6 -> 20 / 20.
  `kraken_ai.py` (the review's `ai_retired_key.py`): Read denied and in the
  sandbox's denyRead (was: nothing).
- The plugin sandbox (`sbx/sbx_polish.sh`: the real `ai_sandbox.cpp`'s
  `wrap()` under bwrap 0.6.1) - 7 -> 13 / 13: the `*.retired-*` keys masked
  (3 read before), `KRAKEN_API_TOKEN` / `KRAKEN_AI_MCP_TOKEN` /
  `KRAKEN_MCP_TOKEN` gone from the environment (HOME and PATH kept), a
  python3 copied into a fake `~/.local/share/uv/python/...` (reached
  through `~/.local/bin`) starts (before: "execvp python3: No such file or
  directory"), and `make_testsignal.py rds-two-stations` with that python
  alone writes its signal into the cache; an app's settings under
  `~/.config` / `~/.local/share` readable, `gh` / git credentials /
  keyrings / uv's credentials masked; `/proc` holds fewer than 10 processes
  (was every host process, 431, and this shell's pid); a real `rds
  decoder --info` and the generator as `playback.cpp` runs it (cache
  writable, kraken_doa's folder read-only) run. The previous suite
  (`sandbox/sbx_test.sh`) 7 / 7 - its `~/.config/x/y` "secret" is now
  `~/.config/gh/hosts.yml` (a generic `~/.config` file is readable by
  design).
- 23 (`t_clock.sh`, both makers, each case then handed to the other, which
  keeps every file; the review's `t_clock_away.sh`) - 18 -> 32 / 32: a pair
  made 2 days ahead, the clock right and not synchronized: kept with the CA
  key away (before: a new CA) and with it (before: the leaf re-issued from
  the suspect clock); a leaf alone 2 days ahead: re-issued when synchronized
  (an hour back from now), kept when not, kept with the CA key away even
  when synchronized (before: a new CA); a pair 2 days ahead on a
  synchronized clock: a new CA (unchanged); 12 hours ahead: kept.
- 32 (`t_rule32.sh`; the review's `t_cross.sh` S4) - 12 -> 14 / 14: a Home
  CA whose certificate is a symlink into another folder: replaced, its key
  kept as `krakensdr-ca.key.retired-YYYYMMDD` (0600; before: deleted), no
  `.retired.crt` for the link, the link replaced by the new CA's file and
  its target untouched; as regular files unchanged; our own CA behind a
  symlink + `--new-ca`: its key goes.
- 35 (`t_rule35.sh`) - 28 -> 46 / 46: made with `search lan`, then no
  search line: `kept`, `<host>.lan` still in (narrow and wide); a
  `KRAKEN_CERT_NAMES` name dropped: kept, still in; wide: `cam.lan` (under
  the `lan` subtree) added later - issued - and dropped again - issued, out
  (not one of the CA's exact names); never a bare `local` / `lan`; an
  unusable host name: CN=localhost, the CA's names stay; `--new-ca`: only
  today's names; a rename inside the CA (made with the next name in
  `KRAKEN_CERT_NAMES`): issued for the CN, no new CA, and back; every name
  in the leaves verifies (`openssl verify -verify_hostname`); each step
  handed to the other maker: kept, files byte-identical.
- The script harness (`script/harness.sh`): **166 / 166** x5 (1.1.1w,
  3.0.2, 3.6, dash, `bash --posix`), with 8 new rows (rule 35 narrow and
  wide, the rename inside the CA, rule 23's leaf + key away, rule 32's
  symlink) and 6 rows' expectations changed by the amended rules: E3b, E4b
  (a dropped name stays: kept), E24b (a leaf 2 days ahead: issued only when
  synchronized - new E24c / E24d: kept when not / no answer), R23a (kept,
  the leaf too), R24 (4 avahi flips after a CA made with the conflict name:
  kept x4), R30b (rule 30 on a fresh pair - on the old pair rule 35 keeps
  `.lan`). The 1980d55 script fails exactly those 12 rows (154 / 166).
- The cross-test (`script/cross.sh`, four pairings): **1528 / 1528** (1272
  before: 240 new rows, 16 from the split rule-23 case), with a `polish`
  block per scope and first maker (rule 35 after `search lan` and a
  dropped name, the rename inside the CA and an unusable host - the CN -,
  rule 23's leaf + key away and the key back, rule 32's symlinked
  Home CA) and the expectations changed by the amended rules: a dropped
  `KRAKEN_CERT_NAMES` name, another network's search domain and back, the
  conflict over and back (rule 35: kept, were issued), a pair 2 days ahead
  on an unsynchronized clock (kept, was issued), a leaf 2 days ahead (kept
  by both when not synchronized, issued when synchronized).
- Rerun unchanged: generator 92 / 92 x2 (3.0.2, 1.1.1w), alignment 42 / 42,
  NSS (every pair valid, the negatives refused), lock 60 / 60, status 28 /
  28, callers 33 / 33, supervisor 8 / 8, page 17 / 17 (both inline scripts
  parse in Chromium), the AI assistant's settings 17 / 17, pre-push 13 / 13,
  `.gitignore` 30 / 30 names; full builds of kraken_doa and heimdall without
  new warnings.
- A difference left as it was: with no answer from `timedatectl` (a
  container without it) the script takes the clock as not synchronized and
  the generator asks the kernel's adjtimex - for a leaf dated ahead now as
  for the CA: the script keeps it, kraken_doa's generator re-issues it at
  its start; then both keep (no back and forth).
- By code only: macOS (`env -u` for the tokens; the narrowed home list
  under sandbox-exec), Windows (unchanged: no sandbox there), a real mDNS
  conflict (shims), a bwrap older than this machine's 0.6.1 with
  `--unsetenv` / `--unshare-pid` (the availability probe now uses
  `--unshare-pid`: a bwrap that can't is "not available", as if there
  were none).

### Both makers, Fine rules 1-34 (2026-11-23, x86_64 dev box, no hardware)

Rules 23-34 (the second review), on top of the results below (all rerun):
cross-test **1272 / 1272** (four pairings), the script **158 / 158** x5
(1.1.1w, 3.0.2, 3.6, dash, `bash --posix`), the generator 92 / 92 x2 and
42 / 42, lock 60 / 60, status 28 / 28, callers 33 / 33, supervisor 8 / 8,
page 17 / 17. New cases, each in the cross-test (one maker changes, the
other keeps, files byte-identical) and the script's harness, and each
failing on the previous commit (60a4ad8: script 77 of 158 rows fail -
also every pair for 825 days -, cross 80 of 318):
- 23: made with the clock 2 days ahead (an LD_PRELOAD clock shift), clock
  right again: not synchronized (a `timedatectl` shim) -> the leaf
  re-issued, the CA kept with `clock_suspect` (also in the status);
  synchronized -> a new CA; no answer -> kept (the script); a CA 2 h ahead
  with `server.crt` missing -> `issued`, no failure; a leaf 12 h ahead
  kept, 2 days ahead re-issued.
- 24: avahi's conflict name (busctl / gdbus / avahi-resolve shims) appearing
  later -> `kept` + `not-covered:` (wide: its `.local` taken, `issued`);
  fresh with it -> CN the system's, both names in; 4 flips -> one CA, no
  retired file; the status: `host_conflict`, both names in
  `names_not_covered`, no `name_changed`, the page's notice suggests a rename.
- 25: a CA file holding its key + `--new-ca`, an old `CN=krakensdr`
  `server.crt` with its key appended -> the retired / saved copies without
  the key (0644), the files aside as `.unreadable-` (0600).
- 26: `ca-sha256:` on ca-created / kept / issued = `openssl x509
  -fingerprint -sha256`; run.sh / install.sh / the entrypoint print it
  (callers.sh), kraken_doa's startup line (status test).
- 27: DER, PKCS#8 with an empty and with a passphrase, traditional
  `Proc-Type: 4,ENCRYPTED` server keys -> moved aside, a new key (the review's
  t_keys.sh: s_server loads the result with each OpenSSL).
- 29: `NEW_CA = 1` -> a new CA, the line out, `scope` kept; `new_ca=0`
  nothing; `CERT_NEW_CA:1` / `:0` (the review's driver with the real
  cert_status.cpp): written, `new_ca_next`, notice `new_ca_pending`,
  `names_not_covered` empty, the next run's new CA takes the names in.
- 30: `search com fritz.box` / `search Lan` / `domain home.`, `search lan` /
  `search com`, 4 spellings both decide alike; `search lan attacker.example`:
  `krakensdr-2.attacker.example` not in the certificate at all.
- 31: the CA key taken away -> `kept` (both), `--force` -> `ca-created`
  with the reason.
- 32: a Home CA (no `O=KrakenSDR receiver`) at our names -> replaced, its key
  kept as `krakensdr-ca.key.retired-` (0600); our own replaced: its key goes.
- 33: every pair 824 days exactly.
- 34: stage / stale-lock folders 2 h old swept, a fresh one left.
- The review's own tests rerun (`review2/`): t_states.sh A (CA deleted ->
  ca-created, then kept, both), B (a CA copied in -> issued, both), C / C2
  (interrupted commits -> ca-created / issued), D (no key in the retired
  copy), F, G (CA key offline -> kept); E uses `KRAKEN_CERT_HOST`, which is
  the host name itself (rule 6), so its 4 flips are 4 renames (4 CAs) - the
  avahi flips above give one CA; t_clock.sh / t_clock2.sh as rule 23 says
  (this machine's clock is synchronized: a CA made ahead is replaced),
  t_keys.sh above.
- The plugin sandbox (`sandbox/sbx_test.sh`, the real ai_sandbox.cpp's
  `wrap()` run with bwrap): 7 / 7 - without it a probe reads 17 secret files
  (the key patterns, ai/state, ~/.ssh, a symlinked key's target); inside it
  none, while it still reads its inputs, runs and writes its private /tmp;
  the previous ai_sandbox.cpp: 17 read.
- The redirect's SIGPIPE (`review2/sigpipe/real_test.sh`: the REAL
  `redirect_to_https` cut out of websocket_server.cpp into the review's
  harness, a client sending half a request and a reset): the previous code
  is killed (status 141), the current one survives.

Scripts in the job's scratch folder (`w_certalign/`, not in the repo); the
generator is `tlscert::ensure` of this tree built as a small driver with
make-cert.sh's interface (`doa/certgen.cpp` + `tls_compat.cpp`,
`fs_compat.cpp`, `process_posix.cpp`), against OpenSSL 3.0.2 and 1.1.1w.

- **Cross-test** (`script/cross.sh`): **952 / 952**, four pairings (the
  script with 3.0.2 / 1.1.1w x the generator against 3.0.2 / 1.1.1w), both
  on the real machine (the real resolv.conf and interfaces - `ip` vs
  `getifaddrs`; avahi shimmed for both). For narrow and wide, with each maker
  making or changing the files in turn - fresh, `--force`, `--new-ca`,
  `KRAKEN_CERT_NAMES` added later (left out; wide: `cam.lan` taken),
  `--new-ca` taking them in, dropped again, another network's search domain
  and back (`issued`, no new CA), renames (`rooftop`, a 50-character name,
  back), an unusable `Kraken_Roof`, `kraken.local`, `" Krakensdr<tab>"`, an
  unusable server key (moved aside), keys left 0644, the scope switched by
  `SCOPE = Wide` / `scope=wide` + `scope = NARROW`, the retired names `-2`
  ... `-7`, an unusable CA key (moved aside), an old `CN=krakensdr` pair and
  PR #5's (1.1.1, two Basic Constraints) migrated with `server.crt.replaced-`,
  a leaf-only `server.crt`, `server.crt` deleted, the CA key deleted, a CA
  without name constraints, without extendedKeyUsage, with IP subtrees only,
  a wide-looking CA without 10/8, another receiver's CA (made with this
  one's names by the OTHER maker) copied in (`issued`, that CA used, the key
  kept), both CA files deleted (`ca-created`, the key kept), a Home CA's
  certificate with that CA as `krakensdr-ca.20260101.retired.crt`
  (`issued`), a certificate of a vanished `KrakenSDR gone CA ...`
  (`ca-created`), the system host name, avahi via busctl / gdbus /
  avahi-resolve - the other then says `kept` with every file
  byte-identical (content, mode, the names in the folder). States made by
  hand that both decide alike: 12 `cert_options` spellings (CRLF too), 4
  `KRAKEN_CERT_NAMES` spellings of one set, 6 unusable host spellings, the
  dates of either's files (notBefore now - 1 h, exactly 825 / 3650 days, CN
  date UTC), a leaf valid only from in 2 days (kept), garbage / a broken PEM
  block in `server.crt` (exit 1 both), a user's own certificate beside an
  unusable key, `CN=krakensdr` from a home CA, a self-issued `O=KrakenSDR
  receiver` signed by another key, 4 names that only look like ours (rule
  22: not-managed both, nothing touched), a CA key this user may not read
  (exit 1 both).
- **The script** (`script/harness.sh <openssl> <port>`): **132 / 132** with
  OpenSSL 1.1.1w, 3.0.2 and 3.6.0 as its openssl, under `dash`, and under
  `bash --posix` with `BASH_COMPAT=3.2`. PATH shims stand in for
  `hostname`, `ip`, `busctl`, `gdbus`, `avahi-resolve`, `uname`, `scutil`.
  Every pair produced is checked with all three OpenSSLs (`verify -purpose
  sslserver`, `-verify_hostname` per DNS name, `-verify_ip` per address),
  Python's `ssl.load_cert_chain`, the structure (one Basic Constraints each,
  critical flags, key usages, the CA's extendedKeyUsage = serverAuth only, its
  CN at most 64, SKI / AKI, CA RSA 3072, notAfter - notBefore exactly 825 /
  3650 days, notBefore an hour back, subjects, modes 0600 / 0644), curl
  `--cacert` against a local TLS server for every name and address, NSS
  `certutil -V -u V`. Cases beyond the first round's (fresh, rerun,
  migrations, own certificates, symlinks, IP changes, renames, avahi, scope,
  expiry, `--force` / `--new-ca`, read-only folders, no openssl, the name
  rules): rule 1 under `TZ=Pacific/Kiritimati` and `Etc/GMT+12`; rule 3 /
  16 / 18 CAs re-made by hand (control kept; no EKU, serverAuth + clientAuth,
  IP-only, DNS-only, no constraints -> new CA); rule 4 / 5 spellings; rule 7
  GetState polled 3 times / 6 times (~3 s) through busctl and through gdbus
  without busctl, avahi-resolve asked for the private address after a public
  one; rule 10 a leaf not valid yet; rule 11 garbage / a broken PEM block
  (exit 1, untouched); rule 12 an unusable server key (no `server.crt`,
  beside ours, a second the same day `-2`), each of the four files at mode
  000 (exit 1 "check its owner", untouched, also `--new-ca`), an encrypted
  CA key (moved aside, new CA), an own certificate + an unusable key
  (untouched), a read-only folder; rule 13 keys 0644 / 0640 on kept and
  issued, a symlinked CA key's target left alone; rule 15 `saved:` copies
  (`-2` the same day), `CN=krakensdr` from a home CA (also `--force`) and
  self-issued certificates signed by another key (not-managed, untouched),
  build_page.py's (no keyCertSign) and an EC P-256 pair migrated; rule 17 41-
  and 63-character host names; rule 18 names added later (kept +
  `not-covered:`), `--new-ca`, roaming between `search fritz.box` and `lan`
  (`ca-created issued issued issued`, no retired CA); rule 22 another
  receiver's CA copied in (`issued`, rerun `kept`), both CA files deleted
  (`ca-created`, key kept), a Home CA's certificate without (`not-managed`)
  and with that CA as a retired file (`issued`), 4 look-alike names
  (`not-managed`, untouched), a vanished `KrakenSDR gone CA` (`ca-created`).
  Negatives (a leaf
  signed by the receiver's own CA key for a name / address outside its
  constraints) refused by OpenSSL 1.1.1w, 3.0.2, 3.6, NSS and curl.
- **The generator** (`doa/gen_tests.sh`, `doa/align_tests.sh`,
  `doa/nss_check.sh`): 92 / 92 against 3.0.2 and against 1.1.1w (fresh with
  every extension incl. the CA's serverAuth, rerun byte-identical, rename,
  scope, IP change, expiry 59 / 61 days / expired, a 300-day CA, old pairs
  migrated with `server.crt.replaced-`, own pairs and symlinks, read-only,
  negatives refused by three OpenSSLs); 42 / 42 alignment checks with the
  script; NSS: every pair valid, the negatives "issuer is not recognized".
- **Lock** (`script/lock.sh`): 60 / 60 - for the script and the generator
  each: a 200-s-old lock and one dated 30 min ahead taken over at once, one
  30 s ahead live (exit 1 after 10 s, kept), a live one (exit 1 after 10 s,
  files and lock untouched, the message), released after 3 s (goes on), one
  without its time (taken over after 10 s), a read-only folder with a dead
  lock (kept); two waiters on one dead lock (script + script, script +
  generator, generator + generator, 3 rounds each): one `ca-created`, one
  `kept`, consistent, nothing left; 2 / 3 runs at once fresh in 6
  script / generator mixes; `--new-ca` by both at once (2 retired CAs); 4 x
  `--force` mixed; the generator's lock holds `since` in the script's format
  and is gone afterwards; the script killed by TERM mid-way (folder empty,
  the generator's next run `ca-created`).
- **kraken_doa's status** (`review/certstatus_test.sh`, the review's driver
  linking the real `cert_status.cpp` + `tls_compat.cpp`): 22 / 22 - the
  download of a CA file holding cert + key or key + cert is the certificate
  alone (re-encoded, equal to `openssl x509` of it), a plain file's
  byte-identical, an own `server.crt` with a key in it gives its certificate
  only; `names_not_covered` empty, then `krakensdr.fritz.box
  sdr.example.org` for another network + `KRAKEN_CERT_NAMES` (notice too),
  empty for a rename (`name_changed` instead), and after the script left a
  name out; the allow-list for a certificate made with `search lan
  attacker.example`: krakensdr-2, .local, .lan, `KRAKEN_CERT_NAMES`' name,
  localhost allowed, `krakensdr-2.attacker.example` (in the certificate) and
  evil.example refused; another receiver's CA copied in: managed before the
  next run (no CA served yet) and after it (that CA served).
- The review's own tests (`review/t1-t8`) rerun against this tree: the CA
  download holds no key; an encrypted key is moved aside (script and
  generator), keys this user can't read fail with "check its owner",
  nothing changed; a lock dated 30 min ahead is taken over at once; a
  `CN=krakensdr` certificate from a home CA is not-managed and untouched (both);
  roaming home / car / home / car makes one CA; 40-, 41-, 63-character host
  names all make a pair; rules 3 / 4 / 5 / 6 / 11 as above.
- AI assistant (`ai_secrets_test.py`, `claude_settings()` loaded with
  `/usr/bin/python3 -I`): 17 / 17 - Read + Edit denied for server.key,
  krakensdr-ca.key and the patterns `*.unreadable-*`, `*.key.tmp`,
  `.make-cert.*` (each also with `/**`), the sandbox's denyRead names them
  as patterns, with `/**`, and by the names present (a moved-aside key, a
  make-cert folder made for the test).
- `.githooks/pre-push` (`script/test_prepush.sh`, a scratch repo): 13 / 13 -
  a pushed `krakensdr-ca.key` / `server.key` (any folder),
  `*.unreadable-*`, `server.key.tmp`, a file in `.make-cert.lock/` or in a
  top-level `.make-cert.*/` blocked; `krakensdr-ca.crt`,
  `server.crt.replaced-*`, `docs/myserver.key` not. `.gitignore`
  (`git check-ignore --no-index`): 16 / 16 of these names ignored in
  `kraken_doa_v2/`, `docker-data/` and any other folder.
- Callers (`script/callers.sh`): 30 / 30 (the first round's 24, plus the
  `not-covered:` warning and the `moved:` / `saved:` line for run.sh,
  install.sh and the entrypoint each); supervisor
  (`script/supervise_test.sh`): 8 / 8. The page's `cert*` block in node with
  stubs (`page_cert_test.js`): 9 / 9 (the `names_not_covered` text, escaped
  names, the banner hidden until the names change, an older status without
  the array); both inline scripts parse (`node --check`, node 24).
- `kept` costs 51 ms and six openssl calls (`script/timing.sh`). Full builds
  of kraken_doa and heimdall (`host_check.hpp`'s comment) without new
  warnings.
- By code only: the `_WIN32` parts (the owner-only DACL on existing keys,
  `GetAdaptersAddresses`, the lock through `std::filesystem` and `fopen`'s
  EACCES on MinGW, `u8string()` in `inspect`) - no MinGW / zig here;
  macOS (`scutil`, `ifconfig -u`, `getifaddrs`' flags, LibreSSL's
  `asn1parse` / `dgst` output); bash 3.2 itself (dash and `bash --posix`
  stand in); the Docker image; a real avahi conflict (shims); an interface
  that is down with an address (none here: the `IFF_UP` filter is by code);
  thread exhaustion in the pre-open hook (the catch is by code); browsers'
  trust of the CA (Chrome for Testing here ignores a user NSS store; NSS and
  curl stand in); the page's new notice in a browser (its code ran in node).

### kraken_doa, first round (2026-11-23, certdoa; not rerun)

Where it is: `tlscert::` in `src/utils/tls_compat.cpp` (generator, names,
`inspect`), `src/cert_status.cpp` (status object, notices, `CERT_SCOPE:`,
download, the allow-list), `verify_ssl_certificates()` in
`websocket_server.cpp` (then Windows: the generator on every start; Linux /
macOS: only when `server.crt` / `server.key` were missing - since rule 28
on every start, every platform), the page's
`cert*` functions (section in ⚙ Setup Settings' Certificate tab -
the Telemetry sheet until 2026-12-06 -, `#cert-banner`). Beyond
the contract's fields the status also carries `host`, `host_ok`, `ca.sha1`
(Windows shows the SHA-1 as the Thumbprint), `server.name` / `org`,
`ips_now`, `names_not_covered`, `retired` (newest 3) and `scope_error` /
`scope_seq` (the outcome of a page's `CERT_SCOPE:`). `CERT_SCOPE:` is taken
from a page's own socket only (like `ANT_BIAS:`), and refused for a
certificate of the user's own.

- TEST kraken_doa (ports 284xx, files made by its in-process generator):
  `/krakensdr-ca.crt` and `/krakensdr.crt` byte-identical to
  `krakensdr-ca.crt` (a plain file - still so after rule 19's re-encoding),
  `application/x-x509-ca-cert`, Host / Origin check 403; `http://` -> 301
  and then TLS verified with the CA through PR #5's socket hand-over; the
  handshake sends leaf + CA (s_client 3.0.2 and 1.1.1w: verify 0). Host
  allow-list (before rule 20 narrowed it to the host's own names,
  `KRAKEN_CERT_NAMES`' and the trusted suffixes): krakensdr-2.local,
  krakensdr-2.lan, sdr.example.org and the bare name worked; a name in no
  certificate, a foreign Host and a foreign Origin got 403 / a refused socket
  (16 / 16). Headless Chromium, real clicks (30 + 3 x 10 checks, no console
  errors): section in the Telemetry sheet, CA name and SHA-256 equal to
  `openssl x509 -subject` / `-fingerprint -sha256`, the download
  byte-identical, Narrow -> Wide (confirm) writes `cert_options` (0644) and
  shows restart_pending (section and banner), back to Narrow clears it,
  `CERT_SCOPE:` during a recording's playback refused with its reason shown
  and `cert_options` unchanged; banners for expires_soon (a 20-day server
  certificate), name_changed (`KRAKEN_CERT_HOST` changed) and
  addresses_changed (wide, one address missing), opening the section on a
  click, hidden by x until the notices change (also after a reload).
