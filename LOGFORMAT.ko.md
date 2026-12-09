# RPLOG 형식

[English](LOGFORMAT.md) | 한국어

이 rpki-client 9.9 포크는 **RPLOG** 줄을 남깁니다. RPLOG는 RP(relying party)가
PP(publication point)에서 데이터를 가져오는 과정을 기록합니다.

- DNS/HTTP/rsync 요청과 그 결과
- RRDP로 가져올지, rsync로 넘어갈지, 캐시를 쓸지에 대한 판단
- 무효 객체와 만료가 임박한 객체
- 단계별 소요 시간과 트래픽

RPLOG 줄은 `-v` 설정과 관계없이 항상 출력됩니다. 원래 rpki-client 출력(stderr의
경고, stdout의 요약)은 바뀌지 않습니다.

이 문서는 코드를 보지 않고 RP의 동작만으로 로그를 읽을 수 있게 쓰려고 했습니다.
코드 위치는 맨 끝의 부록에 모았습니다.

---

## 1. 배경: RP가 PP를 동기화하는 방식

로그의 필드는 대부분 아래 흐름의 한 지점을 가리킵니다.

### 1.1 저장소 등록

1. RP는 TAL을 읽고 TA 인증서를 가져옵니다.
2. 인증서를 검증하면서 CA 인증서를 만날 때마다, 그 인증서의 SIA에서 두 주소를
   읽습니다.
   - **rsync 주소**(caRepository): 그 CA가 객체를 게시하는 곳. 필수입니다.
   - **notify 주소**(rpkiNotify): 같은 곳의 RRDP notification URI. 선택입니다.
3. rsync 주소는 `rsync://호스트/모듈` 형태의 **기준 URI**로 줄여서 씁니다.
4. RP는 **(rsync 기준 URI, notify URI) 쌍**을 동기화할 **저장소** 하나로
   등록합니다. 처음 보는 쌍이면 새 저장소로 등록하고, 이미 등록된 쌍이면 그
   저장소를 그대로 씁니다.

그래서 같은 PP에 게시하는 CA가 수천 개여도 저장소는 하나입니다. 반대로 rsync
주소가 같아도 notify 주소가 다르거나 한쪽에만 notify가 있으면 다른 저장소가
됩니다. TA 인증서는 CA의 SIA가 아니라 TAL을 보고 가져오므로, TAL마다 따로
등록됩니다.

### 1.2 단계: RRDP → rsync → 캐시

저장소마다 아래 순서로 시도합니다.

1. **RRDP**: notify 주소가 있고 RRDP가 켜져 있으면(`-R`가 아니면) HTTPS로
   가져옵니다.
2. **rsync**: notify 주소가 없거나 RRDP가 실패하면 rsync로 가져옵니다.
3. **캐시**: 그것도 실패하면, 또는 가져오지 않기로 했으면, 이전에 검증해 둔
   캐시를 씁니다.

TA는 TAL에 적힌 URI(https 또는 rsync)를 차례로 시도합니다.

### 1.3 가져오기 공유와 합류

실제로 데이터를 받아 오는 일, 즉 **가져오기**는 저장소 단위가 아니라 주소 단위로
한 번만 합니다.

- RRDP 가져오기는 **notify 주소마다** 하나입니다. notify 주소가 같은 저장소들은
  하나의 RRDP 가져오기를 함께 씁니다. 예를 들어 APNIC은 rsync 주소가 다른 두
  저장소(`repository`, `member_repository`)를 notification 하나로 제공합니다.
- rsync 가져오기는 **rsync 기준 URI마다** 하나입니다.
- TA 가져오기는 TAL마다 하나입니다.

한 실행에서 같은 가져오기는 최대 한 번만 합니다. 어떤 저장소가 단계를 시작할 때
같은 가져오기가 이미 시작됐다면, 새로 받지 않고 그 가져오기에 **합류**해서
결과를 함께 받습니다. RRDP 가져오기는 notification에 담긴 내용을 통째로 받으므로,
합류한 저장소들의 데이터도 함께 들어옵니다.

### 1.4 비기능 CA와 백오프

rpki-client 9.9에는 고장 난 PP를 덜 자주 가져오는 장치가 있습니다.

1. 실행이 끝날 때, 유효한 manifest를 하나도 내놓지 못한 CA를 **비기능 CA**로
   보고, 캐시 디렉터리의 `.nca_history` 파일에 기록합니다. 이 파일은 다음
   실행으로 이어집니다.
2. 다음 실행에서 RP가 그 CA 인증서를 다시 만나면, 저장소를 등록하기(1.1절) 전에
   이 이력을 먼저 봅니다. 아직 다시 시도할 차례가 아니면 **그 CA는 여기서
   건너뜁니다.** 저장소를 등록하지도 가져오지도 않고, 이번 실행에서는 그 CA의
   manifest와 그 아래 객체도 처리하지 않습니다. 어차피 유효한 manifest가 없던
   CA라서 잃는 VRP는 없고, 실행 끝에 `deferred`로 셉니다.
3. 차례가 되어 다시 시도했는데 유효한 manifest가 생기면 이력에서 지웁니다.

그래서 같은 명령으로 실행해도 **이전 실행들의 결과에 따라** 가져오는 PP가
달라집니다. 고장 난 PP는 몇 시간에서 하루 동안 `repo_try`에 아예 나오지 않을 수
있고, 그 대신 `nca` 줄이 남습니다. 이력이 이번 실행에 영향을 주었는지는
`nca action=defer`/`retry`/`recovered` 줄로 알 수 있습니다. 모든 PP를 가져오는
실행이 필요하면 캐시 복사본에서 `.nca_history`를 지우고 실행하세요. 재시도
일정과 `nca` 줄은 6.3절에 있습니다.

### 1.5 rpki-client의 프로세스

rpki-client는 일을 여러 프로세스에 나눠 맡깁니다. RPLOG 줄은 쓴 프로세스의
이름을 앞에 붙입니다.

| 프로세스 | 하는 일 |
|---|---|
| `parent` | 전체 진행. 무엇을 가져올지 정하고, 단계를 넘기고, 결과와 통계를 모음 |
| `http` | 모든 HTTPS 요청(RRDP 파일, https TA) |
| `rrdp` | RRDP 파일을 해석하고, snapshot과 delta 중 무엇을 받을지 정함 |
| `rsync` | 외부 rsync 프로그램을 실행 |
| `parser` | 객체 검증. 실패한 객체와 대체된 manifest를 기록(`obj_fail`, `mft_stale`). 통계와 PP 정보는 `parent`가 기록 |

---

## 2. 실행과 줄 형식

### 빠른 시작

저장소 최상위 디렉터리에서:
```
./configure && make                       # src/rpki-client 빌드
mkdir -p ~/rpki/cache ~/rpki/out
tools/rp-run.sh ~/rpki/logs/run1 -- -v -t ripe.tal -d ~/rpki/cache ~/rpki/out
```
결과는 `~/rpki/logs/run1/run.log` 하나입니다. 로그 디렉터리는 실행마다 새로
정하세요. 같은 캐시(`-d`)를 계속 쓰면 백오프 이력도 이어지므로(1.4절), 앞선 실행의
영향을 받지 않는 실행이 필요하면 캐시 복사본에서 `.nca_history`를 지우고 돌리세요.

### 실행: `tools/rp-run.sh`

rpki-client는 이 스크립트로 실행합니다.
```
tools/rp-run.sh [--strace] <디렉터리> -- <rpki-client 인자>
```
- `$RPKI_CLIENT`(기본값 `src/rpki-client`)를 `--` 뒤의 인자로 실행합니다.
- 결과는 `<디렉터리>/run.log` 하나입니다.
  - 앞부분은 rpki-client의 stderr 전체입니다. RPLOG 줄과 원래 rpki-client 경고가
    출력된 순서대로 들어 있습니다.
  - 맨 뒤에는 rpki-client의 stdout(요약)이 붙습니다. `run_end` 바로 다음의
    `Processing time …`부터입니다. rpki-client가 끝난 뒤에 붙이므로 stderr 줄과
    섞이지 않습니다.
- `run.log`에서 RPLOG가 아닌 줄(원래 경고와 요약)에는 맨 앞에 시각이 붙습니다. 형식은
  RPLOG와 같은 UTC 마이크로초 시각이고, 그 뒤에 원래 줄이 그대로 옵니다. 이 시각은
  스크립트가 그 줄을 받은 시각이라, 실제 출력 시각보다 보통 수십 µs 늦습니다.
  ```
  2026-12-09T03:42:19.700123Z rpki-client: …/abc.roa: …
  ```
- 종료 코드는 rpki-client의 종료 코드입니다. 걸린 시간은 스크립트가 stderr에 한
  줄(`rp-run: rc=… elapsed_s=…`)로 알려 줍니다.
- 디렉터리에 이미 `run.log`나 `st.*`가 있으면 덮어쓰지 않고
  멈춥니다. 실행마다 새 디렉터리를 쓰세요.
- `python3`가 없으면 시각을 붙이지 않고 stderr와 stdout을 그대로 `run.log`에 씁니다.
- 중간에 끊으면(Ctrl-C 등) 요약은 `run.log`에 붙지 않습니다.
- `run.log`의 첫 줄은 스크립트가 남기는 실행 정보입니다. rpki-client가 아니라
  스크립트가 쓰는 줄이라 프로세스 이름이 `rp-run`입니다.
  ```
  <시각> RPLOG rp-run: run_info commit="…" argv="…" rsync_prog="…" rsync_version="…"
  ```
  | 필드 | 의미 |
  |---|---|
  | `commit` | 스크립트가 있는 소스 트리의 git 커밋(`git describe --always --dirty`). git이 아니면 `unknown`. 실행 파일을 그 트리에서 빌드했다고 가정한 값입니다 |
  | `argv` | `--` 뒤의 rpki-client 인자. 홈 디렉터리는 `~`로 바뀝니다(sudo로 실행했을 때 원래 사용자의 홈도 포함) |
  | `rsync_prog` | rpki-client가 쓸 rsync 프로그램(`-e`로 준 것, 없으면 `rsync`). 홈 디렉터리는 `~`로 |
  | `rsync_version` | 그 프로그램의 `--version` 출력 첫 줄. 실패하면 `unknown` |

  `python3`가 없으면 이 줄은 남기지 않습니다.
- `--strace`는 10절의 선택 기능입니다.

### 줄 형식

```
<UTC 시각> RPLOG <프로세스>: <이벤트> 이름=값 이름="값" ...
2026-12-05T03:10:01.046437Z RPLOG rsync: rsync_stderr rsync="rsync://krill.ca-bc-01.ssmidge.xyz/repo" id=117 uri="rsync://krill.ca-bc-01.ssmidge.xyz/repo" line="rsync error: ..."
```

- **시각**: 벽시계 시각입니다. UTC, 마이크로초 단위의 ISO 8601이고 끝에 `Z`가
  붙습니다.
- **필드**는 `이름=값` 형식입니다. 공백이 들어갈 수 있거나 바깥에서 온 값(URI,
  오류 문구, 헤더 줄, 파일 경로)은 큰따옴표로 감쌉니다.
  - 따옴표 안에서 `"`, 줄바꿈, 탭 같은 문자는 C 문자열처럼 `\"`, `\n`, `\t` 등으로
    씁니다. 출력할 수 없는 바이트는 `vis(3)` 표기(`\^C`, `\M-x`, 8진수 `\034` 등)로
    씁니다.
  - 그래서 따옴표 값 안에는 따옴표나 줄바꿈이 그대로 나오지 않습니다. 정규식
    `"([^"\\]|\\.)*"`로 값을 찾을 수 있습니다.
  - 너무 긴 값은 잘리고 `...`로 끝납니다. URI는 512바이트에서 자릅니다.
- **빈 값**은 `이름=` 또는 `이름=""`로 씁니다.
- `truncated=1`, `aborted=1`, `file_failed=1` 같은 **표시용 필드**는 해당할 때만
  나옵니다.
- 한 줄은 4096바이트보다 짧고 한 번에 출력됩니다. 그래서 여러 프로세스의 줄이
  한 줄 안에서 섞이지 않습니다. 원래
  rpki-client 경고도 한 줄씩 한 번에 출력되도록 했습니다.

### 로그 읽기

`run.log`의 모든 줄은 시각으로 시작하고, RPLOG 줄은 두 번째 칸이 `RPLOG`입니다.
RPLOG만 보려면 `awk '$2 == "RPLOG"' run.log`로 골라내면 됩니다. 원래 경고에는 RPLOG에 없는 세부 내용(예:
구문 오류의 구체적인 위치)이 있으니, 필요하면 같은 파일 경로로 찾아보세요.

여러 프로세스의 줄은 원인과 결과 순서가 아니라 출력된 순서로 나옵니다. 한
가져오기에 속한 줄들을 순서대로 보려면, 시각과 3절의 식별자를 함께 쓰세요.

파일 안의 순서가 실제로 쓰인 순서입니다. 시각은 대체로 오름차순이지만, 가까운
줄끼리는 수십 µs쯤 뒤바뀔 수 있습니다. 원래 경고의 시각은 스크립트가 받은 시각이고,
RPLOG 줄은 시각을 잡은 뒤에 쓰기 때문입니다. 그래서 파일을 시각으로 `sort`하지
마세요. 경고와 그 바로 뒤의 `obj_fail`처럼 붙어 있는 줄의 순서가 바뀔 수 있습니다.

---

## 3. 식별자

| 필드 | 무엇을 가리키나 | 유효 범위 |
|---|---|---|
| `rsync` | **PP의 이름.** 저장소의 rsync 기준 URI(`rsync://호스트/모듈`)입니다. TA라면 TAL에 적힌 rsync URI의 기준 URI이고, TAL에 rsync URI가 없으면 빈 값입니다. PP에 관한 모든 줄에 있습니다. | 실행이 달라도 같음 |
| `notify` | CA 인증서 SIA의 RRDP notification URI입니다. 인증서에 적힌 그대로입니다. | 실행이 달라도 같음 |
| `repo_id` | **저장소 번호.** RP가 등록한 저장소, 즉 (rsync 기준 URI, notify URI) 쌍마다 하나씩 붙습니다(1.1절). `parent` 줄에 나옵니다. | **한 실행 안에서만** |
| `id` | **가져오기 번호.** 실제로 데이터를 받아 오는 작업(1.3절)의 번호입니다. `rrdp`, `rsync`, `http` 줄에 나옵니다. `http` 줄에서는 그 요청을 보낸 RRDP 가져오기나 TA 가져오기의 번호라서, 한 RRDP 가져오기의 notification, snapshot, delta 요청이 모두 같은 `id`를 씁니다. | **한 실행 안에서만** |
| `rrdp_id`, `rsync_id`, `ta_id` | `repo_try`에서, 이 저장소의 데이터를 받아 오는 가져오기의 `id`입니다. | 한 실행 안에서만 |
| `tal` | TAL 이름(`ripe`, `apnic` 등)입니다. | 실행이 달라도 같음 |
| `file` | 캐시 디렉터리 기준 객체 경로입니다. | 실행이 달라도 같음 |

### `repo_id`와 `id`의 관계

번호는 모두 하나의 카운터에서 나오므로 값이 겹치지 않습니다. 대개는 저장소 하나에
가져오기 하나지만, 다음 경우에는 다릅니다.

- 저장소 여러 개가 가져오기 하나를 함께 씁니다(1.3절의 APNIC: `repo_id` 둘,
  RRDP `id` 하나).
- 한 저장소가 RRDP 가져오기에서 rsync 가져오기로 넘어가면, 같은 `repo_id`에
  `id`가 둘 생깁니다.
- rsync 주소 하나에 notify 주소가 여러 개면 `rsync` 값 하나에 `repo_id`가 여러
  개입니다(예: amazonaws는 notify 3개, `repo_id` 3개).

`parent` 줄과 `http`/`rrdp`/`rsync` 줄을 이으려면 `repo_try`의
`(rsync, rrdp_id|rsync_id|ta_id)`와 다른 줄의 `(rsync, id)`를 맞추세요.

여러 실행에 걸쳐 같은 PP를 보려면 `rsync`(필요하면 `notify`도)를 쓰세요. 번호는
실행마다 새로 매겨집니다.

---

## 4. 시간과 크기

- 이름이 `_us`로 끝나는 소요 시간은 마이크로초입니다. 시스템 시각이 바뀌어도
  영향을 받지 않는 시계로 잽니다.
- `at=`, `since=`, `last_attempt=`, `this_update=`는 초 단위 UTC ISO 8601입니다.
- `bytes`는 압축을 푼 뒤의 HTTP 본문 크기, 즉 디스크에 쓴 크기입니다.
- `wire_bytes`는 네트워크에서 읽은 본문 크기입니다. 압축을 풀기 전이고, 헤더,
  chunked 전송의 구분 바이트, TLS 오버헤드는 빠집니다.

---

## 5. 대표적인 흐름

RRDP로 가져왔는데 바뀐 게 없는 경우(HTTP 304):
```
parent: repo_try    rsync=R repo_id=12 stage=rrdp notify=N rrdp_id=13 channel=new
rrdp:   rrdp_start  rsync=R id=13 notify=N local_session="..." local_serial=...
http:   dns_start / dns_ok / conn_ok / tls_ok        (기존 연결을 다시 쓰면 없음)
http:   http_req    rsync=R id=13 uri=N ip=... reused=0|1
http:   http_hdr    ... (응답 헤더 한 줄마다 하나)
http:   http_done   rsync=R id=13 uri=N status=304 ...
rrdp:   rrdp_decide rsync=R id=13 notify=N decision=notification_not_modified reason=http_304
rrdp:   rrdp_end    rsync=R id=13 notify=N result=ok serial=... method=notification_not_modified
parent: repo_end    rsync=R repo_id=12 stage=rrdp result=ok dur_us=...
```

RRDP(HTTPS)로 연결하지 못해서 rsync를 시도하고, 그것도 실패해 캐시를 쓰는 경우:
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
HTTP 쪽은 실패한 단계에 따라 모양이 다릅니다. DNS가 실패하면 `dns_fail` 다음
`http_fail stage=dns`, TLS가 실패하면 `tls_fail` 다음 `http_fail stage=tls`, 서버가
오류 상태 코드를 주면 `http_hdr`와 `http_fail stage=status`가 나옵니다. 어느 경우든
RRDP 쪽은 `rrdp_end result=fail ... err="http failed"`로 끝납니다. notification은
받았는데 snapshot이나 delta에서 실패했다면 `method`가 그 작업 이름입니다.

---

## 6. 이벤트

### 6.1 실행 (parent)

**`run_start`**: 실행이 시작될 때 한 번 나옵니다. rpki-client만 아는 실행
설정을 기록합니다. 커밋, 실행 인자, rsync 버전은 `rp-run.sh`의 `run_info` 줄(2절)에
있습니다.

| 필드 | 의미 |
|---|---|
| `version` | rpki-client 버전 |
| `timeout`, `repo_timeout`, `deadline_s` | 실행 전체 제한 시간(`-s`), 저장소 하나의 제한 시간, 동기화 마감까지 남은 초(0이면 마감 없음) |

**`run_end`**: stdout 요약을 출력하기 직전에 한 번 나옵니다. 필드는 다음과
같습니다.
- `elapsed_us`: `run_start`부터 걸린 시간.
- `rc`: rpki-client의 종료 코드.
- `nofetch_reason`: 실행 중에 가져오기를 멈췄다면 그 이유. `none`, `repo_limit`,
  `deadline` 중 하나(6.2절).
- `repos`: 이번 실행에서 등록된 저장소 수.
- `vrps_uniqs`: 중복을 뺀 최종 VRP 수.

제한 시간을 넘겨 강제 종료("excessive runtime")된 실행에는 `run_end`가 없습니다.

### 6.2 저장소의 단계 (parent)

**`repo_try`**: 저장소가 한 단계(1.2절)를 시작합니다. 공통 필드는 `rsync`,
`repo_id`, `stage`입니다.

| `stage` | 추가 필드 | 언제 |
|---|---|---|
| `ta` | `ta_id`, `channel=new` | TA 인증서를 가져올 때 |
| `rrdp` | `notify`, `rrdp_id`, `channel` | notify 주소가 있을 때 |
| `rsync` | `rsync_id`, `channel` | notify 주소가 없거나, RRDP가 실패한 뒤 |
| `cache` | `reason` | 가져오지 않고 캐시를 쓸 때 |

`channel`은 이 저장소가 가져오기(1.3절)와 어떤 관계인지를 나타냅니다.
- `new`: 이 저장소가 가져오기를 새로 시작했습니다. 네트워크 요청은 이때만
  생깁니다.
- `loading`: 다른 저장소가 시작한, 아직 진행 중인 가져오기에 합류했습니다.
- `done` / `failed`: 이미 성공 / 실패로 끝난 가져오기에 합류했습니다. 결과를 바로
  받습니다.

`stage=cache`의 `reason`은 다음과 같습니다.
- `noop`: `-n`(오프라인 모드)으로 실행해서 네트워크에 접속하지 않음.
- `repo_limit`: 한 TAL 아래 저장소가 너무 많아(1000개) 그 뒤로는 가져오지 않음.
- `deadline`: 실행 전체의 동기화 마감이 지남.
  이 두 값은 가져오기를 멈춘 상태에서 RRDP가 실패해 rsync로 넘어가지 않을 때도
  쓰입니다.
- `file_failed`: RRDP 파일을 디스크에 쓰지 못함. 우리 쪽 디스크 문제(공간, 권한
  등)이며, rpki-client는 rsync로 넘어간다고 경고하지만 넘어가지 않음.
- `failed`: 시도한 단계(rsync, TA, 또는 바로 실패한 새 가져오기)가 실패했거나,
  이미 실패로 끝난 가져오기에 합류함.

**`repo_end`**: 단계가 끝났습니다.
- `result=ok|fail`: 이 저장소가 받은 결과. 합류한 저장소는 그 가져오기의 결과를
  받습니다.
- `dur_us`: 단계에 걸린 시간. 이미 끝난 가져오기에 합류했으면 0입니다.
- `file_failed=1`: RRDP 가져오기는 끝났지만 받은 파일을 디스크에 쓰지 못한
  경우입니다. 이때 rpki-client 9.9는 "rsync로 넘어간다"고 경고하지만 실제로는
  넘어가지 않고, 저장소는 캐시로 처리됩니다.

### 6.3 비기능 CA 백오프 (parent)

**비기능 CA**는 유효한 manifest를 하나도 내놓지 못한 CA입니다. 대개 그 CA의 PP가
고장 났다는 뜻입니다. rpki-client 9.9는 이런 CA를 매번 가져오지 않고, 시간
간격을 두고 다시 시도합니다(백오프). 이력은 캐시 디렉터리의 `.nca_history`
파일에 남습니다.

**`nca`**: 필드는 `rsync`, `notify`, `ca`(CA 인증서 경로), `action`입니다.
`first`, `defer`, `retry`, `recovered`에는 `since`(비기능이 된 시각),
`attempts`(시도 횟수), `last_attempt`(마지막 시도 시각)도 붙습니다. `first`는
`since`가 이번 실행 시각이고 `attempts=1`입니다. `-N`을 쓰면 `forced=1`이
붙습니다.

| `action` | 의미 |
|---|---|
| `skiplist` / `not_shortlisted` | 백오프와 무관합니다. `-S`(제외할 호스트 목록) / `-H`(이 호스트만 가져오기) 옵션 때문에 그 CA를 건너뜀. 이 PP도 `repo_try`가 없습니다 |
| `defer` | 백오프 중이라 이번에는 가져오지 않음. **그래서 이 PP는 `repo_try`가 아예 없습니다** |
| `retry` | 백오프 중이지만 이번 실행에서 다시 시도함 |
| `recovered` | 백오프 중이었다가 이번 실행에서 다시 시도했는데, 유효한 manifest가 생김. 이력에서 지워짐. 항상 같은 실행의 retry 뒤에 나옴 |
| `first` | 이번 실행에서 처음 비기능이 됨(실행 끝에 기록) |

다시 시도할지는 CA마다 다음과 같이 정합니다.
- 실패가 3번 쌓일 때까지는, rpki-client를 실행할 때마다 다시 가져옵니다. 한 실행
  안에서 여러 번 접속하는 것이 아니라 실행마다 한 번씩이고, `attempts`가 그 횟수입니다.
- 비기능이 된 지 24시간 안에는, 마지막 시도 후 90분이 지났으면 다시 시도합니다.
- 그 뒤로는 실행마다 50% 확률로 미루고, 미루지 않더라도 마지막 시도 후 하루가
  넘었을 때만 다시 시도합니다.

그리고 어떤 CA가 다시 시도할 차례가 되면, rsync 기준 URI가 같거나 (RRDP가 켜져
있을 때) notify 주소가 같은 다른 비기능 CA도 모두 같은 실행에서 함께 다시
시도합니다.

결과적으로 비기능 CA가 하나뿐인 PP는 첫날 이후 대략 하루에 한 번, 무작위로 고른
실행에서 다시 시도됩니다. 비기능 CA가 여럿인 PP는 그중 하나만 차례가 되어도
함께 시도되므로 더 자주 시도되고, 하루 조건을 채우지 않은 CA에도
`nca action=retry`가 찍힐 수 있습니다.

`recovered` 줄의 시각과 `since`의 차이는 그 CA가 비기능이었던 기간입니다. 다만
백오프 때문에 RP가 매번 확인하지는 않으므로, 실제로 고쳐진 시각보다 늦게 알아챈
값입니다. 고장 기간의 상한으로 읽으세요.

그래서 고장 난 PP가 몇 시간에서 하루 동안 `repo_try`에서 사라질 수 있습니다.
그럴 때는 그 PP의 `nca action=defer` 줄을 보세요. 참고로 9.9의 `-N`(모든 비기능
CA를 다시 시도)에는 버그가 있어서 실제로는 재시도를 강제하지 못합니다.

### 6.4 HTTP (http)

모든 줄은 `rsync=`, `id=`(그 요청을 보낸 가져오기의 번호), `uri=`(요청한 URI)로
시작합니다.

| 이벤트 | 필드 | 설명 |
|---|---|---|
| `dns_start` | `host`, `port` | 호스트 이름 조회 시작. 조회하는 동안 http 프로세스 전체가 멈춥니다 |
| `dns_ok` | `host`, `port`, `addrs`(리졸버가 준 순서, 쉼표로 구분), `truncated=1`, `dur_us` | 조회 성공 |
| `dns_fail` | `err_code`, `err`, `dur_us` | 조회 실패 |
| `conn_ok` / `conn_fail` | `ip`, `dur_us`, `err` | 주소마다 TCP 연결 결과 하나. 실패하면 다음 주소로 넘어갑니다 |
| `tls_ok` / `tls_fail` | `ip`, `dur_us`, `err` | TLS 연결 결과. TLS가 실패하면 다음 주소로 **넘어가지 않습니다** |
| `http_req` | `ip`, `reused=0\|1` | 요청을 보냄. `reused=1`은 이전 요청에 쓰던 연결을 다시 쓴 것이라, 앞에 DNS, 연결, TLS 줄이 없습니다 |
| `http_hdr` | `line`, `truncated=1` | 응답의 상태 줄과 헤더 줄마다 하나. 3xx, 304를 포함한 모든 응답. 2048바이트에서 자릅니다 |
| `http_done` | `status`, `bytes`, `wire_bytes`, `total_us`, `xfer_us`, `location`(3xx만) | 응답을 다 받음. `total_us`는 요청이 대기열을 떠난 때부터, `xfer_us`는 `http_req`부터 잽니다 |
| `http_fail` | `stage`, `tried`, `err`, `total_us`, `xfer_us` | 요청 실패. 아래 참고 |

`http_fail`의 `stage`는 어느 단계에서 실패했는지입니다: `dns`, `connect`, `tls`,
`timeout`, `read`, `write`, `parse`(응답 해석), `status`(예상하지 않은 상태 코드),
`redirect`, `inflate`(압축 해제), `size`(크기 초과), `output`(파일 쓰기), `proxy`,
`uri`, `unknown`.
- `connect`와 `tls`에는 `err`가 없습니다. 원인은 같은 요청의 `conn_fail` /
  `tls_fail` 줄에 주소별로 있습니다. `connect`에는 시도한 주소 수 `tried`가
  붙습니다.
- 요청을 보내기 전에 실패했으면 `xfer_us`가 없습니다.
- `unknown`은 로그가 구분하지 못한 실패라는 뜻입니다. 나오면 알려 주세요.

리다이렉트는 같은 origin(스킴, 호스트, 포트) 안에서만 따라가고, 최대 11번까지
따라갑니다. 단계마다 `http_hdr` 줄과 `location`이 붙은 `http_done`이 나오고,
다음 요청도 같은 `id`를 씁니다.

### 6.5 RRDP (rrdp)

모든 줄은 `rsync=`(이 RRDP 가져오기를 시작한 저장소의 PP), `id=`, `notify=`로
시작합니다.

| 이벤트 | 필드 | 설명 |
|---|---|---|
| `rrdp_start` | `local_session`, `local_serial` | 가져오기를 시작함. 캐시에 있던 이 저장소의 RRDP 상태. 처음 받는 저장소면 `local_session=""` `local_serial=0` |
| `rrdp_notif` | `session`, `serial`, `deltas`, `delta_min`, `delta_max` | 받은 notification의 내용 |
| `rrdp_decide` | `decision`, `reason`, delta라면 `from`, `to`, `count`, `serial_decreased=1` | 무엇을 받을지 정함. serial이 뒤로 갔으면 `serial_decreased=1` |
| `rrdp_fallback` | `failed_serial`, `err` | 이번 가져오기 안에서 delta가 실패해서, 대신 snapshot을 받기로 함 |
| `rrdp_end` | `result=ok\|fail`, `serial`, `method`, `err`, `aborted=1` | 가져오기가 끝남. `method`는 마지막으로 한 일(`notification_not_modified`, `snapshot`, `delta` 등). parent가 중간에 취소했으면 `aborted=1` |

`decision` 값:
- `up_to_date`: notification을 받았지만 바뀐 게 없음.
- `notification_not_modified`: 서버가 HTTP 304로 답해서 notification을 받지 않음.
- `snapshot`: 전체를 새로 받음.
- `delta`: 바뀐 부분만 받음.

`reason` 값:
- `snapshot`으로 이어지는 것: `new_session`(세션이 바뀜), `zero_serial`,
  `delta_check_failed`(캐시와 서버가 어긋났음을 감지, RFC 9697), `too_many_deltas`,
  `no_deltas`, `first_delta_gap`(필요한 delta가 notification에 없음).
- `up_to_date`나 `delta`로 이어지는 것: `same_serial`, `ahead_within_2`, `delta_ok`.
- `notification_not_modified`로 이어지는 것: `http_304`.

`rrdp_fallback`은 rsync로 넘어가는 것이 아닙니다. 같은 RRDP 가져오기 안에서
delta 대신 snapshot을 받는 것입니다. rsync로 넘어가는 것은 parent의
`repo_try stage=rsync`로 나타납니다.

### 6.6 rsync (rsync)

모든 줄은 `rsync=`, `id=`, `uri=`(rsync에 넘긴 주소)로 시작합니다. 저장소를
가져올 때는 `uri`와 `rsync`가 같습니다. TA를 rsync로 가져올 때만 `uri`가 TA
인증서 파일이고, `rsync`는 그 기준 URI입니다.

rpki-client는 외부 rsync 프로그램을 원래 인자 그대로 실행합니다(연결 제한 15초,
무응답 제한 30초).

| 이벤트 | 필드 | 설명 |
|---|---|---|
| `rsync_queue` | `compare=0\|1` | 요청을 받음. `compare=1`은 검증된 캐시와 비교해서 바뀐 파일만 받으라는 요청. 저장소는 항상 1, TA는 0 |
| `rsync_start` | `wait_us` | rsync를 실행함. 동시에 최대 16개까지 실행하고, 그 한도에 걸려 기다렸을 때만 `wait_us`가 0보다 큽니다 |
| `rsync_stderr` | `line` | rsync가 오류 출력에 쓴 줄마다 하나. 같은 줄은 예전처럼 stderr에도 그대로 나갑니다 |
| `rsync_end` | `result`, `exit` 또는 `signal`, `aborted=1`, `dur_us` | rsync가 끝남. `aborted=1`은 parent가 중단시킨 경우(저장소 제한 시간이나 마감). 이때 rsync는 20으로 끝납니다 |
| `rsync_cancel` | `wait_us` | 실행하기 전에 취소됨. rsync를 실행하지 않았습니다 |

`rsync_queue`마다 `rsync_end`나 `rsync_cancel`이 정확히 하나 있습니다. 한
rsync의 `rsync_stderr` 줄은 모두 그 rsync의 `rsync_end`보다 먼저 나옵니다.

자주 나오는 `exit` 값:
- 5: 서버와 프로토콜을 시작하지 못함(예: 없는 모듈).
- 10: 소켓 I/O 오류(예: 연결 거부, DNS 실패).
- 23 / 24: 일부 파일만 받음.
- 30: 전송 중 무응답.
- 35: 연결 제한 시간 초과.

`exit=35`일 때 rsync는 처음으로 응답이 없던 주소에서 포기하고, 남은 주소는
시도하지 않습니다. 그 주소도 출력하지 않습니다.

### 6.7 객체 (parent, parser)

**`obj_invalid`**: 검증에서 걸린 객체마다 한 줄입니다. 필드는 `rsync`, `notify`,
`tal`, `type`(`cer`, `mft`, `crl`, `roa`, `aspa`, `spl`, `tak` 등), `kind`,
`file`입니다.

| `kind` | 의미 |
|---|---|
| `fail` | 거부됨(해석 실패, 서명이나 인증서 체인 오류, manifest 검사 실패, CA 인증서의 자원이 상위 범위를 벗어남 등) |
| `invalid` | ROA/ASPA/SPL의 자원이 발급자의 범위를 벗어남 |
| `gap` | manifest 번호가 건너뜀(manifest 자체는 사용됨) |
| `nonfunc` | 비기능 CA(6.3절), CA마다 한 줄. `file`은 그 CA의 인증서입니다. 연결 실패를 뜻하지 않습니다: 가져오기가 실패했을 수도 있고, 받아 온 manifest가 검증에서 떨어졌을 수도 있습니다. 원인은 같은 PP의 `repo_end` 결과와 그 CA manifest의 `obj_fail` 사유로 판단하세요 |
| `deferred` | 백오프로 가져오기를 미룬 비기능 CA. 요약 통계에서는 `nonfunc`에도 함께 세어집니다 |

이 줄은 parent가 통계를 셀 때 남기므로 사유가 없습니다. `kind=fail`의 사유는
parser가 같은 객체에 대해 남기는 `obj_fail` 줄(아래)에 있습니다. `nonfunc`와
`deferred`는 사유가 각각 "유효한 manifest가 없음", "백오프로 미룸"으로 정해져
있습니다.

**`obj_fail`** (parser): parser가 객체를 처리하다 실패했을 때, 그 자리에서 사유와
함께 남기는 줄입니다. 필드는 `repo_id`, `type`, `file`, `reason`, `detail`(오류
문구, 있을 때만)입니다. parser는 PP 주소와 TAL 이름을 모르므로, `repo_id`로 같은
실행의 `repo_try`나 `repo_stats`와 이어서 찾으세요.

| `reason` | 의미 | `detail` |
|---|---|---|
| `load` | 파일을 읽지 못함(없음 포함) | 읽기 오류 문구 |
| `parse` | 형식이 잘못됨(구문, 프로파일 위반) | 없음. 세부는 원래 경고에 |
| `issuer` | 상위 인증서를 찾지 못함 | 없음 |
| `x509` | 서명, 인증서 체인, CRL, 유효기간 검증 실패 | 검증 오류 문구(예: `certificate has expired`, `CRL has expired`) |
| `resources` | CA 인증서의 자원이 상위 범위를 벗어남, BGPsec 키 제약 위반 | 없음 |
| `mft_time` | manifest가 아직 유효하지 않거나 만료됨 | 고정 문구 |
| `mft_order` | manifest 번호나 발행 시각이 캐시의 것보다 뒤로 감 등 | 고정 문구 |
| `mft_hash` | manifest에 적힌 파일이 없거나 해시가 다름 | 파일 이름과 없음/불일치 |
| `internal` | rpki-client 내부 오류 | 고정 문구 |

`obj_fail`은 rpki-client가 실패로 세지 않는 경우도 남깁니다. TAK 실패가 그렇습니다.
CRL이 잘못된 경우는 CRL 자체의 줄이 아니라, 그 CRL을 쓰는 manifest의 실패로
나타납니다.

**`mft_stale`** (parser): 새로 받은 manifest가 검사에서 떨어져서, **캐시에 있던
이전 manifest로 대신 진행한 경우**입니다. rpki-client는 이 경우를 성공으로 세고,
대부분 경고도 남기지 않습니다. PP가 잘못된 manifest를 올렸는데 RP는 이전 데이터로
버티고 있다는 뜻이라, 이 줄이 유일한 기록입니다.

필드는 `repo_id`, `file`(사용한 캐시 manifest), `cause`(새 manifest가 떨어진
사유, 위 `reason` 값 중 하나), `detail`, `seqnum`(사용한 캐시 manifest의 번호)입니다.
새 manifest를 아예 받지 못한 경우(가져오기 실패, `-n`)는 정상적인 캐시 사용이라
이 줄이 없습니다. 그 경우는 parent의 `repo_try stage=cache`가 보여 줍니다.

**`obj_expiring`**: 유효하지만 만료가 가까운 객체입니다. 필드는 `rsync`,
`notify`, `tal`, `type`, `field`, `at`(만료 시각), `left_s`(남은 초), `file`입니다.

| `type` / `field` | 기록 조건 | 추가 필드 |
|---|---|---|
| `mft` / `nextupdate` | manifest의 nextUpdate까지 4시간 이하 | `this_update`, `validity_s`(유효기간), `left_ratio`(= `left_s / validity_s`) |
| `cer` / `notafter` | 인증서의 notAfter까지 7일 이하 | |

기준이 남은 시간이라서, manifest 유효기간이 짧은 CA(예: 6시간)는 정상 상태에서도
기록됩니다. "곧 만료된다"와 "CA가 새 manifest를 늦게 내거나, RP가 새 것을 못 받아
오고 있다"를 구분하려면 `left_ratio`를 보세요. CA는 보통 manifest를 유효기간이
끝나기 한참 전에 다시 발행하므로, `left_ratio`가 낮으면 재발행이나 가져오기가
늦어졌다는 신호입니다.

"지금"은 rpki-client가 검증에 쓰는 시각입니다. ROA/ASPA의 만료와 CRL의
nextUpdate는 기록하지 않습니다. 둘 다 CRL 갱신 주기를 그대로 따라가고, 그 CA의
상태는 manifest 줄이 보여 주기 때문입니다.

**`repo_stats`**: 실행 끝에 저장소×TAL마다 한 줄씩 나옵니다. 같은 저장소라도 여러
TAL에서 도달했으면 TAL마다 한 줄입니다.
- 앞부분: `rsync`, `notify`, `tal`, `repo_id`.
- 객체 수: 요약에 나오는 모든 카운터를 저장소×TAL 단위로.
- 저장소 단위 값(TAL 줄마다 같은 값이 반복됨): `new_files`, `del_files`,
  `extra_files`, `del_extra_files`, `sync_us`.

TAL별 통계가 없는 저장소는 `tal=""`로 한 줄이 나옵니다.

---

## 7. 항상 성립하는 규칙

`run_end`가 있는 실행, 즉 끝까지 돈 실행에서는 다음이 항상 성립합니다. 로그가
잘리거나 섞이지 않았는지 확인할 때 쓸 수 있습니다. 아직 이 저장소에 없는 대조
스크립트로 확인했습니다.

- `cache`가 아닌 단계의 `repo_try`마다, 같은 `repo_id`의 `repo_end`가 정확히
  하나 뒤따릅니다.
- `channel=new`이고 `rrdp_id` / `rsync_id` / `ta_id`가 X인 `repo_try`는,
  `rrdp`, `rsync`, `http` 줄의 `(rsync, id=X)`와 짝이 맞습니다.
- `rrdp_end`의 `result`는 그 가져오기를 시작한 저장소의 `repo_end` `result`와
  같습니다(`file_failed=1`인 경우는 예외).
- `rrdp_start`마다 같은 `id`의 `rrdp_end`가 하나 있습니다. 예외로, parent가
  시간 초과로 포기한 가져오기는 `rrdp_end` 없이 끝날 수 있습니다. 그 전에 rpki-client가
  끝나면 rrdp 프로세스가 끝 줄을 찍지 못하기 때문입니다. 이 경우 parent 쪽에는
  `repo_try stage=cache reason=deadline`이 있습니다.
- `rsync_queue`마다 `rsync_end`나 `rsync_cancel`이 정확히 하나 있고,
  `rsync_end`의 `result`는 `repo_end stage=rsync`의 `result`와 같습니다.
- 모든 `repo_stats` 줄을 더한 값은 `run.log` 끝 요약의 해당 값과 같습니다. 저장소
  단위 값은 `repo_id`마다 한 번만 더하세요. 예외로 `del_files`와
  `del_extra_files`는 요약보다 **작을 수 있습니다**. 어느 저장소에도 속하지 않는 파일을 정리하며
  지운 것은 전체 합계에만 들어가기 때문입니다.
- `obj_invalid` 줄을 `(rsync, notify, tal, type, kind)`로 센 값은 같은 키의
  `repo_stats` 카운터와 같습니다. `deferred` 줄은 `certs_nonfunc`와
  `certs_deferred`에 모두 세어지므로, `certs_nonfunc` = `nonfunc` 줄 수 +
  `deferred` 줄 수입니다. rsync 주소 하나에 notify가 여러 개인 경우가 있으니
  키에서 `notify`를 빼지 마세요.
- `obj_fail` 줄을 `(repo_id, type)`로 센 값은 `obj_invalid kind=fail` 줄을 같은
  키로 센 값과 같습니다. 단, TAK는 `obj_invalid`가 없으므로 빼고 비교하세요.
  `mft_stale`은 실패로 세지 않으므로 이 비교에 들어가지 않습니다.
- `repo_try`에 나온 서로 다른 `repo_id`의 수는 요약의 `Repositories:` 합계
  (`run_end`의 `repos`)와 같습니다.

---

## 8. 알려진 한계

- **외부 rsync는 안을 볼 수 없습니다.** 연결한 IP, 전송 크기, 파일별 정보는
  rpki-client 밖의 프로그램 안에서 일어나는 일이라 이 로그에 없습니다. 어느 주소에서
  막혔는지 진단해야 하면 `rp-run.sh --strace`(10절)를 쓸 수 있습니다.
- **DNS**는 운영체제가 돌려준 주소 목록뿐입니다. 리졸버에 보낸 질의, TTL, CNAME
  체인은 없습니다.
- **IPv6**: IPv6 연결이 안 되는 환경에서는 IPv6 주소로의 `conn_fail`이
  `err="connect: Network is unreachable"`로 바로 실패하고 다음 주소로 넘어갑니다.
- **시간과 크기**: `wire_bytes`에는 헤더와 TLS가 빠져 있습니다. 이미 끝난
  가져오기에 합류한 저장소의 `dur_us`는 0입니다.
- **번호는 실행마다 다릅니다.** `id`나 `repo_id`를 실행끼리 비교하지 마세요.
- **백오프 때문에 PP가 보이지 않을 수 있습니다.** 6.3절을 보세요.
- 한도를 넘는 값은 잘려서 `...`로 끝나거나 `truncated=1`이 붙습니다.
- 로그 양의 대부분은 `http_hdr`입니다.
- rpki-client가 실패로 세지 않는 일 중 일부는 기록되지 않습니다. 예: 같은 파일을
  두 번 처리하려 한 경우. 원래 경고에만 남습니다.

---

## 9. 공유할 때

로그를 만든 사람이나 기계를 드러낼 수 있는 값은 넣지 않았습니다.
- 사용자 이름과 홈 디렉터리(`run_info`의 `argv`, `rsync_prog`에서 `~`로 표시).
- 호스트 이름.

`ip` 필드와 `--strace`로 만든 `rsync_dns` 줄의 `resolver` 필드는 로그를 만든
네트워크를 보여 줄 수 있습니다. 공유하기 전에 확인하세요.

rpki-client가 잘못된 인자로 실행되면, 그 오류 메시지에 rpki-client 실행 파일의
절대 경로(홈 디렉터리 포함)가 찍힙니다. 정상 실행 로그에는 나오지 않습니다.

일부 필드에는 서버가 보낸 값이 그대로 들어 있어서, 공유하기 전에 가려야 할 수
있습니다.
- `Set-Cookie`(예: Cloudflare `__cf_bm`, 로드밸런서 쿠키), `CF-Ray`,
  `X-Amz-Cf-Id`, `X-Request-Id`, `NEL` / `Report-To`가 들어 있는 `http_hdr` 줄.

복사본에서 가리고, 원본 로그는 그대로 두세요.

---

## 10. 선택 기능: `--strace`

**필요할 때만 켜는 도구입니다.** rsync로 넘어간 PP가 어느 주소에 연결했는지,
어느 주소에서 막혔는지를 알고 싶을 때 씁니다. 평소처럼 모든 PP를 돌려도 되고,
`-H`로 PP 하나만 볼 수도 있습니다. 조심할 점은 아래 "모든 PP를 돌릴 때"와 "알려진
한계"에 있습니다.

외부 rsync는 rpki-client가 안을 볼 수 없는 프로그램입니다(8절). `--strace`를 주면
`rp-run.sh`가 rpki-client를 `strace(1)` 아래에서 실행해서, rsync가 운영체제에 요청한 일 중
DNS 질의와 연결 시도를 RPLOG 형식의 줄(프로세스 이름 `trace`)로 바꿉니다. 어느
주소에 연결했는지, 어느 주소에서 응답이 없었는지를 보여 줍니다. rpki-client 자체는
바꾸지 않습니다.

### 사용법

```
tools/rp-run.sh --strace <디렉터리> -- <rpki-client 인자>
```

- 결과는 `--strace` 없이 돌릴 때와 같은 `run.log` 하나입니다. 변환한 줄(`rsync_dns`, `rsync_connect`)이 RPLOG 줄의 시각에 맞는 자리에 끼워져
  있고(시각이 붙은 원래 경고는 기준으로 쓰지 않음), 맨 끝 줄은 stdout 요약 뒤의 변환 요약(`trace_summary`)입니다. 기존 줄의 순서는 바뀌지
  않습니다.
- 추적 원본(`st.<pid>`)은 변환이 끝나면 지웁니다. 변환에 실패하거나 `python3`가
  없으면 원본을 남기고 경고만 합니다. 그때는 문제를 고친 뒤
  `tools/trace/strace2rplog.py <디렉터리>`로 다시 변환할 수 있습니다.

### 모든 PP를 돌릴 때

평소 실행(`-R` 없이)에서 rsync는 RRDP가 실패한 PP에만 쓰이고, 그런 PP는 대개
연결 단계에서 실패해서 받는 파일이 거의 없습니다. 그래서 strace를 켜고 모든 PP를
돌려도 실행 전체는 크게 느려지지 않고, rsync로 넘어간 모든 PP의 연결 기록을 한
번에 얻습니다. 다만 다음을 지키세요.
- 그 실행의 `rsync_end` `dur_us`는 측정값으로 쓰지 마세요. strace 때문에 늘어납니다.
  HTTP와 RRDP의 시간은 영향이 작습니다.
- 큰 PP가 rsync로 넘어가면(예: RRDP snapshot이 실패해서 RIR 저장소 전체를 rsync로
  받는 경우) 그 rsync는 크게 느려지고, 제한 시간에 걸려 strace 없을 때와 다른
  결과가 나올 수 있습니다. `repo_try stage=rsync` 뒤의 `rsync_end`가 오래 걸렸는지
  확인하세요.
- 측정용으로 연속해서 돌리는 실행은 strace 없이 하고, strace를 켠 실행은 가끔
  섞어서 쓰는 방식을 권합니다.

### rsync가 연결하는 방식 (rsync 3.5.2, Linux, glibc에서 확인)

1. 호스트 이름을 조회합니다. 리졸버(53번 포트)에 A와 AAAA 질의를 보내고 응답을
   받습니다. 주소가 둘 이상이면 운영체제가 주소마다 경로를 확인해서 순서를
   정합니다. 이 확인은 패킷을 보내지 않으며 연결 시도가 아닙니다.
2. 주소를 차례로 시도합니다. 연결을 요청하고, 연결 제한 시간(15초) 동안 결과를
   기다립니다. 연결되면 그 주소를 쓰고, 거부 같은 오류가 오면 다음 주소로
   넘어갑니다.
3. 제한 시간 안에 아무 응답이 없으면 rsync는 바로 `exit=35`로 끝납니다. **남은
   주소는 시도하지 않습니다.**
4. 이름 조회가 실패하면 연결을 시도하지 않고 `exit=10`으로 끝납니다.

### 줄

모든 줄은 `rsync=`, `id=`, `uri=`로 시작합니다. `uri`는 rsync 명령에 넘긴
`rsync://` 주소입니다. `rsync`와 `id`는 `run.log`에서 `uri`가 같고 시각이 가장
가까운 `rsync_start` 줄에서 가져옵니다(찾지 못하면 `id`는 비고, `rsync`는
`uri`의 기준 URI). 시각과 문자열 표기는 2절과 같습니다.

| 이벤트 | 필드 | 설명 |
|---|---|---|
| `rsync_connect` | `ip`, `port`, `family`(4 또는 6), `result`, `dur_us`, `attempt`, `candidates`, `untried` | 시도한 주소마다 한 줄, 시도한 순서대로. `result`: `ok`, `refused`, `unreachable`, `timeout`(응답 없음), `aborted`(parent가 먼저 중단시킴), `unknown`, 또는 다른 오류 이름. `dur_us`: 연결 요청부터 결과까지. `attempt`: 몇 번째 주소인지. `candidates`: 조회된 주소 수. `untried`: rsync가 시도하지 않고 남긴 주소 수. 그 rsync의 마지막 `rsync_connect` 줄에만, 그 시도가 실패했는데 후보가 남았을 때만 나옴(rsync가 남은 주소를 두고 포기한 경우) |
| `rsync_dns` | `resolver`, `qname`, `qtype`, `rcode`, `answers`, `dur_us` | 리졸버에 보낸 질의마다 한 줄. `rcode`: `noerror`, `nxdomain`, `servfail` 등, 응답을 못 받았으면 `noreply`. `answers`: 응답에 든 레코드 수(CNAME 포함). `dur_us`: 질의부터 응답까지 |
| `trace_summary` | `rsync_procs`, `rsync_connect`, `rsync_dns`, `unparsed`, `no_rsync_start`, `dns_tcp`, `dns_unreadable`, `other_lines` | 마지막 줄. 변환 통계입니다. rsync가 한 번도 돌지 않아 다른 trace 줄이 없어도 항상 있으므로, 이 줄이 없으면 변환이 되지 않은 것입니다. `unparsed`: 해석하지 못한 줄 수 |

예(주소가 2개인데 첫 주소에서 응답이 없어 포기한 경우):

```
... RPLOG trace: rsync_dns rsync="rsync://rpki.example.net/repo" id=12 uri="rsync://rpki.example.net/repo" resolver=10.0.0.1 qname="rpki.example.net." qtype=A rcode=noerror answers=1 dur_us=52521
... RPLOG trace: rsync_connect rsync="rsync://rpki.example.net/repo" id=12 uri="rsync://rpki.example.net/repo" ip=192.0.2.46 port=873 family=4 result=timeout dur_us=15000364 attempt=1 candidates=2 untried=1
```

### 알려진 한계

- **Linux 전용**이고, `--seccomp-bpf`를 지원하는 `strace`(5.3 이상)가 필요합니다.
- **rsync가 느려집니다.** strace를 붙이기만 해도 rsync가 받는 파일 수에 비례해
  느려집니다. 실행 전체로는 네트워크 시간이 커서 잘 드러나지 않지만, rsync가
  느려지면 제한 시간에 걸리는 곳이 달라질 수 있습니다.
- 운영체제가 미리 걸러 낸 주소(예: 경로가 없는 IPv6)는 보이지 않습니다. 주소가
  하나뿐이면 `candidates`는 1입니다.
- TCP로 보낸 DNS 질의, `nscd`나 `systemd-resolved` 같은 로컬 캐시를 거친 조회,
  256바이트보다 긴 응답은 해석하지 않습니다.
- `id`는 `uri`와 시각으로 맞춥니다. 같은 `uri`의 rsync가 거의 동시에 두 번 돌면
  뒤바뀔 수 있습니다.
- 다른 rsync 구현(openrsync)이나 다른 libc는 다른 방식으로 동작할 수 있습니다.
- **공유**: 변환한 줄에는 사용자 이름이나 홈 경로가 없지만, `resolver`와 `ip`는
  네트워크를 보여 줍니다(9절). 변환에 실패해서 남은 `st.<pid>` 파일에는 전체
  경로가 들어 있으니 공유하지 마세요.

---

## 부록: 코드 위치 (개발자용)

| 내용 | 위치 |
|---|---|
| 줄 출력과 문자열 이스케이프 | `src/main.c`의 `rplog()`, `rplog_str()` |
| 실행, 객체, `nca` 줄 | `src/main.c` |
| 저장소 등록과 단계(`repo_try`, `repo_end`, `repo_stats`, `obj_expiring`) | `src/repo.c`의 `repo_lookup()`, `ta_lookup()`, `repo_done()` 등 |
| 객체 실패와 manifest 대체(`obj_fail`, `mft_stale`) | `src/parser.c` |
| 백오프 판단 | `src/nca.c`의 `nca_decide_retry()`, `ncas_plan_retries()` |
| HTTP | `src/http.c` |
| RRDP | `src/rrdp.c`, `src/rrdp_notification.c` |
| rsync | `src/rsync.c` |
| 만료 기준 상수 | `RP_MFT_EXPIRING_S`(4시간), `RP_CERT_EXPIRING_S`(7일) |
| 길이 한도 | URI 512바이트(`RPLOG_URI_MAX`), 헤더 줄 2048바이트 |
| 실행 스크립트 | `tools/rp-run.sh`, 시각 붙이기 `tools/rp-stamp.py`, strace 변환 `tools/trace/strace2rplog.py` |
