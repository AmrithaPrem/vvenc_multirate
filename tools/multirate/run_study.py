#!/usr/bin/env python3
"""
Multi-rate agreement study: run all encodes.

For every sequence in --seqdir (file names like Name_1920x1080_50.yuv):

  1. reference encodes at the HQ and LQ QPs (default 22 and 37), saving analysis files
  2. for every test QP (default 27 and 32):
       * a "plain" encode without multi-rate options: the baseline for rate, PSNR and time
       * a "log" encode: loads both references but does not constrain anything
         (--analysis-load-mode 11) and writes the per-CU comparison log. Its bitstream equals
         the plain encode, but writing the log takes time, so it is not used for timing.
       * one constrained encode per --modes entry (default 3 and 7) for speed / BD-rate

Jobs run in parallel (--jobs) and the script can be re-run: finished encodes are skipped.
Results go to <out>/results.csv; logs to <out>/logs/. Then run analyze_study.py.

Works on Windows and Linux. Only the Python standard library is needed.
"""

import argparse
import concurrent.futures as cf
import csv
import os
import re
import subprocess
import sys
import time
from pathlib import Path

SEQ_RE = re.compile( r"^(?P<name>.+?)_(?P<w>\d+)x(?P<h>\d+)_(?P<fps>\d+)(?:fps)?(?:_(?P<bd>\d+)bit)?\.yuv$", re.IGNORECASE )
SUMMARY_RE = re.compile( r"^\S+ \[info\]:\s+(\d+)\s+a\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)" )
TIME_RE = re.compile( r"Total Time:\s+([\d.]+) sec" )
SCC_RE = re.compile( r"multi-rate: (\d+) pictures, screen content detected in (\d+) \(weak or strong\) and (\d+) \(strong\)" )


def default_encoder():
  repo = Path( __file__ ).resolve().parents[2]
  exe = "vvencapp.exe" if os.name == "nt" else "vvencapp"
  for cand in [ repo / "bin" / "release-static" / exe, repo / "bin" / "release-shared" / exe ]:
    if cand.exists():
      return str( cand )
  return exe


def find_sequences( seqdir, bitdepth, only ):
  seqs = []
  for f in sorted( Path( seqdir ).glob( "*.yuv" ) ):
    m = SEQ_RE.match( f.name )
    if not m:
      print( f"skipping {f.name}: name does not look like Name_WxH_fps.yuv" )
      continue
    name = m.group( "name" )
    if only and name not in only:
      continue
    w, h, fps = int( m.group( "w" ) ), int( m.group( "h" ) ), int( m.group( "fps" ) )
    bd = int( m.group( "bd" ) ) if m.group( "bd" ) else bitdepth
    frame_bytes = w * h * 3 // 2 * ( 2 if bd > 8 else 1 )
    seqs.append( dict( name=name, path=str( f ), w=w, h=h, fps=fps, bd=bd, frames_available=f.stat().st_size // frame_bytes ) )
  return seqs


def parse_mode( mode ):
  """'log' -> HQ+LQ log only; 'm3' -> load mode 3; 'm3_a256_t3' -> load mode 3, HQ bound only for
  partitions >= 256 luma samples and temporal layer >= 3."""
  if mode == "log":
    return 11, []
  parts = mode[1:].split( "_" )
  extra = []
  for p in parts[1:]:
    if p.startswith( "a" ):
      extra += [ "--analysis-hq-min-size", p[1:] ]
    elif p.startswith( "t" ):
      extra += [ "--analysis-hq-min-tlayer", p[1:] ]
    elif p.startswith( "s" ):
      extra += [ "--analysis-hq-scc-off", p[1:] ]
    else:
      raise SystemExit( f"unknown mode part '{p}' in '{mode}' (use e.g. 3, 3_a256, 3_t3, 3_a256_t3, 3_a256_t3_s1)" )
  return int( parts[0] ), extra


class Job:
  def __init__( self, seq, qp, mode, args, outdir ):
    self.seq, self.qp, self.mode, self.args = seq, qp, mode, args
    tag = f"{seq['name']}_q{qp}_{mode}"
    self.bitstream = outdir / "bitstreams" / f"{tag}.266"
    self.log = outdir / "logs" / f"{tag}.txt"
    self.analysis = outdir / "analysis" / f"{seq['name']}_q{qp}.vvmr" if mode == "ref" else None
    self.cmplog = outdir / "logs" / f"{seq['name']}_q{qp}.csv" if mode == "log" else None

  def done( self ):
    if not self.log.exists() or "Total Time" not in self.log.read_text( errors="ignore" ):
      return False
    return all( p is None or p.exists() for p in ( self.bitstream, self.analysis, self.cmplog ) )

  def command( self, refs ):
    a, s = self.args, self.seq
    frames = min( a.frames, s["frames_available"] )
    cmd = [ a.encoder, "-i", s["path"], "-s", f"{s['w']}x{s['h']}", "-r", str( s["fps"] ),
            "-c", "yuv420_10" if s["bd"] > 8 else "yuv420", "--preset", a.preset, "-q", str( self.qp ),
            "-f", str( frames ), "-t", str( a.threads ), "-o", str( self.bitstream ) ]
    if self.mode == "ref":
      cmd += [ "--analysis-save-mode", "1", "--analysis-save", str( self.analysis ) ]
    elif self.mode == "plain":
      pass   # independent encode without any multi-rate option: timing baseline
    else:
      load_mode, extra = parse_mode( self.mode )
      cmd += [ "--analysis-load-mode", str( load_mode ), "--analysis-load-hq", str( refs[0] ), "--analysis-load-lq", str( refs[1] ) ] + extra
      if self.mode == "log":
        cmd += [ "--analysis-log", str( self.cmplog ) ]
    return cmd


def run_job( job, refs ):
  if job.done():
    return job, "skipped"
  cmd = job.command( refs )
  t0 = time.time()
  with open( job.log, "w" ) as f:
    f.write( " ".join( f'"{c}"' if " " in c else c for c in cmd ) + "\n" )
    f.flush()
    rc = subprocess.run( cmd, stdout=f, stderr=subprocess.STDOUT ).returncode
  if rc != 0:
    return job, f"FAILED (exit {rc}, see {job.log})"
  return job, f"done in {time.time() - t0:.0f} s"


def parse_log( job ):
  text = job.log.read_text( errors="ignore" ) if job.log.exists() else ""
  row = dict( seq=job.seq["name"], width=job.seq["w"], height=job.seq["h"], qp=job.qp, mode=job.mode )
  for line in text.splitlines():
    m = SUMMARY_RE.match( line )
    if m:
      row.update( frames=int( m.group( 1 ) ), kbps=float( m.group( 2 ) ), psnr_y=float( m.group( 3 ) ),
                  psnr_u=float( m.group( 4 ) ), psnr_v=float( m.group( 5 ) ), psnr_yuv=float( m.group( 6 ) ) )
    m = TIME_RE.search( line )
    if m:
      row["time_s"] = float( m.group( 1 ) )
    m = SCC_RE.search( line )
    if m:
      row.update( scc_pics=int( m.group( 1 ) ), scc_weak=int( m.group( 2 ) ), scc_strong=int( m.group( 3 ) ) )
  if job.analysis is not None and job.analysis.exists():
    row["analysis_bytes"] = job.analysis.stat().st_size
  return row


def run_parallel( jobs, refs_of, n_jobs, label ):
  failed = False
  print( f"\n== {label}: {len( jobs )} encodes, {n_jobs} at a time" )
  with cf.ThreadPoolExecutor( max_workers=n_jobs ) as ex:
    futs = [ ex.submit( run_job, j, refs_of( j ) ) for j in jobs ]
    for i, fut in enumerate( cf.as_completed( futs ), 1 ):
      job, status = fut.result()
      failed |= status.startswith( "FAILED" )
      print( f"  [{i}/{len( jobs )}] {job.seq['name']} QP {job.qp} {job.mode}: {status}", flush=True )
  return not failed


def main():
  ap = argparse.ArgumentParser( description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter )
  ap.add_argument( "--seqdir", required=True, help="folder with Name_WxH_fps.yuv files" )
  ap.add_argument( "--out", default="mr_study", help="output folder (default: mr_study)" )
  ap.add_argument( "--encoder", default=default_encoder(), help="path to vvencapp" )
  ap.add_argument( "--frames", type=int, default=33, help="frames per sequence (default 33)" )
  ap.add_argument( "--preset", default="medium" )
  ap.add_argument( "--ref-qps", type=int, nargs=2, default=[ 22, 37 ], metavar=( "HQ", "LQ" ) )
  ap.add_argument( "--test-qps", type=int, nargs="+", default=[ 27, 32 ] )
  ap.add_argument( "--modes", default="3,7", help="constrained modes for speed/BD-rate, comma separated, empty for none. "
                   "A mode is a load mode, optionally with HQ-bound thresholds: 3_a256 (HQ bound only for partitions "
                   ">= 256 luma samples), 3_t3 (only temporal layer >= 3), 3_a256_t3 (both)" )
  ap.add_argument( "--bitdepth", type=int, default=8, help="bit depth of the yuv files if not in the file name (default 8)" )
  ap.add_argument( "--seqs", nargs="*", help="only these sequence names" )
  cores = os.cpu_count() or 4
  ap.add_argument( "--threads", type=int, default=4, help="threads per encode (default 4)" )
  ap.add_argument( "--jobs", type=int, default=max( 1, cores // 4 ), help=f"encodes in parallel (default {max( 1, cores // 4 )} on this machine)" )
  ap.add_argument( "--dry-run", action="store_true", help="only print the commands" )
  args = ap.parse_args()

  out = Path( args.out )
  for d in ( "bitstreams", "logs", "analysis" ):
    ( out / d ).mkdir( parents=True, exist_ok=True )

  seqs = find_sequences( args.seqdir, args.bitdepth, set( args.seqs or [] ) )
  if not seqs:
    sys.exit( "no sequences found" )
  # all output files are keyed by the sequence name: sequences that share a name at different
  # resolutions (e.g. RaceHorses in classes C and D) get the resolution appended
  counts = {}
  for s in seqs:
    counts[s["name"]] = counts.get( s["name"], 0 ) + 1
  for s in seqs:
    if counts[s["name"]] > 1:
      s["name"] = f"{s['name']}_{s['w']}x{s['h']}"
  names = [ s["name"] for s in seqs ]
  if len( set( names ) ) != len( names ):
    sys.exit( "two sequence files map to the same name: " + ", ".join( sorted( n for n in names if names.count( n ) > 1 ) ) )
  print( f"encoder: {args.encoder}" )
  for s in seqs:
    print( f"  {s['name']}: {s['w']}x{s['h']} {s['fps']} fps, {s['bd']} bit, {min( args.frames, s['frames_available'] )} of {s['frames_available']} frames" )

  hq, lq = args.ref_qps
  modes = [ f"m{m.strip()}" for m in args.modes.split( "," ) if m.strip() ]
  for m in modes:
    parse_mode( m )   # validate before starting
  ref_jobs = { ( s["name"], qp ): Job( s, qp, "ref", args, out ) for s in seqs for qp in ( hq, lq ) }
  dep_jobs = [ Job( s, qp, mode, args, out ) for s in seqs for qp in args.test_qps for mode in [ "plain", "log" ] + modes ]
  refs_of = lambda j: ( ref_jobs[( j.seq["name"], hq )].analysis, ref_jobs[( j.seq["name"], lq )].analysis )

  if args.dry_run:
    for j in list( ref_jobs.values() ) + dep_jobs:
      print( " ".join( j.command( refs_of( j ) ) ) )
    return

  ok = run_parallel( list( ref_jobs.values() ), refs_of, args.jobs, "reference encodes" )
  if not ok:
    sys.exit( "some reference encodes failed; fix them and re-run (finished encodes are kept)" )
  ok = run_parallel( dep_jobs, refs_of, args.jobs, "test encodes" )

  rows = [ parse_log( j ) for j in list( ref_jobs.values() ) + dep_jobs ]
  fields = [ "seq", "width", "height", "qp", "mode", "frames", "kbps", "psnr_y", "psnr_u", "psnr_v", "psnr_yuv", "time_s", "analysis_bytes",
             "scc_pics", "scc_weak", "scc_strong" ]
  with open( out / "results.csv", "w", newline="" ) as f:
    w = csv.DictWriter( f, fieldnames=fields )
    w.writeheader()
    for r in rows:
      w.writerow( { k: r.get( k, "" ) for k in fields } )
  print( f"\nwrote {out / 'results.csv'}" )
  print( f"next: python analyze_study.py --out {out}" )
  if not ok:
    sys.exit( "some test encodes failed (see above)" )


if __name__ == "__main__":
  main()
