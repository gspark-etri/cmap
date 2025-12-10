# CMAP Implementation Plan

## 개발 환경 요약
- **Target OS**: Linux only
- **Hardware**: Xeon Max (HBM + IAA + DSA 사용 가능)
- **eBPF**: C + libbpf
- **우선 지원 정책**: TPP, DAMON
- **에뮬레이션 모드**: 지원 (가속기 없는 환경에서도 테스트 가능)

---

## Phase 0: 프로젝트 기반 구축
**목표**: 빌드 시스템, 디렉터리 구조, 공용 타입 정의

### 0.1 디렉터리 구조 생성
```
cmap/
├── CMakeLists.txt              # 최상위 빌드
├── cmake/                      # CMake 모듈
│   ├── FindIAA.cmake
│   ├── FindDSA.cmake
│   └── FindLibbpf.cmake
├── include/cmap/               # Public headers
│   ├── cmap.h                  # 메인 API
│   ├── types.h                 # 공용 타입 (tier, predicate, bitset 등)
│   ├── error.h                 # 에러 코드
│   └── config.h                # 컴파일 타임 설정
├── src/                        # libcmap 구현
│   ├── core/                   # 핵심 로직
│   │   ├── context.c           # cmap_ctx 관리
│   │   ├── buffer.c            # HBM 칼럼 버퍼
│   │   ├── column.c            # 칼럼형 데이터 구조
│   │   └── numa.c              # NUMA/HBM 탐지
│   ├── scan/                   # 스캔 엔진
│   │   ├── scan.c              # 통합 스캔 인터페이스
│   │   ├── scan_simd.c         # AVX-512 fallback
│   │   └── scan_iaa.c          # IAA 가속
│   ├── migrate/                # 마이그레이션 엔진
│   │   ├── migrate.c           # 통합 인터페이스
│   │   ├── migrate_kernel.c    # move_pages fallback
│   │   └── migrate_dsa.c       # DSA 가속
│   ├── merge/                  # 병합 엔진
│   │   ├── merge.c             # 통합 인터페이스
│   │   ├── merge_simd.c        # AVX-512/AMX
│   │   └── merge_scalar.c      # scalar fallback
│   ├── accel/                  # 가속기 추상화
│   │   ├── accel.c             # 가속기 탐지/초기화
│   │   ├── iaa.c               # IAA 래퍼
│   │   ├── dsa.c               # DSA 래퍼
│   │   └── emulation.c         # 에뮬레이션 모드
│   └── ingest/                 # 데이터 수집
│       ├── ingest.c            # 통합 ingest
│       └── ringbuf.c           # eBPF ringbuf 수신
├── daemon/                     # cmapd
│   ├── CMakeLists.txt
│   ├── main.c                  # 데몬 진입점
│   ├── config.c                # 설정 파싱
│   ├── workers/                # 워커 스레드
│   │   ├── ingest_worker.c
│   │   ├── merge_worker.c
│   │   ├── scan_worker.c
│   │   └── migrate_worker.c
│   ├── policy/                 # 정책 엔진
│   │   ├── policy.c
│   │   ├── regulation.c        # Alto식 rate-limit
│   │   └── thresholds.c
│   └── metrics/                # 모니터링
│       ├── metrics.c
│       └── export.c            # Prometheus 등
├── ebpf/                       # eBPF 프로그램
│   ├── CMakeLists.txt
│   ├── include/                # 공용 eBPF 헤더
│   │   └── cmap_bpf.h
│   ├── src/
│   │   ├── page_fault.bpf.c    # 페이지 폴트 트래킹
│   │   ├── a_bit.bpf.c         # Access bit 스캔
│   │   └── perf_mem.bpf.c      # perf offcore proxy
│   └── skel/                   # 생성된 스켈레톤
├── adapters/                   # 정책 어댑터
│   ├── tpp/                    # TPP 어댑터
│   │   ├── tpp_adapter.c
│   │   └── tpp_adapter.h
│   └── damon/                  # DAMON 어댑터
│       ├── damon_adapter.c
│       └── damon_adapter.h
├── tools/                      # CLI 도구
│   ├── cmap_ingest.c
│   ├── cmap_scan.c
│   ├── cmap_migrate.c
│   ├── cmap_stats.c
│   └── cmap_bench.c            # 벤치마크
├── tests/                      # 테스트
│   ├── unit/
│   ├── integration/
│   └── emulation/              # 에뮬레이션 모드 테스트
├── docs/
└── scripts/
    ├── setup_hugepages.sh
    └── check_accel.sh
```

### 0.2 핵심 타입 정의
```c
// include/cmap/types.h

// 메모리 티어
typedef enum cmap_tier {
    CMAP_TIER_HBM = 0,      // High Bandwidth Memory
    CMAP_TIER_DDR = 1,      // Standard DDR
    CMAP_TIER_CXL = 2,      // CXL attached memory
    CMAP_TIER_COMPRESSED = 3,
    CMAP_TIER_MAX
} cmap_tier_t;

// 초기화 플래그
typedef enum cmap_flags {
    CMAP_FLAG_ACCEL_AUTO    = (1 << 0),  // 가속기 자동 탐지
    CMAP_FLAG_HBM_PIN       = (1 << 1),  // HBM에 버퍼 고정
    CMAP_FLAG_FALLBACK_SIMD = (1 << 2),  // SIMD fallback 허용
    CMAP_FLAG_EMULATION     = (1 << 3),  // 에뮬레이션 모드 강제
} cmap_flags_t;

// 데이터 소스
typedef enum cmap_src {
    CMAP_SRC_A_BIT,         // Access bit
    CMAP_SRC_PAGE_FAULT,    // Page fault events
    CMAP_SRC_DAMON,         // DAMON region samples
    CMAP_SRC_PERF_MEM,      // perf mem events
    CMAP_SRC_CUSTOM,
} cmap_src_t;

// 칼럼형 페이지 메타데이터 (SoA)
typedef struct cmap_columns {
    uint32_t *count;        // 샘플 카운트
    uint32_t *idle;         // idle time (epoch 단위)
    uint8_t  *tier;         // 현재 티어
    uint32_t *aol;          // Amortized Offcore Latency
    uint8_t  *epoch_ts;     // 마지막 업데이트 epoch
    size_t    capacity;     // 슬롯 수
    size_t    used;         // 사용 중인 슬롯
} cmap_columns_t;

// Predicate 연산자
typedef enum cmap_pred_op {
    CMAP_OP_GE,  // >=
    CMAP_OP_LE,  // <=
    CMAP_OP_GT,  // >
    CMAP_OP_LT,  // <
    CMAP_OP_EQ,  // ==
    CMAP_OP_NE,  // !=
} cmap_pred_op_t;

// 단일 조건
typedef struct cmap_condition {
    enum { CMAP_COL_COUNT, CMAP_COL_IDLE, CMAP_COL_AOL, CMAP_COL_TIER } column;
    cmap_pred_op_t op;
    uint32_t value;
} cmap_condition_t;

// Predicate (CNF/DNF 형태)
typedef struct cmap_predicate {
    cmap_condition_t *conditions;
    size_t num_conditions;
    bool is_or;  // true: OR, false: AND
} cmap_predicate_t;

// Bitset (스캔 결과)
typedef struct cmap_bitset {
    uint64_t *bits;
    size_t    num_bits;
    size_t    num_set;      // 1인 비트 수 (캐시)
} cmap_bitset_t;

// 정책 파라미터
typedef struct cmap_policy {
    uint32_t hot_threshold;     // count >= 이면 hot
    uint32_t cold_idle_ms;      // idle >= 이면 cold
    uint32_t aol_threshold;     // AOL 기반 임계값
    uint32_t epoch_ms;          // epoch 주기
    uint32_t rate_limit_mbps;   // 마이그레이션 rate limit
    uint32_t batch_size;        // 배치 크기
} cmap_policy_t;

// 통계
typedef struct cmap_stats {
    uint64_t pages_tracked;
    uint64_t pages_hbm;
    uint64_t pages_ddr;
    uint64_t pages_cxl;
    uint64_t migrations_up;     // DDR/CXL -> HBM
    uint64_t migrations_down;   // HBM -> DDR/CXL
    uint64_t scans_total;
    uint64_t scan_time_us;
    uint64_t migrate_time_us;
    // 가속기 사용 통계
    uint64_t iaa_ops;
    uint64_t dsa_ops;
    uint64_t simd_fallback_ops;
} cmap_stats_t;
```

### 0.3 빌드 시스템 (CMake)
- libbpf 의존성 탐지
- IAA/DSA SDK 탐지 (idxd-config, accel-config)
- AVX-512/AMX 지원 확인
- 에뮬레이션 모드 빌드 옵션

### 0.4 산출물
- [ ] 디렉터리 구조 생성
- [ ] CMakeLists.txt (최상위 + 각 서브디렉터리)
- [ ] include/cmap/*.h 헤더 파일
- [ ] 빌드 테스트 (빈 라이브러리 컴파일)

---

## Phase 1: CMAP 코어 - 버퍼 및 칼럼 관리
**목표**: HBM 버퍼 할당, 칼럼형 데이터 구조, 기본 NUMA 관리

### 1.1 NUMA/HBM 탐지 (src/core/numa.c)
```c
// HBM NUMA 노드 탐지
int cmap_numa_detect_hbm(int *hbm_nodes, int max_nodes);

// 노드별 메모리 정보
int cmap_numa_get_info(int node, struct cmap_numa_info *info);

// HBM인지 판별 (bandwidth 기반)
bool cmap_numa_is_hbm(int node);
```

### 1.2 HBM 버퍼 관리 (src/core/buffer.c)
```c
// HBM에 hugepage 기반 버퍼 할당
void* cmap_buffer_alloc_hbm(size_t size, int numa_node);

// mbind로 HBM에 고정
int cmap_buffer_pin_hbm(void *ptr, size_t size, int hbm_node);

// 버퍼 해제
void cmap_buffer_free(void *ptr, size_t size);
```

### 1.3 칼럼 구조체 관리 (src/core/column.c)
```c
// 칼럼 버퍼 초기화 (capacity 슬롯)
int cmap_columns_init(cmap_columns_t *cols, size_t capacity, int numa_node);

// 슬롯 확장
int cmap_columns_grow(cmap_columns_t *cols, size_t new_capacity);

// 특정 PFN에 대한 인덱스 조회/삽입
int cmap_columns_lookup(cmap_columns_t *cols, uint64_t pfn, size_t *idx);
int cmap_columns_insert(cmap_columns_t *cols, uint64_t pfn, size_t *idx);

// 칼럼 해제
void cmap_columns_destroy(cmap_columns_t *cols);
```

### 1.4 컨텍스트 관리 (src/core/context.c)
```c
struct cmap_ctx {
    uint32_t flags;
    cmap_columns_t columns;
    cmap_policy_t policy;
    cmap_stats_t stats;

    // NUMA 정보
    int hbm_node;
    int ddr_nodes[MAX_NUMA_NODES];
    int num_ddr_nodes;

    // 가속기 핸들
    struct iaa_ctx *iaa;
    struct dsa_ctx *dsa;
    bool emulation_mode;

    // 동기화
    pthread_rwlock_t columns_lock;
    pthread_mutex_t stats_lock;
};

cmap_ctx_t* cmap_init(uint32_t flags);
void cmap_close(cmap_ctx_t *ctx);
```

### 1.5 에뮬레이션 모드 기반 (src/accel/emulation.c)
```c
// 가속기 없이 동작하는 에뮬레이션 레이어
// - IAA 스캔 → memcpy + SIMD 스캔
// - DSA 이동 → move_pages syscall
// - 지연시간/대역폭 시뮬레이션 옵션

typedef struct cmap_emulation_config {
    bool simulate_latency;      // 가속기 지연 시뮬레이션
    uint32_t iaa_latency_us;    // IAA 연산당 지연
    uint32_t dsa_latency_us;    // DSA 연산당 지연
    uint32_t dsa_bandwidth_mbps; // DSA 대역폭 제한
} cmap_emulation_config_t;
```

### 1.6 산출물
- [ ] src/core/numa.c - NUMA/HBM 탐지
- [ ] src/core/buffer.c - HBM 버퍼 할당
- [ ] src/core/column.c - 칼럼 구조체
- [ ] src/core/context.c - 컨텍스트 관리
- [ ] src/accel/emulation.c - 에뮬레이션 기반
- [ ] 단위 테스트

---

## Phase 2: eBPF 관측 계층
**목표**: 페이지 접근 이벤트 수집, ringbuf 통신

### 2.1 공용 eBPF 헤더 (ebpf/include/cmap_bpf.h)
```c
// eBPF ↔ 유저공간 공유 구조체
struct cmap_event {
    uint64_t timestamp_ns;
    uint64_t pfn;           // Page Frame Number
    uint32_t pid;
    uint8_t  event_type;    // FAULT, ACCESS, DAMON_SAMPLE
    uint8_t  tier;          // 현재 티어 (알 수 있는 경우)
    uint16_t flags;
} __attribute__((packed));

// 이벤트 타입
enum cmap_event_type {
    CMAP_EVT_PAGE_FAULT = 1,
    CMAP_EVT_ACCESS_BIT = 2,
    CMAP_EVT_DAMON_SAMPLE = 3,
    CMAP_EVT_PERF_MEM = 4,
};
```

### 2.2 Page Fault 트래킹 (ebpf/src/page_fault.bpf.c)
```c
// mm:page_fault_user tracepoint 또는 fentry
// - 샘플링 (1/N)으로 오버헤드 제어
// - pfn 추출 후 ringbuf로 전송

SEC("tp/exceptions/page_fault_user")
int handle_page_fault(struct trace_event_raw_page_fault_user *ctx);
```

### 2.3 Access Bit 스캔 지원 (ebpf/src/a_bit.bpf.c)
```c
// /proc/pid/pagemap 접근 또는
// DAMON과 연동하여 A-bit 정보 수집
// kprobe 기반 접근 (필요시)
```

### 2.4 Ringbuf 수신 (src/ingest/ringbuf.c)
```c
// libbpf ring_buffer 폴링
struct ring_buffer* cmap_ringbuf_create(int map_fd);
int cmap_ringbuf_poll(struct ring_buffer *rb, int timeout_ms);

// 콜백 - 이벤트를 칼럼에 반영
int cmap_ringbuf_callback(void *ctx, void *data, size_t size);
```

### 2.5 Ingest 통합 (src/ingest/ingest.c)
```c
// 다양한 소스로부터 데이터 수집
int cmap_ingest(cmap_ctx_t *ctx, cmap_src_t src, const void *buf, size_t len);

// 배치 ingest (성능 최적화)
int cmap_ingest_batch(cmap_ctx_t *ctx, cmap_src_t src,
                      const struct cmap_event *events, size_t count);
```

### 2.6 산출물
- [ ] ebpf/include/cmap_bpf.h - 공용 헤더
- [ ] ebpf/src/page_fault.bpf.c - 페이지 폴트 트래킹
- [ ] ebpf/src/a_bit.bpf.c - A-bit 스캔
- [ ] src/ingest/ringbuf.c - ringbuf 수신
- [ ] src/ingest/ingest.c - ingest 통합
- [ ] 통합 테스트 (eBPF 로드 + 이벤트 수신)

---

## Phase 3: 스캔 엔진
**목표**: Predicate 기반 스캔, SIMD 최적화, IAA 가속

### 3.1 스캔 인터페이스 (src/scan/scan.c)
```c
// 통합 스캔 API
int cmap_scan(cmap_ctx_t *ctx, const cmap_predicate_t *pred, cmap_bitset_t *out);

// 내부: 백엔드 선택
static int scan_dispatch(cmap_ctx_t *ctx, const cmap_predicate_t *pred,
                         cmap_bitset_t *out);
```

### 3.2 SIMD 스캔 (src/scan/scan_simd.c)
```c
// AVX-512 기반 벡터화 스캔
// count >= threshold 같은 단순 조건 벡터화

int cmap_scan_simd_ge(const uint32_t *col, size_t len,
                      uint32_t threshold, uint64_t *bitset);

int cmap_scan_simd_le(const uint32_t *col, size_t len,
                      uint32_t threshold, uint64_t *bitset);

// 복합 조건 (AND/OR)
int cmap_scan_simd_compound(const cmap_columns_t *cols,
                            const cmap_predicate_t *pred,
                            cmap_bitset_t *out);
```

### 3.3 IAA 스캔 (src/scan/scan_iaa.c)
```c
// IAA scan/select 명령 활용
// - 압축 데이터에 대해 decompress+scan 단일 패스
// - 비압축 데이터에 대해 HW 스캔

int cmap_scan_iaa(struct iaa_ctx *iaa, const uint32_t *col, size_t len,
                  cmap_pred_op_t op, uint32_t threshold, uint64_t *bitset);

// 압축 칼럼 스캔
int cmap_scan_iaa_compressed(struct iaa_ctx *iaa, const void *compressed,
                             size_t compressed_len, cmap_pred_op_t op,
                             uint32_t threshold, uint64_t *bitset);
```

### 3.4 Bitset 연산 (src/scan/bitset.c)
```c
// Bitset 할당/해제
int cmap_bitset_alloc(cmap_bitset_t *bs, size_t num_bits);
void cmap_bitset_free(cmap_bitset_t *bs);

// AND/OR 연산 (SIMD 최적화)
void cmap_bitset_and(cmap_bitset_t *dst, const cmap_bitset_t *src);
void cmap_bitset_or(cmap_bitset_t *dst, const cmap_bitset_t *src);

// Popcount
size_t cmap_bitset_popcount(const cmap_bitset_t *bs);

// 이터레이터
int cmap_bitset_next_set(const cmap_bitset_t *bs, size_t *pos);
```

### 3.5 산출물
- [ ] src/scan/scan.c - 통합 스캔
- [ ] src/scan/scan_simd.c - AVX-512 스캔
- [ ] src/scan/scan_iaa.c - IAA 스캔
- [ ] src/scan/bitset.c - Bitset 연산
- [ ] 벤치마크 (SIMD vs IAA vs scalar)

---

## Phase 4: 마이그레이션 엔진
**목표**: 페이지 이동, DSA 가속, rate limiting

### 4.1 마이그레이션 인터페이스 (src/migrate/migrate.c)
```c
// 통합 마이그레이션 API
int cmap_migrate(cmap_ctx_t *ctx, const cmap_bitset_t *pages,
                 cmap_tier_t src, cmap_tier_t dst);

// 배치 마이그레이션 (내부)
static int migrate_batch(cmap_ctx_t *ctx, uint64_t *pfns, size_t count,
                         int src_node, int dst_node);
```

### 4.2 커널 API 마이그레이션 (src/migrate/migrate_kernel.c)
```c
// move_pages() syscall 래퍼
int cmap_migrate_move_pages(pid_t pid, uint64_t *pfns, size_t count,
                            int dst_node, int *status);

// process_madvise() for MADV_COLD/PAGEOUT
int cmap_migrate_madvise(pid_t pid, void *addr, size_t len, int advice);
```

### 4.3 DSA 마이그레이션 (src/migrate/migrate_dsa.c)
```c
// DSA memmove 디스크립터 배치
int cmap_migrate_dsa(struct dsa_ctx *dsa, uint64_t *src_addrs,
                     uint64_t *dst_addrs, size_t *sizes, size_t count);

// DSA 완료 대기
int cmap_migrate_dsa_wait(struct dsa_ctx *dsa, int timeout_ms);
```

### 4.4 Rate Limiting (src/migrate/regulation.c)
```c
// Alto식 마이그레이션 조절
typedef struct cmap_regulator {
    uint64_t budget_bytes;      // 현재 예산
    uint64_t max_rate_bps;      // 최대 rate
    uint64_t window_start_ns;   // 윈도우 시작
    uint64_t window_bytes;      // 윈도우 내 이동량
    pthread_mutex_t lock;
} cmap_regulator_t;

int cmap_regulator_acquire(cmap_regulator_t *reg, size_t bytes);
void cmap_regulator_release(cmap_regulator_t *reg, size_t bytes);
```

### 4.5 산출물
- [ ] src/migrate/migrate.c - 통합 마이그레이션
- [ ] src/migrate/migrate_kernel.c - move_pages 래퍼
- [ ] src/migrate/migrate_dsa.c - DSA 마이그레이션
- [ ] src/migrate/regulation.c - rate limiting
- [ ] 통합 테스트 (실제 페이지 이동)

---

## Phase 5: 병합 엔진 및 Epoch 관리
**목표**: 샘플 데이터 병합, decay, AMX 가속

### 5.1 병합 인터페이스 (src/merge/merge.c)
```c
// epoch 단위 병합
int cmap_merge_epoch(cmap_ctx_t *ctx);

// 샘플 배치 병합
int cmap_merge_samples(cmap_columns_t *cols, const struct cmap_event *events,
                       size_t count);
```

### 5.2 SIMD/AMX 병합 (src/merge/merge_simd.c)
```c
// AVX-512 벡터화 업데이트
void cmap_merge_count_add_simd(uint32_t *counts, const uint32_t *deltas, size_t n);

// Exponential decay (SIMD)
void cmap_merge_decay_simd(uint32_t *values, size_t n, float decay_factor);

// AMX 행렬 연산 (복잡한 가중치 병합)
void cmap_merge_weighted_amx(uint32_t *dst, const uint32_t *src,
                             const float *weights, size_t n);
```

### 5.3 Epoch 관리 (daemon/workers/merge_worker.c)
```c
// 주기적 epoch 처리
void* merge_worker_thread(void *arg);

// epoch 작업:
// 1. decay 적용
// 2. idle 카운터 증가
// 3. 통계 업데이트
```

### 5.4 산출물
- [ ] src/merge/merge.c - 병합 인터페이스
- [ ] src/merge/merge_simd.c - SIMD/AMX 병합
- [ ] daemon/workers/merge_worker.c - epoch 워커
- [ ] 성능 테스트

---

## Phase 6: 정책 어댑터 (TPP, DAMON)
**목표**: 기존 Linux 정책과 연동

### 6.1 TPP 어댑터 (adapters/tpp/)
```c
// TPP (Transparent Page Placement) 연동
// - /sys/kernel/mm/numa/ 파라미터 읽기
// - TPP 이벤트 파싱

typedef struct tpp_adapter {
    cmap_ctx_t *cmap;
    int numa_balancing_enabled;
    // ...
} tpp_adapter_t;

int tpp_adapter_init(tpp_adapter_t *adapter, cmap_ctx_t *cmap);
int tpp_adapter_sync(tpp_adapter_t *adapter);  // TPP 상태 동기화
```

### 6.2 DAMON 어댑터 (adapters/damon/)
```c
// DAMON 연동
// - /sys/kernel/mm/damon/ 인터페이스
// - DAMON region 샘플을 CMAP으로 변환

typedef struct damon_adapter {
    cmap_ctx_t *cmap;
    char *kdamond_path;
    int target_pid;
    // ...
} damon_adapter_t;

int damon_adapter_init(damon_adapter_t *adapter, cmap_ctx_t *cmap);
int damon_adapter_start(damon_adapter_t *adapter, pid_t target);
int damon_adapter_poll(damon_adapter_t *adapter);  // DAMON 결과 수집
```

### 6.3 산출물
- [ ] adapters/tpp/tpp_adapter.c
- [ ] adapters/damon/damon_adapter.c
- [ ] 예제 프로그램
- [ ] 통합 테스트

---

## Phase 7: 데몬 (cmapd) 완성
**목표**: 모든 컴포넌트 통합, 프로덕션 준비

### 7.1 데몬 구조
```c
// daemon/main.c
int main(int argc, char **argv) {
    // 1. 설정 파싱
    // 2. cmap_init()
    // 3. eBPF 프로그램 로드
    // 4. 워커 스레드 시작
    //    - ingest_worker (ringbuf 폴링)
    //    - merge_worker (epoch 처리)
    //    - scan_worker (주기적 스캔)
    //    - migrate_worker (마이그레이션 실행)
    // 5. 메트릭 서버 시작
    // 6. 시그널 대기
}
```

### 7.2 설정 파일
```yaml
# /etc/cmap/cmapd.yaml
general:
  hbm_pin: true
  emulation: false
  log_level: info

policy:
  epoch_ms: 50
  hot_threshold: 5
  cold_idle_ms: 1000
  rate_limit_mbps: 40000

accelerators:
  iaa: auto
  dsa: auto
  amx: true

adapters:
  tpp: enabled
  damon: enabled
```

### 7.3 메트릭 Export (daemon/metrics/)
```c
// Prometheus 형식 export
// GET /metrics
void metrics_export_prometheus(int client_fd, const cmap_stats_t *stats);
```

### 7.4 산출물
- [ ] daemon/main.c - 데몬 메인
- [ ] daemon/config.c - 설정 파싱
- [ ] daemon/workers/*.c - 워커 스레드들
- [ ] daemon/metrics/ - 메트릭 export
- [ ] systemd 서비스 파일
- [ ] 설정 파일 예제

---

## Phase 8: CLI 도구 및 테스트
**목표**: 운영 도구, 벤치마크, 테스트 스위트

### 8.1 CLI 도구
- `cmap_stats`: 실시간 통계 출력
- `cmap_scan`: 수동 스캔 실행
- `cmap_migrate`: 수동 마이그레이션
- `cmap_bench`: 성능 벤치마크

### 8.2 테스트 스위트
- 단위 테스트 (각 모듈)
- 통합 테스트 (eBPF + 데몬)
- 에뮬레이션 테스트 (가속기 없이)
- 스트레스 테스트

### 8.3 산출물
- [ ] tools/*.c
- [ ] tests/unit/*.c
- [ ] tests/integration/*.c
- [ ] tests/emulation/*.c
- [ ] CI/CD 설정

---

## 체크포인트 및 마일스톤

| 마일스톤 | Phase | 검증 기준 |
|---------|-------|----------|
| **M0** | Phase 0 | 빌드 성공, 빈 라이브러리 링크 |
| **M1** | Phase 1-2 | HBM 버퍼 할당 + eBPF 이벤트 수신 동작 |
| **M2** | Phase 3-4 | SIMD 스캔 + move_pages 마이그레이션 동작 |
| **M3** | Phase 5-6 | epoch 병합 + TPP/DAMON 어댑터 동작 |
| **M4** | Phase 7 | cmapd 데몬 안정 동작 |
| **M5** | Phase 8 | 전체 테스트 통과, 벤치마크 완료 |
| **M6** | 가속기 | IAA 스캔 + DSA 마이그레이션 동작 |

---

## 의존성 및 빌드 요구사항

### 필수
- Linux kernel >= 5.15 (BTF, ringbuf 지원)
- libbpf >= 1.0
- libnuma
- clang/llvm >= 14 (eBPF 컴파일)
- CMake >= 3.20
- GCC >= 11 (AVX-512 지원)

### 선택 (가속기)
- accel-config (IAA/DSA 설정)
- idxd driver 활성화
- AMX 지원 커널 (>= 5.16)

### 에뮬레이션 모드
- 위 가속기 없이도 동작
- SIMD fallback 사용
- 지연시간 시뮬레이션 옵션

---

## 위험 요소 및 대응

| 위험 | 영향 | 대응 |
|-----|-----|-----|
| IAA/DSA 드라이버 이슈 | 가속 불가 | SIMD fallback 자동 전환 |
| HBM 용량 부족 | 메타데이터 저장 불가 | 칼럼 압축, 샘플링 |
| eBPF 검증기 거부 | 관측 불가 | 단순화된 eBPF 대안 |
| 마이그레이션 폭주 | 성능 저하 | rate limiting 강화 |
