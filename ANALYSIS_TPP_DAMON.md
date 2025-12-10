# TPP/DAMON 오버헤드 분석 및 CMAP 재설계 검토

## 1. 기존 Hotness Tracking 방식별 오버헤드 분석

### 1.1 NUMA Balancing / TPP (Hint-Fault 기반)

**메커니즘:**
- PTE를 `PROT_NONE`으로 설정하여 페이지 접근 시 fault 발생
- fault handler에서 접근 정보 수집 + 필요시 마이그레이션

**오버헤드:**
| 항목 | 수치 | 출처 |
|------|------|------|
| CPU 오버헤드 | 2% (NUMA Balancing) | TPP 논문 |
| Hint fault 처리 | 수천 cycles/fault | 커널 문서 |
| TLB shootdown | 수백~수천 cycles | 시스템 의존 |
| 프로모션 속도 | TPP 대비 11x 느림 (NB) | TPP 논문 |

**문제점:**
1. **프로세스 컨텍스트 실행**: 스캔/마이그레이션이 사용자 실행을 직접 방해
2. **Latency spike**: fault 처리로 인한 예측 불가능한 지연
3. **샘플링 오버헤드**: 모든 페이지를 스캔하면 TB급에서 초 단위 소요

### 1.2 DAMON (Region-based Sampling)

**메커니즘:**
- 주소 공간을 region으로 분할
- 각 region에서 1개 페이지만 샘플링 (A-bit 확인)
- Adaptive region adjustment로 정확도 유지

**오버헤드:**
| 항목 | 수치 | 출처 |
|------|------|------|
| CPU 사용량 | < 1% (일반적) | DAMON 문서 |
| 메모리 오버헤드 | -0.39% | DAMON 문서 |
| 워크로드 slowdown | 0.63% | DAMON 문서 |
| 직접 방식 대비 | 3,159x ~ 94,242x 개선 | DAMON 논문 |

**문제점:**
1. **Region 가정 위반**: "인접 페이지가 유사한 접근 패턴" 가정이 깨지면 정확도 하락
2. **PTE A-bit 간섭**: Idle page tracking, reclaim과 동일 비트 사용 → 간섭
3. **TB급 스케일**: 대규모에서 PTE 워킹 시간 증가 (수 초 소요 가능)

### 1.3 PEBS (PMU Sampling)

**메커니즘:**
- LLC miss 이벤트를 하드웨어로 샘플링
- 버퍼에 기록 후 인터럽트로 처리

**오버헤드:**
| 항목 | 수치 | 출처 |
|------|------|------|
| 일반적 오버헤드 | < 1% | MTM 논문 |
| 고빈도 샘플링 | > 50% (10 LLC miss마다) | NeoMem |
| 컨텍스트 저장 | 200-300ns/sample | PEBS 연구 |
| 캐시 오염 | 버퍼 크기/샘플링 rate 의존 | PEBS 연구 |

**문제점:**
1. **Low coverage**: 저빈도 샘플링으로 hot page 누락
2. **Shadow effect**: 오버플로우~PEBS 활성화 사이 이벤트 누락
3. **샘플링 노이즈**: 짧은 시간에 유사 패턴 페이지가 다른 카운트

### 1.4 Chrono (CIT 기반)

**메커니즘:**
- PTE를 PROT_NONE으로 설정하고 타임스탬프 기록
- Page fault 시 CIT (Cold Identification Time) = fault_ts - scan_ts
- CIT가 threshold 이하면 hot

**장점:**
- Access frequency를 직접 측정 (300 access/min까지 감지 가능)
- TPP/AutoTiering보다 정밀한 측정

**오버헤드:**
- Hint fault 방식과 유사하나, thrashing monitor로 불필요한 마이그레이션 감소

---

## 2. 핵심 오버헤드 발생 지점 정리

```
┌─────────────────────────────────────────────────────────────────┐
│                    Hotness Tracking 오버헤드 분해               │
├─────────────────────────────────────────────────────────────────┤
│                                                                 │
│  1. 관측 (Observation)                                          │
│     ├─ PTE 스캔: O(pages) → TB급에서 수 초                      │
│     ├─ A-bit 클리어/체크: TLB flush 유발                        │
│     ├─ Hint fault: fault당 수천 cycles                         │
│     └─ PEBS 인터럽트: 버퍼 풀 시 처리                           │
│                                                                 │
│  2. 집계 (Aggregation)                                          │
│     ├─ 메타데이터 업데이트: 산발적 메모리 접근                   │
│     ├─ 통계 계산: CPU 연산                                       │
│     └─ Threshold 비교: 페이지별 반복                             │
│                                                                 │
│  3. 선별 (Selection)                                            │
│     ├─ Hot/Cold 분류: O(pages) 스캔                             │
│     └─ 후보 리스트 생성: 메모리 할당                             │
│                                                                 │
│  4. 마이그레이션 (Migration)                                    │
│     ├─ 페이지 복사: 메모리 대역폭                                │
│     ├─ PTE 업데이트: TLB shootdown                              │
│     └─ 메타데이터 동기화: 락 경합                                │
│                                                                 │
└─────────────────────────────────────────────────────────────────┘
```

---

## 3. CMAP가 실제로 오버헤드를 줄일 수 있는 부분

### 3.1 ✅ 줄일 수 있는 부분

| 단계 | 기존 문제 | CMAP 해결책 | 예상 효과 |
|------|----------|-------------|----------|
| **집계** | 산발적 메모리 접근 | HBM 칼럼형 버퍼 (연속 메모리) | 캐시 효율 ↑, TLB miss ↓ |
| **선별 스캔** | CPU 루프 O(pages) | IAA HW 스캔 + SIMD | 10-100x 빠름 (예상) |
| **마이그레이션** | 개별 move_pages | DSA 배치 이동 | 대역폭 효율 ↑ |
| **병합** | 스칼라 연산 | AMX/AVX-512 벡터화 | 처리량 ↑ |

### 3.2 ❌ 줄일 수 없는 부분 (관측 단계)

| 항목 | 이유 |
|------|------|
| **PTE A-bit 스캔** | 커널이 수행, 하드웨어 지원 없이는 불가피 |
| **Hint fault 처리** | CPU가 처리해야 함, 우회 불가 |
| **PEBS 샘플링** | 하드웨어 메커니즘, 변경 불가 |
| **TLB shootdown** | 아키텍처 요구사항 |

### 3.3 ⚠️ 주의: CMAP의 실제 위치

```
현재 CMAP 설계:

  ┌─────────────┐     ┌─────────────┐     ┌─────────────┐
  │  관측 계층   │ --> │  CMAP 계층  │ --> │  마이그레이션 │
  │ (TPP/DAMON) │     │ (집계/스캔) │     │   (DSA)     │
  └─────────────┘     └─────────────┘     └─────────────┘
        │                    │                   │
    오버헤드 큼           최적화 가능          최적화 가능
    (변경 어려움)
```

**핵심 문제**: 관측 단계의 오버헤드가 전체의 상당 부분을 차지하는데,
CMAP는 이 부분을 직접 개선하지 못함.

---

## 4. 재설계 제안: 오버헤드 감소 전략

### 4.1 전략 A: 관측 계층 최적화 (eBPF 기반)

**목표**: TPP/DAMON의 관측을 완전히 대체하지 않고, 저오버헤드 eBPF로 보완

```c
// 기존: 커널 TPP가 모든 페이지를 주기적 스캔
// 개선: eBPF로 fault 이벤트만 캡처 + 샘플링

SEC("tp/exceptions/page_fault_user")
int trace_fault(struct trace_event_raw_page_fault_user *ctx) {
    // 1/N 샘플링으로 오버헤드 제어
    if (bpf_get_prandom_u32() % SAMPLE_RATE != 0)
        return 0;

    struct cmap_event evt = {
        .pfn = extract_pfn(ctx),
        .timestamp = bpf_ktime_get_ns(),
    };
    bpf_ringbuf_output(&events, &evt, sizeof(evt), 0);
    return 0;
}
```

**장점**: 기존 커널 메커니즘 활용하면서 오버헤드 감소
**한계**: 여전히 커널의 PTE 스캔/fault 발생에 의존

### 4.2 전략 B: 2단계 관측 (DAMON + CMAP)

```
1단계: DAMON (저해상도, 저오버헤드)
    - 큰 region 단위로 hotness 대략 파악
    - Hot region만 식별

2단계: CMAP (고해상도, 선택적)
    - Hot region 내에서만 page-level 트래킹
    - IAA 스캔으로 세밀한 선별
```

**구현**:
```c
// DAMON에서 hot region 식별
void damon_callback(struct damon_region *r) {
    if (r->nr_accesses >= HOT_THRESHOLD) {
        // CMAP에 page-level 트래킹 요청
        cmap_enable_page_tracking(r->start, r->end);
    }
}
```

### 4.3 전략 C: Hybrid 관측 (PEBS + A-bit)

```
PEBS (저오버헤드, 저커버리지)    A-bit 스캔 (고오버헤드, 고커버리지)
        │                                │
        └────────────┬───────────────────┘
                     │
              CMAP 메타데이터 통합
                     │
                     v
            ┌────────────────┐
            │  칼럼형 버퍼    │  <- HBM, IAA 스캔 가능
            │  count | idle  │
            └────────────────┘
```

**핵심**: 여러 소스의 불완전한 정보를 CMAP에서 통합/보완

### 4.4 전략 D: 커널 모듈 (v2, 장기)

```c
// cmap.ko - 커널 내 구현
// A-bit 스캔 시 직접 CMAP 버퍼 업데이트

// page reclaim 경로에 hook
static int cmap_shrink_page(struct page *page) {
    uint64_t pfn = page_to_pfn(page);
    // HBM CMAP 버퍼에 직접 기록 (syscall 없이)
    cmap_columns[pfn].idle++;
    return 0;
}
```

**장점**: syscall/context switch 제거
**단점**: 커널 수정 필요, 유지보수 복잡

---

## 5. 현실적인 오버헤드 감소 예상

### 5.1 시나리오별 예상 효과

| 시나리오 | 기존 | CMAP 적용 | 개선율 |
|---------|------|-----------|--------|
| **스캔** (1TB 메모리) | ~1초 (CPU) | ~100ms (IAA) | ~10x |
| **메타데이터 업데이트** | 캐시 미스 多 | HBM 연속 | ~3-5x |
| **배치 마이그레이션** | 개별 syscall | DSA 배치 | ~5-10x |
| **관측** (PTE 스캔) | ~1초 | ~1초 (변화 없음) | 1x |

### 5.2 전체 파이프라인 예상

```
기존 (TPP 기준, 50ms epoch):
  관측: 30ms + 집계: 10ms + 스캔: 5ms + 마이그레이션: 5ms = 50ms

CMAP 적용 후 (v1):
  관측: 30ms + 집계: 3ms + 스캔: 0.5ms + 마이그레이션: 1ms = 34.5ms

  → 전체 약 30% 개선 (관측이 병목)

CMAP + 2단계 관측 (전략 B):
  관측: 10ms + 집계: 3ms + 스캔: 0.5ms + 마이그레이션: 1ms = 14.5ms

  → 전체 약 70% 개선
```

---

## 6. 수정된 구현 우선순위

### Phase 재조정

| 순서 | 내용 | 이유 |
|------|------|------|
| **1** | 2단계 관측 설계 (DAMON 연동) | 관측 오버헤드가 핵심 병목 |
| **2** | HBM 칼럼 버퍼 + SIMD 스캔 | 빠른 검증 가능 |
| **3** | eBPF 관측 (보조) | DAMON 데이터 보완 |
| **4** | IAA 스캔 | 스캔 가속 |
| **5** | DSA 마이그레이션 | 이동 가속 |

### 핵심 설계 변경

1. **CMAP는 "관측 대체"가 아닌 "관측 통합/최적화"**
   - TPP/DAMON/PEBS 데이터를 통합
   - 각 소스의 한계를 상호 보완

2. **2단계 해상도 (Region → Page)**
   - 1단계: DAMON으로 hot region 식별 (저오버헤드)
   - 2단계: CMAP으로 hot region 내 page-level 관리

3. **Adaptive 모니터링**
   - Hot region에만 집중적 모니터링
   - Cold region은 저빈도 스캔

---

## 7. 결론

### CMAP가 효과적인 영역:
- ✅ 메타데이터 집계/저장 (HBM 칼럼)
- ✅ Hot/Cold 선별 스캔 (IAA/SIMD)
- ✅ 배치 마이그레이션 (DSA)
- ✅ 다중 소스 데이터 통합

### CMAP만으로 부족한 영역:
- ❌ 관측 오버헤드 (PTE 스캔, fault 처리)
- ❌ TLB/캐시 오염

### 권장 접근법:
**DAMON (관측) + CMAP (집계/스캔/이동)** 조합으로
전체 파이프라인 최적화

---

## 참고 자료

- [TPP: Transparent Page Placement (ASPLOS 2023)](https://dl.acm.org/doi/10.1145/3582016.3582063)
- [DAMON: Data Access MONitor (Linux Kernel Docs)](https://docs.kernel.org/mm/damon/index.html)
- [NeoMem: CXL-Native Memory Tiering](https://arxiv.org/html/2403.18702v2)
- [Chrono: Meticulous Hotness Measurement (EuroSys 2025)](https://github.com/SJTU-DDST/chrono-project)
- [LWN: Improving hot-page detection](https://lwn.net/Articles/1016519/)
- [LWN: TPP Patches](https://lwn.net/Articles/876993/)
