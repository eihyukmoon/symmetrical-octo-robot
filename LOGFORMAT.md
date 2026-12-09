# RPLOG format

English | [한국어](LOGFORMAT.ko.md)

This fork of rpki-client 9.9 writes **RPLOG** lines. They record how the relying
party (RP) fetches data from publication points (PPs):

- DNS/HTTP/rsync requests and their results
- the decision to fetch over RRDP, fall back to rsync, or use the cache
- invalid objects and objects close to expiry
- the time and traffic of each step

RPLOG lines are always written, whatever `-v` is set to. The original rpki-client
output (warnings on stderr, summary on stdout) is unchanged.

This document tries to explain the log from what the RP does, without reading the
code. Code locations are collected in the appendix.

---

## 1. Background: how the RP synchronises PPs

Most fields point to one step of the following process.

### 1.1 Registering repositories

1. The RP reads a TAL and fetches the TA certificate.
2. While validating, each time it meets a CA certificate it reads two URIs from
   the certificate's SIA:
   - the **rsync URI** (caRepository), where the CA publishes. Mandatory.
   - the **notify URI** (rpkiNotify), the RRDP notification URI for the same
     place. Optional.
3. The rsync URI is reduced to its **base URI**, `rsync://host/module`.
4. The RP registers each **(rsync base URI, notify URI) pair** as one
   **repository** to synchronise. A new pair becomes a new repository; a pair it
   has seen before reuses that repository.

So thousands of CAs publishing in one PP make one repository. On the other hand,
the same rsync URI with a different notify URI, or with and without one, makes a
different repository. A TA certificate is fetched from the TAL, not from a CA's
SIA, so each TAL registers its own.

### 1.2 Stages: RRDP → rsync → cache

Each repository tries, in order:

1. **RRDP**: if it has a notify URI and RRDP is on (no `-R`), fetch over HTTPS.
2. **rsync**: if there is no notify URI or RRDP failed, fetch with rsync.
3. **cache**: if that fails too, or the RP decided not to fetch, use the
   previously validated cache.

A TA tries the URIs listed in the TAL (https or rsync) one after another.

### 1.3 Shared fetches and joining

The actual download, the **fetch**, is done once per URI, not once per repository:

- one RRDP fetch **per notify URI**. Repositories with the same notify URI share
  it. For example, APNIC serves two repositories with different rsync URIs
  (`repository` and `member_repository`) from one notification.
- one rsync fetch **per rsync base URI**.
- one TA fetch per TAL.

A fetch is done at most once per run. When a repository starts a stage and the
fetch has already been started, it does not download again: it **joins** that
fetch and gets its result. An RRDP fetch downloads everything in the
notification, so the data of the joined repositories comes in with it.

### 1.4 Non-functional CAs and the backoff

rpki-client 9.9 fetches broken PPs less often:

1. At the end of a run, a CA that has not produced a single valid manifest is
   treated as a **non-functional CA** and recorded in the file `.nca_history` in
   the cache directory. The file carries over to the next run.
2. In the next run, when the RP meets that CA certificate again, it checks this
   history before registering the repository (section 1.1). If the CA is not yet
   due for a retry, **the CA is skipped there**: its repository is neither
   registered nor fetched, and its manifest and the objects below it are not
   processed in this run. It had no valid manifest anyway, so no VRPs are lost;
   it is counted as `deferred` at the end of the run.
3. If a retry produces a valid manifest, the CA is removed from the history.

So the same command can fetch different PPs **depending on earlier runs**. A
broken PP can be missing from `repo_try` for hours to a day, with `nca` lines
instead. Whether the history affected a run is in its `nca action=defer`,
`retry` and `recovered` lines. For a run that fetches every PP, delete
`.nca_history` in a copy of the cache. The retry schedule and the `nca` lines are
in section 6.3.

### 1.5 rpki-client's processes

rpki-client splits its work over several processes. Each RPLOG line carries the
name of the process that wrote it.

| Process | Job |
|---|---|
| `parent` | Runs the whole thing: decides what to fetch, moves repositories between stages, collects results and statistics |
| `http` | All HTTPS requests (RRDP files, https TAs) |
| `rrdp` | Reads RRDP files and decides between snapshot and deltas |
| `rsync` | Runs the external rsync program |
| `parser` | Validates objects. Records failed objects and replaced manifests (`obj_fail`, `mft_stale`); statistics and PP information are recorded by `parent` |

---

## 2. Running and line format

### Quick start

From the top of the repository:
```
./configure && make                       # builds src/rpki-client
mkdir -p ~/rpki/cache ~/rpki/out
tools/rp-run.sh ~/rpki/logs/run1 -- -v -t ripe.tal -d ~/rpki/cache ~/rpki/out
```
The result is one file, `~/rpki/logs/run1/run.log`. Use a new log directory
for each run. Reusing the same cache (`-d`) also carries over the backoff history
(section 1.4); for a run not affected by earlier ones, delete `.nca_history` in a
copy of the cache.

### Running: `tools/rp-run.sh`

Run rpki-client with this script:
```
tools/rp-run.sh [--strace] <dir> -- <rpki-client arguments>
```
- It runs `$RPKI_CLIENT` (default `src/rpki-client`) with the arguments after `--`.
- The result is one file, `<dir>/run.log`:
  - First all of rpki-client's stderr, the RPLOG lines and the original
    rpki-client warnings in the order they were written.
  - At the end rpki-client's stdout (the summary), from the `Processing time …`
    right after `run_end`. It is added after rpki-client has exited, so it never
    mixes with the stderr lines.
- In `run.log`, lines that are not RPLOG (the original warnings and the summary) get a time in
  front: a UTC time with microseconds as in RPLOG, then the original line
  unchanged. It is the time the script received the line, usually some tens of
  µs after it was written.
  ```
  2026-12-09T03:42:19.700123Z rpki-client: …/abc.roa: …
  ```
- The exit code is rpki-client's. The script prints the elapsed time as one line
  on its stderr (`rp-run: rc=… elapsed_s=…`).
- If the directory already has `run.log` or `st.*`, it stops instead
  of overwriting. Use a new directory for each run.
- Without `python3`, stderr and stdout go to `run.log` unchanged, without times.
- If the run is interrupted (Ctrl-C etc.), the summary is not added to `run.log`.
- The first line of `run.log` is run information written by the script, not by
  rpki-client, so its process name is `rp-run`:
  ```
  <time> RPLOG rp-run: run_info commit="…" argv="…" rsync_prog="…" rsync_version="…"
  ```
  | Field | Meaning |
  |---|---|
  | `commit` | Git commit of the source tree the script is in (`git describe --always --dirty`), `unknown` if not git. Assumes the binary was built from that tree |
  | `argv` | The rpki-client arguments after `--`. The home directory is replaced by `~` (also the original user's home when run with sudo) |
  | `rsync_prog` | The rsync program rpki-client will use (given with `-e`, else `rsync`), home as `~` |
  | `rsync_version` | First line of that program's `--version`, `unknown` if it fails |

  Without `python3` this line is left out.
- `--strace` is the optional feature of section 10.

### Line format

```
<UTC time> RPLOG <process>: <event> name=value name="value" ...
2026-12-05T03:10:01.046437Z RPLOG rsync: rsync_stderr rsync="rsync://krill.ca-bc-01.ssmidge.xyz/repo" id=117 uri="rsync://krill.ca-bc-01.ssmidge.xyz/repo" line="rsync error: ..."
```

- **Time**: wall clock, UTC, ISO 8601 with microseconds and a trailing `Z`.
- **Fields** are `name=value`. A value that can contain spaces or comes from
  outside (URIs, error texts, header lines, file paths) is in double quotes.
  - Inside quotes, `"`, line breaks, tabs and the like are written as in C
    strings (`\"`, `\n`, `\t`, ...). Unprintable bytes use `vis(3)` notation
    (`\^C`, `\M-x`, octal `\034`, ...).
  - So a quoted value never contains a raw quote or line break, and can be
    matched with `"([^"\\]|\\.)*"`.
  - Values that are too long are cut and end in `...`. URIs are cut at 512 bytes.
- An **empty value** is `name=` or `name=""`.
- **Marker fields** such as `truncated=1`, `aborted=1` or `file_failed=1` only
  appear when they apply.
- A line is shorter than 4096 bytes and is written in one piece, so lines from
  different processes never mix within a line. The original rpki-client warnings are also written one
  line at a time.

### Reading the log

Every line of `run.log` starts with a time; in RPLOG lines the second field is
`RPLOG`. Select them with `awk '$2 == "RPLOG"' run.log`. The original warnings
have details that RPLOG does not (e.g. where exactly a syntax error is); look
them up by the same file path when needed.

Lines from different processes come in the order they were written, not in order
of cause and effect. To follow one fetch, use the times together with the
identifiers in section 3.

The order in the file is the order the lines were written. The times are
mostly increasing, but nearby lines can be out of order by some tens of µs: the
time of an original warning is when the script received it, and an RPLOG line
takes its time before it is written. So do not `sort` the file by time; lines
that belong together, such as a warning and the `obj_fail` right after it, can
swap places.

---

## 3. Identifiers

| Field | What it points to | Scope |
|---|---|---|
| `rsync` | **The name of the PP**: the repository's rsync base URI (`rsync://host/module`). For a TA, the base of the TAL's rsync URI, or empty if the TAL has none. On every line about a PP. | Same across runs |
| `notify` | RRDP notification URI from the CA certificate's SIA, exactly as written there. | Same across runs |
| `repo_id` | **Repository number.** One per repository the RP registered, i.e. per (rsync base URI, notify URI) pair (section 1.1). In `parent` lines. | **One run only** |
| `id` | **Fetch number.** The number of the download job (section 1.3). In `rrdp`, `rsync` and `http` lines. In `http` lines it is the RRDP or TA fetch that sent the request, so the notification, snapshot and delta requests of one RRDP fetch all have the same `id`. | **One run only** |
| `rrdp_id`, `rsync_id`, `ta_id` | In `repo_try`: the `id` of the fetch that brings in this repository's data. | One run only |
| `tal` | TAL name (`ripe`, `apnic`, ...). | Same across runs |
| `file` | Object path relative to the cache directory. | Same across runs |

### How `repo_id` and `id` relate

All numbers come from one counter, so they never collide. Usually one repository
has one fetch, but not always:

- Several repositories share one fetch (APNIC in section 1.3: two `repo_id`s, one
  RRDP `id`).
- A repository that moves from RRDP to rsync has two `id`s for one `repo_id`.
- One rsync URI with several notify URIs gives several `repo_id`s for one `rsync`
  value (e.g. amazonaws: three notify URIs, three `repo_id`s).

To join `parent` lines with `http`/`rrdp`/`rsync` lines, match
`(rsync, rrdp_id|rsync_id|ta_id)` from `repo_try` with `(rsync, id)`.

To follow a PP across runs, use `rsync` (and `notify` where needed). Numbers are
assigned anew every run.

---

## 4. Time and size

- Durations ending in `_us` are microseconds, measured with a clock that is not
  affected by changes to the system time.
- `at=`, `since=`, `last_attempt=`, `this_update=` are UTC ISO 8601 with second
  precision.
- `bytes` is the HTTP body after decompression, i.e. what is written to disk.
- `wire_bytes` is the body as read from the network: before decompression,
  without headers, without chunked-encoding framing and without TLS overhead.

---

## 5. Typical sequences

Fetched over RRDP, nothing new (HTTP 304):
```
parent: repo_try    rsync=R repo_id=12 stage=rrdp notify=N rrdp_id=13 channel=new
rrdp:   rrdp_start  rsync=R id=13 notify=N local_session="..." local_serial=...
http:   dns_start / dns_ok / conn_ok / tls_ok        (absent when a connection is reused)
http:   http_req    rsync=R id=13 uri=N ip=... reused=0|1
http:   http_hdr    ... (one per response header line)
http:   http_done   rsync=R id=13 uri=N status=304 ...
rrdp:   rrdp_decide rsync=R id=13 notify=N decision=notification_not_modified reason=http_304
rrdp:   rrdp_end    rsync=R id=13 notify=N result=ok serial=... method=notification_not_modified
parent: repo_end    rsync=R repo_id=12 stage=rrdp result=ok dur_us=...
```

RRDP (HTTPS) cannot connect, rsync is tried and fails too, the cache is used:
```
parent: repo_try    rsync=R repo_id=12 stage=rrdp notify=N rrdp_id=13 channel=new
rrdp:   rrdp_start  rsync=R id=13 notify=N local_session="..." local_serial=...
http:   dns_start   rsync=R id=13 uri=N host=...
http:   dns_ok      ... addrs=192.0.2.1,2001:db8::1
http:   conn_fail   ... ip=192.0.2.1 err="Connection timed out"
http:   conn_fail   ... ip=2001:db8::1 err="Network is unreachable"
http:   http_fail   rsync=R id=13 uri=N stage=connect tried=2 total_us=...
rrdp:   rrdp_end    rsync=R id=13 notify=N result=fail serial= method=notification err="http failed"
parent: repo_end    rsync=R repo_id=12 stage=rrdp result=fail dur_us=...
parent: repo_try    rsync=R repo_id=12 stage=rsync rsync_id=61 channel=new
rsync:  rsync_queue rsync=R id=61 uri=R compare=1
rsync:  rsync_start ... wait_us=...
rsync:  rsync_stderr ... line="rsync error: timeout waiting for daemon connection (code 35) ..."
rsync:  rsync_end   rsync=R id=61 uri=R result=fail exit=35 dur_us=...
parent: repo_end    rsync=R repo_id=12 stage=rsync result=fail dur_us=...
parent: repo_try    rsync=R repo_id=12 stage=cache reason=failed
```
The HTTP part depends on where it failed: a DNS failure gives `dns_fail` then
`http_fail stage=dns`, a TLS failure `tls_fail` then `http_fail stage=tls`, an
error status from the server `http_hdr` lines and `http_fail stage=status`. In
each case the RRDP side ends with `rrdp_end result=fail ... err="http failed"`.
If the notification came in but the snapshot or a delta failed, `method` names
that task.

---

## 6. Events

### 6.1 Run (parent)

**`run_start`**: once, when the run starts. Records the run settings only
rpki-client knows. The commit, the arguments and the rsync version are in the
`run_info` line of `rp-run.sh` (section 2).

| Field | Meaning |
|---|---|
| `version` | rpki-client version |
| `timeout`, `repo_timeout`, `deadline_s` | Time limit of the whole run (`-s`), time limit of one repository, seconds until the sync deadline (0 = none) |

**`run_end`**: once, just before the stdout summary. Fields:
- `elapsed_us`: time since `run_start`.
- `rc`: rpki-client's exit code.
- `nofetch_reason`: why fetching was stopped during the run, if it was: `none`,
  `repo_limit` or `deadline` (section 6.2).
- `repos`: number of repositories registered in this run.
- `vrps_uniqs`: final number of VRPs, duplicates removed.

A run killed for exceeding its time limit ("excessive runtime") has no `run_end`.

### 6.2 Repository stages (parent)

**`repo_try`**: a repository starts a stage (section 1.2). Common fields:
`rsync`, `repo_id`, `stage`.

| `stage` | Extra fields | When |
|---|---|---|
| `ta` | `ta_id`, `channel=new` | Fetching a TA certificate |
| `rrdp` | `notify`, `rrdp_id`, `channel` | The repository has a notify URI |
| `rsync` | `rsync_id`, `channel` | No notify URI, or after RRDP failed |
| `cache` | `reason` | Using the cache without fetching |

`channel` says how the repository relates to the fetch (section 1.3):
- `new`: this repository started the fetch. Only then is there network traffic.
- `loading`: it joined a fetch that another repository started and that is still
  running.
- `done` / `failed`: it joined a fetch that already succeeded / failed, and gets
  the result at once.

The `reason` of `stage=cache`:
- `noop`: run with `-n` (offline mode), so nothing is fetched from the network.
- `repo_limit`: too many repositories under one TAL (1000); no more fetching after
  that.
- `deadline`: the sync deadline of the run has passed.
  These two are also used when RRDP failed while fetching was stopped, so rsync is
  not tried.
- `file_failed`: an RRDP file could not be written to disk. This is a problem of
  our own disk (space, permissions, ...); rpki-client warns that it falls back to
  rsync but does not.
- `failed`: a stage that was tried failed (rsync, TA, or a new fetch that failed
  at once), or the repository joined a fetch that had already failed.

**`repo_end`**: the stage ended.
- `result=ok|fail`: the result this repository got. A joined repository gets the
  result of the fetch it joined.
- `dur_us`: time the stage took; 0 if it joined a fetch that had already ended.
- `file_failed=1`: the RRDP fetch finished but a downloaded file could not be
  written to disk. rpki-client 9.9 then warns that it falls back to rsync, but it
  does not; the repository is served from the cache.

### 6.3 Non-functional CA backoff (parent)

A **non-functional CA** is a CA that has not produced a single valid manifest,
which usually means its PP is broken. rpki-client 9.9 does not fetch such CAs
every run but retries them at intervals (backoff). The history is kept in the
file `.nca_history` in the cache directory.

**`nca`**: fields `rsync`, `notify`, `ca` (CA certificate path), `action`.
`first`, `defer`, `retry` and `recovered` also have `since` (when it became
non-functional), `attempts` and `last_attempt`. For `first`, `since` is this run
and `attempts=1`. `forced=1` is added with `-N`.

| `action` | Meaning |
|---|---|
| `skiplist` / `not_shortlisted` | Unrelated to the backoff. The CA is skipped because of the `-S` (hosts to skip) / `-H` (fetch only these hosts) option. This PP has no `repo_try` either |
| `defer` | In backoff, not fetched this run. **So this PP has no `repo_try` at all** |
| `retry` | In backoff, but retried this run |
| `recovered` | Was in backoff, was retried this run and now has a valid manifest; removed from the history. Always follows a retry in the same run |
| `first` | Became non-functional this run (logged at the end of the run) |

Whether a CA is retried is decided per CA:
- Until it has failed 3 times, it is fetched again on every run of rpki-client.
  This is one fetch per run, not several within one run; `attempts` counts them.
- During the first 24 hours after it became non-functional, it is retried when 90
  minutes have passed since the last attempt.
- After that, each run defers it with 50% probability, and even when not deferred
  it is retried only if more than a day has passed since the last attempt.

When one CA is due, every other non-functional CA with the same rsync base URI or
(with RRDP on) the same notify URI is retried in the same run.

As a result, a PP with a single non-functional CA is retried about once a day
after the first day, on a run picked at random. A PP with several is retried
whenever any one of them is due, i.e. more often, and `nca action=retry` can
appear for a CA that did not meet the one-day condition itself.

The time between `since` and a `recovered` line is how long the CA was
non-functional. Because the backoff means the RP does not check every run, it
notices the repair late: read it as an upper bound of the outage.

A broken PP can therefore be missing from `repo_try` for hours to a day. Look for
its `nca action=defer` lines instead. Note that `-N` (retry all non-functional
CAs) is buggy in 9.9 and does not actually force the retry.

### 6.4 HTTP (http)

Every line starts with `rsync=`, `id=` (the fetch that sent the request) and
`uri=` (the requested URI).

| Event | Fields | Notes |
|---|---|---|
| `dns_start` | `host`, `port` | Name lookup starts. The whole http process waits during the lookup |
| `dns_ok` | `host`, `port`, `addrs` (resolver order, comma separated), `truncated=1`, `dur_us` | Lookup succeeded |
| `dns_fail` | `err_code`, `err`, `dur_us` | Lookup failed |
| `conn_ok` / `conn_fail` | `ip`, `dur_us`, `err` | One TCP connect result per address. After a failure the next address is tried |
| `tls_ok` / `tls_fail` | `ip`, `dur_us`, `err` | TLS result. After a TLS failure the next address is **not** tried |
| `http_req` | `ip`, `reused=0\|1` | Request sent. `reused=1` means a connection from an earlier request was reused, so there are no DNS, connect or TLS lines before it |
| `http_hdr` | `line`, `truncated=1` | One per status line and header line of every response, including 3xx and 304. Cut at 2048 bytes |
| `http_done` | `status`, `bytes`, `wire_bytes`, `total_us`, `xfer_us`, `location` (3xx only) | Response received. `total_us` counts from when the request left the queue, `xfer_us` from `http_req` |
| `http_fail` | `stage`, `tried`, `err`, `total_us`, `xfer_us` | Request failed, see below |

The `stage` of `http_fail` says where it failed: `dns`, `connect`, `tls`,
`timeout`, `read`, `write`, `parse` (reading the response), `status` (unexpected
status code), `redirect`, `inflate` (decompression), `size` (too large), `output`
(writing the file), `proxy`, `uri`, `unknown`.
- `connect` and `tls` have no `err`; the reasons are in the `conn_fail` /
  `tls_fail` lines of the same request, per address. `connect` has `tried`, the
  number of addresses tried.
- `xfer_us` is absent if the request was never sent.
- `unknown` means a failure the logging could not classify. Please report it.

Redirects are followed only within the same origin (scheme, host, port), up to 11
hops. Each hop has its own `http_hdr` lines and an `http_done` with `location`,
and the next request keeps the same `id`.

### 6.5 RRDP (rrdp)

Every line starts with `rsync=` (the PP of the repository that started this RRDP
fetch), `id=` and `notify=`.

| Event | Fields | Notes |
|---|---|---|
| `rrdp_start` | `local_session`, `local_serial` | Fetch started. The RRDP state of this repository in the cache; `local_session=""` `local_serial=0` for a repository fetched for the first time |
| `rrdp_notif` | `session`, `serial`, `deltas`, `delta_min`, `delta_max` | The notification received |
| `rrdp_decide` | `decision`, `reason`, for deltas `from`, `to`, `count`, `serial_decreased=1` | What to download. `serial_decreased=1` if the serial went backwards |
| `rrdp_fallback` | `failed_serial`, `err` | A delta failed within this fetch, so the snapshot is downloaded instead |
| `rrdp_end` | `result=ok\|fail`, `serial`, `method`, `err`, `aborted=1` | Fetch ended. `method` is the last thing done (`notification_not_modified`, `snapshot`, `delta`, ...). `aborted=1` if the parent cancelled it |

`decision`:
- `up_to_date`: the notification was downloaded but nothing changed.
- `notification_not_modified`: the server answered HTTP 304, so no notification
  was downloaded.
- `snapshot`: download everything again.
- `delta`: download only the changes.

`reason`:
- Leading to `snapshot`: `new_session` (the session changed), `zero_serial`,
  `delta_check_failed` (cache and server found out of sync, RFC 9697),
  `too_many_deltas`, `no_deltas`, `first_delta_gap` (a needed delta is not in the
  notification).
- Leading to `up_to_date` or `delta`: `same_serial`, `ahead_within_2`, `delta_ok`.
- Leading to `notification_not_modified`: `http_304`.

`rrdp_fallback` is not the fallback to rsync. It is downloading the snapshot
instead of deltas within the same RRDP fetch. The fallback to rsync shows up in
the parent's `repo_try stage=rsync`.

### 6.6 rsync (rsync)

Every line starts with `rsync=`, `id=` and `uri=` (the URI given to rsync). When
fetching a repository, `uri` equals `rsync`. Only when a TA is fetched with rsync
is `uri` the TA certificate file and `rsync` its base URI.

rpki-client runs the external rsync program with its usual arguments (15 s
connect timeout, 30 s I/O timeout).

| Event | Fields | Notes |
|---|---|---|
| `rsync_queue` | `compare=0\|1` | Request received. `compare=1` asks rsync to compare with the validated cache and fetch only changed files: always 1 for a repository, 0 for a TA |
| `rsync_start` | `wait_us` | rsync started. At most 16 run at the same time; `wait_us` is above 0 only when it had to wait for that limit |
| `rsync_stderr` | `line` | One per line rsync wrote to its error output. The same line still goes to stderr as before |
| `rsync_end` | `result`, `exit` or `signal`, `aborted=1`, `dur_us` | rsync finished. `aborted=1` if the parent stopped it (repository time limit or deadline); rsync then exits with 20 |
| `rsync_cancel` | `wait_us` | Cancelled before it started; rsync was never run |

Each `rsync_queue` has exactly one `rsync_end` or `rsync_cancel`. All
`rsync_stderr` lines of one rsync come before its `rsync_end`.

Common `exit` values:
- 5: could not start the protocol with the server (e.g. unknown module).
- 10: socket I/O error (e.g. connection refused, DNS failure).
- 23 / 24: only some files were transferred.
- 30: no response during the transfer.
- 35: connect timeout.

With `exit=35`, rsync gives up at the first address that does not answer and does
not try the remaining addresses. It does not print that address either.

### 6.7 Objects (parent, parser)

**`obj_invalid`**: one line per object that failed validation. Fields: `rsync`,
`notify`, `tal`, `type` (`cer`, `mft`, `crl`, `roa`, `aspa`, `spl`, `tak`, ...),
`kind`, `file`.

| `kind` | Meaning |
|---|---|
| `fail` | Rejected (parse error, signature or certificate chain error, manifest check failed, CA certificate resources outside its issuer's, ...) |
| `invalid` | ROA/ASPA/SPL with resources outside its issuer's |
| `gap` | Manifest number skipped (the manifest itself is used) |
| `nonfunc` | Non-functional CA (section 6.3), one line per CA. `file` is the CA's certificate. It does not mean the connection failed: the fetch may have failed, or the fetched manifest may have failed validation. Tell which from the PP's `repo_end` result and the `obj_fail` reason of that CA's manifest |
| `deferred` | Non-functional CA whose fetch was deferred by the backoff. Also counted in `nonfunc` in the summary |

This line is written by the parent when it counts the object, so it has no
reason. The reason for `kind=fail` is in the `obj_fail` line the parser writes for
the same object (below). For `nonfunc` and `deferred` the reason is fixed: "no
valid manifest" and "deferred by the backoff".

**`obj_fail`** (parser): written by the parser where processing an object failed,
with the reason. Fields: `repo_id`, `type`, `file`, `reason`, `detail` (error
text, when there is one). The parser does not know the PP's URIs or the TAL name;
join on `repo_id` with `repo_try` or `repo_stats` of the same run.

| `reason` | Meaning | `detail` |
|---|---|---|
| `load` | The file could not be read (including missing) | Read error text |
| `parse` | Malformed (syntax, profile violation) | None; details are in the original warning |
| `issuer` | Issuer certificate not found | None |
| `x509` | Signature, certificate chain, CRL or validity check failed | Verification error text (e.g. `certificate has expired`, `CRL has expired`) |
| `resources` | CA certificate resources outside its issuer's, BGPsec key constraint violated | None |
| `mft_time` | Manifest not yet valid or expired | Fixed text |
| `mft_order` | Manifest number or issue time went backwards compared with the cached one, etc. | Fixed text |
| `mft_hash` | A file listed in the manifest is missing or has a different hash | File name and missing/mismatch |
| `internal` | Internal rpki-client error | Fixed text |

`obj_fail` also covers failures rpki-client does not count, such as TAK failures.
A broken CRL does not get a line of its own; it shows up as a failure of the
manifest that uses it.

**`mft_stale`** (parser): the newly fetched manifest failed a check, so **the
previous manifest from the cache was used instead**. rpki-client counts this as a
success and mostly writes no warning. It means the PP published a bad manifest
while the RP carries on with older data, and this line is the only record of it.

Fields: `repo_id`, `file` (the cached manifest used), `cause` (why the new
manifest failed, one of the `reason` values above), `detail`, `seqnum` (number of
the cached manifest used). When no new manifest was fetched at all (fetch failed,
`-n`), using the cache is normal and there is no such line; the parent's
`repo_try stage=cache` shows that case.

**`obj_expiring`**: a valid object close to its expiry. Fields: `rsync`,
`notify`, `tal`, `type`, `field`, `at` (expiry time), `left_s` (seconds left),
`file`.

| `type` / `field` | Logged when | Extra fields |
|---|---|---|
| `mft` / `nextupdate` | 4 hours or less until the manifest's nextUpdate | `this_update`, `validity_s` (validity period), `left_ratio` (= `left_s / validity_s`) |
| `cer` / `notafter` | 7 days or less until the certificate's notAfter | |

The threshold is time left, so a CA with a short manifest validity (e.g. 6 hours)
shows up in normal operation. To tell "about to expire" from "the CA is late with
its new manifest, or the RP cannot fetch the new one", use `left_ratio`. A CA
normally reissues its manifest well before it expires, so a low `left_ratio` is a
sign that reissuing or fetching is late.

"Now" is the time rpki-client validates against. ROA/ASPA expiry and CRL
nextUpdate are not logged: both follow the CRL cycle, and the manifest line
already shows the state of that CA.

**`repo_stats`**: one line per repository and TAL at the end of the run. A
repository reached from several TALs has one line per TAL.
- Prefix: `rsync`, `notify`, `tal`, `repo_id`.
- Object counts: every counter of the summary, per repository and TAL.
- Repository-wide values, repeated on each TAL line: `new_files`, `del_files`,
  `extra_files`, `del_extra_files`, `sync_us`.

A repository with no per-TAL statistics gets one line with `tal=""`.

---

## 7. Invariants

These hold in every run that has a `run_end`, i.e. every run that finished. Use
them to check that a log was not cut or mixed up. They were tested with check
scripts that are not in this repository yet.

- Every `repo_try` with a stage other than `cache` is followed by exactly one
  `repo_end` with the same `repo_id`.
- A `repo_try` with `channel=new` and `rrdp_id` / `rsync_id` / `ta_id` = X
  matches the `(rsync, id=X)` lines of `rrdp`, `rsync` and `http`.
- `rrdp_end result` equals the `repo_end result` of the repository that started
  the fetch (except with `file_failed=1`).
- Each `rrdp_start` has one `rrdp_end` with the same `id`. The exception is a
  fetch the parent gave up on after a timeout: if rpki-client ends before it
  finishes, the rrdp process exits without writing the end line. The parent side
  then has `repo_try stage=cache reason=deadline`.
- Each `rsync_queue` has exactly one `rsync_end` or `rsync_cancel`, and
  `rsync_end result` equals `repo_end stage=rsync result`.
- The sum over all `repo_stats` lines equals the matching value of the summary at
  the end of `run.log`; add repository-wide values once per `repo_id`. Exception: `del_files`
  and `del_extra_files` can be **smaller** than the summary, because files that belong to no repository and are
  removed in the cleanup count only in the global total.
- `obj_invalid` lines counted per `(rsync, notify, tal, type, kind)` equal the
  `repo_stats` counters of the same key. A `deferred` line counts in both
  `certs_nonfunc` and `certs_deferred`, so `certs_nonfunc` = `nonfunc` lines +
  `deferred` lines. Keep `notify` in the key: one rsync URI can have several
  notify URIs.
- `obj_fail` lines counted per `(repo_id, type)` equal `obj_invalid kind=fail`
  lines counted the same way. Leave out TAKs, which have no `obj_invalid`.
  `mft_stale` is not a failure and is not part of this comparison.
- The number of distinct `repo_id` values in `repo_try` equals the
  `Repositories:` total of the summary (`repos` in `run_end`).

---

## 8. Known limitations

- **External rsync is a black box.** The connected IP, the transfer size and
  per-file information happen inside a program outside rpki-client and are not
  in this log. To find out where a connection got stuck, `rp-run.sh --strace`
  (section 10) can be used.
- **DNS** is only the address list the operating system returns: no queries to
  the resolver, no TTLs, no CNAME chain.
- **IPv6**: where IPv6 does not work, a `conn_fail` to an IPv6 address fails at
  once with `err="connect: Network is unreachable"` and the next address is tried.
- **Time and size**: `wire_bytes` excludes headers and TLS. `dur_us` of a
  repository that joined an already finished fetch is 0.
- **Numbers are per run.** Never compare `id` or `repo_id` across runs.
- **The backoff can hide PPs**, see section 6.3.
- Values over the limits are cut and end in `...` or carry `truncated=1`.
- Most of the log volume is `http_hdr`.
- Some things rpki-client does not count as failures are not recorded, e.g. an
  attempt to process the same file twice. They are only in the original warnings.

---

## 9. Sharing

Values that could identify the person or machine that made the log are left out:
- the user name and home directory (shown as `~` in `argv` and `rsync_prog` of `run_info`);
- the host name.

The `ip` field, and the `resolver` field of `rsync_dns` lines made with
`--strace`, can show the network the log was made from. Check them before
sharing.

If rpki-client is run with wrong arguments, its error message contains the
absolute path of the rpki-client binary, including the home directory. Normal
runs do not have it.

Some fields hold whatever the servers sent and may need masking before sharing:
- `http_hdr` lines with `Set-Cookie` (e.g. Cloudflare `__cf_bm`, load balancer
  cookies), `CF-Ray`, `X-Amz-Cf-Id`, `X-Request-Id`, `NEL` / `Report-To`.

Mask them in a copy and keep the original log.

---

## 10. Optional feature: `--strace`

**A tool to turn on when needed.** Use it to see which address a PP that fell
back to rsync connected to, or got stuck at. You can run all PPs as usual, or one
PP with `-H`. What to watch out for is under "Running all PPs" and "Known
limitations" below.

The external rsync is a program rpki-client cannot see into (section 8). With
`--strace`, `rp-run.sh` runs rpki-client under `strace(1)` and turns the DNS queries and
connection attempts that rsync asks the operating system for into RPLOG-style
lines (process name `trace`). They show which address rsync connected to and
which one did not answer. rpki-client itself is not changed.

### Usage

```
tools/rp-run.sh --strace <dir> -- <rpki-client arguments>
```

- The result is the same single `run.log` as without `--strace`. The converted lines (`rsync_dns`, `rsync_connect`) are put into
  `run.log` where their times fit among the RPLOG lines (the time-stamped
  original warnings are not used for this), and the last line, after the stdout summary, is the
  conversion summary (`trace_summary`). The order of the existing lines is not changed.
- The raw traces (`st.<pid>`) are removed after the conversion. If the conversion
  fails or `python3` is missing, they are kept with a warning; fix the problem and
  convert again with `tools/trace/strace2rplog.py <dir>`.

### Running all PPs

In a normal run (no `-R`), rsync is used only for PPs whose RRDP failed, and those
mostly fail at the connect step and fetch hardly any files. So running all PPs
with strace does not slow the run down much, and it records the connections of
every PP that fell back to rsync in one go. Keep in mind:
- Do not use `rsync_end` `dur_us` from such a run as measurements; strace inflates
  it. HTTP and RRDP times are hardly affected.
- If a large PP falls back to rsync (e.g. an RRDP snapshot fails and a whole RIR
  repository is fetched with rsync), that rsync slows down a lot and can hit time
  limits, giving a different result than without strace. Check whether the
  `rsync_end` after `repo_try stage=rsync` took long.
- For a series of measurement runs, run without strace and mix in a strace run now
  and then.

### How rsync connects (checked with rsync 3.5.2, Linux, glibc)

1. It looks up the host name: it sends A and AAAA queries to the resolver (port
   53) and reads the answers. With more than one address, the operating system
   checks a route to each address to sort them. This check sends nothing and is
   not a connection attempt.
2. It tries the addresses in order. It asks for a connection and waits up to the
   connect timeout (15 s). If it connects, it uses that address; on an error such
   as "refused" it moves on to the next address.
3. If nothing answers within the timeout, rsync exits at once with `exit=35`.
   **The remaining addresses are not tried.**
4. If the lookup fails, it exits with `exit=10` without trying to connect.

### Lines

Every line starts with `rsync=`, `id=` and `uri=`. `uri` is the `rsync://` URI
given to rsync. `rsync` and `id` come from the `rsync_start` line in `run.log`
with the same `uri` and the closest time (if none is found, `id` is empty and
`rsync` is the base of `uri`). Time and string notation follow section 2.

| Event | Fields | Notes |
|---|---|---|
| `rsync_connect` | `ip`, `port`, `family` (4 or 6), `result`, `dur_us`, `attempt`, `candidates`, `untried` | One line per address tried, in order. `result`: `ok`, `refused`, `unreachable`, `timeout` (no answer), `aborted` (the parent stopped it first), `unknown`, or another error name. `dur_us`: from the connect request to its result. `attempt`: which address this is. `candidates`: number of addresses found. `untried`: addresses rsync left untried. Only on the last `rsync_connect` line of that rsync, and only when that attempt failed with candidates left (rsync gave up with addresses remaining) |
| `rsync_dns` | `resolver`, `qname`, `qtype`, `rcode`, `answers`, `dur_us` | One line per query sent to a resolver. `rcode`: `noerror`, `nxdomain`, `servfail`, ..., or `noreply` if no answer was seen. `answers`: number of records in the answer (CNAMEs included). `dur_us`: from query to answer |
| `trace_summary` | `rsync_procs`, `rsync_connect`, `rsync_dns`, `unparsed`, `no_rsync_start`, `dns_tcp`, `dns_unreadable`, `other_lines` | Last line, conversion statistics. It is there even when rsync never ran and there are no other trace lines, so a missing one means the conversion did not happen. `unparsed`: lines that could not be read |

Example (two addresses, gave up at the first one that did not answer):

```
... RPLOG trace: rsync_dns rsync="rsync://rpki.example.net/repo" id=12 uri="rsync://rpki.example.net/repo" resolver=10.0.0.1 qname="rpki.example.net." qtype=A rcode=noerror answers=1 dur_us=52521
... RPLOG trace: rsync_connect rsync="rsync://rpki.example.net/repo" id=12 uri="rsync://rpki.example.net/repo" ip=192.0.2.46 port=873 family=4 result=timeout dur_us=15000364 attempt=1 candidates=2 untried=1
```

### Known limitations

- **Linux only**, and needs a `strace` with `--seccomp-bpf` (5.3 or later).
- **rsync gets slower.** Just attaching strace slows rsync down in proportion to
  the number of files it fetches. For a whole run the network time hides most of
  it, but a slower rsync can hit time limits in different places.
- Addresses the operating system filters out beforehand (e.g. IPv6 without a
  route) are not seen. With only one address, `candidates` is 1.
- DNS over TCP, lookups through a local cache such as `nscd` or
  `systemd-resolved`, and answers longer than 256 bytes are not read.
- `id` is matched by `uri` and time. Two rsync runs for the same `uri` at almost
  the same time could be swapped.
- Another rsync (openrsync) or another libc may behave differently.
- **Sharing**: the converted lines contain no user name or home path, but
  `resolver` and `ip` show the network (section 9). `st.<pid>` files left after a
  failed conversion contain full paths; do not share them.

---

## Appendix: code locations (for developers)

| What | Where |
|---|---|
| Writing lines and escaping strings | `rplog()`, `rplog_str()` in `src/main.c` |
| Run, object and `nca` lines | `src/main.c` |
| Registering repositories and stages (`repo_try`, `repo_end`, `repo_stats`, `obj_expiring`) | `repo_lookup()`, `ta_lookup()`, `repo_done()` etc. in `src/repo.c` |
| Object failures and replaced manifests (`obj_fail`, `mft_stale`) | `src/parser.c` |
| Backoff decision | `nca_decide_retry()`, `ncas_plan_retries()` in `src/nca.c` |
| HTTP | `src/http.c` |
| RRDP | `src/rrdp.c`, `src/rrdp_notification.c` |
| rsync | `src/rsync.c` |
| Expiry thresholds | `RP_MFT_EXPIRING_S` (4 h), `RP_CERT_EXPIRING_S` (7 days) |
| Length limits | URIs 512 bytes (`RPLOG_URI_MAX`), header lines 2048 bytes |
| Run script | `tools/rp-run.sh`, time stamps `tools/rp-stamp.py`, strace conversion `tools/trace/strace2rplog.py` |
