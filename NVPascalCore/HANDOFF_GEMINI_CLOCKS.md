# Handoff: GP108 Clock Track. Read this before Run 20

**Audience:** the next AI assistant (Gemini) continuing the GT 1030 clock-unlock work.
**Date:** 2026-12-13. **Companion docs:** [`PLAN.md`](PLAN.md) (Section 7A and the Run 18/19 entries in Section 10), [`../reverse engineer/GP108_PMU_CLOCK_UNLOCK_SPEC.md`](../reverse%20engineer/GP108_PMU_CLOCK_UNLOCK_SPEC.md).

---

## 1. TL;DR

- Your PMU work is **real and valuable**. `nv_pmu_clk --unlock` now runs the whole sequence with `UNLOCK_RC=0`, zero PMU halts, and `nv_m3_test` passing 5/5. Keep it.
- The **last ~5 runs drifted** from careful PMU work into guessing register values and benchmarks. Three things to correct:
  1. The SM benchmark probably measures **instruction fetch**, not clock speed.
  2. Two conclusions are **not supported**: "NAFLL active at 1450 MHz" and "GPC stuck at ~405 MHz".
  3. Blind writes caused a **PRI lockup** (`0xbad00100`).
- **New order of work:** fix the instrument → read the PMU's own frequency view → only then decide what, if anything, to unlock.
- **Budget:** 3 more reboots (Runs 20–22), then the decision gate in §6.

---

## 2. Hard constraints (unchanged, plus new ones)

1. **Never run `sudo` from the agent.** Stage to `<user>@<target-ip>:~/gt1030_stage/`. Ask the user to run `sudo bash ~/gt1030_stage/rescue_nv.sh --core-only --reboot` only when the kext changed or the PMU/PRI is wedged.
2. **Content-safety:** never print raw disassembly, instruction mnemonics, or large raw dumps from proprietary blobs (`pmu/image.bin`, `NVDAGP100HalWeb`, `NVDAResmanWeb`). Doing so has repeatedly tripped content filters. Work from C++ source, the VBIOS (`gt1030_vbios.rom`), the spec doc, and live register reads.
3. Never run `nv_pmu_clk --unlock` twice on one boot. `--reg`, `--nafll-set`, `--cmd`, and `--rpc` are repeatable.
4. **NEW: no blind writes** (PLAN guardrail 9). Never write `0` just to test writability. Change one known field and restore it immediately. **Do not write:** `0x132800..0x13281C`, `0x132A00..0x132A3C`, `0x132940`, `0x132AA4`, `0x1373EC`, `0x137Fxx`, `0x132000..0x132034` (MPLL).
5. **NEW: evidence standard** (guardrail 10). A clock claim needs a PMU `GET_STATUS` readback or a hardware counter, **plus** an ALU-bound loop benchmark.
6. Keep `PLAN.md` updated after every live run. **Add** re-interpretation notes; never delete earlier findings.

---

## 3. What is verified (keep)

| Fact | Evidence |
| :--- | :--- |
| Full PMU sequence passes | All 16 `BOARDOBJGRP SET`s, `VFE_LOAD`, `VOLT_LOAD`, `PERF_INIT`, `ADC_LOAD`, `VFE_CACHE_RUN`, `NAFLL_LOAD`, `CLK_LOAD`, `NAFLL_SET_1227`, and `CHANGE_SEQ_SET` all returned `ok=1 w0=0`, `UNLOCK_RC=0` (Runs 18 and 19) |
| GPCS NAFLL registers get programmed | `0x132A40=0x80000000`, `0x132A44=0x00120012`, `0x132A50=0x120`, `0x132A54=0x1000`, `0x132A58=0x102002d4`; `--nafll-set 405/1468` writes `0x102000f4`/`0x10200364`; ADC `0x132A90=0x012000c1` |
| `GPC_BCAST` mux/divider are CPU-writable and affect SM speed | `0x132844` (bit 0) selects between two sources; `0x132860` low 16 bits act as a divider using the `(v+2)/2` encoding |
| `0x132844=0` source | `/1 → 77.44 ms`, `/16 → 1219.29 ms` (`4xNOP`), linear |
| `0x132844=1` (default) source | Linear at `~5.8 ms × div` for `/7…/16`; flat at `~30–35 ms` for `/1…/5` |
| VBIOS devinit writes these regs | `0x132860=0x86100000`, `0x132844 |= 1`, `0x137100=6`, `0x13717c/180/198` (counter config?). Decoded from `gt1030_vbios.rom` around `0x83a6..0x87e6` |
| PRI hazard | Writing `0` to `0x132810` made `0x10a100..0x132aff` return `0xbad00100`. A reboot is required. |

## 4. What is NOT verified (treat as hypotheses)

- **"`GPCS_NAFLL` running at 1450 MHz."** The `0x132A74` counter rate was the same at `NDIV=15` and `NDIV=54`. The *unprogrammed* `SYS` (`0x136E74`) and `XBAR` (`0x136474`) counters show the same ~1.42–1.45 GHz. This counter is not a readback of the programmed output.
- **"`0x132844=1` means the NAFLL feeds GPC."** `--nafll-set` had no effect in any mux setting. The `13.27×` ratio only compares the two mux sources to each other.
- **"`GPC2CLK` still at ~405 MHz bypass."** That number came from the NOP benchmark, which may be fetch-bound (see §5). The true GPC clock is **unknown**.
- **"The `4xNOP` bench measures SM clock."** Code size grew 4× along with the time, so a 4× time ratio is equally consistent with a fetch-bound kernel.

## 5. Why the benchmark is suspect

`tests/nv_perf_gate.cpp` lines 148–166 build a **straight-line** kernel with no loop:
- `1536` or `6144` bundles × 32 B, which is about **48 KB / 192 KB** of code.
- That is far larger than the SM instruction cache, so every instruction streams from L1.5/L2/VRAM.
- L2/VRAM are clocked by **LTC/XBAR/MCLK, which are still at bypass**.

Once the SM is fast enough, run time is set by fetch bandwidth. That matches the Run 19 floor exactly: linear down to `/7`, then flat.

---

## 6. Exact next steps (Runs 20–22)

### Step 0: on the fresh boot (Run 20)
```bash
ssh <user>@<target-ip> '~/gt1030_stage/nv_pmu_clk --reg 0x0 0x10a100 0x132844 0x132860'   # PRI must be healthy (no 0xbad0xxxx)
ssh <user>@<target-ip> '~/gt1030_stage/nv_m3_test && ~/gt1030_stage/nv_perf_gate'          # baseline BEFORE --unlock
```
Record the baseline numbers **before** running `--unlock` as well as after. This has not been done cleanly yet.

### Step 1: fix the instrument (userspace only, no reboot)
In `tests/nv_perf_gate.cpp`, add:
- **ALU loop kernel:** a body of at most ~1 KB (icache-resident) containing a counted loop with a backward branch. Put the loop counter in a register (e.g. `IADD`/`ISETP`/`@P BRA`, using the same SM61 encodings the file already uses for `MOV32I`/`STG`/`EXIT`). Iteration count comes from a constant buffer. Report `ms` and `iterations × instr / ms`.
- **VRAM read-bandwidth kernel:** many CTAs, each doing `LDG` over a large BO. Report GB/s.

Then repeat the **safe** divider sweep, touching only `0x132860` bits `[15:0]` with `0x132844=1`:
`0x86100000, 0x86100202, 0x86100606, 0x86100e0e, 0x86101e1e`, restoring `0x86100000` afterwards.
- **If the ALU loop scales linearly down to `/1`:** the old floor was fetch-bound. The default GPC clock is then about `src/1`, where `src` comes from the `/16` time. GPC may already be near spec.
- **If it still flattens:** a real GPC-side cap exists, so investigate PMU-side slowdown and thermal state (read-only first).

### Step 2: get ground truth from the PMU and counters
- Implement `BOARDOBJGRP GET_STATUS` (`cmd[4]=0x02`, same framing as SET) in `nv_pmu_clk` for `CLK_DOMAIN` (SS `0xefc8`), `NAFLL` (SS `0xebb8`), and `CLK_FREQ_CTRL` (SS `0xf1d8`). Read the results with `--ss-peek`. Decode only the numeric frequency fields; do not dump blobs.
- Identify the PTRIM clock-counter block that VBIOS devinit configures (`0x13717c`, `0x137180`, `0x137198`; devinit sets `0x13717c=...0x100`, then `|= 3`). Use it, read-only, to count GPC/SYS/XBAR clocks against the 27 MHz crystal. Cross-check against nouveau's public `gm200`/`gp100` clock-counter code.
- From here on, report every clock as **"PMU says X MHz, counter says Y MHz, ALU loop says Z."**

### Step 3: decide
| Ground truth shows | Do this |
| :--- | :--- |
| GPC already ≥ ~1 GHz | Stop GPC work. The bottleneck is memory/PCIe. Go to Step 5 (PCIe), and treat MCLK as a separate, high-risk project. |
| GPC low, PMU reports a target it did not reach | Go to Step 4. |
| No progress by end of Run 22 | **Park the clock track** (record it in PLAN §9) and resume **Phase 6** (`NVPascalAGDC` panic fix → `WindowServer` Metal compositor) on current clocks. |

### Step 4: a proper PMU-driven switch (only if Step 3 says so)
- Build `CLK_DOMAIN`/`CLK_PROG`/`CLK_VF_POINT` from **VBIOS `BIT 'C'`** for every enabled domain. Stop using the synthetic `650..1025 mV → 405..1468 MHz` curve and the hand-written VFE quadratic.
- Keep **VOLT** in the loop. NVVDD `PWM 0x0200D8` has never changed so far, and raising frequency without raising voltage risks instability.
- Implement the full change sequence from the spec (§4.3/§5): `CHANGE_SEQ_INFO_GET (0x00) → SCRIPT_INIT (0x01) → LOAD (0x04) → LOCK (0x03) → SET (0x02) → SCRIPT_EXECUTE_STEP (0x05)`. Today only `SET` is sent, and `ok=1` from it just means the request was accepted.
- Never fold direct `GPC_BCAST` writes into `NVPascalCore`. Production clock changes go through the PMU only.

### Step 5: PCIe Gen1 → Gen2/Gen3 (independent, lower risk)
The retrain attempt returned `status=0` but the link stayed at `0xf041`. Check the root port `RP05@1C,4` `LinkCap`/`LinkCtl2` (target link speed) and the GPU `NV_XP_*` (`0x88xxx`) side separately, using read-only probing first.

### Housekeeping (next kext rebuild)
- Narrow `kNvPhase4ModePtrimWrite` in `NVPascalUserClient.cpp` (currently `0x132800..0x1328BC`, `0x132A00..0x132A9C`, `0xE800..0xE9FC`) to an explicit allow-list: `0x132844`, `0x132860`, `0x1328B0`, plus the previously probed `0x1371xx..0x1373xx` LDIVs.
- Batch any pending Phase 6 kext changes into the same reboot.

---

## 7. Reporting template (use after every run)
```
Run N (date, uptime, kext UUID)
- Baseline before --unlock: ALU-loop=__ ms, VRAM-BW=__ GB/s, CE V->V=__ GB/s
- --unlock: RC=__, halts=__
- Ground truth: PMU GPC=__ MHz / counter GPC=__ MHz; PMU MCLK=__; PCIe=__
- After: ALU-loop=__ ms, VRAM-BW=__ GB/s
- Interpretation (separate from facts): __
- Reboots used: __/3
```
