# Postmortem: The Windows 11 ARM64 Freeze (`LDXP`/`STXP` ABA Bug in `ExpInterlockedPopEntrySList`)

> **TL;DR:** An intermittent, hard-to-reproduce Windows 11 ARM64 freeze (~2.45M exceptions/sec, 100% CPU on all 4 vCPUs) turned out **not** to be an MMU/TLB bug or a disk deadlock — it was a classic **LL/SC ABA concurrency bug** in our 128-bit `LDXP`/`STXP` emulation. Unlike x86-64, Windows 11 ARM64's kernel `SLIST` (`ExpInterlockedPopEntrySList`) stores only `{Depth, Head}` with **no sequence number**, relying on ARM64 hardware LL/SC failing on *any* intervening store. Emulating `LDXP`/`STXP` with a value-only 128-bit `CASPAL` allowed an ABA race under SMP load, corrupting a driver lookaside list with `0x0150f204` and trapping all 4 vCPUs in an infinite `KiCheckForSListAddress` retry loop.
>
> **Commits:** Diagnostic dump [`ccc2906`](../core/exception.c) · Fix & regression test [`cb1f4f3`](../core/memop.c) · Related SMP `TLBI` hardening [`1dfbb4b`](../core/mmu.c), [`032df30`](../core/mmu.c)

---

## 1. The Symptom

While running unmodified Windows 11 24H2 ARM64 on DGX Spark (4 or 8 vCPUs, 4.5 GB RAM), the guest would occasionally freeze completely — usually after several minutes of heavy browsing (Edge + Settings + Store) or during **Start $\to$ Shut down**.

When frozen:
- The UI stopped updating completely.
- Every vCPU thread on the host was pinned at **100% user CPU** (`state=R` in `/proc/<pid>/task/*/stat`).
- `--stats 5` showed a massive exception storm:
  ```text
  exc ~2,450,000/s   (normal desktop is 20,000–130,000/s)
  wfi 0/s (0% idle)
  last exc: esr=96000005 (ec=25) far=150f204 elr=fffff803ffa2e058 spsr=80000044
  ```
- Decoding that exception:
  - `EC = 0x25`: **Data Abort from EL1** (kernel mode).
  - `DFSC = 0x05`: **Translation fault at Level 1** (sometimes `0x06` Level 2 or `0x07` Level 3).
  - `FAR = 0x150f204`: a low, unaligned user-range address (`~22 MB`).
  - `SPSR = 0x80000044`: `EL1t` (`SPSel=0`), `PAN=0`, `I=0` (IRQs enabled).

---

## 2. Phase 1 — Ruling Out the Obvious Suspects

Before jumping to conclusions, we systematically eliminated four plausible hypotheses:

| Hypothesis | How We Tested It | Verdict |
|---|---|---|
| **Too many vCPUs (`--cpus 8`)** | Reproduced at **4 vCPUs**. | **Ruled out.** (SMP *is* required, though — 1 vCPU never hits it.) |
| **NVMe `fsync` stalls under `dev_mu`** | Ran the entire session under `strace -f --seccomp-bpf -T -e trace=fsync,fdatasync` (`scripts/trace_freeze.sh run`). | **Ruled out.** All 955 flushes finished in $\le 16\text{ ms}$. |
| **Mutex/condvar deadlock in the emulator** | Sampled `/proc/<pid>/task/*/stat` and `wchan` 2 seconds apart during a freeze. | **Ruled out.** All 4 vCPU threads were in `R` burning 100% user CPU; no thread was blocked in the kernel. |
| **Stale TLB or MMU walker bug** | Added a built-in `FAULT LOOP` detector (`core/exception.c`) that walks guest RAM page tables directly on the 20,000th identical abort. | **Ruled out** (see Phase 2 — the page tables in RAM were genuinely all-zero `INVALID`!). |

> **Lesson 1:** Memory pressure (94% of 4.5 GB RAM) was a **trigger**, not the root cause. High churn makes the kernel allocate and free lookaside-list objects across all 4 vCPUs thousands of times per second, widening the race window.

---

## 3. Phase 2 — Detecting It with `fault_loop_report()`

Because the freeze was intermittent and happened inside a closed-source OS kernel (`ntoskrnl.exe`) with no kernel debugger attached, we added an in-engine **fault-loop detector** in `core/exception.c` (`hv_raise_abort()` $\to$ `fault_loop_track()`):

- Zero overhead on normal runs: tracks `(pc, va, fsc_class, count)` per vCPU in a static array.
- If any vCPU takes **20,000 identical aborts in a row**, `fault_loop_report()` prints:
  1. `pc`, `elr_el1`, `spsr_el1`, `daif`, `PAN`, `SCTLR`, `TCR`, `TTBR0`, `TTBR1`, and active `ASID`.
  2. The **raw L0–L3 page-table descriptors read directly from guest physical RAM**, plus fresh `hv_mmu_walk()` results for EL1 and EL0.
  3. (Added in `ccc2906`) The **8 instruction words around `pc`** (`pc - 16 .. pc + 12`), **`x0..x15`, `sp`, `fp`, `lr`**, **`[x0]` (16 bytes)**, and a **kernel frame-pointer backtrace**.

### The First Clue That Changed Everything
On the very first capture, two details jumped off the screen:

1. **The guest RAM page tables really WERE unmapped:**
   ```text
   L0 [  0] @pa 1217c1000 = a0e000012d7eef03 table
   L1 [  0] @pa 12d7ee000 = 0000000000000000 INVALID
   ```
   So our MMU walker was **100% right** — `0x150f204` was genuinely unmapped across 3 different processes (`ASID 6144`, `53952`, `23041`).

2. **`elr` was 8 bytes *earlier* than `pc`:**
   ```text
   pc  = fffff801ae22e058   insn = f940012a (ldr x10, [x9])
   elr = fffff801ae22e050   (pc - 8!)
   ```
   Why was that a massive clue? Because `fault_loop_report()` runs **before** `hv_take_exception()` overwrites `cpu->elr_el1 = pc`. On fault #19,999, `hv_take_exception()` set `ELR_EL1 = ...e058`. Yet by fault #20,000, `ELR_EL1` held **`...e050`**!

   That proved Windows's own `KiDataAbortException` handler was catching the abort at `...e058` and **deliberately rewriting `ELR_EL1` to `...e050` (8 bytes earlier) before `ERET`**.

   In all of Windows ARM64 `ntoskrnl.exe`, there is one famous place that does this: **`KiCheckForSListAddress`** inside `KiDataAbortException`, which handles benign races in lock-free **`ExpInterlockedPopEntrySList`**!

---

## 4. Phase 3 — The Smoking Gun Capture

Running an automated 30-minute headless stress test (Edge tabs + Settings + PowerShell memory churn) with `ccc2906` caught the freeze at **`t = 1349s`** and printed the exact bytes from live guest RAM:

```text
winvm: FAULT LOOP on cpu 2: 20000 identical data aborts in a row (fsc 05) at el1 pc fffff801ae22e058 insn f940012a va 150f204
    daif 40 pstate_extra 0 (PAN 0) spsr 80000044 elr fffff801ae22e050
    code around pc: 00000000 00000000 c87f2408 b40000e9 *f940012a d1000508 c82b2808 35ffff6b
    x0..x7:  fffff801a7765400 50 50 28 0 ffffab8920625eec 1 10
    x8..x15: 1b 150f204 ffffab8920625ed0 76 2e ffffab8924095320 ffffab891a7bb280 fffff801a773f650
    sp fffff88aaac19ca0 fp fffff88aaac19ca0 lr fffff801adf719a4
    [x0]: 000000000000001b 000000000150f204
```

Decoding `code around pc` word-for-word gave the exact `ntoskrnl.exe` function:

```asm
fffff801ae22e050:  c87f2408   ldxp  x8, x9, [x0]        ; ExpInterlockedPopEntrySListResume
fffff801ae22e054:  b40000e9   cbz   x9, +28               ; empty list -> return NULL
fffff801ae22e058:  f940012a   ldr   x10, [x9]           ; ExpInterlockedPopEntrySListFault (x10 = Head->Next)
fffff801ae22e05c:  d1000508   sub   x8, x8, #1          ; Depth-- (NO sequence number!)
fffff801ae22e060:  c82b2808   stxp  w11, x8, x10, [x0]  ; atomically store {Depth-1, Head->Next}
fffff801ae22e064:  35ffff6b   cbnz  w11, -20            ; retry from ldxp if exclusive lost
```

And `[x0]` (a driver `NPAGED_LOOKASIDE_LIST` `SLIST_HEADER` at `fffff801a7765400`) contained:
- `q[0]` (`Depth`) = `0x000000000000001b` (`27`)
- `q[1]` (`Head`)  = **`0x000000000150f204`** — a non-pointer constant!

---

## 5. Phase 4 — How the ABA Bug Happened

### Why ARM64 `SLIST` Is Different from x86-64
- On **x86-64**, `ExpInterlockedPopEntrySList` uses **`cmpxchg16b`** (Compare-And-Swap, which *is* vulnerable to ABA). Therefore, x86-64's `SLIST_HEADER` packs a **monotonic sequence counter** alongside `Depth` and `NextEntry` so ABA cannot match.
- On **ARM64**, `ExpInterlockedPopEntrySList` uses **LL/SC (`ldxp` / `stxp`)**. Real ARM64 hardware tracks a per-core **exclusive monitor** on the cacheline: *any* store from another core to `[x0]` clears the monitor and forces `stxp` to fail (`w11 = 1`), even if the memory value later returns to the exact same bits. Because hardware LL/SC is **ABA-immune**, Windows 11 ARM64's `SLIST_HEADER` stores **only `{Depth, Head}`** (`sub x8, x8, #1` on pop, `add x8, x8, #1` on push) with **no sequence counter**!

### Why Our Old JIT Emulation Broke That Guarantee
Previously, `translate_excl_pair()` in `core/translate.c` emulated `LDXP`/`STXP` the QEMU way:
- `LDXP` loaded `{v0, v1}` and saved them in `cpu->excl_val[0..1]`.
- `STXP` executed a **value-only 128-bit `CASPAL`** comparing `[x0]` against `cpu->excl_val[0..1]`.

There was even a comment in `core/translate.c` noting: *"only an ABA change goes unnoticed."* Under macOS/xnu that hadn't triggered; under Windows 11 ARM64's lock-free lookaside lists, it was fatal:

```mermaid
sequenceDiagram
    participant C0 as vCPU 0 (Pop)
    participant H as SLIST [x0]
    participant C1 as vCPU 1 (Pop/Use/Push)

    Note over H: Initially {Depth=27, Head=A}<br/>List: A -> B -> C
    C0->>H: ldxp x8, x9, [x0]
    Note over C0: Saves EXCL_VAL = {27, A}<br/>Reads x10 = A->Next = B<br/>(preempted before stxp!)
    C1->>H: Pop A -> {26, B}
    C1->>H: Pop B -> {25, C}
    Note over C1: Allocates B as live object!<br/>Writes 0x0150f204 at B+0
    C1->>H: Push D -> {26, D}
    C1->>H: Push A -> {27, A} (A->Next = D)
    Note over H: [x0] is {27, A} again! (ABA)
    C0->>H: stxp {26, B} (emulated via CASPAL)
    Note over C0,H: BUG: CASPAL sees {27, A} == EXCL_VAL<br/>and SUCCEEDS! Writes {26, B} into [x0]!
    C1->>H: Next Pop pops in-use B,<br/>reads B+0 = 0x0150f204,<br/>writes {25, 0x0150f204} into [x0]!
    Note over C0,C1: Every vCPU now faults on ldr x10, [0x0150f204]<br/>KiCheckForSListAddress redirects ELR -> ldxp forever!
```

That explains **every single mystery** at once:
1. **Why `0x0150f204` was identical across 3 different boots a month apart (Nov 13, Nov 27, Dec 7):** `0x0150f204` is the constant header/flags value at offset `+0` of that driver's lookaside-allocated struct (overlapping `SLIST_ENTRY.Next`).
2. **Why it only happened under SMP load / Shutdown:** ABA requires another vCPU to pop and push the same lookaside list between `ldxp` and `stxp`.
3. **Why it produced 2.45M exc/s forever instead of a BSOD:** Because `KiCheckForSListAddress` assumes a fault at `ExpInterlockedPopEntrySListFault` (`ldr x10, [x9]`) is a harmless transient race (another CPU freed `x9` before `stxp`), so it silently retries from `ldxp` forever — never realizing `[x0]` itself now holds `0x0150f204`!

---

## 6. Phase 5 — The Fix (`HvExclStripe` in `cb1f4f3`)

### Why a Naive Version Check Isn't Enough
If `STXP` checked a per-cacheline version counter *without* holding a lock across the check and the `CAS128`, another vCPU could still sneak in an ABA between the version check and the `CAS128`.

### The Airtight Solution: 64-Stripe Seqlock + Spinlock
We added a 4 KB cacheline-aligned stripe table to `HvMachine` (`core/machine.h`), indexed by the host cacheline address `((uintptr_t)host >> 6) & 63`:

```c
#define HV_EXCL_STRIPES 64
typedef struct HvExclStripe {
    uint32_t lock;
    uint64_t ver;   /* even = quiescent; odd = store in progress; +2 per store */
} __attribute__((aligned(64))) HvExclStripe;
```

All exclusive pairs (`LDXP`/`STXP`) are routed through `do_exclusive()` in `core/memop.c`:

1. **On `LDXP` (lock-free seqlock read):**
   - Loop until `ver = st->ver` is even.
   - Read the 16-byte pair via `ldp` + `acquire` fence.
   - Re-read `st->ver`; retry if it changed.
   - Record `(va, bytes, host, ver, v0, v1)` on `HvCpu`.
2. **On `STXP` (short ~5 ns striped spinlock):**
   - Acquire `st->lock`.
   - Verify `cpu->excl_addr == va && cpu->excl_size == bytes && cpu->excl_host == host && st->ver == cpu->excl_ver`.
   - If `st->ver` moved at all, **fail immediately (`w_rs = 1`)** without touching `st->ver` or memory — **100% ABA-immune**.
   - Otherwise, set `st->ver = ver + 1` (odd), execute 128-bit `__atomic_compare_exchange_n` (which also catches any non-LL/SC store that modified `[host]`), set `st->ver = ver + 2` (even), and unlock `st->lock`.

### Verification
- Added `test_excl_pair_aba()` in `tests/test_mem.c`, which reproduces the exact 2-CPU `{27, A} -> {26, B} -> {27, A}` `LDXP`/`STXP` ABA sequence and asserts that CPU 0's `STXP` fails (`w11 == 1`) and leaves `{27, A}` untouched.
- All 8 test suites (`make test-core`), `make android-lib`, and the Android debug APK build pass with zero warnings.

---

## 7. Upstream Impact (`WindowsiOS` vs. `WindowsPixel`)

This bug was **not** introduced during the Linux/Android port — it exists identically in upstream **WindowsiOS**:

- Both `translate_excl_pair()` in `core/translate.c` (value-only `CASPAL` for `LDXP`/`STXP`) and `do_exclusive()` in `core/memop.c` (value-only `CAS128` without a version counter) came unmodified from the original upstream `WindowsiOS` import (`5bb57ea`).
- The Linux/Android porting commit (`3748c83`) did not alter either function.

### Why It Likely Went Unnoticed on iOS
1. **Narrow multi-vCPU timing window:** Hitting the ABA requires one vCPU to stall between `LDXP` and `STXP` while other vCPUs perform 4–5 pop/push operations on the *same* `NPAGED_LOOKASIDE_LIST` and return `{Depth, Head}` to the exact same 128-bit value while the popped object `B` is overwritten. Even under continuous automated stress on DGX Spark, it took ~22 minutes to trigger.
2. **Higher SMP contention on DGX Spark:** Faster host cores and sustained desktop multitasking (Edge + PowerShell + background services across 4 vCPUs) create much heavier kernel lookaside contention than typical short interactive sessions on an iPhone.

Because the `HvExclStripe` fix in `cb1f4f3` relies only on standard C11 atomics, it is completely portable and applies cleanly to upstream `WindowsiOS` / Apple Silicon as well.

---

## 8. Key Takeaways for Systems Debugging

1. **Measure before guessing:** `strace` and `/proc/<pid>/task/*/stat` ruled out I/O stalls and mutex deadlocks in minutes.
2. **Build cheap in-engine forensics:** A 40-line `fault_loop_report()` that dumps raw guest instructions, GPRs, `[x0]`, and physical page-table descriptors turned a black-box OS freeze into a 6-instruction disassembly.
3. **Never ignore a "weird constant":** Seeing the *exact same* `0x150f204` across boots a month apart proved it was deterministic struct data, not random memory corruption.
4. **Watch `ELR_EL1` vs `PC`:** A subtle 8-byte difference between `elr` and `pc` revealed that the guest OS's own exception handler was intentionally looping back — immediately identifying `ExpInterlockedPopEntrySList`.
5. **Architecture assumptions leak across OSes:** macOS/xnu never tripped over value-only `LDXP`/`STXP` emulation, whereas Windows 11 ARM64 explicitly depends on LL/SC being ABA-free.
