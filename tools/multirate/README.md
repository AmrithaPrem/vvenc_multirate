# Multi-rate agreement study

Two scripts that measure how often the decisions saved in a reference encode
(HQ = QP 22, LQ = QP 37 by default) match the decisions the encoder makes at the
test QPs (27, 32), and how much the constrained modes save in time and cost in
BD-rate.

## Requirements

* a Release build of this branch (`bin/release-static/vvencapp[.exe]`)
* Python 3.9+ with `numpy` and `pandas`; `matplotlib` for the plots

```bat
pip install numpy pandas matplotlib
```

## Sequences

Raw 4:2:0 YUV files named `Name_WIDTHxHEIGHT_FPS.yuv`, e.g.
`BasketballDrive_1920x1080_50.yuv`. 8 bit by default; use `--bitdepth 10` or put
`_10bit` at the end of the name for 10-bit files.

## Run (Windows example)

From the repository folder:

```bat
python tools\multirate\run_study.py --seqdir C:\Users\User\Downloads\vtm_video_sequences --out mr_study
python tools\multirate\analyze_study.py --out mr_study
```

Then open `mr_study\report\report.md` (tables and plots; every table is also a CSV
next to it).

Useful options of `run_study.py`:

| Option | Default | |
|---|---|---|
| `--frames` | 33 | frames per sequence |
| `--preset` | medium | |
| `--ref-qps HQ LQ` | 22 37 | reference encodes (analysis saved) |
| `--test-qps` | 27 32 | test encodes |
| `--modes` | 3,7 | constrained modes for speed/BD-rate; `""` for none. Add HQ-bound thresholds with `_a<samples>` and `_t<layer>`, e.g. `3_a256_t3`, and `_s1`/`_s2` to skip the HQ bound in screen content |
| `--jobs` / `--threads` | cores/4, 4 | encodes in parallel / threads per encode |
| `--seqs` | all | e.g. `--seqs BQSquare RaceHorses` for a quick first run |
| `--dry-run` | | print the commands only |

The script can be stopped and started again: finished encodes are skipped. Delete
the output folder to start from scratch.

## What runs per sequence

1. Reference encodes at QP 22 and 37 with `--analysis-save`.
2. Per test QP, a *log* encode with `--analysis-load-mode 11` (HQ + LQ, log only) and
   `--analysis-log`. It does not constrain the search, so its bitstream is identical
   to a plain encode: it is the baseline for rate, PSNR and time, and it writes one
   CSV line per final luma CU together with the co-located HQ and LQ CUs.
3. Per test QP and per `--modes` entry, a constrained encode.

## Reading the report

* **Partitioning**: *finer than HQ* is where the HQ bound (max. depth) would be
  wrong; *coarser than LQ* is where the LQ bound (min. depth) would be wrong.
* **Prediction class**: skip / merge / AMVP / intra agreement and confusion matrices.
  "HQ=LQ, cur agrees" is the accuracy you would get by reusing a class only where
  both references agree.
* **Intra direction, motion, transform**: agreement when both CUs use that tool.
* **Speed and BD-rate**: constrained modes against the log (= unconstrained) encodes.

All shares are area-weighted.

## HQ-bound gating

The study shows that the HQ bound (max. depth) is mostly wrong for small partitions and
in low temporal layers. Two encoder options restrict it:

* `--analysis-hq-min-size N`: apply the HQ bound only to partitions of at least N luma samples
* `--analysis-hq-min-tlayer T`: apply it only in pictures of temporal layer T or higher

`analyze_study.py` estimates their effect from the existing logs (section "HQ bound gating:
offline estimate"); `run_study.py --modes 2,3,3_a256,3_t3,3_a256_t3` measures it in real encodes.
For timing, run with `--jobs 1` so that encodes do not compete for the CPU.
