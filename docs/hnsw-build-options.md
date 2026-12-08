# over-the-vram HNSW 생성 옵션

이 정책은 0.8.2에서 도입된 `USING pg_cuvs_hnsw` 직접 heap 생성에 적용한다. 현재 확장 버전은 `pg_cuvs.control`의 0.9.6이다.
기존 device CAGRA AUTO 경로의 정책은 바꾸지 않는다.

```sql
CREATE INDEX items_ann ON items USING pg_cuvs_hnsw (embedding vector_l2_ops)
  WITH (mode = 'hnsw', build_algo = 'auto', ef_construction = 64);
SELECT pg_cuvs_hnsw_build_info('items_ann'::regclass);
```

## 생성기와 예산

- `auto`(기본): 16행 미만은 tiny exact GPU 그래프다. 나머지는 추정이 host와 GPU 실효 예산 안이면 bounded-training resident IVF-PQ B 설정을 사용하고, 넘으면 기본값에서 ACE-disk로 넘친다(ADR-087, UC-5). 넘칠 때는 전환 NOTICE(`build_algo=auto exceeded the resident budget ...; building with ACE on disk`)와 빌드 뒤 완료 NOTICE(`auto selected ACE-disk`) 두 줄을 내고 영수증에 `requested_algo=auto`, `route=ace_disk`, `auto_overflow=true`를 남긴다. 데몬을 `--hnsw-auto-overflow error`로 띄우면 넘치지 않고 오류와 `build_algo=ace` 힌트를 낸다. 256행 미만은 넘칠 수 없어 오류다. ACE 인덱스의 recall과 지연은 resident와 다를 수 있다. 경로는 빌드 시점 예산으로 정해지므로 작은 호스트로 복원하거나 REINDEX하면 ACE로(또는 `error`에서는 오류로) 다시 만들어질 수 있다. 경로를 고정하려면 `build_algo`를 명시한다. resident IVF-PQ를 골랐는데 cuVS가 그 kNN 그래프를 거부하면(`Could not generate an intermediate CAGRA graph`) 같은 기본값에서 ACE-disk로 다시 빌드하고 NOTICE(`build_algo=auto built ACE-disk (N partitions) because cuVS rejected the resident IVF-PQ kNN graph`)를 내며 영수증에 `route=ace_disk`, `graph_fallback=true`를 남긴다. `--hnsw-auto-overflow error`이거나 256행 미만이면 이 대체 없이 오류다.
- 판정 시점: 테이블 통계(`reltuples` > 0)가 있으면 경로와 디스크 사전 점검을 heap 스캔 전에 `reltuples`와 선언 차원으로 판정한다. 거부와 ACE 전환 NOTICE가 spool 전에 나오고, 빌드는 spool한 행 수로 다시 판정한다. 통계가 없으면 스캔 뒤에 판정하며 영수증 `route_decided`가 어느 쪽인지 기록한다(`before_scan_from_statistics`, `after_scan_no_statistics`, 통계는 있었으나 데몬에서 스캔 전 예측을 받지 못한 `after_scan_preflight_unavailable`). 통계가 낡았으면 이른 판정이 틀릴 수 있으니 먼저 `ANALYZE`한다.
- `ivf_pq`: resident IVF-PQ를 명시한다. 추정 예산 초과 또는 16행 미만이면 오류이며 다른 생성기로 대체하지 않는다. cuVS가 kNN 그래프를 거부해도 대체하지 않고 오류다.
- resident IVF-PQ kNN 정밀도(`auto`, `ivf_pq` 공통): 제품은 원입력의 최대 제곱 노름에 따른 보수적 위험 분류를 사용한다. L2는 `4 * max_squared_norm`, 내적·cosine은 `max_squared_norm`이며, 상한이65504 이상이거나NaN/inf이면 coarse·internal·LUT를 모두fp32로 둔다. 정규화 데이터는 기존fp16 선택을 유지한다. 이 식은 모든PQ 중간항의 수치 범위를 증명하는 공식은 아니다. 영수증 `ivfpq_distance_dtype`은 이 **base graph**의 정밀도다.
- 힙 직빌드는 기본 `mode='nsw'`를 포함해 모드에 관계없이 SDK에 GPU 상위 계층 생성을 요청한다. 상위 빌더에 메모리 예산이 없고 해당 레벨의 `rows * neighbor_degree >= 10000000`이면 SDK가 IVF-PQ를 선택한다. 패치 0004는 이 분기에서 해당 레벨에 전달한 원벡터의 제곱 노름을 검사해 위 기준에 따라 coarse·internal·LUT를 함께 FP32로 선택한다. 상위 빌더에 메모리 예산이 전달되면 SDK가 NN-descent를 선택한다. 상위 선택은 SDK의 `HNSW upper-level IVF-PQ precision` INFO 로그로 확인한다. base 영수증만으로 upper dtype을 판정하지 않는다.
- SDK0004는 메모리 상위 계층 복사도 수정한다. hnswlib의 `char*`를 `const T*`로 해석해 `dim`개 원소를 복사한다. 과거 잘못된 바이트 좌표로 만든 그래프와는 이웃이 달라질 수 있으며, 정규화/NN 경로의 **파라미터 정책 유지**와 그래프 바이트 동일성은 다르다. 기존 CAGRA 인덱스를 원본으로 변환하는 `nsw`와 `hnsw`는 데몬의 호스트 상위 빌더를 요청한다.
- ACE-disk 파티션은 이 upper 정책의 대상이 아니다. 제품은 ACE에 양수 host·GPU 예산을 넘기고, 메모리 가드0003은 예산이 있으면 파티션 kNN을 NN-descent로 선택한다. SDK 레시피·마커·소스 해시는 `infra/cuvs-patches`를 따른다.
- `ace`: disk 경로를 명시한다. resident 추정이 예산 안이어도 ACE를 요청한다. N<16은 tiny와 충돌하고 N16–255는 partition 후보가 없어 오류다. 그 밖도 private 경로·가드 검사와, 계획기 있는 빌드에서는 SDK의 형상·고정점 P 검사를 통과해야 한다. 다른 생성기로 대체하지 않는다. 성공한 명시 ACE는 `explicit build_algo=ace selected ACE-disk` NOTICE를 출력한다.
- `nn_descent`: 전체 데이터의 resident NN-descent base 그래프를 명시한다. 다른 생성기로 자동 대체하지 않으며 16행 미만, 비유한 입력 또는 보수적 FP32 거리 범위 초과는 오류다. 빌드는 SDK 상한 1024와 행 수를 반영한 중간 차수로 NN-descent 용량을 검사한다. ACE의 조각별 NN과 별개다. 차원이 16 이하이거나, 입력 원소가 half 범위를 넘거나, resident IVF-PQ와 같은 노름 상한(L2는 `4 * max_squared_norm`, 내적·cosine은 `max_squared_norm`)이 65504 이상이면 base에 FP32를 선택하고 그 밖에는 FP16을 선택한다. SDK의 FP16 경로는 노름을 FP32로, 내적을 half로 계산하므로 평균 오프셋이 큰 데이터에서는 원소가 half에 들어가도 소거로 이웃 순서가 무너진다(에뮬레이션 재현, GPU recall 미측정). 이 상한은 그 위험을 IVF-PQ와 같은 수준으로 막는 보수적 규칙이며 모든 소거를 막는다는 증명은 아니다. SDK는 FP32에서도 L2를 `||a||^2 + ||b||^2 - 2a·b`로 float32 계산하므로, 공통 오프셋이 큰 입력에서는 이웃 순서가 무너진다(예: 실제 768차원 행 + 오프셋 1000에서 FP32인데도 recall@10 0.40). L2에서는 NN-descent 그래프 입력만 열 평균(FP64 누적)으로 중심화한 사본을 쓴다. 힙 직빌드의 resident NN-descent가 L2 상위 레벨을 생성하면 SDK 패치 0005가 레벨별 점 집합의 평균으로 중심화한 사본을 NN-descent에 전달한다. 기본 `mode='nsw'`에도 이 조건이 적용된다. L2는 평행이동 불변이므로 정답 이웃은 같고, 저장 벡터와 검색 거리는 원 데이터를 쓴다. base 사본은 그래프 호출 동안만 살고 host 추정에 `n * dim * 4`(L2만)로 반영된다. 상위 계층 사본은 그 레벨의 host workspace 검사에 포함된다. FP16/FP32 선택은 원 데이터 기준이다(0005가 FP16 base를 원 상위 행으로 검사하기 때문). 중심화는 공통 오프셋만 없애며, 서로 멀리 떨어진 조밀 클러스터의 소거는 남을 수 있고 탐지하지 않는다. 내적·cosine은 중심화하지 않는다. GPU에서 4096×768 실제 임베딩에 공통 오프셋을 더한 입력(efC64, 256질의, 독립 FP64 정답)으로 재면 recall@10(ef10)이 중심화 전에는 오프셋 300 이상에서 0.35~0.40, 중심화 후에는 모든 오프셋에서 0.92~0.945였고 계층·단층 모드가 같았다(그 표본에서는). 남은 한계는 issue #209에 있다. 예산 예측은 FP32 저장을 기준으로 하며 추정치는 모든 할당의 상한이 아니다. GPU 상위 계층에는 별도 SDK 패치가 필요하고 base dtype과 예산을 전달한다. 생성된 레벨의 dtype은 데몬 로그에 남는다.

```sql
-- Explicitly choose ACE-disk even when AUTO would fit the resident budget.
CREATE INDEX items_disk_ann ON items USING pg_cuvs_hnsw (embedding vector_l2_ops)
  WITH (mode = 'hnsw', build_algo = 'ace', ef_construction = 64);
```

빈 heap은 GPU 생성/영수증이 없고, source graph 재사용은 재생성 정책을 적용하지 않는다.
resident 예산 초과 전용 status13과 ACE 힌트는 tiny/ACE 자체 실패·불명 입력·실제 OOM에 쓰지 않는다.
빌드 중 메모리 할당 실패(`std::bad_alloc`, RMM `out_of_memory`)는 status 2이고 SQLSTATE 53200(`memory exhausted during the HNSW build`)으로 끝나며 상주 인덱스를 내리지 않는다. HINT는 요청 algo별로 다르다(auto: 명시 `ace`, ivf_pq: 예산·정리·`ace`).

`cuvs.max_build_mem_mb`는 이 HNSW 경로에서 host 경로 선택 예산이다.
훈련 reserve는 실제 SDK 정수 샘플링 행 수를 사용한다. 추정치와 SDK guard는 모든 할당이나 RSS의 상한 보장이 아니다.
ACE 영수증의 조각 수는 pg_cuvs를 빌드할 때 SDK 소스를 지정했는지에 따라 두 가지다.

- 계획기 있음(권장): matching patched SDK 소스 트리의 `cpp/src` 경로를 빌드 시 `CUVS_SDK_SOURCE_INCLUDE`로 직접 지정한다(트리는 `infra/cuvs-patches` 레시피가 쓰는 고정 소스이며 `scripts/prepare-patched-cuvs-source.sh`로 만들 수 있다). 지금 `infra/`의 어떤 스크립트도 이 변수를 설정하지 않으므로 지정하지 않으면 아래 계획기 없음 빌드가 된다. 변수만으로는 부족하고, 그 경로에 `neighbors/detail/cagra/cagra_build.cuh`가 있어야 하며 OpenMP(`-fopenmp`)로 컴파일돼야 계획기가 켜진다(`src/cuvs_hnsw_sdk_plan.cuh`). SDK 자체 planner가 산출한 실효 조각 수를 두 번 계산해 같을 때만 빌드를 허용하고, 그 값을 SDK에 넘기고 영수증에 기록한다. 이 값은 재소비해도 유지된다. `ace_partitions_origin`은 `same_SDK_stable_explicit_plan`이다. 선택한 SDK의 CUTLASS/CCCL 등 include·정의 설정도 `NVCC_FLAGS`에 함께 제공한다. 빌드는 planner 소스 SHA를 검증하고 SDK와 같은 OpenMP 의미로 planner를 소비한다.
- 계획기 없음(`CUVS_SDK_SOURCE_INCLUDE` 없이 빌드): ACE를 거부하지 않는다. 경로 판정이 고른 요청 조각 수를 그대로 SDK에 넘기고 영수증에 기록하며, 영수증은 그 값이 요청값이고 실효값은 보증되지 않음을 표시한다. `ace_partitions_origin`은 `requested_effective_not_guaranteed`이고, 100만 행 이상을 요청 2조각으로 만든 인덱스의 `ace_local_nn_descent_iterations`는 `not_guaranteed`다. GPU 빌드는 `src/cuvs_wrapper.cu`를 컴파일할 때 보증이 꺼졌다는 한 줄을 출력하고(CPU shim 빌드는 출력하지 않는다), `CREATE INDEX`마다 NOTICE(`ACE partition count N is the requested count; the effective count is not guaranteed`)가 이유와 켜는 방법을 알린다. 잃는 것은 영수증 조각 수의 실효값 보증, 빌드 전 계획 안정성 검사, 2조각일 때의 정확한 반복 수다. SDK는 예산을 보고 조각 수를 스스로 바꿀 수 있다.

패치된 libcuvs.so의 마커(disk-copy, memory-guard) 검사는 두 경우 모두 필수다. 일반 libcuvs.so는 계획기 유무와 관계없이 이 검사가 계획기와 빌드보다 먼저 ACE를 거부한다.

## m과 검색 품질

`m`의 기본값은 32다. 힙 빌드에서 `m`은 상위 층의 이웃 슬롯 수와 0층의 슬롯 수(`2 × m`)를 결정한다.
최적값은 데이터에 따라 다르다. 아래는 A100 80 GB PCIe, CPU 8개를 할당한 Linux 컨테이너,
PostgreSQL 16에서 resident IVF-PQ, ef_construction=64, L2로 측정한 표본이다.
데이터마다 held-out 질의 200개와 자체 질의 100개를 두고, 표에는 held-out recall을 적었다.

| 데이터 | 빌드당 행 수 | m별 빌드 수 | held-out recall@10, ef_search=40 (m24 / m32) |
| --- | ---: | ---: | --- |
| 위키, 768차원 `vector` | 990,000 | 1 | 0.9990 / 0.9700 |
| DBpedia, 1,536차원 `vector` | 997,800 | 3 | 0.9225–0.9335 / 0.9380–0.9410 |
| DBpedia, 3,072차원 `halfvec` | 97,800 | 1 | 0.9675 / 0.9775 |

위키는 m마다 한 번 빌드한 표본이며 그 표본에서는 `m=24`의 recall이 높았다. 1,536차원 DBpedia에서는 `m=32`의 세 빌드가 모두
`m=24`의 세 빌드보다 높았고, 단건 검색 p50 중앙값은 `m=24`에서 2.342 ms, `m=32`에서 2.950 ms였다.
위 검색은 ef_search=40에서 단일 연결로 15초 측정했다. 같은 규모에서 빌드가 끝난 뒤
한 연결로 2,000건씩 삽입했으며 INSERT p50 중앙값은 각각 11.583 ms와 17.723 ms였다.
3,072차원 결과는 97,800행과 m마다 한 번의 빌드에 한정된다. 두 단회 표본의 빌드 간 변동은 미측정이다.
실제 질의와 행 수에서 recall과 쓰기 비용을 함께 측정해 `m`을 정한다.

## ef_construction

기본 64에서 행 수 보정 전 resident의 중간 차수는 128이고 hnswlib 파일에 쓰는 EF는 200이다. ACE `auto` 품질은 아래 절의 규칙으로 240이다.
값을 바꾸면 각 기준값에 `ef_construction / 64`를 곱하고 올림한다.
중간 차수는 최종 차수 이상, SDK 상한 1024 이하 및 데이터 행 수 범위로 제한한다. 상한 적용 전 요청 폭이 1024보다 크고 영수증에 기록된 폭이 1024이면 빌드가 NOTICE를 낸다.
hnswlib 파일 EF와 ACE `auto` 요청값은 4–65535 범위다. hnswlib는 native EF를 M 이상으로 제한한다. 영수증의 `hierarchy_ef_construction`은 파일에서 읽은 EF다. GPU 상위 그래프 빌더는 SDK의 이웃 행렬과 예산을 받아 동작한다. 훈련 비율, probe 수, seed는 그대로다.
이는 생성 노력의 전달 계약이며 recall의 단조 증가를 보장하지 않는다.
`tiny` 경로는 전체 이웃을 다루므로 이 옵션이 그래프 품질을 바꾸지 않는다.
레거시 CAGRA 인덱스를 `source`로 지정한 변환 빌드는 `ef_construction`을
대상 인덱스의 메타페이지 값으로만 사용한다. `nsw`와 `hnsw`의 상위 계층은
호스트 변환 빌더의 설정으로 만든다. `hnswlib`는 SDK 변환 설정을 쓰고
`hnswlib_file`은 저장된 그래프를 가져온다.
`m`은 정보용이며 실제 graph degree가 레이아웃을 결정한다.

이후 `INSERT`에서는 pgvector가 인덱스 reloption에서 `ef_construction`을 읽는다.
`ALTER INDEX … SET (ef_construction = …)`은 이후 삽입에 쓰이는 reloption을 바꾼다.
메타페이지에 기록된 값은 `REINDEX`에서 갱신된다.

## ACE 조각 그래프 품질

ACE는 데이터를 겹치는 조각으로 나눠 조각마다 kNN 그래프를 만든 뒤 합친다. cuVS 26.04는 ACE 품질 값 A(영수증 `ace_ef_construction`)를 q = A / 16으로만 쓰며, 100만 행 미만 조각은 NN-descent를 최대 5 + q회 반복한다.

- 데몬 기본 `--hnsw-ace-build-quality auto`: `ef_construction` 64에서 조각의 NN-descent가 전체 데이터 NN-descent의 기본 반복 수(링크한 SDK의 `nn_descent::index_params` 기본값, cuVS 26.04에서 20)만큼 돌도록 q = 20 - 5 = 15, A = 240으로 정한다. 다른 `ef_construction`은 A를 `ef_construction / 64` 비율로 올림한다(128이면 480). 4–65535 범위로 제한한다.
- 이전 규칙은 SDK `ace_params` 기본값 A = 120(12회)을 썼다. 999,000×768, `ef_construction` 64에서 이 값은 낮은 `hnsw.ef_search`의 recall@10이 같은 데이터의 resident IVF-PQ보다 0.01 넘게 낮았다(UC-5 기준 미달).
- `--hnsw-ace-build-quality Q`(0–4095)는 모든 ACE 빌드에 A = 16 × Q를 쓴다. `ef_construction`과 무관한 진단·고정용 값이다. 시작할 때 로그에 남고, 재시작해야 바뀐다.
- 조각의 kNN 폭은 SDK 그대로 3 × (graph_degree / 2), degree 64에서 96이다. 영수증의 `intermediate_degree`(128)는 resident 경로의 폭이자 ACE 메모리 계획에 넘기는 값이며, ACE 조각이 kNN 생성과 최적화에 실제로 쓰는 폭이 아니다. 조각 폭을 128로 넓히는 SDK 수정은 같은 데이터에서 12회와 20회 반복 모두 recall을 낮춰 채택하지 않았다.
- `build_algo=auto`의 ACE 넘침 기본값, 예산 가드, NOTICE는 바뀌지 않는다. ACE와 resident의 recall·지연 차이는 데이터와 `ef_search`에 따라 다르다.

## 저장된 정보

0.8.2에서 도입된 `pg_cuvs_hnsw_build_info(regclass)`는 생성 시 저장한 경로, 실제 설정,
resident 후보 훈련 형상, 추정치·실효 예산과 guard 반환 여부를 조회한다.
현재 세션 GUC로 과거 설정을 추정하지 않는다. 원 테이블 SELECT 권한이 필요하다.
ACE 인덱스는 영수증 바로 뒤에 조각 빌더 readback을 저장한다: `ace_build_quality_source`(`auto`/`manual`), `ace_build_quality`(q), `ace_local_intermediate_degree`(조각 kNN 폭), `ace_local_nn_descent_iterations`(조각 NN-descent 반복 상한; 100만 행 이상을 셋 이상의 조각으로 나누면 조각마다 달라 `varies_by_partition`). ACE 빌드는 검증된 고정 SDK(memory-guard marker `@60b19a0f`)에서만 돌므로 이 값은 그 SDK의 동작에서 계산한 값이다. 조각별 실제 값은 데몬 로그의 SDK 줄로 확인한다. 이 기능 이전에 만든 ACE 인덱스는 `"ace_readback":"not_recorded"`, resident·tiny는 `"not_applicable"`이다. 영수증 형식(policy v2)은 그대로이며 readback은 별도 magic의 꼬리 레코드다. 조각 수가 요청값임을 나타내는 표시는 영수증 `route_flags`의 비트 0x40(ACE 경로 전용)이고 영수증 크기와 버전은 바뀌지 않는다. 이 비트가 없는 기존 ACE 영수증은 모두 계획기로 빌드한 것이므로 실효값으로 읽는다.
기존 인덱스, 빈 heap, source 그래프 재사용에는 영수증이 없을 수 있으며 `not_recorded`로 표시한다.
명시적 `build_algo`와 `source` 그래프 재사용을 함께 지정할 수 없다.
pgvector metapage prefix와 영수증 크기는 유지한다. 기존 경로는 policy v2, resident NN은 policy v3과 NN tail을 기록한다. NN tail은 실제 선택한 base dtype, 그래프 폭, SDK 기본 반복 수와 설정한 반복 상한을 기록하며 실제 반복 횟수는 노출되지 않는다. 새 reader는 역사적 v1 auto→ACE도 당시 값 그대로 읽는다. 손상·잘린 알려진 영수증은 오류, 알 수 없는 미래 버전은 unsupported 오류다. 현재 설정으로 과거 메타를 덮어쓰지 않는다.
NN tail에는 상위 계층 precision 계약 세대가 없으므로, hierarchy가 있는 인덱스의 `nn_upper_dtype_configured`는 null이다. 이를 base dtype이나 현재 SDK에서 역산하지 않는다. hierarchy가 없으면 `not_applicable`이다.
실제 재시작·INSERT/DELETE/VACUUM 통합은 별도 검증 대상이며, CPU 페이지 검사는 실행 중인 PostgreSQL의 증거가 아니다.

품질 합격은 새 질의의 exact top10 대비 recall@10이 직접 생성한 pgvector HNSW 이상인지
같은 데이터·같은 ef와 같은 질의 비용에서 각각 비교한다. self 도달성 진단과는 별개다.
같은 f32 벡터의 다른 ID는 동점 정답이다. 작은 생성 시험은 이 품질 기준의 통과 증거가 아니다.

extension과 daemon은 HNSW op23 payload v6를 함께 배포해야 한다(v4는 응답 뒤에 결정 바이트 6개, 즉 status-13 DETAIL의 원값을 덧붙이고, v5는 그 뒤에 ACE partition builder readback 32바이트를 덧붙이며, v6는 그 뒤에 resident NN readback을 덧붙인다). 현재 글로벌 명령·응답 프로토콜은 `CUVS_PROTO_VERSION=7`이며 HNSW op23의 별도 payload 버전 6과 구분한다.
이전 payload v1/v2/v3/v4/v5 요청은 prefix의 버전을 먼저 검사해 나머지 필드를 기다리지 않고 거부한다.
기존 0.8.1 단독 reader는 새 policy v2를 읽을 수 없다. 0.8.2 도입 당시에는 확장과 데몬 바이너리를 함께 배포하고 0.8.2로 업그레이드해야 했다. 현재 개발 버전은 0.9.6이며, 0.8.1에서 출발한다면 `sql/pg_cuvs--0.8.1--0.8.2.sql`, `sql/pg_cuvs--0.8.2--0.9.0.sql`, `sql/pg_cuvs--0.9.0--0.9.1.sql`, `sql/pg_cuvs--0.9.1--0.9.2.sql`, `sql/pg_cuvs--0.9.2--0.9.3.sql`, `sql/pg_cuvs--0.9.3--0.9.4.sql`, `sql/pg_cuvs--0.9.4--0.9.5.sql`, `sql/pg_cuvs--0.9.5--0.9.6.sql`의 업그레이드 경로를 따른다. upgrade SQL은 영수증을 이주/덮어쓰기하지 않는다. v2가 있는 인덱스를 예전 reader로 downgrade하는 것은 지원하지 않는다. 비트 0x40이 있는 인덱스를 이 비트를 모르는 예전 reader의 `pg_cuvs_hnsw_build_info()`로 읽으면 `invalid stored HNSW policy receipt` 오류로 거부된다(실효값이 보증된 것으로 잘못 읽지 않는다).

이 구현의 CPU 검사·코드 리뷰와 별개로 작은 실제 CUDA 생성·1M 동일성/비용/품질은 별도 실행 승인과 검증이 필요하다. 같은 native 파일의 변환 보존과 서로 다른 GPU build 간 SHA 불일치는 구분하며, 후자의 비결정성을 성공 판정으로 덮지 않는다.
`internal_builder`는 base/local graph 생성기를 표시한다. 다른 계층의 미기록 과거 분기를 추정한 값이 아니다.
