# RPLOG format

English | [한국어](LOGFORMAT.ko.md)

This fork of rpki-client 9.9 writes **RPLOG** lines that record how the relying
party (RP) fetches from publication points (PPs): DNS/HTTP/rsync requests, the
RRDP decisions and the fallback to rsync, invalid and soon-to-expire objects, and
the time and traffic each step takes.

RPLOG lines are always written, whatever `-v` is set to. The original rpki-client
output (warnings on stderr, summary on stdout) is unchanged.

Source of truth: `rplog()` / `rplog_str()` in `src/main.c` and the `rp_*` helpers
in `src/main.c`, `src/repo.c`, `src/http.c`, `src/rrdp.c` and `src/rsync.c`.

---

## 1. Line format

```
RPLOG <UTC timestamp> <proc>: <event> key=value key="value" ...
RPLOG 2026-12-05T03:10:01.046437Z rsync: rsync_stderr rsync="rsync://krill.ca-bc-01.ssmidge.xyz/repo" id=117 uri="rsync://krill.ca-bc-01.ssmidge.xyz/repo" line="rsync error: ..."
```

- **Timestamp**: wall clock (`CLOCK_REALTIME`), UTC, microseconds, ISO 8601 with `Z`.
- **proc**: the rpki-client process that wrote the line: `parent`, `http`, `rrdp`
  or `rsync`. The parser process writes no RPLOG lines.
- **Fields** are `key=value`. A value that may contain spaces or comes from outside
  (URIs, error texts, header lines, file names) is in double quotes and escaped by
  `rplog_str()`:
  - `vis(3)` `VIS_SAFE` encoding first, then `\"`, `\n`, `\r`, `\t`, `\b`, `\a`
    for anything left; bytes 0x1c / 0x9c / 0xdc are written in octal (`\034`, ...).
  - The result contains no `"` and no line break, and every `\` starts a complete
    escape sequence, so a quoted value can be matched with `"([^"\\]|\\.)*"`.
  - A value that was cut ends in `...`. URIs are cut at 512 bytes (`RPLOG_URI_MAX`).
- An **empty value** is written as `key=` (unquoted) or `key=""` (quoted).
- **Optional flags** such as `truncated=1`, `aborted=1` or `file_failed=1` only
  appear when they apply.
- Each line is written with **one `write(2)`** and is shorter than 4096 bytes,
  so lines from different processes never interleave inside a line.
- stderr is **line buffered** in every process (`setvbuf(..., _IOLBF)`). An
  ordinary rpki-client warning therefore also goes out in one write, and an RPLOG
  line always starts at the beginning of a line.

### Reading the log

RPLOG lines share stderr with the ordinary rpki-client warnings. Select them with
`grep '^RPLOG '`. The warnings are still useful (see `obj_invalid`, section 5.7).

Lines from different processes are ordered by when they were written, not by
cause and effect. To order events of one fetch, use the timestamps together
with the identifiers in section 2.

---

## 2. Identifiers

| Field | Meaning | Scope |
|---|---|---|
| `rsync` | **The PP key.** The rsync base URI (`rsync://host/module`) of the repository. For a TA, the rsync base of the TAL's rsync URI, or empty if the TAL has none. Present on every line that concerns a PP. | Stable across runs |
| `notify` | RRDP notification URI from the CA certificate's SIA, as published (not normalised). | Stable across runs |
| `id` | Id of the **fetch channel**: the RRDP channel in `rrdp` lines (`rrdp_id`), the rsync channel or TA fetch in `rsync` lines, and in `http` lines the RRDP channel or TA fetch that sent the request (the notification, snapshot and delta requests of one channel all share its id). | **One run only** |
| `repo_id` | Id of the **repository object** (`struct repo`) in `parent` lines: rpki-client's record of one PP. See below. | **One run only** |
| `rrdp_id`, `rsync_id`, `ta_id` | In `repo_try`: the `id` of the channel the repository was attached to. | One run only |
| `tal` | TAL name (`ripe`, `apnic`, ...). | Stable |
| `file` | Object path relative to the cache directory. | Stable |

**`repo_id` is per PP, not per CA.** When rpki-client processes a CA
certificate, it looks for a repository object with the same rsync base URI and
the same notify URI (or both without one). It creates a new object only if none
exists. So all the CAs that publish in one PP share one `repo_id`. For example,
the thousands of CAs hosted at `rsync://rpki.ripe.net/repository` have a single
`repo_id`. Details:
- The same rsync base with a different notify URI, or with and without one, gives
  separate objects (e.g. the amazonaws PPs: one rsync base, three notify URIs).
- The TAL does not matter: a PP reached from several TALs is one object. Per-TAL
  numbers are in `repo_stats`, which has one line per repository and TAL.
- A trust anchor gets its own object per TAL, keyed by the TAL's first URI
  (usually an `https://` URI). Its `rsync=` field still shows the rsync base of
  the TAL's rsync URI.

**`id` and `repo_id` are different things.** All ids come from one counter, so
the values never collide. But a channel can serve several repositories:
- Two PPs with the same notification URI share one RRDP channel. For example,
  APNIC serves `repository` and `member_repository` from one notification.
- A repository can move from its RRDP channel to an rsync channel.

To join `parent` lines with `http`/`rrdp`/`rsync` lines, use
`(rsync, rrdp_id|rsync_id|ta_id)` from `repo_try` against `(rsync, id)`.

For one PP across runs, key on `rsync` (plus `notify` where needed). Ids are
reassigned every run.

---

## 3. Time and size fields

- All `*_us` durations are measured with `CLOCK_MONOTONIC`, in microseconds.
- `at=`, `since=`, `last_attempt=`, `this_update=` are UTC ISO 8601 with second
  precision.
- `bytes` is the HTTP body after decompression, i.e. what is written to disk.
  `wire_bytes` is the body as read from the connection: before inflate, without
  chunk framing, without headers and without TLS overhead.

---

## 4. Typical sequences

PP fetched over RRDP, nothing new (304):
```
parent: repo_try   rsync=R repo_id=12 stage=rrdp notify=N rrdp_id=13 channel=new
http:   dns_start / dns_ok / conn_ok / tls_ok      (or nothing: connection reused)
http:   http_req   rsync=R id=13 uri=N ip=... reused=0|1
http:   http_hdr   ... (one per header line)
http:   http_done  rsync=R id=13 uri=N status=304 ...
rrdp:   rrdp_decide rsync=R id=13 notify=N decision=notification_not_modified reason=http_304
rrdp:   rrdp_end   rsync=R id=13 notify=N result=ok serial=... method=notification_not_modified
parent: repo_end   rsync=R repo_id=12 stage=rrdp result=ok dur_us=...
```

RRDP fails, rsync is tried, then the cache is used:
```
parent: repo_try  ... stage=rrdp ... channel=new
rrdp:   rrdp_end  ... result=fail ... err="..."
parent: repo_end  ... stage=rrdp result=fail
parent: repo_try  ... stage=rsync rsync_id=61 channel=new
rsync:  rsync_queue / rsync_start / rsync_stderr ... / rsync_end ... result=fail exit=35
parent: repo_end  ... stage=rsync result=fail
parent: repo_try  ... stage=cache
```

---

## 5. Events

### 5.1 Run (parent)

**`run_start`**: once, just before the main loop.

| Field | Meaning |
|---|---|
| `version` | rpki-client version (`RPKI_VERSION`) |
| `commit` | `git describe --always --dirty` at build time, `unknown` if not built from git |
| `argv` | Command line; home directory replaced by `~` (also the `SUDO_USER` home) |
| `rsync_prog`, `rsync_version` | rsync program and the first line of its `--version` |
| `ipv4_route`, `ipv6_route` | 1 if the kernel has a route to 8.8.8.8 / 2001:4860:4860::8888 (UDP `connect()`, nothing sent) |
| `resolvers` | `nameserver` entries of `/etc/resolv.conf`, comma separated |
| `nca_history`, `nca_entries` | Whether `.nca_history` was found and how many entries were read |
| `timeout`, `repo_timeout`, `deadline_s` | `-s` value, per-repository timeout, seconds until the sync deadline (0 = none) |

**`run_end`**: once, just before the stdout summary. It carries every value
of the summary (`roas`, `roas_fail`, `roas_invalid`, `certs`, `certs_invalid`,
`certs_nonfunc`, `certs_deferred`, `mfts`, `mfts_fail`, `mfts_gap`, `crls`,
`repos`, `new_files`, `del_files`, `vrps`, `vrps_uniqs`, the CCR hashes, ...).
It also has:
- `elapsed_us`: time since `run_start`.
- `rc`: the exit code.
- `nofetch_reason`: `none`, `repo_limit` or `deadline`.

A run killed by the hard timeout ("excessive runtime") has no `run_end`.

### 5.2 Repository stages (parent)

**`repo_try`**: a repository starts a stage. Common fields: `rsync`, `repo_id`,
`stage`.

| `stage` | Extra fields | When |
|---|---|---|
| `ta` | `ta_id`, `channel=new` | Fetching a trust anchor certificate |
| `rrdp` | `notify`, `rrdp_id`, `channel` | The CA has a notify URI |
| `rsync` | `rsync_id`, `channel` | No notify URI, or fallback after RRDP failed |
| `cache` | `reason=noop\|repo_limit\|deadline`, or no reason | No fetch; the validated cache is used |

The `channel` field takes one of these values:
- `new`: this repository caused the fetch.
- `loading`: it joined a fetch that is still running.
- `done` / `failed`: it joined a fetch that already finished.

Only `channel=new` starts network activity. Every channel is fetched at most
once per run, and the whole RRDP channel is synced at once.

`stage=cache` without a reason follows a failed stage.

**`repo_end`**: the stage ended.
- `result=ok|fail`.
- `dur_us`: 0 if the repository joined a channel that had already ended.
- `file_failed=1`: RRDP finished but a file could not be written. rpki-client 9.9
  then warns about a fallback to rsync that it does not perform. The repository
  is served from the cache.

`result` is the state of the channel, so a joined repository gets the result of
the channel it joined.

### 5.3 Non-functional CA backoff (parent)

**`nca`**: fields `rsync`, `notify`, `ca` (CA certificate path), `action`.
`first`, `defer`, `retry` and `recovered` also have `since`, `attempts` and
`last_attempt` (for `first`: `since` is this run and `attempts=1`). `forced=1`
is added with `-N`.

| `action` | Meaning |
|---|---|
| `skiplist` / `not_shortlisted` | The repository was not fetched because of `-S` / `-H` |
| `defer` | The CA is in the backoff history and its retry time has not come: **no fetch, so the PP has no `repo_try` at all** |
| `retry` | In the history, retried this run |
| `recovered` | In the history, has a valid manifest again |
| `first` | Became non-functional this run (logged at the end of the run) |

The backoff history is `<cache>/.nca_history`. The retry decision
(`nca_decide_retry()` in `nca.c`) is:
- The first 3 attempts are made in a row.
- During the first 24 hours, a retry happens whenever 90 minutes have passed
  since the last attempt. There is no randomness in this step.
- Otherwise each run flips a coin and defers with 50% probability. If it does
  not defer, it retries only when 24 hours have passed since the CA became
  non-functional and more than a day has passed since the last attempt.

This decision is made per CA when the history is loaded. Then
`ncas_plan_retries()` batches the retries: when one CA is due, every other CA in
the history with the same rsync base URI, or (with RRDP on) the same notify URI,
is retried in the same run, even if its own decision was to defer.

So a single non-functional CA is retried about once a day after the first day,
on a run picked at random. A PP with several non-functional CAs is retried
whenever any one of them is due, i.e. more often, and `nca action=retry` can
appear for a CA that did not meet the one-day condition itself.

A broken PP can therefore disappear from `repo_try` for hours. Look for its
`nca action=defer` lines instead. Note that `-N` is buggy in 9.9: it does not
actually force the retry.

### 5.4 HTTP (http)

Every line starts with `rsync=`, `id=` and `uri=` for the request.

| Event | Fields | Notes |
|---|---|---|
| `dns_start` | `host`, `port` | `getaddrinfo()` is blocking and stalls the whole http process |
| `dns_ok` | `host`, `port`, `addrs` (comma separated, resolver order), `truncated=1`, `dur_us` | |
| `dns_fail` | `err_code`, `err` (`gai_strerror`), `dur_us` | |
| `conn_ok` / `conn_fail` | `ip`, `dur_us`, `err` | One per address tried; the next address is tried after a failure |
| `tls_ok` / `tls_fail` | `ip`, `dur_us`, `err` | A TLS failure does **not** move on to the next address |
| `http_req` | `ip`, `reused=0\|1` | Request sent. `reused=1` means an idle keep-alive connection was used, with no DNS/connect/TLS lines before it |
| `http_hdr` | `line`, `truncated=1` | Status line and every header line of every response (including 3xx and 304), cut at 2048 bytes |
| `http_done` | `status`, `bytes`, `wire_bytes`, `total_us`, `xfer_us`, `sha256` (2xx only), `location` (3xx only) | `total_us` counts from when the request left the queue; `xfer_us` counts from `http_req` and is absent if the request was never sent |
| `http_fail` | `stage`, `tried` (connect only), `err`, `total_us`, `xfer_us` | See below |

`http_fail` has one of these `stage` values: `dns`, `connect`, `tls`, `timeout`,
`read`, `write`, `parse`, `status`, `redirect`, `inflate`, `size`, `output`,
`proxy`, `uri`, `unknown`.
- `connect` and `tls` carry no `err`. The reasons are in the `conn_fail` /
  `tls_fail` lines of the same request.
- `unknown` means a failure path that the logging does not cover. Please report it.

Redirects are followed only within the same origin, up to 11 hops (the check is
`redirect_loop++ > 10`). Each hop
gets its own `http_hdr` lines and an `http_done` with `location`, and the next
request keeps the same `id`.

### 5.5 RRDP (rrdp)

Every line starts with `rsync=` (the PP that created the channel), `id=` and
`notify=`.

| Event | Fields |
|---|---|
| `rrdp_notif` | Notification as received: `session`, `serial`, `deltas`, `delta_min`, `delta_max`; local state: `local_session`, `local_serial` |
| `rrdp_decide` | `decision`, `reason`, and for deltas `from`, `to`, `count`; `serial_decreased=1` if the serial went backwards |
| `rrdp_fallback` | A delta failed within this sync, so the snapshot is tried next: `failed_serial`, `err` |
| `rrdp_end` | `result=ok\|fail`, `serial`, `method` (`notification_not_modified`, `snapshot`, `delta`, or the failed task), `err`, `aborted=1` if the parent cancelled it |

`decision` takes these values:
- `up_to_date`: the notification was downloaded but nothing changed.
- `notification_not_modified`: HTTP 304, so the notification was not parsed.
- `snapshot`.
- `delta`.

`reason` takes these values:
- Leading to `snapshot`: `new_session`, `zero_serial`, `delta_check_failed`
  (RFC 9697 desynchronisation), `too_many_deltas`, `no_deltas`, `first_delta_gap`.
- Leading to `up_to_date` or `delta`: `same_serial`, `ahead_within_2`, `delta_ok`.
- Leading to `notification_not_modified`: `http_304`.

`rrdp_fallback` is not the fallback to rsync. That one shows up in the parent's
`repo_try stage=rsync`.

### 5.6 rsync (rsync)

Every line starts with `rsync=` (base of `uri`), `id=` and `uri=`. Usually
`uri` = `rsync`; for a TA fetched over rsync, `uri` is the `.cer` file. The
external rsync is run unchanged:
`-rtO --contimeout=15 --timeout=30 ... [--compare-dest]`.

| Event | Fields | Notes |
|---|---|---|
| `rsync_queue` | `compare=0\|1` | Request received. `compare=1`: the parent asked for `--compare-dest` against the validated cache. Always 1 for a repository, 0 for a TA fetch |
| `rsync_start` | `wait_us` | Child started. At most 16 run at the same time; `wait_us` > 0 only when that limit was reached |
| `rsync_stderr` | `line` | One line per line the child wrote to stderr; the same line still goes to stderr as before |
| `rsync_end` | `result`, `exit` or `signal`, `aborted=1`, `dur_us` | `aborted=1`: the parent sent SIGTERM (per-repository timeout or deadline); rsync then exits with 20 |
| `rsync_cancel` | `wait_us` | Cancelled before it started; no child was run |

Each `rsync_queue` has exactly one `rsync_end` or `rsync_cancel`. All
`rsync_stderr` lines of a child come before its `rsync_end`.

Common exit codes:
- 5: protocol start failed, e.g. unknown module.
- 10: socket I/O, e.g. connection refused or a DNS failure.
- 23 / 24: partial transfer.
- 30: I/O timeout.
- 35: connect timeout.

On exit 35, rsync gives up on the first address that times out and does not
try the rest. The address is not printed.

### 5.7 Objects (parent)

**`obj_invalid`**: one line each time a failure counter is increased. Fields:
`rsync`, `notify`, `tal`, `type` (`cer`, `mft`, `crl`, `roa`, `aspa`, `spl`,
`tak`, ...), `kind`, `file`.

| `kind` | Counter |
|---|---|
| `fail` | Rejected (parse, signature/chain, manifest checks, uncovered resources of a certificate) |
| `invalid` | ROA/ASPA/SPL with resources not covered by the issuer |
| `gap` | Manifest number gap (the manifest itself is used) |
| `nonfunc` | CA without a valid manifest (one line per CA) |
| `deferred` | Non-functional CA whose sync was deferred by the backoff (a subset of `nonfunc` in the counters) |

The reason is not in the line, because the parser process does not pass it to
the parent. The parser's ordinary warning on stderr contains the same file path,
so join on `file` to get the reason. In tests this joined for 100% of `fail` and
`gap` lines. `nonfunc` lines from `nca first` and `deferred` lines have no
warning in the original output.

**`obj_expiring`**: a valid object close to its expiry. Fields: `rsync`,
`notify`, `tal`, `type`, `field`, `at`, `left_s`, `file`.

| `type` / `field` | Logged when | Extra fields |
|---|---|---|
| `mft` / `nextupdate` | `left_s` ≤ 4 h (`RP_MFT_EXPIRING_S`) | `this_update`, `validity_s`, `left_ratio` (= `left_s / validity_s`) |
| `cer` / `notafter` | `left_s` ≤ 7 days (`RP_CERT_EXPIRING_S`) | |

The threshold is time left, so a CA with a short manifest validity (e.g. 6 h)
shows up in normal operation. To tell "about to expire" from "the CA or the fetch
is behind its usual cycle", use `left_ratio`. Most manifests are valid for 24 h
and are normally fetched with `left_ratio` above about 0.3.

Now is rpki-client's evaluation time. ROA/ASPA expiry and CRL nextUpdate are
not logged; they follow the CRL cycle and the manifest line covers that CA.

**`repo_stats`**: one line per repository and TAL, at the end of the run.
- Prefix fields: `rsync`, `notify`, `tal`, `repo_id`.
- Object counts: every counter of the summary, per repository and TAL.
- Repository-wide values, repeated on each TAL line: `new_files`, `del_files`,
  `extra_files`, `del_extra_files`, `sync_us`.
- `mft_min_left_s`: the smallest manifest `left_s`, or -1 if there was none.

A repository with no TAL statistics gets one line with `tal=""`.

---

## 6. Invariants

These hold in every complete run, i.e. one that has a `run_end`. They were
tested with check scripts that are not in this repository yet.

- Every `repo_try` with a stage other than `cache` is followed by exactly one
  `repo_end` for the same `repo_id`.
- Each `repo_try ... channel=new` with `rrdp_id` / `rsync_id` / `ta_id` = X
  matches `(rsync, id=X)` lines of the `rrdp`, `rsync` or `http` process.
- `rrdp_end result` equals the `repo_end result` of the repository that created
  the channel (unless `file_failed=1`).
- Each `rsync_queue` has exactly one `rsync_end` or `rsync_cancel`. `rsync_end
  result` equals `repo_end stage=rsync result`.
- The sums of `repo_stats` over all lines (repository-wide fields once per
  `repo_id`) equal `run_end`. There is one exception: `del_files` and
  `del_extra_files` can be **smaller**. Files that belong to no repository are
  removed in the cleanup and counted only globally.
- `obj_invalid` lines counted per `(rsync, notify, tal, type, kind)` equal the
  `repo_stats` counters of the same key. A `kind=deferred` line counts in both
  `certs_nonfunc` and `certs_deferred`, so `certs_nonfunc` = `nonfunc` lines +
  `deferred` lines. Keep `notify` in the key: one rsync base can have several
  notify URIs (e.g. amazonaws).
- The number of distinct `repo_id` values in `repo_try` equals the
  `Repositories:` total of the summary (`repos` in `run_end`).

---

## 7. Known limitations

- **External rsync is a black box.** There is no connected IP, no transfer size,
  and no per-file information. Getting them would need different rsync
  arguments (`--stats`) or outside tracing (section 9).
- **DNS** is only what `getaddrinfo()` returns: no resolver queries, no TTLs, no
  CNAME chain.
- **IPv6**: check `ipv6_route` in `run_start`. Without a route, IPv6 addresses
  fail at once with `ENETUNREACH`, and the next address is tried.
- **Timing**: `wire_bytes` excludes headers and TLS. `dur_us` of joined
  repositories is 0.
- **Ids are per run.** Never compare `id` or `repo_id` across runs.
- **Backoff hides PPs**, see section 5.3.
- Lines over the limits are cut and end in `...` or carry `truncated=1`.
- The log is about 1 MB for `ripe.tal`. Most of it is `http_hdr`.

---

## 8. Sharing

Values that may identify the person or machine that made the log are left out:
- the user name and home directory (shown as `~` in `argv`);
- the host name.

The `resolvers` field and the `ip` fields can show the network the log was made
from. Check them before sharing.

Some fields contain whatever the servers sent, and may need to be masked before
the log is shared:
- `http_hdr` lines with `Set-Cookie` (e.g. Cloudflare `__cf_bm`, load balancer
  cookies), `CF-Ray`, `X-Amz-Cf-Id`, `X-Request-Id`, `NEL` / `Report-To`.

Mask them in a copy and keep the original log.

---

## 9. External observation (strace wrapper)

The external rsync is a black box to rpki-client (section 7). `tools/trace/`
runs rpki-client under `strace(1)` and turns the system calls of the rsync
children into RPLOG lines with proc `trace`: the DNS queries and every
connected or timed-out address. rpki-client itself is not changed.

### Usage

```
tools/trace/rp-trace.sh <dir> -- <rpki-client arguments>
tools/trace/strace2rplog.py [--merge] <dir>
```

- `rp-trace.sh` runs `$RPKI_CLIENT` (default `src/rpki-client`) with the
  arguments after `--`, under `strace -f -ff -ttt -qq -s 256 --seccomp-bpf`.
  rpki-client's stdout and stderr go to `<dir>/rpki.out` and `<dir>/rpki.log`
  as without the wrapper, the traces to `<dir>/st.<pid>`, the wall time of the
  whole wrapper to `<dir>/trace.time`.
- Traced system calls: `execve`, `clone`, `clone3`, `fork`, `vfork` (process
  tree), `socket` (type of each descriptor), `connect`, `getsockopt`
  (`SO_ERROR`, the result of a non-blocking connect), `sendto`, `sendmmsg`,
  `recvfrom` (DNS). `poll` is not traced; strace always prints signals, so a
  connect timeout is seen as `SIGALRM`.
- `strace2rplog.py` writes `<dir>/trace.log`; with `--merge` also
  `<dir>/merged.log`, the RPLOG lines of `rpki.log` and `trace.log` in timestamp
  order. It prints a summary, which is also the last line of `trace.log`.

### What rsync does (rsync 3.5.2, Linux, glibc)

1. `getaddrinfo()`: a UDP socket `connect`s to the resolver on port 53 and
   sends the A and AAAA queries in one `sendmmsg`; the answers come with
   `recvfrom`. With more than one address, glibc sorts them by `connect`ing a
   UDP socket to each (no packet is sent); these probes are not attempts.
2. For each address in order: a TCP socket, `alarm(contimeout)`, `O_NONBLOCK`,
   `connect` returning `EINPROGRESS`, `poll` every 100 ms, then
   `getsockopt(SO_ERROR)`: 0 means connected, an errno means refused and so on,
   and rsync tries the next address. An error returned by `connect` itself
   (e.g. `ENETUNREACH`) also moves on to the next address.
3. When `SIGALRM` comes first, rsync exits with 35 at once: **the remaining
   addresses are not tried.**
4. A DNS failure ends with exit 10 before any TCP socket.

### Lines

Every line starts with `rsync=`, `id=` and `uri=`. `uri` is the first
`rsync://` argument of the rsync command; `rsync` and `id` are taken from the
`rsync_start` line of `rpki.log` with the same `uri` that is closest in time
(when there is none, `id` is empty and `rsync` is the base of `uri`). Children
that rsync forks belong to the same `uri`. The timestamp is the strace time of
the first system call of the event, in the format of section 1, and strings are
escaped as in section 1.

| Event | Fields | Notes |
|---|---|---|
| `rsync_connect` | `ip`, `port`, `family` (4 or 6), `result`, `dur_us`, `attempt`, `candidates`, `untried` | One line per TCP address, in the order tried. `result`: `ok`, `refused`, `unreachable`, `timeout` (`SIGALRM`), `aborted` (the parent's `SIGTERM` came first), `unknown`, or another errno name. `dur_us`: from `connect` to the result. `candidates`: addresses from the sort probe (1 without a probe). `untried`: on the last line when it did not succeed and addresses were left |
| `rsync_dns` | `resolver`, `qname`, `qtype`, `rcode`, `answers`, `dur_us` | One line per query to port 53. `rcode`: `noerror`, `nxdomain`, `servfail`, ..., `noreply` when no answer was seen. `answers`: the answer count of the reply (CNAMEs count too). `dur_us`: from the query to its answer |
| `trace_summary` | `rsync_procs`, `rsync_connect`, `rsync_dns`, `unparsed`, `no_rsync_start`, `rsync_no_uri`, `dns_tcp`, `dns_unreadable`, `other_lines` | Last line. `unparsed`: lines of rsync processes that were not understood (the first ones are printed). `rsync_no_uri`: rsync runs without an `rsync://` argument, e.g. `rsync --version` for `run_start`. `other_lines`: trace lines of the rpki-client processes, not looked at |

Example (a timeout with an IPv6 address left):

```
RPLOG ... trace: rsync_dns rsync="rsync://rpki.example.net/repo" id=12 uri="rsync://rpki.example.net/repo" resolver=10.0.0.1 qname="rpki.example.net." qtype=A rcode=noerror answers=1 dur_us=52521
RPLOG ... trace: rsync_connect rsync="rsync://rpki.example.net/repo" id=12 uri="rsync://rpki.example.net/repo" ip=192.0.2.46 port=873 family=4 result=timeout dur_us=15000364 attempt=1 candidates=2 untried=1
```

### Known limitations

- **Linux only**, needs `strace` with `--seccomp-bpf` (5.3 or newer).
- **Load.** strace slows the rsync children down even when only a few system
  calls are traced: the attached tracer alone (`-e trace=none`) made a local
  rsync of 10 000 files take 10 s instead of 0.2–1.5 s, and a network rsync of
  28 700 files used 11–12 s instead of 1.6 s system time. For a whole run the
  network dominates: `ripe.tal` took 105 s with and 122 s without strace, with
  about the same CPU time. A slower rsync can change what times out, so compare
  runs with care.
- **The sort probe** only exists when `getaddrinfo()` returned more than one
  address; `candidates` is otherwise 1. Addresses that glibc drops (e.g. IPv6
  without a route under `AI_ADDRCONFIG`) are not seen.
- DNS over TCP (`dns_tcp`), `nscd` or `systemd-resolved` through a local socket
  and answers longer than 256 bytes are not decoded.
- `id` is matched by `uri` and time; two rsync runs of the same `uri` close
  together may be swapped.
- Another rsync (openrsync) or libc may use other system calls.
- **Sharing**: `trace.log` and `merged.log` have no user names or home paths,
  but `resolver` and `ip` show the network (section 8). The raw `st.<pid>`
  files contain full paths and the environment size; do not share them.
