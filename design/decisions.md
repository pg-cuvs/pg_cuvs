# pg_cuvs Architecture Decisions

날짜순으로 기록. 결정 이유와 트레이드오프를 함께 남긴다.

---

## ADR-001 — C 본체 + C++/CUDA 래퍼 분리

**날짜**: 2026-05-22

**문제**: PostgreSQL 헤더의 `float4`와 CUDA의 `float4` 타입이 충돌한다.

**결정**: PG 헤더를 쓰는 코드는 모두 `.c` (순수 C). CUDA/cuVS를 호출하는 코드는 `.cu`로 분리하고 `extern "C"` 인터페이스(`src/cuvs_wrapper.h`)로 연결.

**결과**:
- `src/pg_cuvs.c` — PG AM 핸들러, GUC, 코스트 모델
- `src/cuvs_wrapper.cu` — GPU 호출, nvcc로 컴파일
- `src/cuvs_wrapper.h` — 두 세계의 유일한 접점

**대안**: 전체를 C++로 작성. 거부 — PG 확장은 C로 작성하는 게 표준이며, CUDA 헤더와의 충돌이 더 자주 발생.

---

## ADR-002 — Sidecar Daemon (PG-Strom 스타일)

**날짜**: 2026-05-22

**상태**: 구현 완료. Phase 설명은 ADR-015/016의 최신 게이트가 대체한다.

**문제**: PG의 process-per-connection 모델에서 백엔드마다 CUDA 컨텍스트를 생성하면 VRAM이 빠르게 고갈된다.

**결정**: `pg_cuvs_server` 별도 데몬이 CUDA 컨텍스트를 단독 소유. 백엔드는 shared memory IPC로 요청만 던진다.

**결과**:
- 초기 구상은 Phase 1에서 in-process 호출로 동작을 검증하고 Phase 2에서 sidecar로 전환하는 것이었다.
- 2026-05-25 기준 실제 구현은 Phase 1 proof-of-mechanism 중 UDS + `shm_open` IPC와 `pg_cuvs_server` sidecar까지 진입했다.
- 이후 계획은 Phase 1.5에서 durability/test/ops hardening을 먼저 닫고 Phase 2로 넘어간다.
- GPU 데몬이 죽어도 PG는 살아있음 → CPU 경로(pgvector HNSW)로 계속 서비스

**대안**: pg_duckdb처럼 in-process 링크. 거부 — 연결당 컨텍스트 비용이 비현실적.

---

## ADR-003 — Cost Model 기반 자동 라우팅

**날짜**: 2026-05-22

**문제**: 데이터가 적을 때는 GPU IPC 오버헤드가 CPU SeqScan보다 비싸다. 사용자가 매번 선택하게 하면 안 된다.

**결정**: `cuvsamcostestimate`가 startup_cost=1000 (PCI-e + CUDA context overhead)를 반환. 행 수가 적으면 PG planner가 자동으로 HNSW를 선택. `enable_cuvs=off`로 수동 강제 가능.

**대안**: GUC 하나로 GPU on/off. 거부 — 같은 워크로드 안에서도 테이블 크기에 따라 최적 경로가 달라짐.

---

## ADR-004 — 로컬 맥 + GCP GPU VM 분리

**날짜**: 2026-05-22

**문제**: 개발 머신에 NVIDIA GPU가 없다.

**결정**: 로컬 맥은 코드 편집만. 빌드/테스트는 GCP L4 VM. Makefile의 `gpu-*` 타깃이 SSH로 원격 실행 + 결과를 `tee`로 로컬에 스트리밍.

**적용한 pg_aidb 교훈**:
- named volume 함정 → bind mount + 명시적 copy
- pipe truncation → `ssh -tt` + `tee` 실시간 스트리밍
- ad-hoc 명령 → 모든 GCP 실행을 make 타깃으로 캡슐화
- secrets → `gpu.conf` (gitignored)

**대안**: GPU 노트북 구매. 보류 — 클라우드 비용이 더 저렴하고 다양한 GPU 아키텍처 테스트가 가능.

---

## ADR-005 — 초기 Phase 1 brute-force 범위 결정

**날짜**: 2026-05-22

**상태**: 대체됨. CAGRA build/search/persistence PoC가 Phase 1 중 구현되었고, 최신 단계 관리는 ADR-015/016과 `design/specs/phase-record.md`를 따른다.

**문제**: CAGRA 인덱스 빌드/persist 로직이 복잡한데, 먼저 GPU 호출 경로 자체를 검증하고 싶다.

**결정**: 초기 결정은 Phase 1을 `cuvs_brute_force_search`로 매 쿼리마다 코퍼스를 GPU에 올리는 exact search로 제한하고, CAGRA + persist + cache는 후속 단계에서 구현하는 것이었다.

**결과**: 이 결정은 구현 진행 중 superseded 되었다. 2026-05-25 기준 `src/cuvs_wrapper.cu`에는 CAGRA build/search/serialize/deserialize wrapper가 있으며, daemon path도 존재한다. 남은 쟁점은 "CAGRA를 할지 말지"가 아니라 DDL durability, test coverage, write/staleness, observability를 운영 계약으로 고정하는 것이다.

**대안**: 처음부터 CAGRA. 거부 — Phase 1의 목표는 "GPU 경로 살아있음"을 증명하는 것이지 성능이 아님.

---

## ADR-007 — Boilerplate vs Phase 1 implementation 경계

**날짜**: 2026-05-22

**문제**: AI council 검증에서 "ambuild=NULL이 위험하다", "TID 매핑이 없다" 등의 지적이 나왔다. 이를 보일러플레이트 단계에서 다 해결하려 하면 Phase 1 구현 작업과 섞인다.

**결정**: 명확한 책임 분리.

**보일러플레이트가 보장하는 것**:
- `make`가 .so를 성공적으로 빌드 (PGXS + nvcc 통합)
- `CREATE EXTENSION pg_cuvs` 가 PG 크래시 없이 로드
- `SHOW enable_cuvs` 동작 (GUC 등록)
- 파일 배치, Makefile, .gitignore, ADR 등 메타 구조

**Phase 1에서 처리할 항목** (council critique 중 다음은 의도적 보류):

| 항목 | 현재 상태 | Phase 1 작업 |
|---|---|---|
| `ambuild = NULL` | smoke.sql이 `CREATE INDEX USING cagra`를 시도하지 않아 노출 없음 | stub 추가 (`FEATURE_NOT_SUPPORTED` 명시) 또는 실제 구현 |
| `aminsert = NULL` | 동일 | 동일 |
| Cost model 하드코딩 (1000) | 라우팅이 실제 평가 안 됨 | `path->rows`, selectivity, dim 기반 재계산 |
| TID 매핑 없음 | `cuvs_gettuple`이 ERROR로 차단 | `CuvsSearchResult`에 `ItemPointerData` 추가 + heap 매핑 레이어 |
| 메트릭 파라미터 없음 | 항상 `L2Expanded` | `cuvs_brute_force_search`에 `metric` enum 추가 |
| `amvalidate` 누락 | PG 14+ 표준 | 콜백 추가 |
| `cuvs_gpu_available()` 매번 호출 | planner 컨텍스트에서 CUDA touch | process-level static 캐싱 |
| dimension 검증 누락 | CUDA 커널 segfault 위험 | `aminsert`에서 dim 체크 |
| conda libcuvs `-Wl,-rpath` | postmaster가 라이브러리 못 찾을 수 있음 | `SHLIB_LINK`에 `-Wl,-rpath` 추가 |

**보일러플레이트에서 실제로 수정한 결함** (council critique 중 P0):
- `Makefile`의 `OBJS`에 `src/cuvs_wrapper.o` 추가 (빌드 시스템 자체 결함)
- `sql/pg_cuvs--0.1.0.sql`의 cosine opclass support function을 `vector_cosine_distance`로 교정 (오기재)
- `src/cuvs_wrapper.cu`에 `#include <vector>` 추가 (transitive include 의존 제거)

**원칙**: 보일러플레이트는 "잘못된 코드"가 아니라 "미완성 코드"여야 한다. ERROR/`FEATURE_NOT_SUPPORTED`로 명시적으로 끊어진 곳은 보일러플레이트 단계의 정상 상태. NULL pointer crash 같이 정의되지 않은 동작만 차단.

---

## ADR-006 — pg_aidb와의 통합 표면

**날짜**: 2026-05-22

**문제**: pg_aidb가 `ai.chunks USING hnsw (embedding vector_cosine_ops)`를 쓴다. pg_cuvs 통합 시 사용자가 SQL을 바꾸지 않아야 한다.

**결정**: pg_cuvs는 pgvector와 **동일한 operator class 이름**(`vector_cosine_ops`)을 다른 AM(`cagra`)에 등록. pg_aidb는 GPU 환경에서만 `USING cagra` 인덱스를 추가 생성하면 됨 — `ai.search` SQL 코드는 변경 없음.

**참조**: `pg_aidb/design/GPU_STRATEGY.md` §3 (쿼리 패턴별 가속 효과)

---

## ADR-008 — IPC 프로토콜: Unix Domain Socket + shm zero-copy

**날짜**: 2026-05-23

**문제**: `cuvs_ipc.c`에 IPC 프로토콜이 결정되지 않은 채 스캐폴드만 존재한다. phase-record.md는 "shm_open으로 핸들만 주고받는 방식"을 언급했지만 시그널링 메커니즘이 미결이었다.

**조사**: PG-Strom 소스 및 문서 확인 결과, PG-Strom은 POSIX shm+세마포어가 아닌 **Unix Domain Socket**을 주 IPC로 사용한다. shm은 GPU Cache REDO 로그 버퍼에만 한정적으로 사용.

**결정**: 커맨드(JSON 프레임)는 UDS로 전달. 실제 벡터 데이터(쿼리 벡터, 결과 TID 배열)는 `shm_open` 공유 메모리로 zero-copy 전달. 소켓은 핸들 참조만 전송.

**결과**:
- 다중 백엔드 동시 처리가 `accept()` 루프로 자연스럽게 처리됨
- 디버깅 시 `nc -U /tmp/.s.pg_cuvs.<pid>`로 직접 테스트 가능
- Phase 2 `pg_stat_gpu_search` 통계 쿼리를 동일 소켓으로 확장 가능
- `cuvs.socket_path` GUC 미설정 시 기본값: `/tmp/.s.pg_cuvs.<postmaster_pid>`

**대안**: POSIX shm + 세마포어. 거부 — 다중 백엔드 큐 관리를 직접 구현해야 하고, 운영 디버깅이 어려움. 레이턴시 차이(수 마이크로초)는 CAGRA 검색 ms 대비 무시 가능.

---

## ADR-009 — 인덱스 영속화: GUC cuvs.index_dir

**날짜**: 2026-05-23

**문제**: CAGRA 인덱스는 VRAM 상주 인메모리 구조다. 데몬 재시작 시 인덱스가 사라지면 매번 전체 재빌드가 필요하다.

**결정**: `cuvs.index_dir` GUC로 직렬화 경로를 설정. 미설정 시 기본값 `$PGDATA/cuvs_indexes/`. cuVS 네이티브 serialize/deserialize API 사용.

**결과**:
- Phase 2 NVMe tiered caching과 자연스럽게 연결 — index_dir을 NVMe 마운트 포인트로 설정 가능
- Phase 3C object storage snapshot 연동 시 동일 경로 추상화 재사용 가능
- SIGTERM 수신 시 모든 VRAM 상주 인덱스를 직렬화 후 종료
- ~~시작 시 `pg_catalog.pg_index`에 존재하는 OID와 대조해 유효한 인덱스만 로드~~ **(2026-06-05 정정: 미구현)** — 실제 `startup_load_indexes()`(`src/pg_cuvs_server.c:1494`)는 `index_dir`의 모든 파싱·CRC-valid artifact를 무조건 로드한다. 데몬은 standalone sidecar(ADR-002)라 PG 카탈로그에 연결조차 하지 않는다(소스 전체에 `pg_index`/`PQconnect` 부재). 코드의 "valid"는 파일명+CRC(ADR-019) 유효일 뿐 **카탈로그 유효가 아니다**. 결과적으로 데몬-down DROP / DROP DATABASE가 남긴 orphan artifact가 재시작 시 좀비로 재로드된다(VRAM+디스크 누수). reconciliation 설계는 **ADR-046** 참조.

**대안**: `$PGDATA` 고정 경로. 거부 — CAGRA 인덱스는 수 GB 단위라 $PGDATA를 급속히 팽창시키며, NVMe 분리 마운트 불가.

---

## ADR-010 — VRAM OOM 정책: 3계층

**날짜**: 2026-05-23

**문제**: cuVS는 VRAM 초과 시 CUDA OOM 에러를 반환한다. pg_cuvs가 이를 그대로 사용자에게 전파하면 운영 안정성이 떨어진다.

**결정**: 3계층 OOM 정책 적용.

```
레이어 1 — 사전 예방: 인덱스 로드 전 VRAM 여유 공간 사전 계산
레이어 2 — LRU 에비션: 공간 부족 시 최근 미사용 인덱스를 cuvs.index_dir에 직렬화 후 VRAM 해제, 재시도
레이어 3 — CPU fallback: 전체 에비션 후에도 공간 부족 시 pgvector HNSW로 라우팅 + WARNING 로그
```

**결과**:
- 사용자 쿼리는 OOM 상황에서도 성공 (성능 저하만 발생)
- LRU 에비션이 Phase 2 tiered caching의 기반 구현이 됨
- `cuvs.max_vram_mb` GUC로 물리 VRAM 미만의 예산 제한 가능

**대안**: Fail-fast(에러 전파). 거부 — 사용자가 인덱스 수를 명시적으로 관리해야 하며 운영 부담이 큼.

---

## ADR-011 — CPU fallback 트리거: 4가지 조건

**날짜**: 2026-05-23

**문제**: GPU 경로가 비활성화되어야 하는 조건이 여러 가지이며, 각각 다른 검출 메커니즘이 필요하다.

**결정**: 다음 4가지 조건에서 pgvector HNSW로 자동 전환.

| 트리거 | 메커니즘 |
|--------|---------|
| 코스트 모델 | `cuvsamcostestimate`가 GPU 경로 비용 > CPU 경로 비용으로 산출 시 planner가 자동 선택 |
| GUC 수동 전환 | `enable_cuvs = off` 설정 시 pg_cuvs_server 미접촉 |
| 데몬 장애 | `connect()` ECONNREFUSED/ETIMEDOUT 시 자동 fallback + WARNING (세션당 1회) |
| Circuit breaker | 연속 GPU 에러 n회(`cuvs.circuit_breaker_threshold`, 기본 3) 초과 시 자동 비활성화, `pg_cuvs_reset_circuit()` 함수로 재활성 |

**결과**: 모든 실패 모드에서 사용자 쿼리가 성공. GPU 서비스는 PostgreSQL 가용성에 영향을 주지 않음 (ADR-002 sidecar 원칙 강화).

**한계 (2026-06-05 정정)**: circuit breaker는 **백엔드 프로세스-로컬**이다 — 상태가 `cuvs_circuit_breakers` static 배열(`src/cuvs_util.c:590` `find_or_create_breaker`)에 저장돼 각 백엔드가 독립적으로 트립/리셋하고 백엔드 종료 시 사라진다. 서버 전역 공유·영속이 아니며, `pg_cuvs_reset_circuit()`도 호출 세션만 리셋한다(`src/pg_cuvs.c:2201`). "자동 비활성화"는 세션(백엔드) 단위로 이해해야 한다. (per-backend 동작 자체는 합당하나 ADR 본문이 전역 안전망처럼 읽힐 수 있어 명시.)

---

## ADR-012 — Phase 3B DiskANN/Vamana: cuVS Vamana 네이티브 방식

**날짜**: 2026-05-23
**상태**: Phase 2에서 Phase 3B로 이관됨

**문제**: 초기 phase-record.md는 "CAGRA로 GPU 빌드 후 HNSW 포맷으로 변환"을 DiskANN 방식으로 언급했다. 그러나 cuVS에 더 직접적인 경로가 있는지 확인이 필요했다. Product Phase 2가 single-node CAGRA core로 고정되면서 DiskANN/Vamana는 Phase 3B로 이관됐다.

**조사**: cuVS에 `cuvs.neighbors.vamana`가 존재하며, DiskANN 바이너리 포맷으로 직접 저장/로드 가능(`vamana.save()` / `vamana.load()`). CAGRA→HNSW 변환 레이어 불필요.

**결정**: Phase 3B DiskANN/Vamana는 두 경로를 모두 지원한다.

```
CAGRA build(GPU) → HNSW format → CPU HNSW search   (중간 규모, RAM 상주)
Vamana build(GPU) → DiskANN binary → CPU Vamana search  (대규모, NVMe)
```

공통 원칙: **빌드만 GPU 가속, 검색은 CPU**. 디스크 기반 검색은 I/O가 병목이라 GPU 전송 오버헤드가 이득을 상쇄.

**결과**: phase-record.md의 CAGRA→HNSW 변환 방식은 cuVS `from_cagra()` API로 대체. 단, CAGRA→HNSW 경로도 CPU fallback용으로 병행 지원 가능 (`cuvs.export_hnsw = on` GUC).

**대안**: pgvectorscale DiskANN 재사용. 보류 — 라이선스 확인 필요, cuVS Vamana가 더 직접적 경로.

---

## ADR-013 — Phase 3C Object Storage: Derived Data + Snapshot Source of Truth 방향

**날짜**: 2026-05-23 (2026-06-10 CERTIFIED)
**상태**: S3-specific 표현에서 GCS-first object storage 설계로 일반화됨 → **Phase 3C MVP 구현·인증 완료** (실 GCS round-trip + fail-closed 검증). 상세 인증 기록은 ADR-066.

**문제**: 수십억 규모 인덱스를 어떻게 저장하고 멀티노드에서 공유할지 결정이 필요하다.

**결정**: 두 단계로 전환.

- **Phase 3C MVP**: 인덱스를 derived data로 취급 (WAL 제외). Object storage snapshot은 heap-compatible PostgreSQL node에서 재빌드 시간을 줄이는 캐시로 사용한다. Heap/table 배포는 PostgreSQL backup/replication이 책임진다. MVP provider는 GCS다.
- **Phase 3C v2**: Object storage를 derived index artifact의 snapshot source로 전환. 로컬 NVMe는 io_uring 비동기 프리페치 캐시. 인스턴스 교체 또는 읽기 전용 레플리카가 compatible heap을 이미 가진 경우 object storage에서 index artifact를 직접 로드한다.

**결과**:
- MVP 단계에서 구현 복잡도 최소화
- 멀티노드 공유 필요 시 object storage snapshot source로 자연스럽게 진화
- 인덱스 파일은 `pg_basebackup` physical base backup payload + WAL에서 제외 (`requirements.md OBJSTORE-03` 참조) **(2026-06-05 정정/주의: 기본 경로에서 미보장 — 단, 지역성과 직교)**:
  - **지역성 측면에선 기본값이 옳다**: artifact를 데이터와 같은 빠른 로컬 디스크에 두는 것이 연산 지역성에 맞고, 그래서 기본을 `$PGDATA/cuvs_indexes`(`src/pg_cuvs.c:519`)로 둔다.
  - **그러나 백업 멤버십과는 별개 문제다**: `pg_basebackup`은 PGDATA 트리 + 테이블스페이스를 통째로 복사하고 네이티브 per-directory 제외가 없다. 기본 경로는 PGDATA *트리 안*이라 수 GB 파생 artifact가 base backup에 실린다(WAL 자체가 아니라 base copy 멤버십 문제).
  - **둘은 양립 가능(직교)**: "PGDATA 밖" ≠ "느린 디스크". **같은 로컬 NVMe의 형제 디렉터리**(트리 밖, 예: `/var/lib/postgresql/pg_cuvs_indexes`)에 두면 지역성 유지 + 백업 제외 동시 달성.
  - **비용(실측 아님, 분석)**: 데이터 오염은 아니다(relfilenode fail-closed). 진짜 비용은 백업 비대 + **`pg_basebackup`으로 standby 신규 프로비저닝 시 쓸모없는 GB 전송 → RTO/네트워크 악화**. → P2 운영 하드닝(코드: index_dir이 DataDir 하위면 WARNING; 운영: 형제 디렉터리 프로비저닝 + 복원 시 경로 부재→rebuild). 기본값 변경은 권한 footgun(`postgres`가 PGDATA 밖 쓰기 불가) + breaking이라 보류, 기본은 유지하되 WARNING/playbook으로 유도. ROADMAP "운영 하드닝" wave + ops-gpu-playbook §6 참조.
- heap 없이 index artifact만 있는 노드는 사용할 수 없다. TID mapping은 로컬 PostgreSQL heap block/offset과 호환되어야 한다.

---

## ADR-014 — 쓰기 처리: AUTOVACUUM 연동 Lazy Rebuild

**날짜**: 2026-05-23
**상태**: 보완됨. Phase 2/3 분리는 `design/specs/phase-record.md` 최신본을 따른다.

**문제**: CAGRA는 정적 그래프 인덱스라 INSERT/UPDATE/DELETE 시 실시간 업데이트가 불가능하다.

**결정**:
- Phase 2 MVP는 write event를 binary stale marker로 기록하고, stale index에 대해서는 GPU CAGRA search를 사용하지 않는다. 기본 동작은 CPU fallback이다.
- stale marker는 daemon restart 후 사라지면 오래된 artifact를 fresh처럼 로드할 수 있으므로 durable sidecar 정책을 사용한다.
- pending-delta / delta exact search는 write-heavy workload에서 GPU path를 유지하기 위한 필수 기능이지만, Phase 2 MVP의 정합성 게이트와 분리해 Phase 3 필수 항목으로 올린다.

**결과**:
- Phase 2에서는 쓰기 후 조용한 오답을 피한다. INSERT된 새 벡터는 base CAGRA에 없으므로 heap recheck만으로는 누락을 보정할 수 없다.
- Phase 3A pending-delta가 들어오면 base CAGRA result와 CPU-side delta exact result를 snapshot-aware하게 merge해 REINDEX 전에도 정합한 top-k를 유지한다.
- delta 비율이 `cuvs.rebuild_threshold` 또는 resource limit을 초과하면 GPU+delta path를 중지하고 CPU fallback한다. 자동 background rebuild는 별도 실행 주체가 생기기 전까지 Phase 3A MVP가 아니다.

**대안**:
- stale index를 계속 GPU로 검색. 거부 — INSERT/UPDATE new row 누락으로 오답 가능.
- Phase 2에서 pending-delta까지 한 번에 구현. 보류 — delta store, tombstone, rollback/durability, top-k merge까지 같이 필요해 Step 4 MVP 범위를 넘는다.
- Background Worker 주기적 재빌드. 보류 — pending-delta threshold와 결합해 Phase 3에서 재검토.

---

## ADR-015 — Phase 1.5 Test & Ops Hardening 게이트

**날짜**: 2026-05-25

**문제**: Phase 1 proof-of-mechanism 이후 sidecar, CAGRA build/search, persistence가 빠르게 들어왔지만, Phase 2 기능을 얹기 전에 durability, failure mode, test coverage, playbook 기준선이 충분히 고정되지 않았다. 이 상태에서 DiskANN, write path, tiered cache를 추가하면 기존 결함과 신규 결함의 원인 분리가 어려워진다.

**결정**: Phase 2 전에 **Phase 1.5 — Test & Ops Hardening** 단계를 둔다.

Phase 1.5 범위:
- `CREATE INDEX USING cagra` durability 계약 확정.
- unit, integration, GPU e2e coverage 확장.
- failure injection hook 추가.
- daemon signal safety 정리.
- planner path에서 CUDA runtime 직접 호출 제거.
- 운영 log level 정리.
- GPU VM build/test, daemon restart, index failure, persistence corruption, VRAM OOM, rollback playbook 작성.

**결과**:
- Phase 2 시작 전 현재 동작 계약을 회귀 테스트로 잠근다.
- 운영 장애 대응 절차를 코드와 함께 유지한다.
- Phase 2 기능 추가 시 `pg_stat_gpu_search`와 e2e tests를 기준으로 회귀를 빠르게 찾는다.

**대안**: Phase 2 기능 구현과 테스트 강화를 병행. 거부 — C/CUDA/PostgreSQL extension 조합에서는 failure mode가 겹치기 쉬워 원인 분리가 어렵다.

---

## ADR-016 — `CREATE INDEX USING cagra` 성공 조건: VRAM build + disk persistence

**날짜**: 2026-05-25

**문제**: `CREATE INDEX`가 성공했는데 `.cagra` 또는 `.tids` artifact가 디스크에 남지 않으면, PostgreSQL catalog에는 index가 존재하지만 daemon restart 후 GPU index를 복구할 수 없다. 이는 DDL durability 기대와 맞지 않는다.

**결정**: `CREATE INDEX USING cagra`는 다음 조건이 모두 성공해야 성공으로 간주한다.

- daemon 연결 성공.
- VRAM CAGRA build 성공.
- `.cagra` serialize 성공.
- `.tids` mapping persistence 성공.
- tmp write, file fsync, atomic rename, directory fsync 성공.

실패 시:
- `pg_cuvs_server`는 build failure 또는 persistence failure status를 반환한다.
- `cuvs_ambuild()`는 `ereport(ERROR)`로 `CREATE INDEX`를 실패시킨다.
- PostgreSQL catalog 변경은 transaction rollback으로 취소된다.
- SELECT search path의 daemon failure는 기존 원칙대로 CPU fallback 가능하되, DDL path는 fallback success로 처리하지 않는다.

**결과**:
- SQL DDL 성공 의미가 persistent GPU index artifact 존재와 일치한다.
- daemon restart 후 index 복구 가능성이 DDL 성공 계약에 포함된다.
- build 중 기존 index가 있는 경우 새 build/persist가 완전히 성공하기 전까지 기존 resident index를 유지해야 한다.

**대안**:
- daemon unavailable 또는 persistence failure를 WARNING으로만 남기고 CPU fallback. 거부 — catalog와 artifact 상태가 불일치한다.
- VRAM build만 성공하면 DDL 성공. 거부 — restart durability가 깨진다.

---

## ADR-017 — Phase 2 Observability: `pg_stat_gpu_search`

**날짜**: 2026-05-25

**문제**: GPU search, fallback, cache reload, daemon error가 PostgreSQL SQL 표면에서 관측되지 않으면 Phase 2의 planner/executor 개선, write/staleness 정책, VRAM tiered cache를 검증하기 어렵다.

**결정**: Phase 2 초반에 `pg_stat_gpu_search`를 추가한다.

MVP:
- stats source of truth는 `pg_cuvs_server` memory에 둔다.
- extension function이 IPC `STATUS` 또는 `STATS` command로 daemon stats를 조회한다.
- SQL view `pg_stat_gpu_search`가 per-index counters와 latency/fallback/cache 정보를 노출한다.

초기 지표:
- database OID, index OID, index name.
- ~~calls, success, fallback, error.~~ **(2026-06-05 정정: 부분 구현)** — 실제 노출은 `search_count`(=OK 검색)·`error_count`뿐(`src/pg_cuvs_server.c:133-134`). 별도 "calls" 합계·"success"·"fallback" 카운터는 없다. fallback은 백엔드 plan-time 결정(`src/pg_cuvs.c:932`)이라 데몬 stats에 도달하지 않아 이 view에서 구조적으로 관측 불가.
- requested k, returned k, rows returned.
- average latency, p95 latency.
- ~~GPU kernel time, IPC time, CPU recheck time.~~ **(2026-06-05 정정: 미구현)** — 데몬은 단일 wall-clock `total_latency_us`만 기록하고(`src/pg_cuvs_server.c:135`), SRF에 `gpu_kernel_us`/`ipc_us`/`cpu_recheck_us` 컬럼이 없다. latency split은 phase-record.md(Phase 2 deferral)에서 보류로 명시했고, 외부 측정은 ADR-044(nsys/perf)로 수행했다.
- VRAM cache hits/misses, reload count.
- last status, last error, last search timestamp.

**결과**:
- Phase 2 기능의 운영성과 성능을 SQL에서 확인할 수 있다.
- playbook이 log scraping에만 의존하지 않는다.
- 추후 PostgreSQL native `pgstat` integration으로 확장할 수 있다.
- **(2026-06-05 정정)** 위 "초기 지표" 중 latency split(GPU/IPC/recheck)과 fallback·success·calls 카운터는 미구현이다(상세는 해당 항목 취소선 참조). 실제 `pg_cuvs_gpu_search_stats` 컬럼은 `search_count`/`error_count`/`avg·p50·p95·p99_latency_us` 등 wall-clock 기반이며, "초기 지표"는 의도였을 뿐 일부만 구현됐다. 운영자가 view를 보고 split/fallback이 있다고 오인하지 않도록 본 정정으로 명시한다.

**대안**: daemon log만 사용. 거부 — SQL 운영자가 index별 상태와 fallback reason을 조회하기 어렵다.

---

## ADR-018 — `shared_preload_libraries = 'pg_cuvs'`로 첫 쿼리 planning 비용 제거

**날짜**: 2026-05-25

**문제**: `cagra` access method가 로드된 직후 첫 쿼리의 planning time이 ~95ms로 측정됐다. 원인은 백엔드가 cost 함수에서 pg_cuvs.so를 lazy dlopen하면서 의존성 libcuvs.so(812MB)를 처음 mmap/relocate하는 비용. pgvector(planning <1ms) 대비 100배 이상 느려 운영상 받아들이기 어렵다.

추가로 cost 함수가 `cudaGetDeviceCount`를 호출해 CUDA runtime을 lazy init(~100ms)하는 별도 비용도 있었다.

**결정**:
1. cost 함수(`cuvsamcostestimate`)에서 `cuvs_gpu_available()` 호출을 제거한다. GPU 가용성은 cost 단계가 아니라 실행 시점(데몬 IPC)에 판정한다.
2. `shared_preload_libraries = 'pg_cuvs'`를 권장 설정으로 둔다. postmaster가 시작 시 한 번 libcuvs.so를 dlopen하면, 이후 모든 백엔드는 fork로 그 매핑을 copy-on-write 상속하므로 첫 쿼리 planning에서 dlopen 비용을 내지 않는다.
3. 이 설정은 `make gpu-postinstall`(= `infra/scripts/setup/postinstall.sh`)이 idempotent하게 적용한다.
4. JIT threshold는 이 ADR의 자동 설정 범위에 포함하지 않는다. 현재 cagra query cost는 기본 `jit_above_cost`보다 낮아 JIT이 발생하지 않으며, 향후 cost model을 키운 뒤 대규모 benchmark에서 실제 JIT 발생과 latency variance를 측정한 경우에만 threshold sweep으로 결정한다.

**결과**:
- cold backend planning time: 95ms -> 0.4~0.5ms (pgvector 수준).
- PG-Strom과 동일한 패턴(무거운 GPU 라이브러리를 postmaster 시작 비용으로 amortize).
- JIT는 원인으로 확인되지 않았으므로, `jit = off` 또는 임의의 `jit_above_cost` 상향을 postinstall 기본값으로 넣지 않는다.
- 측정 확인(2026-05-25, A100): 10K×384와 1M×1536 모두 `EXPLAIN (ANALYZE)`에 `JIT:` section 미발생. 1M×1536 cold planning 0.75ms / warm 0.065ms. JIT 미조정 결정이 대규모 데이터에서도 유효함을 확인했고 threshold sweep은 수행하지 않았다.

**대안**:
- LD_PRELOAD로 libcuvs.so 강제 로드. 거부 — shared_preload_libraries가 PG 네이티브이고 _PG_init 훅까지 정상 동작.
- planner에서 lazy init 유지하고 첫 쿼리만 감수. 거부 — 운영자가 매 세션 첫 쿼리에서 95ms를 보게 되어 벤치마크/체감 품질 저하.
- 데몬이 dlopen을 대신. 거부 — planner는 백엔드 프로세스 주소공간에서 cost 함수를 호출하므로 데몬 매핑을 공유할 수 없다.
- `jit = off` 전역 적용. 보류 — 현재 문제의 원인이 아니고, 향후 분석성 workload의 JIT 이득을 막을 수 있다.
- 임의의 높은 `jit_above_cost` 자동 적용. 보류 — 값은 대규모 데이터와 현실적인 cost model에서 측정한 뒤 정해야 한다.

## ADR-019 — Durable `.tids`: versioned + checksummed header와 build/persist status 분리

**날짜**: 2026-05-25

**문제**: `.tids` sidecar는 (n_vecs, dim, metric) + TID body를 헤더 없이 저장하고, daemon startup load가 `fread` 반환값을 검사하지 않았다. rename 사이에 크래시가 나면 torn pair가 그대로 로드돼 잘못된 TID 매핑으로 검색 결과가 조용히 오염될 수 있었다. 또한 build/persist 실패가 모두 generic `CUVS_STATUS_ERROR`로 합쳐져, DDL 실패 원인을 운영자가 구분할 수 없었다.

**결정**:
1. `.tids`에 versioned + checksummed 헤더 `CuvsTidsHeader`를 둔다: `magic`(`TIDS`=0x53444954), `version`, `n_vecs`(int64), `dim`, `metric`, `body_crc32`, `reserved`. LE 전용(x86-64 데몬, `RAFT_SYSTEM_LITTLE_ENDIAN=1`).
2. `cuvs_tids_read`는 magic/version/n_vecs 범위/`reserved==0`/전체 body read/crc32를 모두 검증하고, 하나라도 실패하면 그 pair를 로드 대상에서 제외한다. `.cagra` deserialize와 `.tids` read가 둘 다 성공할 때만 resident로 등록한다.
3. IPC status를 `CUVS_STATUS_BUILD_FAILED`(GPU build/malloc 실패)와 `CUVS_STATUS_PERSIST_FAILED`(serialize/.tids/rename/fsync/registry-full)로 분리한다. `OOM_FALLBACK`/`UNAVAILABLE`은 유지.
4. `idx_tmp`의 fsync 실패를 fatal로 처리(`persist_fail`로 분기)해 durable하지 않은 `.cagra`가 commit되지 않게 한다.
5. 헤더/검증/crc32/TID encode·decode/filename parsing/status 매핑/circuit breaker를 PG·CUDA-free `src/cuvs_util.{h,c}`로 추출해, `.so`·데몬·독립 단위테스트가 같은 코드를 링크한다.

**결과**:
- crc32 + magic으로 torn/corrupt pair를 startup에서 거부(검색 오염 방지). e2e와 fault injection으로 확인.
- legacy headerless `.tids`는 magic 불일치로 거부 → pre-1.0 on-disk index는 REINDEX 필요(shipped user 없으므로 수용).
- `make test-unit` 73 assertions로 helper 검증, GPU VM에서 5개 integration 시나리오 통과.

**대안**:
- 헤더 없이 길이만으로 검증. 거부 — torn write/부분 손상을 감지 못함.
- checksum 생략하고 magic+length만. 거부 — body 손상을 못 잡음. crc32는 ~30줄, deterministic, 단위테스트 가능.
- 모든 실패를 generic ERROR로 유지. 거부 — DDL 실패 원인 구분과 운영 진단이 어렵다.

## ADR-020 — IPC `send_all`/`recv_all`는 `EINTR`을 재시도한다 (대규모 build 안전성)

**날짜**: 2026-05-25

**문제**: 1M×1536 benchmark gate run에서 데몬 journal은 `built index ... 1000000 vecs`로 성공을 기록했는데 클라이언트(`cuvs_ambuild`)는 `BUILD failed (status 1)`로 실패해 catalog를 rollback하고 6.4GB `.cagra` orphan을 남겼다. 원인: 대규모 build의 reply 수신은 백엔드가 수 분간 `recv()`를 블록하는데, `send_all`/`recv_all`이 `read/write < 0`을 무조건 치명적으로 처리해 `EINTR`(백엔드에 전달된 시그널, 예: latch SIGUSR1)에 재시도하지 않았다. 작은 build는 recv 창이 짧아 거의 안 걸리지만, 분 단위 build에서는 높은 확률로 발생한다.

**결정**: `send_all`/`recv_all`의 루프에서 `n < 0 && errno == EINTR`이면 재시도(continue)하고, `n == 0`은 peer-close로 -1을 반환한다. 두 헬퍼는 `cuvs_ipc.c`에 있어 `.so`(클라이언트)와 데몬 양쪽에 동일하게 적용된다.

**결과**:
- 수정 후 1M×1536 `CREATE INDEX`가 클라이언트에서 정상적으로 OK를 받고 end-to-end 성공(build 70.8s, p99 4.2ms).
- DDL durability 계약(데몬 성공 == DDL 성공)이 대규모 build에서도 유지된다.

**대안**:
- recv timeout만 늘림. 거부 — 타임아웃이 원인이 아니라 `EINTR`이 원인이며, 600s 안에서도 발생.
- 클라이언트에서 build 결과를 재조회(idempotent re-check). 보류 — 현재 불필요. orphan 정리/재시도 계약은 Phase 2 write-path 작업에서 함께 다룬다.

---

## ADR-021 — Phase 3F True Multi-GPU CAGRA Sharding 설계 lock

**날짜**: 2026-05-28

**문제**: Phase 3E는 index-level multi-GPU(인덱스 하나는 GPU 하나에 통째로 resident, 서로 다른 인덱스를 GPU별로 분산)까지 닫았다. 단일 logical CAGRA index가 GPU 한 장 VRAM보다 크거나 너무 hot한 경우는 3E로 해결되지 않는다.

**결정**: 단일 non-partitioned table의 단일 logical CAGRA index를 N개 shard로 분할한다. 핵심 결정:
- shard = 독립 cuVS CAGRA artifact 하나, GPU 한 장에 resident. logical index가 여러 shard/GPU를 소유. shard 하나가 여러 GPU에 걸치지 않는다.
- shard 분할 기준은 **build-order contiguous range**(global `.tids`의 `[start,end)`). vector-clustering 기반 assignment는 recall/cost trade-off가 커서 follow-up.
- shard count는 **explicit `cuvs.shard_count=N` GUC**로 결정. 기본값 `0`/`1`은 기존 unsharded 경로를 byte-identical하게 유지하고, `N>=2`일 때만 sharding 활성화. auto VRAM-기반 split은 follow-up.
- search는 logical index당 IPC 한 번 유지. 데몬이 shard별 CAGRA search를 실행하고 metric-aware comparator로 global top-k를 merge해 기존 reply format을 반환. MVP는 **sequential fanout**(기존 `g_index_mutex` 직렬화 모델 유지), parallel fanout은 follow-up.
- **fail-closed**: shard 하나라도 missing/corrupt/reload 실패면 partial ANN result를 절대 반환하지 않는다. SELECT는 CPU fallback, DDL/REINDEX는 ERROR.
- durable DDL은 all-or-nothing: 모든 shard `.cagra.tmp` + global `.tids.tmp` + `.shards.tmp`를 fsync한 뒤 rename하고, `.shards` manifest rename을 마지막 commit marker로 삼는다. manifest가 없거나 shard/checksum이 안 맞으면 logical sharded index를 load하지 않는다.
- delta/tombstone은 global `.tids` CRC와 global TID 기준을 유지한다. 1차 구현은 backend CPU delta merge fallback을 그대로 쓰고(데몬은 sharded reply에 `delta_merged=0`), daemon-side shard-aware GPU delta cache는 follow-up.

**결과**:
- artifact: legacy unsharded는 `<db>_<idx>.cagra` + `.tids` 유지. sharded는 global `.tids` + `.shards` manifest + `<db>_<idx>.s%03u.cagra`.
- 새 관측 view `pg_stat_gpu_shards`(shard별 GPU/resident/stats)와 `pg_stat_gpu_search`의 `shard_count` 컬럼 추가.
- 구현/검증은 3F-0(design lock) → 3F-5(SW MVP, 단일 GPU VM 검증 가능) → 3F-6(2x A100 hardware acceptance)까지 sub-phase로 끊고, 3F-6 통과를 Phase 3F 완료 기준으로 본다.

**대안**:
- cuVS `cuvs::neighbors::mg` SHARDED 모드 직접 사용. 보류 — 기존 daemon의 per-device pool/placement/eviction/delta/tombstone 계층과의 통합 비용이 크고, artifact durability 계약을 그대로 재사용하려면 shard = 독립 CAGRA artifact 모델이 더 단순.
- PostgreSQL partitioning recipe(3E-3)로 대체. 거부 — 그건 multiple physical index의 integration recipe이고, 3F는 단일 logical index의 internal sharding으로 사용자 DDL surface를 바꾸지 않는 것이 목표.

## ADR-022 — Phase 3G True Sharding 최적화/제품화 (Core) 설계 lock

**날짜**: 2026-05-28

**문제**: Phase 3F는 단일 logical CAGRA index의 multi-GPU sharding을 correctness/durability/fail-closed까지 닫았지만, 세 가지가 운영 품질을 막는다. (1) `handle_search`가 fanout 전체를 `g_index_mutex` 아래에서 직렬 실행하므로 query latency가 `sum(shard_i)`이고 동시 query도 GPU dispatch에서 직렬화된다. (2) shard count가 수동(`cuvs.shard_count=N`)이라 운영자가 VRAM sizing을 직접 계산해야 한다. (3) shard별 search가 `k`만 가져와서 shard 수가 늘면 recall 방어 수단이 없다.

**결정**: 3G의 본범위를 **Core productization** 세 항목으로 고정한다.
- **parallel fanout**: shard별 search를 thread로 동시 dispatch하고 기존 `delta_cand_cmp` merge를 재사용한다. 1단계는 mutex를 쥔 채 within-query 병렬(`sum -> max(shard_i)`), 2단계는 GPU dispatch 구간만 mutex 밖에서 실행하는 **lock-free window**로 cross-query 동시성까지 연다. lock-free window는 **safe-by-construction**으로 설계한다: mutex 안에서 shard descriptor(handle/gpu/tid_offset/n_vecs) + `tids` 포인터 + metric을 스냅샷하고, mutex를 풀고 parallel dispatch + join한 뒤, 다시 lock을 잡고 `(db_oid,index_oid)`로 entry를 **re-find**해서 counters/merge/stats만 갱신한다(`evict_lru`가 `g_indexes[]`를 value로 compaction해 struct를 이동시킬 수 있으므로 unlock 이후 `IndexEntry*`는 재사용하지 않는다). g_merge_metric 글로벌을 쓰는 collect+qsort merge는 re-lock 구간에서 수행해 직렬성을 유지한다(GPU dispatch만 병렬). inflight refcount/deferred-free는 **도입하지 않는다** — 현재 지원 workload에서 방어할 실제 race가 없기 때문이다(아래 불변식 참조). `cuvs.parallel_fanout`(bool, default on) per-query 토글로 A/B 및 kill switch를 제공한다.
- **lock-free 안전성 불변식(필수 유지)**: (1) sharded entry는 `gpu_device_id=0xFFFFFFFF`로 LRU eviction에서 제외되어 `evict_lru`/free 경로의 대상이 되지 않는다. (2) shard handle과 `tids` 메모리는 search snapshot 이후 free되지 않는다 — 이를 free하는 경로(REINDEX/DROP)는 PostgreSQL `AccessExclusiveLock`으로 동시 search와 직렬화되고, eviction은 (1)로 배제된다. 이 두 전제가 깨지는 future feature(sharded eviction, online shard replacement, lock-free/CONCURRENTLY REINDEX 지원 등)가 들어오면 **inflight refcount + drain(또는 deferred-free)을 반드시 재도입**해야 lock-free window가 안전하다.
- **auto VRAM-based shard count**: `cuvs.shard_count=0`을 **auto**로 정의한다. 데몬이 per-GPU budget과 `estimate_vram_bytes()` 기준으로 derive하되, **한 GPU에 들어가면 1(unsharded)로 resolve**하므로 작은 index의 기존 동작은 byte-identical하게 유지된다. `1`은 강제 unsharded, `N>=2`는 강제 N(3F 동작). 순수 helper `cuvs_auto_shard_count()`를 `cuvs_util`에 두어 CUDA 없이 unit-test한다.
- **`cuvs.shard_overfetch`**(int, default 0): shard별 요청 `k + overfetch`, global merge는 top-k 유지. default 0은 3F 동작 byte-identical, 운영자가 scale에서 recall을 위해 올린다.

**HW gate**: 3F-6과 동일하게 단일 GPU SW 검증 후 **2x A100 한 번의 유료 run**으로 닫는다 — parallel latency < sequential, recall preserved, shard placement/counter 확인, fail-closed 유지, VM stop + 비용 보고까지가 3G 완료 기준.

**결과**:
- 새 GUC `cuvs.parallel_fanout`, `cuvs.shard_overfetch`. `cuvs.shard_count=0`의 의미가 unsharded→auto로 바뀌는 것이 유일한 default-semantics 변경이며, 작은 index는 여전히 1로 resolve된다.
- `CuvsCmdFrame`에 SEARCH용 `shard_overfetch`/`parallel_fanout` 필드 추가(extension+daemon lockstep rebuild). 관측은 기존 `pg_stat_gpu_search` p50/p95/p99 + `shard_count`로 충분, 새 스키마 없음.
- 구현/검증은 3G-0(design lock) → 3G-1(parallel fanout) → 3G-2(auto count) → 3G-3(overfetch) → 3G-4(SW 검증) → 3G-5(2x A100 acceptance)로 끊고, 3G-5 통과를 Phase 3G 완료 기준으로 본다.

**follow-up으로 분리(3G 범위 밖)**:
- daemon-side shard-aware GPU delta cache(기존 Phase 3B `refresh_delta_cache`/`cuvs_bf_search` GPU delta path를 fanout merge에 통합; 현재 sharded는 `delta_merged=0`로 backend CPU merge에 위임).
- object-snapshot manifest extension(3C `CuvsManifest`/`cuvs_objstore`를 `.shards` + per-shard `.sNNN.cagra`까지 확장).
- vector-clustering shard assignment, degraded partial-recall opt-in(아니면 fail-closed-only 유지).

**대안**:
- 한 번에 full 3G(7개 항목 전부). 거부 — clustering은 recall 실험 성격이라 shippable latency win(parallel fanout)을 지연시킨다. correctness/latency를 먼저 닫고 delta-cache/snapshot은 그 구조 위에 붙인다.
- parallel fanout을 mutex를 쥔 채 within-query 병렬로만 구현. 보류 — cross-query 직렬화라는 핵심 병목을 못 풀기 때문에 lock-free window(2단계)까지 간다.
- lock-free window에 inflight refcount + cond-wait drain 추가(원안). 거부 — sharded non-evictable + REINDEX의 PG AccessExclusiveLock 직렬화로 free-during-search race가 지원 workload에서 발생하지 않으므로, 그 machinery는 불가능한 시나리오를 방어하는 over-engineering이고 cond-wait 중 entry 이동 같은 새 동시성 버그를 들여온다. safe-by-construction(스냅샷 + oid re-find) + 불변식 문서화로 대체한다.

## ADR-023 — Phase 3G.1 sharded index DROP cleanup (daemon free + artifact unlink)

**날짜**: 2026-05-28

**문제**: 3G-5 acceptance에서 드러난 누수 — `DROP INDEX`가 데몬에 아무 신호도 보내지 않는다. sharded index는 non-evictable(`gpu_device_id=0xFFFFFFFF`, `find_lru_index`가 skip)이라 DROP 후에도 GPU VRAM에 resident로 남고, on-disk artifact(`.cagra/.tids/.shards/.sNNN.cagra/.delta/.tombstone`)도 `cuvs.index_dir`에 그대로 남아 데몬 재시작 시 dropped index를 zombie로 reload한다. 3G-5에서 dead index가 per-GPU budget을 채워 새 sharded build를 막았다. REINDEX는 이미 정리된다(handle_build existing-entry 경로).

**결정**: DROP commit 시점에 데몬에 통지해 logical index를 VRAM에서 free하고 artifact를 unlink한다.
- **DROP-notify only**. sharded eviction(VRAM pressure 회수)은 제외 — sharded를 evictable로 만들면 3G-1 lock-free search invariant이 깨져 ADR-022가 버린 inflight refcount/deferred-free를 재도입해야 하므로 3G.1b로 분리한다.
- **commit 시점 발사**: backend `object_access_hook`이 cagra index의 `OAT_DROP`을 수집하고, `XACT_EVENT_COMMIT` 콜백에서만 `cuvs_ipc_drop`을 보낸다. drop 시점에 보내면 `BEGIN; DROP INDEX; ROLLBACK;`이 살아있는 index의 artifact를 파괴하므로 금지.
- **DROP은 데몬이 죽어도 실패하지 않는다**: `cuvs_ipc_drop`은 best-effort, 실패 시 backend가 `WARNING`만 남기고 PG DROP은 commit된다. 데몬-down 시 잔존 artifact는 restart/playbook으로 정리.
- 데몬 `handle_drop`은 AccessExclusiveLock 보장(해당 index에 in-flight search 없음) 하에 `g_index_mutex`로 즉시 free + registry compact + 모든 sidecar unlink. inflight guard 불필요.

**결과**:
- 새 IPC op `CUVS_OP_DROP_INDEX`(7) + `cuvs_ipc_drop`(mark_stale mirror). backend `object_access_hook` + `XACT_EVENT_COMMIT` 콜백. 데몬 `handle_drop`.
- 검증: DROP 후 `pg_stat_gpu_shards` 0 rows + VRAM 회수 + restart 후 zombie 없음 + 데몬-down DROP도 성공(WARNING). **(주의: "restart 후 zombie 없음"은 데몬-up DROP 한정 — artifact가 unlink됐기 때문. 데몬-down DROP은 아래 한계 참조.)**
- 알려진 한계:
  - **미커밋 DROP (안전)**: `BEGIN; DROP INDEX;` 후 커밋하지 않으면 daemon에 아무것도 전송되지 않는다. `cuvs_ipc_drop`은 `XACT_EVENT_COMMIT`에서만 발사되므로 ROLLBACK 시 artifact는 그대로 보존된다.
  - ~~**rolled-back SAVEPOINT 내 DROP (잠재적 오삭제)**~~ **해소됨 (2026-06-07, ADR-060)**: `SAVEPOINT s; DROP INDEX; ROLLBACK TO s; COMMIT;`에서 살아있는 인덱스의 GPU artifact가 조기 삭제되던 문제 — `cuvs_pending_drops`를 `(Oid, SubTransactionId)` 태깅 + `RegisterSubXactCallback`(ABORT_SUB 폐기 / COMMIT_SUB reparent)으로 해결. 롤백된 subxact의 drop은 통지되지 않는다. `drop_subxact` 회귀 테스트 + installcheck 17/17.
  - `DROP EXTENSION CASCADE`가 AM을 먼저 drop하면 `get_am_oid`가 Invalid → 해당 통지 누락(restart/playbook).
- **알려진 한계 (orphan artifact 누수, 2026-06-05 4-preflight 세션에서 실측 확인 — ADR-046에서 해결 설계)**:
  - **데몬-down 중 DROP INDEX/TABLE**: `cuvs_ipc_drop`이 `status 4`(UNAVAILABLE)로 실패, PG DROP은 commit되지만 artifact 잔존. HINT는 "재시작 시까지 잔존"이라 하나 **재시작이 정리하지 않고 오히려 좀비로 재로드**한다(ADR-009 정정 참조).
  - **DROP DATABASE (데몬-up이어도)**: `object_access_hook`은 DROP을 실행하는 백엔드에서만 발화하는데, DROP DATABASE는 다른 DB에서 실행되어 대상 DB 내부 cagra 인덱스의 OAT_DROP을 보지 못한다 → per-index 통지 없음, 전부 orphan. (세션 시작 시 발견된 `<dropped_db_oid>_*` artifact의 정체.)
  - **재시작 시 좀비 재로드**: `startup_load_indexes`가 카탈로그 대조 없이 모든 artifact를 로드하므로, 위 orphan들이 VRAM에 좀비로 적재되고 다음 SIGTERM에서 다시 디스크에 저장되어 누수가 영속화된다. 실측: 디스크 23GB orphan + 데몬 시작 시 dropped-DB 인덱스(500000 vecs, ~1983MB VRAM) 적재.
  - **현 완화책(수동)**: 데몬 정지 → 카탈로그에 없는 `<db>_<idx>.*` 삭제 → 데몬 시작. (`sudo rm glob`은 0700 디렉터리에서 ubuntu 권한 글로브 확장 실패하므로 `sudo find ... -delete` 사용.)

**3G.1b로 분리(eviction policy lock)**: sharded eviction = logical-index whole-unit(`free_index_shards`), per-shard 아님. eviction은 save_index 스킵(derived artifact durable), dirty/pending 시 fail-closed. `evict_lru`/`find_lru_index`는 `inflight>0` sharded를 skip. 구현 시 ADR-022 invariant를 갱신(sharded evictable + inflight 재도입).

**대안**:
- whole-index eviction을 3G.1에 포함. 보류 — inflight machinery 재도입 비용/리스크가 크고, 관측된 누수(dropped index 누적)는 DROP-notify만으로 해결된다. live-sharded VRAM pressure는 budget/sizing으로 대응.
- DROP을 drop-time(commit 아님)에 통지. 거부 — rollback 시 살아있는 index artifact 파괴.

## ADR-024 — Phase 3G.2/3G.3/3G.4 sharded snapshot · delta cache · eviction

**날짜**: 2026-05-28

**결정(3G.2 — sharded object snapshot/warmup)**: 단일 immutable artifact set(`.tids` + `.shards` + N `.sNNN.cagra`)을 GCS에 snapshot한다. `CuvsManifest`에 `shard_count` + `.shards` 파일의 sha256/size를 추가하고, per-shard `.cagra` 무결성은 GCS manifest가 아니라 **load 시점에 `.shards` manifest의 `artifact_crc32`로 검증**(fail-closed)한다. `cuvs_objstore_upload_sharded`가 build 후 detached로 업로드, `cuvs_objstore_download`가 manifest의 `shard_count`로 분기해 전 shard를 받고 `.tids`/`.shards` SHA를 검증한 뒤 atomically 기록한다. warmup은 기존 atomic `load_index_sharded`(전 shard deserialize 성공 후에만 등록) 덕에 partial-hot이 query에 노출되지 않는다. corrupt/missing shard·heap relfilenode mismatch는 fail-closed. `.delta`/`.tombstone`/`.stale`은 snapshot에서 제외(파생/휘발 상태).

**결정(3G.3 — shard-aware GPU delta cache)**: 글로벌 `.delta`(논리 index당 하나)를 데몬 GPU brute-force cache로 올려 sharded fanout merge에 합친다. delta cache는 단일 GPU에 있어야 하므로 sharded는 **shard 0의 GPU**(`delta_gpu_of`)에 둔다. base shard fanout은 lock-free로 두고, delta refresh+search+merge는 re-lock 구간에서 수행(작아서 직렬화 비용 무시 가능). delta cache가 살아있으면 `delta_merged=1`로 데몬이 GPU 병합, 없으면(VRAM 부족/corrupt/generation mismatch) `delta_merged=0`으로 **backend CPU delta merge fallback** 유지 → 항상 정합.

**결정(3G.4 — sharded whole-unit eviction)**: sharded logical index를 VRAM pressure에서 **whole-unit으로 evict**한다(`free_index_shards`로 전 shard + `.tids` + delta cache 해제, `save_index` 스킵 — 모든 artifact가 이미 durable). `find_lru_index`/`evict_lru`가 sharded entry(어느 shard든 해당 device에 있으면)를 후보로 삼되, **`IndexEntry.inflight>0`이면 제외**한다. 3G-1 lock-free fanout은 snapshot 직전 `inflight++`, re-lock 직후 `inflight--`로 보호 — eviction이 in-flight search의 shard handle을 free하지 못한다(ADR-022가 예고한 inflight 재도입). dirty/pending 비durable 상태가 없으므로(전부 디스크) 추가 fail-closed 체크 불요.

**결과**: `CuvsManifest` 확장 + `cuvs_objstore_upload_sharded`; `delta_gpu_of` + sharded fanout delta 병합; `IndexEntry.inflight` + sharded-aware LRU. 검증: 단일 GPU integration Scenario 22(sharded delta=gpu, CPU exact 일치)·23(sharded whole-unit eviction + manifest reload). 3G.2의 GCS transfer round-trip은 bucket이 없어 자동 검증 불가(3C/3D와 동일 상태) — compile + no-regression + download 후 load 경로(Scenario 19)로 커버.

**대안**: delta cache를 shard별로 두기. 거부 — `.delta`는 글로벌 generation(전체 `.tids` CRC) 기준이라 논리 index당 하나가 자연스럽고, shard별 분할은 TID 매핑/정합 복잡도만 키운다. eviction에 deferred-free(cond-wait). 거부 — inflight>0 victim을 단순 skip하면 충분(eviction은 best-effort)하고 cond-wait의 entry-이동 위험을 피한다.

---

## ADR-025 — 50M×384 Competitive Benchmark 결과 및 pg_cuvs 포지셔닝

**날짜**: 2026-05-30~31

**결과 요약** (bench/results/competitive.csv, design/benchmarks/crossover-methodology.md §12):

| engine | build_s | p50_us | QPS | recall@10 |
|---|---|---|---|---|
| diskann (2GB cache) | TIMEOUT (>5h) | NA | NA | NA |
| hnsw (64GB) | 21,879 | 12,985 | 546 | 미측정 |
| vchordrq (8192 lists) | 5,784 | 49,101 | 152 | **0.9991** (probes=5) |
| cagra (shard=4) | FAILED | NA | NA | NA |

**CAGRA 실패 원인**: 50M×384×float32 = 73.24 GiB 원시 데이터 + 빌드 워크스페이스가 2×A100-40GB (80 GB VRAM)을 초과. shard_count=2(25M/shard=38.4 GB) 및 shard_count=4 모두 실패. A100-80GB ×2 이상 필요.

**발견한 버그**: `pg_cuvs_server` 서비스 파일에 `--max-vram-mb 128` (128 MB 제한) 설정이 있었음. 40000으로 수정 (commit `bench/` 관련 커밋 참조).

**GT 버그**: `gt_faiss.py --regen`의 GBATCH=1M이 `load_binary.py --batch 50000`과 다른 RNG 시퀀스를 생성 → recall=0. GBATCH=50000으로 수정 (commit `6a74863`).

**결정**: pg_cuvs는 **GPU hot tier** 포지셔닝으로 고정한다.

```text
N <~ 10K                     → pgvector HNSW (CPU, latency 압도)
N >~ 100K or dim >= 1536     → pg_cuvs CAGRA (latency 8-12×, build 9-36×)
50M×384 (float32)            → pg_cuvs 하드웨어 한계 (A100-40GB×2 부족)
N = 50M, CPU only            → HNSW 실용적(p50=13ms, QPS=546),
                                vchordrq 빌드 빠르나 search 느림(p50=49ms, QPS=152)
DiskANN 2GB cache @ 50M      → 실용 불가 (캐시 0.9%에서 full)
```

**참조**: `crossover-methodology.md` §11(1M pilot), §12(50M competitive).

---

## ADR-026 — Phase 3B go/no-go: GPU hot tier only 포지셔닝

**날짜**: 2026-05-31

**배경**: Phase 3B spike 결과 (design/spikes/3b-diskann-spike.md):
- cuVS Vamana in-memory: product path 아님 (upstream API 불안정)
- cuVS Vamana → PQFlash disk: cuVS 26.04 기준 NO-GO
- native NVMe cold tier: MS DiskANN native path 또는 자체 serializer 필요, 개발 비용 큼

**50M competitive benchmark 추가 근거**:
- DiskANN은 50M×2GB에서 완전히 실패 — NVMe cold tier의 실용 스케일은 1B+ 이상
- 50M 수준은 HNSW가 CPU로 충분히 커버 (p50=13ms)
- DiskANN이 필요한 순간은 RAM에도 들어가지 않는 1B+ 규모 (현재 target 밖)

**결정**:
- **3B 구현 중단**: 새 기능 추가 없음
- **포지셔닝 확정**: pg_cuvs = "GPU VRAM에 들어가는 hot vector workload" 전담
- **문서화로 마무리**: spikes/3b-diskann-decision.md에 go/no-go 결론 명시
- **추후 재검토 조건**: VRAM 128GB+ 환경에서 100M+ 스케일 요구가 생길 때

**대안**: 3B 계속 구현. 거부 — 현재 가치 입증과 제품화가 우선이며, 1B+ 스케일 수요가 확인되기 전에 NVMe cold tier에 투자하는 것은 시기상조.

---

## ADR-027 — 다음 우선순위: Cost model → Ops → Release

**날짜**: 2026-05-31

**배경**: Phase 3A-G 기능 구현 완료. 남은 핵심 가치는 "언제 쓰면 좋은지", "planner가 맞게 고르는지", "남이 설치 가능한지"에 있다.

**결정**: 신규 기능 추가 금지. 다음 순서로 집중한다.

```
1. Competitive baseline 마무리 (crossover-methodology.md Cell B 완료, Cell C 선택적)
2. Cost model recalibration — benchmark 결과 → planner 파라미터 연결
   반영 대상: N, dim, cuvs.k, shard_count, parallel_fanout, shard_overfetch,
              delta rows, warm/cold/reload state, CPU baseline crossover
3. Phase 3B go/no-go 문서화 (ADR-026, 별도 doc)
4. 3H-full operational playbooks — sizing guide, when-to-use, GCS, runbook
5. Release hardening — clean install, compat matrix, known limitations, README
```

**근거**:
- 현재 benchmark 결과를 cost model에 연결하지 않으면 planner가 틀린 선택을 할 수 있음
- 설치 재현성이 없으면 외부 사용자가 pg_cuvs를 평가할 수 없음
- 기능 > 제품화 순서는 현재 단계에서 역전

**Cell C (1M×384 pgvectorscale/VectorChord Pareto sweep) 처리**:
- §11에 1M×384 HNSW vs CAGRA가 이미 있음
- pgvectorscale/VectorChord 추가는 선택적 — cost model 입력에 필요한 경우에만 진행
- 지금 당장 필수 아님

---

## ADR-028 — Cost model calibration: 실측 기반 상수 검증

**날짜**: 2026-05-31

**배경**: ADR-027에서 "benchmark 결과를 cost model에 연결"을 우선순위로 설정.
`cuvsamcostestimate()`의 세 상수(STARTUP/K/ROWS)가 실측 latency와 정합하는지 검증.

**실측 데이터** (bench/results/pilot.csv, dim=384, k=10):

| N | CAGRA p50 | HNSW p50 | seqscan 추정 | planner 결정 |
|---|---|---|---|---|
| 1K | 871us | 224us | ~100us | seqscan [OK] |
| 10K | 1146us | 865us | ~800us | CAGRA (tied) |
| 100K | 1228us | 8232us | ~7700us | CAGRA 6.3x [OK] |
| 1M | 1196us | 13700us | ~77000us | CAGRA 64x [OK] |

**Planner crossover 계산** (dim=384, seq_page_cost=1.0):

```
seqscan_cost ~ N * (16 + dim*4) / 8192 = N * 0.189   (dim=384)
CAGRA_cost   = 1000 + 0.5*k + 0.00001*N = 1005 + tiny
Crossover N  ~ 1005 / 0.189 ~ 5300 rows
```

즉, planner는 N > ~5300에서 CAGRA를 선택. 실측에서 N=10K 이상에서 CAGRA가 seqscan보다 빠름 — 모델이 보수적으로 5K로 설정하는 것은 적절 (N=1K-5K에서 CAGRA IPC overhead가 seqscan보다 큼).

**상수 검증 결과**:

- **STARTUP=1000**: cold CUDA init ~100ms (0.1ms/unit 기준) 모델링. warm-path IPC ~0.5ms이지만 planner가 warm/cold를 구분할 수 없음. 보수적 선택이 올바름.
- **K_COST=0.5**: k=10 기준 5 units — STARTUP 대비 무시 가능. 구조 유지.
- **ROWS_COST=0.00001**: N=1K→1M에서 p50이 871us→1196us(1.37x)로 거의 N-독립. 0.00001×N = N=1M에서 10 units (STARTUP 대비 1% 수준). 올바름.

**dim 스케일링**: dim=384→1536에서 CAGRA p50이 1228us→1605us(1.31x)로 mild. 반면 seqscan은 row 크기가 4x → pages 4x → cost 4x로 자동 반영됨. 별도 dim term 불필요.

**결정**: 상수값 변경 없음. 실측과 정합함이 확인됨. 주석 블록을 calibration rationale로 갱신 (`src/pg_cuvs.c` cost model 섹션).

**대안**: STARTUP을 warm-path 기준(~50)으로 낮춤. 거부 — cold-start 첫 쿼리에서 planner가 CAGRA를 잘못 선택하게 되며, N=1K-5K에서 GPU overhead가 seqscan보다 큰 구간을 커버 못 함.

---

## ADR-029 — Phase 3I 포지셔닝: GPU Build Accelerator for pgvector HNSW

**날짜**: 2026-06-01

**배경**: Phase 3I에서 `pg_cuvs_import_hnsw(cagra_oid, hnsw_oid)`를 구현. GPU로 CAGRA를 빌드하고 pgvector HNSW 포맷으로 변환 후 임포트.

**실측 (2026-06-01, A100-40GB, dim=384)**:

| N | GPU total (CAGRA+import) | pgvector native | speedup |
|---|--------------------------|-----------------|---------|
| 10K | 0.5s | 1.3s | 2.6x |
| 100K | 4.7s | 74.7s | **15.8x** |
| 1M | 66.3s | 918.3s | **13.9x** |

**결정**: Phase 3I를 "GPU Build Accelerator" 포지션으로 확정.

운영 가정:
- 온프렘/프라이빗 RAG 배포에서는 embedding model serving, reranker, batch embedding을 위해
  이미 GPU 서버 또는 GPU 리소스 풀이 존재하는 경우가 많다.
- 해당 GPU는 벡터 DB와 같은 랙/클러스터에 있거나, 최소한 대용량 embedding 배치와 같은
  데이터 경로 가까이에 배치될 가능성이 높다.
- 이 환경에서 GPU를 검색 서빙에 상시 묶어두는 대신, 시간이 많이 드는 인덱스 빌드/재빌드
  작업에만 빌려 쓰고, 검색은 기존 PostgreSQL/pgvector HNSW 경로로 유지하는 것이
  운영상 훨씬 낮은 도입 장벽을 가진다.

포지셔닝:
- GPU VRAM 충분: pg_cuvs CAGRA GPU 서치 (기존 경로)
- VRAM 부족 또는 GPU-less 환경: **CAGRA build + import_hnsw → pgvector HNSW 서치**
- CPU-only 환경 + 속도 불필요: pgvector HNSW native

제품 메시지:
- pg_cuvs는 pgvector를 대체하지 않고, pgvector HNSW 인덱스 빌드를 GPU로 가속하는
  선택지를 제공한다.
- 애플리케이션 쿼리, PostgreSQL 권한/백업/복구, pgvector HNSW 검색 경로는 그대로 둔다.
- GPU 장애 또는 GPU 리소스 회수는 검색 서빙 장애로 직결되지 않는다. GPU는 build job의
  가속 자원이며, 결과물은 CPU에서 서빙 가능한 pgvector HNSW index다.
- embedding serving GPU와 vector indexing GPU를 같은 리소스 풀에서 스케줄링할 수 있어,
  야간/배치 reindex 같은 운영 패턴에 잘 맞는다.

**안전성 (ADR-029 확인 범위)**:
- WAL crash-safe: `log_newpage_buffer` full-page image
- 재시작 후 정상 동작 검증 (bench/legacy/test_3i_restart.sh)
- VACUUM / REINDEX 정상 동작 확인
- 타겟 검증: non-HNSW 거부, dim/metric mismatch 거부
- pgvector 버전: 0.5.0+ (HNSW_VERSION=1, stable 2023-08~)

**한계**:
- pgvector HNSW 페이지 포맷 하드코딩 → pgvector major-version 변경 시 업데이트 필요
- "offline import only" — import 중 동시 쿼리 차단 (ExclusiveLock)
- 대형 데이터(1B+)에서 import 시간 미측정

---

## ADR-030 — MIG(Multi-Instance GPU) 지원: 검증 완료

**날짜**: 2026-06-01

**배경**: A100에서 MIG로 GPU를 분할하면 MIG 인스턴스가 별도 CUDA device로 노출된다. pg_cuvs 코드 변경 없이 동작하는지 검증.

**검증 결과 (bench/legacy/test_mig.sh, 2026-06-01)**:

| 시나리오 | 설정 | 결과 |
|---|---|---|
| 단일 MIG (3g.20gb=20GB) | shard_count=1, N=50K | **PASS** — CAGRA build+search 정상 |
| 멀티 MIG (1g.5gb×3=5GB each) | shard_count=3, N=30K | **PASS** — 3개 MIG device에 sharding 정상 |

**핵심 발견**:
- MIG 인스턴스가 별도 CUDA device로 노출되므로 `CUDA_VISIBLE_DEVICES=MIG-uuid` 설정만으로 동작
- `cuvs_detect_gpus()`가 MIG 인스턴스를 올바르게 열거 (각 5GB/20GB VRAM 인식)
- `cuvs.shard_count=3`으로 3개 MIG 인스턴스에 분산 → 결과 정합성 확인

**운영 참고**:
- GCP A100 VM에서 MIG 활성화는 reboot 필요 (nvidia-smi --gpu-reset 미지원)
- 활성화 순서: `--setup` (pending + reboot) → `--test` → `--teardown` (reboot)
- MIG로 GPU를 세분화해 여러 pg_cuvs 인스턴스가 하나의 물리 GPU를 공유 가능

**결정**: pg_cuvs는 MIG를 별도 코드 없이 지원. 운영 가이드에 MIG 설정 예시 추가 예정.

---

## ADR-031 — GPU 자원 파라미터 튜닝: 실측 가이드

**날짜**: 2026-06-01

**배경**: `max_vram_mb`, `shard_count`, `cuvs_k`, `parallel_fanout` 파라미터가 성능에 미치는 영향을 실측. VM: A100-40GB × 2, N=100K, dim=384, k=10, GPU=1.

**실측 결과 (bench/results/gpu_resources_bench.csv)**:

| 파라미터 | 값 | p50 (us) | recall@10 | 핵심 발견 |
|---|---|---|---|---|
| max_vram_mb | 40000 (기본) | 1214 | 0.792 | 기준선 |
| max_vram_mb | 2048 (제한) | 1215 | 0.802 | 100K×384≈750MB → 2GB 한도 미초과, 성능 동일 |
| shard_count | 1 | 1224 | 0.816 | 단일 GPU |
| shard_count | 2 | 2075 | 0.924 | shard merge 오버헤드 +70% latency, recall +13% |
| cuvs_k | 10 | 1207 | 0.620 | candidate 부족 → recall 저하 |
| cuvs_k | 100 | 1333 | 0.798 | 기본값, 균형 |
| cuvs_k | 200 | 1352 | 0.916 | latency +12%, recall +15% → 고정밀 요건에 적합 |
| parallel_fanout | 0 (sequential) | 1936 | 0.924 | N=100K 소규모 shard: sequential이 더 빠름 |
| parallel_fanout | 1 (parallel) | 2298 | 0.922 | 스레딩 오버헤드 > 병렬 이득 (소규모) |

**결정 가이드**:
- `max_vram_mb`: 인덱스(corpus + graph ≈ 4×corpus)가 한도 이내면 성능 영향 없음
- `shard_count=2`: latency +70%를 감수할 때만 사용 (VRAM 초과 시 자동 사용)
- `cuvs_k=200`: 높은 recall이 필요한 워크로드에 권장 (latency 비용 소)
- `parallel_fanout=0`: 소규모 인덱스(N<1M)에서 sequential이 효율적

**주의**: `parallel_fanout=1`이 유리한 구간은 shard당 N이 충분히 커서 스레딩 오버헤드를 상쇄할 때 (N>5M 예상). 소규모에서는 default off를 고려.

---

## ADR-031b — import_hnsw AccessExclusiveLock 수정 (correctness)

**날짜**: 2026-06-01  
**상태**: 결정됨 (버그 수정)

### 문제

`pg_cuvs_import_hnsw`가 target HNSW를 `ExclusiveLock`으로 열었다. `ExclusiveLock`은 `AccessShareLock`(인덱스 스캔이 잡는 락)과 충돌하지 않으므로, truncate + 페이지 재작성 도중 concurrent SELECT가 반쯤 지워진 페이지를 읽을 수 있었다.

### 결정

`index_open(hnsw_oid, AccessExclusiveLock)`으로 변경. REINDEX와 동일한 수준으로 import 완료까지 모든 concurrent access를 블록.

### 영향

- import는 offline DDL (이미 문서화)
- 기존 테스트의 `WARNING: you don't own a lock of type ExclusiveLock` 제거됨
- 변경 파일: `src/hnsw_export.c`

---

## ADR-032 — HNSW 사이드카 직렬화 조건부화

**날짜**: 2026-06-01  
**상태**: 결정됨

### 배경

`from_cagra()` CPU 직렬화(~30s @ 1M×1024)가 모든 CAGRA 빌드에 무조건 실행됐다.
CAGRA-search만 사용하는 사용자도 30s 패널티를 받는다.

### 결정

BUILD IPC 프레임에 `use_cpu_hnsw` 플래그를 추가하고, 데몬은 이 값이 1일 때만 `.hnsw` 사이드카를 직렬화한다. 백엔드는 `cuvs_cpu_hnsw_fallback` GUC 값을 전달한다.

### 영향

- CAGRA-only 빌드: 사이드카 생략 → ~30s 절감
- 3I import 경로: `SET cuvs.cpu_hnsw_fallback = on` 후 CREATE INDEX 필요
- **버그 수정 포함**: `cuvs_ipc_build()`에 `use_cpu_hnsw` 파라미터 미전달 버그 수정 (BUILD 명령이 항상 0 전달 → 사이드카 미생성)
- 변경 파일: `src/cuvs_ipc.c`, `src/cuvs_ipc.h`, `src/pg_cuvs.c`, `src/pg_cuvs_server.c`

---

## ADR-033 — UNLOGGED 인덱스 타겟 지원

**날짜**: 2026-06-01  
**상태**: 결정됨

### 배경

`pg_cuvs_import_hnsw`는 페이지마다 `log_newpage_buffer(buf, true)`를 호출해 full-page WAL을 기록한다. 1M×1024 인덱스(~8GB) 기준 WAL 기록이 ~28s를 차지한다.

### 결정

타겟 HNSW 인덱스의 `relpersistence`를 syscache에서 확인하고, UNLOGGED(`RELPERSISTENCE_UNLOGGED`)이면 `log_newpage_buffer` 호출을 생략한다. UNLOGGED 시 NOTICE 메시지 출력.

### 트레이드오프

- LOGGED (기본): crash-safe, WAL 기록, ~57s
- UNLOGGED: crash 시 인덱스 손실, WAL 없음, ~28s
- 기본 경로 동작 완전 보존 (opt-in)
- 변경 파일: `src/hnsw_export.c`, `sql/pg_cuvs--0.1.0.sql`

---

## ADR-036 — Phase 3J: pg_cuvs_import_cagra (직접 변환)

**날짜**: 2026-06-01  
**상태**: 결정됨 + 실측 완료

### 배경

`pg_cuvs_import_hnsw`는 hnswlib 중간 포맷(`.hnsw` 파일)을 경유한다:
```
CAGRA → from_cagra() (~30s) → .hnsw 파일 → 파싱 → pgvector pages (~57s)
```
`from_cagra()`를 제거하고 CAGRA adjacency list를 IPC로 직접 pgvector 페이지로 변환한다.

### 결정

새 SQL 함수 `pg_cuvs_import_cagra(cagra_oid, hnsw_oid)`를 `pg_cuvs_import_hnsw`와 동등한 옵션으로 제공:
- 새 IPC 명령 `CUVS_OP_EXPORT_ADJACENCY`: 데몬이 GPU adjacency + 벡터 → shared memory
- CAGRA 그래프를 pgvector HNSW 포맷에 **NSW(flat)** 구조로 직접 기록
  - 모든 노드 level 0, HNSW 계층 없음
  - Level 0 neighbor 수: graph_degree(64~128), import_hnsw의 2M(32)보다 많음
- `cpu_hnsw_fallback=on` 불필요, `.hnsw` 파일 불필요
- 선택 기준: N <= 5M + 빠른 빌드 = import_cagra / N > 10M + HNSW 보장 = import_hnsw

### 실측 결과 (Cohere 1024d, N=1M, A100-40GB, 2026-06-01)

| 경로 | CAGRA build | import | 합계 | recall@10 |
|------|-------------|--------|------|-----------|
| import_cagra (direct) | 55.7s | 63.3s | **119.0s** | 0.9963 |
| import_hnsw (hnswlib) | 83.4s | 57.3s | **140.7s** | 0.9962 |

**전체 1.18× 빠름**. recall/QPS 동일 — flat HNSW가 multi-level과 동등한 품질.

### 트레이드오프

- flat HNSW: 계층 없음 → 동일 recall을 위해 ef_search를 높여야 할 수 있음
- import 단계 자체는 IPC 4GB 전송 오버헤드로 6s 느림
- 전체 speedup은 from_cagra() 제거분(28s)에서 옴

### 선택 가이드

| 요구사항 | 권장 |
|----------|------|
| 가장 빠른 경로 (crash unsafe) | import_cagra + UNLOGGED (~96s) |
| crash-safe + 빠름 | import_cagra + LOGGED (~119s) |
| multi-level HNSW 계층 보장 | import_hnsw (~140s) |

---

## ADR-034 — CAGRA 빌드 PostgreSQL 오버헤드 감소 로드맵

**날짜**: 2026-06-02 (2026-06-03 구현 설계 보강)
**상태**: 계획

### 배경

pg_cuvs CAGRA 빌드는 동일 데이터를 cuVS lib 직접 사용할 때보다 ~45s 느리다.
(cuVS lib: ~10s / pg_cuvs: ~55s, N=1M×1024)

원인 분석:
- PostgreSQL heap scan + varlena decode: ~15-20s
- malloc 버퍼 누적 (realloc 패턴): ~5s
- heap 버퍼 → shm memcpy: ~5-10s (4GB 이중 복사)
- daemon mmap + GPU upload: ~3-5s
- CAGRA GPU build: ~10s

### 개선 방향 (우선순위 순)

| 방향 | 절감 예상 | 난이도 | 변경 범위 |
|------|-----------|--------|-----------|
| **double memcpy 제거** | ~2-5s | 낮음 | `pg_cuvs.c` accumulation buffer를 shm에 직접 할당 |
| **parallel maintenance workers** | ~10-20s | 중간 | `ambuild()` parallel scan API 활용; IPC는 단일 집계 유지 |
| **Streaming/pipeline** | ~10-15s | 높음 | 청크 단위 IPC + GPU transfer 겹치기; cuVS incremental API 필요 |
| **heap scan 자체** | ~15-25s | 높음 | `table_index_build_scan()` 커스터마이징 |
| **이진 벡터 저장** | ~5-10s | 높음 | varlena 외부 저장, 스키마 변경 필요 |

### 결정

단기(double memcpy + parallel workers)만 구현. Streaming/pipeline은 cuVS public API 변화를 모니터링 후 재평가.

### 4A-1 double memcpy 제거: 구현 설계

현재 데이터 경로: `cuvs_build_callback()`(pg_cuvs.c:943)이 매 tuple마다 `memcpy`로 heap memory의 flat buffer에 복사 → scan 완료 후 `cuvs_ipc_build()`(cuvs_ipc.c:536)가 `shm_write_build_payload()`(cuvs_ipc.c:130)를 호출 → `shm_open` + `mmap` + `memcpy` x 2(cuvs_ipc.c:162-163)로 POSIX shm 세그먼트에 이중 복사. 즉 동일 데이터가 heap buffer → shm으로 한 번 더 복사된다.

변경 대상 함수:
- `grow_build_buffers()`(pg_cuvs.c:877): 현재 `realloc(bs->vectors, ...)` + `realloc(bs->tids, ...)`로 heap memory를 키운다. 변경 후에는 POSIX shm 세그먼트 위에서 `ftruncate`로 확장한다.
- `cuvs_ambuild()`(pg_cuvs.c:957): scan 시작 전에 `shm_open` + 초기 `ftruncate` + `mmap`을 수행하고, `CuvsBuildState`에 shm fd와 mmap base를 저장한다.
- `shm_write_build_payload()`(cuvs_ipc.c:130): `shm_open` + `mmap` + `memcpy` x 2를 제거하고, `cuvs_ambuild`가 이미 만든 shm 이름만 IPC frame에 전달한다.

shm 크기 결정: `cuvs_ambuild()`의 preflight 단계(pg_cuvs.c:966-995)가 `reltuples * (dim * sizeof(float) + sizeof(ItemPointerData))`로 corpus 크기를 추정한다. 이 추정치를 shm 초기 크기로 사용한다. 실제 live tuple 수가 추정치를 초과하면 `grow_build_buffers()`에서 `ftruncate`로 shm을 확장하고 `mremap`(Linux) 또는 `munmap` + 재`mmap`으로 매핑을 갱신한다. `cuvs.max_build_mem_mb`가 설정되어 있으면 이 값이 상한이다.

실패 처리: `shm_open` 또는 `ftruncate` 실패 시 기존 heap 경로(realloc + 이중 memcpy)로 degraded fallback한다. WARNING 로그를 남기고, fallback 사실을 `pg_stat_gpu_search`에서 관측 가능하게 한다. 데이터 경로가 바뀌지 않으므로 정합성 영향 없음.

### 4A-2 parallel maintenance workers: 구현 설계

현재 `cuvs_ambuild()`는 `table_index_build_scan(heapRel, indexRel, indexInfo, true, true, cuvs_build_callback, &bs, NULL)`(pg_cuvs.c:998)로 단일 프로세스 순차 스캔을 수행한다. 마지막 인자 `NULL`이 `ParallelTableScanDesc`이고, 이를 넘기면 병렬 스캔이 된다.

API 선택: PostgreSQL은 `table_index_build_scan()`에 `ParallelTableScanDesc`를 넘기는 방식과 `table_parallel_index_build_scan()`을 사용하는 방식을 모두 지원한다. 어떤 방식이 pg_cuvs의 "scan 완료 후 한 번 merge" 패턴에 맞는지는 구현 시점에 PG 버전별 API를 조사해 결정한다. 현시점에서 고정하지 않는다.

worker 구조: 각 worker가 독립적인 partial buffer(vectors + tids)를 heap memory(또는 4A-1 완료 후 shm)에 누적한다. scan 완료 후 leader가 partial buffer들을 단일 연속 buffer로 merge한다. merge는 단순 memcpy 연접이므로 O(N) — 정렬이 필요 없다(CAGRA build는 벡터 순서에 의존하지 않는다). IPC는 merge된 단일 buffer를 기존 경로로 전달한다.

thread safety: 현재 `CuvsBuildState`는 단일 프로세스 전제로 설계되어 있다(`bs->vectors`, `bs->tids`, `bs->n_vecs`를 lock 없이 갱신). parallel workers 도입 시 worker별 독립 `CuvsBuildState`를 만들고, leader가 scan 완료 후 합산한다. 공유 상태가 없으므로 lock이 불필요하다.

GUC: PostgreSQL 표준 `max_parallel_maintenance_workers` GUC를 읽어 worker 수를 결정한다. pg_cuvs 자체 GUC를 추가하지 않는다 — pgvector HNSW parallel build, btree parallel build 등 다른 AM도 이 GUC를 사용하므로 운영자에게 일관된 표면을 제공한다. `max_parallel_maintenance_workers = 0`이면 기존 단일 프로세스 경로를 그대로 탄다.

AM handler: `amcanparallel`을 등록하지 않는다. `amcanparallel`은 parallel index scan(검색 병렬화)용 콜백이고, 여기서 다루는 것은 build 병렬화다. PostgreSQL build 병렬화는 AM handler 콜백이 아니라 `ambuild()` 내부에서 `table_index_build_scan`의 parallel 인자를 사용하는 방식이다(btree `_bt_parallel_scan_and_sort` 참조). `amestimateparallelscan`, `aminitparallelscan`, `amparallelrescan`은 scan 병렬화 전용이므로 등록 불필요.

### 결과

- 4A-1(double memcpy 제거): heap scan 중 벡터가 shm에 직접 쌓이므로 scan 완료 후 `shm_write_build_payload`의 memcpy x 2가 제거된다. daemon 측 `handle_build`의 `shm_open` + `mmap` 경로는 변경 없음.
- 4A-2(parallel workers): N=1M에서 heap scan ~15-20s 구간이 worker 수에 비례해 줄어든다. IPC 이후 경로(daemon, GPU build)는 변경 없음. `max_parallel_maintenance_workers = 0`이면 기존 동작과 byte-identical.
- 단기 목표: 55s → 4A-1 후 ~50s → 4A-2 후 ~30-35s.

### 대안

- shm 대신 `palloc`으로 PG shared memory에 직접 할당. 거부 — PG shared_buffers는 크기가 고정이고 4GB 벡터 데이터를 담기에 부적합. POSIX shm은 프로세스간 공유가 목적이고 크기 제한이 시스템 메모리 한도.
- worker별 partial buffer 대신 single shared buffer + atomic counter. 거부 — `CuvsBuildState` lock-free 접근이 복잡하고, worker별 독립 buffer + 완료 후 merge가 더 단순하며 btree parallel build 선례와 일치.
- `cuvs.build_parallel_workers` 자체 GUC 추가. 보류 — `max_parallel_maintenance_workers`가 PostgreSQL 표준이고 다른 AM과 일관. pg_cuvs 고유 요구가 생기면 그때 추가.
- streaming/pipeline으로 한 번에 해결. 거부 — cuVS에 incremental build API가 없어 전체 corpus를 한 번에 넘겨야 한다. scan과 GPU transfer를 겹치려면 cuVS API 변경이 필요.

### heap scan + varlena decode 병목 후속 분석

2026-06-03 추가. ADR-034 테이블의 "heap scan 자체"(~15-25s)와 "이진 벡터 저장"(~5-10s)에 대한 상세 분석이다. 이 두 항목은 PG 오버헤드 45s 중 가장 큰 단일 구간(~15-20s, 33-44%)을 차지하지만 "높음/장기"로만 분류되어 왜 어려운지, 어떤 접근이 가능한지 기록되지 않았다.

**병목의 정확한 원인**

pgvector의 `vector` 타입은 varlena다. dim=1024면 벡터 하나가 `4 bytes(vl_len_) + 2 bytes(dim) + 2 bytes(unused) + 1024 * 4 bytes(float) = 4104 bytes`로, PostgreSQL TOAST threshold(기본 ~2KB, `TOAST_TUPLE_THRESHOLD`)를 초과한다. pgvector는 `vector` 컬럼에 `EXTENDED` storage strategy를 기본 적용하므로, 거의 모든 row의 벡터가 TOAST 테이블에 별도 저장된다.

`cuvs_build_callback()`(pg_cuvs.c:919)이 매 tuple마다 수행하는 작업:
1. `DatumGetPgVector(values[0])` → `PG_DETOAST_DATUM(d)` 호출(pg_cuvs.c:71). TOAST된 벡터를 `palloc` + LZ compression 해제(또는 외부 TOAST chunk fetch + reassemble)로 메인 메모리에 복원한다.
2. `vec->dim` 읽기 + dimension mismatch 검사(pg_cuvs.c:934-935).
3. `memcpy(dst, vec->x, dim * sizeof(float))`(pg_cuvs.c:943)로 flat buffer에 복사. dim=1024면 per-vector 4KB.
4. 콜백 반환 후 detoast된 palloc 메모리는 per-tuple memory context reset으로 해제.

오버헤드 구성(추정):
- TOAST decompression + palloc/pfree: 전체의 ~50-60%. 1M회 palloc(4KB) + pglz decompress가 주 비용.
- heap page read + visibility check(`table_index_build_scan` 내부 `heapam_index_build_range_scan`): 전체의 ~25-30%. sequential scan이라 I/O 자체는 OS page cache 히트가 대부분이지만, per-tuple `HeapTupleSatisfiesVacuum` 호출 + tuple header 파싱이 누적.
- per-vector memcpy(4KB x 1M = 4GB): 전체의 ~10-15%. L2 cache miss가 누적.

**검토한 가속 방안**

(a) PLAIN storage strategy 강제: `ALTER TABLE t ALTER COLUMN embedding SET STORAGE PLAIN`으로 벡터를 TOAST하지 않게 한다. detoast 비용(palloc + decompress)이 완전히 제거되므로 scan 구간에서 ~50-60% 절감(~8-12s)을 기대할 수 있다.

난점: tuple이 커지면(4KB+) 페이지당 row 수가 1-2개로 급감한다. heap 자체가 ~4x 커지고, sequential scan의 page 수도 비례해 증가한다. pgvector가 `EXTENDED`를 기본으로 쓰는 이유는 대부분의 쿼리(WHERE 조건, JOIN, projection)에서 벡터 전체를 읽지 않아도 되기 때문이다. PLAIN으로 바꾸면 벡터를 참조하지 않는 쿼리도 큰 tuple을 fetch하게 되어 일반 workload 성능이 저하된다. 또한 기존 pgvector 사용자의 스키마 변경이 필요하다.

실현 가능성: pg_cuvs가 강제할 수 없고 사용자 선택이다. 빌드 성능 최적화 팁으로 가이드 문서에 안내하는 것은 가능하다. "벡터 빌드 전용 테이블에서만 PLAIN을 쓰고, 서빙 테이블은 EXTENDED를 유지하라"는 패턴이 될 수 있다.

(b) 별도 binary column / side table: 벡터를 `bytea` PLAIN으로 별도 컬럼 또는 side table에 저장하고, `cuvs_ambuild`가 이 컬럼을 참조한다.

난점: 사용자 스키마 변경을 강제한다. pgvector `vector` 타입과의 이중 관리가 필요하다. pg_cuvs가 pgvector operator class를 재사용하는 현재 설계(ADR-006)와 충돌한다 — AM이 index의 opclass에 등록된 컬럼이 아닌 다른 컬럼을 읽으려면 `ambuild` 내부에서 별도 heap scan을 해야 하고, 이는 표준 `table_index_build_scan` 경로를 벗어난다. DX 저하가 크다.

실현 가능성: 낮음. 아키텍처 변경이 필요하고, 편익 대비 사용자 부담이 크다.

(c) pgvector 측 fixed-length storage 기여: 벡터 차원이 테이블 생성 시 고정이면(예: `vector(1024)`), varlena가 아닌 fixed-length 타입으로 저장할 수 있다. TOAST를 회피하면서도 PG가 타입 크기를 미리 알 수 있어 storage 최적화가 가능하다.

난점: pgvector 업스트림 변경에 의존한다. pgvector의 설계 철학은 가변 차원 지원이고, `vector` 타입이 varlena인 것은 의도적 선택이다(동일 테이블에 다른 차원의 벡터를 저장하지는 않지만, 타입 시스템 수준에서 고정 길이를 강제하지 않는다). pgvector에 이런 변경을 기여하려면 업스트림 수용 가능성을 먼저 확인해야 하며, pg_cuvs 자체 로드맵으로 제어할 수 없다.

실현 가능성: pg_cuvs 단독으로 불가. pgvector 커뮤니티와의 협의가 전제.

(d) `table_index_build_scan` 커스터마이징: 표준 `table_index_build_scan` 대신 raw page scan + 직접 tuple 파싱으로 visibility check 오버헤드를 줄인다.

난점: `HeapTupleSatisfiesVacuum`과 동등한 MVCC visibility 판정을 직접 구현해야 한다. 이를 잘못 구현하면 committed/aborted/in-progress tuple을 잘못 포함/제외해 인덱스 정합성이 깨진다. PG 버전마다 visibility 로직이 달라질 수 있어 유지보수 비용이 높다. `table_index_build_scan`은 HOT chain 처리, snapshot 관리, progress reporting 등도 포함하고 있어 대체하기 어렵다.

실현 가능성: 매우 낮음. MVCC 정합성 리스크가 성능 이득을 정당화하지 못한다.

(e) prefetch / streaming detoast: scan 루프에서 현재 tuple을 처리하는 동안 다음 N개 tuple의 TOAST chunk를 비동기로 prefetch한다.

난점: PostgreSQL에 tuple-level asynchronous detoast API가 없다. `PG_DETOAST_DATUM`은 동기 호출이다. PG의 buffer prefetch 힌트(`PrefetchBuffer`)는 heap page 수준이지 TOAST chunk 수준이 아니다. palloc은 thread-safe가 아니라 per-backend이므로, 별도 스레드에서 detoast를 수행할 수 없다. PG 코어 변경 없이는 불가능하다.

실현 가능성: 불가. PG 코어 API가 없다.

(f) `PrefetchBuffer()` heap page prefetch: PG 내장 API `PrefetchBuffer()`로 다음에 읽을 heap 페이지를 OS에 미리 요청해 I/O wait를 감소시킨다. `table_index_build_scan()` 루프 안에서 현재 tuple 처리 중 다음 N개 페이지를 prefetch하는 방식이다.

난점: `table_index_build_scan()`은 콜백 방식(`IndexBuildCallback`)이라, 콜백 안에서 "다음에 읽을 페이지 번호"를 알 수 없다. scan의 page iteration은 `table_index_build_scan` 내부(`heapam_index_build_range_scan`)가 제어하며, 콜백은 이미 fetch된 tuple만 받는다. prefetch를 삽입하려면 커스텀 scan 루프로 교체해야 하는데, 이는 (d)의 raw page scan 커스터마이징과 동일한 MVCC 정합성 리스크를 수반한다. 또한 `table_index_build_scan`은 sequential scan이므로 OS readahead(`/sys/block/*/queue/read_ahead_kb`, 일반적으로 128-256KB)가 이미 동작한다. heap 페이지가 shared_buffers에 이미 있거나 OS page cache에 있는 경우가 대부분이라 `PrefetchBuffer()`의 추가 I/O 이득이 제한적이다. 6/1 세션에서 검토 후 "PG 코어 인터페이스 복잡도 대비 이득 제한적"으로 기각했다.

실현 가능성: 낮음. 콜백 인터페이스 교체가 필요하고, sequential scan의 OS readahead와 중복된다.

**결론**

단기에 heap scan + varlena decode 자체를 의미 있게 가속할 실현 가능한 방안은 없다. parallel workers(4A-2)로 wall-clock을 분산하는 것이 현실적 대안이다.

PLAIN storage는 사용자가 선택적으로 적용할 수 있으므로, `docs/playbooks/` 또는 ops-gpu-playbook에 "빌드 성능 최적화 팁"으로 안내한다. 내용: "dim >= 512이고 빌드 빈도가 높은 경우, 벡터 컬럼에 `SET STORAGE PLAIN`을 적용하면 TOAST decompression 비용을 제거해 빌드 시간을 ~25-35% 줄일 수 있다. 단, 벡터를 참조하지 않는 일반 쿼리 성능이 저하될 수 있으므로 빌드 전용 테이블 또는 빌드 빈도가 높은 환경에서만 권장한다."

장기적으로는 pgvector의 fixed-length storage 지원 여부를 모니터링하고, PG 코어의 TOAST prefetch/streaming API 발전을 추적한다. 어느 쪽이든 pg_cuvs 단독으로 제어할 수 없는 외부 의존이다.

---

## ADR-035 — import_hnsw 페이지 write 병목 감소 로드맵

**날짜**: 2026-06-02 (2026-06-03 거부 근거 보강)
**상태**: 계획 (병렬 page write / Bulk WAL은 단기 제외)

### 배경

`pg_cuvs_import_hnsw` / `pg_cuvs_import_cagra`의 pgvector 페이지 write 단계가 ~52-63s.
원인: `ReadBuffer(P_NEW)` + `PageInit` + `PageAddItem×2` + `MarkBufferDirty` + `log_newpage_buffer`를 1M번 순차 실행.

### 현재 적용된 개선

- **UNLOGGED 타겟** (ADR-033): WAL 생략 → ~28s (LOGGED ~57s 대비 50% 절감)
- **Phase 3J direct path** (ADR-036): `from_cagra()` 제거 → 전체 ~22s 절감

### 추가 개선 방향

| 방향 | 절감 예상 | 난이도 | 변경 범위 |
|------|-----------|--------|-----------|
| **병렬 페이지 write** | ~15-25s | 높음 | PG parallel worker로 페이지 범위 분할; buffer manager 조율 복잡 |
| **Bulk WAL** | ~10-15s | 높음 | 범위 단위 WAL 레코드; PG WAL internals 수정 필요 |
| **UNLOGGED + 주기적 REINDEX** | 0 (이미 가능) | 낮음 | import → UNLOGGED; crash 허용 window 후 REINDEX로 LOGGED 전환 |

### 병렬 page write 거부 근거

`ReadBuffer(rel, P_NEW)`는 relation의 현재 끝에 한 블록을 순차 할당한다. 여러 worker가 동시에 `P_NEW`를 호출하면 buffer manager의 relation extension lock(`RelationExtensionLockWaiterCount`)에서 직렬화되므로, parallel worker를 써도 블록 할당 자체는 순차 병목이 남는다.

pgvector HNSW 페이지의 `nextblkno`(다음 element page 포인터, `PgvHnswPageOpaque` 필드)는 N-1번째 페이지의 opaque에 N번째 블록 번호를 기록하는 cross-page 의존성이 있다. 페이지 범위를 worker별로 분할하면 범위 경계의 `nextblkno` 링크를 사후에 patch해야 하고, 이 patch 자체가 추가 `ReadBuffer(BUFFER_LOCK_EXCLUSIVE)` + `MarkBufferDirty` + WAL을 요구한다.

WAL 레코드 순서도 문제다. `log_newpage_buffer`는 호출 순서대로 WAL LSN을 발급받는데, 여러 worker가 비순차적으로 WAL을 쓰면 crash recovery 시 페이지 replay 순서가 논리적 블록 순서와 달라진다. full-page image 방식이라 replay 순서가 결과에 영향을 주지는 않지만, WAL volume spike와 checkpoint 부하가 커질 수 있다.

이런 이유로 PG 코어에서도 HNSW/GIN 같은 linked-page 인덱스의 build를 병렬화하지 않는다(btree parallel build는 sort 단계를 병렬화하고 page write는 단일 프로세스). pg_cuvs가 이를 독자적으로 구현하려면 PG buffer manager internals에 깊이 의존하게 되어 PG 버전 간 호환 비용이 높다.

### Bulk WAL 거부 근거

PostgreSQL 15에서 `log_newpage_range(rel, forknum, startblk, endblk)`가 추가되었다(src/backend/access/transam/xloginsert.c). 이 API는 지정 블록 범위의 full-page image를 한 번에 WAL에 기록해 per-page `log_newpage_buffer` 호출 오버헤드를 줄인다. pg_cuvs target은 PG16+이므로 API 자체는 사용 가능하다.

쓰지 않는 이유: `log_newpage_range`는 이미 디스크에 기록된 블록 범위를 WAL로 복사하는 API다. 현재 pg_cuvs import 경로는 `ReadBuffer(P_NEW)` → buffer pool에 페이지를 구성 → `MarkBufferDirty` → `log_newpage_buffer` → `UnlockReleaseBuffer`의 순서로 buffer manager를 통해 쓴다. `log_newpage_range`를 쓰려면 전체 페이지를 buffer manager 밖에서(`smgrextend` 또는 direct file write) 먼저 디스크에 기록한 뒤 범위 단위로 WAL을 남기는 패턴이 필요하다. 이는 현재 buffer-manager-through 경로를 완전히 바꾸는 것이고, pgvector의 build path와도 달라져 호환성 검증 비용이 높다.

대안으로 buffer manager를 유지하면서 페이지를 일정 범위(예: 1000개)씩 모아 한 번에 WAL을 쓰는 batched 방식을 생각할 수 있지만, 이는 `log_newpage_range`가 아니라 별도 WAL 레코드 타입을 정의해야 하므로 PG extension이 할 수 있는 범위를 넘는다.

### UNLOGGED + REINDEX 패턴 (지금 사용 가능)

```sql
-- 빠른 import (WAL 없음)
CREATE UNLOGGED INDEX t_hnsw ON t USING hnsw (embedding vector_l2_ops);
SELECT pg_cuvs_import_cagra('t_cagra'::regclass, 't_hnsw'::regclass);

-- maintenance window 후 WAL-safe LOGGED로 전환
REINDEX INDEX t_hnsw;  -- pgvector 재빌드, LOGGED
```

### 결정

병렬 페이지 write와 Bulk WAL은 PG internals 의존도가 높아 단기 구현 대상 제외.
UNLOGGED + REINDEX 패턴을 ops-gpu-playbook에 추가하여 운영 패턴으로 권장.

### 결과

- 단기 개선은 ADR-033(UNLOGGED ~28s)과 ADR-036(from_cagra 제거 ~22s 절감)으로 닫혔다.
- LOGGED 경로의 추가 개선(병렬 page write, Bulk WAL)은 PG internals 발전을 모니터링하다 재검토한다. 재검토 조건: PG 코어에 인덱스 build용 bulk page write API가 추가되거나, `ReadBuffer` concurrent extension 제약이 완화되는 경우.
- UNLOGGED + REINDEX 패턴이 현재 가장 빠른 실용 경로(~28s)이며 ops-gpu-playbook에 문서화됐다.

### 대안

- buffer manager를 우회해 `smgrextend`로 직접 디스크에 쓰고 `log_newpage_range`로 WAL. 거부 — pgvector 페이지 포맷 재현 + buffer manager 우회는 PG 버전 간 호환 리스크가 크고, crash 시 buffer pool과 디스크 상태 불일치 위험이 있다.
- 현재 per-page `log_newpage_buffer`를 유지하되 WAL compression(`wal_compression = on`)으로 I/O 절감. 보류 — import 페이지는 entropy가 높은 float 벡터라 압축률이 낮을 수 있음. 별도 실측이 필요하며, 전역 설정이라 pg_cuvs만을 위해 켜기 어려움.
- import를 포기하고 pgvector native build에 맡김. 거부 — native build 285s vs import 28s(UNLOGGED). 현재 개선 없이도 10x 이상 빠르다.

---

## ADR-037 — Phase 3J: pg_cuvs_build_hnsw() 통합 API + INDEX_CREATE_SKIP_BUILD

**날짜**: 2026-06-02
**상태**: 결정됨 + 구현 완료 (테스트 7/7 PASS)

### 배경

Phase 3I 구현 중 근본적인 문제 발견: `pg_cuvs_import_hnsw(cagra_oid, hnsw_oid)` 사용 패턴에서 타겟 HNSW 인덱스를 미리 `CREATE INDEX USING hnsw`로 만들어야 했고, 이때 pgvector가 CPU로 전체 HNSW 빌드를 수행했다(1M×1024 기준 ~285s). GPU 가속을 쓰더라도 285s CPU 빌드를 먼저 지불하는 구조였다.

추가로 `pg_cuvs_import_hnsw`(hnswlib 경유)와 `pg_cuvs_import_cagra`(직접 변환) 두 함수가 같은 목적으로 혼재해 API 표면이 혼란스러웠다.

### 결정

**1. INDEX_CREATE_SKIP_BUILD 활용**: `create_empty_hnsw()` 내부에서 `index_create()`를 `INDEX_CREATE_SKIP_BUILD` 플래그로 호출해 pgvector `ambuild()` 호출을 건너뛴다. HNSW 인덱스 catalog entry만 생성하고 실제 그래프 채우기는 pg_cuvs가 담당한다.

**2. 통합 API**: `pg_cuvs_build_hnsw(cagra_oid regclass, mode text DEFAULT 'nsw') RETURNS regclass`로 두 함수를 통합. 내부적으로 `create_empty_hnsw()` 후 mode에 따라 static C helper를 호출한다. SQL-등록 없는 내부 helper로 리팩터링해 SPI 불필요.

**3. 4-way 모드**:

| 모드 | 방식 | 권장 |
|------|------|------|
| `nsw` (기본) | CAGRA adjacency 직접 변환, flat NSW | 권장 |
| `hnsw` | heuristic neighbor selection으로 계층 구성 | 연구용 |
| `hnswlib` | from_cagra() via /dev/shm | 권장 |
| `hnswlib_file` | from_cagra() via disk | 연구용 |

**4. Sequence counter**: `hnsw_build_seq` atomic counter로 동일 CAGRA에서 여러 번 호출 시 인덱스 이름 충돌 방지 (`pg_cuvs_hnsw_{cagra_oid}_{seq}` 형식).

### 4-way 벤치마크 결과 (Cohere 1024d, N=1M, A100-40GB, 2026-06-02, ADR-037 Phase 3J)

| 모드 | 합계 | speedup vs native 285s |
|------|------|------------------------|
| nsw (기본, 권장) | 117s | **2.4×** |
| hnsw | 144s | 2.0× |
| hnswlib (권장) | 139s | 2.0× |
| hnswlib_file | 151s | 1.9× |
| pgvector native | 285s | 1.0× |

### ef-recall pareto (Cohere 1024d, N=500K, A100-40GB, 2026-06-02, bench/results/ef_recall_sweep.csv)

| ef_search | nsw | hnsw | hnswlib | QPS(nsw/hnsw/hnswlib at ef=80) |
|-----------|-----|------|---------|-------------------------------|
| 10 | 0.740 | 0.720 | 0.733 | — |
| 20 | 0.841 | 0.833 | 0.845 | — |
| 40 | 0.923 | 0.920 | 0.925 | — |
| 80 | 0.969 | 0.968 | 0.967 | 81 / 81 / 83 QPS |
| 160 | 0.986 | 0.984 | 0.984 | — |
| 320 | 0.997 | 0.997 | 0.997 | — |

**핵심 발견**: 세 모드의 recall curve가 사실상 동일하다. nsw(계층 없음)가 hnswlib(진짜 HNSW 계층)보다 ef_search를 더 높여야 한다는 우려는 실증적으로 틀렸다. CAGRA 그래프의 높은 품질이 계층 부재를 상쇄한다. nsw의 빌드 속도 우위(5.73× vs native)는 recall 패널티 없이 유지된다. → nsw 권장 default 유지 근거 확인.

### 영향

- 기존 `pg_cuvs_import_hnsw`, `pg_cuvs_import_cagra` SQL 함수 제거
- SQL 표면: `pg_cuvs_build_hnsw(cagra_oid, mode DEFAULT 'nsw')` 하나
- `cuvs.cpu_hnsw_fallback=on` 불필요 (nsw 모드)
- 테스트 스위트 재구성: `smoke cpu_fallback edge_cases cpu_hnsw_fallback build_hnsw build_hnsw_edge metrics` 7/7 PASS

### 대안

- 기존 두 함수 유지. 거부 — 285s CPU 빌드 페널티가 GPU 가속 가치를 반감시킨다.
- `CREATE INDEX USING cagra WITH (export_hnsw=on)` 옵션으로 자동화. 보류 — 사용자가 명시적으로 변환 시점을 제어하는 것이 운영상 더 직관적. CAGRA 인덱스와 HNSW 인덱스를 독립적으로 관리 가능.

---

## ADR-040 — Phase 3M: 배치 검색 API

**날짜**: 2026-06-04
**상태**: 구현 완료 (2026-06-05, VM installcheck 10/10)

### 배경

현재 IPC는 per-query 단일 요청 구조다. 각 backend가 쿼리 벡터 하나를 UDS로 데몬에 보내고, 데몬이 K개 결과를 반환한다. cuVS CAGRA/BF search API는 이미 Q>1 쿼리 행렬을 단일 GPU dispatch로 처리하지만, pg_cuvs IPC가 Q=1만 지원해 이 기능을 활용하지 못하고 있다.

배치 검색이 유용한 시나리오:
- 벤치마크 / GT 생성: 수천 개 쿼리를 순차 단일 요청으로 보내면 IPC 왕복 수천 회 + GPU kernel launch 수천 회 발생. 단일 배치 dispatch로 대폭 절감.
- RAG 파이프라인: 한 요청에서 여러 청크 임베딩을 동시에 검색하는 패턴.
- GPU brute force(Phase 3L): Q=1 latency가 bandwidth-bound라 Q를 묶을수록 throughput이 선형 향상됨.

### 결정

`pg_cuvs_batch_search` SQL 함수를 추가한다.

```sql
SELECT * FROM pg_cuvs_batch_search(
    'items'::regclass,          -- 대상 테이블
    ARRAY[q1, q2, q3]::vector[], -- 쿼리 벡터 배열
    k := 10                     -- 각 쿼리당 반환할 결과 수
);
-- 반환: TABLE(query_idx int, ctid tid, distance float4)
```

내부적으로 Q개 쿼리를 단일 IPC 요청으로 데몬에 전송하고, 데몬이 Q×K 결과를 한 번의 GPU dispatch로 반환한다.

### IPC 변경

현재 `CuvsCmdFrame`은 단일 쿼리 벡터를 포함한다. 배치 요청은 shm을 통해 Q×dim float matrix를 전송하고, reply도 Q×K (tid, distance) 행렬을 shm으로 반환한다.

- request shm payload: `[Q: uint32][dim: uint32][q0_vec...q_{Q-1}_vec]` (Q×dim float32)
- reply shm payload: `[Q: uint32][K: uint32][tid_{0,0}...tid_{Q-1,K-1}][dist_{0,0}...dist_{Q-1,K-1}]` (Q×K × 12 bytes)
- `CUVS_OP_SEARCH_BATCH` opcode 추가. 기존 `CUVS_OP_SEARCH`(Q=1)는 변경 없이 유지.

shm 크기: Q×dim×4 (input) + Q×K×12 (output). Q=1000, dim=1024, K=10 기준 4MB input + 120KB output.

### SQL 인터페이스

`pg_cuvs_batch_search`는 set-returning function(SRF)으로 구현한다.
- `query_idx`: 0-based 쿼리 인덱스 (입력 배열 순서와 동일)
- `ctid`: heap TID (PostgreSQL heap recheck 대상)
- `distance`: metric-dependent distance (L2/cosine/IP)

~~heap recheck / MVCC visibility는 함수 내부에서 `heap_fetch`로 처리한다.~~ **(2026-06-05 정정: 본문 오기 — 아래 구현현황과 모순)** 실제로는 함수 내부에서 `heap_fetch`를 하지 않고 raw ctid + 데몬 distance를 반환하며, caller가 `JOIN ... ON ctid`로 visibility를 처리한다(`src/pg_cuvs.c:2300`, 본 ADR 구현현황과 일치). 결과는 `query_idx` 기준으로 정렬하지 않는다(GPU 반환 순서 유지).

### 적용 범위

- CAGRA mode: cuVS `cagra::search`가 이미 Q×dim 행렬 입력을 지원하므로 데몬 변경이 최소화된다.
- BF mode(Phase 3L): `cuvs::neighbors::brute_force::search`도 Q×dim 행렬 입력을 지원한다. 배칭 효과가 더 크다(bandwidth-bound).
- sharded index(Phase 3F/3G): shard별 fanout에서 Q×dim을 그대로 전달하고, shard별 Q×K 결과를 global top-K로 merge한다.

### 대안

- 기존 단일 쿼리 API를 반복 호출하는 클라이언트 측 배치. 거부 — IPC 왕복 Q회 + GPU kernel launch Q회가 누적된다. Q=1000이면 UDS 왕복만 ~500ms.
- PostgreSQL `LATERAL` + 배열 unnest로 배치 효과. 거부 — backend가 row마다 별도 index scan을 열어 IPC가 Q회 발생한다.
- 데몬 내부 마이크로배칭(`cuvs.bf_batch_wait_us`, ADR-039). 이는 보완적 기능이다 — 마이크로배칭은 단일 쿼리 API를 쓰는 클라이언트들을 투명하게 묶고, 배치 API는 클라이언트가 명시적으로 Q개를 한 번에 전송하는 경로다.

### 구현 현황 (2026-06-05)

- `CUVS_OP_SEARCH_BATCH` opcode 구현. request shm: Q×dim float32, reply shm: Q×K (tid, distance).
- `pg_cuvs_batch_search(rel regclass, queries vector[], k int) RETURNS TABLE(query_idx int, ctid tid, distance real)` SRF 완성.
- CAGRA mode, BF mode(ADR-039), sharded index(3F/3G) 모두 지원. 데몬이 단일 GPU dispatch로 Q개 쿼리를 처리하고 global top-K merge(sharded) 또는 direct Q×K 반환(unsharded).
- **MVCC**: 함수 내부에서 heap_fetch를 하지 않고 raw ctid + 데몬 distance를 반환한다(단일 쿼리 AM scan이 xs_recheck=true로 두는 것과 동일 의미). caller가 `JOIN ... ON t.ctid = b.ctid`로 visibility를 처리 → 단일 쿼리 API와 byte-identical top-K 보장. 결과는 `query_idx` 기준 반환(정렬 안 함, GPU 반환 순서 유지).
  - **정정 (2026-11-20, #243):** HOT 갱신된 행이 있으면 이 보장은 성립하지 않는다. 함수는 인덱스가 가진 HOT 체인의 뿌리 TID를 돌려주므로 `t.ctid = b.ctid` 조인이 그 행을 찾지 못한다. 단일 쿼리 인덱스 스캔은 실행기가 HOT 체인을 따라가므로 그 행을 돌려준다.
- **reply 전송**: Q×K가 클 수 있어 inline UDS 대신 데몬-할당 reply shm(키는 `CuvsReplyHeader.error[]`, K는 `delta_merged`)을 사용 — `handle_export_adjacency`의 reply-shm 메커니즘 재사용.
- 주의: cuVS L2 distance는 SQUARED(pgvector `<->`의 sqrt와 다름). ranking은 동일하므로 거리값이 아닌 ctid(JOIN)로 비교.
- installcheck 10/10 PASS(`pg_cuvs_batch` 신규 테스트 포함). 각 query_idx의 top-K가 단일 쿼리 API와 일치(L2/cosine, sharded, BF mode).

---

## ADR-039 — Phase 3L: GPU Brute Force 검색 모드 사용자 노출

**날짜**: 2026-06-04
**상태**: 구현 완료 (2026-06-05, VM installcheck 10/10)

### 배경

`cuvs_brute_force_search` / `CuvsBfIndex`는 Phase 3G.3(shard-aware delta cache)에서 이미 구현됐다. 현재는 daemon 내부에서 `.delta` rows를 GPU brute-force 인덱스로 올려 CAGRA 결과와 merge하는 용도로만 쓰인다. 사용자가 직접 GPU exact search를 요청할 방법은 없다.

GPU brute force를 독립 검색 경로로 노출하면 다음 시나리오가 가능하다:
- recall=1.0이 필요한 소규모 정확도 요구 workload (N < ~1M, VRAM이 전체 벡터를 수용)
- 벤치마크 ground truth 생성 (seqscan 대비 GPU exact가 훨씬 빠름)
- CAGRA recall이 충분하지 않을 때 exact search로 전환하는 운영 knob

### 설계 원칙: 연산의 Locality

GPU brute force 성능을 좌우하는 단일 원칙은 **연산의 locality**다. matmul → L2 거리 계산 → top-K reduction 전 과정이 GPU 메모리 계층(HBM → L2 cache → register)을 벗어나지 않아야 한다.

이 원칙이 깨지는 순간: Q×N 중간 행렬(N=1M, Q=100 기준 400MB)을 CPU로 꺼내면 GPU→CPU bandwidth가 병목이 되어, GPU가 연산에 쓴 시간보다 전송 시간이 커진다. cuvs-silicon 실험에서 MPS matmul(GPU) + CPU top-K 조합이 순수 CPU(AMX cblas_sgemm)보다 느렸던 이유가 이것이다.

이 원칙이 구현 결정 전반을 관통한다:
- **IPC reply**: Q×K만 전송(K=10이면 8KB). Q×N은 절대 shm 경유 금지.
- **float16**: GPU HBM bandwidth를 두 배로 쓰는 것이 아니라, 같은 bandwidth로 두 배 더 많은 벡터를 GPU 내부에서 처리.
- **d_norms 캐시**: `||d||²`를 GPU HBM에 상주시켜 매 search마다 N번의 GPU 내 재계산 제거.
- **마이크로배칭**: Q=1을 Q=N으로 묶어 GPU 연산 locality를 높이고 kernel launch 오버헤드를 amortize.

### 결정

`cuvs.search_mode` GUC(문자열, default `'cagra'`)를 추가한다.

```sql
SET cuvs.search_mode = 'brute_force';  -- GPU exact search
SET cuvs.search_mode = 'cagra';        -- 기본 ANN (default)
```

`USING cagra` AM을 그대로 유지하고, search 경로에서 GUC 값에 따라 분기한다. 새 AM을 추가하지 않는다 — DDL 표면이 늘어나고 index 관리가 복잡해지는 데 비해 이득이 없다.

### 구현

**빌드 타임**: `CREATE INDEX USING cagra` 시 raw vector matrix를 `.vectors` sidecar로 직렬화한다 (`<db>_<idx>.vectors`, row-major + `.tids`와 동일한 versioned header). precision은 `cuvs.bf_precision` GUC(`'float32'` default / `'float16'`)로 결정한다. 기존 `.cagra`와 함께 fsync+rename으로 durable하게 저장.

**데몬 로드**: startup 시 `.vectors` sidecar가 존재하면 `CuvsBfIndex`를 별도로 로드하고 `IndexEntry.main_bf_idx`에 보관한다. `.vectors`가 없으면 BF 검색 불가(요청 시 ERROR). 로드 시 `cuVS brute_force::build`가 내부적으로 norm(`||d||²`)을 캐시하는지 확인하고, 미지원 시 `IndexEntry.bf_norms` GPU tensor를 별도 계산해 보관한다(N=1M 기준 ~10ms, 이후 매 search마다 절감).

**검색 경로**: IPC search request에 `search_mode` 필드를 추가한다. 데몬은 `search_mode == BF`이면 `main_bf_idx`로 `cuvs_brute_force_search`를 호출하고, `== CAGRA`이면 기존 경로를 유지한다. IPC reply payload는 Q×K indices + distances만 포함한다(Q×N 중간 행렬을 절대 shm 경유하지 않음 — N=1M, Q=100 기준 중간 행렬 400MB vs reply 8KB).

**마이크로배칭**: `cuvs.bf_batch_wait_us` GUC(기본 0 = 비활성)를 추가한다. 활성화 시 데몬이 지정 시간(권장 100-1000μs) 동안 BF 요청을 수집한 뒤 단일 Q=N GPU dispatch로 묶는다. Q=1이 Q=100 대비 ~19배 느린 bandwidth 특성상, 동시 요청이 많은 workload에서 throughput이 선형에 가깝게 향상된다. CAGRA 경로와 코드를 공유하지 않고 BF 전용 배칭 루프로 분리한다.

**VRAM 영향**: `.vectors` sidecar는 CAGRA 그래프와 별도로 VRAM을 사용한다. float32 기준 1M×384=1.5GB, 1M×1024=4.0GB. float16 선택 시 절반. `pg_stat_gpu_cache`에 `bf_vram_bytes`, `bf_precision` 컬럼을 노출한다.

**sharding**: `cuvs.shard_count >= 2`인 경우 각 shard의 벡터 범위를 shard별 `CuvsBfIndex`에 나눠 올리고, 기존 shard fanout 경로에서 `cuvs_brute_force_search`를 호출한다.

### 성능 특성 (A100-40GB 기준, cuvs-silicon 실험 외삽)

| N×dim | Q=1 레이턴시 | Q=100 QPS | VRAM(f32) | VRAM(f16) |
|-------|-------------|-----------|-----------|-----------|
| 1M×384 | ~0.8ms | ~125,000 | 1.5 GB | 0.75 GB |
| 1M×1024 | ~2ms | ~50,000 | 4.0 GB | 2.0 GB |
| 1M×1536 | ~3ms | ~33,000 | 6.0 GB | 3.0 GB |

A100 HBM2e 대역폭(2TB/s) 기준 이론 하한값이다. Q=1 latency는 bandwidth-bound이므로 배칭 없이는 dim에 선형 비례한다. 참고: `docs/experiments/bruteforce-acceleration-lessons.md`.

### cost model

`cuvsamcostestimate`에 `search_mode='brute_force'` 분기를 추가한다. startup_cost는 VRAM bandwidth 기반으로 추정한다:

```c
/* A100 기준: N * dim * sizeof(float) / 2e12 * 1e6 (microseconds) */
double bf_latency_us = (N * dim * 4.0) / 2e6;
startup_cost = bf_latency_us;  /* cost unit = microseconds */
```

N이 작을수록 CAGRA ANN보다 저렴할 수 있으므로 planner가 자동 선택할 수 있게 한다. `cuvs.search_mode='cagra'`(default)이면 기존 cost model을 유지한다.

### 대안

- 새 `USING cagra_bf` AM 등록. 거부 — 별도 AM은 DDL 표면과 index catalog entry가 늘어나고, 기존 CAGRA 인프라(IPC, daemon, stats)를 거의 그대로 복제해야 한다. GUC 분기가 훨씬 단순하다.
- CAGRA 그래프에서 역으로 벡터를 복원해 BF 수행. 거부 — CAGRA 그래프는 neighbor 연결이지 raw vector store가 아니다. 정확한 복원이 불가능하다.
- seqscan으로 GT 생성. 가능하지만 N=1M 기준 수십 초 이상 소요. GPU BF는 수백 ms로 동일 정확도를 제공한다.
- Q×N 중간 행렬을 shm 경유 전송. 거부 — N=1M, Q=100 기준 400MB 전송이 발생해 GPU-CPU bandwidth가 병목이 된다. reply는 Q×K (K=10이면 8KB)만 전송해야 한다.

### 구현 현황 (2026-06-05)

- `.vectors` sidecar 직렬화: `CuvsVectorsHeader` (magic 'VECS', version, n_vecs, dim, metric, body_crc32, base_tids_crc32 생성 토큰). 정상 시 fsync+rename으로 durable.
- daemon 로드: `.vectors` 존재하면 `IndexEntry.main_bf_idx` (`CuvsBfIndex`)로 lazy build/로드. 손상/누락 시 BF 요청에 ERROR.
- `cuvs.search_mode` GUC (`'cagra'` default / `'brute_force'`). IPC frame에 분기, daemon이 `cuvs_brute_force_search` 호출.
- `cuvs.bf_precision` GUC (`'float32'` default / `'float16'`). cuVS index<half, float> 사용 → VRAM 절반, recall exact 유지.
- sharded BF: shard별 `.vectors` range를 shard별 `CuvsBfIndex`로 올려 기존 fanout 경로에서 BF search.
- **마이크로배칭** (`cuvs.bf_batch_wait_us`, 기본 0=비활성): **단일 전용 워커 스레드** 설계(leader election 회피). producer(연결 스레드)는 `g_index_mutex` 해제 후 요청을 enqueue하고 자신의 `done`에서 대기, 워커는 윈도우 동안 누적된 요청을 (db,index,precision,dim) 키로 그룹화해 그룹마다 `g_index_mutex` 보유 중 단일 `cuvs_bf_search_batch`로 dispatch(eviction-safe) 후 producer를 깨운다. 락 순서 index→bf로 데드락 없음. `pg_stat_gpu_search.bf_batch_count`(coalesced dispatch 수).
- 통계/cost: `pg_stat_gpu_search.search_mode='brute_force'`, `pg_stat_gpu_cache.bf_vram_mb`/`bf_precision`, `cuvsamcostestimate` BF 분기(N-scaled).
- installcheck 10/10 PASS(`brute_force` 신규 테스트: L2/cosine recall@10=1.0, float16, sharded, bf_batch_wait_us 케이스(recall 안전망 + bf_batch_count 증가)). grouping 코어 유닛 테스트(`make test-unit`). 32-concurrent 무데드락 bench(`bench/legacy/bf_microbatch_concurrency.sh`).

**구현 발견 (pre-existing, 마이크로배칭과 무관)**: planner는 GPU 인덱스 cost가 seqscan보다 낮을 때만 cagra 인덱스로 라우팅한다. 별도 단발 연결의 GPU 쿼리는 seqscan으로 fallback할 수 있고(이는 CAGRA에도 동일하게 적용되는 기존 cost 동작), 그 경우 데몬에 도달하지 않아 마이크로배칭이 engage하지 않는다. 따라서 동시 coalescing의 throughput 이득은 주로 **warm long-lived 세션**에서 실현된다. 단일 세션 GPU 경로(installcheck)에서는 정상 동작. (이 발견은 이후 **ADR-045**에서 근본 원인 규명 — 세션-로컬 `cuvs.index_dir` GUC vs cross-backend 아티팩트 — 및 `index_dir` reloption으로 수정됨.)

---

## ADR-038 — Phase 3K: pg_cuvs_build_hnsw() 함수 호출을 CREATE INDEX ... USING pg_cuvs_hnsw DDL 문법으로 전환

**날짜**: 2026-06-03
**상태**: 결정됨

### 배경

현재 CAGRA 기반 HNSW 빌드는 `SELECT pg_cuvs_build_hnsw('my_cagra'::regclass, 'nsw')` 형태의 SQL 함수 호출이다. 이 방식은 동작하지만, PostgreSQL의 인덱스 관리 표준 경로(DDL, 카탈로그, 덤프/복원)와 분리되어 있다.

### 결정

`pg_cuvs_hnsw`라는 커스텀 Access Method를 등록하고, 표준 DDL 문법으로 전환한다.

```sql
-- 기존
SELECT pg_cuvs_build_hnsw('my_cagra'::regclass, 'nsw');

-- 변경
CREATE INDEX my_idx ON items USING pg_cuvs_hnsw (embedding vector_l2_ops)
  WITH (source = 'my_cagra', mode = 'nsw');
```

`pg_cuvs_hnsw` AM의 `ambuild()` 내부에서 현재 `pg_cuvs_build_hnsw()`의 로직을 수행한다: source CAGRA 인덱스 찾기 -> `INDEX_CREATE_SKIP_BUILD`로 pgvector HNSW 껍데기 생성 -> CAGRA 그래프를 pgvector 페이지 포맷으로 변환.

### 장점

- `WITH` 절로 파라미터 전달 (mode, ef_construction 등)
- `DROP INDEX` / `REINDEX`가 자연스럽게 동작
- `pg_indexes` 카탈로그 뷰에 정상 노출
- `pg_dump` / `pg_restore` 자동 지원

### pgvector 호환성

- pgvector 내부 페이지 포맷 의존은 버전 고정 + 가이드 명시로 관리
- 지원 범위를 README/가이드에 명확히 표기 (예: pgvector >= 0.7.0)
- CI에서 호환 매트릭스 테스트

### 대안

- 함수 호출 방식 유지. 거부 — pg_dump/restore에서 인덱스가 누락되고, DROP INDEX/REINDEX가 동작하지 않으며, pg_indexes 카탈로그에 노출되지 않아 운영 표면이 PostgreSQL 표준과 괴리된다.
- `CREATE INDEX USING cagra WITH (export_hnsw=on)` 빌드 타임 옵션. 보류 — CAGRA 인덱스와 HNSW 인덱스의 lifecycle이 결합되며, ADR-037에서 이미 독립 관리가 운영상 더 직관적이라고 결정했다.

---

## ADR-041 — Phase 3K: pg_cuvs_hnsw의 source를 선택적으로 (heap에서 ephemeral CAGRA 빌드)

**날짜**: 2026-06-04
**상태**: 결정됨 (구현/VM 검증 완료, installcheck 8/8)

### 배경

ADR-038/3K로 `CREATE INDEX ... USING pg_cuvs_hnsw WITH (source = 'my_cagra')`가 동작하지만, source CAGRA 인덱스를 먼저 만들어야 하고(2단계), 변환 후 보통 `DROP INDEX my_cagra`로 정리한다. 더 중요하게 `REINDEX`가 저장된 `source` relopt를 다시 찾으므로, source CAGRA가 살아 있어야만 재빌드된다(source를 DROP했으면 REINDEX 불가).

### 결정

`source`를 선택적으로 만든다. 생략하면 `ambuild`가 heap을 직접 스캔해 **ephemeral CAGRA를 GPU에서 빌드 → pgvector HNSW 페이지로 변환 → 임시 CAGRA를 drop**한다. 한 DDL로 완결되고, `REINDEX`는 heap에서 self-contained하게 재빌드된다.

- **source 명시**: 기존 CAGRA를 재사용(빌드 절약 + 그 CAGRA를 GPU 검색용으로도 보존). 한 번의 GPU 빌드로 CAGRA + HNSW 두 인덱스를 얻는다.
- **source 생략**: ephemeral CAGRA. CAGRA는 HNSW를 만드는 중간 빌드 산물(`.o`와 유사)이므로 변환 후 정리한다. CAGRA를 보존하려면 source 모드를 쓴다.

구현:
- `cuvs_build_cagra_from_heap` 헬퍼를 `cuvs_ambuild`(USING cagra)와 source-less 경로가 공유(corpus 스캔 + `cuvs_ipc_build`). (Tidy First 구조 추출, 동작 불변.)
- source-less: `self(my_hnsw) oid`를 키로 ephemeral CAGRA 빌드(`shard_count=1` — sharded는 adjacency export 불가), `PG_TRY/PG_FINALLY`로 변환 후 **성공/실패 무관하게 `cuvs_ipc_drop`**.
- `cuvs_index_metric`을 opfamily-OID `static` 캐시 비교에서 **opclass-family 이름 기반**(`cuvs_metric_from_opclass_name`)으로 변경 — cagra/pg_cuvs_hnsw 두 AM이 한 세션에 쓰여도 metric이 정확하다. (이전 캐시는 첫 호출 AM의 opfamily에 고정돼, 두 번째 AM의 cosine/ip를 "unrecognized → L2"로 오인했다.)

### 안전성

- **abort zombie 방지**: ephemeral CAGRA를 `ambuild` 내부 `PG_FINALLY`로 항상 drop하므로, ambuild 종료 시 데몬에 임시 CAGRA가 없다. 이후 CREATE INDEX가 abort돼도(인덱스 relfilenode 롤백) zombie가 남지 않는다. `object_access_hook`은 CREATE 실패를 통지하지 못하고 명시적 cagra DROP만 감지하므로(ADR-023), 이 ambuild-내부 drop이 필수다.
- VM 검증: source-less 빌드/조회/`REINDEX`(source 없이)/cosine metric 정확/`leftover_ephemeral_cagra = 0`(데몬 registry zombie 없음) 확인, installcheck 8/8.

### 대안

- source 필수 유지. 거부 — 2단계 + 정리가 번거롭고, REINDEX가 source 생존에 의존한다.
- `WITH (keep_cagra=true)` 보존 옵션. 거부 — "데몬에만 CAGRA 남기기"는 가리키는 `USING cagra` 카탈로그 인덱스가 없어 검색에 못 쓰고 DROP 시 정리도 안 되는 유령이 되며, "CAGRA 카탈로그 인덱스 동시 생성"은 source 모드와 결과가 같아 중복이다. CAGRA 보존이 필요하면 `USING cagra` + source 모드를 쓴다(ADR-038이 보류한 `export_hnsw=on`과 같은 이유).

## ADR-045 — 인덱스 self-describing: `index_dir` reloption (cross-session seqscan 폴백 근절)

**날짜**: 2026-06-05
**상태**: 구현 완료

### 배경

같은 유효한 cagra 인덱스에 대해, 인덱스를 빌드한 세션은 GPU `Index Scan`을 받는데 **별도 연결**은 동일 쿼리에 `Seq Scan`으로 폴백하는 현상이 관측됐다. 근본 원인을 코드 분석 + AI council(Codex 교차검증)으로 확정했다:

- 플래너 비용함수 `cuvsamcostestimate()`의 8개 `gpu_off` 게이트 중 `cuvs_index_has_artifact()` 등은 `get_index_dir()/<db>_<idx>.<ext>` 경로의 아티팩트(`.tids` 등)를 `stat`한다.
- `get_index_dir()`는 **세션-로컬 GUC** `cuvs.index_dir`(`PGC_SUSET`)를 읽고, 비어 있으면 `$PGDATA/cuvs_indexes`로 폴백한다.
- 빌드 세션 A가 `SET cuvs.index_dir='/tmp/cuvs_indexes'`로 빌드하면 데몬은 거기에 아티팩트를 기록한다. GUC를 설정하지 않은 별도 세션 B는 `get_index_dir()`가 `$PGDATA/cuvs_indexes`를 반환 → 엉뚱한 디렉터리를 `stat` → `!has_artifact`로 `gpu_off` 발동 → cost `1e15` → Seq Scan.

핵심 진단: **디렉터리 해석은 프로세스-로컬 상태인데, 아티팩트는 `(db_oid, index_oid)`로만 키잉되는 영속 cross-backend 상태**다. 영속·공유 아티팩트의 위치를 프로세스-로컬 설정으로 해석하면, 설정을 맞추지 않은 백엔드는 조용히 폴백한다(silent degrade). 실행(search)은 데몬이 자기 `g_index_dir`+VRAM 캐시로 서빙하므로 영향이 없고, **플래너 게이트 한정** 버그다.

### 결정

인덱스를 **자기서술(self-describing)** 하게 만든다 — CAGRA AM에 `index_dir` **reloption**을 추가하여 빌드 당시 디렉터리를 `pg_class.reloptions`(카탈로그, cross-backend stable)에 영속한다. 디렉터리 해석은 **3단계 우선순위**:

1. 인덱스 `index_dir` reloption (카탈로그 영속 — 세션 GUC와 무관)
2. 세션 GUC `cuvs.index_dir`
3. `$PGDATA/cuvs_indexes` 폴백

(2)+(3)은 기존 `get_index_dir()` 그대로다. reloption이 없으면 `rd_options==NULL`로 기존 경로를 타므로 **순수 additive**(기존 인덱스/테스트 무회귀, byte-identical).

구현 요점:
- reloption 인프라는 `pg_cuvs_hnsw` AM의 기존 기계(`add_reloption_kind`/`add_string_reloption`/`build_reloptions`/`amoptions`)를 미러링한다(`src/pg_cuvs.c`의 `CuvsCagraOptions`, `cuvs_cagra_init_reloptions`, `cuvs_cagra_amoptions`). 빌드-타임 불변이므로 `AccessExclusiveLock`.
- 리졸버 3종: `cuvs_reloption_index_dir(Relation)`(rd_options 직접 읽기), `cuvs_resolve_index_dir_rel(Relation)`(빌드/인서트/벌크삭제 — relcache open 불필요), `cuvs_resolve_index_dir(Oid)`(플래너 게이트·공유 path builder — `try_index_open(oid, NoLock)`).
- **플래너에서 reloption 읽기**: `IndexOptInfo`에는 `rd_options`가 없으므로 게이트는 relcache를 열어야 한다. cost-estimation 시점에 플래너가 이미 `get_relation_info()`에서 같은 엔트리를 열어 락을 transitive하게 보유하므로 `try_index_open(oid, **NoLock**)`은 refcount-only relcache lookup이다 — IPC/CUDA/lock-manager 트래픽 없음, 게이트가 이미 수행하는 `stat()`/`fread()`보다 훨씬 저렴. 동시 DROP 레이스는 `try_index_open`이 NULL 반환 → 폴백으로 방어. 결과 문자열은 close 전에 static 버퍼로 복사해 dangling을 방지.
- `get_index_dir()` 9개 호출부 스왑: 6개 Oid-게이트/공유 helper → `cuvs_resolve_index_dir(index_oid)`; 3개 Relation 사이트(빌드 `cuvs_ipc_build` 인자, `.relfilenode` write, ambulkdelete tids read) → `cuvs_resolve_index_dir_rel(indexRel)`. per-row aminsert/ambulkdelete writer는 공유 helper를 통해 reloption 해석을 transitive하게 상속(relcache lookup은 기존 per-row flock+파일 I/O 대비 무시 가능).

### 결과

- VM(A100-40GB, PG16) `make installcheck` **11/11** — 기존 10개 byte-identical(무회귀, reloption 부재 시 GUC 경로 불변) + 신규 `reloption_dir` GREEN.
- **Cross-session 실증**(별도 연결, `SHOW cuvs.index_dir` = empty):
  - `WITH (index_dir='/tmp/cuvs_indexes')`로 빌드한 인덱스 → `Index Scan`(reloption이 카탈로그에서 빌드-타임 디렉터리 해석). **수정됨**.
  - 세션 GUC만으로 빌드한(no reloption) 인덱스 → `Seq Scan`(게이트가 `$PGDATA`를 보고 `/tmp`의 아티팩트를 못 찾음). 비-reloption 인덱스에는 footgun이 잔존 → reloption 사용이 권장 패턴임을 확인.
- 변경 파일: `src/pg_cuvs.c`(reloption 인프라 + 리졸버 3종 + 9 스왑), `test/sql/reloption_dir.sql` + `test/expected/reloption_dir.out`, `Makefile`(REGRESS). IPC ABI/온디스크 포맷/SQL 시그니처/`.control` **무변경**, 마이그레이션 없음.

### 대안

- **GUC를 `PGC_SUSET`→`PGC_SIGHUP`(서버 전역)으로 변경**: 거부(이번 수정에서 번들 안 함). footgun을 reloption 없는 인덱스에도 원천 차단하지만, 9개 테스트의 per-session `SET cuvs.index_dir`을 깨고 `postgresql.conf` 마이그레이션을 강제하며 로컬 테스트 편의를 해친다. reloption은 무회귀로 버그를 직접 해결하므로 우선. 필요 시 별도 하드닝 항목으로 분리 가능.
- **빌드-타임 디렉터리를 별도 meta 사이드카에 기록**: 거부. 사이드카 자체의 위치를 찾는 chicken-and-egg가 재발한다(카탈로그만이 cross-backend stable한 앵커).
- **path builder에 `dir`를 인자로 전달(시그니처 변경)**: 거부. 게이트/라이터별로 해석 컨텍스트(Oid vs Relation)가 달라 ~14개 호출부 churn이 발생한다. per-row 비용이 파일 I/O에 지배되어 무시 가능하므로, 공유 helper를 Oid 기반으로 두는 최소 변경이 더 surgical하다.
- **reloption을 자동 캡처(미지정 시 빌드가 resolved dir를 reloptions에 기록)**: 거부. `pg_class.reloptions`는 사용자 `WITH` 입력이며, 계산값을 사후 기록하려면 카탈로그 UPDATE가 필요해 hacky하다. 명시적 `WITH (index_dir=...)`가 깔끔하고 의도가 드러난다.

## ADR-044 — 연산 지역성 프로파일링 및 latency split 측정

**날짜**: 2026-06-04 (2026-06-05 측정 완료)
**상태**: 측정 완료 (`docs/experiments/profiling-results.md`)

### 배경

pg_cuvs의 데이터 경로(빌드/검색/export)에서 PG backend - daemon - GPU 사이의 데이터 이동 비용이 정량적으로 측정되지 않은 상태다. Phase 2에서 `ipc_us`/`gpu_kernel_us`/`cpu_recheck_us` latency split을 의도적으로 deferred했고(phase-record.md Phase 2 의도적 deferral), 현재 daemon wall-clock latency 하나만 기록하고 있다.

이로 인해 최적화 우선순위가 추정치에 의존한다. 빌드 경로에서 TOAST detoast의 분산 palloc이 cache miss를 얼마나 유발하는지(ADR-034/043 근거), IPC overhead가 GPU 커널 대비 어느 비율인지, buffer manager overhead가 page write에서 얼마인지(ADR-035 거부 근거) 모두 코드 분석 기반 추정이다. Phase 4A/4B 최적화 착수 전에 실측해야 우선순위를 정확히 잡을 수 있다.

### 결정

3단계 프로파일링을 수행한다. 테스트 조건: N=1M, dim=1024, Cohere Wikipedia, A100-40GB.

**1단계 — daemon GPU 프로파일링 (nsys)**

도구: NVIDIA Nsight Systems (`nsys profile --trace=cuda,nvtx,osrt`). 대상: `pg_cuvs_server` 데몬 프로세스. 검색/빌드 양쪽 경로 모두 측정한다.

측정 항목:
- GPU 커널 실행 시간 (CAGRA search, BF search, CAGRA build)
- CUDA memcpy H2D/D2H (쿼리 벡터 전송, 결과 TID/distance 반환, 빌드 시 corpus 전송)
- 커널 launch overhead
- shm mmap 읽기/쓰기 시간 (IPC payload)
- socket send/recv 시간 (UDS command/reply)

목표: GPU 커널 vs IPC overhead 비율 확인. IPC가 지배적이면 4A-1(double memcpy 제거)의 우선순위가 올라가고, GPU 커널이 지배적이면 cuVS 파라미터 튜닝이 우선이 된다.

**2단계 — backend 빌드 경로 프로파일링 (perf)**

도구: `perf record -g -e cache-misses,LLC-load-misses,LLC-store-misses`. 대상: PG backend 프로세스 (`CREATE INDEX USING cagra` 실행 중).

측정 항목:
- heap scan → detoast → memcpy → shm write 각 구간의 cache miss 핫스팟
- TOAST(EXTENDED) vs PLAIN에서 `perf stat` 비교 → ADR-043 실증 검증에 cache miss 수치 추가
- `numastat -p`로 프로세스별 NUMA 노드 메모리 할당 분포 확인

목표: detoast(palloc + pglz)의 cache miss 비용을 정량화. ADR-034의 "TOAST decompression ~50-60%" 추정치를 실측으로 검증/보정한다.

**3단계 — buffer manager overhead 측정 (pg_stat_io + perf probe)**

도구: `pg_stat_io` (PG16+), `perf probe`로 `ReadBuffer`/`MarkBufferDirty` 동적 트레이스포인트. 대상: HNSW export page write 경로(`write_elem_page`, hnsw_export.c).

측정 항목:
- buffer pool lookup + lock acquire 시간
- page write당 평균 overhead
- WAL(`log_newpage_buffer`) 비용 비율

목표: ADR-035의 "buffer manager 제약" 거부 근거를 정량 수치로 뒷받침한다. buffer manager overhead가 전체 page write의 주 병목이 아니면 병렬화의 기대 효과도 재평가한다.

### 결과

- 검색 경로: `ipc_us` / `gpu_kernel_us` / `memcpy_us` 분해 수치를 이 ADR에 기록한다.
- 빌드 경로: `heap_scan_us` / `detoast_us` / `memcpy_us` / `shm_write_us` / `gpu_build_us` 분해 수치를 기록한다.
- export 경로: `page_write_us` / `buffer_mgr_overhead_us` / `wal_us` 분해 수치를 기록한다.
- TOAST vs PLAIN cache miss 수치 비교를 ADR-043 실증 검증에 반영한다.
- 이 수치를 기반으로 Phase 4A/4B 최적화 우선순위를 재검증한다.
- `docs/experiments/profiling-results.md`에 측정 환경/방법/결과를 아카이브한다.

### 측정 결과 (2026-06-05, A100-40GB / PG16 / N=1M dim=1024)

전체 수치·방법·제약은 `docs/experiments/profiling-results.md`. 요약:

**측정 제약**:
- GCP VM은 하드웨어 PMU 카운터 미지원(`cache-misses`/`LLC`/`instructions`/`cycles` 전부 `<not supported>`) → **cache-miss 핫스팟 측정 불가**. 대안: `task-clock` 시간 샘플링 + EXTENDED/PLAIN 빌드 시간 델타(detoast 비용 직접 측정).
- nsys 2023.4.4는 다중 스트림 빌드 캡처 시 qdstrm→nsys-rep 변환 실패("Wrong event order") → 검색만 nsys로 측정, **빌드 GPU 시간은 데몬 journal 타임스탬프**로 측정.

**검색 경로 (CAGRA Q=1)** — 데몬 wall-clock 1077.5µs = GPU 커널 ~715µs(66%) + memcpy ~4.4µs(0.4%) + IPC/overhead ~358µs(33%). **GPU:IPC ≈ 2:1, GPU-bound**. memcpy 무시 가능(zero-copy shm 실증).

**빌드 경로 (EXTENDED)** — wall-clock 83.5s = **GPU CAGRA build ~68s(82%)** + backend(heap/detoast/memcpy/shm) ~15.5s(18%). backend CPU 중 page fault ~39%(realloc), memcpy ~11%. **ADR-034의 "GPU 10s vs PG 45s" 추정은 역전 — GPU build가 지배**(ADR-036 55.7s, ADR-020 70.8s와 일관).

**TOAST vs PLAIN** — 빌드 83.5s vs 76.7s(**8% 차, detoast ~6.8s**), INSERT 100k 3130ms vs 2811ms(10%), heap 58MB+13GB TOAST vs 7.8GB(TOAST 없음). 검색 GPU latency는 storage 무관. **ADR-043 추정(25-35% 빌드 절감)을 8%로 하향 보정**(ADR-043 표 갱신).

**export 경로 (pg_cuvs_hnsw, 1M 페이지 LOGGED)** — wall-clock 63.5s, `write_elem_page` 77% 중 **buffer manager(ReadBuffer/extension) ~39% 총**, WAL(log_newpage/XLogInsert) ~14% 총, page fill ~25% 총. WAL: 1,000,238 records / 4441 MB / 1,000,026 FPI. **ADR-035 "buffer manager 제약" 거부 근거 실증**.

**우선순위 재검증**:
- **빌드 천장 재설정**: 빌드의 82%가 GPU build(cuVS 내부, 제어 불가), 어떤 4A도 빌드를 ~68s 밑으로 못 내림. ADR-034의 "PG overhead 45s"는 틀렸고 backend는 ~15.5s가 천장.
- **4A의 가치는 "빌드 시간 비율"이 아니라 "PG 오버헤드 제거율"로 평가**: backend ~15.5s는 전부 제거 가능한 PG 오버헤드. **PLAIN(detoast 제거, 측정 15.5s→8.7s) + 4A-1(shm 직접 할당 → realloc page fault 39% + double memcpy 제거) + 4A-2(parallel workers → heap scan 분산)**를 결합하면 backend가 ~2-4s로 거의 소멸 → 빌드 83.5s→**~70-72s = GPU build 68s + 최소 dispatch ≈ cuVS native의 ~95%**, 그것도 MVCC/durability/DDL 통합 유지. 개별 4A는 modest하나 **결합 효과("Postgres 안전성 + cuVS native 속도")로 평가**해야 한다.
- **가치/난이도(ROI), 둘 다 유효**:
  - **4A-1 (double memcpy)**: ~2-5s(~3-6%)지만 **난이도 낮음 → quick win**. memcpy ~1.7s + realloc page fault 완화. shm 직접 할당이 **4A-2 enabler**이므로 먼저.
  - **4A-2 (parallel workers)**: heap scan+detoast 병렬화 → backend ~15.5s→~7s, **~8-12s(~10-14%)**, 난이도 중간.
  - 빌드가 일회성(CREATE INDEX/REINDEX)이라 쿼리 경로 대비 **긴급도만 낮을 뿐 저가치 아님**. 빌드 속도가 우선이면 4A-1→4A-2.
- **적응형 마이크로배칭 → CAGRA 단일 쿼리엔 제한적**(IPC 33% 상한), BF 모드·동시성 throughput에 한정해 가치.
- **ADR-043 PLAIN 권장 → 유지하되 문구를 8% 빌드 절감 + 디스크/INSERT 이득으로 보정** *(적용됨 2026-06-07: `docs/best-practices.md` §1 + `src/pg_cuvs.c` TOAST NOTICE 주석의 "~25-35%"를 실측 ~8%로 보정, main heap 134× 팽창 트레이드오프 명시)*.
- **ADR-035 병렬 page write 제외 → 유지**(buffer manager 39% 거부 근거 강화).

### 대안

- Nsight Compute (ncu): 거부 — 커널 내부 warp/SM 레벨 최적화용이며, 현 단계에서는 커널 간(IPC vs GPU vs memcpy) 비용 분배가 우선이다. nsys가 적합하다.
- dtrace/SystemTap: 거부 — perf로 충분한 범위를 커버하고, 추가 도구의 설치/학습 비용이 불필요하다. A100 VM은 Linux이므로 perf가 네이티브 지원된다.


## ADR-042 — Phase 3N: OFFSET-aware K 자동 조정

**날짜**: 2026-06-04
**상태**: 계획

### 배경

현재 pg_cuvs는 `ORDER BY embedding <-> query LIMIT K`만 지원한다. OFFSET을 쓰면 executor가 seqscan fallback하거나, GPU 경로가 상위 K개만 반환한 뒤 executor가 앞 offset개를 drop하려 해서 결과가 K-offset개로 줄어드는 문제가 있다. Django Paginator(`queryset[offset:offset+limit]`), Rails `.offset(N).limit(K)`, Spring Data `PageRequest.of(page, size)`, SQLAlchemy `.offset().limit()` 같은 프레임워크 수준 pagination이 pg_cuvs 인덱스에서 동작하지 않는다.

### 결정

`cuvsamcostestimate()` 또는 `cuvs_beginscan()`/`cuvs_gettuple()` 경로에서 PG 플래너의 LIMIT+OFFSET 정보를 읽어, daemon에 보내는 IPC의 K 값을 `offset + limit`으로 자동 조정한다. daemon은 `K = offset + limit`개의 후보를 CAGRA/BF에서 검색하고 전체를 반환한다. backend의 `amgettuple`는 앞 offset개를 skip하고 나머지를 반환한다.

### 근거

Qdrant Query API가 동일한 방식을 사용한다(`offset + limit`을 내부 K로 사용, 앞부분 drop). 벡터 인덱스(CAGRA, HNSW, brute force 모두)는 그래프/행렬 탐색 구조라 "이전 검색의 N번째부터 이어서 탐색"이 불가능하다. 전체 `offset + limit`개를 한 번에 검색해 앞부분을 버리는 것이 유일한 현실적 경로다.

DX 관점에서 pg_cuvs가 "PostgreSQL 인덱스답게" 동작하는 문법 범위를 DDL(Phase 3K `CREATE INDEX ... USING pg_cuvs_hnsw`) 이후 DML(`SELECT ... LIMIT K OFFSET N`)까지 확장한다. ORM이 생성하는 표준 SQL이 GPU 경로에서 그대로 동작하는 것이 목표다.

### 제약

large offset은 GPU 자원 소모가 증가한다. CAGRA의 `itopk_size`가 K에 비례하므로 `offset = 10000, limit = 10`이면 GPU가 10010개 후보를 탐색해야 한다. recall도 K가 커지면 내부 탐색 범위 한계로 감소할 수 있다. `offset > cuvs.max_offset_warning`(기본 1000) 시 NOTICE를 남겨 운영자에게 keyset pagination 전환을 권고한다.

### 결과

- `SELECT ... ORDER BY embedding <-> query LIMIT 10 OFFSET 100`이 GPU CAGRA/BF/sharded 경로에서 정상 동작한다.
- OFFSET 0일 때 기존 동작과 byte-identical(K 계산이 `0 + limit = limit`).
- `pg_stat_gpu_search`의 `requested_k`에 `offset + limit` 값이 반영된다.
- ORM(Django, Rails, Spring Data, SQLAlchemy)의 pagination 패턴이 GPU 인덱스에서 동작한다.

### 대안

- 서버 측 result cache(stateful pagination): daemon이 이전 검색 결과를 캐싱하고 cursor처럼 이어서 반환. 거부 — 현재 IPC는 stateless(요청-응답 1회)이며, 세션 친화 라우팅/캐시 만료/메모리 관리가 필요해 복잡도가 크게 증가한다. daemon의 `g_index_mutex` 직렬화 모델과도 충돌한다.
- cursor 기반 keyset pagination(`WHERE distance > last_distance`): ANN 그래프에서 distance 기반으로 이어서 탐색하는 것이 구조적으로 불가능하다. 동일 distance에 여러 벡터가 있을 수 있어 deterministic한 resume point를 잡을 수 없다.
- 별도 pagination SQL 함수(`pg_cuvs_search_page(rel, query, page, size)`): PG 표준 `LIMIT`/`OFFSET` 문법을 못 쓰면 ORM 호환이 깨져 실용 가치가 없다.

---

## ADR-043 — 벡터 전용 테이블의 PLAIN storage 권장 및 빌드 시 자동 감지

**날짜**: 2026-06-04
**상태**: 계획

### 배경

pgvector `vector` 타입은 varlena `EXTENDED` storage가 기본이다. dim >= 512이면 벡터 하나가 PG TOAST threshold(~2KB)를 초과해 거의 모든 row가 TOAST 테이블에 별도 저장된다. CAGRA 빌드 시 `cuvs_build_callback()`이 매 tuple마다 `PG_DETOAST_DATUM`(palloc + pglz decompress)을 수행하며, 이것이 heap scan 오버헤드의 50-60%를 차지한다(ADR-034 후속 분석).

TOAST의 이점은 "벡터를 읽지 않는 쿼리에서 detoast 비용을 피한다"는 것인데, 벡터 전용 테이블에서는 이 이점이 적용될 일이 없다. INSERT → `CREATE INDEX USING cagra` → `SELECT ... ORDER BY embedding <-> query LIMIT K` 전 경로에서 벡터 전체를 읽는다. 벡터와 비즈니스 데이터(chunk text, metadata 등)가 같은 테이블에 있는 경우, 벡터 전용 테이블 분리는 빌드 성능에는 유리하지만 검색 경로에서 chunk 조회 조인이 critical path에 추가되어 end-to-end QPS가 저하될 수 있다. 빌드 효율과 검색 QPS 중 무엇이 우선인지는 워크로드에 따라 다르며, pg_cuvs가 레이아웃을 강제하지 않는 이유가 여기 있다.

"벡터 전용 테이블을 분리하면 빌드 I/O도 준다"는 직관은 실제 영향이 제한적이다. `table_index_build_scan` 콜백은 `values[0]`(embedding)만 detoast하지만, heap main tuple 자체는 모든 컬럼을 포함한다. 그러나 chunk TEXT, metadata JSONB 같은 비벡터 컬럼이 EXTENDED(기본값)이면 main tuple에 18바이트 TOAST 포인터만 남고 실제 청크는 fetch되지 않는다. 빌드 경로의 I/O 비용은 embedding 컬럼 자체의 TOAST 처리에서 비롯되며, 다른 EXTENDED 컬럼의 존재는 main tuple 크기에 미미한 영향만 준다. 결국 "벡터 전용 테이블" 권장의 실질 근거는 테이블 분리 자체가 아니라 embedding 컬럼의 PLAIN storage 적용이 목적이다.

핵심 원칙: **MVCC를 해치지 않는 선에서 최대의 성능 보장**. PLAIN storage는 PG의 정상 기능이며 visibility check, WAL, 트랜잭션 격리에 영향을 주지 않는다.

### 결정

1. **문서에 벡터 전용 테이블 + PLAIN storage를 best practice로 명시한다.**

권장 스키마 패턴:
```sql
-- 벡터 전용 테이블 (PLAIN storage)
CREATE TABLE vectors (
    id bigint PRIMARY KEY,
    embedding vector(1024)
);
ALTER TABLE vectors ALTER COLUMN embedding SET STORAGE PLAIN;

-- 비즈니스 데이터 테이블
CREATE TABLE documents (
    id bigint PRIMARY KEY,
    title text,
    content text,
    metadata jsonb
);

-- 검색 후 조인
SELECT d.title, d.content
FROM (
    SELECT id FROM vectors
    ORDER BY embedding <-> $1 LIMIT 10
) v
JOIN documents d ON d.id = v.id;
```

PLAIN storage의 효과: dim=1024 기준 빌드 시 TOAST decompression(palloc + pglz) 비용이 완전히 제거된다. heap scan 구간에서 ~25-35% 절감(~15-20s → ~10-13s) 기대.

PLAIN storage의 트레이드오프: tuple이 커져(4KB+) 페이지당 row 수가 1-2개로 감소하고 heap 자체가 ~4x 커진다. 벡터를 참조하지 않는 쿼리(COUNT, id-only SELECT 등)에서 불필요하게 큰 tuple을 fetch하게 된다. 벡터 전용 테이블에서는 이런 쿼리가 드물므로 영향이 제한적이다.

**벡터 전용 테이블 분리의 검색 QPS 트레이드오프**: 실제 RAG 워크로드에서는 embedding과 chunk text가 같은 테이블에 있는 경우가 많다. 분리하면 빌드는 유리하지만 모든 ANN 검색 결과에 chunk 조회 조인이 추가된다. embedding + chunk를 같은 테이블에 두면 ANN recheck 시 heap 접근 한 번으로 두 컬럼을 동시에 읽을 수 있어 조인 오버헤드가 없다. 검색 QPS가 우선인 환경에서는 embedding + chunk를 같은 테이블에 유지하되 embedding 컬럼에만 PLAIN을 적용하고 chunk TEXT는 EXTENDED로 유지하는 것이 합리적이다.

기존 TOAST된 데이터: `SET STORAGE PLAIN` 후에도 기존 row는 TOAST에 그대로 남는다. `VACUUM FULL` 또는 테이블 재적재(pg_dump/restore, `CREATE TABLE ... AS SELECT`)가 필요하다. 따라서 신규 테이블에서 처음부터 설정하는 것을 권장한다.

2. **`CREATE INDEX USING cagra` 시점에 EXTENDED storage 자동 감지 → NOTICE 출력.**

`cuvs_ambuild()`에서 indexed column의 `attstorage`를 syscache에서 읽어 `TYPSTORAGE_EXTENDED`('x')인지 확인한다. EXTENDED이면 다음 NOTICE를 출력한다:
```
NOTICE: pg_cuvs: column "embedding" uses EXTENDED storage (TOAST).
HINT: For faster builds, consider: ALTER TABLE ... ALTER COLUMN embedding SET STORAGE PLAIN;
       See: docs/best-practices.md
```

pg_cuvs가 storage를 강제 변경하지는 않는다. 사용자가 의도적으로 EXTENDED를 유지하는 경우(벡터와 비즈니스 데이터가 같은 테이블에 있고 분리할 수 없는 경우)를 존중한다.

3. **`docs/best-practices.md`에 권장 스키마 패턴을 문서화한다.**

### 실증 검증

ADR-043의 근거(detoast 오버헤드 50-60%, PLAIN 전환 시 빌드 ~25-35% 절감)는 코드 분석 기반 추정이므로, PLAIN storage 전환 시 실제 빌드/검색/INSERT 성능 차이를 실측으로 확인한다.

테스트 조건: N=1M, dim=1024, Cohere Wikipedia, A100-40GB. 동일 데이터를 두 테이블에 적재하고 비교한다.

측정 완료 (2026-06-05, A100-40GB / PG16 / N=1M dim=1024). 상세: `docs/experiments/profiling-results.md` §4.

| 측정 항목 | EXTENDED (기본) | PLAIN | 비고 |
|-----------|-----------------|-------|------|
| (a) CAGRA 빌드 시간 | **83.5 s** | **76.7 s** | PLAIN 6.8s(8.1%) 빠름. detoast = backend 구간 15.5s→8.7s 차 |
| (b) heap 크기 | **58 MB main + 13 GB TOAST** | **7813 MB main, TOAST 없음** | PLAIN main heap 134× 크나 총 디스크는 작음(13GB→7.8GB) |
| (c) 검색 latency (CAGRA GPU) | **storage 무관** | **storage 무관** | CAGRA 그래프는 VRAM 상주; heap recheck는 K=10개만 detoast(무시 가능) |
| (d) 검색 latency (pgvector HNSW CPU) | 미측정 | 미측정 | (c)와 동일 논리 — recheck K개만 영향; 별도 HNSW 인덱스 필요해 보류 |
| (e) INSERT throughput (100k) | **3130 ms** | **2811 ms** | PLAIN 10% 빠름(TOAST 삽입 오버헤드 회피) |
| cache-miss 핫스팟 | **측정 불가** | **측정 불가** | GCP VM 하드웨어 PMU 미지원(`<not supported>`). task-clock 샘플링·빌드 델타로 대체 |

**결론 (추정 보정)**: PLAIN 빌드 절감은 **8%로 ADR-043 추정(25-35%)보다 작다**. 빌드의 82%가 GPU build(ADR-044)라 detoast(8%)의 절감 여지가 제한적이기 때문. 다만 PLAIN은 빌드(8%)·INSERT(10%)·총 디스크 모두 유리하므로 **권장은 유지하되, NOTICE/best-practice 문구의 "~25-35% 빌드 절감"을 "~8% 빌드 절감 + 디스크/INSERT 이득"으로 보정**한다.

### 결과

- `cuvs_ambuild()`가 EXTENDED storage를 감지하면 NOTICE를 출력한다. pg_cuvs가 스키마를 변경하지 않으므로 MVCC 안전성에 영향 없다.
- 벡터 전용 테이블 + PLAIN storage 패턴이 best practice 문서에 기록된다.
- 구현 난이도가 낮아(syscache 읽기 + ereport 한 줄) release hardening에 포함한다.
- TOAST vs PLAIN 실증 벤치마크를 release hardening 단계에서 실행하고, 결과를 이 ADR과 best-practices.md에 반영한다.

### 대안

- `ambuild()`에서 자동으로 PLAIN으로 변경. 거부 — DDL 부작용이며, 사용자 동의 없는 스키마 변경은 위험하다. 다른 세션이 동일 테이블을 사용 중일 수 있고, `ALTER TABLE ... SET STORAGE`는 `AccessExclusiveLock`이 필요해 online DDL과 충돌한다.
- 별도 binary column(`bytea PLAIN`): 거부 — 스키마 변경 강제, pgvector opclass 재사용 설계(ADR-006)와 충돌, DX 저하(ADR-034 후속 분석 (b) 참조).
- pgvector fixed-length storage 기여: 보류 — 업스트림 의존, pg_cuvs 단독 불가(ADR-034 후속 분석 (c) 참조).
- WARNING 대신 ERROR로 EXTENDED를 차단. 거부 — 기존 pgvector 사용자의 테이블에서 인덱스 생성 자체를 막으면 도입 장벽이 너무 높다.
- 독자적 테이블 레이아웃 강제(embedding 단독 테이블 요구): 거부 — 비벡터 EXTENDED 컬럼은 이미 main tuple에 18바이트 포인터만 남아 분리의 빌드 I/O 이득이 작다. 반면 chunk text를 같이 두는 RAG 워크로드에서는 분리 시 검색 QPS가 저하된다(조인 추가). "CREATE INDEX만 추가하면 된다"는 DX 원칙과도 충돌한다.

---

## ADR-046 — 데몬 startup 인덱스 reconciliation: orphan artifact 누수 근절

**날짜**: 2026-06-05
**상태**: 구현 완료 (2026-06-05) — backend 주도 GC 함수. startup lazy-load 안전화(보완안)는 미채택(GC가 누수를 근절하므로 불필요).

### 배경

2026-06-05 4-preflight 세션에서 발견·실측. 데몬 `index_dir`에 카탈로그에 존재하지 않는 orphan artifact가 누적되어, 세션 시작 시 23GB가 쌓여 있었고 dropped-DB 인덱스(500000 vecs)가 ~1983MB VRAM에 좀비로 적재돼 있었다. CAGRA 빌드가 디스크 풀(98%)로 실패하는 직접 원인이 됐다.

근본 원인 3가지(실측):

1. **데몬-down 중 DROP**: `cuvs_ipc_drop`이 `status 4`(UNAVAILABLE)로 실패. PG DROP은 commit되나 artifact 잔존(ADR-023 best-effort).
2. **DROP DATABASE**: `object_access_hook`은 DROP을 실행하는 백엔드에서만 발화하는데 DROP DATABASE는 타 DB에서 실행 → 대상 DB 내부 cagra 인덱스의 OAT_DROP 미관측 → per-index 통지 전무.
3. **재시작 좀비 재로드**: `startup_load_indexes()`(`src/pg_cuvs_server.c:1494`)가 카탈로그 대조 없이 모든 파싱·CRC-valid artifact를 로드. ADR-009가 "시작 시 pg_catalog.pg_index와 대조"를 주장했으나 미구현(데몬은 standalone sidecar, PG 연결 없음). orphan이 좀비로 적재되고 다음 SIGTERM에서 재저장되어 누수가 영속화.

검증(실측):

| 시나리오 | 결과 |
|---|---|
| DROP INDEX/TABLE (데몬 up) | 정리됨(object_access_hook + commit notify) |
| DROP INDEX/TABLE (데몬 down) | orphan 잔존(status 4 WARNING) |
| DROP DATABASE (데몬 up이어도) | orphan 잔존(per-index 통지 없음) |
| 데몬 재시작 | orphan을 좀비로 재로드(VRAM+디스크 누수) |

### 결정 (설계 — 구현 보류)

핵심 제약: 데몬은 standalone sidecar(ADR-002)라 카탈로그 접근이 없다. 카탈로그를 볼 수 있는 주체는 **backend**다. 따라서 reconciliation은 backend 주도가 자연스럽다.

**권장 방향 — backend 주도 GC 함수(우선)**:
- `pg_cuvs_gc_orphans()` SQL 함수: backend가 `index_dir`을 스캔하고 각 `<db>_<idx>` artifact를 현재 DB의 `pg_index`(+ `pg_database`로 db_oid)와 대조해, 카탈로그에 없는 OID에 대해 데몬에 `CUVS_OP_DROP_INDEX`를 보내 free+unlink하거나 직접 unlink한다.
- 장점: 기존 IPC(`cuvs_ipc_drop`)·`object_access_hook` 인프라 재사용, 카탈로그 권위는 backend가 보유, sidecar 원칙 유지.
- 한계: cross-database orphan은 각 DB에서 함수 호출 필요(또는 `pg_database` 전수 대조 후 현존 DB가 아닌 db_oid는 안전하게 unlink). 운영자가 주기 실행(cron/maintenance) 또는 데몬 startup 직후 1회 backend 트리거.

**보완 — startup 안전화**: 데몬 startup_load_indexes가 즉시 좀비를 서빙하지 않도록, 로드를 lazy(첫 쿼리 시 backend가 카탈로그 확인 후 트리거)로 바꾸거나, startup 로드분을 "unverified" 상태로 두고 backend의 첫 reconciliation까지 GC 대상으로 표시하는 방안.

**기각/보류 대안**:
- 데몬이 libpq로 직접 카탈로그 조회: 보류 — sidecar에 DB 연결/크리덴셜/멀티-DB 연결 관리가 들어와 ADR-002 원칙과 충돌. backend 주도가 더 단순.
- DROP DATABASE 전용 hook: 거부 — PG는 타 DB 객체에 대한 per-index hook을 제공하지 않음. GC가 포괄.
- 주기적 데몬 자체 GC(파일 mtime 등 휴리스틱): 거부 — 카탈로그 권위 없이 삭제하면 정상 인덱스 오삭제 위험.

**즉시 적용(문서/운영)**:
- 잘못된 HINT 문구 수정: "artifacts ... may persist until the daemon restarts" → 재시작이 정리하지 않음을 반영(예: "until manual GC / pg_cuvs_gc_orphans()").
- ops-gpu-playbook에 수동 정리 절차 추가: 데몬 정지 → 카탈로그에 없는 `<db>_<idx>.*`를 `sudo find ... -delete`(0700 디렉터리라 `rm glob` 무효) → 데몬 시작.

### 결과 (구현 완료, 2026-06-05)

- **`pg_cuvs_gc_orphans(do_delete boolean DEFAULT false)`** SRF 구현(`src/pg_cuvs.c`, `sql/pg_cuvs--0.1.0.sql`). `index_dir`을 스캔(`.cagra`/`.shards` anchor) → `cuvs_parse_index_filename`로 `(db,idx)` 추출 → 카탈로그 대조. 반환 `(db_oid, index_oid, reason, action)`.
  - `reason`: `missing_in_catalog`(현재 DB, OID 부재) / `dead_database`(`pg_database`에 db_oid 부재) / `unverifiable_other_db`(현존 타 DB — 보수적 skip, 해당 DB에서 재실행).
  - `do_delete=false`(기본)=dry-run(would_delete/skipped 보고만). `do_delete=true`=데몬 up이면 `cuvs_ipc_drop`(VRAM free+unlink), down이면 backend 직접 unlink(파일 패밀리 prefix `<db>_<idx>.`).
  - `delete`는 SQL 예약어라 인자명은 `do_delete`. 안전: live 인덱스는 절대 보고/삭제 안 함(SearchSysCache로 보존).
- **WARNING HINT 정정**(`src/pg_cuvs.c`): "until the daemon restarts" → "재시작이 정리하지 않고 좀비로 재로드; `pg_cuvs_gc_orphans(true)` 실행 또는 ops-gpu-playbook 수동 절차".
- **ops-gpu-playbook §6**: 자동(`pg_cuvs_gc_orphans`) + 수동(`sudo find ... -delete`) 정리 절차 추가.
- **검증(VM A100/PG16, 2026-06-05)**:
  - installcheck 12/12 GREEN(기존 11 + 신규 `gc_orphans`). negative-safety 회귀: live 인덱스 미보고/미삭제, dry-run·delete 비파괴, 데몬-up DROP 후 orphan 0.
  - 수동 end-to-end(데몬-down 시나리오): 빌드→데몬 정지→DROP(orphan 잔존, 정정 HINT 발화)→dry-run(`missing_in_catalog`/would_delete)→`gc_orphans(true)`(backend 직접 unlink, deleted)→**artifact 0**→데몬 재시작 후 해당 인덱스 **미적재**(search_stats 0행). 좀비 재로드 누수 근절 확인.
- ADR-009 정정은 spec-audit PR(별도)에 반영.

---

## ADR-047 — Phase 3A 검증 certify + tombstone-aware over-fetch (delete-drift recall)

**날짜**: 2026-06-06
**상태**: 구현·검증 완료 (2026-06-06, VM A100/PG16). 코드 변경 1건(backend over-fetch), 검증 하드닝 다수.

### 배경 — false-done 역방향

3A "pending delta" 메커니즘(`.delta` append·CPU/GPU 병합·`.tombstone`·tri-mode GUC·`pg_stat_gpu_search` delta 컬럼)은 **2026-05-27 WIP 커밋들로 이미 구현**돼 있었고(`4b9c8b7` delta append, `a6bfda5` tombstone, `f75a65c` GPU merge, GPU delta cache는 3F/3G 샤딩에 섞여 — 3F/3G 완료 행이 "delta cache, eviction"을 이미 크레딧), 정확했다(snapshot-aware tombstone filter `pg_cuvs.c`: `TransactionIdDidCommit && !XidInMVCCSnapshot`, metric 정합 L2/cosine/IP). 그런데 ROADMAP는 3A를 "릴리스 후 기능(미완)"으로 표기했고, `2f97cf0`(2026-06-04)은 이미 짜인 3A-1을 ROADMAP TODO로 **재등록**했다. 원인 3가지: (1) 코드가 3F/3G·phase3a WIP로 조각조각 머지돼 독립 "3A 완료" 마일스톤이 없었고 완료 표(SSOT) reconcile 누락, (2) ROADMAP 편집이 기구현분을 미완으로 되돌림, (3) PLAN의 3A 완료 기준이 요구하는 회귀/격리/property 테스트가 실제로 없어 "검증 미완"은 부분적으로 정당했다. 직전 spec-audit(ADR-009 등)은 반대 방향(ADR가 done 주장하나 코드 없음)을 타깃해 역방향을 못 잡았다.

**결론**: 3A는 `code-complete, verification-incomplete`였다. 본 세션은 (a) 검증을 채워 certify하고, (b) 검증 중 발견한 recall 갭 1건을 수정한다.

### 결정 1 — tombstone-aware base over-fetch (코드 변경)

**문제**(검증 중 발견·실측): 삭제+VACUUM된 dead TID가 query의 top-cuvs.k base 후보를 모두 차지하면, 병합 후 tombstone 필터가 dead를 전부 제거해 SQL LIMIT보다 적은 live row를 반환한다. delete-drift gate(`max_stale_fraction`)가 잡는 대량 삭제와 달리, **gate 임계 아래(예: 2.5%)이면서 query top-k에 집중된 삭제**에서만 발현 — VM 실측: `cuvs.k=10`, 10/400 삭제, `stale=false`, `live_topk=0`(LIMIT 5인데 0행).

**결정**: `cuvs_gettuple`이 base 검색 k를 pending dead-TID 수만큼 over-fetch — `k += min(n_tomb, cuvs_k)`. tombstone 필터가 live top-k를 굶기지 못한다. 상한 `cuvs_k`로 GPU 작업 폭주 방지(더 무거운 삭제는 drift gate가 선처리). tombstone 없으면 no-op → 공통 경로 불변. 신규 헬퍼 `cuvs_tombstone_count`(=`cuvs_index_tombstone_unusable`과 동일 검증, 유효 entry 수 반환). **GUC 미추가**(자동·무설정; Karpathy 단순성).

**대안 기각**: in-AM slop-retry 루프(PG index AM은 SQL LIMIT를 모르고 executor가 LIMIT 적용 — over-fetch가 자연스러운 PG 관용구), 명시적 `cuvs.delta_slop` GUC(자동 tombstone 카운트로 불필요).

### 결정 2 — delta_search GUC: 정수 → enum 전환

`cuvs.delta_search`는 원래 `DefineCustomIntVariable`(정수 0=auto/1=cpu/2=gpu)인데 PLAN·ROADMAP 산문은 `auto|cpu|gpu`(문자열)로 기술돼 `SET cuvs.delta_search='auto'`가 `invalid value` ERROR였다. 1차(PR #18)에선 문서를 int(0/1/2)로 정정하고 enum 전환은 후속으로 뒀으나, **곧바로 enum으로 완전 전환**(후속 PR): 형제 GUC `cuvs.search_mode`(enum)와 일관되고 산문이 그대로 참이 되며, 미릴리스·미채택 상태라 정수 인터페이스 파괴 비용이 ≈0인 지금이 가장 싼 시점.

- **변경**: `DefineCustomEnumVariable("cuvs.delta_search", ..., cuvs_delta_search_options={auto,cpu,gpu}, 기본 auto)`. 백업 변수 `cuvs_delta_search_mode`는 int 유지(enum이 int*에 저장) → 사용처(`do_cpu` 로직) 무수정.
- **파괴(의도적, 잔재 없음)**: `SET cuvs.delta_search = 0|1|2`(정수)는 이제 `invalid value` ERROR. 정수 표기는 소스·테스트·문서에서 전량 제거(grep + subagent + 런타임 `pg_settings` 3중 검증).
- **무관 별개**: SRF 출력 컬럼·IPC `delta_search_mode`(0=none/1=cpu/2=gpu, 마지막 검색이 쓴 모드)는 GUC와 다른 개념 — text(gpu/cpu/none)로 렌더되며 그대로 둔다.
- **양형 동시 수용(string GUC+check_hook)은 기각**: 정수 호환을 위한 우회지만, 미채택 상태에선 깔끔한 enum이 더 단순·표준. 기존 `=1` 호환 가치 < 추가 복잡도.

### 결과 (검증, VM A100/PG16, 2026-06-06)

- **코드**: `src/pg_cuvs.c` — `cuvs_tombstone_count` + `cuvs_gettuple` over-fetch(커밋 `aaeb2da`). delete-drift recall `live_topk` 0(pre)→5(post).
- **회귀(`make installcheck` 15/15 GREEN)**: `pending_delta`(cap overflow fail-closed, Sc15 resident GPU delta cache built=`delta_rows`/`delta_merged_count`/`delta_vram_bytes` 프록시, tri-mode 0/1/2 정합, `max_delta_rows=0` Phase2 복귀), `delta_recall`(over-fetch red→green).
- **격리(`make installcheck-isolation` 2/2 GREEN, pg_isolation_regress 신규 도입)**: 동시 DELETE 가시성(old RR snapshot 유지·fresh snapshot 제외), 미커밋 delta cross-session 격리. (주의: tombstone delete_xid의 snapshot-**보호** 분기는 VACUUM이 OldestXmin 통과 후에만 tombstone을 쓰므로 순수 격리로는 도달 불가 — heap recheck가 해당 창에서 부하 담당. 스펙 주석에 명시.)
- **e2e(`gpu-test-delta-restart` PASS)**: valid `.delta` 데몬 재시작 생존(GPU delta cache 재빌드) + corrupt `.delta` fail-closed(validity gate → CPU reroute, 정답 유지).
- **단위(`make test-unit` GREEN)**: `.tombstone` 헤더 포맷(round-trip + bad magic/version/reserved/음수 거부).
- **운영 교훈**(memory 후보): `pg_cuvs`가 `shared_preload_libraries`라 `.so` 재설치 후 backend가 구코드 유지 — extension `.c` 변경 시 **PostgreSQL 재시작 필수**(데몬 별개). VM↔로컬 빌드는 expected `.out`을 VM에서 생성·회수, `rsync --delete`가 VM 전용 파일을 지움에 주의.

---

## ADR-048 — Phase 3O: Pre-filter ANN (필터 검색)

**날짜**: 2026-06-06 (분석·보류 2026-06-07, 구현 완료 2026-06-08)
**상태**: 완료 (2026-06-08) — CAGRA-first BITSET prefilter. PR #36(BF prefilter), #37(CAGRA-first 업그레이드).

### 구현 요약 (2026-06-08)

접근 B(custom scan + TID→bitset)의 "qual 미전달 장벽"은 `cuvs_filtered_knn` SRF가 이미 호출자로부터 `ctid[]`를 받는 구조로 우회됐다. D(post-filter, PR #35)의 인프라(`CuvsCmdFrame.filter_shm_key`, daemon filter 경로, `heapTID→item_id` 역방향 맵)를 그대로 재활용해 prefilter를 추가 구현:

- **역방향 맵**: daemon 빌드 타임에 `rev_tids[]`(sorted) + `rev_item_ids[]` 구성. 쿼리 타임에 필터 TID를 이진탐색으로 item_id로 변환.
- **BITSET 생성**: cuVS 규칙 `bit=1=exclude` 기준 all-ones 초기화 후, 필터 item_id 비트만 클리어.
- **CAGRA-first 전략**: `handle_search` 3O 경로는 `e->handle != NULL`이면 CAGRA + bitset_filter 먼저 시도(`cuvs_cagra_search_filtered`). 실패 시 BF prefilter fallback(`cuvs_bf_search_filtered`). 실패 시 D-wedge fallback.
- **GUC**: `cuvs.filter_auto_threshold`(기본 0.05). selectivity < threshold → use_prefilter=1, else D-wedge.
- **search_mode**: 4=cagra_prefilter, 3=bf_prefilter(fallback).

**성능 특성**:

| 경로 | 알고리즘 | Recall | 탐색 복잡도 |
|------|---------|--------|-------------|
| D-wedge | BF 전체 + post-filter | <1.0 @ 저 sel | O(N) |
| BF prefilter | BF + bitset | 1.00 (exact) | O(filter\_N) |
| CAGRA prefilter | CAGRA graph + bitset | ~0.95+ (approx) | O(log filter\_N) |

**검증**: installcheck 19/19 + isolation 2/2 GREEN. filter_comparison golden 변경 없음(소규모 테스트 데이터셋에서 CAGRA recall=1.00).

**문제**: 현재 pg_cuvs는 post-filter만 지원한다 — GPU가 top-k 후보를 반환한 뒤 PG executor가 WHERE 조건으로 recheck. WHERE 절 선택성이 높으면 GPU 후보 대부분이 recheck에서 탈락해 IPC 왕복과 VRAM 작업이 낭비된다. 예: `WHERE category = 'A' ORDER BY embedding <-> $1 LIMIT 10`에서 category='A'가 5%이면 GPU 후보 200개 중 190개가 탈락.

### 설계 분석 (2026-06-07, 착수 직전 코드 확인)

**핵심 장벽 (원안이 놓친 부분)**: 원안은 "backend가 filter 조건을 비트맵으로 평가"한다고 했으나, **PG 인덱스 AM API는
인덱스 컬럼이 아닌 WHERE qual을 AM에 넘겨주지 않는다.** `cuvs_gettuple`(src/pg_cuvs.c:2242)은 `scan->orderByData[0]`
(쿼리 벡터)만 받고, `WHERE category='A'` 같은 다른-컬럼 qual은 ScanKey로 전달되지 않아 **executor가 heap row에
post-filter로 적용**한다. 즉 "WHERE→bitvector→daemon"을 하려면 AM이 qual을 알아야 하는데 그 hook이 없다. 비트맵을
만들려면 custom scan node/planner hook으로 qual을 포착하고, 매칭 heap TID를 corpus position으로 매핑해야 한다.

이로써 두 접근의 스코프가 ~10× 갈린다:

- **접근 A — iterative over-fetch (pragmatic, pgvector `iterative_scan`류)**: executor가 필터를 유지하고,
  `cuvs_gettuple`이 버퍼 소진 시 k를 키워 재검색해 `LIMIT` 충족까지 결과를 공급한다. 필터/bitset/custom-scan/cuVS
  filtered API **모두 불요** — `cuvs_gettuple` 한 곳 + cap GUC. ~1세션·저위험. '진짜 pre-filter'는 아니나
  (post-filter + on-demand over-fetch) **사용자 문제(고선택성 필터 시 결과 부족)를 해결**한다.
- **접근 B — true bitvector pre-filter (원안)**: custom scan node/planner hook으로 qual 포착 → corpus position
  bitset(TID→position 매핑) → `CuvsCmdFrame.filter_shm_key` → daemon이 cuVS filtered CAGRA search. 최고 품질이나
  **아키텍처 침습적·멀티세션·고위험**. cuVS bitset filter API 검증 선행(현재 미검증). GUC `cuvs.prefilter_threshold`
  (밀도 상한)로 고선택성만 pre-filter, 저선택성은 post-filter(저선택성에서 graph traverse 품질 저하 회피).

**결정 (보류, 2026-06-07)**: 게이트 난이도가 원안 추정 대비 크고(qual 미전달 장벽 → 스코프 10×), 고선택성 필터
워크로드의 실수요도 미확인이라 **보류**. 재개 시 ROI상 **접근 A부터**(대부분 가치를 저비용에) 착수하고, 품질이 실제로
요구될 때 B를 검토. **트리거**: 고선택성 필터 + 벡터 검색 워크로드가 실제 문제로 제기되는 시점.

**대안 기각** (B 내부): post-filter + K 과다 요청(선택성 높을수록 K 추정 불안정), 항상 pre-filter(저선택성 품질 저하).

---

## ADR-049 — Phase 3P: IVF-PQ 및 추가 cuVS 알고리즘

**날짜**: 2026-06-06
**상태**: 수락됨 — 구현 완료 (installcheck 20/20 PASS, 2026-06-08)

**문제**: CAGRA는 VRAM에 float32 원본 벡터 전체를 유지해야 한다 (N=1M, dim=1024 → ~4 GB). 1B+ 벡터 또는 VRAM 제약 환경에서 비실용적이다. IVF-PQ(Inverted File Index + Product Quantization)는 벡터를 압축 코드로 대체해 VRAM을 10–100× 절감하되 recall 트레이드오프가 있다.

**결정**: cuVS IVF-PQ를 새 PG access method `ivfpq`로 등록한다 (`CREATE INDEX USING ivfpq`). CAGRA AM과 완전히 독립된 경로로 구현하되, 동일한 UDS+shm IPC 인프라를 재사용한다.

**구현 방향**:
- 새 AM handler `pg_cuvs_ivfpq_handler` 등록.
- reloption: `n_lists`(IVF 클러스터 수, 기본 1024), `pq_bits`(코드워드 비트, 기본 8), `pq_dim`(서브공간 수, 기본 dim/2).
- GUC: `cuvs.ivfpq_n_probes`(탐색 클러스터 수, 기본 64).
- `CUVS_OP_BUILD_IVFPQ`, `CUVS_OP_SEARCH_IVFPQ` op 추가.

**알고리즘 선택 가이드** (문서화):

| 알고리즘 | 적합 규모 | VRAM | Recall |
|----------|-----------|------|--------|
| CAGRA | ~10M 이하 | 높음 | 최고 |
| IVF-PQ | 100M+ | 낮음 | 중간 |

**대안 기각**: 단일 AM에서 알고리즘 선택 reloption — build/search 시그니처가 달라 AM 레벨 추상화 비용이 큼.

**트레이드오프**: 두 AM 동시 유지로 daemon·테스트 복잡도 증가. IVF-PQ recall은 `n_probes` 튜닝에 민감.

---

## ADR-051 — Phase 3Q: CAGRA Streaming Updates (cuvsCagraExtend + cuvsCagraMerge)

**날짜**: 2026-06-06
**상태**: 구현·검증 완료 (설계 2026-06-06 → 구현 출고; installcheck 21/21 + isolation 2/2 GREEN. ROADMAP 완료표가 SSOT. 헤더 status 사후 정정 2026-07-13 — 하위 ADR-074/077이 'cagra 3Q extend 경로'를 출고 코드로 참조, cf. ADR-078)

**배경**: cuVS 26.04 C API에 다음 세 함수가 이미 완전히 노출되어 있음을 VM 헤더 검증으로 확인 (2026-06-06):
- `cuvsCagraExtend(res, params, additional_dataset, index)` — full rebuild 없이 VRAM 내 CAGRA에 새 벡터 추가
- `cuvsCagraMerge(res, params, indices, num_indices, filter, output_index)` — 여러 인덱스 병합 + `cuvsFilter`로 삭제 벡터 제거
- `cuvsCagraExtendParams.max_chunk_size` — throughput vs recall 튜닝 (0=auto)

**문제**: 현재 3A delta는 INSERT를 `.delta` 파일에 누적하고 search-time에 CPU/GPU로 병합한다. delta가 쌓일수록 검색 레이턴시가 증가하고, DELETE는 tombstone + over-fetch workaround로만 처리된다. cuVS C API가 이미 더 나은 경로를 제공하는데 활용되지 않고 있다.

**결정**: INSERT/UPDATE/DELETE를 cuVS native API로 처리한다.
- **INSERT**: `cuvsCagraExtend`로 VRAM 내 CAGRA 인덱스에 직접 추가 — `.delta` 파일 불필요
- **DELETE**: tombstone bitvector 유지 → 주기적 `cuvsCagraMerge(filter=tombstone)` 로 dead 벡터를 인덱스에서 제거
- **UPDATE**: Extend(신규) + tombstone(구)
- 3A `.delta` CPU 병합 경로는 deprecated(3Q 완료 후 제거)

**구현 방향**:
- `CUVS_OP_EXTEND`: IPC op 추가. backend가 새 벡터를 shm에 기록, daemon이 `cuvsCagraExtend` 호출 후 disk serialize(내구성).
- `CUVS_OP_COMPACT`: `cuvsCagraMerge(filter=tombstone bitvector)` → 새 인덱스로 atomic swap → old VRAM 해제.
- GUC: `cuvs.extend_chunk_size`(`max_chunk_size` 제어, 0=auto).
- VRAM 예산: extend로 인덱스가 grow하므로 `vram_bytes` 추적 갱신.
- `aminsert`가 IPC EXTEND를 호출하도록 변경 (현재: delta file append).

**3A와의 관계**: 3Q 완료 후 `.delta` 파일 경로 deprecate. 3A tombstone 메커니즘은 유지 (COMPACT op의 filter 소스로 재활용). 4C background compaction은 `CUVS_OP_COMPACT`를 자동 트리거하는 상위 레이어가 된다.

**트레이드오프**:
- Extend 후 serialize → INSERT마다 disk I/O. 배치 처리(`aminsert` 버퍼링)로 완화 가능.
- VRAM grow: 대량 INSERT 후 eviction 전까지 VRAM 압박. extend 전 예산 체크 필요.
- `max_chunk_size=0`(auto)이면 cuVS가 최적 청크 자동 선택.

**대안 기각**: 현행 3A delta 유지 — cuVS native API 대비 search-time 병합 비용, 코드 복잡도, recall 저하 모두 열등.

---

## ADR-052 — Phase 3R: CAGRA 빌드 파라미터 reloption

**날짜**: 2026-06-07
**상태**: 구현·검증 완료 (2026-06-07)

> **구현 결과 (설계 대비 정정)**:
> - `build_algo`는 소문자 enum **`auto | ivf_pq | nn_descent`, 기본 `auto`**(설계의 `IVF_PQ` 강제 대신 cuVS 휴리스틱 — 대용량 ivf_pq / 소량 nn_descent 자동 선택이 더 안전). DDL-time validator로 오타 fail-closed.
> - cuVS **26.04는 `build_algo` enum이 아니라 `cagra::index_params::graph_build_params` std::variant**(`ivf_pq_params(extents)` / `nn_descent_params(igd)` / `std::monostate`=auto). wrapper에서 이 variant로 매핑.
> - `intermediate_graph_degree >= graph_degree`(cuVS 요구)를 빌드 전 ereport로 fail-closed. range: graph_degree 8–512, intermediate 8–1024.
> - 전달 경로: reloption → `cuvs_resolve_build_params_rel` → `CuvsCmdFrame`(graph_degree/intermediate_graph_degree/build_algo, wire ABI co-deploy) → 데몬 → `cuvs_cagra_build{,_multi}`. HNSW ephemeral 빌드는 cuVS 기본값 전달(사용자 튜닝 미상속). `build_algo=0`/degree<=0 → 기본 경로 무변경.
> - **검증(VM A100/PG16)**: reloption 파싱+카탈로그 durability; build_algo 3종 빌드+검색; validation fail-closed; **파라미터 실적용 실증** — `.cagra` adjacency 크기 Δ = n_vecs × Δgraph_degree × 4 bytes(graph_degree 8 vs 256: 0.80MB vs 5.76MB, Δ 정확히 4.96MB); installcheck **16/16**(신규 `build_params`) + isolation 2/2. `build_params`는 REGRESS 맨 끝(gc_orphans의 extension-presence 골든 비교란).

**문제**: CAGRA 빌드 파라미터(`graph_degree`, `intermediate_graph_degree`, `build_algo`)가 cuVS 기본값에 고정되어 있다. 사용자가 recall↔build-time 트레이드오프를 제어할 수 없다. 4A preflight 측정(`docs/experiments/profiling-results.md`) 기준 GPU build ~68s가 천장인 상황에서 `graph_degree` 축소(32→16)로 build time과 VRAM을 모두 절감할 수 있으나 현재 수단이 없다.

**결정**: `CREATE INDEX ... WITH (graph_degree=..., build_algo=...)` reloption으로 핵심 빌드 파라미터를 노출한다.

| reloption | 타입 | cuVS 기본값 | 설명 |
|-----------|------|-------------|------|
| `graph_degree` | int | 64 | 그래프 연결도 — 높을수록 recall 향상, VRAM·build time 증가 |
| `intermediate_graph_degree` | int | 128 | build 중간 그래프 크기 — 낮추면 build 속도 향상, recall 소폭 저하 |
| `build_algo` | enum | `IVF_PQ` | `IVF_PQ`(기본) 또는 `NN_DESCENT` |

**구현 방향**:
- `cuvs_relopts` 파싱에 3개 항목 추가.
- `CuvsCmdFrame`(또는 별도 build params struct)에 파라미터 포함, daemon의 `cuvsCagraIndexParams` 직접 설정.
- reloption 미지정 시 cuVS 기본값 통과 (0/NULL → default).

**트레이드오프**:
- `graph_degree` 과소 설정 시 recall 저하 위험 → 문서에 권장 범위 명시.
- 파라미터 변경 후 REINDEX 필요 (reloption은 인덱스 생성 시 1회 소비).

---

## ADR-053 — Phase 3S: statement_timeout / 취소 전파

**날짜**: 2026-06-07
**상태**: 구현·검증 완료 (2026-06-07)

**문제**: PG의 `statement_timeout`/query cancel이 daemon IPC로 전파되지 않았다. backend의 `cuvs_ipc_search`는
reply recv에서 `SO_RCVTIMEO`(30s) + EINTR-retry로 막혀 `CHECK_FOR_INTERRUPTS`가 없어, 걸린 GPU 검색이
`statement_timeout` 후에도 backend를 무기한 잡아 연결 고갈을 유발했다. **별도로 데몬에 SIGPIPE 핸들러가 없어**,
client가 reply 도중 끊으면(닫힌 소켓에 `write`) 데몬 **전체가 죽어** 모든 backend의 GPU 인덱스를 잃을 수 있었다(잠재 버그).

**결정 (구현)**: 두 계층.
- **backend (interruptible wait)**: `cuvs_ipc.c`에 `recv_all_interruptible`(reply 헤더 대기를 `poll` ~250ms
  슬라이스로 쪼개고, 등록된 wait 콜백으로 pending cancel 감지; 전체 30s budget). 취소 시 소켓을 닫고
  `CUVS_STATUS_CANCELED`(11) 반환. 콜백(`cuvs_search_wait_should_abort`)은 `QueryCancelPending`/`ProcDiePending`만
  검사하고 **longjmp 금지**(PG-free 라이브러리가 소켓/shm을 못 정리하면 누수) — PG 호출자가 `cuvs_gettuple`에서
  반환 후 `CHECK_FOR_INTERRUPTS`로 실제 인터럽트를 raise.
- **daemon (생존)**: `signal(SIGPIPE, SIG_IGN)` — 끊긴 client에 reply `write`가 `EPIPE(-1)`로 실패 → per-connection
  thread가 정리(데몬 생존). 취소된 client의 in-flight GPU 검색은 완료되나 결과는 폐기(소켓 닫힘).

**설계 대비 정정**:
- **`CUVS_OP_CANCEL` 미도입**: cuVS 검색은 커널 중간 취소 불가 → proactive cancel op 대신 **소켓 close + SIGPIPE
  무시**로 정리. 더 단순하고 충분.
- **`cuvs.ipc_timeout_ms` GUC 미도입**: 30s budget + 250ms poll 하드코딩(필요 시 후속 GUC화).
- **SIGPIPE 무시는 설계에 없던 핵심 추가** — 그 자체로 기존 잠재 데몬-크래시 버그를 닫음.

**결과 (VM A100/PG16, integration sc24)**: `statement_timeout=500ms`가 3s-지연 검색을 **~544ms에 취소**(이전엔
무기한/30s) + 데몬이 그 disconnect를 견디고 후속 검색을 정상 서빙. 전체 integration suite GREEN, installcheck
17/17(정상 검색 무회귀).

**한계/트레이드오프**: 취소된 검색의 GPU 작업은 끝까지 돌고 결과만 폐기(VRAM 낭비는 있으나 연결 고갈 방지가 목적).
build IPC(`recv_all`, 600s)는 아직 비인터럽트 — 긴 CREATE INDEX 취소는 후속(같은 콜백 메커니즘 재사용 가능).

---

## ADR-054 — fp16 입력 벡터 (트리거 백로그)

**날짜**: 2026-06-07
**상태**: 트리거 대기 — cuVS C API fp16 지원 확인 필요

**배경**: CAGRA는 현재 float32 입력만 사용한다. cuVS Python binding은 fp16 입력을 지원하나, C API(`cuvsCagraBuild`, `cuvsCagraSearch`)의 half-precision input 지원 여부는 VM 헤더 미확인 상태다.

**결정(조건부)**: cuVS C API가 fp16 입력을 지원하는 것이 확인되면 `CREATE INDEX ... WITH (precision=fp16)` reloption을 추가한다.

**기대 효과**:
- VRAM 사용량 float32 대비 ~50% 절감 (벡터 데이터 부분 한정).
- 동일 VRAM 예산에서 인덱스 크기 2× 향상.
- recall 저하 여부는 데이터셋 의존 — 벤치마크 필수.

**트리거**: VM에서 `cuvsCagraBuild`의 `dataset` 인자에 CUDA_R_16F dtype 전달 가능 여부 확인 + recall 저하 < 0.5% 실측.

---

## ADR-055 — EXPLAIN ANALYZE GPU 타이밍 (트리거 백로그)

**날짜**: 2026-06-07
**상태**: 트리거 대기 — 명시적 진단 수요

**배경**: `pg_stat_gpu_search`는 누적 통계를 제공하지만 `EXPLAIN (ANALYZE, BUFFERS)` output에 GPU kernel time / IPC latency가 표시되지 않는다. 쿼리별 병목 진단이 불가능하다.

**결정(조건부)**: PG custom scan node에 GPU 타이밍을 노출한다.

**구현 방향**:
- daemon 응답 프레임에 `gpu_kernel_us`, `ipc_roundtrip_us` 필드 추가.
- backend custom scan의 `ExplainCustomScan` 콜백에서 타이밍을 `EXPLAIN` output에 주입.
- `InstrStartNode`/`InstrStopNode`로 PG 표준 타이밍과 분리.

**트리거**: 프로덕션 배포 후 쿼리별 GPU latency 분해 수요가 명시적으로 제기되는 시점. ADR-044가 이미 외부 측정 완료 — SQL 노출 한계가치는 낮으나 제품 완성도에 기여.

---

## ADR-056 — VACUUM 연동 tombstone 정리 (트리거 백로그)

**날짜**: 2026-06-07
**상태**: 트리거 대기 — Phase 3Q 완료 후

**배경**: 현재 DELETE tombstone은 4C bgworker(auto REINDEX) 또는 수동 REINDEX로만 제거된다. PG autovacuum이 heap dead tuple을 제거할 때 인덱스 AM의 `ambulkdelete` hook이 호출된다. 이 hook에서 `CUVS_OP_COMPACT`(3Q 구현)를 트리거하면 별도 bgworker 없이 PG autovacuum 스케줄을 재활용할 수 있다.

**결정(조건부)**: `ambulkdelete`에서 tombstone 비율이 `cuvs.compact_on_delete_ratio`를 초과하면 `CUVS_OP_COMPACT`를 동기 호출한다.

**4C와의 관계**: 4C(bgworker auto-REINDEX)는 full REINDEX 방식, VACUUM 연동은 incremental compaction(3Q의 `cuvsCagraMerge`). 두 메커니즘은 동일 `CUVS_OP_COMPACT`를 공유하므로 병행 가능하다. VACUUM 연동은 4C보다 자연스러운 PG 통합이지만, `ambulkdelete`가 동기 호출이라 VACUUM이 느려지는 부작용 있음 — 비동기 dispatch 또는 threshold 설계가 필요.

**트리거**: 3Q 완료 + autovacuum 중 tombstone 지연 정리가 실측 문제로 확인되는 시점.

---

## ADR-060 — Subtransaction-aware DROP 수집 (RegisterSubXactCallback)

> *(2026-06-07 번호 정정: 본 ADR은 ADR-057로 작성됐으나 빌드 corpus memfd 핸드오프 ADR-057과 충돌해 ADR-060으로 이동. memfd ADR-057이 코드·ROADMAP·PLAN 전반에서 참조되는 정본이라 그쪽을 유지.)*

**날짜**: 2026-06-07
**상태**: 구현·검증 완료 (2026-06-07) — 당초 "트리거 대기 보류"였으나 트랜잭션 의미론 위반 버그라 즉시 구현.

**문제**: `SAVEPOINT s; DROP INDEX; ROLLBACK TO s; COMMIT;` 패턴에서 `object_access_hook`이 OAT_DROP을 `cuvs_pending_drops`에 수집할 때 어느 subtransaction에서 발생했는지 기록하지 않았다. SAVEPOINT가 롤백돼도 OID가 리스트에 남아 상위 commit 시 `cuvs_ipc_drop`이 발사 — **살아있는 인덱스의 GPU artifact가 조기 삭제**(REINDEX로만 복구). PostgreSQL은 `ROLLBACK TO s`로 인덱스를 보존하는데 pg_cuvs만 어겼다. (`BEGIN; DROP INDEX;` 미커밋은 안전 — `XACT_EVENT_COMMIT`에서만 발사.)

**결정**: `cuvs_pending_drops` 각 엔트리를 `(Oid, SubTransactionId)`로 태깅하고 `RegisterSubXactCallback`로 subxact 생애를 추적한다.

**구현**:
- 수집 시 `GetCurrentSubTransactionId()`를 함께 기록(`CuvsPendingDrop{oid, subid}`).
- `SUBXACT_EVENT_ABORT_SUB(mySubid)`: `subid == mySubid` 엔트리 제거(롤백된 subxact의 drop 폐기).
- `SUBXACT_EVENT_COMMIT_SUB(mySubid → parentSubid)`: `subid == mySubid` 엔트리를 부모로 **reparent**(RELEASE 후 상위가 결정할 때까지 생존). *이 reparenting은 당초 설계("ABORT_SUB level 이상 제거")가 빠뜨린 부분 — 중첩(SAVEPOINT 안 SAVEPOINT + RELEASE + 바깥 ROLLBACK) 정확성에 필수.*
- commit된 top 트랜잭션의 `XACT_EVENT_COMMIT`에서만 `cuvs_ipc_drop` 발사.

**결과 (VM A100/PG16, `pg_stat_gpu_search` 잔존 = daemon 보유)**:
- `ROLLBACK TO savepoint`: resident=1(생존) + 카탈로그 보존
- 중첩 RELEASE + 바깥 ROLLBACK: resident=1(reparent 후 폐기)
- RELEASE + top COMMIT: resident=0(실제 drop 발사)
- 평범한 top-level DROP: resident=0(무회귀)
- installcheck **17/17**(신규 `drop_subxact`, REGRESS 맨 끝) + isolation 2/2 GREEN.

---

## ADR-050 — Phase 4C: Background Compaction + CREATE INDEX CONCURRENTLY 정합성

**날짜**: 2026-06-06
**상태**: 설계 단계

**문제 1 — 수동 REINDEX 운용 부담**: delta가 `delta_cap`을 초과하면 fail-closed. 쓰기가 많은 워크로드에서 DBA가 delta 크기를 모니터링해 REINDEX 타이밍을 수동으로 잡아야 한다.

**문제 2 — CREATE INDEX CONCURRENTLY DELETE 정합성**: `cuvs_ambuildempty`가 no-op이고, CONCURRENTLY 흐름에서 DELETE가 발생했을 때 tombstone이 올바르게 처리되는지 명시적으로 설계·검증하지 않았다. 이론적으로는 delta CRC 무효화로 문제가 없지만 테스트 커버리지가 없다.

**결정**:
1. **Background worker auto-compaction**: PG bgworker가 `pg_stat_gpu_search`를 폴링해 `delta_rows > cuvs.auto_compact_threshold` 인덱스에 대해 `REINDEX INDEX CONCURRENTLY`를 자동 실행.
2. **CONCURRENTLY DELETE 정합성 검증**: DELETE가 섞인 concurrent build `pg_isolation_regress` 시나리오 추가. 필요 시 `cuvs_ambuild` 시작 시점에 기존 delta/tombstone 명시적 무효화 경로 추가.

**구현 방향**:
- `_PG_init`에서 `cuvs_compaction_worker` bgworker 등록.
- GUC: `cuvs.auto_compact = on|off`(기본 off), `cuvs.auto_compact_check_interval`(기본 60s), `cuvs.auto_compact_threshold`(기본 base의 10%).
- `pg_stat_gpu_search`에 `last_compact_at`, `compact_count` 컬럼 추가.

**전제 조건**: REINDEX CONCURRENTLY가 pg_cuvs AM에서 올바르게 동작함을 먼저 검증 (4C-0 선행).

**대안 기각**: daemon 측 compaction — daemon은 PG heap에 접근 불가. autovacuum 통합 — AM별 커스텀 훅 없어 별도 bgworker가 더 단순.

---

## ADR-057 — 빌드 corpus 핸드오프: memfd + SCM_RIGHTS 하이브리드 (누수-안전 + 무복사)

**날짜**: 2026-06-07
**상태**: 구현·검증 완료 (PR 진행)
**관련**: ADR-034 §4A-1(double memcpy 제거 — 본 ADR이 대체), ADR-044(프로파일링), ADR-046(orphan GC)

### 배경

CAGRA 빌드는 backend가 corpus(vectors+tids)를 모아 GPU 데몬(별도 프로세스)에 넘긴다. 기존 경로는
corpus를 **heap + 이름있는 shm 복사본으로 이중** 보유(`shm_write_build_payload`의 memcpy×2). 두 문제:
(1) 큰 corpus에서 peak RSS가 2×corpus(대규모 OOM 위험), (2) 크래시(SIGSEGV/SIGKILL/OOM-killer) 시
`/dev/shm/pg_cuvs_bld_*`가 **고아 누수**(`PG_FINALLY`는 신호에 안 돎). 단순 shm 직접할당(ADR-034 §4A-1)은
(1)은 해결하나 (2)가 남아 단순-shm 접근은 revert됨.

### 결정: 3-tier corpus, 기본은 익명 memfd + fd 전달

`cuvs_build_corpus.{c,h}`(PG-free)가 corpus 버퍼를 추상화한다. 런타임 tier 선택:

| Tier | 메커니즘 | 누수 방지 |
|------|---------|----------|
| **T1 memfd**(기본) | `memfd_create` + `SCM_RIGHTS`로 **fd 자체**를 데몬에 전달 | 이름 없음 → 고아 불가. 커널이 모든 죽음(SIGKILL 포함)에 fd/mmap 회수 |
| **T2 named-shm** | `shm_open` + `flock(LOCK_EX)`(best-effort) | flock 기반 reaper가 죽은-주인만 회수(`_PG_init` sweep) |
| **T3 heap** | 기존 heap + `shm_write_build_payload` | 프로세스 종료 회수 |

memfd 불가(구커널/seccomp) 시 T2, shm_open도 불가 시 T3로 graceful degrade. 모든 tier가 데몬의
`[vectors][tids]` 연속 레이아웃을 동일 생성. tids는 항상 작은 heap 버퍼(스캔 후 finalize에서 append).

데몬 `handle_build`: index_dir recv를 `recvmsg`로 바꿔 ancillary fd 동시 수신 — fd 있으면 `mmap(fd)` 후
즉시 `close`(매핑이 메모리 유지), 없으면 기존 `shm_open(shm_key)`. 평문 send에도 호환(하위호환).

backend는 corpus를 `PG_TRY/PG_FINALLY`로 감싸 정상·ERROR·취소 경로에서 `cuvs_corpus_close`(munmap/close
/+unlink) 보장. **memfd는 그 위에 비정상 종료까지 커널이 보장** — PG_FINALLY가 못 도는 SIGKILL/FATAL에서도
누수 0. `_PG_init`는 (a) 재시작 시 T2 dead-owner 고아 sweep, (b) `CUVS_FORCE_CORPUS` 테스트 seam.

### 결과 (VM A100/PG16 실측)

- **누수-안전(핵심)**: memfd × {cancel, terminate(FATAL), SIGKILL, SIGSEGV, daemon-kill} 전부 **고아 0 +
  Shmem 기준선 복귀**(`/proc/meminfo Shmem` = memfd 익명 + named shm 통합 회계). SIGKILL ×12 soak에서
  누적 0. T2 reaper는 죽은-주인 회수·산-주인 보존(unit + `_PG_init` sweep 실증).
- **오버헤드(north-star)**: N=500k×1024 빌드 39.2s 중 GPU build ~33s, **backend 오버헤드 ~6s**(scan+
  detoast+fill+무복사 IPC). memfd 핸드오프가 **copy 오버헤드를 ~0**으로(데몬이 corpus를 직접 mmap). 잔여
  ~6s는 detoast+heap scan(PLAIN storage·4A-2 parallel 영역). peak RSS −32%(이중버퍼 제거; 단순-shm A/B와 동일).
- **무회귀**: installcheck 15/15 + isolation 2/2 GREEN(memfd tier).

### 대안 기각

- **단순 named-shm 직접할당**(ADR-034 §4A-1): RSS는 해결하나 크래시 고아 누수 잔존. memfd가 구조적으로 제거.
- **flock reaper만으로 named-shm 안전화**: 가능하나 (탐지·회수) 방식이고 /dev/shm 의존·컨테이너 64MB 제약
  잔존. memfd는 (발생-불가) 방식이고 익명이라 컨테이너 제약도 없음. reaper는 memfd-불가 fallback 전용으로 유지.
- **PG DSM**: POSIX shm 위 PG 관리이나 외부 데몬이 이름으로 여는 use-case에 부적합(PG 내부 결합).

> **검증 하네스**: `infra/scripts/tests/leak-verify.sh`(death-mode 매트릭스 + soak + 음성대조). 단위:
> `test/unit/test_build_corpus.c`(golden byte-identity, memfd refcount, flock 산/죽음 판별).

---

## ADR-058 — 빌드 병렬화: parallel maintenance workers (ADR-034 §4A-2 구현)

**날짜**: 2026-06-07
**상태**: 구현·검증 완료
**관련**: ADR-034 §4A-2(계획), ADR-057(memfd corpus — 최종 핸드오프 재사용)

### 배경

ADR-057이 copy 오버헤드를 ~0으로 만든 뒤 남은 backend 오버헤드는 **heap scan + per-tuple detoast**(직렬).
north-star(raw cuVS 대비 오버헤드 0)를 위해 이를 PostgreSQL parallel index build로 병렬화한다.

### 결정

`cuvs_build_cagra_from_heap`이 `plan_create_index_workers()`로 worker를 받으면(표준
`max_parallel_maintenance_workers` 게이트; CONCURRENTLY·미선언dim 제외) `cuvs_build_parallel`로 분기한다
(nbtsort.c 패턴). 각 참가자(리더+워커)가 공유 `ParallelTableScanDesc`로 **디스조인트 share**를 스캔해 자기
**named-shm(T2) partial corpus**(`[vecs][tids]`)를 만들고 DSM 슬롯에 (n_vecs, reltuples, shm_name) 기록.
리더는 partial들을 **memfd 최종 corpus로 연접 merge**(vec/tid region별, 정렬 불요)해 데몬에 전달 후 partial을
unlink. `cuvs_corpus_detach`로 워커가 segment를 이름으로 리더에 넘긴다. workers=0이면 단일 경로(byte-identical).

**정합 근거**: CAGRA 순서 독립 + 데몬 sharding이 position 기준 + (vectors[i],tids[i]) position pairing →
연접이 pairing 보존. worker partial = T2(fd-passing 불가, DSM은 fd 채널 아님); 최종 = memfd(누수-안전).
worker 크래시 시 partial orphan은 ADR-057 flock reaper가 회수.

### 결과 (VM A100/PG16)

- **정합(핵심)**: 고유-벡터 100k×128에서 self-NN(벡터=자기 최근접) **단일 5/5 = 병렬(4 workers) 5/5**. merge가
  (vec,tid) pairing 보존. installcheck 15/15 + isolation 2/2 무회귀(소형 테이블은 worker 0 → 단일 경로).
- **오버헤드(north-star)**: bench_500000(dim1024) backend **~6.2s(w0) → ~4.5s(w4), −27%**(total 39.2→36.5s,
  GPU floor 지배라 wall-clock marginal). **merge가 병목**: 분산스캔으로 스캔은 ~5배 빨라지나(~1.2s) 리더의
  merge 복사(partial→최종 memfd, corpus 2-pass, ~3s)가 절감분을 대부분 먹음. merge 복사가 4A-2 이득의 상한
  (ADR-057이 없앤 복사를 부분 재도입). 추가 절감 = 데몬이 worker partial 다중 mmap(merge 제거) 또는 PLAIN(detoast 제거).

### 대안 기각 / 한계

- **worker partial을 memfd로 + fd 전달**: PG parallel worker↔leader는 소켓이 없어 SCM_RIGHTS 불가 → named-shm 채택.
- **데몬이 worker별 다중 shm을 직접 mmap**(merge 복사 제거): 데몬 프로토콜·sharding 대수술 → 보류. merge 복사가
  4A-2 이득의 상한. 추가 절감은 **PLAIN storage**(detoast 제거, ADR-043)와 결합이 직교적으로 가장 큼.

## ADR-059 — 빌드 merge 복사 제거: 데몬 multi-partial direct H2D (ADR-058 §4A-2b)

**날짜**: 2026-06-07
**상태**: 구현·검증 완료
**관련**: ADR-058(parallel workers — merge가 병목), ADR-057(corpus/reaper 재사용), ADR-043(PLAIN — 직교 보완)

### 배경

ADR-058 병렬 빌드의 상한은 **리더 merge 복사**였다: 워커별 named-shm partial을 리더가 최종 memfd corpus로
연접(corpus 2-pass, ~3s/~4GB host 복사)해 데몬에 넘겼다 — ADR-057이 없앤 복사를 부분 재도입. ADR-058이 보류로
남긴 "데몬이 worker별 다중 shm을 직접 mmap"을 구현해 merge를 제거한다.

### 결정

리더는 partial을 merge하지 않고 **N개 descriptor(shm_name, n_vecs) 리스트**를 데몬에 전달한다
(`cuvs_ipc_build_multi`, `CuvsCmdFrame.n_partials`; 0이면 기존 단일 corpus 경로 byte-identical). 데몬
`handle_build_multi`는 리스트를 **검증**(Σn_vecs==total, 이름 `/pg_cuvs_bld_*` 형식, 각 shm 크기 ==
n_vecs_i*(dim*4+8))하고 각 partial을 mmap한 뒤, **single-shard(흔한 경우)는 device 행렬 1개에 partial별 offset
H2D**(`cuvs_cagra_build_multi` — 단일 `raft::copy`를 N회로 분할) → **host corpus 복사 0**. global tids만 호스트
조립(작음, total*8B). `.vectors` sidecar는 partial에서 스트리밍(`cuvs_vectors_write_multi`, 증분 crc → 연접과
byte-identical). multi-shard(대형, partial이 shard 경계 교차)는 host 연속 조립 후 기존 `build_sharded` 폴백.
persist/registry/reply tail은 단일 경로와 공유(`finish_build_commit`로 추출).

**정합 근거**: CAGRA 순서 독립 + positional (vec,tid) pairing → partition 연접 == 단일 corpus. n_parts==1은
offset-0 단일 copy라 기존 `cuvs_cagra_build`와 동일(위임). 리더는 데몬 reply 후 partial unlink, 크래시 시
ADR-057 flock reaper backstop(누수 클래스 불변 — 노출 시간만 김).

### 결과 (VM A100/PG16)

- **정합(핵심)**: 고유-벡터 50k×128 self-NN **단일(w0) 5/5 == 병렬(w4 multi-partial) 5/5**, 데몬 로그가
  `[handle_build_multi] direct multi-H2D` 확인. installcheck 15/15 + isolation 2/2 GREEN. sidecar
  byte-identity 단위(`cuvs_vectors_write_multi` == 단일, +empty-partition skip) 로컬 227 passed.
- **오버헤드(north-star)**: bench_500000 dim1024 — backend(total−GPU floor) **단일 ~6.3s(39.35s−~33s) →
  병렬 multi-partial ~3.7s(36.67s−~33s)**. merge 복사 제거를 데몬 로그로 실증(연접 단계 소멸). wall-clock은
  GPU floor(~33s/37s≈89%) 지배라 marginal(저널 1s 해상도 내 노이즈). 구조적 이득: 리더가 더 이상 2번째 full
  corpus(merge 버퍼)를 들지 않음 → backend peak RSS −corpus(~2GB). /dev/shm 고아 0.
- **남은 레버**: PLAIN storage(detoast 제거, ADR-043 — 직교, 단일/병렬 양쪽 적용).

### 대안 기각 / 한계

- **multi-shard도 direct H2D**: partial이 shard 경계 교차 → 1차는 host 조립 + `build_sharded` 폴백(현 동작 보존).
  대형 인덱스만 해당. 후속에서 shard-aware 분배 가능.
- **wall-clock 천장**: GPU build(~33s)가 빌드를 지배 → 어떤 backend 최적화도 wall-clock을 ~33s 밑으로 못 내림.
  ADR-059의 가치는 north-star(backend 오버헤드·peak RSS 제거)이지 wall-clock이 아니다.

---

## ADR-061 — 전략 포지셔닝: 쿼리당-비용 세그먼트 + exact filtered brute-force wedge

**날짜**: 2026-06-07
**상태**: 전략 방향 채택 (구현 미착수). 상세 분석·쟁점은 [design/strategy/workload-notes.md](strategy/workload-notes.md).

**배경**: 경쟁 데이터(VectorChord 0.4 / 3B 사례)가 그동안의 암묵적 전제 "cuVS 핵심가치 = 대규모 → 3P(IVF-PQ)가
로드맵 핵심"을 깼다. VectorChord는 **32억 벡터를 GPU 없이 CPU+NVMe로 월 $12k**(p50 761ms, top-500)에 서빙하며
"in-memory/GPU의 막대한 비용 회피"를 명시한다. 즉 *규모만으로는 GPU가 정당화되지 않으며*, 저장-바운드 규모는
CPU+디스크가 비용으로 구조적으로 이긴다.

**결정 (전략 방향)**: 아래 세 렌즈로 pg_cuvs를 재포지셔닝하고, 그에 따라 우선순위를 조정한다.

1. **분모(A)**: 워크로드는 *벡터당 비용*(아카이브/배치 → CPU+디스크) 또는 *쿼리당 비용*(온라인 RAG/추천, 높은 QPS·
   저지연 → GPU)에 지배된다. **pg_cuvs는 쿼리당-비용 지배 세그먼트만 표적한다.** 거대-corpus-저비용은 쫓지 않는다.
2. **메모리 계층(B)**: GPU는 VRAM→PCIe 절벽(~80×)으로 우아한 spill이 없다. 이게 규모 약점의 *근본*이며, 3P조차
   못 없앤다. CPU+디스크의 매끄러운 비용 경사(RAM→NVMe→S3)를 GPU는 갖지 못한다.
3. **알고리즘은 하드웨어 종속(C)**: 필터 검색의 최적해가 다르다. CPU는 brute-force가 비싸 graph-traversal-with-filter
   (ACORN/bit-vector graph scan)를 쓴다. **GPU는 brute-force가 거의 공짜라 filter→brute-force가 지배**하며, 이는
   **exact(recall=1.0)**라 ACORN의 연결성/recall 문제가 애초에 없다. pg_cuvs는 VectorChord의 prefilter를 베끼지
   말고 GPU-네이티브 exact filtered brute-force를 해야 한다.

**채택 wedge (D)**: **exact filtered brute-force.** 고선택성 `WHERE` + 벡터 검색에서 PG가 평가한 필터를 bitset으로
GPU에 넘겨 brute-force exact top-k. killer app = **멀티테넌트 SaaS RAG**(테넌트당 데이터 작음, 항상 `tenant_id`
필터, 높은 QPS = 쿼리당-비용 지배). 전체 corpus가 수십억이어도 GPU는 필터된 부분만 들고 exact·sub-ms.

**근거 (cuVS 26.04 헤더 스파이크, 2026-06-07, VM cuvs_dev)**:
- `cuvsBruteForceSearch(..., cuvsFilter prefilter)` 네이티브 지원(`brute_force.h:148`). `cuvsFilter={addr,type}`,
  `type∈{NO_FILTER,BITSET,BITMAP}`(`common.h:23-39`). **BITSET(1D row-allow)이 WHERE-필터에 정확히 맞음.**
  CAGRA/IVF-Flat/IVF-PQ도 `cuvsFilter` 지원 → 저선택성은 CAGRA+filter(근사)로 분기. bitset 빌더 C API는 없어
  DLManagedTensor(packed bits)로 우리가 구성(소항목).
- 보너스: `cuvs/neighbors/tiered_index.h`(base ANN + incremental **bfknn** 버퍼 + 자동 compaction) +
  `cuvsCagraExtend/Merge` 확인. **3Q(`.delta` 대체; 3A는 완료)의 네이티브 구현 후보**이자 D와 같은 brute-force 메커니즘으로 수렴.

**우선순위 조정**:
- north-star(빌드/H2D 오버헤드) = **해자 1순위 유지** (빌드 속도 = GPU의 베끼기 어려운 edge; 4A/ADR-059가 옳았음).
- **D = 신규 1순위 후보** (해자 + 차별화 클레임 + killer app, 빌드 부담 낮음). 3O(ADR-048)를 흡수 — D가 3O의
  GPU-네이티브 정답 버전.
- **3P(ADR-049) 우선순위 하락**: "규모 핵심"이 아니라 "VRAM working-set 천장 올리기"로 재정의. 압축 품질은
  RaBitQ에 짐. selectivity로 규모를 다르게 푸는 D가 필터 워크로드엔 우월. **온라인 대용량의 1차 답은 파티션(아래)이고,
  3P는 whale/global fallback으로 더 격하.**
- **온라인 대용량 = 파티션 pruning + 기존 LRU** (정련, 스파이크 검증 2026-06-07): tenant LIST/RANGE 파티션 →
  `WHERE tenant=X` planner pruning → 작은 파티션 인덱스 → 데몬 기존 LRU(3D cold registry + eviction)가 VRAM 캐시로
  동작. 스파이크 실증: pruning이 단일 인덱스 스캔(Append 없음, GPU==CPU exact), `--max-vram-mb 4`에서 2/6 상주 +
  cold reload 정합 유지. **단 범위는 ≤64 활성 파티션** — recipe+회귀테스트 정식화 완료(#32), 스케일 측정(2026-06-08):
  **`MAX_INDEXES=64`가 하드월**(130 파티션 → 64만 resident=슬롯캡, VRAM 아님; 축출 파티션 쿼리는 ERROR+REINDEX 필요,
  런타임 슬롯-캡 축출은 auto-reload 안 됨), 현실크기 캐시-미스 꼬리 **~750ms/122MB**(~150MB/s, GB급은 수 초; north-star가 깎음).
  → 수백+ 테넌트 온라인은 **선결: MAX_INDEXES 상향/동적화 + 런타임-축출 auto-reload 배선**(ROADMAP 백로그). 상세 workload-notes §G.
- **3A는 완료(ADR-047)** — `.delta` pending-delta 동작 중, 미완 아님. **3Q(미래)**의 streaming updates
  (`cuvsCagraExtend/Merge`)에 대해 cuVS `tiered_index`(base ANN + bfknn 버퍼 + 자동 compaction)가 네이티브 구현
  후보. 3A의 `.delta`를 tiered_index로 이관하는 건 선택적 미래 리팩터(갭 아님).

**미해결 쟁점**:
- ~~**포지셔닝 충돌(E)**~~ **해소됨(2026-06-07)**: `positioning.md`의 "exact GPU vector search" Avoid 문구는
  **stale이었음** — pg_cuvs는 3L(ADR-039)에서 이미 `search_mode='brute_force'` exact 검색(recall=1.0, fp16에서도
  exact, 소규모 N에선 CAGRA보다 저렴해 planner 자동선택)을 출하했다. Avoid에서 제거하고 BF=exact / CAGRA-default=근사로
  분리, 메시징을 scoped Prefer로 교정. 경계: BF는 무필터 대규모 N에선 O(N)이라 "소규모/필터·선택적에서 exact+저렴"으로 한정.
- ~~온라인-스케일 파티션 갭~~ **정식화·측정 완료(2026-06-08)**: recipe+회귀테스트(#32), MAX_INDEXES=64 하드월 특성화, 캐시-미스
  ~750ms/122MB 측정. **잔여 = 백로그**(MAX_INDEXES 상향/동적화 + 런타임-축출 auto-reload). 정확한 64 vs 128 경계 + PG planning @ 많은 파티션은 미특성화.
- D 확장판(host backing + VRAM 파티션 LRU 캐시)의 PCIe 예산 현실성, 저선택성↔graph 분기 임계값 추정.
- tiered_index가 `.delta` 머신을 어디까지 대체하나(3Q 후보, 별도 스파이크).
- PG plumbing: `WHERE + ORDER BY <-> LIMIT`을 filter→brute-force 경로로 라우팅(custom scan/bitmap 소비).
- H streaming/out-of-core BF(미착수, 분석은 workload-notes §H): exact throughput 플레이, 온라인 단일-쿼리엔 부적합.

**대안 기각**: 3P를 규모 해법으로 선두 추진 — VectorChord 데이터상 거대-corpus는 CPU+디스크가 비용으로 이김,
GPU가 질 게임. 3O 접근 B(CPU식 graph prefilter) — GPU에선 brute-force가 더 단순·exact·빠름.


---

## ADR-062 — cuVS 에코시스템 진입 전략

**날짜**: 2026-06-08
**상태**: 전략 채택 — 단계별 실행 대기

**배경**: cuVS(rapidsai/cuvs) 에코시스템 조사(2026-06-08) 결과:
- 현재 공식 통합: Milvus, Faiss, Elasticsearch(진행 중), Kinetica
- PostgreSQL 관련 언급 전무 — 선점 기회
- 통합 모델: DB 자체 repo에서 cuVS dependency 사용 → cuVS 문서에 링크
- cuVS repo에 코드를 직접 기여하는 유일한 경로: **cuvs-bench pluggable backend**
- cuVS 팀 특성: NVIDIA 엔지니어, 마케팅보다 기술 증거(벤치마크, 작동 코드)에 반응

**결정**: 4단계 순차 진입.

| 단계 | 내용 | 타이밍 |
|------|------|--------|
| 1 | repo 공개 + 벤치마크 공개(`BENCHMARK.md`) | 즉시 가능 |
| 2 | cuvs-bench backend PR | 3Q 완료 후 |
| 3 | cuVS 문서/README 링크 요청 | 2단계 merge 후 |
| 4 | NVIDIA 채널(뉴스레터/블로그) 노출 | 3단계 후 |

**2단계가 핵심**: cuvs-bench PR은 cuVS repo에 코드가 들어가는 유일한 경로이자,
NVIDIA 팀과 직접 기술 교류를 시작하는 접점. Elasticsearch backend PR이 선례.

**3Q와의 연계**: `cuvsCagraExtend`/`cuvsCagraMerge`가 완료되면 cuVS C API를
PostgreSQL 수준에서 실제 활용하는 유일한 사례가 된다 — cuVS 팀에 가장 강하게 어필할 수 있는 타이밍.

**대안 기각**: 대규모 마케팅 캠페인 선행 — cuVS 팀은 엔지니어 조직이므로
기술 기여(코드, 벤치마크)가 마케팅보다 효과적. 홍보는 링크 등재 이후 자연스럽게.

상세 계획: [docs/strategy/ecosystem-strategy.md](../docs/strategy/ecosystem-strategy.md)

---

## ADR-063 — D-wedge 필터 스파이크: Option B + Option A 구현 결과

**날짜**: 2026-06-08
**상태**: 스파이크 완료 — PR #35 검토 대기. 프로덕션 전환은 임계값 로직·타입 안전성 강화 후.

### 배경

ADR-061에서 exact filtered brute-force(D wedge)를 1순위 전략으로 지정. 핵심 미결 사항은 PG 인덱스 AM이 비-인덱스-컬럼 qual을 AM에 넘기지 않는다는 제약 — 이를 우회해 GPU BF 검색에 필터를 end-to-end로 전달하는 경로 설계가 스파이크 목표였다.

### IPC 프로토콜 확장

`CuvsCmdFrame`에 두 필드 추가:

```c
uint32_t n_filter_tids;      /* 0 = no filter */
char     filter_shm_key[64]; /* POSIX shm name for sorted uint64_t TID array */
```

필터 TID 배열은 POSIX shm으로 전달(메모리 매핑, zero-copy). 데몬은 BF top-bk 결과에 binary search로 TID whitelist 교차 — `found ? keep : skip`. `n_filter_tids=0`이면 무필터 BF 경로로 fall-through.

데몬 내부 overfetch: `n_filter_tids > 0`이면 `bk_target = k * 4` (post-filter 생존자를 k개 채우기 위한 candidate 확보).

### Option B — Function API (`cuvs_filtered_knn`)

```sql
cuvs_filtered_knn(index_rel regclass, query vector,
                  filter_tids bigint[], k integer)
RETURNS TABLE (ctid tid, distance float4)
```

caller가 TID whitelist를 `bigint[]`(block<<16|off 인코딩)로 직접 전달. AM 제약 완전 우회.

**구현 과정에서 발견된 버그 2개**:

1. **`STRICT` 문제**: SQL 함수 선언이 `LANGUAGE C STABLE STRICT`였다. PostgreSQL의 `STRICT`는 임의의 인자가 NULL이면 C body를 실행하지 않고 즉시 NULL(SRF에서는 empty set) 반환. `NULL::bigint[]` 필터를 넘기면 C 코드가 아예 호출되지 않아 항상 0 rows. **수정**: `STRICT` 제거 → `CALLED ON NULL INPUT`(기본값). C body에서 `PG_ARGISNULL(2)` 검사 후 unfiltered BF 경로 분기.

2. **overfetch 부족**: 필터 TID가 200개(200/800 = 25%)일 때 `k=10`만 요청하면 daemon이 10개 후보를 반환하고 그 중 평균 2~3개만 whitelist를 통과 → recall 저하. **수정**: PG 측에서도 `k_fetch = min(k*4, 4000)` 요청, emit loop에서 `min(n_results, k)`만 방출. 데몬 내부 4x와 합산해 실효 candidate pool ≈ 16x.

**결과**: `n=10, wrong_tenant=0` (수정 전 n=8), `n_unfiltered=10` (수정 전 0).

### Option A — Custom Scan Hook

`set_rel_pathlist_hook`에서 CAGRA 인덱스 + 비-인덱스-컬럼 qual + ORDER BY vector `<->` const + LIMIT이 모두 있는 RelOptInfo를 감지해 `CustomPath → CustomScan`으로 교체. SQL 변경 없이 투명하게 동작.

실행 경로:
1. `cuvs_cs_build`: heap seqscan + qual 평가 → TID set 구축 → `cuvs_ipc_search_filtered`
2. `cuvs_cs_exec`: TID별 heap fetch → virtual slot 복사 → `ExecProject`

**핵심 구현 이슈 2개**:

1. **`ExecInitQual` 슬롯 포인터 최적화**: `ExecInitQual(exprs, parent)`는 parent의 `ss_ScanTupleSlot` 포인터를 `EEOP_SCAN_FETCHSOME` 옵코드에 직접 bake한다. parent의 virtual slot이 비어있는 상태에서 qual 평가 시 항상 0을 읽어 모든 행이 필터에서 탈락(800행 중 799개 통과해야 할 qual이 0개 통과). **수정**: `ExecInitQual(exprs, NULL)` + `CreateStandaloneExprContext()` — eval 시점에 `filter_ctx->ecxt_scantuple`을 동적으로 지정.

2. **`ExecProject` slot ops 불일치**: `ps_ProjInfo`는 virtual `ss_ScanTupleSlot`을 기준으로 컴파일됨. heap-AM slot을 직접 넘기면 `tts_ops` 불일치로 SIGSEGV. **수정**: `slot_getallattrs(heap_fetch_slot)` 후 `tts_values/tts_isnull`을 virtual scan slot에 수동 복사 → `ExecStoreVirtualTuple` → `ExecProject`. `ExecAssignScanProjectionInfo` + `ExecInitScanTupleSlot` 패턴으로 단순화 가능하나, CustomScan hook에서 `ExecInitCustomScan` 이후 slot 교체는 PG 버전별 내부 구현 차이 가능성이 있어 현 방식 유지.

**결과**: `EXPLAIN`에 `Custom Scan (CuvsFilteredScan)` 노출, `n=10, wrong_tenant=0`, hook off 시 기존 Index Scan 복원 확인.

### 교훈 (향후 C 함수 작성 시 체크리스트)

| 항목 | 설명 |
|------|------|
| `STRICT` vs `CALLED ON NULL INPUT` | NULL 인자를 함수 내에서 처리할 의도라면 `STRICT` 금지. NULL이 들어오면 C body 자체가 실행되지 않는다. |
| `ExecInitQual` parent 인자 | CustomScan에서 qual을 별도 ExprContext로 평가할 때는 `NULL` 전달. parent 전달 시 해당 parent의 slot 포인터가 ExprState에 bake된다. |
| `tts_ops` 불일치 | heap-AM slot과 virtual slot은 `tts_ops`가 다르다. `ExecProject` 호출 전 slot 타입을 맞추거나 값을 복사해야 한다. |
| IPC + 4x overfetch | post-filter는 후보 소진 위험이 있다. PG 측과 데몬 측 모두 overfetch를 적용해야 k개를 안정적으로 반환한다. |

### 현재 상태 및 다음 단계

스파이크로서 Option B, A 모두 동작 확인. 프로덕션 전환 전 필요한 작업:

- **Option B**: 타입 안전성 (`bigint[]` 인코딩을 wrapper 함수로 추상화), 저선택성↔고선택성 분기 임계값 GUC
- **Option A**: GUC `cuvs.filtered_knn_hook`(현재 off 기본값 유지), 선택성 추정으로 BF/CAGRA 자동 선택
- **공통**: delta 통합 (`.delta` 벡터를 BF 필터 경로에도 포함), `EXPLAIN ANALYZE` GPU 타이밍 노출

**대안 기각**: Option C (GUC 세션 변수 `cuvs.prefilter_col/val`) — 타입 안전성 없음, 병렬 쿼리 위험, 프로덕션 부적합.

## ADR-065 — GPU 메모리 풀 격리와 VRAM budget 강제 한계

**날짜**: 2026-06-10 (2026-06-10 VM 검증으로 메커니즘 정정)
**상태**: 확정 (제약 기록) — 구현 미착수, VRAM budget GUC 착수 시 참조 필수.

### 배경

CAGRA extend OOM 주입 테스트(`pg_cuvs_eat_vram()`으로 CUDA 여유 메모리를 4 MiB로 축소)에서 `cuda_oom_blocked_extend = f` — extend가 계속 성공하는 현상이 발견됐다.

### 근본 원인: GPU 메모리 풀 캐싱 (메커니즘 정정 2026-06-10)

**초안 가설(RMM pool)은 VM 검증에서 반증됐다.** cuVS 헤더를 `pool_memory_resource` / `set_current_device_resource`로 grep한 결과 매칭 없음 — cuVS는 자체 RMM pool을 설치하지 않고 "현재 device resource"를 그대로 사용한다. 따라서 관찰된 캐싱(raw free 4 MiB인데 extend 성공)의 출처는 RMM pool이 아니라 **CUDA async mempool**(`cudaMallocAsync`)일 가능성이 높다 — driver가 해제된 메모리를 풀에 보유하며, 이는 `cudaMemGetInfo`에 보이지 않는다.

**미확정**: cuVS가 실제로 resolve하는 active device resource가 무엇인지(plain `cudaMalloc` sync vs async mempool vs 외부 주입 RMM resource) VM에서 추가 확인 필요. 단 어느 쪽이든 핵심 결론(아래)은 불변이다.

결과:
- raw `cudaMemGetInfo`가 반환하는 free memory = driver mempool이 보유한 캐시를 제외한 잔여
- cuVS extend/search의 workspace 조달은 이 mempool 내부에서 이뤄짐
- raw CUDA 잔여가 4 MiB여도 mempool 캐시에 충분한 메모리가 있으면 cuVS 연산 성공

### 결정: raw CUDA API 기반 VRAM budget 체크 금지

`cudaMemGetInfo` / `cudaMalloc` probe를 VRAM budget 강제 수단으로 사용하지 않는다. 이 값은 driver mempool 캐시를 반영하지 않아 실제 cuVS workspace 가용량과 괴리가 있다. **이 결론은 메커니즘이 RMM pool이든 CUDA async mempool이든 동일하게 성립한다 — VM 검증으로 오히려 강화됨.**

**실효 budget 강제 경로 (미착수, 메커니즘 정정 반영)**:
- active device resource가 **CUDA async mempool**이면: `cudaMemPoolGetAttribute`/`cudaMemPoolSetAttribute` 경유 — `cudaMemPoolAttrReservedMemCurrent`(현재 예약량 조회), `cudaMemPoolAttrReleaseThreshold`(반환 임계값 제어). **RMM pool API 아님.**
- active device resource가 외부 주입 RMM pool이면: `pool_size()` 등 RMM API 조회 가능 — 단 깔끔한 public `free_size()` 부재. 게다가 cuVS 기본 경로가 아님.
- **선결**: 어느 경로든 active device resource 확정이 먼저. VM에서 cuVS dispatch 시점의 resource 종류 확인 필요.
- `set_vram_budget(0)` 현재 기본값 = 무제한 — 프로덕션 배포 전 재검토 필요.

### 현재 OOM 안전망

raw budget 체크가 신뢰 불가임에도 OOM 안전은 다른 경로로 보장된다:

1. cuVS 내부 메모리 할당이 실제 OOM 시 예외 throw
2. `handle_extend()`의 try-catch가 이를 잡아 delta fallback으로 전환
3. `_pr.poison()`으로 손상된 PooledRes 반환 차단

즉, **OOM 시 데이터 유실은 없다**. budget 강제의 부재는 "사전에 막지 못한다"는 것이지 "OOM 후 깨진다"는 것이 아니다.

### 영향 범위

| 컴포넌트 | 영향 |
|----------|------|
| `cuvs.vram_budget_mb` (미구현) | 구현 시 CUDA mempool attribute 경유(active resource 확정 후) — RMM pool API 아님 |
| Streaming BF 청크 크기 (ADR-064) | **free space 조회 불필요** — 보수적 고정 청크 cap(`cuvs.stream_bf_chunk_vectors`)으로 설계. 스트리밍은 청크 크기와 정확도가 무관하므로 mempool 잔여를 알 필요가 없음 |
| OOM 주입 테스트 | `g_inject_extend_oom` 플래그 방식 유지 — raw CUDA 조작으로는 mempool 캐시 우회 불가 |

### 대안 기각

- **raw `cudaMemGetInfo` 기반 budget 체크**: driver mempool 캐시 미반영으로 신뢰 불가 — 기각
- **`cudaMalloc` probe-and-free**: 동일 이유 + probe 자체가 mempool 밖에서 할당돼 cuVS와 경쟁 발생 가능 — 기각
- **RMM pool API(`pool_free_size()`) 조회**: 초안 권고였으나 VM 검증에서 cuVS가 해당 pool을 쓰지 않음이 확인 — 기각. 실제 경로는 CUDA mempool attribute(active resource 확정 후)

### 해소 — sane default budget (2026-06-10, repo 공개 전, PR feat/vram-budget-default)

"`set_vram_budget(0)` 기본 무제한" 재검토를 닫았다. **핵심 통찰**: 실효 budget 강제는 raw
`cudaMemGetInfo`도 mempool attribute 조회도 필요로 하지 않는다 — 데몬이 **자기 회계**
(`total_vram_used` = Σ per-index 추정 `vram_bytes`)로 강제하면 되고, 이건 어떤 device-memory
조회보다 신뢰 가능하다(데몬은 자기가 할당한 것을 정확히 안다). 남은 결손은 (1) 기본값이 무제한,
(2) 회계가 추적 못 하는 cuVS workspace + CUDA context의 headroom.

- **(a) 기본 budget = 총 VRAM의 보수적 비율**(`CUVS_DEFAULT_VRAM_FRACTION=0.90`, `pg_cuvs_server.c`
  startup): `--max-vram-mb` 미지정 시 무제한 대신 per-device 총량의 90%로 cap. 10% headroom이
  미추적 workspace/context를 흡수. 총량은 `g_gpus[dev].total_vram_bytes`(불변·신뢰)에서. 명시
  runtime-unlimited은 `pg_cuvs_set_vram_budget(0)`로 여전히 가능(테스트가 사용).
- **(b) mempool-aware free**(`cuvs_wrapper.cu` `cuvs_vram_free_bytes_on`): budget==0(runtime
  unlimited) headroom 경로가 쓰는 free 추정을 ADR-065가 지목한 `cudaMemPoolGetAttribute`
  (`ReservedMemCurrent`−`UsedMemCurrent` = reclaimable)로 보정. best-effort(에러 시 raw free
  유지) — (a) 적용 후엔 budget이 항상 설정되므로 이 경로는 좁은 explicit-unlimited 케이스에만
  쓰임. compile + 무회귀 확인.

**검증 (A100-40GB, cuVS 26.04.00)**: `make gpu-test-vram` — 무플래그 데몬 기본 budget = 36418 MB
(40465 총량의 90%), 무제한 아님·총량 미만 PASS. 회귀 무영향: installcheck 26/26 + isolation 3/3
GREEN. **상태 갱신: 무제한 기본값 결손 해소.** mempool attribute 기반 *자동 sizing*(아래 follow-up)은
여전히 별개 — 본 작업은 "안전한 기본 cap"이지 "동적 sizing"이 아니다.

### 후속 (ADR-065 follow-up)

active device resource 확정 + CUDA async mempool attribute 기반 자동 sizing은 별도 작업으로 분리. Streaming BF(ADR-064) 첫 컷은 이를 기다리지 않고 보수적 GUC cap으로 출하한다.

## ADR-064 — Streaming / Out-of-Core BF: sidecar-gather 경로 (1차 구현 완료)

**날짜**: 2026-06-09 (1차 구현 2026-06-10)
**상태**: 1차 구현 완료 — 3O 역방향 맵 재활용, pread 기반 out-of-core gather + 청크 GPU BF + running top-k 머지. 분석 출처: workload-notes §H.

### 1차 구현 (2026-06-10)

`CUVS_OP_SEARCH_STREAM_BF` op + `handle_search_stream_bf()`. 경로: filter TID → 3O
역방향 맵(`rev_tids`/`rev_item_ids`) 이진탐색 → item_id 수집 → `.vectors` 사이드카에서
`pread`로 필터 통과 벡터만 gather(전체 상주 없음, offset = `sizeof(header) + item_id*dim*4`)
→ `cuvs.stream_bf_chunk_vectors` 단위 청크 GPU BF(`cuvs_brute_force_search`) → host에서
running 정확 top-k 머지. `last_search_mode=6`(stream_bf).

- **청크 크기 = 정확도 무관**: running top-k 머지는 임의 청킹에 대해 exact. 청크 크기는
  VRAM footprint 노브일 뿐 결과 불변 → GPU 잔여 메모리 조회 불필요(`cudaMemGetInfo` 미사용,
  ADR-065 준수). `cuvs.stream_bf_chunk_vectors` 고정 cap(기본 262144).
- **자동 전환**: `cuvs.stream_bf_selectivity_threshold`(기본 0.0=off). selectivity가 이 값
  미만이면 stream BF 사용, 3O in-VRAM prefilter보다 우선. 사이드카 부재 시 3O prefilter로 폴백.
- **검증**: `test/sql/stream_bf_recall.sql` — 작은 데이터셋 + `threshold=1.0` + 작은 청크 cap으로
  스트림 경로 강제, CPU exact ground truth와 정확 일치(recall@k=1.0), tenant 격리,
  `search_mode='stream_bf'`, 3O 경로와 parity.

**후속(트리거)**: (1) mempool-aware 청크 auto-sizing(ADR-065 follow-up), (2) selectivity×Q
자동 라우팅(현재 수동 GUC), (3) VRAM 초과 대규모 스케일 실측(회귀 CI 밖).

### 배경

VRAM을 초과하는 벡터 데이터셋(예: 벡터 400GB, VRAM 40GB)에서 고선택성 필터 쿼리를 GPU로 처리하는 경로가 없다. 현재 GPU 검색은 인덱스 전체(CAGRA graph + `.vectors` sidecar)가 VRAM에 상주해야 동작한다. VRAM 초과 시 OOM 또는 multi-GPU sharding으로만 대응 가능하다.

D-wedge(ADR-063)의 post-filter 방식도 동일 제약 — GPU가 VRAM 내 전체 벡터에 BF를 수행한 뒤 CPU에서 솎는다. 선택성이 아무리 높아도 GPU는 전체 corpus를 봐야 한다.

### 핵심 병목 분석

streaming BF의 naive 구현(`WHERE` 통과 행 → heap fetch → 행렬 구성 → H2D → GPU BF)에서 gather 단계가 지배 비용이 된다:

```
filter 통과 heapTID 집합
  → heap page random fetch (buffer pool 경합, scattered I/O)
  → vector detoast (TOAST면 청크 fetch + LZ 해제)
  → contiguous 버퍼 복사
  → H2D transfer → GPU BF
```

이는 [Filter-Agnostic Vector Search on PostgreSQL (Lu et al., 2026)](https://arxiv.org/abs/2603.23710)이 CPU HNSW에서 발견한 것과 동형 — page access가 distance computation을 압도한다.

### 결정: sidecar-gather 경로

heap 대신 `.vectors` sidecar를 gather 소스로 사용한다.

`.vectors` sidecar는 item_id 순서로 벡터를 연속 저장하며 detoast가 필요 없다. 3O(ADR-048)가 빌드하는 역방향 맵 `heapTID → item_id`를 재활용하면 gather 경로가 다음과 같이 바뀐다:

```
filter 통과 heapTID 집합
  → 역방향 맵으로 item_id 집합 변환  O(n_filter), 메모리 내
  → .vectors sidecar에서 item_id별 read  heap random I/O 및 TOAST 비용 없음
  → contiguous 버퍼 구성 → H2D → GPU BF (필터 통과분만)
```

### 적소와 한계

**적합한 워크로드**:
- 고선택성 필터 + VRAM 초과 데이터 (online 쿼리 포함)
- exact 대규모 배치 스코어링 / ground-truth 검증

**부적합한 워크로드**:
- 저선택성 (필터 통과 벡터 >> VRAM) — gather 비용이 이득을 상쇄
- Q=1 저선택성 온라인 쿼리 — corpus 전체 스윕 부담. throughput 플레이로 Q가 커야 amortize됨 (A100 기준 compute-bound 임계 Q ≳ 5,000)

selectivity × Q 조합에 따라 streaming BF / D-wedge post-filter / CAGRA 중 최적이 갈린다. 전환 임계값은 3O 완료 후 실험으로 확정한다.

### 착수 조건 (DEFERRED 해제 기준)

1. **3O 완료** — `heapTID → item_id` 역방향 맵이 daemon 메모리에 상주하는 시점 (재구현 없이 재활용)
2. **고선택성 online 쿼리 수요 확인** — 단일 GPU VRAM 초과 + 필터 선택성 < 10% 워크로드가 실측 문제로 보고되는 시점

### 구현 골자 (착수 시)

- daemon: `CUVS_OP_SEARCH_STREAM_BF` op 추가
- `handle_search_stream_bf()`: filter TID → item_id 변환(역방향 맵) → sidecar read → GPU BF dispatch
- IPC: 기존 `filter_shm_key` 필드 재활용, `use_stream_bf` 플래그 추가
- GUC: `cuvs.stream_bf_selectivity_threshold` (자동 전환 임계값)
- running top-k 머지: 청크별 GPU BF 결과를 host에서 누적 정렬
- **청크 크기는 보수적 고정 cap GUC(`cuvs.stream_bf_chunk_vectors`, 예: 기본 262144)로 결정** — raw `cudaMemGetInfo` 사용 금지(ADR-065). 스트리밍 BF는 청크 크기와 정확도가 무관(작으면 반복만 늘 뿐 답 불변)하므로 GPU 메모리 잔여를 조회할 필요 자체가 없다. mempool attribute 기반 자동 sizing은 ADR-065 follow-up으로 분리 — 첫 컷은 기다리지 않는다. (초안의 "RMM pool API 기반 청크 사이징"은 VM 검증에서 cuVS가 해당 pool을 안 씀이 확인돼 철회)

### 대안 기각

- **heap-based gather**: random page I/O + TOAST 비용이 GPU 이득을 상쇄 — sidecar 경로 대비 열위
- **IVF-PQ (ADR-049)**: VRAM 절감 접근이지 VRAM 초과 exact search 해법이 아님
- **multi-GPU sharding (3E/3F/3G)**: GPU 대수 선형 증가 요구 — 비용 문제를 하드웨어로 해결

---

## ADR-066 — Phase 3C 인증 + 매니페스트 버전 호환 게이트

**날짜**: 2026-06-10
**상태**: ACCEPTED / 구현·검증 완료

**배경 (reverse false-done)**: 소스 감사 결과 3C/3D 본체(`src/cuvs_objstore.c` libcurl GCS 클라이언트, 빌드 후 detached 업로드, warmup cold-miss 다운로드+SHA256+relfilenode hard-reject, 3D warmup 풀/cold 등록/관측 컬럼)는 **이미 live 경로에 배선**돼 있었으나 ROADMAP는 3C/3D를 "미완료"로 표기했다. 3A(ADR-009)의 정반대 사례 — 코드는 있는데 SSOT가 뒤처짐. 진짜 결손은 (1) GCS round-trip이 실제로 검증된 적이 없음(엔드포인트 하드코딩 + 테스트 버킷 부재; ADR-024/3G status/spec-audit가 반복 인용한 "bucket 부재로 자동 검증 불가"), (2) 매니페스트 계약의 몇몇 빈틈.

**결정 1 — 닫은 매니페스트 빈틈** (`CuvsManifest` / `cuvs_objstore.c` / `pg_cuvs_server.c`):
- `pg_cuvs_version` 하드코딩 `"0.1.0"` → 단일 출처 `src/cuvs_version.h`의 `PG_CUVS_VERSION`(=0.3.0, `pg_cuvs.control`과 동기).
- **`cuvs_version` 필드 신설** — 스펙 계약이 요구하나 누락돼 있었음. `CUVS_BUILD_VERSION`(빌드 시 링크된 cuVS, =26.04.00) 스탬프. CAGRA 직렬화가 cuVS 버전에 종속되므로 cross-version 로드는 안전 미보장.
- `base_generation`이 업로드 시 항상 `0`이던 것(주석: "not tracked at upload time")을 빌드 시 이미 계산되는 `.tids` body_crc32(`cuvs_crc32`)로 배선 — unsharded(`finish_build_commit`에 `base_generation` 파라미터 추가, 양 콜러가 `tids_gen` 전달) + sharded(`build_sharded`에서 `base_gen` 호이스트) 양 경로.

**결정 2 — load 시 버전 호환 fail-closed 게이트** (`cuvs_objstore_download`): 매니페스트 파싱 후 다운로드 전, `manifest.cuvs_version != CUVS_BUILD_VERSION`이면 hard-reject(REINDEX 요구). 빈 `cuvs_version`(pre-cert artifact)은 unknown→reject(fail-closed). `pg_cuvs_version` drift는 WARN만. 가드 순서: **relfilenode → OID → cuVS version → (download) SHA256**.

**결정 3 — 실 버킷 검증 (사용자 선택: "real ephemeral bucket on VM")**: CI-portable emulator 대신 A100 VM에서 **실제 ephemeral GCS 버킷**으로 round-trip 인증. `infra/scripts/tests/objstore-roundtrip-e2e.sh` + `make gpu-test-objstore`: 버킷 생성(trap으로 파괴) → `--snapshot-uri` 데몬 → 빌드/업로드 → 로컬 wipe(`,relfilenode`만 유지)+restart→warmup 다운로드→exact recall → 3종 fail-closed(corrupt SHA / relfilenode mismatch / cuVS version mismatch) 각각 reject 확인. VM SA가 gcloud 신원과 동일해 IAM 추가 배선 불필요. **emulator 기반 자동 회귀는 후속(트리거)** — `STORAGE_EMULATOR_HOST` 엔드포인트 오버라이드 + fake-gcs-server.

**결정 4 — 3D 보조 동작 마감** (warmup 관측성 + graceful fallback): 후속 점검에서 3D 보조 2항목을 닫았다. (a) **warmup 관측 통계 보존**: `last_warmup_at`/`warmup_duration_ms`/`download_count`/`cache_miss_count`가 cold→hot 전환 시 0으로 리셋되던(사실상 미구현 — 컬럼은 있으나 항상 0) 결함 수정 — `IndexEntry`에 4필드 추가, `reset_entry_stats`에서 0 초기화, warmup 워커 hot 전환부에서 측정값 propagate, hot-entry stat fill이 실제 값 노출. (b) **graceful CPU fallback**: 인덱스 하이드레이션 불가(아티팩트 거부)면 로컬 `.tids` 부재 → backend plan-time artifact gate가 쿼리를 CPU seqscan으로 라우팅 → 정상 top-k 반환(에러/빈 결과 아님). 데몬-측 cache-miss 카운터(`.tids` local-but-not-hot 좁은 창)는 기존 integration scenario 12(eviction/reload)가 이미 커버.

**검증 증거 (2026-06-10, A100-40GB, cuVS 26.04.00)**: `make gpu-test-objstore` 전 항목 PASS — 업로드, 매니페스트 계약 필드, warmup 하이드레이션 recall@10 일치, **warmup 관측성 보존(download_count=1·last_warmup_at set)**, **하이드레이션 불가 시 graceful CPU fallback top-10 정확**, 3종 fail-closed reject, 버킷 생성·파괴 클린. 회귀 무영향: installcheck **25/25** + isolation **3/3** GREEN. 관련: [[ADR-013]], ADR-024(sharded snapshot), ADR-065(cudaMemGetInfo 금지 — 본 작업과 직교).

## ADR-067 — CI 전략: 2-tier (CPU-reference shim + on-demand GPU)

**날짜**: 2026-06-10
**상태**: ACCEPTED / 구현·검증 완료 (2026-06-11). Tier 1 `ci.yml`(CPU shim, 매 PR 자동·무료) + Tier 2 `gpu.yml`(UI 버튼 `workflow_dispatch` + WIF 키리스 GCP 인증, self-hosted A100, 실 installcheck 26/26) — PR #46–48, #50. 스펙: [design/ci-strategy.md](ci-strategy.md). 잔여: emulator 기반 GCS CI 회귀(트리거).

### 배경

GPU CI는 무료 옵션이 없다 — GitHub hosted 러너에 GPU가 없어 self-hosted(사용자 유료 VM)밖에 길이 없다. 그러나 이번 세션의 false-done 버그(3O rev map 미빌드 PR#39, manifest version 스탬프·base_generation=0 ADR-066)는 **하나도 GPU 커널 버그가 아니라 glue**(IPC 직렬화, 데몬 라우팅, fail-closed, `search_mode` 라벨링, manifest 계약)에서 났다. cuVS 커널 자체는 upstream에서 검증된다. → 실제로 무는 버그 클래스는 GPU 없이 잡을 수 있다.

### 결정: 2-tier

- **Tier 1 (CPU-reference shim, GitHub hosted `ubuntu-latest`, 매 PR 자동, 무료)**: `src/cuvs_wrapper.h`(GPU/CUDA 호출의 단일 경계) 전 심볼을 CPU exact-kNN 구현으로 대체하는 TU(`cuvs_wrapper_shim_cpu.c`, `make PGCUVS_CPU_SHIM=1`). 데몬·백엔드 나머지는 불변. plumbing·IPC 계약·fail-closed·mode 라벨링·정확성(shim이 exact라 ground truth)·VRAM 회계 로직을 검증.
- **Tier 2 (실 A100 installcheck, self-hosted GPU VM, 사용자 on-demand)**: **`workflow_dispatch` UI 버튼만**(쓰기권한자 전용; `/gpu-test` 코멘트·`gpu-ci` 라벨 자동 트리거는 fork-PR가 VM에서 임의 코드 실행 위험이라 **비채택**). GPU 커널 correctness·approximate recall 회귀·실 mempool VRAM 거동·latency. release가 아니라 **사용자가 원할 때** 트리거(비용 통제권 사용자). release는 트리거 아닌 머지 정책("최근 Tier 2 GREEN 확인")으로 얹음.

### 무료 성립 조건

(1) public repo = hosted 러너 무제한 무료(공개가 전제). (2) shim 빌드가 CUDA 툴킷 의존 0 — shim 미니 헤더가 `cudaStream_t` 등을 `typedef void*`로 stub, opaque 핸들을 host 구조체로 실체화. → 순수 CPU 빌드.

### Tier 1이 잡는다 / 못 잡는다 (정직)

- **잡는다**: IPC struct padding(CI Linux oracle 클래스), `search_mode` 라벨링(3O false-done을 잡았을 것), fail-closed(SHA/relfilenode/version/base_generation reject), rev map 빌드(build·load 양 경로), manifest 계약, recall(exact ground truth), VRAM 회계 제어흐름. **데몬 자기-회계 budget(ADR-065 해소: 총량 90% cap)은 shim이 fake 총량만 주면 cap 산술이 CPU에서 진짜 돈다** → VRAM budget·OOM·evict_lru 결정적 테스트.
- **못 잡는다(→ Tier 2 전속)**: 실 cuVS/CUDA 통합(API 오용/dtype/stream sync), **approximate recall 회귀**(shim은 exact라 그래프 품질 저하 안 보임), 실 mempool 거동(ADR-065), latency·멀티GPU 실배치.

### 정직성 라벨 (필수)

green CI badge가 "GPU 검증됨"으로 읽히면 그 자체가 CI의 false-done이다. README/badge에 "Tier 1=CPU reference로 plumbing·계약·정확성, GPU 커널·approximate recall·실 VRAM은 on-demand A100(Tier 2)" 명시.

### 대안 기각

- **GPU CI를 매 PR 자동(self-hosted 상시)**: 비용 — 사용자 무예산. 기각, on-demand로 대체.
- **release-only GPU 트리거**: GPU 경로 건드린 비-release PR을 못 막음. 기각, on-demand가 상위호환.
- **mock 없이 unit test만**: glue·IPC·fail-closed·mode·recall 전부 미검증 — 실제 버그 클래스를 놓침. 기각.
- **CPU fallback 경로만 CI**: 데몬/GPU 경로(false-done이 살던 곳) 미검증. 기각, shim이 데몬 경로를 실제로 태움.

### 후속

ADR-066 비고의 emulator 기반 GCS 회귀(`STORAGE_EMULATOR_HOST` + fake-gcs-server)를 Tier 1에 편입 가능. 관련: [[ADR-065]](VRAM 자기-회계), [[ADR-066]](objstore 인증), 3O PR#39(false-done 교훈).

---

## ADR-068 — MAX_INDEXES: 하드월 → 소프트 LRU working-set 캡

**날짜**: 2026-06-10
**상태**: ACCEPTED / 구현·검증 완료 (repo 공개 전, 멀티테넌트 온라인 스케일)

**문제**: 데몬 레지스트리가 `MAX_INDEXES=64` 고정 배열(`g_indexes[64]`). 타깃이 멀티테넌트인데
65번째 테넌트/파티션에서 막히면 첫 외부 사용자 이탈 사유(ADR-061 / workload-notes §G).

**근본 원인(감사로 3개 확인, 단일 아님)**:
1. `load_index`가 레지스트리-풀에서 **슬롯 확보 eviction을 안 함**(`ensure_vram`은 VRAM만 evict).
   VRAM 여유가 있는데 슬롯이 다 차면 `-1` → 검색 miss auto-reload(`handle_search`)가 풀 상태에서
   실패 → 축출된 테넌트가 REINDEX/재시작 없이 못 돌아옴(조용한 CPU 폴백). **이것이 진짜 하드월** —
   build는 이미 evict-on-full로 통과하고 있었다.
2. `finish_build_commit`이 풀에서 hard-ERROR + rollback (반면 `build_sharded`는 graceful defer).
3. 캡 자체가 고정 64.

**결정**: 레지스트리를 *하드월*에서 *소프트 LRU working-set 캡*으로 전환. 최근 N개만 상주,
나머지는 on-demand reload — `handle_search`의 search-miss 경로가 원래 하려던 동작.
- **(A) configurable cap**: `g_indexes`/`g_cold_indexes`를 startup-`calloc` 포인터로 전환,
  크기 = `--max-indexes`(기본 **1024**, was 64). startup 1회 할당·런타임 realloc 없음 →
  `&g_indexes[i]` 주소 + compacting-shift 제거 불변식 유지. `handle_stats`의 스택 배열은
  malloc로(VLA 금지). 16개 사용처를 `g_max_indexes`로 치환.
- **(B) `load_index` 슬롯-확보 eviction**: 풀이면 `evict_lru`로 LRU를 비워 reload 성공
  (sharded 포함). auto-reload 실질 배선.
- **(C) build 경로 graceful defer**: `finish_build_commit`(CAGRA) + IVF-PQ 빌드가 풀에서
  rollback+ERROR 대신 아티팩트 보존 + OK + "reload on demand"(build_sharded 패턴). 캡 초과
  안전망(A의 1024로 드물지만).

**대안 기각**: (a) 단순 상수 상향만 — 여전히 벽 + (B) 미해결로 축출분 복귀 불가. (b) 런타임
realloc 무한 성장 — pointer-stability 위험, startup-fixed로 충분(`--max-indexes` 상향 가능).

**검증 (A100, cuVS 26.04.00)**: `make gpu-test-maxidx` — `--max-indexes 4`로 10테넌트 빌드
**ERROR 0** + 전 테넌트 쿼리 정확 + `pg_stat_gpu_cache` evictions=16/**reloads=10**(축출분이 GPU로
재하이드레이션 = B 증명). 프로덕션 기본 1024 로그 확인. 회귀 무영향: installcheck 26/26 +
isolation 3/3 GREEN. 관련: [[ADR-061]](전략), workload-notes §G.

## ADR-069 — 벤치마크 실험 프로토콜 v2: 물리/판단 분리 + 코스트모델 보정 루프 선행

**날짜**: 2026-06-11
**상태**: ACCEPTED / 프로토콜 확정, 실행 미착수 (스펙: [design/benchmarks/protocol.md](benchmarks/protocol.md))

**문제**: 엄밀 벤치마크에는 세 가지 구조적 함정이 있다. (1) **자원-기울임 공정성** — GPU에 VRAM
40GB를 주고 CPU에 4GB·2프로세스만 주는 비교는 무효인데, DRAM과 VRAM은 GB로 등화 불가.
(2) **보정-재실행 결합** — 코스트모델은 현재 미보정 상수 3개(`CUVS_STARTUP_COST` 등,
CROSSOVER §8)이고 보정엔 촘촘한 교차곡선이 필요한데, 순진하게 설계하면 코스트모델 수정마다
전체 벤치마크 재실행. 국소 신호로 전체를 수정하는 위험도 동반. (3) **차원 폭발** —
{5 사이즈}×{PG 노브}×{인덱스 노브}×{3 config}×{필터}×{증분} 격자 전수는 불가능.

**결정** (4개):
1. **물리/판단 분리**: forced-hnsw/forced-cuvs 곡선(=물리)은 코스트모델 무관 불변 자산으로 1회
   실측. planner-auto(=판단)는 둘 중 하나를 고를 뿐이므로 **EXPLAIN-only 스윕**(셀당 ~ms)으로
   검증 → 보정 루프 비용이 "전체 재실행"에서 "EXPLAIN 재스윕 수 분"으로 절감. 분리가 깨지는
   경계를 규율로 고정: 루프 중 plan-time 상수만 수정 허용, runtime 라우팅
   (`filter_auto_threshold` 등) 수정은 영향 셀만 스코프 재실측. 전 결과 행에
   `cost_model_version`/`runtime_routing_version` 태그.
2. **보정 루프 선행**: Stage A(교차-밀집 물리, 적응 이분탐색: 거친 log-격자 + ratio 부호전환
   구간만 분할) → Stage B(regret 기준 보정 루프: ε=10% 무차별 밴드 밖 regret>0 셀 0개가 합격 —
   교차점 근방 오분류는 손해 ~0이라 무의미) → Stage C(동결·버전) → Stage D(필터·증분·Pareto·
   논문 스위트). **동결 전에 planner-auto 개입 스위트 금지**(전부 무효화되므로).
3. **자원 공정성 = $/J 등화 + raw 공개**: GB 등화 포기. (a) same-box(GPU 인스턴스 부속 CPU/RAM
   전체)와 (b) iso-$(동일 시간당 단가 CPU 인스턴스) 두 baseline 동시 보고 + raw 자원
   (VRAM/RSS/core-s/GPU-s/J) 전면 기록으로 독자 재정규화 보장.
4. **Ring 구조 경쟁자 계약**: Ring A(in-PG 정면: pgvector/pgvectorscale/vchord, iso-recall),
   Ring B(앵커: raw cuVS/faiss — 통합 세금 상한, QPS 슛아웃 금지), Ring C(외부 DB:
   milvus/qdrant/lancedb — 별도 system-level 문서, 운영 비대칭 병기), Ring D(10억+/아카이브 —
   천장 기록만). 각 시스템은 한 링에만.

**대안 기각**: (a) 균일 밀집 격자 — 교차 무관 구간 낭비, 이분탐색이 교차 구간(10K–100K, 마침
실측 최저가 구간)만 조밀화. (b) 오분류 0 합격 기준 — 교차점 경계에서 달성 불가·무의미, regret
한정으로 대체. (c) DRAM/VRAM GB 등화 — 단일 "공정" 숫자는 존재하지 않음, 등화 대신 가격
부여(§2). (d) 보정 루프를 스위트 뒤에 배치 — 수정 시 필터·증분 등 auto 결과 전량 무효화.

**정직한 한계(사전 등록)**: cold/warm·delta backlog·데몬 큐 깊이는 plan-time에 원리적으로 알 수
없어 envelope 도달 불가 구간이 존재할 수 있다 — 보정 실패가 아니라 "plan-time 정보 부족"
클래스의 발견으로 분류, 처방은 런타임 적응 후보로 백로그 적재.

관련: ADR-039(BF 자동선택), ADR-044(프로파일링), ADR-061(전략·표적 세그먼트), ADR-063/064(필터
경로), CROSSOVER §8(코스트모델 재보정 플래그). 트랙: 제품(P0–P5)과 논문(R1–R5) 분리, 상세는
프로토콜 §14.

---

## ADR-070 — 자원 거버넌스 원칙(어떤 레버가 무엇을 통제하나) + 확정 버그 3개

**날짜**: 2026-06-11
**상태**: ACCEPTED / 원칙 채택 + 버그 3개 수정 진행 (repo 공개 전 하드닝)

### 배경

"pg_cuvs가 `maintenance_work_mem`을 준수하나?"라는 질문에서 출발해 표준 PostgreSQL 레버
전반의 준수 여부를 감사하고, 적대적 리뷰 2라운드(PG-시맨틱·운영-SRE·GPU-시스템 렌즈)로 정책 초안을
검증했다. 두 라운드가 초기 가설("문제되는 host 자원을 표준 PG 레버로 천장 씌우자")을 상당 부분
반증했고, 그 과정에서 **정책과 무관하게 코드로 확정된 버그 3개**가 드러났다.

### 결정: 자원이 *실제 사는 곳*으로 강제 계층을 고른다

표준 PG 레버는 **PG 자신의 enforcement 기계(fd.c temp 파일, MemoryContext palloc, executor 취소)를
통과하는 자원만** 강제할 수 있다. pg_cuvs의 핵심 자원(memfd/shm 코퍼스, 데몬 host RAM, GPU VRAM,
외부 아티팩트)은 전부 그 밖이다. 따라서:

| 자원 | 진짜 enforcement 레버 | cuvs 자체 레버의 역할 |
|------|----------------------|----------------------|
| PG 기계 내부 (취소·병렬 grant·플래너·VACUUM) | 표준 PG 레버 — **이미 준수** | 없음, 유지 |
| host RAM (코퍼스·데몬 배열) | **OS/cgroup** (`MemoryMax=`, `RLIMIT_AS`) | `cuvs.max_build_mem_mb`는 cgroup 벽 닿기 전 깨끗한 ERROR를 내는 soft fail-fast일 뿐(보증 아님). 대안: 코퍼스를 PG `BufFile`로 옮기면 `temp_file_limit`이 *진짜로* 적용 |
| VRAM (빌드 scratch) | **reactive evict-and-retry** + RMM pool release-threshold cap | `cuvs.max_vram_per_gpu`는 soft admission floor, 예측 천장 아님 |
| 정확성/복제 (아티팩트) | **백엔드가** `.tids` 헤더에 system_identifier+timeline 스탬프 + plan-time 검증(데몬은 백엔드 판정을 신뢰만) | timeline 불일치→ERROR(fail-closed); 부재→degrade+SQL-level WARNING |

**철회(category error로 확정)**:
- `maintenance_work_mem`-as-build-ceiling — 의미 불일치(scratch≠full materialization), 기본 64MB면
  정상 빌드도 ERROR, per-backend라 system-wide 아님, 병렬 워커당 N배.
- `temp_file_limit`-on-memfd/shm — PG의 `fd.c`가 이 fd들을 절대 못 봄. 노브가 거짓말을 함.

### 확정 버그 3개 (코드 검증 완료, 이번에 수정)

1. **VRAM 회계 누락** — `total_vram_used`(`pg_cuvs_server.c:560-582`)가 unsharded `main_bf_vram_bytes`,
   sharded `shards[].bf_vram_bytes`를 합산 안 함 → eviction 과약정 → 빌드/검색 OOM. (IVF-PQ는
   `vram_bytes`와 `ivfpq_vram_bytes`를 둘 다 set하므로 후자를 더하면 이중계상 — 주의.)
2. **빌드 락 starvation** — `handle_build`/`build_sharded`가 `g_index_mutex`를 GPU 빌드(`cuvs_cagra_build`,
   수 분)·디스크 I/O 내내 보유 → 그동안 모든 검색/통계/드롭 블록. 뮤텍스가 진짜 필요한 건 VRAM 회계와
   registry swap뿐. → reservation-counter로 GPU 빌드 구간 언락.
3. **빌드 OOM evict-retry 부재** — `cuvs_cagra_build` NULL(OOM 구분 불가) 시 즉시 BUILD_FAILED.
   `estimate_vram_bytes`가 빌드 scratch를 빼므로 사전 `ensure_vram` 통과 후에도 OOM 가능. OOM 신호
   (`cuvs_last_build_was_oom`, RMM `bad_alloc` 포함) + `inject_build_oom` seam(opcode 20) + 데몬이 OOM 시
   evict 후 1회 재시도. **수정 완료**.

**부수 발견 — IVF-PQ eviction 크래시(기존 잠복 버그)**: #3 retry를 Tier-1 CI에 올리자 데몬이 SEGV. ASAN
백트레이스로 근본 원인 확정 — `evict_lru → save_index → cuvs_cagra_serialize(e->handle)`인데 IVF-PQ 엔트리는
`e->handle==NULL`(인덱스가 `ivfpq_handle`에 있음) → NULL deref. `ivfpq_smoke`가 남긴 IVF-PQ 인덱스가 LRU일 때
retry의 `evict_lru`가 이를 건드려 터짐. **IVF-PQ 인덱스는 원래부터 안전하게 evict 불가**(maxidx는 CAGRA-only라
못 잡음; ADR-068 soft-LRU의 사각). 수정: `evict_lru`에 IVF-PQ 분기(아티팩트 durable → save 없이 free +
reload-on-demand, sharded 패턴) + `save_index` NULL-handle 방어. **ASAN을 Tier-1 데몬 빌드에 상시 편입**(UAF/오버플로 커버).

### 대안 기각

- **데몬을 거버넌스 권위자로(admission control)**: 데몬은 PG 내부(pg_control/timeline)를 못 읽고, 코퍼스는
  백엔드가 접촉 전 이미 할당하며, system_identifier는 standby에서 primary와 동일(클론). 새 IPC 왕복+lease+
  TOCTOU 처리가 필요한 무거운 신규 설계 → 이번 미채택, 백로그.
- **빌드 scratch를 정적 배수(3-10x)로 예측**: intermediate/graph degree·IVF-PQ vs NN-descent·AUTO 불투명,
  cuVS에 peak 질의 API 없음 → 과거부+과소부 동시. reactive evict-retry가 정답(버그 #3).

### 검증

Tier-1 CPU shim 회귀(installcheck, **PR #54 GREEN 27/27, 데몬 ASAN 빌드**): `vram_accounting`(버그#1),
`build_lock`(버그#2 — 빌드 정상 + reservation no-leak), `build_oom`(버그#3 — OOM 1회 주입 → evict + retry 성공),
`build_multi_oom`(#2/#3을 **병렬빌드 `handle_build_multi`**에 적용 — 강제 병렬 + OOM → evict + retry, 데몬 로그로
`[handle_build_multi] build OOM ... retrying` 확인). 모두 ASAN 무크래시. **#2/#3은 세 빌드 경로 전부 적용**
(`handle_build`/`build_sharded`/`handle_build_multi`). 빌드 락 **동시성**(starvation 부재)과 `build_sharded`
멀티GPU는 단일 클라이언트·단일 GPU shim으로 검증 불가 → Tier-2. 대형 항목(cgroup 가이드, scratch-aware admission,
백엔드 스탬프, corpus→BufFile, daemon host-bytes cap)은 ROADMAP 트리거 백로그.

**Tier-2 검증 (A100, cuVS, 2026-06-11)**: installcheck **30/30** + isolation **3/3** 실 GPU 통과(신규 4종·IVF-PQ
eviction·병렬빌드 포함; shim reconcile expected가 실 GPU와 일치). **빌드 락 starvation 부재 확정** — 6.97초 GPU
빌드 중 동시 검색 25회 각 50–110ms(블록 없음). 잔여: `build_sharded` 멀티GPU(2+ GPU 필요, dev VM은 단일 A100).

### 후속

관련: [[ADR-068]](MAX_INDEXES 소프트 LRU — 같은 eviction/회계 경로), [[ADR-065]](VRAM 자기-회계),
[[ADR-057]](corpus 핸드오프). 보고서: `docs/reports/2026-06-11-resource-governance-audit.md`.

---

## ADR-071 — standalone `bruteforce` AM: no-graph-build exact GPU 검색

**날짜**: 2026-06-12
**상태**: ACCEPTED / 설계 확정, 구현 미착수 (구현 담당: 로컬/VM 세션, 핸드오프: 이슈 #56)

**문제**: GPU exact brute-force가 **단독 실행 불가**. 현재 BF는 cagra 인덱스의
`cuvs.search_mode=brute_force` 모드로만 접근 가능 → `CREATE INDEX USING cagra`(비싼 그래프
빌드)를 강제당한다. 그런데 데몬 BF 검색 경로는 `.vectors`+`.tids` 사이드카만 읽고 `.cagra`
그래프는 **전혀 보지 않는다**(검증: `pg_cuvs_server.c:985-1049` — `CuvsBfIndex`는 `.vectors`를
`cuvs_vectors_read`로 lazily 빌드, "brute_force must never evict a base CAGRA index"). 즉 BF에게
그래프는 순수 dead weight인데 빌드가 강제로 생산한다. 이는 BF의 **시그니처 가치 = no-build**
(즉시 쿼리·항상 최신·exact·유지보수 0)를 무효화한다. 측정 근거(operational-guide.md): gpu-bf가
cpu-seq를 60–500× 압도하고, N≲50k에선 cagra보다도 빠르다(exact인데).

**결정**: standalone **`bruteforce` AM** 추가. 빌드는 `.tids`+`.vectors` 사이드카만 생성하고
`cuvsCagraBuild`(그래프 구축)를 **스킵**한다. 검색·비용 분기·사이드카 I/O는 **기존 BF 경로를
그대로 재사용**(데몬 검색 코드 무변경). 이로써 BF가 그래프 없이 빌드(=O(N) 복사 수준)되고,
3-path 결정면({cpu-seq, gpu-bf, gpu-cagra})에서 gpu-bf가 **독립 비용화 가능한 1급 경로**가 된다.

**구현 (로컬, 6 touch-point)**:
1. AM 등록 — `sql/`: `CREATE ACCESS METHOD bruteforce HANDLER ...` + opclass(`vector_l2_ops` 등).
2. `ambuild` — 데몬에 "vectors-only build" 요청 → `.tids`+`.vectors`만 persist, 그래프 스킵.
3. IPC build frame에 `vectors_only` 플래그 1개 추가(`cuvs_ipc.c`).
4. 데몬 `handle_build` — 플래그 set 시 `cuvsCagraBuild` 분기 스킵, `.tids`+`.vectors`만 영속화
   (tmp+rename+fsync 경로 재사용, `pg_cuvs_server.c`).
5. `amcostestimate` — 기존 BF 분기(`STARTUP + ROWS·N`) 재사용. (`CUVS_STARTUP_COST` 보정은 별건.)
6. `amgettuple`/search — 기존 BF 검색 경로 재사용(데몬 무변경).
   검증: `make installcheck` 녹색 + GHA `build=true` 회귀.

**합격 기준**: `CREATE INDEX ... USING bruteforce`가 그래프 없이 빌드되고(빌드시간이 동일 N의
cagra 대비 대폭↓), 검색 recall=1.0, VRAM에 그래프 부재(사이드카만 상주), gpu-bf 쿼리 성능이
기존 "cagra+search_mode=bf"와 동등.

**대안 기각**: (A) `cagra WITH (build_graph=false)` reloption — 최소 변경이나 의미론 어색("그래프
없는 cagra 인덱스")이고 플래너가 BF를 독립 경로로 비용화 못함 → 임시방편으로만 가치, 정석 아님.
(C) 순수 heap-scan custom scan(아티팩트 0, 진짜 no-build) — `.tids` 생성/MVCC·TOAST 매 쿼리
재마샬링 비용 + seqscan 대체 노드라 hook이 달라 변경 규모 큼 → 후속 백로그.

**정직한 한계**: standalone BF도 `.vectors` 사이드카(원본 코퍼스 N·dim·4B; 1M·1024≈4GB)를
디스크/VRAM에 상주시킨다 → 큰 N에서 VRAM 압박(`bf_float16`/스트림 BF ADR-064로 완화). 따라서
이건 "진짜 no-build(아티팩트 0)"가 아니라 **"no-graph-build(O(N) 사이드카만)"**이다. 또한
load-dependent `bf_batch_wait` 라우팅과 `CUVS_STARTUP_COST` 재보정은 이 ADR 범위 밖(별도 작업).

관련: ADR-039(BF 자동선택), ADR-064(스트림/OOC BF), ADR-069(벤치 프로토콜),
[operational-guide.md](../docs/operational-guide.md)(측정 근거 — gpu-bf vs cpu-seq/cagra), 이슈 #56·#58.

---

## ADR-072 — Disk DiskANN tier 재개 시 구현 방향: cuVS 업스트림 기여(advocate/PR), 포크 회피

**날짜**: 2026-06-12
**상태**: ACCEPTED / 방향 기록 (실행은 ADR-026 트리거 충족 시). 근거: 3b-diskann-spike.md, ADR-025/026, ADR-061. **2026-07-24 개정 — 방향 3 철회, 신규 방향 4(포팅) 채택. 아래 "개정" 절 참조.**

**문제**: 3B(larger-than-RAM disk DiskANN cold tier)는 ADR-026에서 보류됐으나, 향후 트리거(1B+ 수요 / cuVS PQFlash stable / 128GB+ VRAM) 충족 시 "어떻게 구현하나"가 미기록 상태였다. 스파이크(3b-diskann-spike.md) 결과 cuVS 26.04는 Vamana **그래프 빌드는 정상**(in-memory recall 0.999)이나 **disk/PQFlash 직렬화가 PQFlash 비호환**(`sector_aligned` 출력이 1001 섹터 vs DiskANN 417 섹터 → PQFlash가 rerank 벡터를 잘못된 오프셋에서 읽어 recall 0.405로 붕괴). 또한 `cuvsVamanaSearch` 부재(Vamana는 build+serialize 전용, 검색은 MS DiskANN CPU에 의존). 이 갭을 닫는 길은 세 갈래이고, 그 선택과 기각을 고정한다.

**결정**: 재개 시 다음 방향만 취한다 — **우리는 어답터/기여자, 포크는 최후 수단**.

1. **방향 1 (advocate) — GPU Vamana disk 검색기**: cuVS disk index를 GPU에서 직접 검색(= cuVS #2197). 셋 중 유일하게 검색까지 GPU. **그러나 우리가 구현하지 않는다 — NVIDIA/cuVS 영역**. 이유: (a) GPUDirect Storage 기반 disk graph traversal은 연구급 시스템 프로젝트로 Postgres 확장 범위 밖, (b) PQFlash는 I/O 바운드(쿼리당 SSD 읽기가 지배)라 GPU 이득이 본질적으로 불확실 — 대량 배치(throughput)+GDS라야 의미, 단일 쿼리 latency엔 CPU 대비 이점 미미. → cuVS #2197을 업스트림에 advocate하고 어답터로 남는다.

2. **방향 3 (선택 — 할 거면 이것) — PQFlash 호환 cuVS serializer**: cuVS `vamana::serialize(sector_aligned)`가 MS DiskANN PQFlash 섹터 포맷을 정확히 쓰게 한다(= cuVS #1501, #905=OPQ codebooks에 의존). GPU 가치는 **빌드에 한정**(검색은 stock MS DiskANN CPU PQFlash) — 3I "GPU 빌드 → CPU HNSW 서빙"의 larger-than-RAM 버전으로 일관. **포크가 아니라 업스트림 PR**로 추진(유지보수 ~0, 굿윌). 우리 스파이크의 섹터-패킹 데이터(파일을 다 조립해도 1001 vs 417로 붕괴 — #1501이 현재 보는 "빠진 파일" 차원을 넘는 레이아웃 결함)를 #1501에 기여.

**대안 기각**:
- **방향 2 (PQFlash 포크/어댑터)**: MS DiskANN 리더를 포크해 cuVS 레이아웃을 읽게 함. 기각 — 얻는 건 CPU 검색(GPU 가치 0 = pgvectorscale 영역)인데 **MS DiskANN 포크 + cuVS·DiskANN 두 moving target을 동시 유지**해야 함(둘 중 하나만 포맷 바꿔도 깨짐). 최악의 유지보수 위치.
- **자체(in-tree) 포크로 방향 3 수행**: 업스트림 PR 거부 시에만 고려. 기본은 업스트림.
- **즉시 착수**: 기각 — ADR-026 트리거 미충족(세그먼트 비표적·CPU+NVMe 경제성 우위). VRAM 천장 밀기는 IVF-PQ(3P/ADR-049)·streaming BF(ADR-064)로 이미 처리됨.
- **vchord 공존으로 cold tier 대체** (2026-06-14 검토): DiskANN 라이브러리 대신 VectorChord(RaBitQ, CPU)를 large-N cold tier로 채택하고 공존시키는 안. vchord는 프로덕션 검증(3.2B halfvec, p50 761ms)·50M recall 0.9991·cuVS 블로커 없음·노력 ≈0(추천/공존)으로 단기 리스크가 낮다. 그럼에도 **기각** — (a) AGPL-3.0 전염 + 우리 manifest/fail-closed/GCS-snapshot 거버넌스 **밖**, (b) 별도 확장이라 "self-contained hot+cold 단일 시스템" 제품 서사가 깨짐, (c) GPU 빌드 레버리지가 k-means(=pgpu 영토)로 축소. 서빙은 양쪽 다 CPU+NVMe rerank로 동급이나, **소유권·permissive 라이선스(MS DiskANN MIT + cuVS Apache-2.0)·통합 거버넌스**를 cold tier에서도 유지하는 쪽이 제품 목표에 부합. → cold tier는 우리가 소유한다(DiskANN 라이브러리). 단 vchord를 우리가 GPU-가속하지는 않는다(pgpu가 이미 한 일, ADR 비교는 본 ADR 말미 참조). 대규모 수요자에겐 vchord/pgpu를 공존 선택지로 안내하되 plan of record는 아니다.

**cuVS 업스트림 이슈 매핑** (스파이크 발견 = 이미 트래킹, 전부 OPEN, milestone 없음): #2197 Vamana/DiskANN search on GPU(방향 1) · #1501 Vamana SSD index ↔ diskannpy 호환(방향 3, #905 의존) · #1380 host-dataset build `cudaErrorIllegalAddress` · #905 OPQ codebooks/rotation. (+ #1753/#1943 fp16, #1423 cuvs-bench, #906 disk 포맷 문서). 비고: cuVS가 26.08에서 Vamana 활발(#2214 device permute, 예제 DRAFT #2064) → 우선순위 상향 advocate 적기.

**순위** (2026-06-12 원안): 방향 3(업스트림 기여) > 방향 1(advocate) > 방향 2(회피).

---

### 개정 (2026-07-24) — 방향 3 철회, 방향 4(AiSAQ 레이아웃 포팅) 채택

**본 ADR의 핵심 원칙은 유지된다** — "cold tier는 우리가 소유한다", "포크는 최후 수단",
"두 moving target을 만들지 않는다". 바뀐 것은 그 원칙을 만족하는 **경로**다. 상류 상황이
2026-06-12 이후 달라졌기 때문이다.

**개정 근거 — 1차 자료 확인 (2026-07-23, `pg_cuvs_docs/docs/ANN-SYSTEMS.md` 6.2·7.6.1)**

1. **방향 3의 대상이 동결됐다.** `microsoft/DiskANN` main은 **DiskANN3**(Rust,
   `DataProvider` trait 기반)로 재작성됐고, `PQFlashIndex`를 포함한 C++는 `cpp_main`
   브랜치로 이관되어 README가 "not actively developed or maintained"라고 명시한다. 커밋
   활동 대비: `cpp_main` 약 5개월 2건 vs `main` 3일 5건. 즉 #1501을 PQFlash 호환으로
   고쳐도 **호환 대상이 유지보수되지 않는다.**
2. **더 나은 경로가 있고 cuVS on-disk는 단기 로드맵에 없다.** 현재 NVMe disk-ANN에서는
   **AiSAQ**가 유력한 오픈소스이며 Vamana 직접 구현보다 우선한다. cuVS 자체의 on-disk
   경로는 단기 로드맵에 없다. 즉 방향 1(advocate #2197)의 기대값도 함께 내려간다.
3. **AiSAQ는 우리가 산출물을 밀어 넣는 대상이 아니다.** cuVS integrations 페이지가
   "AiSAQ can use NVIDIA cuVS to accelerate index build, including Vamana graph
   construction and k-means workflows"라고 서술하듯 **AiSAQ가 cuVS를 호출하는 쪽**이다.
   워크플로 문서는 "A tool to convert from DiskANN index to AiSAQ one is not delivered"를
   명시하고, `build_disk_index`에 사전 계산 산출물 주입 플래그(codebook·그래프·단계
   건너뛰기)가 **없다**. 따라서 #1501 serializer를 "AiSAQ를 위해" 존치할 근거도 없다.
4. **그 cuVS 가속 AiSAQ 빌드는 공개 산출물에 없다.** Kioxia 정본(`aisaq_release`: CUDA
   흔적 0, `pushed_at` 2025-06-30), Knowhere `src/index/diskann/`(cuvs/cuda/gpu 참조 0,
   I/O는 `aio`/`uring`), Milvus 2.6.4+ 문서(GPU 언급 전무) — 셋 다 음성. Kioxia+NVIDIA의
   4.8B·7.8x 실측(2026-03-16)은 존재하나 코드 소재는 확인되지 않는다.

**방향 4 (신규, 채택) — AiSAQ 인라인 PQ 레이아웃을 자체 직렬화 계층으로 포팅**

AiSAQ를 조각내면 우리가 이미 가진 것과 없는 것이 갈린다.

| 조각 | 우리 상태 |
|---|---|
| Vamana 그래프 | cuVS 제공. in-memory 라운드트립 recall 0.999 (3b-diskann-spike.md) |
| PQ 코드북(k-means) | cuVS 제공 (`cuvs::cluster::kmeans`) |
| **인라인 PQ 디스크 레이아웃** | AiSAQ의 실제 기여. **직렬화 포맷 문제** |

AiSAQ 논문 자신이 "From Vamana graph and PQ vectors generated by DiskANN, a single AiSAQ
index file is generated"이라고 적듯 **새 그래프 알고리즘이 아니라 데이터 배치 기법**이다.
메커니즘은 각 노드 레코드에 이웃들의 PQ 벡터를 인라인해 "한 번 읽으면 다음 후보 평가에
필요한 것도 딸려 오게" 하는 것이며, 논문은 이를 DiskANN 블록의 **이미 비어 있던 영역을
채우는 것**("no additional I/O requests")으로 설명한다.

따라서 가져올 것은 **포맷 하나**이고, 이 프로젝트는 이미 직렬화 계층을 소유하고 있다
(`src/cuvs_util.c` 아티팩트 헤더·CRC, `src/cuvs_objstore.c` 스냅샷/복원). **남의 구현을
링크하는 것이 아니라 배치 기법을 우리 계층으로 옮긴다** — 임포트가 아니라 포팅이며,
이것이 본 ADR의 "우리가 소유한다" 원칙과 정합한다.

NVIDIA 권고와 충돌하지 않는다. "Vamana 직접 구현 말고"는 **그래프 알고리즘을 직접 만들지
말라**는 뜻이고, cuVS Vamana를 쓰는 이상 지켜진다. AiSAQ에서 가져오는 것은 알고리즘이
아니라 레이아웃이다.

**대안 기각 (개정 시점)**

- **Kioxia AiSAQ 링크 + 자체 패치**: 13개월 정지한 프로젝트를 포크하는 것. 리베이스
  부담은 없으나 버그·보안 수정을 전부 떠안는다 — 본 ADR이 방향 2를 기각한 사유보다 나쁘다.
- **Knowhere 링크 + 업스트림 기여**: 기여 자체는 포크가 아니고, Knowhere는 활발하며 같은
  저장소에 cuVS 통합(`src/common/cuvs/`, `src/index/gpu_cuvs/`)과 AiSAQ를 **이미 둘 다
  갖고 있다**(아직 연결되지 않음). 기각 사유는 기여가 아니라 **그 결과물을 쓰려면 Milvus의
  인덱스 라이브러리를 PG 확장에 링크해야 한다**는 점 — 의존성 추가가 아니라 아키텍처
  결정이다.
- **공개 대기**: 트리거가 아니라 외부 의존이다. 아래 트리거 개정 참조.

**트리거 개정** — 3B 재개 트리거에서 **"cuVS PQFlash stable"을 제거**한다. 두 번 틀렸다:
대상이 동결된 것이 첫째이고, 더 근본적으로 **남의 릴리스 일정에 우리 재개 시점을 묶은
형태**라는 것이 둘째다. 대체 트리거는 **"AiSAQ 레이아웃 포팅 착수 판단"** — 우리가 결정할
수 있는 것이어야 한다는 원칙을 만족한다. 나머지 둘(1B+ 수요, 128GB+ VRAM)은 유지.

> **귀속 정정**: 이 트리거는 **ADR-026 본문에 없다.** ADR-026의 재검토 조건은 "VRAM 128GB+
> 환경에서 100M+ 스케일 요구가 생길 때"뿐이다. "cuVS stable" 조건은 본 ADR의 문제 서술(위)과
> `ROADMAP.md` 3B 행, `design/specs/phase-record.md` Phase 3B 항목에서 자라난 것이며, 그 세 곳 중
> **로드맵 성격인 뒤의 둘을 이번 개정에서 함께 정리**했다. 본 ADR 문제 서술의 원문은
> 2026-06 시점의 기록이므로 그대로 둔다.

**순위 (개정)**: 방향 4(포팅) > 방향 1(advocate #2197, 기대값 하향) > 방향 3(철회) ·
방향 2(회피).

**남는 위험 (미해소)**

- **동등성 미보장**: 자체 포맷의 recall·지연시간이 AiSAQ 논문 수치에 못 미칠 수 있고
  비교 기준선이 없다. 논문 자신도 일부 데이터셋(SIFT1M, KILT E5)에서 DiskANN 대비 I/O
  레이턴시 저하를 인정하되 "not critical"로만 서술하고 수치를 제시하지 않는다.
- **포맷 유지보수**: 자체 포맷은 영구 소유한다. 다만 이는 이미 하는 일의 확장이지 새
  종류의 부채가 아니다.

**cuVS 이슈 처리**: #1501(PQFlash 호환 serializer)을 **cold-tier 재개 전제에서 제외**한다.
다만 #1501·#2197·#1380·#905의 재현·특성화 자체는 상류 기여로서 유효하며 대외 서사에서
유지한다. 철회하는 것은 "그 수정을 우리 콜드 티어의 전제로 삼는 것"이다.

**신규 관찰 대상 — DiskANN3 `DataProvider`** (보류): 상류가 trait 기반으로 전환하면서
파일 포맷을 바이트 단위로 맞추는 대신 인터페이스를 구현하는 경로가 생겼다. Bf-tree
provider가 "how to connect to a B-tree in your database" 예시로 제공되고, IP-DiskANN /
Fresh-DiskANN 기반 실시간 갱신과 속성 필터 훅을 표방한다 — 이 프로젝트의 미해결 축과
겹친다. **단 GPU와 cuVS가 어디에 들어가는지가 미해결이며, 채택 시 제품 정체성이 바뀔 수
있어 별도 전략 판단이 선행되어야 한다.** 현 시점 로드맵 항목 아님.

**근거 문서**: `pg_cuvs_docs/docs/ANN-SYSTEMS.md`(6.1 DiskANN 메모리 배치, 6.2 DiskANN3,
7장 AiSAQ, 7.6.1 코드 소재, 7.6.2 결정), `pg_cuvs_docs/docs/INTERNALS.md` 29장·37.3.

**대안 cold-tier 경로 — RaBitQ + GDS (graph 아닌 IVF, 2026-06-16 추가)**: 위 셋은 전부 graph(Vamana/PQFlash) 계열이다. 별도로, **ADR-076 RaBitQ(`rabitq` AM)가 자라면** GPU cold tier의 다른 길이 열린다: RaBitQ 코드(136 B/vec, 압축)만 VRAM 상주 + 원본 rerank 벡터는 **NVMe→VRAM 직접 DMA(GPUDirect Storage/cuFile)**로 끌어와 ADR-064 streaming-BF sidecar-gather(현재 `pread`→host→H2D)를 직접-DMA로 진화. 측정 근거(bench run #35, `bench/protocol/spikes/ivfpq_refine_spike.py`): cuVS refine가 rerank로 recall을 0.91→0.97로 올리는 건 확인됐고, 유일한 미해결은 "원본을 VRAM에 안 두고 싸게 가져오기" = GDS. **전제(트리거)**: NVMe Local SSD + `nvidia-fs` + `cuFile` 검증 장비(현재 `pg-cuvs-dev`에 부재 → 개발/적용 불가). 주의: GDS per-query I/O는 GPU 저지연 강점과 상충하므로 throughput 워크로드에 한정. **RaBitQ는 이 cold tier 필요 시점을 먼저 밀어낸다**(VRAM 천장 7.5×↑ → 50M이 단일 A100에 상주, ADR-076) — GDS cold tier는 그 이후의 escalation.

관련: ADR-025(50M 벤치·포지셔닝), ADR-026(3B go/no-go·트리거), ADR-061(전략·표적 세그먼트), ADR-049(IVF-PQ), ADR-064(streaming BF), ADR-076(RaBitQ·GDS cold-tier 경로), 3b-diskann-spike.md / 3b-diskann-decision.md.

**업계 선례 — EDB pgpu / VectorChord** (2026-06-14 비교): pgpu(EnterpriseDB, Rust/pgrx, AGPL-3.0, v2.0.0)는 cuVS **k-means centroid만** GPU로 계산해 vchord external-build에 넘기는 "GPU 빌드 가속기"다 — 검색은 vchord(CPU). 즉 우리 3I/방향 3과 같은 "GPU 빌드 → CPU 서빙" 철학의 상용 선례이나 **인덱스 계열이 IVF로 다르고 Vamana/PQFlash와 무관**하므로 DiskANN 구현 참조 가치는 없고(난관=cuVS #1501 PQFlash serializer), 전략 패턴 검증 의미만 있다. EDB의 다른 GPU 자료(spark-rapids-tutorial)는 OLAP를 외부 Spark+RAPIDS로 오프로드하는 튜토리얼로 벡터 검색과 무관. 요지: **EDB 노선 = GPU build/analytics 오프로드, in-Postgres GPU search 부재** → pg_cuvs의 GPU filtered exact hot tier 자리는 미개척으로 남아 있고, cold tier 소유(본 ADR)는 그와 별개의 통합·라이선스 판단이다.

**추가 (2026-08-04) — 산술 판정: 그래프 경로는 경제성으로 사망. 트리거에 K1 선행 조건 추가.**

방향 4 채택으로 외부 블로커(PQFlash 비호환·대상 브랜치 동결)는 우회 가능해졌으나, 남은 질문
"그래서 GPU가 거기서 무엇을 하는가"를 산술로 답한 결과 **방향 4는 자기가 표적하는 세그먼트에서
조차 GPU 우위가 없다**. 분석 전문: `docs/reports/2026-08-04-aisaq-gds-viability.md`.

- **결정적 불변식**: AiSAQ의 정의상 섹터 1회 읽기 = 노드 1개 = 이웃 R개의 PQ 코드이므로
  `초당 PQ 평가 수 = IOPS × R`. hop 수·beamwidth·visited nodes가 **전부 상쇄**되고 드라이브가
  GPU 수요의 천장을 잠근다. NVMe 1.0M IOPS × R=64 = 6.4×10⁷ evals/s = **A100의 0.13 %**이며,
  같은 부하를 **AVX-512 CPU 0.32코어**(비관적으로도 1.3코어)가 감당한다. R=128 + Gen5로 밀어도
  0.7 %, PQ 처리량 가정이 ±5배 틀려도 격차가 700배라 강건하다.
- **지연**: 의존 hop ≈ 38 × 100 µs = 하한 3.8 ms, 포화 시 p50 8–15 ms. 자사 VRAM 상주 경로의
  실측 0.8–1.1 ms보다 4~15배 느리다 — GPU의 저지연 논거가 디스크에 붙는 순간 소멸한다
  (ADR-061 렌즈 B "GPU는 VRAM→PCIe 절벽으로 우아한 spill이 없다"의 정량화).
- **GDS 부적합(그래프 한정)**: 총 대역폭이 4 GB/s라 CPU 바운스가 0.4코어에 불과해 제거 가치가
  없고, 더 근본적으로 **제어 경로가 CPU에 남아** 쿼리당 38회의 왕복이 CPU를 경유한다. 이 접근
  패턴에 맞는 원시연산은 커널 내부에서 NVMe 읽기를 발행하는 계열(BaM)이며 cuVS 미제품화.
- **[신규] "추가 I/O 없음"은 차원 의존적**: 레코드 `d×4 + R×4` 대비 4096 B 섹터 슬랙이 128d
  (SIFT)는 이웃 64개 전부를 수용하나 **768d는 24개분, 1024d는 음수**다. 표적 차원에서 논문
  헤드라인 조건이 얇아지거나 깨진다 — 위 "동등성 미보장"의 **구체적 기전**이며 순수 산수로
  검증 가능하다.
- **[신규] 누락 비용**: 본 ADR은 비용을 "포맷 하나를 우리 직렬화 계층으로 포팅"으로 잡았으나,
  필요 동시성 B ≈ 25–64는 데몬 배치 코얼레싱에서 나올 수 없고(디스크 경로 상한 6.7k QPS라
  1,000 µs 창당 ~7개) **in-flight 쿼리 수**에서 나와야 한다. 즉 **쿼리당 38회 의존 라운드를
  가진 비동기 I/O 상태 기계로 데몬을 재작성**하는 비용이 동반된다(현 연결-스레드당 동기
  `handle_search`와 구조가 다르다). 부수로 TB급 리플리카 부트스트랩, O_DIRECT/정렬 요구와
  `$PGDATA` 하위 배치의 충돌, 불변 온디스크 그래프의 TB 재작성 컴팩션.

**트리거 보강**: 재개 트리거 "AiSAQ 레이아웃 포팅 착수 판단"에 **경제성 반증(K1) 통과를 선행
조건으로 추가**한다. K1 = `fio` 4KB 랜덤 IOPS + AVX PQ-ADC 마이크로벤치로 `IOPS × R`을 CPU
1코어와 비교하는 반나절 실험이며 **GPU도 GDS 장비도 필요 없다**. 현 트리거는 "우리가 결정할 수
있는 것"이라는 원칙은 만족하지만 **경제성 반증을 요구하지 않았고**, 그것이 이 안의 실제 사망
원인이다.

**cold-tier 트랙의 잔존 경로**: 위 "대안 cold-tier 경로 — RaBitQ + GDS(graph 아닌 IVF)"만
남는다. 그 결합은 산술상 옳다 — rerank gather는 후보 1,000개의 원본(768d f32 ≈ 3 MB)을 한 번에
끌어오는 **배치형 대용량**이라 GDS의 적소다. 단 하드웨어(NVMe + `nvidia-fs` + `cuFile`)
미확보로 여전히 착수 불가이며, **RaBitQ 본체는 이 블로커와 무관하다**(ADR-076 2026-08-04 추가).

---

## ADR-073 — GPU exact brute-force 1급화: 상주 `flat` AM (A1) + transient 무인덱스 (B, 후속) + 플래너 라우팅

**날짜**: 2026-06-14
**상태**: ACCEPTED. **A1(`flat` 상주 AM) + B(transient 무인덱스 CustomScan) 구현·VM 검증 완료**(2026-06-14, A100). 라우팅 cost 캘리브레이션(`cuvs.gpu_bruteforce` off→auto 승격)은 후속 단계. ADR-071을 **흡수/supersede**한다.

**문제**: GPU exact brute-force는 cuVS를 가장 잘 드러내는 핵심 기둥(filtered exact BF = CPU 대응물 없는 cuVS-네이티브 차별점)인데, 두 가지로 *2급 시민*에 머물러 있었다. (1) BF가 cagra 인덱스의 `cuvs.search_mode='brute_force'` **옵션**으로만 접근 가능 → 비싼 그래프 빌드를 강제당하고 플래너가 BF를 독립 비용화 못함. (2) ADR-071의 `bruteforce` AM 안은 `CREATE INDEX`로 "무빌드"를 선언하는 **형용모순**.

**결정**: GPU exact BF를 1급으로 승격. 능력은 하나(matmul→L2→topK, exact, recall=1.0)이고 **워크로드가 물질화 방식을 가른다** — 두 체제로 구현한다.
- **A1 = 상주 `flat` AM (W2: 읽기 多·쓰기 간헐·안정 코퍼스).** `CREATE INDEX … USING flat (… vector_l2_ops) WITH (precision='float16')`. *진짜 평면 벡터 저장소(.vectors)를 지으므로* `flat` 명명이 정직(FAISS IndexFlat식; `bruteforce` 형용모순 회피). 빌드 1회 분할상환·VRAM warm. 신선도는 기존 cagra delta/tombstone 재사용(INSERT→`.delta`, 검색 시 CPU-exact 머지).
- **B = transient 무인덱스 (W1: 쓰기 폭주·항상최신·ad-hoc 필터).** `SET cuvs.gpu_bruteforce=on`(기본 off→Tier-2 캘리브레이션 후 auto). 인덱스 없이 플래너가 vector ORDER BY를 transient GPU-BF CustomScan(`CuvsTransientBF`)으로 라우팅. **구현·검증 완료**(round-2 FATAL = Sort 수용(pathkey 미주장) + 실행시 파라미터 바인딩으로 회피).
- **멘탈 모델**: "flat 인덱스 생성 여부 = 유일한 W2/W1 스위치." 사용자는 A1/B를 몰라도 됨.

**라우팅 매트릭스** (플래너 cost 자동, 사용자 개입 0): exact+읽기→**A1** / exact+쓰기→**B** / 근사+대규모 N→**cagra·ivfpq**. A1은 exact지만 O(N) 전수 스캔 → 근사 허용+대규모면 cagra가 *읽기 속도*로 이김. read/write 트레이드오프: **A1은 쓰기에 지불·읽기를 산다**(인덱스 中 최경량: O(N) 복사, 그래프/PQ 없음), **B는 읽기에 지불·쓰기를 산다**(쓰기 비용 0).

**원칙(불가침)**: cagra 경로 **무변경**(회귀 안전). flat의 신규 경로는 cagra `gettuple`/`cost`/`build`를 **복제(duplicate)하지 리팩터하지 않는다** — cagra 것은 `cuvs.search_mode` GUC 종속이라 verbatim 재사용 시 flat에서 NULL handle deref. 회귀 펜스(`brute_force, delta_recall, pending_delta, stream_bf_recall, cagra_streaming, auto_compact`) 변경 전/후 녹색.

**복제쌍 인벤토리** (grep 앵커 `DUP-SIBLING(<key>)`; 각 key는 코드에서 정확히 2매치 = 원본 1 + 복제본 1. 완전성 대조: `grep -rhoE 'DUP-SIBLING\([a-z-]+\)' src/ | sort | uniq -c`):

| key          | 원본 (cagra)                 | 복제본 (flat)                | 갈리는 지점              |
|--------------|------------------------------|------------------------------|--------------------------|
| `build`      | `cuvs_ipc_build`             | `cuvs_ipc_build_flat`        | op code (`BUILD_FLAT`)   |
| `cost`       | `cuvsamcostestimate`         | `flat_amcostestimate`        | exact BF N-cost 강제     |
| `build-heap` | `cuvs_build_cagra_from_heap` | `cuvs_build_flat_from_heap`  | 그래프 빌드 없음         |
| `ambuild`    | `cuvs_ambuild`               | `flat_ambuild`               | vectors-only 저장        |
| `gettuple`   | `cuvs_gettuple`              | `flat_gettuple`              | `search_mode=1` 강제     |

이 표(what)는 위 원칙(why)의 부속 원장이다. 새 복제쌍 추가/삭제 시: 양쪽 함수에 `DUP-SIBLING(<newkey>)` 태그를 달고 이 표를 갱신한다. **한계**: grep 앵커는 쌍의 *등록 완전성*(짝 누락·표↔코드 목록 불일치)만 감사한다 — 두 복제본의 *내용 동기화*는 회귀 펜스(`brute_force`, `flat_smoke` 등)가 지킨다.

**A1 구현 (검증 완료)**:
- **`pg_cuvs.c`**: `flatamhandler`(cagra 스캔/insert/delete 콜백 재사용) + 전용 `flat_gettuple`(`search_mode=1` 강제, GUC 무관) + `flat_amcostestimate`(exact N-cost 분기 강제, 8 게이트 전부 유지) + `cuvs_build_flat_from_heap`/`flat_ambuild`(vectors-only) + `cuvs_flat_amoptions`(`index_dir`+`precision`, layout-compatible로 `cuvs_resolve_index_dir_rel` 재사용) + DROP 훅(`cuvs_object_access`)에 flat oid 매칭.
- **`cuvs_ipc.{h,c}`**: `CUVS_OP_BUILD_FLAT`(21) + `cuvs_ipc_build_flat`(`cuvs_ipc_build` 복제, op만 상이).
- **`pg_cuvs_server.c`**: `IndexEntry.is_flat`(NULL handle + unsharded = 신규 상태); `handle_build_flat`(`.tids`+`.vectors`만 persist, **`finish_build_commit` 미사용**=`.cagra` serialize 회피, 독자 tmp+rename+commit); `load_index` flat 분기(`.cagra`/`.ivfpq` 부재 + `.vectors` 존재 → handle=NULL·is_flat=1·graph VRAM 미예약); `startup_load_indexes` `.vectors` 발견 패스(재시작 복원); 검색 가드.
- **비용 재보정**: 신규 `CUVS_FLAT_STARTUP_COST=50.0`(공유 `CUVS_STARTUP_COST=1000` **미변경** — "cagra 무변경" 원칙 준수). 핸드오프는 공유 상수 하향을 제안했으나 flat이 독자 cost 함수를 가지므로 전용 상수가 blast radius 0이며 동일 목표 달성(작은 N에서 flat 선택).
- **`pg_cuvs.control`** `default_version` 0.3.0→**0.4.0**(Task 1 누락분 — 안 하면 `CREATE EXTENSION`이 flat 없는 0.3.0 설치).

**적대검증이 잡은 라이프사이클 FATAL (전부 수정·검증)**:
1. `handle_search_batch`(`use_bf = … \|\| e->is_flat`) — 없으면 flat batch 검색이 `cuvs_cagra_search_batch(NULL handle)`로 **데몬 전체 크래시**.
2. `handle_search` — BF 게이트에 `e->is_flat` 추가 + cagra dispatch 앞 NULL-handle 구조적 가드.
3. `load_index`/`startup_load_indexes` flat 분기 — 없으면 재시작 후 flat **unsearchable**.
4. **`evict_lru` flat 분기 (세션 중 발견)** — flat 엔트리가 cagra `else`로 떨어지면 `save_index`(handle==NULL → -1 refuse) 호출로 **축출 불가**가 되어 VRAM을 영구 점유. → ivfpq처럼 save 없이 free.
5. **`handle_drop`에 `free_main_bf_cache` 추가 (세션 중 발견)** — flat의 *유일* GPU 할당(resident BF)이 DROP 시 누수. (cagra의 2차 BF 캐시 누수도 동시 해소; pre-existing IVF-PQ handle 누수는 범위 밖으로 명시.)
- freshness/recall(delta merge)·필터/WHERE 경로 NULL-safe는 검증 SOUND(수정 불필요).

**기각 대안** (적대적 단련 기록): **A2(유령 인덱스: AM+no-op build+transient amgettuple)** — HOT 비활성(저장 0인데 대가)+상속 cost가 `CUVS_FB_NO_ARTIFACT`로 비활성+transient verb 부재+매쿼리 재마샬, AM 이점은 A1이 동일하게 가짐 → 순비용. **A1 > B > A2.** / **테이블-키 1회-빌드 상주 코퍼스** — INSERT/UPDATE 무에러 누락(round-1 FATAL). / **B pathkey-claim CustomScan** — silent mis-ordering(round-2 FATAL). / **B plan-time Const만** — `<-> $1` 우회→근사 강등(round-2 FATAL). / **gpucache 복제** — PG-Strom master에서 죽은 코드.

**ADR 관계**: **ADR-071 흡수/supersede**(071의 vectors-only AM = 본 A1, `bruteforce`→`flat` rename + B/라우팅 추가). **ADR-039**(search_mode GUC BF): A1/B로 대체되는 deprecation 궤적(`search_mode='brute_force'`는 deprecated 표기). **ADR-049**(AM-per-algo): A1이 동일 하우스 스타일. **ADR-061**(filtered wedge): B가 그 plumbing 실현.

**검증 증거 (Tier-2, A100 `pg-cuvs-dev`/PG16, 2026-06-14)**: `make installcheck` **31/31 GREEN**(flat_smoke + 회귀 펜스 6 전부) + isolation **3/3 GREEN**. flat_smoke 5 assertion 전부 통과: recall@10=1.0 vs seqscan **with `search_mode`=DEFAULT('cagra')**(GUC 무관 증명), `Index Scan using flat_l2` + Sort 노드 없음, INSERT(`id=1001`) delta 머지 가시, `<-> $1` 파라미터 exact, DROP 무크래시. **재시작 내구성** 별도 검증: flat 빌드→데몬 재시작→동일 exact 결과(`5,6,31,4,30` = seqscan GT, `.vectors`에서 재로드). **업그레이드 경로** 0.3.0→0.4.0 `ALTER EXTENSION UPDATE` 동작.

---

**B 구현 (검증 완료, 2026-06-14)** — transient 무인덱스 GPU exact BF CustomScan:
- **`pg_cuvs.c`**: `set_rel_pathlist_hook`을 `cuvs_dwedge_add_path`(ADR-063, **동작 보존**) + `cuvs_transient_bf_add_path`(B)로 분리 — D-wedge의 "CAGRA 인덱스 필요 + WHERE 필요" early-return이 B(무인덱스·WHERE 선택적)를 막던 모순 해소. B는 **무인덱스 단일테이블 top-k에서만 발화**(FATAL-k 가드: 단일 base rel·조인/OFFSET/GROUP·DISTINCT·WINDOW·HAVING 없음·Const LIMIT 1..100000·단일 거리 ORDER BY 키 — LIMIT k가 rel을 증명적으로 bound하는 유일 shape). **pathkey 미주장(Sort 수용)**. 쿼리벡터 Expr은 `custom_exprs`에 저장→실행시 `ExecInitExpr`/`ExecEvalExpr` 바인딩(`$1` 근사 cagra 강등 회피). CustomScan은 `estate->es_snapshot`으로 힙 스캔(filter-first·NULL 벡터 skip)→leak-safe huge 코퍼스 컨텍스트(host 하드캡)→transient verb→top-k TID 페치. `parallel_safe=false`. metric은 `pg_amop`(amoppurpose='o') 스캔으로 거리연산자→opfamily→이름 매핑(`<->`는 btree 정렬연산자가 아니라 `get_ordering_op_properties` 부적합 — 구현 중 발견·수정). 신규 GUC `cuvs.gpu_bruteforce`(off/auto/on, 기본 off; auto는 v1에서 off로 동작) + `cuvs.gpu_bruteforce_max_mb`(host 코퍼스 하드캡, 기본 2GiB).
- **`cuvs_ipc.{h,c}`**: `CUVS_OP_SEARCH_BF_TRANSIENT`(22) + `cuvs_ipc_search_bf_transient` — 코퍼스 `[vecs][tids]`를 memfd(SCM_RIGHTS)/shm로 핸드오프(빌드 핸드오프 `CuvsBuildCorpus` 재사용), 쿼리는 별도 shm, 응답=header+`CuvsResult[]`. 비-OK는 fatal(B는 CPU fallback 없음); 데몬 에러메시지 반환. 코퍼스는 응답 후 close(shm 티어 데몬이 이름으로 open하는 레이스 회피).
- **`pg_cuvs_server.c`**: `handle_search_bf_transient` — 코퍼스+쿼리 mmap, **비축출(non-evicting) VRAM admission**(`g_index_mutex` 하 `total_vram_used()+needed > budget` OR `needed > free` → `OOM_FALLBACK`; **resident flat/cagra 인덱스 절대 축출 안 함** — `ensure_vram`/`evict_lru` 미사용), `cuvs_brute_force_search`, row→tid 매핑, **IndexEntry 무접촉**(find_index/load_index/record_search_stat 미호출).

**B 적대검증이 코드 전에 잡은 FATAL** (architect+critic 2-reviewer): (1) **FATAL-k** — `root->parse->limitCount`는 조인 inner-side/OFFSET/agg에서 해당 rel을 bound하지 않음(silent under-return) → 단일테이블 shape로 제한. (2) **FATAL-Expr** — 쿼리 Expr을 `custom_private`에 두면 setrefs/copyObject/parallel에서 깨짐 → `custom_exprs`로. (3) **C1 비축출** — `ensure_vram`(evict_lru) 재사용 시 one-shot 코퍼스가 resident 인덱스 축출(회귀) → 전용 비축출 체크. (4) **C2 훅 분리** — D-wedge early-return이 B 차단. (5) `parallel_safe=false`·`es_snapshot` 일관성(D-wedge의 이중 `GetTransactionSnapshot()` skew 회피)·호스트 OOM 하드캡·NULL 벡터 skip·결과버퍼 k-사이징.

**B 검증 증거 (Tier-2, A100/PG16, 2026-06-14)**: `make installcheck` **32/32 GREEN**(transient_bf + 회귀 펜스 7) + isolation **3/3 GREEN**. transient_bf 5 assertion: `gpu_bruteforce=off`→`Seq Scan`(플랜 무변경), `on`→`Custom Scan (CuvsTransientBF)` under Sort + recall@10=1.0 vs seqscan, `<-> $1` prepared→CuvsTransientBF·exact(근사 강등 없음), WHERE 필터 exact(filter-first), 1-byte budget→`ERROR ... (status 2) ... fail-closed`·데몬 생존.

**B 라우팅 캘리브레이션 (ADR-069 루프, 측정 완료 2026-06-14, A100/PG16)**: unfiltered 단일쿼리 top-k에서 B vs **병렬 CPU seqscan** 교차점을 Stage A 실측(`work_mem=4GB`, TIMING OFF, warm median/5; dim 384·768 × N 1k..300k). **결과: 교차점 없음** — B가 전 구간 2–8× 느림(seq/B 최대 0.51 @768/100k, 1.0 미달). 원인: 쿼리당 O(N·dim) 코퍼스 재마샬(detoast→memfd→H2D)+IPC가 지배; GPU 커널은 빠르나 데이터 이동세가 단일쿼리 이득을 상쇄(dim↑일수록 격차 축소, 미교차). **결정(regret-averse)**: `auto`를 plan-time B 경로 추가로 승격하지 **않음** — 전 셀에서 2–8× 느린 엔진 라우팅(regret>0)이 됨. `auto`는 off-behavior 유지(스텁 아님, 실측 검증). B의 진짜 가치(always-fresh W1·filtered wedge·동시성 CPU-offload)는 plan-time cost가 못 보는 **런타임 속성**(ADR-069 "plan-time 정보 부족" 클래스) → 명시적 `on`으로 도달, live `auto`는 런타임 적응 라우터/filtered 교차점 측정의 후속. **코드 변경**: F5 `on`-force 수정만(`on`→startup=0,total=1.0; 종전 N-증가 cost는 작은 N에서 seqscan에 밀려 force 실패). cost 상수 신설 없음(B가 이기는 셀이 없어 미사용).

**후속(carry-forward)**: filtered-path 교차점 측정(B의 filter-first가 CPU exact-filtered 대비 우위 구간) + 런타임 적응 라우팅(동시성/offload 신호) = live `auto`의 전제 / release-prep(모든 flat/B 작업 뒤: BENCHMARK·doc-coherence·ops-playbook·GitHub Pages·org 이전).

관련: ADR-071(흡수), ADR-039(BF GUC deprecation), ADR-049(AM-per-algo), ADR-061(filtered wedge), ADR-064(streaming BF), ADR-047(delta/tombstone freshness), 플랜 SSOT `snappy-strolling-brook.md`.

---

## ADR-074 (잠정, 번호 머지 시 확정) — GPU exact BF 실측 특성화 + 두-체제 포지셔닝 수정: A1=GPU 값, B(transient)=잉여, 쓰기-heavy=pgvector-무인덱스

**날짜**: 2026-06-14
**상태**: ACCEPTED (측정 기반). ADR-073의 **W1/W2 가치 전제를 실측으로 수정**한다. **B(transient)는 experimental로 강등** — 하드웨어-의존(PCIe-attached GPU에선 잉여, 통합메모리에선 1급; 아래 "B 거취" 참조), 신규 투자 중단·코드 보존. ADR-073의 A1·MVCC·라우팅 결정은 유효.

**문제**: ADR-073은 두 체제(A1 상주 + B transient)를 설계하며 "B가 W1(쓰기-heavy)에서 GPU 속도 이득을 준다"를 가정했으나, **빌드 전에 그 가치 가설을 측정하지 않았다**(적대검증은 정확성/FATAL에만 집중). 라우팅 캘리브레이션 중 실측으로 가설을 검증.

**측정 (A100/PG16, 100k×768, top-10; 분해는 단일스레드)**:
- **A1 상주 read = 1.09ms** (CPU seqscan 559ms 대비 ~500x). W2 검증.
- **분해**: 힙 스캔만 10ms / detoast(계산 X, `vector_dims`) 544ms / detoast+L2거리 540ms → **거리계산 ≈ 0ms.** L2는 ~0.75 flop/byte로 **memory-bound**(CPU·GPU 공통). 비용은 전부 **데이터 이동**이고, **TOAST detoast ~535ms가 지배**(CPU·transient-B 공통 바닥).
- **transient B read = 1103ms** = 백엔드 1014(detoast ~570 + **회피가능 복사 ~434**: per-row 코퍼스 memcpy + `repalloc_huge` 성장 + 코퍼스→memfd 이중복사) + 데몬 89(**pageable H2D ~3.5GB/s** = PCIe peak의 ~1/7, mmap'd memfd가 미-pin + RMM-pool 부재 per-query cudaMalloc). 즉 **B ≈ CPU(읽기 GPU 이득 0)**; 최적화해도 detoast가 양쪽을 지배 + GPU는 H2D를 더 내므로 **잘해야 무승부**(선형 비용 → 비율 N-무관, 큰 N도 미교차).
- **A1 write = 1.77ms/row vs no-index 0.13ms = ~13x** (행당 데몬 IPC `cuvs_ipc_extend` + delta append; cagra 3Q extend 경로 상속). 동반: HOT 비활성(벡터 컬럼 UPDATE)·compaction 재빌드(전체 N 재detoast+H2D)·delta cap 초과→CPU 리라우트·VRAM 천장. (초기 "1.1x"는 빈 테이블 빌드로 aminsert가 단락된 오측정이었음 — 비-empty 빌드로 정정.)
- **detoast vs 연산 분해 (TOAST vs STORAGE PLAIN, 100k×768)**: TOASTed = 스캔 11ms / +detoast 537ms / +L2 539ms → **detoast ≈ 526ms가 벽**, 거리계산은 묻혀 +2ms. PLAIN(인라인, TOAST 없음) = heap 읽기 ~126ms / +L2 147ms → **거리계산 ≈ +20ms**. 즉 "연산이 공짜"는 부정확 — L2 곱셈-덧셈(~2.3억 FLOP)은 **실재 ~20ms**지만 **memory-bound**(0.75 flop/byte; 데이터 읽기 ~126ms가 연산을 가림). **STORAGE PLAIN이 CPU kNN을 539→147ms(3.7x)로 단축**(dim≤~768 인라인; heap 부풀음 트레이드오프). 그러나 transient GPU는 PLAIN으로도 CPU와 **무승부**(heap 읽기 ~130ms + H2D ~12ms ≈ CPU 147ms — 둘 다 매쿼리 데이터 읽기에 묶임). A1 상주(1ms)는 PLAIN-CPU 대비도 ~147x: HBM(2TB/s)에서 연산하기 때문 → **GPU kNN 승리는 상주뿐, 컬럼나/PLAIN은 CPU·transient 절대시간만 낮춤**.

**결정 (포지셔닝 수정)**:
- **읽기 多 → A1 (GPU 상주)**: 1ms. 데이터 이동을 빌드 1회로 분할상환 → GPU가 이기는 **유일한 길**. ✓
- **쓰기 多 → pgvector 무인덱스 (CPU)**: 쓰기 0비용, 읽기 detoast-bound. A1의 13x 쓰기 비용이 실재하므로(ADR-073 "쓰기에 지불" 직관 확인) 쓰기-heavy엔 A1 부적합.
- **B (transient GPU) = PCIe에선 잉여, 그러나 하드웨어-의존**: PCIe-attached GPU에선 A1(읽기)과 pgvector-무인덱스(쓰기) 사이의 잉여(읽기 GPU 이득 0 = memory-bound + 매쿼리 H2D, 쓰기 0 = pgvector 동급). 거취는 아래 "B 거취" 참조.

**B 거취 (결정)**: **삭제 ❌ → experimental 강등 ✅** (코드 보존·`auto` off·`on` 전용).
- **이유 = 하드웨어-의존**: B가 지는 유일한 이유는 **PCIe 병목(H2D ~25GB/s)**. 통합메모리 하드웨어 — **NVIDIA Grace Hopper GH200**(NVLink-C2C ~900GB/s 캐시 일관, PCIe의 ~36배) / **AMD MI300A APU**(통합 HBM) — 에선 매쿼리 데이터이동 페널티가 붕괴(우리 데몬 89ms→~0.3-0.7ms 추정)해 transient B가 **빌드 없이 GPU 속도로 CPU를 실제로 이김**. 즉 ADR-073의 W1(쓰기-heavy) niche는 통합메모리에서 실재화 — 설계가 틀린 게 아니라 **PCIe 기준 시기상조**.
- **재평가 트리거**: GH200/MI300A 등 통합메모리·고대역 일관 인터커넥트 하드웨어 확보 시. (현 A100 GCP VM은 PCIe — B off가 정답.)
- **자동 스위치 = 하드웨어-포터블 cost**(carry-forward): 배포의 CPU↔GPU 유효 대역폭을 측정해 HBM급이면 B 켜고 PCIe급이면 끔 → B를 "맞는 하드웨어에서만" 자동 활성화. 이게 `auto`를 부활시키는 올바른 메커니즘.
- 읽기-heavy는 통합메모리에서도 **A1 > B**(상주가 매쿼리 이동 0); B의 집은 어디까지나 W1.
- **근본 원인**: GPU 속도 = 데이터 이동 분할상환 = 상주(빌드). "no-build인데 GPU 빠름"은 형용모순. PG-Strom이 빠른 건 컬럼나/Arrow로 row-by-row TOAST를 회피하기 때문.

**MVCC 안전성 (A1)**: gettuple은 **TID만 반환 + `scan->xs_recheck=true`**(pg_cuvs.c:3489) → executor가 쿼리 스냅샷으로 힙 visibility recheck(`index_getnext_slot`→`table_index_fetch_tuple`). GPU 코퍼스/delta/tombstone은 **후보 생성기**일 뿐 — 미커밋 INSERT 누출·DELETE 가시성·snapshot 경계 전부 recheck에서 차단 → **visibility 위반 없음**. tombstone은 ambulkdelete=**VACUUM**(전역 xmin horizon 아래=모두에게 dead)만 찍어 안전. recall(가시 행 누락)은 stale/drift 게이트(max_delta_rows·max_stale_fraction·delete-drift)가 CPU-exact 리라우트로 보호. **검증 틈 — 닫힘(2026-06-14)**: isolation 3 스펙이 `USING cagra`만이었으나, flat 변종 3종(`flat_tombstone_snapshot`/`flat_delta_interleaving`/`flat_reindex_concurrent_delete`)을 추가해 A100에서 직접 검증 — **installcheck-isolation 6/6 GREEN**, flat이 cagra와 동일하게 MVCC-correct(오래된 RR 스냅샷은 삭제행 유지·새 스냅샷은 필터, 미커밋 insert 불가시→커밋 후 가시, REINDEX 후 ghost 없음). **부수 발견**: `pg_cuvs_compact`는 cagra 전용(`handle_compact`가 `e->handle` 요구, flat은 NULL) — flat은 in-place compact 없이 **REINDEX로 재빌드 compaction**(flat 변종 스펙은 compact 단계 생략).

**완화 레버(미측정)**: `ALTER TABLE … SET STORAGE PLAIN`(dim≤~768은 8KB 페이지 인라인) → TOAST 회피로 detoast 바닥 제거 가능 → CPU/transient 절대시간 급감. A1 상주가 정공법.

**기각/수정**: ADR-073의 "B = W1 GPU 가치" 전제 기각(실측 잉여). A1·플래너 라우팅·MVCC 설계는 유지. B 코드는 보존하되 `auto` off, `on` 전용(ADR-073 캘리브레이션 결정과 일관).

**후속(carry-forward)**: ~~flat isolation 스펙 3종 추가~~(완료 2026-06-14, 6/6 GREEN) / ~~B 최종 거취 결정~~(결정됨: **experimental 강등**, 하드웨어-의존, 통합메모리 재평가) / (선택) STORAGE PLAIN 실측(detoast 벽 제거로 CPU kNN 3.7x; 단 GPU 승리는 여전히 상주) / (B 유지 시) daemon pinned-H2D + RMM-pool + 백엔드 마샬링 복사 제거 / filtered 교차점 + 런타임 적응 라우팅 + **하드웨어-포터블 cost**(VM 스펙 고정 금지, 배포 장비별 계수) = live `auto`의 전제 / (참고) `pg_cuvs_compact` flat 미지원 — 깨끗한 no-op vs REINDEX 안내 문서화.

**교훈**: 정확성(FATAL)은 빌드 전 적대검증했으나 **"빠른가"라는 가치 가설은 빌드 후에야 측정**했다. 작은 spike(재스캔+GPU vs CPU)를 빌드 전에 했으면 B의 잉여성을 일찍 잡았다. → 성능 가치 가설도 빌드 전 측정을 절차로.

관련: ADR-073(수정 대상), ADR-069(cost-correction loop), ADR-047(delta/tombstone MVCC), ADR-061(filtered wedge), ADR-044(프로파일링).

---

## ADR-075 (잠정, 번호 머지 시 확정) — 벡터 라우팅 코스트 모델: 데이터-이동 물리 분해 + 하드웨어-포터블 계수

**날짜**: 2026-06-14
**상태**: ACCEPTED (설계). 구현은 **게으르게** — v1은 보수적 DEFAULT 상수, v2(물리 probe)는 트리거 시(B 통합메모리 auto / 실측 오보정). ADR-074 특성화 + ADR-069 cost-loop 위에 세움.

**문제**: 현 코스트는 행 수 휴리스틱(`CUVS_STARTUP_COST=1000`·`FLAT_STARTUP=50`·seqscan `~0.189·N`)인데, ADR-074 측정이 보여준 실제 동인은 전부 **데이터 이동**(detoast·H2D·상주·memory-bound 연산)이다. 두 결함: (1) **detoast-blind** — PG 네이티브 seqscan cost에 detoast 항이 없어 cagra/flat-vs-seqscan 교차점이 dim/저장에 따라 틀림(768-dim TOAST면 seqscan을 cagra 위로 오선택, ~16x 손해 가능). (2) **장비 종속** — 상수가 특정 머신(A100/PCIe)에 굳어 다른 배포(통합메모리 등)에서 오라우팅.

**결정**:

### 1. 코스트 = 데이터-이동 물리 분해 (행 수 아님)
```
cost = scan(N) + detoast(m, storage) + move(m, link) + compute(m, engine) + topk(m,k) + fetch(k)
```
`m` = WHERE 선택도 적용 후 행. detoast(저장 의존)·move(하드웨어 의존)가 현 상수에 숨은 핵심 항. 엔진별 인스턴스:
- **A1 상주**: scan0+detoast0+move0+compute(N·dim/`hbm_bw`) → ~1ms (읽기 압승).
- **CPU seqscan**: scan(N)+detoast(m,storage)+compute(m·dim/`cpu_mem_bw`)+sort. TOAST면 detoast 지배.
- **B transient**: scan(N)+detoast(m)+move(m·dim/`link_bw`)+compute(HBM). `link_bw`가 PCIe면 짐·NVLink면 이김.
- **cagra/ivfpq**: 근사 = sublinear + `ipc_rtt` + k-bound, recall<1.

### 2. 파라미터 3계층
- **하드웨어(측정·포터블)**: `link_bw`(CPU↔GPU), `hbm_bw`, `gpu_bf_tput`, `ipc_rtt`, `cpu_mem_bw`/`detoast_rate`.
- **저장(카탈로그)**: `pg_attribute.attstorage`+typmod → 이 dim에서 TOAST 여부 → detoast 항 (plan-time relcache).
- **워크로드(플랜)**: N(`rel->tuples`), m(선택도), dim(typmod), k(LIMIT).

### 3. 하드웨어-포터블 계수 — "교차점이 아니라 물리 상수를 측정"
교차점은 테이블 물리+하드웨어가 섞여 이전 안 됨; **대역폭/지연 상수는 순수 장비 속성이라 모든 테이블/쿼리에 이전**된다.
- **데몬이 startup에 1회 측정**(CUDA warm, ~ms): `link_bw`(cudaMemcpy pinned/pageable 타이밍 → PCIe vs NVLink 자동 구분), `hbm_bw`(d2d/props), `gpu_bf_tput`(합성 상주 코퍼스 BF 1회), `ipc_rtt`(no-op IPC+tiny search). CPU측 `detoast_rate`는 확장이 1회 측정.
- **저장**: 데몬이 `index_dir/hw_profile`에 **고정포맷+magic+version+CRC**로 기록(`.tids` 패턴). **env tag**(`gpu_name`+`system_identifier`) 포함.
- **플래너 read**: cost 함수가 plan당 싸게 fread(기존 `.stale`/`.tids` 헤더 게이트와 동일, CUDA/IPC 금지 준수). 캐시 함정 회피(plan당 재읽기, ~100B).
- **폴백**: 없거나 invalid(CRC/version/정체성 불일치) → **보수적 DEFAULT 상수** → cost 모델 어디서나 동작. probe는 정밀화일 뿐.
- **장비 변경 감지**: profile.env_tag vs 데몬-정체성 sidecar 비교(클론/rsync는 mtime 보존하므로 **mtime 의존 금지** — 정체성 태그가 방어). 불일치 → DEFAULT + 다음 데몬 startup 재측정.
- **magic 상수 대체**: `STARTUP=1000`→`ipc_rtt`, `FLAT_STARTUP=50`→유도, seqscan `0.189·N`→`m·dim/detoast_rate` 등. 공식엔 baked 숫자 0; 모든 장비 숫자는 probe(있으면)/default(없으면).

### 4. 플래너 아키텍처
- **인덱스 AM(A1/cagra/ivfpq) → `amcostestimate`** (blessed·안정, 유지). 각 인덱스가 후보 path; PG가 seqscan 후보도 항상 생성 → `add_path`가 싼 쪽.
- **무인덱스 B + seqscan 보정 → `set_rel_pathlist` 훅**: 여기서 **detoast-aware base-rel 비용**을 물리 항으로 계산해 cagra/flat 후보와 같은 단위로 비교 → "cagra 있어도 seqscan/B가 진짜 싸면 그쪽" 이 정확히 됨(결함 1 해소).
- **recall은 cost로 거래 안 함 — exact-우선 단방향 규칙**: exact(A1/B/seqscan) vs approx(cagra)는 결과 품질이 달라 비용 직접 비교 불가. 규칙: *exact가 더 싸거나 같으면 exact로(싸고 정확 → 무조건 이득); exact가 더 비싸면 cagra 유지(사용자가 DDL로 속도-위해-recall 선택).* 절대 "더 정확하니 느려도 exact"로 자동 강등 안 함. "flat 생성 여부 = W2 스위치" 멘탈모델 유지.
- **B-vs-인덱스 경쟁**: 현재 `cuvs_rel_has_vector_index` 가드로 인덱스 있으면 B skip. 통합메모리에서 B가 cagra/seqscan을 이길 수 있을 때 가드 완화(후속) — `link_bw`가 자동 판정.

**기각**: (architect 검토) 합성 wall-clock **교차점 fit** — 테이블 물리를 굽고 default를 재유도하는 over-build, 이전 안 됨. → 대역폭/지연 **물리 상수만** 측정. / 코스트 함수 내 CUDA/IPC(plan당 100ms 컨텍스트 init) — sidecar read로 회피.

**빌드 전략**: v1 = 물리 공식 + 보수적 DEFAULT(장비-독립, probe 없음, 오늘 충분). v2 = 데몬 probe + CRC sidecar + 플래너 read(트리거 시). default 덕에 v1→v2는 리라이트 아닌 계수 채우기. **규율**: 다음에 cost를 만지면 STARTUP 상수를 더 쌓지 말고 물리 분해 골격으로 리팩터.

**검증(v2 시)**: probe가 PCIe/NVLink를 옳게 구분(`link_bw`), DEFAULT 폴백 시 현 동작과 동일, env-tag 불일치 시 DEFAULT로 안전 강등, detoast-aware 교차점이 dim/저장별로 옳게 이동(EXPLAIN 스윕 + Tier-2 실측 cross-check, ADR-069 물리/판단 분리).

관련: ADR-074(특성화·전제), ADR-069(cost-correction loop·물리/판단 분리), ADR-073(A1/B/flat AM), ADR-070(시스템 정체성 스탬프 패턴), ADR-044(프로파일링).

### Phase 2 구현 (2026-06-15, IMPLEMENTED — `feat/hw-profile`)

설계(위)를 단계적으로 구현·VM 검증. **핵심 단순화 결정**: PG 코어가 경쟁 CPU seqscan+Sort를 짜고 거리 연산자를 **flat(dim-blind) per-call**로 매긴다. 코어 seqscan 비용은 못 바꾸므로(우리 path 비용만 설정 가능), GPU 비용을 **코어와 같은 PG cost-unit 기준**으로 환산해야 한다. 그 환산 앵커:
```
κ = cpu_operator_cost · cpu_dist_tput / dim     (PG cost-units per microsecond)
```
κ는 GPU 마이크로초를 코어 기준으로 옮긴다. κ ∝ 1/dim 은 옳다 — 코어가 고차원 CPU 작업을 저평가하므로 dim이 클수록 GPU가 더 일찍 이겨야 한다.

**물리 공식(측정 시)**, `bytes(N)=N·dim·4`:
- **cagra**(graph): `startup = κ·(ipc_rtt + gpu_cagra_lat_us)`, `total = startup·(1 + cuvs_k/100)`. N-독립 — 레거시 tiny-N 항 제거(N→0에서 ~공짜 CPU 스캔이 자동 승). brute_force search_mode 분기는 레거시 유지(그건 N-스케일).
- **flat**(상주): `startup = κ·ipc_rtt`, `total = startup + κ·bytes(N)/hbm_bw`(HBM 스트림). 레거시(50+1e-5·N)보다 단조 저렴 → 라벨 안 바뀜.
- **transient B**: 공식 설계만, **구현 보류**(`auto`/Phase 3 소관; `on`은 강제 1.0 유지).

**무회귀 게이팅**: 각 actor가 `enable_cuvs_phys_cost`(GUC `cuvs.enable_phys_cost`, 기본 on) ∧ `cuvs_hw_profile_load` 성공 ∧ `(probe_status & 필요비트)==필요비트`일 때만 물리; 아니면 **레거시 상수 그대로**. cagra 필요비트=IPC_RTT|CAGRA_LAT|CPU_DIST, flat=IPC_RTT|HBM_BW|CPU_DIST. Tier-1 shim은 GPU 계수를 미프로브(호스트측 ipc_rtt/cpu_dist 비트만 셋, GPU 비트 미충족) → 필요비트 불충족 → 레거시 → **바이트 동일**. dim은 plan-time syscache typmod(`get_atttypetypmodcoll`, `table_open` 없음).

**probe 확장(CuvsHwProfile v1→v2, 136→152B, 버전 조건부 read)**: 신규 `cpu_dist_tput`(CPU L2 마이크로벤치, 타당범위 클램프 else 비트 drop), `gpu_cagra_lat_us`(소형 합성 CAGRA 빌드+warm 단일쿼리 실측 — `gpu_bf_tput`는 N-스케일이라 cagra에 부적합). `ipc_rtt`는 기존 DEFAULT 자리표시자였던 것을 **AF_UNIX socketpair 왕복 실측으로 승격**(게이팅 전제). A100 실측: ipc_rtt≈3.4µs, cpu_dist≈700 (vec·dim)/µs, cagra_lat≈590µs, probe_status=0x3f.

**검증(A100, fence `test/sql/routing_golden{,_measured}.sql`)**:
- 라우팅 fence를 Tier-portable(토글 강제 케이스) + Tier-2 measured(코스트 결정 케이스)로 분리.
- **판별 플립**: dim=8에서 N=10000이면 **레거시 상수는 seqscan**(startup 1000)을, **물리 모델은 cagra**를 고른다(이 장비의 실제 per-query 지연이 10k행 CPU 스캔을 이미 이김). 이것이 baked 상수가 배포별로 틀렸던 교차점.
- **anti-flip**: N=2000은 물리·레거시 둘 다 seqscan(GPU를 부당하게 강제하지 않음).
- **레거시 복귀(안전 증명, 3경로 동일)**: `cuvs.enable_phys_cost=off` / 사이드카 부재 / Tier-1(GPU 비트 미충족) → 모두 레거시 = N=10000에서 seqscan으로 복귀. installcheck 35/35 + isolation 6/6 GREEN, un-probed 바이트 동일.

**남은 것**: transient B 물리 공식 활성화 + `auto`(Phase 3, GH200/MI300A급 통합메모리 필요); cpu_dist 클램프 밴드 재조정; bf_tput probe가 end-to-end(업로드 포함)라 transient용으론 후속 정밀화 필요.

### 통합메모리 가설 외부 근거 (2026-07-13, ADR-079)
SVFusion(VLDB'26, PCIe A100)이 CAGRA/GGNN가 **UVM(demand paging)에서 크게 저하**함을 보이며 "이득은 명시적 배치이지 HW 코히런스가 아니다"라고 결론. 함의: (1) transient B의 PCIe 열위(ADR-074 2-8×)를 독립 재확인 — insert의 45.4%가 H2D 전송. (2) **UVM ≠ NVLink-C2C**: SVFusion의 UVM 저하는 demand-paging 산물이지 GH200/MI300A의 코히런트 통합메모리(~900GB/s)를 반증하지 않음 → 우리 Ph3 가설(`link_bw` 자동 판정)은 **여전히 유효·미검증**. 단 경고로 흡수: 통합메모리에서도 **명시적 배치가 naive paging을 이길 수 있음** → Ph3 활성화 시 `auto`는 순수 대역폭 게이트만이 아니라 배치/캐싱(예: SVFusion의 in-degree 기반 λ 예측)도 고려. 스펙: ADR-079.

---

## ADR-076 — Native RaBitQ 양자화기(`rabitq` AM): 저VRAM + 고recall 동시 달성

**날짜**: 2026-06-16
**상태**: PROPOSED — numpy 스파이크 GREEN(cohere 실측). **CUDA 구현은 별도 go 필요**(수 주 규모, 첫 자작 ANN 수치).

**문제/배경**:
- ivfpq(ADR-049)는 압축으로 VRAM을 줄이지만 **recall이 PQ 양자화 오차에 천장**이 있다. cohere-1024 100k 실측(벤치 run #30/#31): 기본 pq_dim=dim/2는 recall@10=0.937(<0.95), iso-recall 0.95에 도달하려면 **pq_dim=1024(=1024 B/vec)까지 재빌드**해야 했다. 즉 "압축으로 VRAM 절감"이라는 본래 이점을 recall을 위해 상당 부분 반납한다.
- vchordrq는 50M×384에서 recall **0.9991**(ADR-025)을 낸다. 그 핵심은 **RaBitQ**(Gao & Long, SIGMOD'24): 1비트 압축 + **무편향 추정 + 이론적 오차 상한**으로, 압축 표현만으로 "버려도 되는 후보"를 판별하고 소수만 정밀 보정(rerank)한다 → 원본 f32 상주 없이 저VRAM·고recall 동시 달성.
- pg_cuvs 포지셔닝(GPU hot tier, **VRAM working-set 천장 밀기** — ADR-049/3P)에 정확히 부합. cuVS는 RaBitQ를 제공하지 않는다(26.04 기준).

**결정**: RaBitQ 양자화기를 **자작**해 새 PG access method `rabitq`로 등록한다(`CREATE INDEX USING rabitq`). IVF coarse(ivfpq에서 재사용) + RaBitQ 코드 + 쿼리타임 rerank. cagra/ivfpq와 독립 경로, 동일 UDS+shm IPC·index_dir 영속화·사이드카 직렬화 인프라 재사용.

**증거(numpy 스파이크 `bench/protocol/spikes/rabitq_spike.py`, 합성 + cohere VM 실측 run #32→#33)**:
- **수학 정확**(데이터 무관): 추정 무편향(표준화 std=**1.000** — 이론 분산식이 경험분포와 일치), 오차 상한 coverage **0.9901**.
- **양자화기 품질**(probe-all, cohere): recall@10 = **0.9995 @ 0.1% rerank** → 랭킹이 거의 완벽.
- **현실 IVF 설정**: n_probes=64(316 lists의 20%)에서 recall@10 = **0.9675 ≥ 0.95**, 그것도 0.5% rerank에서 천장 도달. 각 n_probes의 천장은 IVF miss(양자화기 무관)이며 n_probes를 키우면 상승 — 136 B 코드라 probe 증설이 싸다.
- **저장**: **136 B/vec**(D비트 코드 + 스칼라 2개) = raw f32의 **30×**, **같은 recall에 ivfpq가 필요로 한 1024 B의 ~7.5× 작다**.

**구현 방향**:
- 인코더(GPU): IVF centroid residual → 랜덤 직교 회전(고차원은 Hadamard/FJLT로 O(D²) 회피) → 1비트 부호 코드 + 스칼라(`‖r‖`, `dot_xo=⟨x̄,ō⟩`) 저장.
- 추정기/bound 커널(GPU): bit dot-product(popcount) 기반 무편향 `⟨q̄,ō⟩` 추정 + 분산식 기반 오차 상한 → 거리 하한으로 rerank 후보 가지치기.
- rerank: 후보를 원본/고비트 residual로 정밀 거리 재계산 후 top-k. GUC `cuvs.rabitq_n_probes`, `cuvs.rabitq_rerank`(budget).
- AM: `pg_cuvs_rabitq_handler`, `CUVS_OP_BUILD_RABITQ`/`CUVS_OP_SEARCH_RABITQ`. reloption(`n_lists`, 회전 seed 등).
- 검증 하네스(비협상): 무편향·bound coverage·recall@(n_probes×budget) 그리드를 GT 대조로 게이트(스파이크 기준 재사용).

**대안 기각**:
- **(B) cuVS `refine()`로 ivfpq에 rerank 부착** — recall은 복구하나 refine이 원본 f32를 요구 → VRAM 상주(압축 이점 상쇄) 또는 host→device per-query 전송(detoast/PCIe 지연, ADR-074의 535ms 벽 재등장). RaBitQ가 푸는 트레이드오프를 그대로 떠안음. **측정으로 확정·기각**(cuVS 26.04 python 스파이크 `bench/protocol/spikes/ivfpq_refine_spike.py`, cohere 100k, bench run #35): refine는 **잘 동작** — recall@10 0.9095→**0.9685**(ratio≥2, sub-ms). 단 dataset device-상주(variant A)라 VRAM = f32 전량(~419MB/100k) → 같은 VRAM의 **flat이 exact(recall 1.0)라 variant A를 완전 지배**. 같은 0.968 recall을 RaBitQ는 **136 B/vec(30× 작음)**으로 냄. → variant A는 제품 가치 없음(dominated), 자작 통합 안 함. **가치 있는 B = host/GDS dataset refine**(PQ 코드만 VRAM + 원본은 NVMe→VRAM 직접 DMA)이나 **GDS 장비(NVMe+nvidia-fs+cuFile) 부재로 개발 불가** → ADR-072 cold-tier 트랙으로 이관. 경로는 기록: `refine_ratio`를 `ivfpq_n_probes`와 같은 GUC→IPC→wrapper 체인에 추가.
- **ivfpq pq_dim 상향만** — run #31처럼 0.95 도달하나 1024 B/vec(7.5× 더 큼) + 재빌드 비용. 압축 축에서 RaBitQ에 열위.
- **cuVS 업스트림 대기** — bit/scalar quantization이 로드맵에 있으나 시점·형태 불확실. DiskANN(ADR-026/072)과 달리 본 건의 블로커는 **우리가 통제하는 유한한 수치 작업**이지 불안정한 외부 API가 아니라, 자작이 tractable(아래 리스크 참조).

**트레이드오프/리스크**:
- **첫 자작 ANN 수치**: 지금까지는 cuVS 프리미티브 래핑 + PG 배관이었고, 본 건은 처음으로 알고리즘을 직접 저술. 무편향·bound 상수가 틀리면 **recall이 조용히 손상**(issue #56류 최악 모드) → 검증 하네스가 게이트.
- **업스트림 중복 가능성**: cuVS가 RaBitQ류를 추가하면 자작이 tech debt. → AM 경계를 깨끗이 두어 추후 교체 가능하게.
- **고차원 회전 비용**: dim=1024 회전을 hot path에서 빠른 변환으로 처리해야(FJLT/Hadamard) — 구현 까다로움.
- **효용 근거**: 시스템 통합은 ~40% 기성(IVF·AM·데몬·직렬화 재사용), 위험은 60%(GPU 수치+검증)에 집중. numpy 스파이크로 그 60%의 핵심(수치)을 선소각 완료.

**구현 비용(스파이크 할인 반영)**: numpy 스파이크 S(완료) → CUDA 인코더/추정기/bound M–L → `rabitq` AM 통합 M(flat/ivfpq 템플릿) → 검증 하네스 M.

**관련**: ADR-049(ivfpq·VRAM 절감, 본 건의 recall-천장 동기), ADR-025(50M·vchordrq 0.9991), ADR-026/072(DiskANN no-go — 대조: 블로커가 외부 API였음), ADR-073(AM-per-algo 하우스 스타일), ADR-010(VRAM OOM 정책). 스파이크: `bench/protocol/spikes/rabitq_spike.py`, 벤치 핸드오프 `bench/protocol/HANDOFF.md §5 RaBitQ 트랙`(run #30–#33).

**추가 (2026-08-04) — variant B(GDS rerank)가 옳은 GDS 결합임을 산술로 확인. 단 상태는 불변.**

`docs/reports/2026-08-04-aisaq-gds-viability.md`의 산술은 GDS가 **그래프 순회**(의존적 소량 랜덤
읽기 + 제어 경로 CPU)에는 구조적으로 부적합하고 **rerank gather**(후보 1,000개의 원본 ≈ 3 MB,
독립·배치 가능)에는 적소임을 보인다. 즉 `AiSAQ + GDS`가 틀린 결합이고 **`RaBitQ + GDS`(본 ADR
variant B)가 옳은 결합**이다. GDS가 결정적이 되는 교차점은 전송 단위 ≥128 KB–1 MB, 총 대역폭
≳10 GB/s이며 rerank는 그 위, 그래프 순회는 그 아래에 있다.

**그러나 상태는 변하지 않는다**: variant B는 하드웨어(NVMe + `nvidia-fs` + `cuFile`) 미확보로
착수·검증 모두 불가하고, kill criteria K3(`cuFileDriverGetProperties`로 DMA 경로 증명)/K4
(`gdsio` cuFile vs POSIX)도 실행할 수 없다. 주의: cuFile은 조건 미충족 시 에러가 아니라
**compatibility mode(내부 CPU 바운스)로 조용히 강등**되므로, DMA 경로를 증명하지 않은 측정은
바운스 수치를 GDS 수치로 오인하게 한다.

**본체는 이 블로커와 무관하다**: RaBitQ의 핵심 가치 — 136 B/vec를 VRAM에 상주시켜 천장을 올리는
것 — 은 디스크 경로 없이 온전히 실현된다. GDS rerank는 풀정밀 rerank를 디스크에서 가져오고 싶을
때의 **선택적 확장**일 뿐이다. 따라서 **RaBitQ 진행에는 하드웨어 블로킹이 없다**. 8×A100-80GB
기준 640 GB / 136 B ≈ **47억 벡터**가 VRAM에 상주하므로, 표적 세그먼트(ADR-061 쿼리당-비용)가
요구할 어떤 규모에서도 디스크 티어가 불필요해진다 — RaBitQ는 cold tier 시점을 *미루는* 것이
아니라 표적 세그먼트 내에서 *제거한다*.

**추가 (2026-08-04) — cuVS 양자화 API 표면 실측: 자작 전제는 유효, 단 범위 축소 + 중복 위험 구체화.**

설치된 cuVS(A100 VM, `cuvs_dev` env)의 헤더와 `libcuvs.so` 심볼을 직접 확인했다. 지금까지
"cuVS 미제공"은 문헌 기반 추정이었고, 이번에 실측으로 경계선을 그었다.

**cuVS가 실제로 제공하는 것** (전부 C API 포함 — 우리는 C 확장이라 이 점이 중요):

| 경로 | 내용 |
|---|---|
| `cuvs/preprocessing/quantize/binary.{h,hpp}` | `cuvsBinaryQuantizer` — 1비트 이진 양자화 |
| `cuvs/preprocessing/quantize/scalar.{h,hpp}` | `cuvsScalarQuantizer` |
| `cuvs/preprocessing/quantize/pq.{h,hpp}` | `cuvsProductQuantizer` |
| `cuvs/cluster/kmeans.{h,hpp}` | k-means (`libcuvs.so`에 `cuvs::cluster::kmeans::detail::…` 심볼 확인) |

부수 확인: **cuML은 설치·링크되지 않으며 필요하지도 않다.** k-means가 cuML 소관이라는 인식이
있으나(RAFT 계보를 공유하므로 양쪽에 존재), 우리가 쓸 것은 cuVS 쪽이고 C API로 노출돼 있다 —
ADR-072 분해표의 "PQ 코드북(k-means) = cuVS 제공" 서술이 **실측으로 확인**됐다.

**binary 양자화기 vs RaBitQ — 겹치는 부분은 쉬운 쪽이다.** cuVS binary는 차원별 임계
(`mean`/`sampling_median`) 벡터를 학습해 "원소가 임계보다 크면 비트를 세우는" 방식이다. 즉
**비트 패킹과 차원별 임계까지**가 제공 범위이고, RaBitQ의 실제 기여인 **랜덤 회전 · 무편향 거리
추정기 · 후보별 오차 상한은 전부 없다**(거리도 Hamming). 따라서 본 ADR의 "cuVS 미제공 → 자작"
전제는 **유효하다**.

- **범위 축소(소)**: 인코더의 패킹·레이아웃·transform 배관은 cuVS 관례를 따르거나 참고할 수
  있어 "CUDA 인코더" 항목의 부담이 다소 준다. 핵심 위험(수치 — 무편향·bound 상수)은 불변이며
  검증 하네스가 여전히 게이트다.
- **중복 위험의 구체화(대)**: 본 ADR이 적어둔 "업스트림 중복 가능성"이 추상적 우려가 아니게
  됐다. `preprocessing/quantize`에 세 양자화기가 **C API까지 갖춰 나란히** 있고 저작권이
  2024–2026이다 — RaBitQ가 들어갈 자리가 이미 마련돼 있고 수요도 명확하다(vchord의 핵심 기법).
  기존 완화책("AM 경계를 깨끗이 두어 추후 교체 가능하게")을 유지한다.
- **신규 선택지(전략 판단 필요, 본 ADR 범위 밖)**: 자작을 tech debt 위험으로 안고 가는 대신
  **cuVS `quantize` 네임스페이스에 RaBitQ를 업스트림 기여**하는 길이 있다. 에코시스템 전략
  (ADR-062 Stage 2/3) 관점에서는 cuvs-bench 백엔드 PR보다 강한 카드이나, 커밋 규모가 크고
  NVIDIA 자체 계획과 겹칠 수 있어 별도 판단이 필요하다.

검증 방법: `ls`/`grep` on `$CONDA_PREFIX/include/cuvs/**`, `nm -D --defined-only libcuvs.so`.
재확인이 필요하면 같은 방법으로 즉시 반복 가능하다.

---

## ADR-077 — flat 동시-쓰기 정합성: `.delta` reader 공유 락 (torn-read 제거)

**날짜**: 2026-06-17
**상태**: ACCEPTED (설계, 측정 기반). 구현은 후속(소규모, 트리거 없음 — 착수 가능). D3 concurrent 벤치(run #57, `gha-27665874191`)가 노출한 국소 동시성 버그를 수정한다. ADR-047(delta/tombstone MVCC) 위에 선다 — **delta 아키텍처는 유지**하고 reader 락 비대칭만 고친다.

**문제**: Stage D3 concurrent 셀(query QPS under background ingest, A100 real cuVS)에서 `forced-flat`이 동시 insert+query 시 **`pg_cuvs: delta sidecar unusable mid-scan; retry will replan to CPU`** 로 FAILED. 같은 워크로드에서 cagra는 757.8→9.8 qps(98.7% 저하)지만 **생존**, no-index는 0% 저하. 즉 flat만 "느려짐"이 아니라 "끊김"으로 떨어진다.

**근본원인 (torn read, 락 비대칭)**:
- **Writer** `cuvs_delta_append`(`pg_cuvs.c:3918`)는 `flock(fd, LOCK_EX)`로 다른 backend의 append와 직렬화하며, 레코드 바디를 먼저 쓰고(① 파일 확장) → 헤더 `n_rows`를 나중에 갱신한다(②).
- **Reader** scan-time delta 머지(`pg_cuvs.c:3101`)는 `OpenTransientFile(O_RDONLY)` 후 **flock 없이** `fsize`와 `hdr.n_rows`를 읽어 `cuvs_delta_validate`로 크기↔카운트 정합을 검사한다.
- writer의 ①과 ② 사이(바디는 썼으나 헤더 카운트 미갱신)에 reader가 끼면 `fsize=(n+1)*rec` vs `hdr.n_rows=n` 불일치 → `ereport(ERROR, OBJECT_NOT_IN_PREREQUISITE_STATE)`. **reader가 writer의 배타 락에 참여하지 않아** append 중간 상태를 관측한다.
- **cagra가 미발현인 이유**(`pg_cuvs.c:4022`): cagra aminsert는 `cuvs_ipc_extend`(GPU `cuvsCagraExtend`) 경로라 `.delta`가 churn하지 않는다(저하는 `g_index_mutex`의 extend↔search 직렬화). flat/ivfpq는 extend가 없어 매 INSERT가 `.delta` append → 동시 스캔과 torn-read 충돌.

**결정**: scan-time delta reader에 **공유 락(`flock(fd, LOCK_SH)`)** 을 추가한다. reader는 writer의 `LOCK_EX`가 끝날 때까지 대기 → append 중간 상태를 절대 관측하지 않음 → **에러 대신 잠깐 대기 후 정합한 delta를 읽는다**("락 걸려 느려도 증분은 굴러간다"). delta MVCC 설계(ADR-047: 후보 TID + 힙 recheck 가시성)는 그대로 유지. cap 초과(`cuvs_max_delta_rows`)·base 세대 변경(REINDEX) 분기는 의도된 fail-closed로 보존(동시쓰기 race와 무관).

**대안 기각**:
- **resident 코퍼스 직접 append (delta 폐기)** — flat은 그래프가 없어 append가 싸 보이나, (1) `aminsert`는 커밋 전 발화 → 미커밋 행이 공유 GPU 인덱스에 즉시 박혀 **abort/rollback 오염**(CAGRA 그래프/flat 코퍼스에서 점 제거 불가), (2) 매 쓰기를 `g_index_mutex`에 올려 **cagra의 98.7% 직렬화 프로필을 flat에도 도입**, (3) fsync `.delta`의 **재시작 내구성 상실**(ADR-047 e2e). ADR-047이 delta로 피한 문제 3종을 모두 재발 → 거의 모든 축에서 열위.
- **`cuvs_max_delta_rows` 하향으로 회피** — race는 카운트와 무관(낮춰도 torn read 발생), stale 빈도만 증가 → 미해결.
- **reader의 validate 실패를 무에러 재시도로만** — 락 없이 재시도하면 부하 시 라이브락 위험. 정공법은 reader 락(짧고 결정적 대기).

**검증 (설계 단계 근거 + 구현 후 게이트)**:
- 측정 근거: run #57 `gha-27665874191`(A100, real cuVS) — cagra 757.8→9.8(생존), **flat FAILED(delta unusable mid-scan)**, no-index 0%. 보고서 `docs/reports/2026-06-17-stage-d3-concurrent.md`.
- delta 머지 **정확성은 이미 입증**(이번 버그는 가용성/race이지 정확성 아님): ADR-047 isolation 2/2 GREEN + D3 recall-drift `recall@10=1.0, 0 leaked`(순차 2000 ins+del).
- 구현 후 게이트(비협상): pg_isolation_regress에 **동시 INSERT+scan에서 에러 없이 정합 top-k** 케이스 추가(flat), flat 회귀펜스 GREEN 유지. D3 concurrent 재측정에서 flat이 "slow-but-OK"로 전환(FAILED→degradation%)됨을 확인.

**관련**: ADR-047(delta/tombstone MVCC freshness — 본 결정의 토대), ADR-073(flat AM A1), ADR-074(포지셔닝: 쓰기多→pgvector-무인덱스; 본 수정은 동시-읽기-중-간헐쓰기 정합을 보장하되 write-heavy 라우팅은 불변), ADR-051(3Q cagra streaming extend — cagra가 delta를 우회하는 경로). 측정: `bench/protocol/HANDOFF.md §D3`, 보고서 `docs/reports/2026-06-17-stage-d3-concurrent.md`. 코드: writer `pg_cuvs.c:3918`(flock), reader `pg_cuvs.c:3101`(락 누락 지점).

---

## ADR-078 — Corey cuVS+Lucene 강연 외부 검증 및 도출 액션

**날짜**: 2026-07-13
**상태**: 검증 기록 — 액션 3개 도출(1=에코시스템 보강 즉시 착수 가능, 2·3=백로그)

**배경**: Corey J. Nolet(NVIDIA cuVS 코어)+Vivek Narang의 공동 강연 "cuVS and Lucene: GPU-based Vector Search" 자료를 검토했다. 이 강연 = cuVS 공식 integrations 목록의 **Lucene 커넥터**의 실체이므로, ADR-062의 "cuVS 생태계에 Postgres 자리 비어있음" 조사를 1차 사료로 확증한다.

**강연 load-bearing 사실 5개**:
1. **CAGRA→HNSW 변환**: 고차원(수천 dim)서 HNSW 계층 레이어가 검색 성능을 저해하며, GPU 빌드 CAGRA 그래프를 HNSW 포맷으로 변환해 CPU 검색하면 native HNSW보다 검색 성능이 더 좋다(정성 주장, 그들 벤치 차트 근거).
2. **병합(merge)이 최대 미결**: trivial(원바이트 통째 보관, 쿼리 저하) vs non-trivial(원벡터 재인덱싱, 비용↑). 발표자 표현 그대로 "workaround" — 근본 알고리즘/구현 미보유.
3. **I/O 병목 이동**: 인덱싱을 GPU로 옮기니 병목이 disk/network ingest로 이동. 대응책으로 RAPIDS Quick I/O(cuFile/GPUDirect Storage)·PCIe CPU-bypass 검토 중.
4. **배치/동적 쿼리**: GPU 검색 잠재력을 풀려면 dynamic batching 필수인데, Lucene API 구조가 이를 막아 커뮤니티 논의 필요라고 공개 토로.
5. **생태계**: Q&A 통합 대상 나열(Milvus/FAISS/OpenSearch/Qdrant/Oracle)에 **Postgres 없음**. 팀은 마케팅보다 재현가능 벤치마크·작동 코드에 반응.

**ADR 매핑 판정 (2026-07-13)**:

| 강연 사실 | 우리 상태 | 판정 |
|---|---|---|
| CAGRA→HNSW | ADR-029/036/037/038/041 실측(import_hnsw 100K **15.8x**/1M **13.9x**)+DDL 제품화, ADR-032 사이드카 조건부화 | **지지+선점**(그들 정성/우리 실측) |
| merge 미결 | **3Q 완료**(ADR-051 `cuvsCagraExtend`/`cuvsCagraMerge`, installcheck 21/21 + iso 2/2) + 4C(ADR-050) | **이미 해결**(그들은 워크어라운드) |
| I/O 병목 | **4A 완료**(ADR-057/058/059 memfd 무복사, copy≈0) | 동일 병목 대응. GDS/cuFile은 미기재 |
| 배치 쿼리 | **3M 완료**(ADR-040 `pg_cuvs_batch_search`)+ADR-039 마이크로배칭 | **이미 해결**(Lucene API 제약과 대비되는 우위) |
| 생태계 Postgres 부재 | ADR-062 | 전제 직접 확증. FFI(JNI→Panama)는 우리 무관(PG C 네이티브) |

**정정**: 초안 분석은 ADR-051(3Q)을 "설계 단계"로 판단했으나(본 decisions.md의 ADR-051 헤더 status가 구현 후 미갱신 stale), ROADMAP 완료표·에코시스템표·하위 ADR 참조(ADR-074/077의 "cagra 3Q extend 경로 상속") 기준 **3Q는 구현 완료**(installcheck 21/21 + iso 2/2 GREEN). 따라서 "3Q 우선순위 상향"은 무효이며, 오히려 pg_cuvs가 Lucene 미결(merge)을 **이미 닫았음**이 확인됨. (ADR-051 헤더 status 드리프트는 2026-07-13 '구현·검증 완료'로 별도 정정함.)

**도출 액션**:
1. **에코시스템 Stage 2 보강 (1순위, 이미 착수 가능)**: 강연이 merge(3Q로 해결)·batch(3M로 해결)를 Lucene 커넥터의 **공개 미결**로 1차 사료 확증. → cuvs-bench backend PR 피치에서 "pg_cuvs = cuVS streaming-update API(`cuvsCagraExtend`/`cuvsCagraMerge`)를 DB 레벨에서 실사용하는 유일 사례"를 핵심 근거로 활용. ROADMAP "cuVS 에코시스템 진입 계획"에 반영.
2. **GPUDirect Storage/cuFile 빌드 ingest 백로그 (저순위)**: ADR-034 빌드 ingest 경로에 cuFile/GDS 평가 항목 추가 후보. 단 소스가 PG heap이라 Lucene 세그먼트 파일만큼 GDS 적용이 자연스럽지 않고(파일→GPU가 아니라 heap tuple 경유), 4A로 copy≈0 + wall-clock=GPU build floor 지배라 이득 marginal 예상. 트리거: 대규모 빌드 ingest 병목 실측. ROADMAP 트리거 백로그에 반영.
3. **고차원 CAGRA-as-HNSW 벤치 arm**: 강연의 "고차원(2048+)서 HNSW 계층 성능 저해, CAGRA-graph-as-HNSW가 native HNSW보다 우수" 정성 주장을 우리 실측으로 재현/반박. 현 벤치 sweep dim∈{8,384,768}에 2048+ arm 추가, pg_cuvs HNSW export vs pgvector native HNSW 검색 recall/latency 비교. 홈 = `bench/protocol/HANDOFF.md §5`(bench SSOT); 벤치 재개 시 반영.

**관련**: ADR-062(에코시스템 진입), ADR-051(3Q merge), ADR-040(3M batch), ADR-029(3I HNSW export), ADR-034(빌드 I/O 오버헤드), ADR-057(memfd 무복사).

---

## ADR-079 — GPU 필터검색 3-논문 외부 검증: D-wedge 확증 + 3O recall-ceiling 리스크 + 벤치 방법론

**날짜**: 2026-07-13
**상태**: 검증 기록 — 액션 도출(3O 리스크 벤치·ADR화 최우선, 나머지 백로그/방법론)

**배경**: pg_cuvs 필터검색·CPU-GPU·벤치 설계에 직결되는 3편 분석(ADR-078 강연 분석과 병행):
- **VecFlow** (arXiv 2506.00812, SIGMOD'26; UIUC + NVIDIA cuVS 저자 Karsin/Chirkin) — GPU filtered-ANNS. 사실상 cuVS 팀의 필터검색 설계.
- **SVFusion** (arXiv 2601.08528, VLDB'26; ZJU+Huawei) — GPU-CPU-disk 3-tier streaming ANNS, **PCIe A100(우리 체제)**.
- **Filtered-ANN Unified Benchmark** (arXiv 2509.07789, PVLDB EA&B; Fudan) — CPU-only FANNS 통합 벤치, GPU 방법 없음.

**판정 매핑**:
| 논문 발견 | 대응 | 판정 |
|---|---|---|
| VecFlow IVF-BFS(=cuVS `ivfflat_interleaved_scan`) 26M QPS, graph보다 **1.32×@90%recall + recall 상한 없음** + Fudan low-sel pre-filter BF 최적 | ADR-061/063 D-wedge | **강력 지지**(cuVS팀·GPU + Fudan·CPU 양쪽) |
| **CAGRA-Post/Inline이 단일 글로벌 그래프서 recall ~80% 정체, 매우 selective 필터엔 ~0% 붕괴**(작은 교집합이 그래프 연결성 파괴; WIKI-1M multi-label AND recall ~0) | **ADR-048 (3O)** | **리스크** — 측정·ADR화 필요 |
| VecFlow 빌드타임 라우팅 임계 T≈1000-2000 candidate points | ADR-063 `filter_auto_threshold=0.05`(fraction) | 재검토(절대 candidate count 후보) |
| SVFusion WAVP `gain=λ·(T_CPU−T_GPU)−T_transfer`; insert의 H2D 45.4%/거리계산 33.6% | ADR-075 물리분해 코스트 | **독립 재발명 = 지지**; λ에 in-degree 신호 추가 후보 |
| CAGRA/GGNN가 UVM서 저하("이득은 명시적 배치, HW 코히런스 아님"); GH200/C2C 미테스트 | ADR-074/075 Ph3 | 가설 유효 + UVM≠C2C 뉘앙스(ADR-075 addendum) |
| Fudan: correlation·GPU·range 미다룸(named gap) + matched-recall/taxonomy 방법론 | ADR-069 벤치 | 방법론 채택 + 우리 novelty 확정 |

**핵심 리스크(3O)**: 우리 3O(ADR-048)는 글로벌 CAGRA 그래프 + BITSET prefilter다. VecFlow는 바로 이 구조(CAGRA-Post/Inline)가 (a) recall ~80% 천장, (b) 매우 selective 필터(작은 교집합)에서 ~0% 붕괴함을 실측했다. VecFlow 해법(per-label 그래프)은 저카디널리티 known 범주형 컬럼에만 통하므로, 임의 predicate에는 D-wedge BF가 정답. **우리는 이 실패 모드를 아직 명시 측정하지 않았다** — 벤치·ADR화 필요.

**도출 액션**:
1. **[최우선] 3O recall-ceiling 리스크 검증** — 벤치에 "3O recall vs selectivity(교집합 축소 시 붕괴 여부)" arm 추가. 확인 시 라우팅 규칙 "매우 selective → D-wedge BF, 3O 아님" 명문화. 홈 = `bench/protocol/HANDOFF.md §5` + ROADMAP 트리거 백로그.
2. **라우팅 임계 재검토** — ADR-063 selectivity fraction(0.05) vs VecFlow 절대 candidate count(~1-2K). 무엇이 robust한지 실측.
3. **벤치 방법론 채택** — matched-recall interpolation(recall 0.8/0.9/0.95 고정→QPS 비교) + 3-family taxonomy(pre/post/hybrid) 보고 + 데이터셋 YFCC(192d, NeurIPS BigANN filtered 표준)/arXiv. correlation×selectivity + GPU + range를 우리 차별점으로 명시(Fudan named gap).
4. **ADR-075 Ph3 UVM≠C2C 뉘앙스** — 별도 addendum(SVFusion 근거).
5. **NVIDIA 정렬 카드** — VecFlow=cuVS 저자 → outreach(ADR-062): "pg_cuvs = VecFlow IVF-BFS를 임의 Postgres predicate로 일반화."

**관련**: ADR-048(3O), ADR-063(D-wedge 필터/threshold), ADR-061(전략), ADR-075(코스트/통합메모리), ADR-069(벤치), ADR-062(에코시스템), ADR-078(강연 검증·병행).

## ADR-080 — cuvs-bench Postgres 백엔드(pg_cuvs + pgvector): NVIDIA 도구 안에서 end-to-end apples-to-apples

**날짜**: 2026-07-16
**상태**: 구현·검증 완료 (Cohere 1M×1024, 3-algo, cuvs-bench 오케스트레이터 end-to-end 통과; 적대적 코드리뷰 7개 이슈 반영)

**배경**: ADR-062의 에코시스템 진입 Stage 2를 구현했다. cuvs-bench(RAPIDS 26.06)는 pluggable backend(`ConfigLoader` + `BenchmarkBackend`)를 지원하나 PostgreSQL/pgvector 백엔드가 없다 → **우리가 첫 구현**. 목적은 (a) pg_cuvs·pgvector를 **NVIDIA 자체 도구·방법론**(recall 버킷, Pareto, matched-recall) 안에서 같은 데이터·GT로 재고 (b) 우리 자체 하네스의 방법론 시비·`recall==0` id-space 버그·측정 경계 논란을 원천 차단하는 것.

**결정**:
1. **One Postgres backend, several algos** — `PgBackend(BenchmarkBackend)` + `PgConfigLoader(ConfigLoader)`를 `"pg"`로 등록하고 **모던 진입점 `BenchmarkOrchestrator(backend_type="pg").run_benchmark()`** 로 구동(모듈 레벨 `cuvs_bench.run.run()`은 upstream deprecated). algo = `pgvector_hnsw`/`pgvector_ivfflat`(CPU) · `pgcuvs_cagra`(GPU 상주) · `pgcuvs_hnsw_import`(3I). 위치 `bench/cuvs_bench_backend/`(향후 `rapidsai/cuvs` upstream PR 원본).
2. **측정 경계 = end-to-end psql 왕복** (parse/plan + shm IPC + GPU 커널 + 힙 회수 + 클라이언트). in-process C++ 커널 시간이 **아니다**. **오직 이 end-to-end 숫자만 보고한다** — Postgres를 제외한 raw 라이브러리 타이밍은 pg_cuvs 수치가 아니므로 사용하지 않는다. 전 algo가 동일 statement shape(inline literal, 한 문장씩)라 상호·대 pgvector 비교가 공정.
3. **실제 이웃 id 반환 → 오케스트레이터 `compute_recall`이 계산** (백엔드가 recall을 자체 계산하지 않음). `t.id == corpus row index` 불변식이 반환 id를 GT id 공간에 정렬시켜 `recall==0` 버그를 구조적으로 차단. GT는 `.npy`→big-ann `.ibin` 변환.
4. **빌드 재사용 + seqscan 가드** — (algo,param)당 `BenchmarkConfig` 1개 + 상태 sidecar로 algo당 1회 빌드 후 파라미터 스윕. `search()`는 `EXPLAIN`으로 **Seq Scan 폴백을 거부**(인덱스 미사용 시 exact seqscan이 recall≈1.0을 "성공"으로 보고하는 조용히-틀린-숫자를 하드 실패로 전환).

**검증 증거** (A100-40GB, ext 0.5.0, k=10, 2000 queries, via cuvs-bench; `bench/results/pg_cuvsbench_1m.csv`):

| index | 서빙 | recall@10 (best) | p50 | QPS | build |
|------|---|---:|---:|---:|---:|
| pg_cuvs CAGRA | GPU | 0.999 (cuvs.k=400) | 2.9 ms | 340 | 62 s |
| pgvector HNSW (native) | CPU | 0.988 (ef=400) | 12.8 ms | 74 | 237 s |
| CAGRA→pgvector HNSW 변환 (`pgcuvs_hnsw_import`, `build_hnsw` nsw) | CPU | 0.9994 (ef=512) | 31.2 ms | 31 | 120 s |

(모든 수치는 `bench/results/pg_cuvsbench_1m.csv` 원본과 일치.)

- **matched recall@10 ≈ 0.99, 검색 ~4.5×** (CAGRA 2.9 ms/340 QPS vs pgvector 12.8 ms/74 QPS — p50 4.4×, QPS 4.6×). **공정한 빌드 비교(같은 산출물 = pgvector HNSW)** = **CAGRA 빌드 + 변환 120 s vs pgvector native 237 s → ~2×** (120 s는 이미 CAGRA 빌드 62 s + 변환 58 s의 합이다). 순수 CAGRA 인덱스는 62 s에 빌드되나 *GPU 인덱스*라 pgvector HNSW와 동일 산출물이 아니므로 **빌드 스피드업으로 내세우지 않는다**(GPU 검색 경로의 셋업 비용일 뿐). 과거 real-embedding run(`docs/experiments/benchmark-archive.md` §2.1: 4.4 ms vs 22 ms, 285 s)과 자릿수 일치.

**데이터 정합성 정정(중요)**: 기존 문서의 **"빌드 13-14×"는 synthetic random 데이터**(1M×384; pgvector HNSW native가 918 s로 최악조건)에서 나온 값이며 real 임베딩에선 **~2×** 다. **"24× / 12 s"는 raw cuVS 라이브러리**(Postgres COPY·WAL·페이지 물성화 제외) 경계다. 둘 다 실사용자 end-to-end가 아니므로 **헤드라인에서 강등/제거**하고, canonical은 **real-embedding end-to-end(검색 ~4.5×, 빌드 ~2×)** 로 재정박한다.

**한계(정직)**: 단일쿼리 serial 측정이라 QPS는 latency-bound — 배치/동시성(GPU throughput 강점)은 미측정. pgvector 절대치는 실행 환경에 따라 변동하나, 두 엔진을 **같은 환경·같은 도구**로 재므로 내부 비교는 공정.

**도출 액션**: 1. `rapidsai/cuvs` upstream PR(백엔드 기여). 2. 7/23 NVIDIA 체크인 지참(19-point Pareto + 방법론). 3.(백로그) throughput/동시성 arm — GPU throughput 실측. 4.(백로그) 3O recall-ceiling arm(ADR-079).

**관련**: ADR-062(에코시스템 진입 Stage 2), ADR-069(벤치 방법론), ADR-037(`pg_cuvs_build_hnsw` 통합 API), ADR-078/079(NVIDIA 정렬·외부검증). 산출물: `bench/cuvs_bench_backend/{backend.py,run_pg_cuvsbench.py,pg_engine.py,README.md}`, `bench/results/pg_cuvsbench_1m*.csv`.

**데이터셋 위계 정정 (2026-08-04, #92)**: 위 Cohere 1M×1024 실측(`pg_cuvsbench_1m.csv`)은 `pg_cuvsbench_1m_legacy.csv`로 개명됐다 — 프로젝트의 canonical 데이터셋이 wiki_all_1M(cuvs-bench 표준, `data.rapids.ai`)로 이동했기 때문이다(`BENCHMARK.md` §2.1b, `pg_cuvsbench_wiki1m.csv`/`_brev.csv`). 본 ADR의 비율 주장(검색 ~4.5×, 빌드 ~2×)은 Cohere run 내부에서 유효하며 철회되지 않는다; 위계상 지위만 legacy/secondary로 조정됐다.

**raw 타이밍 정책 조건부 대체 (2026-08-05, #98)**: 위 **결정 2의 "raw 라이브러리 타이밍은 사용하지 않는다"** 는 [ADR-084](#adr-084--raw-cuvs-타이밍의-조건부-보고-adr-080-결정-2를-금지에서-같은-run-앵커로만-허용으로)가 조건부로 대체한다 — 같은 프로세스·같은 인덱스 파라미터·같은 CSV에서 나오고, `axis` 라벨을 달고, 지연 축에서는 통합 비용 앵커로만 인용될 때에 한해 보고한다(축 교차 비율은 여전히 금지). 결정 2의 나머지(측정 경계 = end-to-end psql 왕복, 헤드라인은 end-to-end만)와 결정 1·3·4는 변경 없이 유효하다.

---

## ADR-081 — IPC 프로토콜 버전 핸드셰이크: 데몬/확장 skew를 조용한 오해석에서 즉시 거부로

**날짜**: 2026-07-23
**상태**: 구현 완료 (#77)

**배경**: `CuvsCmdFrame`은 **꼬리에 필드를 덧붙이는** 방식으로 확장돼 왔다(`cuvs_ipc.h:117` "appended at end to preserve ABI", `:194,200` "co-deploy daemon+extension"). 따라서 `.so`와 `pg_cuvs_server`가 서로 다른 리비전의 헤더로 빌드되면 **프레임 레이아웃과 `sizeof(CuvsCmdFrame)`이 동시에 어긋난다**. 그런데 와이어에 버전 필드도 핸드셰이크도 없어서, skew가 나면 데몬이 받은 바이트를 그냥 재해석한다 — 깨끗한 실패가 아니라 **조용히 틀린 답**이다. `make install`만 하고 `make install-server`를 빠뜨리는 부분 배포가 이 상태를 만든다(관례가 강제되지 않음).

**결정**:
1. **매직·버전을 프레임의 첫 두 필드로 둔다** (`proto_magic`=0x50435556, `proto_version`). 꼬리가 아니라 **머리**에 두는 것이 핵심 — 양방향 검출이 공짜로 따라온다. 구버전 확장 → 신버전 데몬: 매직 자리에 구프레임의 `op`(1~22)가 들어와 불일치로 거부. 신버전 확장 → 구버전 데몬: 구데몬이 매직을 `op`로 읽어 기존 `default: "unknown op"` 경로로 거부.
2. **데몬은 2단으로 읽는다** — 먼저 `offsetof(CuvsCmdFrame, op)`(8바이트) 프롤로그만 읽어 검증하고, 통과한 경우에만 나머지를 읽는다. 한 번에 `sizeof(cmd)`를 읽으면 **더 짧은 프레임을 보내는 구버전 클라이언트를 기다리며 영원히 블록**된다. 즉 2단 읽기가 "조용한 오해석"을 "즉시 거부"로 바꾸는 실제 장치다.
3. **송신은 단일 관문 `send_cmd()`** 를 통과한다(24개 송신 지점 전부 교체). 새 op을 추가할 때 매직/버전 스탬핑을 빠뜨릴 수 없다.
4. **`CUVS_STATUS_PROTO_MISMATCH`(12)** 신설. 데몬은 사람이 읽을 수 있는 메시지와 함께 이 상태로 응답하고, 확장은 기존 관례대로 `ereport(ERROR)` + 서킷 브레이커 오픈 → 다음 쿼리는 CPU로 재계획된다(가용성 유지). 힌트는 조치를 직접 지시한다: `make install && make install-server` 후 데몬 재기동.
5. **레이아웃 변경 시 `CUVS_PROTO_VERSION`을 올린다.** 이 불변식(매직·버전이 맨 앞, 프롤로그 = 8바이트)은 `test/unit/test_cuvs_util.c`의 `test_proto_frame_layout()`이 `offsetof`로 고정한다.

**한계(정직)**: 구버전 데몬이 신버전 확장을 거부하는 경로는 **기존 `unknown op` 처리에 의존**한다 — 즉 이번 버전 이전에 배포된 데몬이 그 경로에서 깨끗이 실패한다는 보장은 우리 코드가 아니라 그 데몬의 동작에 달려 있다. 이번 버전 이후로는 양쪽 모두 명시적 검증을 한다. 또한 `CuvsReplyHeader`에는 버전 필드를 넣지 않았다 — 응답은 항상 방금 검증된 연결 위에서만 오가므로 중복이다.

**관련**: `src/cuvs_ipc.h`(프로토콜 정의), `src/cuvs_ipc.c`(`send_cmd`), `src/pg_cuvs_server.c`(`connection_thread` 2단 읽기), `src/cuvs_util.c`(상태 문자열), `src/pg_cuvs.c`(오류 매핑 2곳), `test/unit/test_cuvs_util.c`(레이아웃 고정).
---

## ADR-082 — 3O recall 상한 실측(#76): 두 경로 모두 붕괴하며, 무릎 위치가 다르다

**날짜**: 2026-07-23
**상태**: 측정 완료 (Brev A100-SXM4-80GB, wiki_all_1M 1M×768, k=10, 100 queries/point; `bench/results/adr079_3o_recall.csv`)

**배경**: ADR-079는 VecFlow(arXiv:2506.00812, cuVS 엔지니어 저술)를 근거로 **3O(글로벌 CAGRA 그래프 + GPU BITSET prefilter)가 recall ~80%에서 정체하고 선택적 필터에서 0%로 붕괴**할 리스크를 제기했다. pg_cuvs는 3O를 출하했으나 **자체 구현에서 이 실패 모드를 한 번도 재보지 않았다.** 이슈 #76은 이를 "최우선·저비용"으로 표시했다.

**측정 방법(정직성 장치 2개)**: (a) ground truth를 **필터 부분집합에 대한 exact top-k로 numpy에서 독립 계산** — pg_cuvs를 기준값으로 쓰지 않으므로 엔진의 계통 오차가 기준에 숨을 수 없다. (b) 데몬의 `search_mode`를 매 지점 읽어 기록 — 3O가 내부적으로 정확 BF prefilter(mode 3)나 D-wedge로 폴백한 실행을 3O 결과로 오인하지 않는다. 전 지점에서 `cagra_prefilter`(mode 4)가 확인됐다.

| selectivity | \|S\| | 3O recall@10 | 3O p50 | D-wedge recall@10 | D-wedge 반환행 | D-wedge p50 |
|---:|---:|---:|---:|---:|---:|---:|
| 0.5   | 500,000 | 0.986 | 38.8 ms | 1.000 | 10.00 | 13.8 ms |
| 0.1   | 100,000 | 0.996 | 8.7 ms  | 0.999 |  9.99 | 4.4 ms |
| 0.05  |  50,000 | 0.995 | 5.3 ms  | **0.782** | 7.82 | 3.5 ms |
| 0.01  |  10,000 | 0.994 | 2.3 ms  | **0.164** | 1.64 | 2.8 ms |
| 0.005 |   5,000 | 0.995 | 1.9 ms  | **0.079** | 0.79 | 2.6 ms |
| 0.001 |   1,000 | 0.983 | 2.5 ms  | **0.011** | 0.11 | 2.8 ms |

**결론**:
1. **3O에서 VecFlow형 붕괴는 재현된다 — 단 무릎이 0.001 아래에 있다.** 최초 스윕의 최저점이 하필 0.001이라 무릎 직전에서 멈췄고, 그래서 "재현되지 않았다"는 잘못된 1차 결론을 냈다. 격자를 아래로 연장한 결과:

| selectivity | 3O recall@10 | 3O 반환행 | 3O p50 |
|---:|---:|---:|---:|
| 0.002  | 0.994 | 10.00 | 2.35 ms |
| 0.001  | 0.986 |  9.98 | 2.42 ms |
| 0.0005 | **0.857** |  9.91 | 2.36 ms |
| 0.0002 | **0.475** |  6.54 | 2.31 ms |
| 0.0001 | **0.273** |  3.29 | 2.28 ms |

   전 지점 `cagra_prefilter`(mode 4)다. 0.001 아래에서 recall이 무너지고 k조차 못 채운다(1e-4에서 10개 중 3.29개). **ADR-079의 리스크는 확증**된다.

   **기존 기록과의 화해**: 이는 과거 실측을 뒤집는 것이 아니다. ADR-048은 이미 표로 `CAGRA prefilter = ~0.95+ (approx)`, `BF prefilter = 1.00 (exact)`, `D-wedge = <1.0 @ 저 sel`를 적어두었고, CAGRA recall=1.00 관측은 **"소규모 테스트 데이터셋에서"**(800행 `filter_comparison`, sel 0.25)라고 명시했다. ADR-079는 3O의 이 실패 모드를 "아직 명시 측정하지 않았다"고 썼다. 본 측정의 0.986~0.996(sel ≥ 0.001)은 ADR-048의 "~0.95+"와 일치하고, 3O 붕괴는 아무도 밟지 않은 구간에서만 나타난다.

   **임계값 0.05의 출처(중요)**: `docs/experiments/filter-threshold-experiment.md`(2026-06-08, N=200k·dim=128, selectivity × correlation 2D, 셀당 5회 median)가 실측으로 정한 값이다. 그 실험은 **고정 4× 오버페치 시절의 D-wedge**를 쟀고 `1% random에서 recall 0.20`, `5% random에서 0.80`을 이미 기록했다 — 본 ADR이 재현한 바로 그 붕괴다. 즉 0.05는 검증되지 않은 값이 아니라, **#80이 제거한 결함을 우회하려고 정확히 그 결함에 맞춰 놓은 값**이다. 따라서 #80 이후 임계를 내리는 근거는 "0.05에 근거가 없다"가 아니라 "0.05를 필요하게 만든 조건이 사라졌다"이다.

   **따라서 `cuvs.filter_auto_threshold`의 GUC 설명문 "giving recall=1.00 at any selectivity"는 틀렸다.** recall=1.00은 임계가 선택하는 CAGRA prefilter(mode 4)가 아니라 **BF prefilter(mode 3)**의 성질이며, "any selectivity"도 성립한 적이 없다.
2. **D-wedge도 붕괴했고, 원인은 코드에 그대로 있었다 — #80은 무상관 fixture의 직접 원인을 제거했다.** 수정 전 선택도 0.05 이하에서 recall이 0.78 → 0.16 → 0.08 → 0.01로 무너지고 반환 행 수가 0.11개까지 떨어졌다. 원인은 데몬의 `bk_target = k*4` — **선택도와 무관한 고정 오버페치** 후 후처리 필터다. 거리와 무상관인 필터에서 j번째 필터 이웃의 기대 미필터 랭크는 ~j/sel이므로 깊이를 1/sel로 스케일하는 `bk_target = max(k*4, k/sel·2)`로 바꿨다. 같은 무상관 fixture를 재측정한 결과:

| selectivity | D-wedge recall (수정 전 → 후) | 반환행 | p50 (전 → 후) |
|---:|---:|---:|---:|
| 0.05   | 0.782 → **1.000** | 10.00 | 3.55 → 3.47 ms |
| 0.01   | 0.164 → **1.000** | 10.00 | 2.77 → 3.49 ms |
| 0.001  | 0.011 → **1.000** | 10.00 | 2.78 → 7.25 ms |
| 0.0001 | (미측정) → **1.000** | 10.00 | — → 35.16 ms |

   이 표는 **무상관 해시 fixture에서 recall 1.000을 관측했다는 결과**이지, 임의의 필터-거리 관계에 대한 exactness 증명이 아니다. D-wedge는 전체 거리 중 앞 `bk_target`개만 뽑은 뒤 whitelist를 적용하므로, 허용 행이 그 prefix 밖에 몰리는 반상관 입력에서는 비례 오버페치도 정답을 놓칠 수 있다.

3. **측정한 무상관 fixture에서는 두 경로의 거래 구조가 뒤바뀌었다.** #80 이후 이 fixture의 D-wedge는 전 구간 recall 1.000이고 3O는 어디서도 더 정확하지 않다. 3O가 더 빠른 구간은 (a) 차이가 5 ms 미만이거나(sel 0.001~0.01), (b) recall이 무너진 구간(sel < 0.001)뿐이다. 이 결론의 범위는 아래 상관 한계까지이며, 임의 입력에 대한 D-wedge exactness 주장은 철회한다.

| | 3O | D-wedge (#80 이후) |
|---|---|---|
| recall | sel<0.001에서 붕괴 (0.86→0.27) | 측정한 무상관 격자에서 1.000 |
| p50 | 평탄 ~2.3 ms | 1/sel에 비례 (3.5 → 35 ms) |

4. **고선택도에서는 3O가 오히려 느리다** (sel 0.5에서 40.5 ms vs 13.1 ms — 50만 TID의 BITSET 구성 비용). 따라서 라우팅 임계는 "recall을 지연과 바꾸는 지점"이 아니라, **정확성을 지연과 바꾸는 지점**이 된다.

**도출 액션**:
1. **완료(#80)**: D-wedge 오버페치를 선택도 비례로. 붕괴의 직접 원인이었다.
2. **`cuvs.filter_auto_threshold` 기본값 재검토(#81)** — 최초 권고("0.05 → 0.1 상향")는 #80 이전 데이터에 기반한 것이라 **철회한다.** #80 이후 데이터는 반대 방향을 가리킨다: 현재 기본값 0.05는 sel 0.001~0.05 구간을 3O로 보내는데, 그 구간에서 3O는 D-wedge보다 덜 정확하면서(0.99 vs 1.000) 빠르지도 않다. 기본값을 내리는(극단적으로 0 = 항상 D-wedge) 방향이 데이터가 지지하는 선택이나, 출하된 기능의 기본 동작을 바꾸는 결정이므로 별도 판단.
3. **GUC 설명문 정정** — "3O gives recall=1.00 at any selectivity"는 mode 3(BF prefilter)의 성질을 mode 4(CAGRA prefilter)에 잘못 붙인 것이다.
4. **극저선택도의 제3 경로 측정** — 최초 두 경로 스윕에는 stream BF가 없었지만 후속 three-path 실행으로 측정했다. `bench/results/adr079_3paths_verified.csv`에서 stream BF는 sel 0.001/0.0002/0.0001에 recall 1.000, p50 1.689/0.781/0.649 ms였다. 반대로 sel 0.05에서는 139.507 ms로 D-wedge 3.560 ms보다 크게 느렸다. `bench/results/adr079_3o_recall_crossover.csv`의 교차 구간은 다음과 같다.

| selectivity | D-wedge p50 | stream BF p50 | 더 빠른 exact 관측 경로 |
|---:|---:|---:|---|
| 0.008 | 3.631 ms | 12.902 ms | D-wedge |
| 0.005 | 3.853 ms | 6.453 ms | D-wedge |
| 0.003 | 4.270 ms | 3.131 ms | stream BF |
| 0.002 | 5.172 ms | 2.570 ms | stream BF |

   따라서 이 데이터셋의 관측 교차점은 0.003과 0.005 사이이며, 0.004 기본값은 그 사이를 택한 운영값이다. 이 수치는 단일 호스트·단일 데이터셋 결과이므로 보편 상수가 아니다.
5. 다른 데이터셋·차원에서 3O 곡선 재확인 — 본 측정은 wiki_all_1M(768d) 단일 데이터셋이다.

**한계(정직)**: 단일 데이터셋·단일 GPU·k=10·지점당 100 쿼리. 필터 멤버십은 `(id·2654435761) mod 10^6 < s·10^6`의 결정론적 해시로 **코퍼스 위치와 무상관**하게 뽑았다.

correlation에 대한 서술을 두 번 고쳤고, 최종 형태는 다음과 같다. 축은 하나가 아니라 **부호가 있다.**

| 필터-거리 관계 | D-wedge(고정 오버페치) | 근거 |
|---|---|---|
| 양의 상관(쿼리 근처만 통과) | 쉬움 — 1% 선택도에서도 recall 1.00 | `docs/experiments/filter-threshold-experiment.md` |
| 무상관(본 측정의 해시) | 중간 — 1%에서 0.20 | 같은 문서 |
| **반상관(먼 행만 통과)** | **최악 — 프리픽스에 통과 행이 0개일 수 있음** | 2차 리뷰 지적, #86에서 재현 |

즉 초판의 "상관이 더 가혹하다"도, 2판의 "무상관이 최악이다"도 틀렸다. 무상관은 양의 상관보다 나쁘지만 최악은 아니며, **반상관이 최악**이다. 이 조건에서 고정·비례 어느 오버페치도 exact를 보장하지 못한다. #86의 후속 전수 재검색은 반상관 fixture에서 10/10을 회복했지만, 코퍼스 크기 출력 버퍼와 `k=N` GPU 작업을 요구하므로 bounded exact 구현으로 교체되기 전에는 일반 해법으로 간주하지 않는다.

다만 3O에 대해서는 상관 축을 재지 않았다. 그래프 연결성이 끊기는 방식은 오버페치와 기전이 다르므로, VecFlow가 보고한 붕괴가 상관 조건에서 어떻게 달라지는지는 여전히 미측정이다.

**관련**: ADR-079(리스크 제기 — 확증됨), ADR-048(3O; CAGRA prefilter를 이미 `~0.95+ approx`로 기록), ADR-063(D-wedge 라우팅), 이슈 #76·#80·#81. 산출물: `bench/filter_recall/adr079_3o_recall.py`, `bench/results/adr079_3o_recall.csv`(#80 이전), `bench/results/adr079_3o_recall_after80.csv`(#80 이후), `bench/results/adr079_3o_recall_tail.csv`(저선택도 꼬리), `bench/results/adr079_3paths_verified.csv`(three-path 재실행), `bench/results/adr079_3o_recall_crossover.csv`(교차 구간).

---

## ADR-083 — 3O 라우팅: selectivity는 붕괴의 예측 변수가 아니다 (상관 지배) → 런타임 탐지 + 폴백

**날짜**: 2026-08-04
**상태**: ACCEPTED (측정 기반). 구현은 후속 이슈.
**관련**: ADR-048(3O), ADR-063(`filter_auto_threshold=0.05`), ADR-079(VecFlow 리스크 제기),
ADR-082(상관 축 공백 명시), 이슈 #88. 측정: `docs/reports/2026-08-04-3o-correlation-axis.md`,
`bench/results/adr079_3o_correlation{_anchor,,_hisel}.csv`.

### 문제

`cuvs.filter_auto_threshold`(ADR-063, 기본 0.05)는 **selectivity 단일 변수**로 3O(CAGRA BITSET
prefilter)와 D-wedge를 라우팅한다. 그런데 wiki_all_1M 1M×768 측정에서 3O의 recall은 selectivity가
아니라 **필터–쿼리 상관 방향**에 지배된다:

| sel | anti | random | spatial |
|---|---|---|---|
| 0.5 | **0.0** | 0.989 | 0.995 |
| 0.05 | **0.0** | 0.997 | 1.0 |
| 0.0001 | 0.0005 | 0.282 | 1.0 |

anti-correlated 필터에서는 **0.0001~0.5 전 구간 recall 0.0**이다. 통과 집합의 크기를 고정해도
(sel=0.5, 통과 50만 행) 방향만으로 0.0 ↔ 0.989로 갈린다. 전 셀의 `daemon_search_mode`는
`cagra_prefilter`로, 조용한 폴백이 아니라 3O가 실제 실행된 상태의 수치다.

**기본 설정의 주 경로에 있는 결함이다** — 임계 0.05 *위*는 반드시 3O로 라우팅되는데, 그 구간에서
anti는 recall 0이다.

### 선행 연구와의 관계

붕괴 현상 자체는 새롭지 않다.

- **VecFlow**(arXiv 2506.00812, cuVS 저자)가 CAGRA 글로벌 그래프 + 필터의 ~0% 붕괴를 이미 실측
  했고(ADR-079에 기록), 원인을 **작은 교집합이 그래프 연결성을 파괴**하는 것으로 귀인했다.
- **RACORN-1**(arXiv 2607.00768)은 동일한 3레벨 상관 설계로 ACORN-1이 음의 상관에서 0.161(SIFT)
  ~0.080(Text2Image 40M)까지 붕괴함을 보이고, "correlation is a determining variable **on par
  with** selectivity"라고 서술한다. CPU HNSW 계열이며 CAGRA는 명시적으로 범위 제외.

**본 ADR이 더하는 것은 귀인의 분리다**: selectivity를 고정한 채 상관만 움직여, CAGRA prefilter에서는
**상관이 지배하고 selectivity는 거의 무관**함을 보인다(sel=0.5에서도 anti 0.0). VecFlow의 multi-label
AND는 두 요인이 섞여 분리가 불가능했고, RACORN-1의 "on par"보다 우리 체제에서는 상관 쪽으로 더
기운다.

### 결정

1. **selectivity 단일 변수 라우팅은 안전하지 않음을 확정하고 문서화한다.** `filter_auto_threshold`의
   도움말·레퍼런스에 "붕괴점은 selectivity가 아니라 필터 형상(상관)에 의존한다"를 명시한다.
   임계값을 조정하는 것으로는 해결되지 않는다 — 어떤 임계도 anti를 걸러내지 못한다.
2. **그래프 densification(ACORN 계열)을 채택하지 않는다.** RACORN-1이 측정한 대상이 바로 ACORN-1
   자신의 붕괴이므로, CAGRA에 과밀 그래프(`graph_degree` 상향)를 적용해도 음의 상관을 고치지 못할
   가능성이 높다. VRAM 선형 증가(우리의 최희소 자원)를 치르고도 효과가 불확실하다.
3. **런타임 탐지 + 폴백을 채택한다.** anti 실패는 "잘못된 이웃 반환"이 아니라 **"k를 채우지 못함"**
   으로 나타난다: anti 전 구간 `mean_returned` 0.03~2.02 vs 건강한 전 셀 정확히 10.00. 분리가
   넓고 예외가 없다. 3O가 k보다 현저히 적게 반환하면 **D-wedge로 폴백**한다. 필터 형상을 미리 알
   필요가 없다.
   - RACORN-1의 ASF도 같은 계열(런타임 신호 → 전환)이나, 그 신호는 순회 *내부*(방문 노드의 술어
     통과 비율)라 커널 수정을 전제한다. `mean_returned`는 **커널 밖에서** 관측되므로 cuVS를
     수정하지 않는 우리 위치에 적용 가능하다.
4. **exact 경로의 지표는 tie-robust(거리 기준)로 보고한다.** anti 대형 후보집합에서 D-wedge/
   stream_bf가 0.9885~0.9995를 보인 것은 **float32 마지막 비트 수준의 동률 교체**임을 확증했다
   (50/50 쿼리 거리 동등, 최대 차 9.54e-07 = 2⁻²⁰). exact 경로의 정확성에는 결함이 없다.

### 대안과 기각 사유

| 대안 | 기각 사유 |
|---|---|
| 임계값 재조정(절대 candidate count 등, ADR-079 액션 2) | 어떤 selectivity 임계도 anti를 못 걸러낸다 — 변수가 틀렸다 |
| CAGRA `graph_degree` 상향(ACORN-γ 근사) | RACORN-1이 ACORN-1의 붕괴를 측정. VRAM 선형 증가 대비 효과 불확실 |
| 자체 필터 순회 커널(ACORN-1/ASF 이식) | 연구급 작업. cuVS 저자들이 같은 공간(VecFlow)에 있어 중복 위험. 폴백으로 같은 정합성을 훨씬 싸게 얻는다 |
| per-label 그래프(VecFlow 방식) | 저카디널리티 known 범주형에만 통함. 임의 SQL 술어를 표적하는 우리 포지션과 불일치 |

### 유예된 대안과 재개 트리거

3번(자체 커널)은 **가치 창구가 확인되면** 재검토한다. 창구 = "exact BF가 비싸질 만큼 크면서 동시에
필터 형상이 3O에 적대적인" 구간. 현 측정 전 구간에서 D-wedge가 recall 1.0을 내므로 그 창구의
존재가 아직 확인되지 않았다. 재개 전 선행 조건:

- 클러스터 기반 anti 픽스처로 문헌과 강도를 정렬(현 `anti`는 "가장 먼 N개"로 RACORN-1·VecFlow보다
  극단적이며, 우리 0.0과 ACORN-1 0.08~0.22의 차이가 *구조 차이*인지 *픽스처 강도 차이*인지
  분리되지 않았다)
- 그 창구에서 D-wedge 폴백의 실측 비용이 수용 불가함을 보일 것

### 남는 위험

- 픽스처 강도 미분리(위)
- 데이터셋 1종·k 고정. 차원·k 축 미측정
- `mean_returned` 임계값 자체는 미정 — 구현 시 결정하며, 관측된 분리(≤2.02 vs =10.00)가 넓어 여유가
  크다

---

## ADR-084 — raw cuVS 타이밍의 조건부 보고: ADR-080 결정 2를 "금지"에서 "같은-run 앵커로만 허용"으로

**날짜**: 2026-08-05
**상태**: 결정 (#98 PR-B 구현 완료; 측정 run은 PR-D2)

**supersedes**: ADR-080 결정 2 중 "Postgres를 제외한 raw 라이브러리 타이밍은 pg_cuvs 수치가 아니므로
사용하지 않는다" 부분을 **조건부로** 대체한다. 나머지(측정 경계 = end-to-end psql 왕복, 헤드라인은
end-to-end)는 **그대로 유효**하다. 현행 SSOT는 이 ADR + `bench/cuvs_bench_backend/README.md`.

**배경**: ADR-080이 raw 타이밍을 금지한 이유는 정확했다 — 당시 유통되던 "24× / 12 s"는 Postgres의
COPY·WAL·페이지 물성화를 제외한 다른 경계의 수치였고, end-to-end 수치와 **다른 run·다른 날·다른
호스트**에서 나와 뺄 수도 나눌 수도 없었다. 금지는 그 특정 실패(이어붙이기)를 막기 위한 조치였지,
raw 수치 자체가 무의미해서가 아니었다.

그런데 #98이 닫으려는 Gap A가 정확히 그 금지의 부작용이다. `BENCHMARK.md` §1.1의 raw 커널
시간(715 µs, 2026-06 nsys)과 §2.1의 SQL 수치(5주 뒤 cuvs-bench 하네스; 현재
`docs/experiments/benchmark-archive.md`)는 호스트 동일성이
미확인이고, §2.1b 스스로 "동모델 A100 두 호스트 간 QPS ~3.5× 편차"를 기록한다. **통합 비용
(integration tax)을 말하려면 raw와 SQL이 같은 run 안에 있어야 하는데, 금지가 그것을 만들지
못하게 막고 있었다.**

**결정**:

1. **raw 타이밍은 다음 4조건을 모두 만족할 때에만 보고한다.**
   - (a) **같은 프로세스·같은 인덱스 파라미터·같은 CSV** — SQL 행과 같은 run에서 나온다.
     (`bench/cuvs_bench_backend/cuvs_engine.py`가 `PgEngine`과 동일 표면으로 같은 하네스 안에서 돈다.)
   - (b) **축 라벨 필수** — 모든 행에 `axis` 컬럼. raw 행은 `notes`에 `raw-arm=wall-clock`.
   - (c) **용도 한정** — 지연 축에서는 **통합 비용 앵커**로만, 처리량 축에서는 **라이브러리
     메커니즘**(`cuvs_batch`)으로만 인용한다.
   - (d) **축 교차 비율 금지** — 지연 축 raw ÷ 처리량 축 SQL 같은 비율은 어떤 형태로도 계산·발표하지
     않는다. 이 금지는 ADR-080의 취지를 그대로 승계한 것이다.

2. **헤드라인은 여전히 end-to-end다.** raw 수치는 헤드라인·재프레이밍·배율 승격의 재료가 아니다.
   "raw가 X µs이므로 pg_cuvs의 진짜 속도는 X다" 류의 문장은 이 ADR로도 여전히 금지된다.

3. **지연 축 `cuvs` 행 = python 디스패치 포함 host wall-clock이며 §1.1의 715 µs와는 다른 양(量)이다.**
   §1.1은 nsys 커널 시간 합이다. 따라서 이 행은 §1.1을 **대체하지 않고 병기**하며, §1.1의 커널 시간
   갱신은 별도로 nsys가 담당한다(#98 PR-E). 추가로 raw 행은 쿼리의 host→device 전송을 타이밍 창에서
   제외하므로(선례 `bench/legacy/anbench/run_cuvs.py:84-89`) **하한**이다 — 통합 비용을 과대평가하지
   않는 방향의 보수적 편향임을 명시한다.

4. **파라미터 정합이 인용의 전제다.** raw 암은 `pgcuvs_cagra`와 동일한 build grid
   (graph_degree {32,64,128}, intermediate 128 고정)와 동일한 검색 스윕(16/32/64/100/200/400)을 쓰고,
   itopk_size도 확장이 유도하는 규칙(`src/cuvs_wrapper.cu:1122-1124`: 32의 배수로 올림, 하한 64)을
   그대로 복제한다. **`build_algo`도 양 암에서 `ivf_pq`로 고정한다** — 확장의 reloption 기본값은
   `auto`(코퍼스 크기 휴리스틱으로 ivf_pq/nn_descent 중 택일, `docs/reference.md:262`)인데 raw 암은
   알고리즘을 명시하므로, `auto`를 두면 두 암이 서로 **다른 알고리즘으로 만든 그래프**를 비교하고
   있을 수 있다. 스윕 차원이 아니라 **제거되는 변인**이며, 재사용 게이트의 `expected_reloptions`도
   이 값을 요구한다(불일치 시 재빌드). 이 정합이 깨지면 두 행의 차는 통합 비용이 아니라 빌드/튜닝
   차가 되므로, 인용 자격도 함께 사라진다.

5. **raw 암은 두 번째 GPU 테넌트다.** 인덱스가 하네스 프로세스의 VRAM에 상주하므로 데몬과 공존한다.
   전 raw 행에 `nvidia-smi memory.used` 판독을 `notes`로 동반 기록해 그 사실이 CSV에서 보이게 한다.

**구현**: `bench/cuvs_bench_backend/cuvs_engine.py`(신규, cupy/cuvs lazy import → CPU에서 import 가능),
`backend.py`의 `_engine_for()` 디스패치(raw는 SQL 릴레이션 게이트 우회 — 대조할 `pg_class` 행 자체가
없다; 재사용 판정은 **프로세스 내 엔진 상태만**을 근거로 한다. 사이드카 레코드는 프로세스 재시작을
살아남지만 GPU 인덱스는 그렇지 않으므로, 레코드 단독 재사용은 사라진 인덱스에 낡은 build_time을
귀속시킨다), `sidecar.py`의 `BUILD_GRIDS["cuvs"]`, `pg_engine.DEFAULT_SWEEPS["cuvs"]`.
`cuvs_batch`(단일 디스패치 배치)는 `CuvsEngine.search_batch()`로 존재하나 오케스트레이터에 연결되지
않는다 — 처리량 축 배선은 #98 PR-C 소관.

**대안과 기각 사유**:

| 대안 | 기각 사유 |
|---|---|
| 금지 유지 (raw 미측정) | Gap A가 영구 미해결. 통합 비용을 말할 근거가 계속 없고, §1.1의 이어붙인 잔차가 그대로 남는다 |
| 별도 run·별도 CSV로 raw 측정 | 지금 문제의 원인이 정확히 그 형태다. 호스트·날짜 편차(§2.1b 3.5×)가 차이를 삼킨다 |
| raw를 처리량 축에만 허용 | 통합 비용은 지연 축 질문이다. 배치만으로는 "쿼리 1건의 SQL 비용"에 답할 수 없다 |
| §1.1을 raw wall-clock으로 갱신 | 다른 양이다. 커널 시간 자리에 wall-clock을 넣으면 §1.1이 조용히 오염된다 (PR-E nsys 소관) |

**측정 완료 (2026-08-05, #98 Stage 2 — append)**: 위 설계대로 1M 본 run이 완주했다
([`bench/results/pg_cuvsbench_98.csv`](../bench/results/pg_cuvsbench_98.csv),
`massedcompute_A100_sxm4_80G_DGX`, wiki_all_1M 1M×768). 88 지연 행 + 12 처리량 행, 전 행
`success=True`, 세그먼트 게이트 14/14 통과, conc 10행 fallback 델타 전부 0.

- **Gap A 해소치**: recall≥0.95에서 raw `cuvs` 708.3 QPS vs `pgcuvs_cagra` 580.5 QPS =
  **1.22×**, 즉 SQL 왕복 통합 비용 **0.31 ms/query**, raw 대비 처리량 82% 유지. 결정 3대로
  이 값은 지연 축 앵커로만 인용하며 §1.1의 715 µs 커널 합과 나누지 않는다(다른 量).
- **결정 5 이행 확인**: 전 raw 빌드에 `nvidia-smi` 판독 동반(델타 120–486 MB).
- **`cuvs_batch` 배선 완료**: PR-C가 처리량 축에 연결했고 이 run에서 70,990 QPS @ recall
  0.9892로 측정됐다. 처리량 축 행이므로 위 1.22×와 나누지 않는다.
- **부수 관측(이 ADR의 결정을 바꾸지 않음)**: 배치-단건 recall 발산이 1M에서 same-graph
  0.00225–0.00250으로 100k(0.00065–0.0010) 대비 확대됐고, raw `cuvs_batch`도 같은 방향
  (0.9892)이라 소재는 cuVS 커널 분기 쪽이다. 보정 게이트는 관찰-기록으로 강등됐고,
  제품 관찰은 **[#144](https://github.com/pg-cuvs/pg_cuvs/issues/144)** 로 분리 등록됐다.
  raw 암이 같은 방향을 보인다는 사실은 이 ADR의 결정 3(raw = 통합 비용 앵커)을 오히려
  뒷받침한다 — 발산이 SQL 경로 고유가 아니므로 1.22× 앵커의 해석은 영향받지 않는다.

**남는 위험**: (a) 독자가 raw 행을 "pg_cuvs의 속도"로 오독 — 축 라벨·notes·리포트 각주 3중으로 방어
하지만 인용은 통제 밖이다. (b) wall-clock 하한 편향의 크기 미정량 — H2D 전송을 포함한 변형 측정은
이번 범위 밖. (c) VRAM 이중 테넌트가 데몬 성능에 주는 영향은 미분리(로그로 관측만).

**관련**: ADR-080(대체 대상 + 나머지 유효), ADR-069(벤치 방법론), ADR-062(에코시스템 Stage 2),
#98(측정 설계 — 두 축, 축내 비교만).

## ADR-085 — RMM 초기 예약과 upstream quota를 분리하고 admission에 상한 반영

**날짜:** 2026-10-21
**상태:** 구현 — 단일 L40S 실험을 근거로 한 기본값, 다른 GPU/scale의 성능 보장은 아님
**Supersedes:** 동일 RMM PR의 초기 기본값 `0` / upstream 무상한 구성. 과거 측정 원 자료는 변경하지 않음
**현행 SSOT:** [`docs/reference.md`](../docs/reference.md#rmm-quota-and-memory-accounting), `src/cuvs_wrapper.cu`, `src/pg_cuvs_server.c`

**배경:** cuVS가 사용하는 current device resource에 pool을 설치하면 검색 workspace뿐 아니라
retained dataset, graph 적재와 빌드의 RMM 할당도 포함된다. `initial_pool_size`는 최대 크기가
아니며, 빌드가 끝나도 pool의 high-water reservation이 남는다. index별 `vram_bytes`는
retained dataset/graph 추정치이므로 이 선점분과 temporary workspace를 표현하지 않는다.

[`bench/results/index-accel-20261021/rmm-study.md`](https://github.com/pg-cuvs/pg_cuvs/blob/8688bf8b9feff9d6d7deaae6f5272deb69926a1c/bench/results/index-accel-20261021/rmm-study.md)의
L40S(sm89), wiki 1M 고정 graph, private SQL harness, 크기별 N=3 비교에서 검색 p50은
initial 512 MiB부터 평탄했다. 참조 initial 1024 MiB의 IVF-PQ 빌드는 live peak 8.797 GB와
pool high-water 16.583 GB를 보였다. 별도 upstream-quota prototype(initial 512 MiB,
maximum 50%)에서는 검색 IT512/Q10000과 gd64/igd256의 IVF-PQ·NN-descent가 모두 성공했다.
prototype의 최대 pool hold 14.435 GB에 두 번째 gd64 index의 보수적 추정 3.328 GB를 더해도
23.847 GB quota 안에 6.083 GB가 남았다. 각 peak/prototype은 N=1이며 동시 다중 index나
다른 scale을 검증한 결과는 아니다. full grid 또는 교차 엔진 배수로 승격하지 않는다.

**결정:**

1. GPU daemon은 initial 512 MiB와 GPU별 total CUDA memory의 50%를 기본값으로 한다.
   quota는 256-byte 경계로 내린다. `--rmm-pool-mb 0`은 기존 allocator 경로를 유지한다.
   CPU shim의 기본값은 0이며 실제 GPU pool 적용을 주장하지 않는다.
2. maximum은 upstream `limiting_resource_adaptor`로 강제한다. pool constructor의
   maximum은 미설정으로 두어 기존 doubling/backoff 성장 정책을 유지한다. SDK constructor에
   finite maximum을 전달하면 remaining/2 정책으로 바뀌므로 이 결정과 다른 구성이다.
3. admission은 `unused_pool + min(physical_free + async_reclaim, quota - reserved)`다.
   빈 pool에서도 들어가지 않을 index는 기존 index를 eviction하기 전에 거부한다.
   별도의 logical index-residency budget은 그대로 적용한다.
4. `SHOW cuvs.rmm_pool_mb`, `SHOW cuvs.rmm_pool_max_percent`,
   `SHOW cuvs.rmm_pool_status`로 실제 적용값과 GPU별 maximum/reserved/used bytes를 읽는다.
   SQL SET으로 allocator를 교체하지 않는다. 응답 불가·구버전은 `unavailable`이며 0으로
   오인하지 않는다. 기존 startup-settings opcode는 유지하고 상세 상태에 새 opcode를 쓴다.
5. quota는 RMM pool을 제한한다. 직접 CUDA managed/async 할당, context와 다른 process까지
   포함하는 전체 GPU memory cap은 아니다. memory pressure를 평가할 때 pool 상태,
   `pg_stat_gpu_search.vram_bytes`, `nvidia-smi memory.used`를 함께 기록한다. index eviction은
   pool 공간을 재사용 가능하게 하지만 그 선점분을 외부 CUDA 사용자에게 반환하지 않는다.

**대안:**

| 대안 | 선택하지 않은 이유 |
|---|---|
| initial 1024 MiB / 무상한 유지 | 512 MiB 이후의 지연 plateau와 빌드 high-water를 설명하지 못하고 quota를 제공하지 않음 |
| initial만 줄임 | pool 성장의 maximum이 생기지 않음 |
| pool constructor에 maximum 전달 | SDK의 growth policy가 바뀌므로 검증한 doubling 구성과 다름 |
| physical free만 admission에 사용 | 재사용 가능한 pool 공간을 놓치거나 quota 밖의 physical free를 성장 가능량으로 잘못 셈 |
| pool reservation을 모든 index의 vram_bytes에 분배 | pool은 index 수명과 별개인 process 자원이며 workspace까지 공유하므로 중복·오귀속 가능 |

**검증 경계:** quota 정렬·overflow·재사용·남은 quota 계산은 CPU unit, 적용 상태와 readonly 및
미접속 처리는 SQL regression으로 확인한다. 실제 allocator 동작은 native CUDA build와 별도
GPU smoke가 필요하다. 과거 FD snapshot 측정과 새 quota/status 구현의 검증 기록을 구분한다.

## ADR-086 — CAGRA 입장 예약에 빌드 scratch를 넣고, 입장 뒤 OOM은 축출 없이 사유별 오류로 끝낸다 (I3-A 부분)

**상태:** 채택(I3 세트, 2026-11-03 PLAN CONFIRMED). supersedes: ADR-070 Bug #3의
evict-to-fit(빌드 OOM마다 LRU 축출 후 재시도). 현행 SSOT: `docs/reference.md`
"RMM quota and memory accounting"·"Admission rejections and recovery",
`src/cuvs_admission_contract.h`. 회수·캐시·차단기(I3-B), hnsw 경로(I3-C),
managed large_workspace(I4, ADR-088)는 각 PR이 이 ADR에 덧붙인다.

**맥락:** 입장 심사의 `needed`가 최종 상주량만 세어 입장은 통과하고 빌드가 OOM했다.
OOM마다 상주 인덱스를 축출하는 재시도는 상주 검색 지연을 흔들고, 축출하고도 실패할 수
있었다. 사용자에게 보인 오류는 `BUILD failed (status 2)`와 journal 안내뿐이었다.

**결정:**

1. CAGRA 단건·병렬·샤드 빌드의 입장, 예약, 해제, GPU 선택은
   `N = final + ceil(final × ρ / 1000)`을 쓰고 상주 회계는 `final`을 쓴다.
   `final = n × (4 × ld + 4 × gd)`, `ld = 4 × ceil(dim / 4)`. ρ는
   `--rmm-scratch-permille`(0~100000, 임시값이며 `Q1-DERIVED.json`이 정한 값으로
   H_M에서 교체). 곱셈·덧셈은 포화하며 포화값은 어떤 예산에도 입장되지 않는다.
2. 입장 뒤 OOM은 상주 인덱스를 내리지 않고 status 2와 OOM 페이로드로 끝낸다.
   재시도 루프를 지운다. `[build_oom] action=fail_no_evict`.
3. 거부는 사유 코드(AR0~AR7, OOM, ATT)와 수치를 `err_out`(512 B 텍스트, 후보 최대 3개)으로
   싣고, 백엔드가 SQLSTATE 54000(영구 AR0)/53200(일시)/53400(AR6), DETAIL, 호출자 권한별
   HINT로 낸다. 같은 백엔드의 마지막 거부는 `pg_cuvs_last_rejection()`이 jsonb로 돌려준다.
   ADR-081 핸드셰이크는 5로 한 번 오른다.
4. IVF-PQ AM과 샤드 빌드의 입장 거부도 같은 체계다(IVF-PQ 거부의 SQLSTATE가 XX000에서
   54000/53200으로 바뀐다). 입장 뒤 IVF-PQ 실패와 비입장 실패는 XX000을 유지한다.

**대안:**

| 대안 | 선택하지 않은 이유 |
|---|---|
| evict-to-fit 유지 | 빌드가 공유 캐시를 밀어내 검색 지연을 흔들고, 축출해도 실패할 수 있음(I2-G G2) |
| 입장 식에 scratch 없이 OOM만 오류화 | 입장 통과 뒤 실패가 그대로 남음 |
| 모든 거부를 53200 하나로 | 연결 풀·ORM이 영구 초과(AR0)를 헛되이 재시도함 |

**검증 경계:** 추정식·코덱·문구·IPC 필드는 CPU 단위 시험과 변이(헤더·코덱·문구·IPC 37건
RED), 데몬·백엔드 경로는 CPU shim의 Tier-1과 fault 묶음(build_oom, build_multi_oom,
build_oom_evict_to_fit: 축출이 일어나면 RED)으로 확인한다. ρ의 값과 실제 GPU의 입장 뒤
OOM 빈도는 GPU 검증(Q) 대상이다. wrapper 쪽 항목(dim%4 정렬 stride로 dataset 1벌,
dataset 부착 확인 ATT)은 CUDA 빌드가 필요해 이 결정의 첫 구현에 들어 있지 않다.

## ADR-089 — CAGRA 빌드가 풀의 남은 자리에 N_m과 headroom을 담지 못하면 빌드 전에 거부한다 (AR8)

**상태:** 채택(I3-A 블록, conch 44041bb7, 2026-11-06; 판정식은 설계 개정 40c33a3b의
소유자 결정). 개정 2026-11-09(사용자 설계 결정, GPU run 20261108-q-02 QE 뒤): 풀 부족을
AR8로 거부하기 전에 빌드 축출 평가(make_room)에 먼저 넘긴다. 판정식·메시지는 그대로다.
supersedes: 없음. ADR-086의 "거부는 아무것도 축출하지 않는다"와 ADR-088의
large_workspace 규칙(lw_ub, AR6/AR7)을 넓힌다. 구현 기준 커밋: `ysys143/integ-ce2a5a4`
(ce2a5a4a15ac754f157719916c895f8e8c23b025) 위의 `ysys143/i3a-ar8`. 현행 SSOT:
`docs/reference.md` "RMM quota and memory accounting"·"Admission rejections and
recovery"·"Daemon CLI flags", `src/cuvs_admission_contract.h`(판정식). 설계 메모:
ADMISSION-HEADROOM-DESIGN.md (i4, 2026-11-06, sha256 40c33a3b; 첫 판 f4c97fc2를 대체).

**맥락:** 입장 심사는 빌드 요청(`N_m`)만 풀 quota와 비교하고, 풀에 이미 상주한 바이트와
다른 빌드의 예약을 더해 quota와 비교하지 않았다. Q6 조건(n 999000, dim 768, gd 32, ρ 0,
quota 6,807,502,080 B)에서 `N_m` = 3,196,800,000 B이고 상주 A_res의 `pool_used` =
3,196,800,000 B다. 요청만 보면 quota의 47%라 통과했고, 빌드는 quota 경계에서
cuVS/RAFT/RMM의 OOM unwind에 들어갔으며 힙 손상은 그 unwind 안에서 생긴다. 방어는 unwind에
들어가지 않는 것이다. 첫 판(f4c97fc2)은 `lw_ub`를 풀 규칙에 넣었으나, managed
large_workspace는 `LwManagedResource`가 `managed_memory_resource`를 직접 감싸므로
(`cuvs_wrapper.cu:256-282`) 풀 `used_bytes`에 들어가지 않는다. 그 항은 빠졌다.

**결정:**

1. 새 사유 AR8(AR7 다음, SQLSTATE 53200). `ensure_vram()`의 BUILD_CAGRA 블록에서
   AR0 → AR1 → AR2 → AR6/AR7 → 축출 평가(make_room) → AR3/AR4/AR5/**AR8** → 축출 뒤 풀
   재확인(**AR8**) 순서로 판정한다(2026-11-09 개정 전에는 AR8이 AR6/AR7과 축출보다 앞이었다).
   풀 부족분 = `pending + pool_used + N_m + headroom - quota`(quota > 0일 때)이고, 0보다 크면
   - 축출은 상주 풀 바이트만 돌려주므로 부족분이 `pool_used`보다 크면 축출 없이 AR8이다.
   - 입장 밖의 풀 할당기가 그 장치에서 활성이면 축출 없이 AR8이다(SR-B1, 2026-11-09 추가).
     활성은 `g_pending_rmm_build_vram`·`g_lw_pending`이 0이 아니거나(입장한 CAGRA 빌드),
     `g_unlocked_gpu_jobs`가 0이 아니거나(lock-free GPU 작업), 그 장치 항목에 `inflight > 0`이
     있는 경우다. 이들은 `g_index_mutex` 밖에서 풀을 키울 수 있어, 축출 뒤 재확인의 AR8이
     축출 부족을 뜻하지 않게 되고 헛된 축출(ADR-086 위반)이 된다. 같은 규칙을 REINDEX
     self-replace의 AR8 경로에 둔 것이 `ysys143/i3a-self-replace` 6eb0009(SR-B1)이다.
     부족분 산식 `cuvs_admission_pool_shortfall`은 같은 브랜치 bcc30f1의
     `cuvs_admission_pool_short`와 같다(같은 포화 합, 같은 항 순서, `quota == 0`이면 0).
   - 아니면 부족분을 논리 예산·물리 여유 부족분과 함께 make_room의 사전 합산 선택에 넘긴다
     (목표는 셋 중 최대). scope가 허용하는 상주를 내리고 입장하거나, scope 집합으로는 모자라고
     EV-1만 적용한 집합이면 충분하면 AR5(아무것도 내리지 않는다), 그 집합으로도 풀 부족분을
     못 채우면 AR8(아무것도 내리지 않는다)이다.
   - 축출 뒤 풀을 다시 읽어(내린 항목의 등록 바이트와 돌아온 풀 바이트가 다를 수 있다)
     여전히 `pending + pool_used + N_m + headroom > quota`이면 AR8이다.
   - `pending = g_pending_rmm_build_vram + g_lw_pending`(입장했고 끝나지 않은 빌드의 `N_m`과
     `lw_ub`). `lw_ub` 부분은 풀 메모리가 아니지만, workspace 단계에 있는 빌드가 이미 풀
     예약을 다 쓴 경우(혼합)를 막기 위해 센다.
   - `pool_used`는 AR6/AR7이 읽는 같은 축출 전 `cuvs_rmm_pool_stats` 관측의 `used_bytes`다.
     축출 뒤 재확인과 REINDEX self-replace 재평가는 풀을 다시 읽는다.
   - `headroom = permille == 0 ? 0 : max(256 MiB, ceil(N_m × permille / 1000))`, `N_m`에만 건다.
   - 이 빌드의 `lw_ub`는 항이 아니다(AR6/AR7에만 남는다). 합은 포화한다.
2. 거부는 예약하지 않는다. `[release]`·`[build_oom]` 줄이 없다. 축출 전 거부(AR8, AR5)는
   아무것도 내리지 않는다. 축출 뒤 재확인의 AR8만 이미 내린 상주를 되돌리지 않는다(다음 질의가
   재적재한다, `[admit] evicted >= 1`). REINDEX self-replace는 AR8을 재시도하지 않는다.
3. 노브 `--rmm-build-headroom-permille`(0~100000, 기본 150, `--managed-lw-margin-permille`과
   같은 엄격 파서 계열). 0은 headroom만 없애고 용량 검사는 남긴다. 바닥 256 MiB는 상수다.
4. 표면: err_out `AR8 n q p d o`(n = `N_m`, p = pending, d = headroom MiB, o = pool used MiB,
   축출 뒤 AR8이면 다시 읽은 값;
   d와 o는 새 키로 i 뒤에 붙는다), DETAIL `need <N_m> MiB + headroom <h> MiB > pool quota
   <q> MiB (pending <p> MiB, pool used <u> MiB)`, HINT는 인덱스 크기·`graph_degree`
   (`ALTER INDEX … SET (graph_degree = …)`)와 `--rmm-pool-max-percent`만 말한다(축출·unpin
   안내 없음). `pg_cuvs_last_rejection()`의 `headroom_mib`·`pool_used_mib`. `[admit]`은
   `mono_us` 뒤에 `pool_need`(= `needed`), `headroom`, `pool_quota`, `pending`을 덧붙인다
   (41 → 45 필드, 앞 41개 순서 그대로; AR8의 `pool_used`는 기존 `pool_used` 필드). I3-E 관측은
   AR8도 센다(`rejects_ar8`, `rejects_no_gpu.ar8`, pool status v3).
5. 샤드 빌드(BUILD_SHARD)와 수동 경로는 바꾸지 않는다. 샤드 빌드의 같은 검사는 별도 이슈다.
   AR0~AR7의 코드·문구는 바꾸지 않는다. `make_room` 자체는 바꾸지 않고, 호출부가 축출 목표에
   풀 부족분을 더한다(2026-11-09 개정).

**병합 시점의 동작 변화:** 기본값 150은 병합하는 순간 동작을 바꾼다. Q6 조건은
`pool_used + N_m + headroom` = 3,196,800,000 + 3,196,800,000 + 479,520,000 =
6,873,120,000 B(quota의 101.0%)로 AR8 거부된다. 이전에는 입장되던(그리고 unwind에 들어가던)
빌드다. 기본값은 일부러 선 바로 위에 둔다(설계 메모: 의도적으로 보수적인 기본값을 두지
않는다): permille 100에서 Q6은 98.6%로 **입장**된다. 설계 메모의 추정으로 A_res가 상주할 때
이 quota에서 입장되는 최대 행 수는 150에서 약 977,000행, headroom 없이 약 999,000행이다(GPU
검증 A2 대상).

**headroom 0은 Q6의 문을 닫지 않는다:** `--rmm-build-headroom-permille 0`(용량만)에서 Q6은
`pool_used + N_m` = 6,393,600,000 B(93.9%)로 **입장**되고, OOM 경로에 다시 닿을 수 있다.
노브 0에서도 Q6을 거부하려면 다른 바닥이 필요하다(예: 풀이 `lw_ub` 이상을 비워 두게 하는
규칙). 이것은 소유자에게 남긴 **별도의 열린 결정**이며 이 ADR이 정하지 않는다.

**열린 결정(self-replace):** REINDEX로 상주 중인 index를 다시 만들 때 그 index의 현재 사본이
`pool_used`에 잡혀 AR8로 거부될 수 있고, self-replace는 AR8을 재시도하지 않는다. 이 경우
`self_res`(교체될 옛 사본)를 AR8 비교에서 뺄지는 소유자에게 남긴 열린 결정이다(conch 6f0bb6fa:
이번 변경은 보수적 거부를 유지하고, HINT가 옛 사본이 pool used에 포함됨을 알린다). 2026-11-09
개정 뒤에도 같다: 풀이 부족한 빌드는 사유가 AR5·AR3·AR4여도 self-replace하지 않는다(그 판정의
부족분에는 풀 항이 없어, 옛 사본을 내려도 충분하다는 근거가 없기 때문이다). 그런 AR5는 회수가
풀을 겨누지 않으므로 err_out `r`을 0으로 둔다(대기 힌트 없음).

**후속 기록(코드 아님):** 처음 판에서 `make_room`의 축출 목표는 `N_m`뿐(논리 예산·물리 여유
부족분)이었고, 풀이 모자라면 AR8이 축출 전에 거부해 풀 부족을 축출로 푸는 경로가 없었다(run
20261108-q-02 QE에서 QE-1a·QE-1c가 AR5 대신 AR8로 끝났다). 2026-11-09 개정으로 축출 목표가
`max(논리 예산 부족, 물리 부족, 풀 부족분)`이 되어, headroom을 포함한 풀 부족분을 scope가
허용하는 축출로 메울 수 있다. 논리 예산·물리 여유 쪽 목표는 여전히 `N_m` 기준이다(b1의
나머지는 이 개정 밖이다).

**대안:**

| 대안 | 선택하지 않은 이유 |
|---|---|
| 첫 판: `pending + (N_m + lw_ub) + headroom > quota` | `lw_ub`는 풀 메모리가 아니다(`cuvs_wrapper.cu:256-282`); 상주 `pool_used`를 빠뜨려 Q6의 실제 원인을 보지 못했다 |
| 용량만(`pending + pool_used + N_m > quota`) | Q6을 93.9%로 입장시켜 문이 열린 채 남는다. permille 0으로 여전히 쓸 수 있다 |
| headroom을 `N_m + lw_ub`에 건다 | 풀 경계의 여유는 풀에 들어가는 `N_m`에 대한 것이다 |
| AR6의 뜻을 넓혀 재사용 | AR6은 "spill할 것이고 overcommit이 꺼져 있다"는 다른 진술이다 |
| headroom을 고정 상수로 | UC 원칙(자동 동작마다 노브) |
| ρ(`--rmm-scratch-permille`)를 올려 대신 | ρ는 final에 비례하는 풀 안 scratch다. 둘은 독립이며 둘 다 남는다 |

**검증 경계:** 판정식·코덱·문구는 CPU 단위 시험(Q6 150/100/0, 설계의 동시성 예, 각 항의
==/+1 경계, quota 0, AR0~AR7 문구 고정)과 변이, 데몬 경로는 Linux CPU shim의
`test-ar8-daemon`(실제 `ensure_vram`; `pool_used`는 RMM 통계 fixture(상주 바이트를 더하는
모드 포함), 두 빌드 동시 입장, AR1 → AR6 → 풀 부족 축출 평가 순서, 적격 상주 축출 뒤 입장,
scope none과 뜨거운 `idle:0`의 AR5, 축출로 못 채우는 부족분과 `pool_used` 초과 부족분의 무축출
AR8, 축출 뒤 재확인 AR8, 거부 시 예약 없음, err_out, `[admit]` 필드, 노브 파싱)으로 확인한다.
실제 GPU에서 Q6 조건이 코어 없이 AR8로 끝나는지와 경계(A1~A5)는 GPU 검증 대상이며 이
커밋들에서 돌리지 않았다. 이 방어는 upstream의 unwind 중 힙 손상을 고치지 않는다.

---

## ADR-090 — pg_cuvs_hnsw: 도달 불가 행을 서술자와 장부로 보증한다 (#203)

**상태:** 채택(사용자 결정 2026-11: 서술자와 장부의 설계 채택, 이전 인덱스는 근사로 유지, "V+D승인"(2026-11-16), 보증 문장 확정,
자동 재인증 기본값 확인). 구현 기준 커밋: 이 브랜치. supersedes: 없음
(#203 진단 기능인 build connectivity snapshot과 `cuvs.hnsw_exact_scan`은 그대로 두고 그 위에 얹는다).
현행 SSOT: `docs/reference.md` "Cover guarantee for pg_cuvs_hnsw (#203, extension 0.9.3)",
`ARCHITECTURE.md` 9.1, 운영은 `docs/playbooks/release-upgrade.md`·`rollback-and-cleanup.md`.

**맥락:** 군집이 강한 표에서 pgvector HNSW 그래프(CAGRA 변환 그래프 포함)에 진입점에서 닿지 않는 행이
생기면 ANN 검색이 그 행을 반환하지 못한다(#203: 재현율이 0에 가까워짐). 빌드 뒤 삽입이 기존 행을 새로
끊을 수도 있다(측정: 같은 규모에서 m=16 0.24~0.29%, 제품 m=32 0.0027%). pgvector의 삽입·VACUUM 코드는
바꿀 수 없다.
(2026-11-18 정정: 위 수치는 군집이 약한 표(무작위 96차원)의 값이다. 군집이 강한 표(8차원 50군집 잡음 0.05, m=32, 삽입 세션 4개)에서는
6회 측정에서 제품이 원 행 20,000개 가운데 0~278행(0~1.4%), 같은 표를 pgvector로만 잰 값이 2~136행(삽입 15,000건)과 14~296행(44,000건)이며
두 범위는 겹친다. 조건과 근거: `docs/reference.md` 측정 절.)

**결정:**

1. 새 인덱스는 메타페이지의 빈 공간에 **cover 서술자**(상태 OFF/CERTIFIED/LOST, 세대, 그래프 epoch, 장부 머리·꼬리)를, 그래프 체인 밖의
   페이지에 **장부**(BASE: 걷기가 못 닿은 행, KEYS: 인증 뒤 삽입마다 키 하나)를 둔다. pgvector 접두 바이트는 바꾸지 않는다.
2. 읽기: CERTIFIED면 ANN 답과 장부 키 전부를 합쳐 중복을 없애고 정확 거리로 순위를 매긴다(키가 없으면 그래프 그대로).
   LOST·UNTRUSTED·장부 불량이면 힙 정확 순위와 NOTICE. 서술자 없는(LEGACY)·OFF는 옛 동작.
3. 쓰기: 삽입 감싸기가 cover 잠금(공유)을 쥐고 장부 키를 WAL에 먼저 쓴 뒤 pgvector 삽입을 위임한다. VACUUM은 그래프를 고치기
   전에 CERTIFIED를 LOST로 내리고 정리 단계에서 재인증한다.
4. 재인증: 1단계 독점 cover 잠금(대기열 진입, 삽입이 정지한 순간이 "인증 시점") -> 2단계 잠금 없이 걷기와 새 체인 쓰기 ->
   3단계 CAS와 한 번의 WAL 게시. 걷기 중 삽입은 이월 키로 덮는다.
5. 자동 재인증: 인증 뒤 키가 인증이 덮은 행 수의 5%를 넘으면 삽입이 공유 메모리 요청 표에 요청을 남기고 백그라운드 워커가 재인증한다
   (인덱스당 워커 1개, 서버 전체 기본 2개, 일을 못 한 워커 뒤 10초 간격). 기본값 on. 시간 기준 계기: 영구 워커(sweeper)가 주기마다 모든 데이터베이스의 인덱스를 훑어
   '인증 뒤 키가 1개 이상이고 인증이 시작된 지 `cuvs.cover_recertify_max_age`(기본 300초, 사용자 결정 2026-11-17, 확인 주기 30초) 지난' 인덱스를 같은 요청 표로 재인증하게 한다(키 0인 인덱스는 걷지 않음,
   재시작 뒤에도, 접속된 적 없는 데이터베이스에도 성립). 삽입이 5%에 못 미친 채 멈추면 끊긴 행이 기한 없이 남는 것을 막는 사용자 요구(2026-11-17)에서 나왔다.
6. 계획 없는 되돌림과 업그레이드: V+D 결정. 옛 라이브러리가 새 포맷 인덱스에 쓰지 못하게 열리지 않게 하고, 유일한 비상 조치는
   라이브러리가 제공하는 `pg_cuvs_cover_breakglass()`이며 표지가 있는 동안 새 라이브러리는 CERTIFIED를 LOST로 읽는다.

**보증 문장(사용자 확정, 2026-11-16 결정 파일 `203-certified-guarantee-narrowed`):** 인증 시점에 구조적으로 끊겨 있던 행과 그 뒤 삽입한 모든 행은 반드시 검색 후보에 든다.
인증 뒤 삽입이 새로 끊은 기존 행은 다음 재인증까지 보증 밖이며 pgvector와 같은 수준이다. 재인증은 삽입이 5%를 넘으면 백그라운드에서 자동으로 돈다. "인증 시점"은 재인증 1단계 시작
시점이다(걷기는 스냅숏이 아니어서 걷는 동안의 삽입은 인증 뒤 삽입이다. 실측: 걷기 뒤 게시 전 삽입이 기존 행을 끊는 경우가 높은 노출
그래프(m=4)에서 흔하고 새 행 누락은 0).

**이 결정이 하지 않는 것:** #203을 완전히 해결하지 않는다. 도달 가능한 행의 재현율은 유한 ef 근사 그대로다. RLS·보안 장벽·표현식·부분 인덱스는
서술자가 있는 인덱스에서 오류로 막지 않고 답한다(2026-11-19 결정: 호출자 세션에서 소유자 권한으로 전환하지 않는다). 일반 열 인덱스는 RLS 유무와 무관하게 병합·힙 정확
순위로 답한다. 식·조건 인덱스는 호출자 권한으로 식과 조건을 평가하고, RLS·장벽이 있는 문장에서는 계획 시점에 그 인덱스를 고르지 않아 PostgreSQL의 순차 스캔 + 정렬이
답한다. 조건은 질의가 쓴 것이 아니라 플래너가 함의로 고른 것이므로 조건의 함수·연산자·타입이 모두 시스템이 만든 것(OID가 FirstNormalObjectId 미만)일 때만 스캔이 평가하고, 그렇지 않은 조건을 가진 서술자 인덱스는 상태와 무관하게 계획이 고르지 않아 PostgreSQL의 순차 스캔 + 정렬이 답한다. 식 인덱스의 식은 ORDER BY에 질의가 쓴 식과 같아야 경로가 생기므로 읽는 역할의 권한으로 평가한다. 오류가 남는 곳은 계획 뒤에도 그 경로가 남은 경우와 문장을 알 수 없는 스캔(실행기 훅 세 곳 ExecutorStart·Run·Finish가 문장을 기억한다)뿐이다. 병합 모드에서 정책이 후보 일부를 숨기면 LIMIT보다 적은 행이 나오며(pgvector와 같은 수준), LIMIT을 채우는 것은 힙 정확 순위다. 이전에 만든 인덱스(LEGACY)는 근사를 유지한다. 이 ADR의 번호(090·091)는 #204 PR 트리의 ADR과 겹치므로
두 트리를 합칠 때 번호를 다시 배정한다.

**대안:**

| 대안 | 선택하지 않은 이유 |
|---|---|
| pgvector 삽입·삭제를 고쳐 연결을 보장 | 외부 코드. 설치된 pgvector 버전마다 달라 보증할 수 없다 |
| 항상 힙 정확 스캔(`cuvs.hnsw_exact_scan`) | 질의마다 힙 전체. 대규모에서 지연이 인덱스를 없앤다(실측: 1,000,000 x 96 정확 스캔 284 ms, 그래프 스캔은 100,000 행에서 약 2 ms) |
| 질의 때 도달성 검사 | 질의마다 그래프 걷기. 재인증을 읽기 경로로 옮길 뿐이다 |
| 삽입을 장부에만 쌓고 합치기 때 재빌드(MergeTree형) | 인증 뒤 끊김은 없애지만 합치기가 분 단위 재빌드와 GPU를 요구하고 롤백 노출이 장부 전체로 커진다. 별도 타당성 분석. 0.9.3 이후 이행 가능(현행 포맷이 불변식을 만족), 이번 범위 밖 |
| 재인증 주기를 autovacuum에만 맡김 | 삽입 전용 표는 행 수 20%까지 읽기가 느린 채로 간다(재인증 뒤 장부 키 0일 때 대비 읽기 8.95배 사례) |

**검증 경계:** CPU PostgreSQL 16.15 + pgvector 0.8.7에서 `test/unit/test_cover_*_pg.py`(삽입·스캔·빌드·재인증·VACUUM·장부 손상·비상 롤백·한계·자동 재인증),
`test_downgrade_pg.py`, `test_rollback_hazards_pg.py`와 순수 C 단위 시험·변이 러너로 확인했다. 독립 리뷰에서 보증 위반 0. GPU 빌드 인덱스(행이 있는 표), 100만 행
이상과 768차원 읽기 지연, 차가운 캐시, 군집 데이터에서의 끊김 노출, 여러 데이터베이스 동시 요청은 확인하지 않았다.

**개정(2026-11-22, 사용자 결정 2026-11-21 "pgvector와 같은 수준에 회복 수단을 더한다"):** 보증 문장의 "그 뒤 삽입한 모든 행"을 물린다.
삽입한 행은 삽입 직후 자기 벡터로 실제 검색해 확인하고(`cuvs.cover_verify_inserts`, 이 개정부터 기본으로 켬), 찾은 행은 그때 닿았으므로
장부에 넣지 않고 못 찾은 행만 넣는다. 개정한 보증 문장: 인증 시점에 구조적으로 끊겨 있던 행과, 그 뒤 삽입 때 검색이 찾지 못한 행은 반드시
검색 후보에 든다. 인증 때나 삽입 확인 때 닿았던 행을 그 뒤 삽입이나 `VACUUM`의 그래프 수선이 끊으면 다음 재인증까지 보증 밖이며 pgvector와
같은 수준이다. 끄면 인증 뒤 삽입한 모든 행에 키를 쓰는 이전 동작이다(`SUSET`).
켬과 끔과 pgvector 자체 삽입은 같은 900,000행 인덱스에서 번갈아 잰 삽입 지연이 구별되지 않았다(1연결 p50 4.3~5.6 ms, 8연결 8.9~13.5 ms;
A100 한 대, PGDATA는 가상 디스크, `perf` 미측정).

이 보증은 검색이 pgvector처럼 위층을 내려와 층 0을 걷는다는 것에 기댄다. 0.9.3 전의 `mode = 'nsw'` 빌드는 위층이 없어, 그 뒤 다른 분포의 행을
넣으면 상태가 `certified`인 채로 빌드한 행을 찾지 못한다(측정: 100,000행에 다른 분포 2,000행을 넣은 뒤 표본 질의 60개 가운데 59개가 가장 가까운
10행을 모두 놓침). 위층이 있는 빌드에서는 같은 삽입 뒤에도 놓침이 0이었다(600행 가운데 0, 상태 `certified`). 그런 인덱스는
`pg_cuvs_hnsw_layer_status()`가 가리키고 `REINDEX INDEX`가 위층과 함께 다시 만든다. 위층을 만드는 수정이 이 보증의 전제이고,
회귀 시험 `cover_insert_shift`(GPU)가 이것을 묶는다.

## ADR-091 — CAGRA 빌드 승인을 kNN 알고리즘별 실측 경계로 바꾸고, 풀 quota 기본값을 90%로 올린다

**상태:** 채택(2026-12-02, 다중 GPU 개선 브리프 1단계 "VRAM 승인 모델", conch 전달). supersedes: ADR-086의
기본 scratch 모델(모든 CAGRA 빌드에 `ceil(final × ρ / 1000)`만 쓰던 것)과 ADR-085의 풀 quota 기본값 50%. ρ 기본값
9593과 AR8(ADR-089)의 판정식·headroom은 그대로다. 현행 SSOT: `src/cuvs_admission_contract.h`
(`cuvs_admission_cagra_build_needed_bytes`, `cuvs_admission_resolve_auto_knn`), `docs/reference.md`
"RMM quota and memory accounting"·"Daemon CLI flags". 측정 기록: 문서 저장소 `bench-prep/mgpu-scaling-20261201/`
(`RESULTS.md`, `results/admission_sweep.jsonl`).

**맥락:**

- ADR-086의 기본값 ρ = 9593은 Q1(A100-SXM4-80GB 한 대, n = 999,000, `auto`)에서 정했고, 승인 값을 `final`의
  10.6배로 만든다. 2026-12-01 다중 GPU 측정에서 기본 설정은 10M × 768 빌드를 GPU 한 장에서 AR0(54000)로 거절했다.
  한도를 행당 요구량으로 나누면 기본 768차원 CAGRA는 약 120만 행까지만 승인된다(계산).
- 단일 A100 80GB PCIe(stock cuVS 26.04.00, `--cagra-build-overflow managed`, 측정 플래그 풀 95%·ρ 0·headroom 0)에서
  빌드 한 번의 RMM 풀 사용 최고치(`[build_peak] peak_used`)를 53번 쟀다. 범위는 10k–15M행, 128·384·768·1536차원,
  `graph_degree` 32–128, `intermediate_graph_degree` 32–1024다. 8 GPU 서버(같은 GPU, `error` 정책)의 샤드 최고치 7개를
  더했다.
- IVF-PQ kNN 빌드의 scratch(`peak − final`)는 n에 대해 오목했다. 약 250k행까지는 행에 비례해 늘었고(768차원, igd 128:
  10k 0.64 GB, 100k 3.2–3.4 GB; igd 1024의 100k는 6.5 GB), 차원의 영향은 작았다(100k: 128차원 2.75 GB, 1536차원
  3.8 GB). 그래서 ρ 항은 작은 n과 작은 차원에서 모자랐다(100k × 128: 예약 0.74 GB). 약 1M행부터는 `final`과 무관한
  6–12.5 GB의 작업 공간이었고, ρ 항은 이 구간의 모든 빌드를 과대 추정했다.
- NN-descent의 scratch는 행에 비례했다. `auto`가 NN-descent를 고르면 행당 `2 × ld + 408` B, 명시한 `nn_descent`는
  `2 × ld + 24` B였다(128·768차원). cuVS 26.04는 `auto`일 때 NN-descent의 첫 버퍼가 할당되기만 하면 NN-descent를
  고른다(`nn_descent::has_enough_device_memory`). 측정 플래그에서 10M × 768 `auto` 빌드는 GPU 메모리 81,155 MiB를 채운
  채 25분 넘게 끝나지 않아 취소했다. 같은 행을 IVF-PQ는 73초에 빌드했다.
- 풀 quota 50%(42.9 GB)에서 ρ를 0으로 둔 10M × 768 IVF-PQ 빌드는 풀 사용 35.6 GB에서 OOM으로 중단됐다. 같은 빌드의
  풀 95% 최고치는 41.0 GB였다.
- 20M × 768은 측정 플래그에서도 managed large_workspace 추정(75,195 MiB)이 호스트 메모리 한도를 넘어 거절됐다(AR7).

**결정:**

1. 승인 값. `C3 = final + ceil(final × ρ / 1000)`(ADR-086), `cap_ivf = final + ceil(final × 200 / 1000) + 12 GiB`
   (`--rmm-scratch-cap-permille`, `--rmm-scratch-cap-mb`)일 때:
   - `ivf_pq`: `N = min(cap_ivf, max(C3, final + 1 GiB + n × 64 KiB))`. 하한은 작은 n의 행당 증가를, 상한은 큰 n의
     작업 공간을 덮는다. C3가 둘 사이에 있으면 C3를 쓴다(고차원의 작은 빌드).
   - `nn_descent`: `N = min(C3, final + ceil(n × (2 × ld + 512) × 1.35) + 1 GiB)`. 1 GiB는 작은 빌드에서 이 상한을
     C3보다 크게 만들어 작은 빌드의 승인 값을 바꾸지 않는다.
   - `auto`: `N = min(C3, max(cap_ivf, nn_descent 상한))`. 빌드 전에는 cuVS의 선택을 알 수 없다. 작은 `auto`는 C3를
     그대로 쓰며, 측정한 NN-descent 최고치는 C3의 15–18%였다.
   - ρ = 0이면 `N = final`(모델을 끄는 운영자 설정)이다.
2. `auto` 해석: `final` + NN-descent 상한 + 정렬 large workspace 추정(`L_shape × margin`)이 쓸 수 있는 GPU의 승인 한도
   (`min(논리 예산, 풀 quota)`) 가운데 최댓값을 넘으면, 데몬이 빌드 전에 `auto`를 IVF-PQ로 해석한다. 매개변수는 cuVS
   자신의 `auto` fallback과 같은 `ivf_pq_params(shape, metric)`이다. 승인, 로그(`algo=auto>ivf_pq`), 빌드 호출이 같은
   값을 쓴다. 명시한 `nn_descent`와 `ivf_pq`는 바꾸지 않는다. 압축은 자체 IVF-PQ 재시도가 있어 `auto` 값으로 승인만 한다.
3. 풀 quota 기본값은 90%다. 기본 논리 예산(전체의 90%)과 같아 한 한도가 승인을 지배한다. `infra/brev/bootstrap.sh`가
   쓰는 유닛과 `Makefile`의 기본값도 90으로 바꾼다.
4. page-format BF claim(`page_bf_claim_locked`)은 빌드가 아니므로 ρ 항을 그대로 쓴다.

**검증:** 모든 측정 점은 `test/unit/admission_measured_peaks.inc`에 있고, `test_cap_defaults_cover_measured_peaks`가
기본값에서 `peak ≤ 0.9 × N`을 검사한다. 구간별 `peak / N`:

| 구간 | 점 | n | dim | 새 N | 이전 N(C3) |
|---|---:|---|---|---|---|
| `ivf_pq`, n ≤ 250k | 18 | 10,000–250,000 | 128, 384, 768, 1536 | 0.129–0.857 | 0.303–3.473 |
| `ivf_pq`, n ≥ 500k | 22 | 500,000–15,000,000 | 128, 384, 768, 1536 | 0.474–0.868 | 0.104–0.805 |
| `auto`(NN-descent 선택) | 9 | 10,000–5,000,000 | 128, 768 | 0.150–0.802 | 0.150–0.176 |
| `nn_descent` | 4 | 999,000–5,000,000 | 768 | 0.682–0.775 | 0.139 |
| 8 GPU 서버 샤드, `ivf_pq`, `error` | 7 | 1,250,000–15,000,000 | 768 | 0.626–0.845 | 0.111–0.254 |

새 모델의 최댓값은 1536차원 5M `ivf_pq`의 0.868이다. 이전 모델에서는 60개 가운데 11개가 1을 넘었고 모두 n ≤ 250k의
`ivf_pq`였다. 기본값의 `graph_degree` 64 승인 최대는 A100 80GB(CUDA 메모리 81,155 MiB)에서 768차원 약 1,340만 행,
1536차원 약 700만 행이다(계산).

수용 기준은 브리프의 예시를 그대로 쓴다. 결과를 보기 전에 따로 선언하지 않았으므로, 측정 뒤에 기준을 고르지 않았다는
것을 이 문장으로 밝힌다.

1. 10M × 768 gd64가 기본값으로 80 GiB GPU 한 장에 승인되고 OOM 없이 빌드된다: 단위 시험
   `test_defaults_admit_10m_on_a100_80gb`. GPU 칸(기본 플래그, 같은 A100 80GB PCIe): 10M `auto`는 `auto>ivf_pq`로
   승인되어 76.0초에 빌드됐고(`peak / N` 0.791), 10M `ivf_pq`는 73.7초에 빌드됐다(0.775).
2. 측정한 최대 단일 GPU 크기가 기본값으로 승인된다: 2026-12-01 측정의 최대는 10M(1과 같다). 이 스윕은 측정 플래그로
   15M을 빌드했지만, 기본값에서는 거절된다. GPU 칸: 기본 플래그의 13M `auto`는 승인되어 95.6초에 빌드됐다(0.778).
   AR7이 끼지 않는 `error` 정책에서 13.5M·14M·15M은 AR8(53200)로 거절됐다. 기본 플래그의 13.5M–15M은 RAM 117 GB
   호스트에서 AR7(53200)로 거절됐고, 20M은 AR0(54000)으로 거절됐다. 그 밖에 5M `auto`는 NN-descent를 유지했고(0.802),
   100k × 128 `ivf_pq`는 하한으로 승인됐다(0.380).
3. 모든 측정 점에서 `peak / N ≤ 0.9`: 최댓값 0.868.
4. 승인 시험과 변이 시험이 통과한다: `make test-admission-contract-mutations`에서 54건 모두 RED(이 ADR의 변이 15건 포함).

**대안:**

| 대안 | 선택하지 않은 이유 |
|---|---|
| ρ만 낮춘다(예: 300) | 고정 작업 공간을 비례항으로 표현할 수 없고, 이미 모자란 작은 `ivf_pq`를 더 모자라게 한다 |
| 상한을 고정항만 둔다(`12 GiB`) | 88M 8샤드 점(error 정책, 샤드당 10.94M행)에서 `peak / N`이 0.97이 된다 |
| 비례 계수를 150으로 둔다 | 1536차원 5M이 0.896으로 0.9 기준에 붙는다. 768차원 승인 최대는 약 1,400만 행으로 늘지만 여유가 없다 |
| `ivf_pq` 하한을 igd에 비례시킨다 | 측정에서 igd 64→128에서 크게 뛰고 그 위에서는 완만해 단순 비례로 맞지 않았다. 측정한 igd 32–1024 전체를 덮는 상수 하나를 썼다 |
| 측정 점 사이를 표로 보간한다 | 측정하지 않은 모양에는 근거가 없다 |
| `auto`를 항상 IVF-PQ로 바꾼다 | NN-descent가 빌드하는 작은 그래프를 바꾼다. 재현율과 빌드 시간 영향을 재지 않았다 |
| 큰 빌드의 AR8 headroom을 줄여 15M을 승인한다 | ADR-089의 결정이다. 이 ADR에서 바꾸지 않고 사용자 결정으로 올린다 |

**한계:** A100 80GB PCIe와 cuVS 26.04.00 한 조합에서만 쟀다. 다른 GPU와 SDK에서는 다시 재야 한다. L2 거리만 쟀다.
128차원 1,000만 행 위, 1536차원 500만 행 위, igd 1024의 250k 위는 측정 밖이다. 명시한 `nn_descent`의 큰 빌드는
상한으로 승인되며, 기본 `managed` 정책과 `--managed-overcommit on`에서는 정렬 작업 공간이 호스트 메모리로 넘쳐 매우
느릴 수 있다. 빌드별 `scratch model unvalidated` 경고와 `shape_class`는 여전히 ρ의 Q1 측정 범위를 기준으로 한다.
기본 `managed` 정책의 AR7은 large_workspace를 모든 kNN 알고리즘에 정렬 항 `4 × n × (ld + igd)`로 추정했지만, 측정한
IVF-PQ의 large_workspace는 prune 항 `n × (5 × igd + 4)`였다(768차원 igd 128에서 행당 3,942 B 추정, 644 B 측정). 그래서
RAM 117 GB 호스트에서는 768차원 1,350만 행부터 AR7이 AR8보다 먼저 거절했다. 이 추정은 ADR-092가 고친다.

## ADR-092 — managed large_workspace 추정을 kNN 알고리즘별로 한다 (IVF-PQ는 prune 항)

**상태:** 채택(2026-12-02, conch 승인. 다중 GPU 개선 브리프 1단계의 후속). supersedes: ADR-088(I4) `L_shape`의 "AUTO, ivf_pq,
nn_descent에 똑같이 적용한다"는 부분 가운데 IVF-PQ. margin 규칙(LW-8), AR6/AR7 판정식, host guard는 그대로다. 현행 SSOT:
`src/cuvs_lw_policy.h`(`cuvs_lw_shape_bytes_for`), `docs/reference.md` "Managed large_workspace".

**맥락:** ADR-088은 `L_shape = max(4·n·ld + 4·n·igd, n·(5·igd + 4))`를 모든 CAGRA 빌드에 쓴다. 앞 항은 NN-descent의
`sort_knn_graph`(데이터셋 사본과 입력 그래프), 뒤 항은 그래프 prune이다. ADR-091의 스윕(A100 80GB PCIe, stock cuVS 26.04.00,
`managed`)에서 managed large_workspace 최고치(`[build_peak] lw_peak`)는 IVF-PQ 빌드 40개(10k–15M행, 128–1536차원, igd
32–1024) 모두에서 뒤 항과 정확히 같았고, NN-descent 빌드 13개(`auto`가 고른 9개와 명시한 4개) 모두에서 앞 항과 같았다.
768차원 igd 128에서 IVF-PQ 추정은 행당 3,942 B, 측정은 644 B였다. AR7은 `max(0, N − pool 여유) + lw_ub + lw_pending`이
물리 여유를 host guard(`MemAvailable/2`) 넘게 초과하면 거절하므로, 이 과대 추정 때문에 RAM 117 GB 호스트에서 768차원
13.5M행 `auto>ivf_pq` 빌드가 VRAM 경계(AR8, 약 13.45M) 전에 AR7로 거절됐다.

**결정:** `ivf_pq`와 데몬이 IVF-PQ로 해석한 `auto`(`auto>ivf_pq`)는 `L_shape = n·(5·igd + 4)`를 쓴다. `nn_descent`, `auto`
(cuVS가 고름), 알 수 없는 값은 ADR-088의 `max`를 그대로 쓴다. 데몬은 승인 행에 빌드가 실제로 쓰는 kNN 알고리즘을 담아
AR6/AR7 검사와 `lw_pending` 예약에 같은 값을 쓴다. `auto` 해석(ADR-091)은 "NN-descent가 들어가는가"를 묻는 것이므로 계속
`max`를 쓴다.

**검증:** `test_lw_policy`가 측정한 `lw_peak` 9점(IVF-PQ 6, NN-descent 3)을 식과 정확히 맞춘다. `test_lw_daemon`과
`test_i3e_observation`이 IVF-PQ 빌드의 승인 입력과 진행 중 빌드 행의 `lw_ub`가 prune 항임을 확인한다. `test_lw_mutations`에
변이 5건을 더했다. GPU 칸 결과는 PR에 적는다.

**대안:**

| 대안 | 선택하지 않은 이유 |
|---|---|
| margin을 낮춘다 | 과대 추정은 항 선택에서 오고 margin은 모든 알고리즘에 걸린다. NN-descent 추정까지 줄어든다 |
| AR7을 IVF-PQ에서 끈다 | prune 항의 large_workspace는 실제로 쓰이며 넘칠 수 있다(작은 GPU) |

**한계:** 측정은 A100 80GB PCIe와 cuVS 26.04.00 한 조합이다. cuVS가 IVF-PQ 경로에서 정렬 작업 공간을 쓰게 바뀌면
다시 재야 한다.
