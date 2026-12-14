# Multi-rate encoding (analysis sharing)

Encoding the same sequence at several rates (an ABR ladder) repeats most of the
mode-decision work. Multi-rate encoding saves the final coding decisions of one
encode to a file and uses them to restrict the search of the other encodes.

This branch is based on VVenC v1.14.0.

## Usage

```sh
# 1. reference encodes: highest and lowest quality, save their analysis
vvencapp -i seq.yuv -s 1920x1080 -r 50 --preset medium -q 22 -o q22.266 \
         --analysis-save-mode 1 --analysis-save q22.vvmr
vvencapp -i seq.yuv -s 1920x1080 -r 50 --preset medium -q 37 -o q37.266 \
         --analysis-save-mode 1 --analysis-save q37.vvmr

# 2. dependent encodes: use both references
vvencapp -i seq.yuv -s 1920x1080 -r 50 --preset medium -q 27 -o q27.266 \
         --analysis-load-mode 3 --analysis-load-hq q22.vvmr --analysis-load-lq q37.vvmr
```

| Option | Meaning |
|---|---|
| `--analysis-save-mode 1` | write the analysis of this encode |
| `--analysis-save <file>` | analysis file to write (always overwritten) |
| `--analysis-load-mode <n>` | bit mask: `1` HQ reference limits the maximum split depth, `2` LQ reference limits the minimum split depth, `4` relaxed limits (±1 depth), `8` log only (no limits). Typical: `3` or `7`. `4` or `8` alone are rejected. |
| `--analysis-load-hq <file>` | analysis of a higher-quality encode of the same sequence |
| `--analysis-load-lq <file>` | analysis of a lower-quality encode of the same sequence |
| `--analysis-hq-min-size <n>` | apply the HQ bound only to partitions with at least n luma samples (default 0: all) |
| `--analysis-hq-min-tlayer <t>` | apply the HQ bound only in pictures of temporal layer t or higher (default 0: all) |
| `--analysis-hq-scc-off <n>` | skip the HQ bound in pictures VVenC detects as screen content: 1 weak or strong, 2 strong only (default 0: off) |
| `--analysis-log <file>` | CSV with one line per final luma CU and the co-located HQ/LQ reference CUs (needs a load mode) |

Load mode bit `8` (*log only*, e.g. `11` = HQ + LQ + log only) loads the references
for the log but does not constrain the search; the bitstream is identical to a plain
encode. The scripts in `tools/multirate` use it for the agreement study (see the
README there).

Save and load can be combined in one encode (e.g. to chain rungs).

Library users call `vvenc_encoder_set_multirate()` with a `vvenc_multirate_cfg`
between `vvenc_encoder_create()` and `vvenc_encoder_open()`. The `vvenc_config`
struct is unchanged, so the library ABI stays compatible with upstream v1.14.0.

### Rules

* The saving and loading encodes must use the same resolution, CTU size, chroma
  format, bit depth, GOP size, intra period and dual-tree setting. This is checked
  when the file is opened; the encoder stops with an error that names the mismatch.
  Note that presets differ in CTU size (e.g. `faster` uses 64, `medium` 128).
* QP, target bitrate, frame count and preset may differ.
* Only the final encoding pass is saved/used (not the pre-analysis encoder and not
  the first pass of two-pass rate control).
* Pictures missing from a reference file are encoded without constraints; the
  encoder prints how many were affected.

## What is used today (level 1)

Split depth bounds in P/B slices, unchanged from the original fork:

* **HQ reference**: if the current CU lies inside one HQ CU, no further split is
  tested once a valid non-split coding exists.
* **LQ reference**: if an LQ CU lies inside the current CU, the non-split modes are
  skipped and only splits are tested. If no split leads to a valid coding (this can
  happen with fast presets), the CU is encoded again without constraints.
* **Relaxed (4)**: HQ also forces splitting above one level less than the HQ depth;
  LQ also stops splitting one level below the LQ depth.

Intra slices and the chroma tree are not constrained.

## What is saved (everything)

Per CU: position/size, channel and tree type, mode type, depths, split series, QP,
prediction mode, skip/merge/MMVD/CIIP/GEO/affine flags and indices, IMV, BCW, SMVD,
inter direction, reference indices, motion vectors (incl. affine control points),
intra luma/chroma direction, MIP, ISP, MRL, BDPCM, MTS, LFNST, SBT, root CBF.
Per picture: POC, slice type, slice QP, temporal layer.

These fields are not used yet; they are the input for the next reuse levels and
for the agreement study.

## File format (version 3)

Header, picture framing, index and footer use fixed-width little-endian integers.
CU records are variable length. Files of version 2 (fixed 107-byte records) can
still be read; new files are always written as version 3.

```
Header   "VVMR" | u32 version (3) | u32 header size | u32 record size (0 = variable)
         fingerprint: i32 width, height, CTU size, chroma format, bit depth,
                      GOP size, intra period, dual I tree, QP, target bitrate, frames
Picture  "PICT" | u64 body size | body:
         i32 POC | u8 slice type | i8 slice QP | u8 temporal layer | u8 reserved
         u32 #CTUs, per CTU: u16 x, u16 y, then for luma and chroma tree:
             varint #CUs, followed by the CU records
Index    "INDX" | u32 #pictures | (i32 POC, u64 offset) per picture
Footer   u64 index offset | "VVMREND\0"
```

CU record (v3), varints are LEB128 (signed values zig-zag coded):

| Part | Content |
|---|---|
| geometry | x, y relative to the CTU (varint); one byte log2 width / log2 height (0xFF escape + varint width, height) |
| always | 1 byte channel/tree/mode type, depth, 1 byte qt/bt depth, mt depth, QP, split series, prediction mode |
| flags | skip, MMVD skip, merge, MMVD merge, CIIP, GEO, affine, root CBF (one byte) |
| presence | one byte: inter fields, motion vectors, intra fields, transform fields |
| inter | field mask (varint), then the non-default fields: inter direction, reference indices, merge index, IMV, BCW, merge type, MMVD index, GEO split/merge indices, affine type, SMVD |
| motion | control points per list (one byte), then MV pairs; 1 per used list, 2 or 3 for affine |
| intra | field mask (one byte), then the non-zero fields: luma/chroma direction, MIP, MIP transposed, MRL, ISP, BDPCM |
| transform | MTS, LFNST, SBT |

Only fields that are valid for the CU's prediction mode are collected (e.g. no
intra direction for inter CUs, no motion for unused reference lists). The
CodingUnit struct keeps stale values in the other fields.

Size on two 416x240 test clips (33 frames, medium preset): 59–87 KB per frame in
v2, 13–18 KB per frame in v3 (4.5–4.9x smaller, about 24 bytes per CU). Encodes
that load v3 files are bit-identical to encodes that load the same data as v2.

Pictures are written in the order they finish encoding. The reader seeks to a
picture through the index. If the footer is missing (encode interrupted), the
reader rebuilds the index by scanning and ignores a truncated last picture.

## Changes compared to the original fork

* Fixed: with `--threads` > 0 (the default) nothing was saved, because saving was
  only done in the single-threaded code path.
* Fixed: reading a picture inserted an entry with an uninitialised CTU address after
  the last CTU, and read garbage when a POC was missing from the file.
* Fixed: the whole file was re-read from the start for every picture.
* Fixed: files were opened in append mode, so a re-run mixed old and new data.
* Fixed: with two-pass rate control the first-pass decisions were saved as well,
  and a later load picked them up first.
* Fixed: load mode 4 could never take effect (it required mode bits 1/2 to be set
  while being compared with `== 4`). It is now a bit that combines with 1 and 2.
* The public `vvenc_config` layout is no longer changed (library ABI).
* No more reformatting of `EncCu.cpp`: the change there is about 40 lines.
* The forced-split pre-check no longer calls `EncModeCtrl::trySplit()`, which
  changes the mode-control state, before the non-split modes have been tested.
* Old (v1) analysis files are rejected with a clear message.

## Tests

`vvenc_unit_test -t MultiRateAnalysis` covers: round trip of all fields with
out-of-order POCs in v3 and v2, v3 size compared to v2, overwrite on re-open, configuration mismatch, rejection of old
files, recovery without footer and with a truncated last picture, the 4x4 lookup
grid, and the depth-bound rules.
