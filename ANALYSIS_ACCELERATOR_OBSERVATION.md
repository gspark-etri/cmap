# Intel 가속기를 활용한 관측(Observation) 오버헤드 개선 분석

## 1. 관측 단계 오버헤드 상세 분해

```
관측 오버헤드 = PTE 스캔 + A-bit 처리 + TLB Shootdown + Fault 처리
                  │           │            │              │
                  ▼           ▼            ▼              ▼
               O(pages)    per-page     broadcast      ~수천 cycles
               TB: 수 초     clear       all CPUs      per fault
```

### 각 단계별 특성

| 단계 | 작업 | 현재 방식 | 병목 원인 |
|------|------|----------|----------|
| **PTE 스캔** | 페이지 테이블 워킹 | CPU 순차 접근 | 메모리 latency, TLB miss |
| **A-bit 클리어** | PTE.Accessed = 0 | CPU 쓰기 | TLB shootdown 필요 |
| **TLB Shootdown** | 모든 CPU에 IPI | broadcast IPI | CPU 수에 비례 |
| **Fault 처리** | 예외 핸들러 | 커널 진입 | context switch 비용 |

---

## 2. Intel 가속기별 관측 개선 가능성

### 2.1 DSA (Data Streaming Accelerator)

**지원 연산:**
- `memmove`, `memcpy`, `memfill`, `memcmp`
- **`compare`**: 두 메모리 영역 비교 → 차이점 찾기
- **`dualcast`**: 하나의 소스를 두 목적지에 복사

**관측에 활용 가능한 시나리오:**

```c
// 시나리오 1: A-bit 배열 스냅샷 비교
// 이전 epoch의 A-bit 스냅샷과 현재 비교 → 변경된 페이지 찾기
dsa_compare(prev_snapshot, curr_snapshot, page_count, &diff_bitmap);

// 시나리오 2: Zero-page 감지 (QEMU에서 이미 사용 중)
// Live migration에서 zero page 체크를 DSA로 오프로드
dsa_compare_pattern(page_data, zero_pattern, page_size, &is_zero);
```

**한계:**
- ❌ PTE 직접 스캔 불가 (커널 메모리)
- ❌ A-bit 클리어 불가 (MMU 작업)
- ✅ 메타데이터 배열 비교는 가능

**예상 효과:** 메타데이터 스냅샷 비교 시 **2-3x 속도 향상**

---

### 2.2 IAA (In-Memory Analytics Accelerator)

**지원 연산:**
- `scan`: 조건에 맞는 요소 검색 → **비트마스크 출력**
- `select`: 비트마스크 기반 필터링
- `expand/extract`: 압축 데이터 처리
- Compression/Decompression

**관측에 활용 가능한 시나리오:**

```c
// 시나리오: 칼럼 데이터에서 조건 만족 페이지 추출
// count >= threshold 인 페이지 찾기
struct iaa_scan_desc {
    .src = count_column,        // uint32_t[]
    .src_width = 32,
    .operation = IAA_SCAN_GE,   // >=
    .operand = hot_threshold,
    .output = hot_bitmap,       // 비트마스크 출력
};
iaa_submit(&desc);

// 결과: hot_bitmap에 조건 만족하는 인덱스가 비트로 표시
```

**한계:**
- ❌ PTE 스캔 불가 (커널 주소 공간)
- ✅ 유저 공간 메타데이터 스캔 가능
- ✅ 칼럼 데이터 필터링 최적화

**예상 효과:** 메타데이터 스캔 시 **10-100x 속도 향상** (TB급 데이터)

---

### 2.3 Intel PML (Page Modification Logging)

**메커니즘:**
- VMX (가상화) 환경에서 EPT dirty bit 변경을 하드웨어가 자동 로깅
- 512개 GPA를 4KB 버퍼에 기록
- 버퍼 풀 시 VM-exit

**관측에 활용 가능한 시나리오:**

```c
// 가상화 환경에서 페이지 수정 자동 추적
// EPT dirty bit 설정 시 해당 GPA가 PML 버퍼에 기록
// → Write-protect 기반 tracking 대비 오버헤드 대폭 감소

// PML 버퍼 처리
void pml_buffer_full_handler() {
    for (i = 0; i < pml_index; i++) {
        uint64_t gpa = pml_buffer[i];
        mark_page_modified(gpa);
    }
}
```

**한계:**
- ❌ 비가상화 환경에서 사용 불가
- ❌ Access bit 아닌 Dirty bit만 추적
- ✅ VM 환경에서 write tracking 최적화

**예상 효과:** VM 환경에서 dirty page tracking **10x+ 오버헤드 감소**

---

### 2.4 CXL 디바이스 측 Hotness Tracking (NeoMem/HeteroMem)

**메커니즘:**
- CXL 메모리 컨트롤러에 하드웨어 프로파일러 내장
- LLC miss가 CXL로 전달될 때 디바이스가 직접 추적
- Sketch 기반 hot page 감지

**구현 예시 (NeoProf):**

```
┌─────────────────────────────────────────────┐
│           CXL Memory Controller             │
│  ┌───────────────────────────────────────┐  │
│  │            NeoProf Unit               │  │
│  │  ┌─────────┐  ┌─────────┐  ┌───────┐  │  │
│  │  │ Access  │→ │ Sketch  │→ │ Hot   │  │  │
│  │  │ Counter │  │ Detector│  │ Buffer│  │  │
│  │  └─────────┘  └─────────┘  └───────┘  │  │
│  └───────────────────────────────────────┘  │
│                     │                        │
│                     ▼                        │
│              MMIO Interface                  │
└─────────────────────────────────────────────┘
           │
           ▼
    Host CPU reads hot page list
    (minimal overhead: 0.021%)
```

**장점:**
- ✅ 호스트 CPU 오버헤드 거의 없음 (0.021%)
- ✅ CXL 메모리 접근을 직접 관측 (정확도 높음)
- ✅ TLB/LLC miss 상관관계 문제 해결

**한계:**
- ❌ CXL Type-3 디바이스 필요 (아직 제한적)
- ❌ HBM/DDR 접근은 추적 불가 (CXL 경로만)

---

## 3. 관측 오버헤드 개선 전략

### 3.1 전략 A: "PTE 스캔 우회" - 간접 관측

**아이디어:** PTE를 직접 스캔하지 않고, 다른 신호를 활용

```
┌──────────────────────────────────────────────────────────────┐
│                    간접 관측 접근법                           │
├──────────────────────────────────────────────────────────────┤
│                                                              │
│  [기존]                      [간접 관측]                      │
│  PTE.A-bit 스캔              Page Fault 샘플링 (eBPF)        │
│  → O(pages) 순회              → 이벤트 기반, O(faults)        │
│  → CPU 집약적                 → 저오버헤드                    │
│                                                              │
│  PEBS LLC miss               DSA 스냅샷 비교                 │
│  → 저커버리지                 → 배치 처리, 오프로드           │
│                                                              │
└──────────────────────────────────────────────────────────────┘
```

**구현:**
```c
// 1. eBPF로 page fault 이벤트 수집 (샘플링)
SEC("tp/exceptions/page_fault_user")
int trace_fault(void *ctx) {
    if (sample()) {  // 1/100 샘플링
        emit_event(pfn, timestamp);
    }
    return 0;
}

// 2. 주기적으로 A-bit 스냅샷 (커널 스레드)
// 빈도를 낮추고, DSA로 이전 스냅샷과 비교
void epoch_snapshot() {
    copy_a_bits_to_buffer(curr_snapshot);  // 저빈도
    dsa_compare_async(prev_snapshot, curr_snapshot, &diff);
}

// 3. PEBS로 LLC miss 보완
// 샘플링 기반이지만 추가 커버리지 제공
```

---

### 3.2 전략 B: "2단계 계층적 관측"

**아이디어:** DAMON의 region 단위 + CMAP의 page 단위 결합

```
┌─────────────────────────────────────────────────────────────┐
│               2단계 계층적 관측                              │
├─────────────────────────────────────────────────────────────┤
│                                                             │
│  Level 1: DAMON (Region, 저빈도)                            │
│  ┌─────────────────────────────────────────────────────┐    │
│  │  Region A    Region B    Region C    Region D       │    │
│  │  [hot]       [cold]      [warm]      [cold]         │    │
│  └─────────────────────────────────────────────────────┘    │
│       │                         │                           │
│       ▼                         ▼                           │
│  Level 2: CMAP (Page, 선택적)                               │
│  ┌─────────────┐          ┌─────────────┐                   │
│  │ Hot Region  │          │ Warm Region │                   │
│  │ page-level  │          │ page-level  │                   │
│  │ tracking    │          │ tracking    │                   │
│  └─────────────┘          └─────────────┘                   │
│       │                         │                           │
│       └──────────┬──────────────┘                           │
│                  ▼                                          │
│           IAA scan → hot pages                              │
│                                                             │
└─────────────────────────────────────────────────────────────┘
```

**효과:**
- Level 1: 전체 주소 공간 O(regions) ≪ O(pages)
- Level 2: Hot region만 O(hot_pages) ≪ O(all_pages)
- IAA: 선별된 데이터에 HW 스캔

---

### 3.3 전략 C: "가상화 기반 관측" (PML 활용)

**아이디어:** 애플리케이션을 경량 VM/컨테이너로 실행하고 PML 활용

```
┌─────────────────────────────────────────────────────────────┐
│              PML 기반 하드웨어 관측                          │
├─────────────────────────────────────────────────────────────┤
│                                                             │
│  ┌──────────────────┐                                       │
│  │   Application    │  ← 경량 VM 또는 VMFUNC 샌드박스        │
│  │   (Guest)        │                                       │
│  └────────┬─────────┘                                       │
│           │ memory access                                   │
│           ▼                                                 │
│  ┌──────────────────┐                                       │
│  │      EPT         │  ← EPT A/D bits 하드웨어 관리         │
│  │  (Extended PT)   │                                       │
│  └────────┬─────────┘                                       │
│           │ dirty bit set                                   │
│           ▼                                                 │
│  ┌──────────────────┐                                       │
│  │   PML Buffer     │  ← 하드웨어가 자동으로 GPA 기록        │
│  │  (512 entries)   │                                       │
│  └────────┬─────────┘                                       │
│           │ buffer full                                     │
│           ▼                                                 │
│  ┌──────────────────┐                                       │
│  │  CMAP Ingest     │  ← 배치 처리                          │
│  └──────────────────┘                                       │
│                                                             │
└─────────────────────────────────────────────────────────────┘
```

**장점:**
- 하드웨어가 자동으로 수정 페이지 로깅
- Write-protect 방식 대비 오버헤드 대폭 감소
- Accessed bit도 EPT에서 관리 가능

**단점:**
- 가상화 오버헤드 (경량 VM 필요)
- Bare-metal 환경에서는 적용 어려움

---

### 3.4 전략 D: "CXL 디바이스 측 관측" (미래)

**아이디어:** CXL 메모리가 있다면, 디바이스가 직접 hotness 추적

```
┌──────────────────────────────────────────────────────────────┐
│            CXL 디바이스 측 관측 (NeoMem 스타일)               │
├──────────────────────────────────────────────────────────────┤
│                                                              │
│  Host CPU                                                    │
│  ┌────────────────────────────────┐                          │
│  │  Application                   │                          │
│  │  ┌──────┐  ┌──────┐  ┌──────┐  │                          │
│  │  │ HBM  │  │ DDR  │  │ CXL  │  │  ← 3-tier 메모리         │
│  │  └──────┘  └──────┘  └──┬───┘  │                          │
│  └─────────────────────────┼──────┘                          │
│                            │ LLC miss to CXL                 │
│                            ▼                                 │
│  CXL Device ═══════════════════════════════════════          │
│  ┌────────────────────────────────────────────────┐          │
│  │  CXL Memory Controller                         │          │
│  │  ┌──────────────────────────────────────────┐  │          │
│  │  │  HW Profiler (NeoProf)                   │  │          │
│  │  │  - Access counter per page               │  │          │
│  │  │  - Sketch-based hot detection            │  │          │
│  │  │  - Hot page buffer (MMIO readable)       │  │          │
│  │  └──────────────────────────────────────────┘  │          │
│  └────────────────────────────────────────────────┘          │
│                            │                                 │
│                            ▼                                 │
│  CMAP: reads hot page list via MMIO (0.021% overhead)        │
│                                                              │
└──────────────────────────────────────────────────────────────┘
```

**현재 상황:**
- OCP에서 Hotness Tracking 표준화 진행 중
- NeoMem 논문에서 FPGA 기반 프로토타입 검증
- 상용 CXL Type-3 디바이스는 아직 제한적

---

## 4. Xeon Max 환경에서의 현실적 접근

Xeon Max 환경 (HBM + DDR + IAA + DSA)에서 가능한 조합:

### 4.1 권장 구성

```
┌─────────────────────────────────────────────────────────────┐
│          Xeon Max 환경 최적화된 CMAP 아키텍처               │
├─────────────────────────────────────────────────────────────┤
│                                                             │
│  관측 계층 (Observation)                                    │
│  ├─ DAMON: region 단위 저오버헤드 모니터링                  │
│  ├─ eBPF: page fault 샘플링 (보조)                          │
│  └─ PEBS: LLC miss 샘플링 (보조)                            │
│           │                                                 │
│           ▼                                                 │
│  집계 계층 (Aggregation)                                    │
│  ├─ HBM 칼럼 버퍼: 연속 메모리, 캐시 효율적                 │
│  └─ AMX/AVX-512: 벡터화 병합                                │
│           │                                                 │
│           ▼                                                 │
│  스캔 계층 (Selection)                                      │
│  └─ IAA: 칼럼 데이터 HW 스캔 → 비트마스크                   │
│           │                                                 │
│           ▼                                                 │
│  마이그레이션 계층 (Migration)                              │
│  └─ DSA: 배치 페이지 이동                                   │
│                                                             │
└─────────────────────────────────────────────────────────────┘
```

### 4.2 단계별 적용 효과

| 계층 | 기존 | 최적화 후 | 사용 기술 | 개선율 |
|------|------|----------|----------|--------|
| 관측 | 100% | 30-50% | DAMON 2단계 | ~2x |
| 집계 | 100% | 20-30% | HBM + AMX | ~3-5x |
| 스캔 | 100% | 5-10% | IAA | ~10-20x |
| 이동 | 100% | 30-50% | DSA | ~2-3x |
| **전체** | 100% | **20-30%** | - | **~3-5x** |

---

## 5. 결론 및 권장사항

### 5.1 관측 오버헤드 개선 가능 여부

| 접근법 | 가능 여부 | 개선 정도 | 비고 |
|--------|----------|----------|------|
| IAA로 PTE 스캔 | ❌ 불가능 | - | IAA는 유저 데이터만 |
| DSA로 PTE 스캔 | ❌ 불가능 | - | DSA도 유저 데이터만 |
| DSA로 스냅샷 비교 | ✅ 가능 | 2-3x | 메타데이터 비교 |
| IAA로 메타 스캔 | ✅ 가능 | 10-20x | 칼럼 데이터 필터링 |
| PML (VM 환경) | ✅ 가능 | 10x+ | 가상화 필요 |
| CXL HW Tracker | ✅ 가능 | ~100x | CXL 디바이스 필요 |
| DAMON 2단계 | ✅ 가능 | 2-3x | 소프트웨어 최적화 |

### 5.2 핵심 인사이트

1. **Intel 가속기(IAA/DSA)는 PTE 스캔 자체를 대체할 수 없음**
   - 커널 메모리/하드웨어 MMU 영역이라 접근 불가

2. **가속기는 "관측 후 처리"를 최적화**
   - 수집된 메타데이터의 집계/스캔/이동은 크게 개선 가능

3. **관측 자체의 개선은 다른 접근이 필요**
   - DAMON 2단계 (region → page)
   - VM 환경에서 PML 활용
   - 미래: CXL 디바이스 측 HW tracking

### 5.3 권장 구현 순서

```
Phase 1: 기본 구조 + DAMON 연동 + SIMD 스캔
         → 관측은 DAMON에 위임, 후처리 최적화

Phase 2: IAA 스캔 + DSA 마이그레이션
         → 집계/스캔/이동 가속

Phase 3: eBPF 보조 관측 + PEBS 통합
         → 다중 소스 데이터 통합

Phase 4: (선택) PML 지원 (VM 환경)
         → 하드웨어 관측 활용

Phase 5: (미래) CXL HW Tracker 연동
         → 디바이스 측 프로파일링
```

---

## 참고 자료

- [Intel IAA Architecture Specification](https://cdrdv2-public.intel.com/721858/350295-iaa-specification-R03.pdf)
- [Intel DSA User Guide](https://cdrdv2-public.intel.com/759709/353216-data-streaming-accelerator-user-guide-003.pdf)
- [Intel PML (Page Modification Logging)](https://xem.github.io/minix86/manual/intel-x86-and-64-manual-vol3/o_fe12b1e2a880e0ce-1159.html)
- [NeoMem: CXL-Native Memory Tiering](https://arxiv.org/html/2403.18702v2)
- [OCP CMS Hotness Tracking Requirements](https://www.opencompute.org/documents/ocp-cms-hotness-tracking-requirements-white-paper-pdf-1)
- [Linux DAMON Documentation](https://docs.kernel.org/mm/damon/design.html)
- [QEMU DSA Zero Page Checking](https://patchew.org/QEMU/20240425022117.4035031-1-hao.xiang@linux.dev/)
