CMAP: Continuous, Compressed, Accelerator‑assisted Hotness MAP

한 줄 요약
TB급 tiered memory(특히 Xeon Max의 HBM + DDR + CXL)에서 페이지 hotness/성능‑기여도(AOL 등) 메타데이터를 연속(continuous)·칼럼형(columnar) 으로 유지하고, IAA(스캔/압축)·DSA(마이그레이션)·AMX(벡터화 병합) 를 활용해 감시·스캔·이동 오버헤드를 크게 낮추는 실행층(execution layer) 을 제공합니다. 정책은 기존(예: TPP/DAMON/Chrono/Soar·Alto)을 그대로 사용하거나 가볍게 어댑팅합니다.

0. 목표와 비목표
목표(Goals)

오버헤드 최소화: 기존 “산발 메타데이터 + CPU 루프 스캔” 대비 관측/스캔/마이그레이션 비용을 대폭 절감.

해상도 유지: TB급에서도 per‑page 수준의 hotness/AOL/idle‑time을 실용적으로 유지.

가속기 친화: IAA(압축+스캔), DSA(배치 이동), AMX(벡터화 병합)로 파이프라인 가속.

비침습 통합: 리눅스 TPP/DAMON/Chrono/Soar·Alto 등 기존 정책과 플러그인 방식으로 결합.

포터블: 가속기가 없거나 HBM이 없는 환경에서도 SIMD + 커널 API fallback으로 동작.

비목표(Non‑Goals)

기존 정책을 대체하지 않습니다(옵션으로 제공).

사용자 워크로드의 애플리케이션 코드를 수정하지 않습니다.

1. 아키텍처 개요
+----------------------+        +-------------------------------+
| Existing Policies    |        |  CMAP Library (libcmap)       |
|  - TPP (Linux)       | -----> |  API: ingest/scan/migrate     |
|  - DAMON             |        +---------------+---------------+
|  - Chrono (CIT)      |                        |
|  - Soar/Alto (AOL)   |                        v
+----------------------+        +-------------------------------+
                                  cmapd (User-space daemon)
                                  - HBM CMAP buffer mgmt
                                  - AMX/AVX batch-merge
                                  - IAA scan/select (opt)
                                  - DSA batch migration
                                  - Fallback (SIMD + kernel API)
                                  - Metrics/controls
                                  ^
                                  |
+----------------------+          | ringbuf
| eBPF Observability   | ---------+
|  - page fault / A-bit
|  - perf offcore proxy
+----------------------+

(옵션) v2: 커널 모듈(cmap.ko)로 핵심 경로 내림


핵심 아이디어

메타데이터를 HBM에 연속·칼럼형(SoA) 으로 상주시켜 스캔 locality↑/TLB·캐시효율↑.

관측은 eBPF(저부하)로, 집계·스캔·이동은 유저 공간에서 가속기를 호출(IAA/DSA/AMX).

필요 시 커널 모듈로 내리는 2단계 전략(v0: eBPF+유저공간 → v2: 핵심 커널화).

2. 구성 요소
2.1 libcmap (SDK)

cmap_init(flags): 가속기/NUMA/HBM 자동 탐지, HBM pin 옵션.

cmap_ingest(src, buf): 관측 로그 배치 주입(A‑bit/fault/DAMON/offcore 등).

cmap_scan(predicate) → bitset: hot/cold 후보 추출(IAA 있으면 HW 스캔).

cmap_migrate(bitset, src_tier, dst_tier): DSA 배치 마이그레이션(폴백 지원).

cmap_policy_set(...), cmap_stats().

2.2 cmapd (데몬)

HBM NUMA에 CMAP 칼럼 버퍼(연속·hugepage) 관리.

AMX/AVX-512: 배치 병합, decay, percentile 계산.

IAA: 압축 칼럼에 대해 decompress+scan 단일 패스(없으면 SIMD).

DSA: HBM↔DDR↔CXL 배치 이동(없으면 move_pages/process_madvise).

정책 파라미터(임계/epoch/rate-limit) 적용, Metrics export.

2.3 eBPF Programs (관측)

최소 세트: mm:page_fault_user(샘플링), 선택: page_alloc/free, swap 관련, perf‑event 기반 오프코어 proxy.

역할 제한: eBPF는 관측·이벤트 전달만, 가속기 호출/대용량 메모리 관리 없음.

2.4 (옵션) 커널 모듈 cmap.ko

HBM 연속 칼럼 버퍼 커널 할당, epoch 스냅샷, IAA/DSA 커널 경로, ioctl ABI.

v2 최적화 단계에서 도입.

3. 데이터 레이아웃(연속·칼럼형 CMAP)

단위: Region(2 MiB/1 GiB 정렬) × Page slot(4 KiB index)

칼럼(예시, SoA):

count[] (16–32b): 최근 epoch 샘플 수

idle[] (16–32b): idle time / ts‑delta (Chrono/CIT 적용 가능)

tier[] (8b): {HBM, DDR, CXL, Compressed} + flags

aol[] (16–32b): Soar/Alto 계열 지표(오프코어/MLP 근사)

ts[] (8b): 마지막 업데이트 epoch

(선택) sketch[]: Memtis류 페이지 내부 분포 요약(압축)

HBM 배치: hot 칼럼은 비압축, warm/cold 칼럼은 IAA 친화 블록 압축.

연속성 유지 전략: Per‑tier PFN 기반 CMAP(마이그레이션 시 메타엔트리도 함께 이동) 또는 논리‑ID+인덱스(간접참조).

4. 파이프라인

Ingest: eBPF/정책에서 배출한 샘플을 libcmap로 배치 주입.

Merge: cmapd가 HBM 칼럼에 벡터화 병합(AMX/AVX-512).

Scan: predicate(count, idle, aol, …)를 IAA scan/select(없으면 SIMD) → 비트셋 추출.

Execute: DSA로 페이지를 HBM↔DDR↔CXL 사이에 배치 이동(dual‑cast/zero/CRC 옵션).

Regulate: Alto류 migration regulation(benefit/GB, rate-limit)로 폭주 방지.

5. 기존 연구·기능과의 합치
기존 구성	CMAP 매핑
TPP(A‑bit/fault 기반 hotness)	동일 신호를 count/idle로 흡수 → IAA 스캔으로 후보 추출 → DSA 마이그레이션. 정책은 TPP 유지 가능.
DAMON(region 샘플)	region_count 칼럼 흡수 → 핫 region만 page‑level 세분화(2단계 정밀화) → 스캔/이동.
Chrono (CIT)	idle 칼럼에 CIT 유지 → idle ≥ Tcold 저비용 추출(IAA).
Soar/Alto (AOL)	aol 칼럼 유지 → 동일 임계로 선택, CMAP가 실행/규제 담당.
Memtis(페이지 내부 스큐)	sketch/offset-hotlist 칼럼(압축) → 필요 시 부분 해제/스캔.
NeoMem(디바이스 측 스케치)	device_hot 보조 칼럼에 접합 → 앙상블.

핵심: 관측/정책은 그대로, CMAP는 저오버헤드 실행·메타 계층.

6. 모드별 배포 전략

v0/v1 (권장 시작): eBPF + 유저 공간(libcmap + cmapd)

빠른 도입·낮은 리스크·가속기 호출 용이.

v2 (최적화): 커널 모듈로 스캔/이동 핵심 경로 하향

syscalls/컨텍스트 전환 감소, 오버헤드 추가 절감.

7. API(요약)
// init / teardown
cmap_ctx* cmap_init(uint32_t flags);          // ACCEL_AUTO | HBM_PIN | FALLBACK_SIMD
void      cmap_close(cmap_ctx*);

// ingest
int cmap_ingest(cmap_ctx*, enum cmap_src, const void* buf, size_t len);

// policy
int cmap_policy_set(cmap_ctx*, const struct cmap_policy*); // thresholds, epoch_ms, rate_limit

// scan + execute
int cmap_scan(cmap_ctx*, const struct cmap_predicate*, struct cmap_bitset* out);
int cmap_migrate(cmap_ctx*, const struct cmap_bitset*, enum tier src, enum tier dst);

// stats
int cmap_stats(cmap_ctx*, struct cmap_stats*);


Predicate 예시

프로모션: count ≥ T1 ∧ idle ≤ W1 ∨ aol ≥ T2

디모션: idle ≥ W2 ∧ aol < T3

8. 빌드/런(초안)
의존성(예시)

유저 공간: libnuma, libbpf, libpfm/perf_event, (선택) 가속기 SDK(IAA/DSA), AMX/AVX-512 지원 컴파일러.

커널(eBPF): 커널 BTF, bpftool/clang 등 eBPF toolchain.

디렉터리 구조(초안)
cmap/
 ├─ README.md
 ├─ LICENSE
 ├─ include/           # public headers (libcmap)
 ├─ lib/               # libcmap core
 ├─ daemon/            # cmapd
 ├─ ebpf/              # bpf programs + skeleton
 ├─ kernel/            # (옵션) cmap.ko
 ├─ tools/             # bench, trace ingest, debug
 └─ examples/          # TPP/DAMON/Chrono/Soar adapters

9. 평가 계획(논문/제품 공통)

베이스라인: Linux TPP, DAMON, Chrono, Soar/Alto(재현 가능한 범위).

워크로드: OLTP, KV(Redis/RocksDB), 그래프(BC/PR), 분석(스캔/조인류), 메모리‑집약적 서비스 트레이스.

스케일: 0.5/1/2/4 TiB 메모리, HBM 64 GiB(Flat), CXL Type‑3.

메트릭

오버헤드: 스캔 1회 비용(μs), 읽기 바이트, CPU%/코어, IAA/DSA 사용률.

품질: hot‑set Jaccard/ROC(AUC), migration benefit/GB.

성능: throughput, p99 latency, power/TCO(선택).

아블레이션: IAA on/off, DSA on/off, 압축 on/off, region size(2 MiB/1 GiB), epoch, rate‑limit.

성공 기준(예시)

스캔/선별 오버헤드 ≥ 50% 감소, 동일 migration budget에서 p99 ≥ 10–20% 개선, 2–4 TiB로 갈수록 이득↑.

10. 리스크·제약과 대응

가속기 부재/권한: 자동 폴백(SIMD + 커널 API), 기능 동일성 유지.

HBM 모드/용량: Flat 권장, Cache 모드에서도 CMAP 영역 pin/mbind로 사실상 Flat화. 메타데이터는 8–16 GiB carve‑out(4 TiB까지 현실적), warm/cold 칼럼 압축.

Migration 폭주: Alto식 regulation(benefit/GB), rate‑limit, quota.

멀티테넌트: cgroup v2와 큐 격리, NUMA policy 연동.

안정성: eBPF는 관측만, 가속기 큐 워터마크/백프레셔, 장시간 soak 테스트.

11. 로드맵

M1 (4–6주): eBPF 관측 + HBM CMAP 버퍼 + SIMD 스캔 + move_pages 이행(MVP).

M2 (6–8주): AMX/AVX 병합, DSA 마이그레이션, IAA 스캔 경로, 기본 벤치마크.

M3 (8–10주): TPP/DAMON/Chrono/Soar 어댑터, 대시보드, 멀티테넌트 제어.

M4 (선택): 커널 모듈화(v2), ioctl ABI, 커널 내 IAA/DSA 파이프라인.

M5: 논문화/기술백서, 대규모 스케일/장시간 안정성 결과.

12. 라이선스/기여

제안: Apache‑2.0(lib/daemon/ebpf), GPLv2(kernel/).

컨트리뷰션 가이드, 코드 오브 컨덕트는 CONTRIBUTING.md 참고(추가 예정).

13. 빠른 시작(간단 예)
# 1) 빌드
make deps && make all

# 2) 데몬 실행 (HBM pin + 가속기 자동 탐지)
sudo ./daemon/cmapd --hbm-pin --accel-auto --epoch-ms 50 --rate-limit-gbps 40

# 3) 샘플 주입(예: TPP 어댑터)
./examples/tpp_adapter --emit | ./tools/cmap_ingest --src a_bit

# 4) 스캔 & 마이그레이션 실행
./tools/cmap_scan --pred "cnt>=5,idle<=200 || aol>=3" > hot.bitset
./tools/cmap_migrate --bitset hot.bitset --src DDR --dst HBM

# 5) 상태
./tools/cmap_stats

14. 참고/용어

HBM: on‑package high‑bandwidth memory (Xeon Max).

IAA/DSA/AMX: Intel on‑die accelerators (압축·스캔/데이터 이동/행렬·벡터).

AOL: Amortized Offcore Latency(“beyond hotness” 계열 지표).

TPP/DAMON/Chrono/Soar·Alto/Memtis: 대표 tiered‑memory/관측/정책 연구들.

CXL Type‑3: 메모리 확장 디바이스.

이 README를 바탕으로 바로 레포를 초기화할 수 있습니다. 원하시면 디렉터리 스캐폴딩, 기본 C 헤더(include/cmap.h), eBPF 스켈레톤, cmapd 스레딩 모델(ingest/merge/scan/migrate 워커), 벤치 드라이버까지 구체화해 드리겠습니다.