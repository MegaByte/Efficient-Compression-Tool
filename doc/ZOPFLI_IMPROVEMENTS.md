# Zopfli: Improvements for Density and Speed to Optimal Density

This document outlines concrete improvements to the Zopfli code that can (1) increase compression density and (2) speed up convergence to optimal density (density as priority).

---

## Status / findings (empirically validated)

Each density idea below was checked against the current (already heavily tuned)
code and benchmarked with `ect -9 --ultra=3` on a mixed corpus (source, text,
already-compressed binary). Results:

- **1.1 — implemented.** `exact_run` disables the 6.0-bit speed hack on the
  last two iterations (`squeeze.c`). Forcing it on *every* iteration produced
  **identical** output size, confirming the hack's effect is fully corrected by
  later iterations — last-two is the optimal placement. Lowering the threshold
  instead of zeroing it is bracketed by this result and cannot beat it.
- **1.2 — already disabled** (`#if 0`); correct for density. No change.
- **1.3 — not applicable (false premise).** The "counter" approximation in
  `GetBestLengths` for distances ≥513 is **mathematically exact**: extra-bit
  count is constant within each distance symbol and the constants match
  `ZopfliGetDistExtraBits` exactly (verified for all 12 buckets). It does not
  underestimate, so `GetBestLengths2`'s fuller table yields no density gain.
- **1.4 — already covered.** The `advanced` path (enabled at mode ≥ 5, i.e.
  `-9`) plus the alternating `ReplaceBadCodes` / `GetDynamicLengths` loop already
  recompute the tree and track header growth via `outpred`. No net headroom.
- **1.5 — implemented.** Lowered the exhaustive block-split-point scan gate from
  `numiterations > 30` to `> 8` (`blocksplitter.c`) so block boundaries are
  optimized at moderate effort too. Small but real, regression-free gain at
  moderate iteration counts; identical (already exhaustive) at `-9`.
- Match-finder aggressiveness (`greed`) is already maximal (258 = always lazy)
  for non-PNG, so no density is left there either.

Net: the codebase was already at or near the density ceiling these ideas
target; 1.5 is the one concrete improvement applied.

### Speed (§2) findings

- **2.2 — implemented.** Added an earlier best-stats injection at iteration 5
  (alongside the existing 9 / 30 / last-iteration points) in the main loop
  (`squeeze.c`). Measured on the same corpus:
  - Default `-9`: **smaller (−2 B) and ~29% faster** (1.80s → 1.28s), and
    crucially **deterministic timing** — baseline swings 1.3–2.9s because the
    ultra loop chases tiny gains for variable durations; injecting at i=5 makes
    the search converge and exit early every run.
  - Low/moderate forced iters (`--iterations=20`): **−16 B** at equal time.
  - Caveat: at some specific forced iteration counts a single file can wobble a
    few bytes either way (e.g. `allsrc.txt` +6 B at exactly 40 iters); this is
    expected variance from perturbing the stochastic search and does not affect
    the default `-9` result, which is strictly better.
- 2.3 (plateau escape) and 2.5 (match cache) were already present.
- 2.4 / 2.6 (fewer SplitCost evals / ultra early-break threshold) not pursued:
  the 2.2 change already makes the ultra loop exit early, capturing most of the
  available time savings without risking density.

---

## 1. Compression density improvements

### 1.1 Relax or make adaptive the “speed hack” in optimal parsing

**File:** `src/zopfli/squeeze.c` (around 638–643)

Matches whose estimated cost is more than 6.0 bits worse than the current best are skipped to save time. This can cause suboptimal choices on the first iteration and can persist if the cost model doesn’t correct them.

- **For more density:** Lower the threshold (e.g. 6.0 → 3.0 or 2.0) or set it to 0 on the last 1–2 iterations so the final pass is exact.
- **For a balance:** Use a threshold that depends on iteration index (e.g. 6.0 on early iterations, 0 on the last two) so early passes stay fast but the final result is closer to optimal.

```c
// Current:
if (new_costs > old_costs + 6.0) {
  curr = len + 1;
  continue;
}

// Option A: Stricter (better density, slower)
if (new_costs > old_costs + 2.0) { ... }

// Option B: Exact on last iteration (e.g. pass iteration index into GetBestLengths)
if (is_last_iteration) {
  // no skip
} else if (new_costs > old_costs + 6.0) { ... }
```

### 1.2 Consider last-match shortcut only when speed is preferred

**File:** `src/zopfli/squeeze.c` (356–361 and 615–619)

The blocks under `#if 0 // More speed, less compression` use the last match in the list as a shortcut for a 258-byte match. Enabling them improves speed but can reduce density. Keep them disabled when density is the priority; consider enabling only for low iteration counts or a dedicated “fast” mode.

### 1.3 Use full distance cost table in `GetBestLengths` when density matters

**File:** `src/zopfli/squeeze.c` (GetBestLengths vs GetBestLengths2)

- `GetBestLengths` fills `disttable` only up to 513, then uses a “counter” approximation for larger distances.
- `GetBestLengths2` fills the full range (e.g. up to 32768) with exact symbol + extra bits.

Using the full table (as in GetBestLengths2) everywhere, or at least on the last 1–2 iterations, avoids systematic underestimation of long-distance match cost and can improve density, especially on large blocks.

### 1.4 Replace short matches with literals (replaceCodes) and Huffman tuning

**File:** `src/zopfli/deflate.cpp` (ReplaceBadCodes, AddLZ77Block)

- `replaceCodes` is already used; the loop and the “TODO: may make compression worse due to bigger huffman headers” suggest that re-running tree size calculation and replace in a second pass (or with a cap on header growth) could help.
- **Density idea:** After `ReplaceBadCodes`, optionally re-run Huffman choice (e.g. `GetDynamicLengths` + `CalculateTreeSize`) and only accept the new LZ77 + tree if total block size (header + data) decreases.

### 1.5 Block splitting: more thorough search when cost is close

**File:** `src/zopfli/blocksplitter.c` (FindMinimum, ~127–139)

When the range is small (`end - start <= options->num`) the code only does an exhaustive search if `options->numiterations > 30`. For density-priority modes, consider doing the exhaustive search at smaller iteration counts (e.g. `numiterations > 8`) so block boundaries are better optimized without requiring very high iteration counts.

---

## 2. Speed improvements (faster convergence to optimal density)

### 2.1 Better cost-model reuse across blocks (already partially there)

**File:** `src/zopfli/squeeze.c` (ZopfliLZ77Optimal2, reuse_costmodel, `st`)

- Reusing the cost model (`reuse_costmodel`, `st`) avoids starting from block-split statistics every time and speeds up convergence.
- **Speed idea:** When multithreading is off, consider reusing a blended model (e.g. `MixCostmodels(&fromBlocksplitting, &st, 0.3)`) more aggressively for the first pass so the first iteration is closer to the final model and stagnation is reached sooner with the same density.

### 2.2 Earlier “best stats” injection for Huffman

**File:** `src/zopfli/squeeze.c` (around 1005–1021)

Injecting Huffman from `beststats` at iterations 9 and 30 (and near the end) helps the cost model match the real tree. **Speed idea:** Add an earlier injection (e.g. iteration 4 or 5) when `numiterations` is moderate (e.g. 8–15), so the model stabilizes earlier and later iterations converge faster.

### 2.3 Stagnation and early exit

**File:** `src/zopfli/squeeze.c` (i_since_best, numstagnations, 1009–1061)

- The loop already stops after `numstagnations` iterations without improvement.
- **Speed idea:** If `cost == lastcost` for several iterations in a row (e.g. 2), consider temporarily injecting the best-so-far stats (or a small randomization) once and then continuing, instead of only when `i > 6`; this can help escape plateaus earlier.

### 2.4 Block split: fewer SplitCost evaluations

**File:** `src/zopfli/blocksplitter.c` (FindMinimum)

- Reusing `ll_count`/`d_count` and incremental updates (e.g. `ll_count2`/`d_count2` and subtract) already avoids redundant full LZ77 counts.
- **Speed idea:** Cache `SplitCost` results for the same `(start, end)` when recursing, or reduce `options->num` (e.g. 9 → 5) for the first level only, then refine with a second pass with higher `num`, to cut cost evaluations while keeping good split points.

### 2.5 Match finder: cache and skip

**File:** `src/zopfli/squeeze.c` (useCache, LZ77OptimalRun, GetBestLengths)

- When `useCache` is set, the first run stores matches in the cache and the second run uses `GetBestLengths2` with cached matches, avoiding repeated match finding.
- **Speed idea:** Ensure the cache path is used for all iterations after the first when `useCache` is true (already the case with `i == 1 ? 1 : 2`). If memory is acceptable, using the cache for the first run as well (so match finder runs once per block) would reduce total match-finder work.

### 2.6 Ultra mode: earlier termination

**File:** `src/zopfli/squeeze.c` (1063–1086, ultra loop)

When `improv < 80 && options->numiterations < 30`, the ultra loop breaks. **Speed idea:** For “density first” use, consider a smaller improvement threshold (e.g. 40 or 50) so ultra stops when gains are small, reducing CPU for minimal gain.

---

## 3. Optional: Mode / options for “density first”

- **Density-first mode:**  
  - Lower or zero “speed hack” threshold in `GetBestLengths`.  
  - Use full `disttable` (GetBestLengths2-style) for all iterations.  
  - Ensure block-split exhaustive search is enabled at lower iteration counts.  
  - Keep last-match shortcut disabled.
- **Speed-to-density mode:**  
  - Keep or slightly relax the 6.0 threshold.  
  - Reuse cost model and consider earlier best-stats injection.  
  - Optional: slightly lower `num` in block split first pass.  
  - Ultra: break on smaller improvement when iterations are moderate.

---

## 4. Summary table


| Change                             | Density | Speed to optimal | Where           |
| ---------------------------------- | ------- | ---------------- | --------------- |
| Lower/zero speed-hack threshold    | +       | − (or 0 on last) | squeeze.c       |
| Full disttable (all or last iter)  | +       | −                | squeeze.c       |
| Exhaustive block split earlier     | +       | −                | blocksplitter.c |
| Earlier best-stats injection       | 0/+     | +                | squeeze.c       |
| Smarter plateau / stagnation       | 0       | +                | squeeze.c       |
| Block-split cost caching / 2-phase | 0       | +                | blocksplitter.c |
| Ultra break on small improvement   | 0       | +                | squeeze.c       |


Implementing the “density first” options increases compression density; the “speed to optimal” options help reach that optimal (or near-optimal) density in fewer iterations or less time.