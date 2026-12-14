#!/usr/bin/env python3
"""
Multi-rate agreement study: analysis.

Reads the per-CU comparison logs (<out>/logs/<seq>_q<qp>.csv) and results.csv written by
run_study.py and produces <out>/report/report.md with:

  * partitioning: is the final CU the same as, finer than or coarser than the co-located
    HQ / LQ reference CU, and how often the current depth bounds would be violated
  * prediction class (skip / merge / AMVP / intra / IBC): agreement and confusion
  * intra direction, reference picture and motion vector agreement
  * transform tools (MTS, LFNST)
  * all of it by sequence, test QP, temporal layer and CU size
  * speed and BD-rate of the constrained modes against the unconstrained ("log") encodes

Statistics are area-weighted (each CU counts with its number of luma samples), so they
describe the share of the picture, not the share of (mostly tiny) CUs.

Needs: Python 3, numpy, pandas. Plots need matplotlib (optional).
"""

import argparse
import re
from pathlib import Path

import numpy as np
import pandas as pd

MV_UNIT = 16  # VVenC stores MVs internally in 1/16 sample units

PRED_CLASSES = [ "skip", "merge", "amvp", "intra", "ibc" ]


# ---------------------------------------------------------------------------------------------
# per-CU derived columns
# ---------------------------------------------------------------------------------------------
def pred_class( df, p="" ):
  pred, skip, merge = df[p + "pred"], df[p + "skip"], df[p + "merge"]
  cls = np.select(
    [ ( pred == 0 ) & ( skip == 1 ), ( pred == 0 ) & ( merge == 1 ), pred == 0, pred == 1, pred == 2 ],
    [ "skip", "merge", "amvp", "intra", "ibc" ], default="other" )
  return pd.Series( cls, index=df.index )


def relation( df, p ):
  """Relation of the current CU to the reference CU covering its top-left sample."""
  x, y, w, h = df.x, df.y, df.w, df.h
  rx, ry, rw, rh = df[p + "x"], df[p + "y"], df[p + "w"], df[p + "h"]
  same = ( x == rx ) & ( y == ry ) & ( w == rw ) & ( h == rh )
  cur_in_ref = ( x >= rx ) & ( y >= ry ) & ( x + w <= rx + rw ) & ( y + h <= ry + rh )
  ref_in_cur = ( rx >= x ) & ( ry >= y ) & ( rx + rw <= x + w ) & ( ry + rh <= y + h )
  rel = np.select( [ df[p + "found"] != 1, same, cur_in_ref, ref_in_cur ],
                   [ "missing", "same", "finer", "coarser" ], default="crossing" )
  return pd.Series( rel, index=df.index )


def load_logs( out ):
  frames = []
  for f in sorted( ( out / "logs" ).glob( "*_q*.csv" ) ):
    m = re.match( r"(.+)_q(\d+)\.csv$", f.name )
    if not m:
      continue
    df = pd.read_csv( f )
    if df.empty:
      continue
    df["seq"] = m.group( 1 )
    frames.append( df )
  if not frames:
    raise SystemExit( f"no comparison logs in {out / 'logs'} - run run_study.py first" )
  df = pd.concat( frames, ignore_index=True )
  df["area"] = df.w * df.h
  df["size"] = ( 2 ** np.log2( df.area ).astype( int ) ).astype( int )
  df["slice_kind"] = np.where( df.slice == 2, "I", "P/B" )
  df["cls"] = pred_class( df )
  for p in ( "hq_", "lq_" ):
    found = df[p + "found"] == 1
    df[p + "rel"] = relation( df, p )
    df[p + "cls"] = pred_class( df, p ).where( found, "missing" )
  return df


# ---------------------------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------------------------
def wshare( df, mask ):
  """Area-weighted share of `mask` in df, in percent."""
  a = df.area.sum()
  return 100.0 * df.area[mask].sum() / a if a else np.nan


def pct_table( df, by, metrics ):
  rows = []
  for key, g in df.groupby( by, sort=True ):
    row = dict( zip( by if isinstance( by, list ) else [ by ], key if isinstance( key, tuple ) else ( key, ) ) )
    row["CUs"] = len( g )
    for name, fn in metrics.items():
      row[name] = fn( g )
    rows.append( row )
  return pd.DataFrame( rows )


def md( df, floatfmt=".1f" ):
  if df is None or df.empty:
    return "_no data_\n"
  cols = list( df.columns )
  lines = [ "| " + " | ".join( str( c ) for c in cols ) + " |", "|" + "|".join( "---" for _ in cols ) + "|" ]
  for r in df.itertuples( index=False ):
    cells = []
    for c, v in zip( cols, r ):
      cells.append( format( v, floatfmt ) if isinstance( v, ( float, np.floating ) ) and not np.isnan( v ) else ( "" if isinstance( v, float ) else str( v ) ) )
    lines.append( "| " + " | ".join( cells ) + " |" )
  return "\n".join( lines ) + "\n"


# ---------------------------------------------------------------------------------------------
# analyses
# ---------------------------------------------------------------------------------------------
def partition_metrics():
  return {
    "HQ same %":            lambda g: wshare( g, g.hq_rel == "same" ),
    "finer than HQ %":      lambda g: wshare( g, g.hq_rel == "finer" ),       # violates the HQ (max depth) bound
    "coarser than HQ %":    lambda g: wshare( g, g.hq_rel.isin( [ "coarser", "crossing" ] ) ),
    "LQ same %":            lambda g: wshare( g, g.lq_rel == "same" ),
    "coarser than LQ %":    lambda g: wshare( g, g.lq_rel == "coarser" ),     # violates the LQ (min depth) bound
    "finer than LQ %":      lambda g: wshare( g, g.lq_rel.isin( [ "finer", "crossing" ] ) ),
    "inside both bounds %": lambda g: wshare( g, ( g.hq_rel != "finer" ) & ( g.lq_rel != "coarser" ) ),
  }


def pred_metrics():
  return {
    "class = HQ %":   lambda g: wshare( g, g.cls == g.hq_cls ),
    "class = LQ %":   lambda g: wshare( g, g.cls == g.lq_cls ),
    "class = both %": lambda g: wshare( g, ( g.cls == g.hq_cls ) & ( g.cls == g.lq_cls ) ),
    "HQ=LQ, cur agrees %": lambda g: 100.0 * g.area[ ( g.hq_cls == g.lq_cls ) & ( g.cls == g.hq_cls ) ].sum() / max( 1, g.area[ g.hq_cls == g.lq_cls ].sum() ),
    "share HQ=LQ %":  lambda g: wshare( g, g.hq_cls == g.lq_cls ),
  }


def confusion( df, p ):
  t = df.groupby( [ "cls", p + "cls" ] ).area.sum().unstack( fill_value=0 )
  t = 100.0 * t.div( t.sum( axis=1 ), axis=0 )
  t = t.reindex( index=[ c for c in PRED_CLASSES if c in t.index ], columns=[ c for c in PRED_CLASSES + [ "missing" ] if c in t.columns ] )
  t.index.name = "current \\ ref"
  return t.reset_index()


def intra_metrics( df ):
  rows = []
  for p, name in ( ( "hq_", "HQ" ), ( "lq_", "LQ" ) ):
    both = df[ ( df.cls == "intra" ) & ( df[p + "cls"] == "intra" ) ]
    if both.empty:
      continue
    d = ( both.intra - both[p + "intra"] ).abs()
    ang = ( both.intra >= 2 ) & ( both[p + "intra"] >= 2 )
    rows.append( { "ref": name, "intra CUs (both)": len( both ),
                   "same direction %": wshare( both, d == 0 ),
                   "within +/-2 (angular) %": wshare( both, ang & ( d <= 2 ) | ( d == 0 ) ),
                   "same block, same dir %": wshare( both[ both[p + "rel"] == "same" ], d[ both[p + "rel"] == "same" ] == 0 ) if ( both[p + "rel"] == "same" ).any() else np.nan } )
  return pd.DataFrame( rows )


def motion_metrics( df ):
  rows = []
  for p, name in ( ( "hq_", "HQ" ), ( "lq_", "LQ" ) ):
    both = df[ df.cls.isin( [ "skip", "merge", "amvp" ] ) & df[p + "cls"].isin( [ "skip", "merge", "amvp" ] ) ]
    if both.empty:
      continue
    same_dir = both.interdir == both[p + "interdir"]
    same_ref = same_dir & ( ( both.interdir & 1 == 0 ) | ( both.ref0 == both[p + "ref0"] ) ) & ( ( both.interdir & 2 == 0 ) | ( both.ref1 == both[p + "ref1"] ) )
    # MV error on list 0 (or list 1 for L1-only CUs) when the reference picture matches
    l0 = ( both.interdir & 1 ) == 1
    dx = np.where( l0, both.mvx0 - both[p + "mvx0"], both.mvx1 - both[p + "mvx1"] )
    dy = np.where( l0, both.mvy0 - both[p + "mvy0"], both.mvy1 - both[p + "mvy1"] )
    err = np.maximum( np.abs( dx ), np.abs( dy ) ) / MV_UNIT     # in luma samples (Chebyshev)
    err = pd.Series( err, index=both.index )[ same_ref ]
    sr = both[ same_ref ]
    rows.append( { "ref": name, "inter CUs (both)": len( both ),
                   "same inter dir %": wshare( both, same_dir ),
                   "same ref pics %": wshare( both, same_ref ),
                   "MV equal % (same ref)": wshare( sr, err == 0 ),
                   "MV err <= 1/4 smp %": wshare( sr, err <= 0.25 ),
                   "MV err <= 1 smp %": wshare( sr, err <= 1 ),
                   "MV err <= 4 smp %": wshare( sr, err <= 4 ),
                   "median MV err (smp)": float( err.median() ) if len( err ) else np.nan } )
  return pd.DataFrame( rows )


def trafo_metrics( df ):
  rows = []
  for p, name in ( ( "hq_", "HQ" ), ( "lq_", "LQ" ) ):
    f = df[p + "found"] == 1
    g = df[f]
    rows.append( { "ref": name,
                   "MTS equal %": wshare( g, g.mts == g[p + "mts"] ),
                   "LFNST equal %": wshare( g, g.lfnst == g[p + "lfnst"] ),
                   "cur MTS used %": wshare( g, g.mts != 0 ),
                   "cur LFNST used %": wshare( g, g.lfnst != 0 ) } )
  return pd.DataFrame( rows )


def hq_gating_estimate( df ):
  """Offline estimate of the HQ-bound gating, from the unconstrained encodes.

  The HQ bound stops splitting at the partition that equals the HQ CU. With gating, it is applied only
  if that partition (the HQ CU) has at least `min_area` luma samples and the picture's temporal layer is
  at least `min_tl`. For each threshold pair:
    * coverage: share of area where the HQ bound would be active (proxy for the speed-up it can give)
    * violations: share of area that is finer than HQ where the bound is active (proxy for the loss)
  """
  hq_area = df.hq_w * df.hq_h
  rows = []
  for min_tl in ( 0, 1, 2, 3, 4 ):
    for min_area in ( 0, 64, 128, 256, 512, 1024 ):
      active = ( df.hq_found == 1 ) & ( hq_area >= min_area ) & ( df.tlayer >= min_tl )
      rows.append( { "min tlayer": min_tl, "min HQ CU size": min_area,
                     "HQ bound active %": wshare( df, active ),
                     "violations %": wshare( df, active & ( df.hq_rel == "finer" ) ),
                     "violations per active area %": 100 * df.area[ active & ( df.hq_rel == "finer" ) ].sum() / max( 1, df.area[ active ].sum() ) } )
  t = pd.DataFrame( rows )
  base = t[ ( t["min tlayer"] == 0 ) & ( t["min HQ CU size"] == 0 ) ].iloc[0]
  t["violations removed %"] = 100 * ( 1 - t["violations %"] / base["violations %"] ) if base["violations %"] else np.nan
  t["coverage kept %"] = 100 * t["HQ bound active %"] / base["HQ bound active %"] if base["HQ bound active %"] else np.nan
  return t


# ---------------------------------------------------------------------------------------------
# rate / speed
# ---------------------------------------------------------------------------------------------
def bd_rate( r1, p1, r2, p2 ):
  """Bjontegaard delta rate (%), cubic fit of log-rate over PSNR (VCEG-M33)."""
  if len( r1 ) < 4 or len( r2 ) < 4:
    return np.nan
  l1, l2 = np.log( r1 ), np.log( r2 )
  c1, c2 = np.polyfit( p1, l1, 3 ), np.polyfit( p2, l2, 3 )
  lo, hi = max( min( p1 ), min( p2 ) ), min( max( p1 ), max( p2 ) )
  if hi <= lo:
    return np.nan
  i1, i2 = np.polyint( c1 ), np.polyint( c2 )
  a1 = np.polyval( i1, hi ) - np.polyval( i1, lo )
  a2 = np.polyval( i2, hi ) - np.polyval( i2, lo )
  return ( np.exp( ( a2 - a1 ) / ( hi - lo ) ) - 1 ) * 100


def rd_speed( out ):
  f = out / "results.csv"
  if not f.exists():
    return None, None
  r = pd.read_csv( f ).dropna( subset=[ "kbps" ] )
  rows = []
  for seq, g in r.groupby( "seq" ):
    refs = g[ g["mode"] == "ref" ]
    # plain encodes are the baseline; older runs without them fall back to the log encodes
    # (same bitstream, but their time includes writing the comparison log)
    base_mode = "plain" if ( g["mode"] == "plain" ).any() else "log"
    base = pd.concat( [ refs, g[ g["mode"] == base_mode ] ] ).sort_values( "qp" )
    for mode in sorted( m for m in g["mode"].unique() if m.startswith( "m" ) ):
      test = pd.concat( [ refs, g[ g["mode"] == mode ] ] ).sort_values( "qp" )
      tb = g[ g["mode"] == base_mode ].time_s.sum()
      tt = g[ g["mode"] == mode ].time_s.sum()
      tr = refs.time_s.sum()
      rows.append( { "seq": seq, "mode": mode[1:], "time baseline": base_mode,
                     "BD-rate Y %": bd_rate( base.kbps.values, base.psnr_y.values, test.kbps.values, test.psnr_y.values ),
                     "BD-rate YUV %": bd_rate( base.kbps.values, base.psnr_yuv.values, test.kbps.values, test.psnr_yuv.values ),
                     "time saved, test rungs %": 100 * ( 1 - tt / tb ) if tb else np.nan,
                     "time saved, whole ladder %": 100 * ( 1 - ( tr + tt ) / ( tr + tb ) ) if tb else np.nan } )
  t = pd.DataFrame( rows )
  if not t.empty:
    avg = t.groupby( "mode" ).mean( numeric_only=True ).reset_index()
    avg.insert( 0, "seq", "average" )
    t = pd.concat( [ t, avg ], ignore_index=True )
  sizes = r[ r["mode"] == "ref" ][ [ "seq", "qp", "frames", "analysis_bytes" ] ].copy()
  if "analysis_bytes" in sizes and sizes.analysis_bytes.notna().any():
    sizes["KB per frame"] = sizes.analysis_bytes / sizes.frames / 1024
    sizes = sizes.drop( columns=[ "analysis_bytes" ] )
  return t, sizes


# ---------------------------------------------------------------------------------------------
# plots
# ---------------------------------------------------------------------------------------------
def plots( df, outdir ):
  try:
    import matplotlib
    matplotlib.use( "Agg" )
    import matplotlib.pyplot as plt
  except ImportError:
    return []
  files = []

  # 1. partition relation by temporal layer
  fig, axes = plt.subplots( 1, 2, figsize=( 10, 3.6 ), sharey=True )
  for ax, ( p, name ) in zip( axes, ( ( "hq_", "HQ" ), ( "lq_", "LQ" ) ) ):
    t = df.groupby( [ "tlayer", p + "rel" ] ).area.sum().unstack( fill_value=0 )
    t = 100 * t.div( t.sum( axis=1 ), axis=0 )
    t = t.reindex( columns=[ c for c in [ "same", "finer", "coarser", "crossing", "missing" ] if c in t.columns ] )
    t.plot( kind="bar", stacked=True, ax=ax, width=0.8 )
    ax.set_title( f"current CU vs {name} CU" )
    ax.set_xlabel( "temporal layer" )
    ax.set_ylabel( "share of area (%)" )
    ax.legend( fontsize=8 )
  fig.tight_layout()
  f = outdir / "partition_by_tlayer.png"
  fig.savefig( f, dpi=130 )
  plt.close( fig )
  files.append( f.name )

  # 2. MV error CDF
  fig, ax = plt.subplots( figsize=( 5, 3.6 ) )
  for p, name in ( ( "hq_", "HQ" ), ( "lq_", "LQ" ) ):
    both = df[ df.cls.isin( [ "skip", "merge", "amvp" ] ) & df[p + "cls"].isin( [ "skip", "merge", "amvp" ] ) &
               ( df.interdir == df[p + "interdir"] ) & ( df.interdir == 1 ) & ( df.ref0 == df[p + "ref0"] ) ]
    if both.empty:
      continue
    err = np.maximum( ( both.mvx0 - both[p + "mvx0"] ).abs(), ( both.mvy0 - both[p + "mvy0"] ).abs() ) / MV_UNIT
    order = np.argsort( err.values )
    cdf = np.cumsum( both.area.values[order] ) / both.area.sum()
    ax.plot( err.values[order], 100 * cdf, label=name )
  ax.set_xscale( "symlog", linthresh=0.25 )
  ax.set_xlabel( "MV difference (luma samples, max of x/y)" )
  ax.set_ylabel( "share of area (%)" )
  ax.set_title( "MV agreement (uni-pred L0, same ref)" )
  ax.grid( alpha=0.3 )
  ax.legend()
  fig.tight_layout()
  f = outdir / "mv_error_cdf.png"
  fig.savefig( f, dpi=130 )
  plt.close( fig )
  files.append( f.name )
  return files


# ---------------------------------------------------------------------------------------------
def main():
  ap = argparse.ArgumentParser( description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter )
  ap.add_argument( "--out", default="mr_study", help="output folder of run_study.py" )
  args = ap.parse_args()
  out = Path( args.out )
  rep = out / "report"
  rep.mkdir( parents=True, exist_ok=True )

  df = load_logs( out )
  inter = df[ df.slice_kind == "P/B" ]
  pm, cm = partition_metrics(), pred_metrics()

  tables = {
    "partition_by_seq":    pct_table( inter, [ "seq" ], pm ),
    "partition_by_qp":     pct_table( inter, [ "qp", "qp_hq", "qp_lq" ], pm ),
    "partition_by_tlayer": pct_table( inter, [ "tlayer" ], pm ),
    "partition_by_size":   pct_table( inter, [ "size" ], pm ),
    "partition_intra":     pct_table( df[ df.slice_kind == "I" ], [ "seq" ], pm ),
    "pred_by_seq":         pct_table( inter, [ "seq" ], cm ),
    "pred_by_qp":          pct_table( inter, [ "qp" ], cm ),
    "pred_by_tlayer":      pct_table( inter, [ "tlayer" ], cm ),
    "confusion_hq":        confusion( inter, "hq_" ),
    "confusion_lq":        confusion( inter, "lq_" ),
    "intra":               intra_metrics( df ),
    "motion":              motion_metrics( inter ),
    "transform":           trafo_metrics( df ),
    "hq_gating_estimate":  hq_gating_estimate( inter ),
  }
  rd, sizes = rd_speed( out )
  if rd is not None:
    tables["rd_speed"] = rd
    tables["analysis_file_size"] = sizes
  for name, t in tables.items():
    t.to_csv( rep / f"{name}.csv", index=False )
  figs = plots( inter, rep )

  qps = sorted( df.qp.unique() )
  s = [ "# Multi-rate agreement study\n",
        f"{df.seq.nunique()} sequences, test QPs {', '.join( map( str, qps ) )}, references QP {df.qp_hq.iloc[0]} (HQ) and {df.qp_lq.iloc[0]} (LQ). "
        f"{len( df ):,} luma CUs. All shares are area-weighted. The reference CU is the one covering the current CU's top-left sample.\n",
        "Relation names: *same* = identical block; *finer* = the current CU lies inside the reference CU "
        "(current split deeper); *coarser* = the reference CU lies inside the current CU; *crossing* = neither.\n",
        "The HQ bound assumes the current CU is never finer than HQ; the LQ bound assumes it is never coarser than LQ. "
        "The violation columns show how often that assumption is wrong.\n" ]
  if rd is not None and not rd.empty:
    s += [ "## Speed and BD-rate of the constrained modes\n",
           "Baseline: plain encodes without multi-rate options (column *time baseline*; older runs without plain encodes "
           "fall back to the log-only encodes, whose time includes writing the comparison log and overstates the savings). "
           "Reference rungs are shared by both curves. Whole ladder = reference + test encodes.\n", md( rd, ".2f" ) ]
  g = tables["hq_gating_estimate"]
  s += [ "## HQ bound gating: offline estimate (P/B slices)\n",
         "From the unconstrained encodes: if the HQ bound were applied only where the HQ CU has at least *min HQ CU size* "
         "luma samples and the temporal layer is at least *min tlayer*, how much area would it still cover, and how much of "
         "the area that is finer than HQ (where the bound is wrong) would still be affected. Good thresholds remove many "
         "violations while keeping most of the coverage. Confirm with real encodes (run_study.py --modes 3_a256_t3 etc.).\n",
         md( g[ g["min tlayer"].isin( [ 0, 2, 3 ] ) ], ".1f" ) ]
  s += [ "## Partitioning (P/B slices)\n", "### By sequence\n", md( tables["partition_by_seq"] ),
         "### By test QP\n", md( tables["partition_by_qp"] ),
         "### By temporal layer\n", md( tables["partition_by_tlayer"] ),
         "### By CU size (luma samples)\n", md( tables["partition_by_size"] ),
         "### Intra slices (not constrained today)\n", md( tables["partition_intra"] ) ]
  if figs:
    s += [ f"![partition]({figs[0]})\n" ]
  s += [ "## Prediction class (P/B slices)\n",
         "Classes: skip, merge (not skip), AMVP (inter with MVD), intra, IBC.\n",
         "### By sequence\n", md( tables["pred_by_seq"] ),
         "### By test QP\n", md( tables["pred_by_qp"] ),
         "### By temporal layer\n", md( tables["pred_by_tlayer"] ),
         "### Confusion: current class (rows) vs HQ class (columns), % of row area\n", md( tables["confusion_hq"] ),
         "### Confusion: current class vs LQ class\n", md( tables["confusion_lq"] ),
         "## Intra direction (CUs intra in both)\n", md( tables["intra"] ),
         "## Motion (CUs inter in both, P/B slices)\n",
         "MV error is the larger of the x/y differences in luma samples, on L0 (L1 for L1-only CUs), when the reference pictures match.\n",
         md( tables["motion"], ".2f" ) ]
  if len( figs ) > 1:
    s += [ f"![mv]({figs[1]})\n" ]
  s += [ "## Transform tools\n", md( tables["transform"] ) ]
  if sizes is not None and not sizes.empty:
    s += [ "## Analysis file size\n", md( sizes ) ]
  res = out / "results.csv"
  if res.exists():
    r = pd.read_csv( res )
    if "scc_pics" in r and r.scc_pics.notna().any():
      scc = r.dropna( subset=[ "scc_pics" ] ).groupby( "seq" )[ [ "scc_pics", "scc_weak", "scc_strong" ] ].max().reset_index()
      scc = scc[ scc.scc_weak > 0 ].astype( { "scc_pics": int, "scc_weak": int, "scc_strong": int } )
      s += [ "## Screen content detected by VVenC\n",
             "Pictures of the dependent encodes that VVenC flags as screen content (sequences without any are not listed). "
             "Modes with `_s1` skip the HQ bound in weak or strong SCC pictures, `_s2` only in strong ones.\n",
             md( scc ) if not scc.empty else "_none_\n" ]
  ( rep / "report.md" ).write_text( "\n".join( s ), encoding="utf-8" )
  print( f"wrote {rep / 'report.md'} and {len( tables )} CSV tables" )


if __name__ == "__main__":
  main()
