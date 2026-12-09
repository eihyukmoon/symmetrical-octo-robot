# RPLOG 형식

[English](LOGFORMAT.md) | 한국어

이 rpki-client 9.9 포크는 **RPLOG** 줄을 남깁니다. RPLOG는 RP(relying party)가
PP(publication point)에서 데이터를 가져오는 과정을 기록합니다. 기록하는 내용은
다음과 같습니다.

- DNS/HTTP/rsync 요청
- RRDP 판단과 rsync로의 대체
- 무효 객체와 만료가 임박한 객체
- 단계별 소요 시간과 트래픽

RPLOG 줄은 `-v` 설정과 관계없이 항상 출력됩니다. 원래 rpki-client의 출력
(stderr 경고, stdout 요약)은 그대로입니다.

기준이 되는 코드는 `src/main.c`의 `rplog()` / `rplog_str()`와, `src/main.c`,
`src/repo.c`, `src/http.c`, `src/rrdp.c`, `src/rsync.c`의 `rp_*` 함수들입니다.

---

## 1. 줄 형식

```
RPLOG <UTC 타임스탬프> <proc>: <event> key=value key="value" ...
RPLOG 2026-12-05T03:10:01.046437Z rsync: rsync_stderr rsync="rsync://krill.ca-bc-01.ssmidge.xyz/repo" id=117 uri="rsync://krill.ca-bc-01.ssmidge.xyz/repo" line="rsync error: ..."
```

- **타임스탬프**: 벽시계 시각(`CLOCK_REALTIME`)입니다. UTC, 마이크로초 단위,
  ISO 8601 형식이며 끝에 `Z`가 붙습니다.
- **proc**: 줄을 쓴 rpki-client 프로세스입니다. `parent`, `http`, `rrdp`, `rsync`
  중 하나입니다. parser 프로세스는 RPLOG를 쓰지 않습니다.
- **필드**는 `key=value` 형식입니다. 공백이 들어갈 수 있거나 외부에서 온 값
  (URI, 오류 문구, 헤더 줄, 파일 이름)은 큰따옴표로 감싸고 `rplog_str()`로
  이스케이프합니다.
  - 먼저 `vis(3)`의 `VIS_SAFE`로 인코딩하고, 그 뒤 남은 문자를 `\"`, `\n`, `\r`,
    `\t`, `\b`, `\a`로 바꿉니다. 0x1c / 0x9c / 0xdc 바이트는 8진수(`\034` 등)로
    씁니다.
  - 결과에는 `"`와 줄바꿈이 없고, 모든 `\`는 완전한 이스케이프 시퀀스의
    시작입니다. 그래서 따옴표 값은 `"([^"\\]|\\.)*"`로 찾을 수 있습니다.
  - 잘린 값은 `...`로 끝납니다. URI는 512바이트(`RPLOG_URI_MAX`)에서 잘립니다.
- **빈 값**은 `key=`(따옴표 없음) 또는 `key=""`(따옴표 있음)로 씁니다.
- `truncated=1`, `aborted=1`, `file_failed=1` 같은 **선택 플래그**는 해당할 때만
  나옵니다.
- 한 줄은 **`write(2)` 한 번**으로 쓰고, 4096바이트보다 짧습니다. 그래서 여러
  프로세스의 줄이 한 줄 안에서 섞이지 않습니다.
- 모든 프로세스에서 stderr는 **줄 단위 버퍼**(`setvbuf(..., _IOLBF)`)입니다.
  원래 rpki-client 경고도 한 줄이 write 한 번으로 나가므로, RPLOG 줄은 항상
  줄 맨 앞에서 시작합니다.

### 로그 읽기

RPLOG 줄은 원래 rpki-client 경고와 같은 stderr로 나갑니다. `grep '^RPLOG '`로
골라내면 됩니다. 원래 경고도 쓸모가 있습니다(5.7절 `obj_invalid` 참고).

여러 프로세스의 줄은 원인과 결과의 순서가 아니라 쓰인 순서대로 나옵니다. 한
번의 가져오기에 속한 이벤트를 순서대로 보려면, 타임스탬프와 2절의 식별자를
함께 쓰세요.

---

## 2. 식별자

| 필드 | 의미 | 유효 범위 |
|---|---|---|
| `rsync` | **PP의 키**입니다. 저장소의 rsync 기준 URI(`rsync://host/module`)입니다. TA라면 TAL에 적힌 rsync URI의 기준 URI이고, TAL에 rsync URI가 없으면 빈 값입니다. PP에 관한 모든 줄에 있습니다. | 실행 간에 유지 |
| `notify` | CA 인증서의 SIA에 적힌 RRDP notification URI입니다. 적힌 그대로이며 정규화하지 않습니다. | 실행 간에 유지 |
| `id` | **가져오기 채널**의 id입니다. `rrdp` 줄에서는 RRDP 채널(`rrdp_id`), `rsync` 줄에서는 rsync 채널 또는 TA 가져오기를 가리킵니다. `http` 줄에서는 그 요청을 보낸 RRDP 채널이나 TA 가져오기의 id입니다(한 채널의 notification, snapshot, delta 요청은 모두 같은 id를 씁니다). | **한 실행 안에서만** |
| `repo_id` | `parent` 줄에서 **저장소 객체**(`struct repo`)의 id입니다. rpki-client가 PP 하나를 관리하려고 만드는 기록입니다. 아래 설명을 보세요. | **한 실행 안에서만** |
| `rrdp_id`, `rsync_id`, `ta_id` | `repo_try`에서 저장소가 붙은 채널의 `id`입니다. | 한 실행 안에서만 |
| `tal` | TAL 이름(`ripe`, `apnic` 등)입니다. | 실행 간에 유지 |
| `file` | 캐시 디렉터리 기준 객체 경로입니다. | 실행 간에 유지 |

**`repo_id`는 CA마다가 아니라 PP마다 하나입니다.** rpki-client는 CA 인증서를
처리할 때, rsync 기준 URI와 notify URI가 같은(둘 다 notify가 없는 경우 포함)
저장소 객체가 이미 있는지 찾고, 없을 때만 새로 만듭니다. 그래서 한 PP에 게시하는
CA들은 모두 같은 `repo_id`를 씁니다. 예를 들어 `rsync://rpki.ripe.net/repository`에
있는 수천 개의 CA는 `repo_id` 하나를 함께 씁니다. 세부 사항은 다음과 같습니다.
- rsync 기준 URI가 같아도 notify URI가 다르거나, 한쪽만 notify가 있으면 서로 다른
  객체가 됩니다(예: amazonaws PP는 rsync 기준 URI 하나에 notify URI가 3개).
- TAL은 구분하지 않습니다. 여러 TAL에서 도달한 PP도 객체는 하나입니다. TAL별
  숫자는 저장소×TAL마다 한 줄씩 나오는 `repo_stats`에 있습니다.
- TA는 TAL마다 따로 객체가 생기고, 키는 TAL의 첫 번째 URI(대개 `https://`)입니다.
  그래도 `rsync=` 필드에는 TAL의 rsync URI를 기준 URI로 바꾼 값이 찍힙니다.

**`id`와 `repo_id`는 서로 다른 대상입니다.** 모든 id는 같은 카운터에서 나와서
값이 겹치지는 않습니다. 하지만 채널 하나가 여러 저장소를 맡을 수 있습니다.
- notification URI가 같은 두 PP는 RRDP 채널 하나를 함께 씁니다. 예를 들어
  APNIC은 `repository`와 `member_repository`를 notification 하나로 제공합니다.
- 저장소 하나가 RRDP 채널에서 rsync 채널로 옮겨 갈 수 있습니다.

`parent` 줄과 `http`/`rrdp`/`rsync` 줄을 이으려면, `repo_try`의
`(rsync, rrdp_id|rsync_id|ta_id)`를 `(rsync, id)`와 맞추세요.

여러 실행에 걸쳐 같은 PP를 보려면 `rsync`(필요하면 `notify`도)를 키로 쓰세요.
id는 실행마다 새로 매겨집니다.

---

## 3. 시간과 크기 필드

- 모든 `*_us` 소요 시간은 `CLOCK_MONOTONIC`으로 잰 마이크로초입니다.
- `at=`, `since=`, `last_attempt=`, `this_update=`는 UTC ISO 8601이고 초 단위입니다.
- `bytes`는 압축을 푼 뒤의 HTTP 본문, 즉 디스크에 쓴 크기입니다. `wire_bytes`는
  연결에서 읽은 본문입니다. 압축을 풀기 전이고, chunk 구분 바이트·헤더·TLS
  오버헤드는 빠집니다.

---

## 4. 대표적인 흐름

RRDP로 가져왔는데 바뀐 게 없는 경우(304):
```
parent: repo_try   rsync=R repo_id=12 stage=rrdp notify=N rrdp_id=13 channel=new
http:   dns_start / dns_ok / conn_ok / tls_ok      (연결을 재사용하면 없음)
http:   http_req   rsync=R id=13 uri=N ip=... reused=0|1
http:   http_hdr   ... (헤더 한 줄마다 하나)
http:   http_done  rsync=R id=13 uri=N status=304 ...
rrdp:   rrdp_decide rsync=R id=13 notify=N decision=notification_not_modified reason=http_304
rrdp:   rrdp_end   rsync=R id=13 notify=N result=ok serial=... method=notification_not_modified
parent: repo_end   rsync=R repo_id=12 stage=rrdp result=ok dur_us=...
```

RRDP가 실패해서 rsync를 시도하고, 그것도 실패해 캐시를 쓰는 경우:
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

## 5. 이벤트

### 5.1 실행 (parent)

**`run_start`**: 메인 루프 직전에 한 번 나옵니다.

| 필드 | 의미 |
|---|---|
| `version` | rpki-client 버전(`RPKI_VERSION`) |
| `commit` | 빌드할 때의 `git describe --always --dirty`. git에서 빌드하지 않았으면 `unknown` |
| `argv` | 실행 인자. 홈 디렉터리는 `~`로 바뀝니다(`SUDO_USER`의 홈도 포함) |
| `rsync_prog`, `rsync_version` | 쓰는 rsync 프로그램과 `--version` 출력의 첫 줄 |
| `ipv4_route`, `ipv6_route` | 커널에 8.8.8.8 / 2001:4860:4860::8888로 가는 경로가 있으면 1. UDP `connect()`만 하고 패킷은 보내지 않습니다 |
| `resolvers` | `/etc/resolv.conf`의 `nameserver` 목록(쉼표로 구분) |
| `nca_history`, `nca_entries` | `.nca_history`가 있었는지와 읽은 항목 수 |
| `timeout`, `repo_timeout`, `deadline_s` | `-s` 값, 저장소별 제한 시간, 동기화 마감까지 남은 초(0이면 마감 없음) |

**`run_end`**: stdout 요약 직전에 한 번 나옵니다. 요약에 나오는 값을 모두
담습니다(`roas`, `roas_fail`, `roas_invalid`, `certs`, `certs_invalid`,
`certs_nonfunc`, `certs_deferred`, `mfts`, `mfts_fail`, `mfts_gap`, `crls`,
`repos`, `new_files`, `del_files`, `vrps`, `vrps_uniqs`, CCR 해시 등). 그 밖에
다음 필드가 있습니다.
- `elapsed_us`: `run_start`부터 걸린 시간.
- `rc`: 종료 코드.
- `nofetch_reason`: `none`, `repo_limit`, `deadline` 중 하나.

강제 종료("excessive runtime")된 실행에는 `run_end`가 없습니다.

### 5.2 저장소 단계 (parent)

**`repo_try`**: 저장소가 한 단계를 시작합니다. 공통 필드는 `rsync`, `repo_id`,
`stage`입니다.

| `stage` | 추가 필드 | 언제 |
|---|---|---|
| `ta` | `ta_id`, `channel=new` | TA 인증서를 가져올 때 |
| `rrdp` | `notify`, `rrdp_id`, `channel` | CA에 notify URI가 있을 때 |
| `rsync` | `rsync_id`, `channel` | notify URI가 없거나, RRDP 실패 뒤 대체할 때 |
| `cache` | `reason=noop\|repo_limit\|deadline` 또는 사유 없음 | 가져오지 않고 검증된 캐시를 쓸 때 |

`channel` 필드는 다음 값 중 하나입니다.
- `new`: 이 저장소 때문에 가져오기가 시작됐습니다.
- `loading`: 이미 진행 중인 가져오기에 합류했습니다.
- `done` / `failed`: 이미 끝난 가져오기에 합류했습니다.

네트워크 활동은 `channel=new`일 때만 생깁니다. 채널은 한 실행에서 최대 한 번만
가져오고, RRDP 채널은 통째로 동기화합니다.

사유가 없는 `stage=cache`는 앞 단계가 실패한 뒤에 나옵니다.

**`repo_end`**: 단계가 끝났습니다.
- `result=ok|fail`.
- `dur_us`: 이미 끝난 채널에 합류했으면 0입니다.
- `file_failed=1`: RRDP는 끝났지만 파일을 쓰지 못한 경우입니다. 이때
  rpki-client 9.9는 rsync로 대체한다고 경고하지만 실제로는 대체하지 않고,
  저장소는 캐시에서 제공됩니다.

`result`는 채널의 상태입니다. 그래서 합류한 저장소는 합류한 채널의 결과를
받습니다.

### 5.3 비기능 CA 백오프 (parent)

**`nca`**: 필드는 `rsync`, `notify`, `ca`(CA 인증서 경로), `action`입니다.
`first`, `defer`, `retry`, `recovered`에는 `since`, `attempts`, `last_attempt`도
붙습니다(`first`는 `since`가 이번 실행 시각이고 `attempts=1`). `-N`을 쓰면
`forced=1`도 붙습니다.

| `action` | 의미 |
|---|---|
| `skiplist` / `not_shortlisted` | `-S` / `-H` 때문에 가져오지 않음 |
| `defer` | 백오프 이력에 있고 재시도 시각이 아직 안 됨. **가져오지 않으므로 그 PP의 `repo_try`가 아예 없습니다** |
| `retry` | 이력에 있고, 이번 실행에서 다시 시도함 |
| `recovered` | 이력에 있었는데 다시 유효한 manifest가 생김 |
| `first` | 이번 실행에서 처음 비기능이 됨(실행 끝에 기록) |

백오프 이력은 `<cache>/.nca_history`에 있습니다. 재시도 여부는 다음과 같이
정합니다(`nca.c`의 `nca_decide_retry()`).
- 처음 3번은 연달아 시도합니다.
- 처음 24시간 동안은 마지막 시도 후 90분이 지났으면 재시도합니다. 이 단계에는
  무작위 요소가 없습니다.
- 그 밖에는 실행마다 동전을 던져 50% 확률로 미룹니다. 미루지 않은 경우에도,
  비기능이 된 지 24시간이 지났고 마지막 시도 후 하루가 넘었을 때만 재시도합니다.

이 판단은 이력을 읽을 때 CA마다 한 번 합니다. 그다음 `ncas_plan_retries()`가
재시도를 묶습니다. 어떤 CA가 재시도 대상이 되면, 이력에 있는 다른 CA 중 rsync
기준 URI가 같거나 (RRDP가 켜져 있을 때) notify URI가 같은 CA도 모두 같은
실행에서 재시도합니다. 그 CA 자신의 판단이 '미룸'이었더라도 마찬가지입니다.

그래서 비기능 CA가 하나뿐이면 첫날 이후 대략 하루에 한 번, 무작위로 고른
실행에서 재시도됩니다. 한 PP에 비기능 CA가 여러 개 있으면 그중 하나만 대상이
되어도 함께 재시도되므로 더 자주 재시도되고, 하루 조건을 채우지 않은 CA에도
`nca action=retry`가 찍힐 수 있습니다.

그래서 고장 난 PP가 몇 시간 동안 `repo_try`에서 사라질 수 있습니다. 그럴 때는
그 PP의 `nca action=defer` 줄을 보세요. 9.9의 `-N`에는 버그가 있어서 실제로
재시도를 강제하지 못합니다.

### 5.4 HTTP (http)

모든 줄은 요청의 `rsync=`, `id=`, `uri=`로 시작합니다.

| 이벤트 | 필드 | 참고 |
|---|---|---|
| `dns_start` | `host`, `port` | `getaddrinfo()`는 블로킹이라 http 프로세스 전체가 멈춥니다 |
| `dns_ok` | `host`, `port`, `addrs`(리졸버가 준 순서, 쉼표로 구분), `truncated=1`, `dur_us` | |
| `dns_fail` | `err_code`, `err`(`gai_strerror`), `dur_us` | |
| `conn_ok` / `conn_fail` | `ip`, `dur_us`, `err` | 시도한 주소마다 하나. 실패하면 다음 주소로 넘어갑니다 |
| `tls_ok` / `tls_fail` | `ip`, `dur_us`, `err` | TLS가 실패하면 다음 주소로 **넘어가지 않습니다** |
| `http_req` | `ip`, `reused=0\|1` | 요청을 보냄. `reused=1`은 유휴 keep-alive 연결을 썼다는 뜻이고, 그 앞에 DNS/connect/TLS 줄이 없습니다 |
| `http_hdr` | `line`, `truncated=1` | 모든 응답(3xx, 304 포함)의 상태 줄과 헤더 줄. 2048바이트에서 자릅니다 |
| `http_done` | `status`, `bytes`, `wire_bytes`, `total_us`, `xfer_us`, `sha256`(2xx만), `location`(3xx만) | `total_us`는 요청이 대기열을 떠난 때부터, `xfer_us`는 `http_req`부터 잽니다. 요청을 보내지 못했으면 `xfer_us`가 없습니다 |
| `http_fail` | `stage`, `tried`(connect만), `err`, `total_us`, `xfer_us` | 아래 참고 |

`http_fail`의 `stage`는 다음 중 하나입니다: `dns`, `connect`, `tls`, `timeout`,
`read`, `write`, `parse`, `status`, `redirect`, `inflate`, `size`, `output`,
`proxy`, `uri`, `unknown`.
- `connect`와 `tls`에는 `err`가 없습니다. 원인은 같은 요청의 `conn_fail` /
  `tls_fail` 줄에 있습니다.
- `unknown`은 로그가 다루지 못한 실패 경로라는 뜻입니다. 나오면 알려 주세요.

리다이렉트는 같은 origin 안에서만 최대 11번 따라갑니다(검사가 `redirect_loop++ > 10`). 단계마다 `http_hdr`
줄과 `location`이 붙은 `http_done`이 나오고, 다음 요청은 같은 `id`를 씁니다.

### 5.5 RRDP (rrdp)

모든 줄은 `rsync=`(채널을 만든 PP), `id=`, `notify=`로 시작합니다.

| 이벤트 | 필드 |
|---|---|
| `rrdp_notif` | 받은 notification: `session`, `serial`, `deltas`, `delta_min`, `delta_max`. 로컬 상태: `local_session`, `local_serial` |
| `rrdp_decide` | `decision`, `reason`. delta라면 `from`, `to`, `count`. serial이 뒤로 갔으면 `serial_decreased=1` |
| `rrdp_fallback` | 이번 동기화에서 delta가 실패해 다음으로 snapshot을 시도함: `failed_serial`, `err` |
| `rrdp_end` | `result=ok\|fail`, `serial`, `method`(`notification_not_modified`, `snapshot`, `delta`, 또는 실패한 작업), `err`, parent가 취소했으면 `aborted=1` |

`decision` 값은 다음과 같습니다.
- `up_to_date`: notification은 내려받았지만 바뀐 게 없음.
- `notification_not_modified`: HTTP 304라서 notification을 해석하지 않음.
- `snapshot`.
- `delta`.

`reason` 값은 다음과 같습니다.
- `snapshot`으로 이어지는 것: `new_session`, `zero_serial`, `delta_check_failed`
  (RFC 9697 비동기화 감지), `too_many_deltas`, `no_deltas`, `first_delta_gap`.
- `up_to_date`나 `delta`로 이어지는 것: `same_serial`, `ahead_within_2`, `delta_ok`.
- `notification_not_modified`로 이어지는 것: `http_304`.

`rrdp_fallback`은 rsync로의 대체가 아닙니다. rsync로의 대체는 parent의
`repo_try stage=rsync`로 나타납니다.

### 5.6 rsync (rsync)

모든 줄은 `rsync=`(`uri`의 기준 URI), `id=`, `uri=`로 시작합니다. 보통
`uri` = `rsync`이고, TA를 rsync로 가져올 때만 `uri`가 `.cer` 파일입니다. 외부
rsync는 원래 인자 그대로 실행합니다:
`-rtO --contimeout=15 --timeout=30 ... [--compare-dest]`.

| 이벤트 | 필드 | 참고 |
|---|---|---|
| `rsync_queue` | `compare=0\|1` | 요청을 받음. `compare=1`: parent가 검증된 캐시를 대상으로 `--compare-dest`를 요청함. 저장소는 항상 1, TA 가져오기는 0 |
| `rsync_start` | `wait_us` | 자식 프로세스 시작. 동시에 최대 16개까지 돌고, 그 한도에 걸렸을 때만 `wait_us`가 0보다 큽니다 |
| `rsync_stderr` | `line` | 자식이 stderr에 쓴 줄마다 하나. 같은 줄은 예전처럼 stderr에도 그대로 나갑니다 |
| `rsync_end` | `result`, `exit` 또는 `signal`, `aborted=1`, `dur_us` | `aborted=1`: parent가 SIGTERM을 보냄(저장소별 제한 시간 또는 마감). 이때 rsync는 20으로 끝납니다 |
| `rsync_cancel` | `wait_us` | 시작하기 전에 취소됨. 자식을 실행하지 않았습니다 |

`rsync_queue`마다 `rsync_end`나 `rsync_cancel`이 정확히 하나 있습니다. 한 자식의
`rsync_stderr` 줄은 모두 그 자식의 `rsync_end`보다 먼저 나옵니다.

자주 나오는 종료 코드:
- 5: 프로토콜 시작 실패(예: 없는 모듈).
- 10: 소켓 I/O(예: 연결 거부, DNS 실패).
- 23 / 24: 일부만 전송됨.
- 30: I/O 타임아웃.
- 35: 연결 타임아웃.

종료 코드 35일 때 rsync는 처음으로 타임아웃 난 주소에서 포기하고 나머지 주소는
시도하지 않습니다. 그 주소도 출력하지 않습니다.

### 5.7 객체 (parent)

**`obj_invalid`**: 실패 카운터가 올라갈 때마다 한 줄씩 나옵니다. 필드는
`rsync`, `notify`, `tal`, `type`(`cer`, `mft`, `crl`, `roa`, `aspa`, `spl`, `tak`
등), `kind`, `file`입니다.

| `kind` | 카운터 |
|---|---|
| `fail` | 거부됨(해석 실패, 서명/체인, manifest 검사, 인증서의 자원 범위 밖) |
| `invalid` | 발급자가 포함하지 않는 자원을 가진 ROA/ASPA/SPL |
| `gap` | manifest 번호에 빈틈이 있음(manifest 자체는 사용됨) |
| `nonfunc` | 유효한 manifest가 없는 CA(CA당 한 줄) |
| `deferred` | 백오프로 동기화가 미뤄진 비기능 CA(카운터에서는 `nonfunc`의 부분집합) |

parser 프로세스가 parent에게 사유를 넘기지 않기 때문에, 줄에 사유는 없습니다.
대신 parser가 stderr에 쓰는 원래 경고에 같은 파일 경로가 들어 있으니, `file`로
이어 붙이면 사유를 얻을 수 있습니다. 시험해 보니 `fail`과 `gap` 줄은 100%
이어졌습니다. `nca first`에서 나온 `nonfunc` 줄과 `deferred` 줄은 원래 출력에
경고가 없습니다.

**`obj_expiring`**: 유효하지만 만료가 가까운 객체입니다. 필드는 `rsync`,
`notify`, `tal`, `type`, `field`, `at`, `left_s`, `file`입니다.

| `type` / `field` | 기록 조건 | 추가 필드 |
|---|---|---|
| `mft` / `nextupdate` | `left_s` ≤ 4시간(`RP_MFT_EXPIRING_S`) | `this_update`, `validity_s`, `left_ratio`(= `left_s / validity_s`) |
| `cer` / `notafter` | `left_s` ≤ 7일(`RP_CERT_EXPIRING_S`) | |

기준이 남은 시간이라서, manifest 유효기간이 짧은 CA(예: 6시간)는 정상 상태에서도
기록됩니다. "곧 만료된다"와 "CA나 가져오기가 평소 주기보다 늦어졌다"를
구분하려면 `left_ratio`를 보세요. 대부분의 manifest는 유효기간이 24시간이고,
정상이라면 `left_ratio`가 약 0.3 이상인 상태로 가져옵니다.

"지금"은 rpki-client의 평가 시각입니다. ROA/ASPA 만료와 CRL nextUpdate는 기록하지
않습니다. 둘 다 CRL 주기를 따라가고, 그 CA의 상태는 manifest 줄이 보여 주기
때문입니다.

**`repo_stats`**: 실행 끝에 저장소×TAL마다 한 줄씩 나옵니다.
- 앞부분 필드: `rsync`, `notify`, `tal`, `repo_id`.
- 객체 수: 요약에 나오는 모든 카운터를 저장소×TAL 단위로.
- 저장소 단위 값(TAL 줄마다 반복됨): `new_files`, `del_files`, `extra_files`,
  `del_extra_files`, `sync_us`.
- `mft_min_left_s`: manifest 중 가장 작은 `left_s`. manifest가 없었으면 -1.

TAL 통계가 없는 저장소는 `tal=""`로 한 줄이 나옵니다.

---

## 6. 항상 성립하는 규칙

완전한 실행, 즉 `run_end`가 있는 실행에서는 다음이 항상 성립합니다. 아직 이
저장소에 없는 대조 스크립트로 확인했습니다.

- `cache`가 아닌 단계의 `repo_try`마다, 같은 `repo_id`의 `repo_end`가 정확히
  하나 뒤따릅니다.
- `rrdp_id` / `rsync_id` / `ta_id` = X인 `repo_try ... channel=new`는 `rrdp`,
  `rsync`, `http` 프로세스의 `(rsync, id=X)` 줄과 짝이 맞습니다.
- `rrdp_end`의 `result`는 그 채널을 만든 저장소의 `repo_end` `result`와 같습니다
  (`file_failed=1`인 경우는 예외).
- `rsync_queue`마다 `rsync_end`나 `rsync_cancel`이 정확히 하나 있고,
  `rsync_end`의 `result`는 `repo_end stage=rsync`의 `result`와 같습니다.
- 모든 `repo_stats` 줄을 더한 값(저장소 단위 필드는 `repo_id`마다 한 번만)은
  `run_end`와 같습니다. 예외가 하나 있습니다. `del_files`와 `del_extra_files`는
  **더 작을 수 있습니다**. 어느 저장소에도 속하지 않는 파일을 정리할 때 지우면
  전역 합계에만 더해지기 때문입니다.
- `obj_invalid` 줄을 `(rsync, notify, tal, type, kind)`로 센 값은 같은 키의
  `repo_stats` 카운터와 같습니다. `kind=deferred` 줄은 `certs_nonfunc`와
  `certs_deferred` 양쪽에 세어지므로, `certs_nonfunc` = `nonfunc` 줄 수 +
  `deferred` 줄 수입니다. rsync 기준 URI 하나에 notify가 여러 개인 저장소가
  있으니(예: amazonaws) 키에서 `notify`를 빼지 마세요.
- `repo_try`에 나온 서로 다른 `repo_id`의 수는 요약의 `Repositories:` 합계
  (`run_end`의 `repos`)와 같습니다.

---

## 7. 알려진 한계

- **외부 rsync는 안을 볼 수 없습니다.** 연결된 IP, 전송 크기, 파일별 정보가
  없습니다. 이를 얻으려면 rsync 인자를 바꾸거나(`--stats`) 바깥에서
  추적해야 합니다(9절).
- **DNS**는 `getaddrinfo()`가 돌려주는 것뿐입니다. 리졸버 질의, TTL, CNAME
  체인은 없습니다.
- **IPv6**: `run_start`의 `ipv6_route`를 확인하세요. 경로가 없으면 IPv6 주소는
  바로 `ENETUNREACH`로 실패하고 다음 주소로 넘어갑니다.
- **시간과 크기**: `wire_bytes`에는 헤더와 TLS가 빠져 있습니다. 합류한 저장소의
  `dur_us`는 0입니다.
- **id는 실행마다 다릅니다.** `id`나 `repo_id`를 실행끼리 비교하지 마세요.
- **백오프가 PP를 가립니다.** 5.3절을 보세요.
- 한도를 넘는 값은 잘려서 `...`로 끝나거나 `truncated=1`이 붙습니다.
- `ripe.tal` 기준 로그는 약 1MB이고, 대부분 `http_hdr`입니다.

---

## 8. 공유할 때

로그를 만든 사람이나 기계를 드러낼 수 있는 값은 넣지 않았습니다.
- 사용자 이름과 홈 디렉터리(`argv`에서 `~`로 표시).
- 호스트 이름.

`resolvers` 필드와 `ip` 필드는 로그를 만든 네트워크를 보여 줄 수 있습니다.
공유하기 전에 확인하세요.

일부 필드에는 서버가 보낸 값이 그대로 들어 있어서, 공유하기 전에 가려야 할 수
있습니다.
- `Set-Cookie`(예: Cloudflare `__cf_bm`, 로드밸런서 쿠키), `CF-Ray`,
  `X-Amz-Cf-Id`, `X-Request-Id`, `NEL` / `Report-To`가 들어 있는 `http_hdr` 줄.

복사본에서 가리고, 원본 로그는 그대로 두세요.

---

## 9. 외부 관측 (strace 래퍼)

rpki-client에게 외부 rsync는 안을 볼 수 없는 상자입니다(7절). `tools/trace/`는
rpki-client를 `strace(1)` 아래에서 실행하고, rsync 자식의 시스템 콜을 proc가
`trace`인 RPLOG 줄로 바꿉니다. DNS 질의와, 연결되거나 타임아웃 난 주소를 하나하나
보여 줍니다. rpki-client 자체는 바꾸지 않습니다.

### 사용법

```
tools/trace/rp-trace.sh <디렉터리> -- <rpki-client 인자>
tools/trace/strace2rplog.py [--merge] <디렉터리>
```

- `rp-trace.sh`는 `$RPKI_CLIENT`(기본값 `src/rpki-client`)를 `--` 뒤의 인자로
  `strace -f -ff -ttt -qq -s 256 --seccomp-bpf` 아래에서 실행합니다.
  rpki-client의 stdout과 stderr는 래퍼 없이 실행할 때와 같은 내용으로
  `<디렉터리>/rpki.out`, `<디렉터리>/rpki.log`에, 추적 결과는
  `<디렉터리>/st.<pid>`에, 래퍼 전체의 실행 시간은 `<디렉터리>/trace.time`에
  남습니다.
- 추적하는 시스템 콜: `execve`, `clone`, `clone3`, `fork`, `vfork`(프로세스 트리),
  `socket`(디스크립터 종류), `connect`, `getsockopt`(`SO_ERROR`, non-blocking
  connect의 결과), `sendto`, `sendmmsg`, `recvfrom`(DNS). `poll`은 추적하지
  않습니다. strace는 시그널을 항상 출력하므로 연결 타임아웃은 `SIGALRM`으로
  보입니다.
- `strace2rplog.py`는 `<디렉터리>/trace.log`를 쓰고, `--merge`를 주면
  `rpki.log`와 `trace.log`의 RPLOG 줄을 시각 순으로 합친 `<디렉터리>/merged.log`도
  씁니다. 요약을 출력하고, 같은 요약을 `trace.log`의 마지막 줄로도 남깁니다.

### rsync가 하는 일 (rsync 3.5.2, Linux, glibc)

1. `getaddrinfo()`: UDP 소켓으로 리졸버의 53번 포트에 `connect`하고, A와 AAAA
   질의를 `sendmmsg` 한 번으로 보낸 뒤 `recvfrom`으로 응답을 받습니다. 주소가
   둘 이상이면 glibc가 주소마다 UDP 소켓을 `connect`해 보고(패킷은 나가지 않음)
   순서를 정합니다. 이 정렬용 시도는 연결 시도가 아닙니다.
2. 주소마다 차례로: TCP 소켓, `alarm(contimeout)`, `O_NONBLOCK`, `EINPROGRESS`를
   돌려주는 `connect`, 100ms마다 `poll`, 그다음 `getsockopt(SO_ERROR)`. 0이면
   연결된 것이고, errno이면 거부 등이며 rsync는 다음 주소로 넘어갑니다.
   `connect` 자체가 돌려준 오류(예: `ENETUNREACH`)도 다음 주소로 넘어갑니다.
3. `SIGALRM`이 먼저 오면 rsync는 바로 35로 끝납니다. **남은 주소는 시도하지
   않습니다.**
4. DNS가 실패하면 TCP 소켓을 만들기 전에 10으로 끝납니다.

### 줄

모든 줄은 `rsync=`, `id=`, `uri=`로 시작합니다. `uri`는 rsync 명령의 첫
`rsync://` 인자입니다. `rsync`와 `id`는 `rpki.log`에서 `uri`가 같고 시각이 가장
가까운 `rsync_start` 줄에서 가져옵니다(없으면 `id`는 비고 `rsync`는 `uri`의
기준 URI). rsync가 fork한 자식도 같은 `uri`에 속합니다. 타임스탬프는 그 이벤트의
첫 시스템 콜의 strace 시각이고 1절의 형식을 따르며, 문자열 이스케이프도 1절과
같습니다.

| 이벤트 | 필드 | 설명 |
|---|---|---|
| `rsync_connect` | `ip`, `port`, `family`(4 또는 6), `result`, `dur_us`, `attempt`, `candidates`, `untried` | TCP 주소마다 한 줄, 시도한 순서대로. `result`: `ok`, `refused`, `unreachable`, `timeout`(`SIGALRM`), `aborted`(parent의 `SIGTERM`이 먼저 옴), `unknown`, 또는 다른 errno 이름. `dur_us`: `connect`부터 결과까지. `candidates`: 정렬용 시도로 본 주소 수(정렬이 없으면 1). `untried`: 마지막 줄이 성공하지 못했고 남은 주소가 있을 때 그 수 |
| `rsync_dns` | `resolver`, `qname`, `qtype`, `rcode`, `answers`, `dur_us` | 53번 포트로 보낸 질의마다 한 줄. `rcode`: `noerror`, `nxdomain`, `servfail`, ..., 응답을 못 보면 `noreply`. `answers`: 응답의 answer 개수(CNAME도 셈). `dur_us`: 질의부터 응답까지 |
| `trace_summary` | `rsync_procs`, `rsync_connect`, `rsync_dns`, `unparsed`, `no_rsync_start`, `rsync_no_uri`, `dns_tcp`, `dns_unreadable`, `other_lines` | 마지막 줄. `unparsed`: rsync 프로세스의 줄 중 해석하지 못한 것(앞의 몇 개는 출력됨). `rsync_no_uri`: `rsync://` 인자가 없는 rsync 실행(예: `run_start`의 `rsync --version`). `other_lines`: rpki-client 프로세스의 추적 줄로, 보지 않음 |

예(IPv6 주소를 남긴 채 타임아웃):

```
RPLOG ... trace: rsync_dns rsync="rsync://rpki.example.net/repo" id=12 uri="rsync://rpki.example.net/repo" resolver=10.0.0.1 qname="rpki.example.net." qtype=A rcode=noerror answers=1 dur_us=52521
RPLOG ... trace: rsync_connect rsync="rsync://rpki.example.net/repo" id=12 uri="rsync://rpki.example.net/repo" ip=192.0.2.46 port=873 family=4 result=timeout dur_us=15000364 attempt=1 candidates=2 untried=1
```

### 알려진 한계

- **Linux 전용**이고, `--seccomp-bpf`를 지원하는 `strace`(5.3 이상)가 필요합니다.
- **부하.** 추적하는 시스템 콜이 적어도 strace는 rsync 자식을 느리게 합니다.
  추적기를 붙이기만 해도(`-e trace=none`) 파일 10,000개의 로컬 rsync가
  0.2~1.5초에서 10초로 늘었고, 파일 28,700개의 네트워크 rsync는 시스템 시간이
  1.6초에서 11~12초로 늘었습니다. 실행 전체로는 네트워크가 지배적이어서
  `ripe.tal`이 strace로 105초, strace 없이 122초였고 CPU 시간은 비슷했습니다.
  rsync가 느려지면 타임아웃 나는 곳이 달라질 수 있으니 실행끼리 비교할 때
  주의하세요.
- **정렬용 시도**는 `getaddrinfo()`가 주소를 둘 이상 돌려줄 때만 있습니다. 그렇지
  않으면 `candidates`는 1입니다. glibc가 걸러 낸 주소(예: `AI_ADDRCONFIG`에서
  경로 없는 IPv6)는 보이지 않습니다.
- TCP DNS(`dns_tcp`), 로컬 소켓을 쓰는 `nscd`나 `systemd-resolved`, 256바이트보다
  긴 응답은 해석하지 않습니다.
- `id`는 `uri`와 시각으로 맞춥니다. 같은 `uri`의 rsync가 거의 동시에 두 번 돌면
  뒤바뀔 수 있습니다.
- 다른 rsync(openrsync)나 libc는 다른 시스템 콜을 쓸 수 있습니다.
- **공유**: `trace.log`와 `merged.log`에는 사용자 이름이나 홈 경로가 없지만,
  `resolver`와 `ip`는 네트워크를 보여 줍니다(8절). 원본 `st.<pid>` 파일에는 전체
  경로가 들어 있으니 공유하지 마세요.
