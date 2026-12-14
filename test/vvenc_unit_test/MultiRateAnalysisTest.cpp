/* -----------------------------------------------------------------------------
Unit tests for the multi-rate analysis file format (MultiRateAnalysis.h).
Same license as the rest of VVenC (Clear BSD), see LICENSE.txt.
------------------------------------------------------------------------------------------- */

#include "EncoderLib/MultiRateAnalysis.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

using namespace vvenc;

namespace
{
int g_failures = 0;

#define MR_EXPECT( cond ) do { if( !( cond ) ) { std::cout << "  FAILED: " #cond " (" << __FILE__ << ":" << __LINE__ << ")\n"; g_failures++; } } while( 0 )

const int CTU = 128;

MRFingerprint makeFp( int qp )
{
  MRFingerprint f;
  f.width = 416; f.height = 240; f.ctuSize = CTU; f.chromaFormat = 1; f.bitDepth = 10;
  f.gopSize = 32; f.intraPeriod = 64; f.dualITree = 1; f.qp = qp; f.targetBitrate = 0; f.framesToEncode = 17;
  return f;
}

int rnd( int lo, int hi ) { return lo + rand() % ( hi - lo + 1 ); }

MRCuRecord randomRecord( int x, int y, int w, int h, int ch )
{
  MRCuRecord r;
  r.x = x; r.y = y; r.w = w; r.h = h; r.chType = ch;
  r.treeType = rnd( 0, 2 ); r.modeType = rnd( 0, 2 );
  r.depth = rnd( 0, 8 ); r.qtDepth = rnd( 0, 4 ); r.btDepth = rnd( 0, 3 ); r.mtDepth = rnd( 0, 3 );
  r.qp = rnd( -12, 63 );
  r.splitSeries = ( (uint64_t)rand() << 32 ) | (uint64_t)rand();
  r.predMode = rnd( 0, 3 ); r.skip = rnd( 0, 1 ); r.mmvdSkip = rnd( 0, 1 ); r.mergeFlag = rnd( 0, 1 ); r.mmvdMergeFlag = rnd( 0, 1 );
  r.ciip = rnd( 0, 1 ); r.geo = rnd( 0, 1 ); r.affine = rnd( 0, 1 );
  r.mergeIdx = rnd( 0, 5 ); r.mergeType = rnd( 0, 3 ); r.mmvdMergeIdx = rnd( 0, 255 ); r.geoSplitDir = rnd( 0, 63 );
  r.geoMergeIdx[0] = rnd( -1, 5 ); r.geoMergeIdx[1] = rnd( -1, 5 );
  r.affineType = rnd( 0, 1 ); r.imv = rnd( 0, 3 ); r.bcwIdx = rnd( 0, 4 ); r.smvdMode = rnd( 0, 1 ); r.interDir = rnd( 0, 3 );
  r.refIdx[0] = rnd( -1, 3 ); r.refIdx[1] = rnd( -1, 3 );
  for( auto& l : r.mv ) for( auto& c : l ) { c[0] = rnd( -200000, 200000 ); c[1] = rnd( -200000, 200000 ); }
  r.intraDir[0] = rnd( 0, 66 ); r.intraDir[1] = rnd( 0, 83 );
  r.mipFlag = rnd( 0, 1 ); r.mipTransposed = rnd( 0, 1 ); r.multiRefIdx = rnd( 0, 2 ); r.ispMode = rnd( 0, 2 );
  r.bdpcm[0] = rnd( 0, 2 ); r.bdpcm[1] = rnd( 0, 2 );
  r.mtsFlag = rnd( 0, 1 ); r.lfnstIdx = rnd( 0, 2 ); r.sbtInfo = rnd( 0, 255 ); r.rootCbf = rnd( 0, 1 );
  return r;
}

// quad-tree split of a CTU down to random sizes, in z-order (like coding order)
void randomQuadTree( std::vector<MRCuRecord>& out, int x, int y, int size, int ch )
{
  if( size > 8 && rnd( 0, 3 ) != 0 )
  {
    const int h = size / 2;
    randomQuadTree( out, x, y, h, ch ); randomQuadTree( out, x + h, y, h, ch );
    randomQuadTree( out, x, y + h, h, ch ); randomQuadTree( out, x + h, y + h, h, ch );
  }
  else
  {
    out.push_back( randomRecord( x, y, size, size, ch ) );
  }
}

MRPictureData randomPicture( int poc )
{
  MRPictureData p;
  p.poc = poc; p.sliceType = rnd( 0, 2 ); p.sliceQp = rnd( 10, 50 ); p.tLayer = rnd( 0, 5 );
  const int wCtus = ( 416 + CTU - 1 ) / CTU, hCtus = ( 240 + CTU - 1 ) / CTU;
  p.ctus.resize( wCtus * hCtus );
  for( int i = 0; i < (int)p.ctus.size(); i++ )
  {
    MRCtuData& c = p.ctus[i];
    c.ctuX = ( i % wCtus ) * CTU; c.ctuY = ( i / wCtus ) * CTU;
    randomQuadTree( c.cus[0], c.ctuX, c.ctuY, CTU, 0 );
    if( rnd( 0, 1 ) ) randomQuadTree( c.cus[1], c.ctuX, c.ctuY, CTU, 1 );
    c.buildGrid( CTU );
  }
  return p;
}

bool samePicture( const MRPictureData& a, const MRPictureData& b )
{
  if( a.poc != b.poc || a.sliceType != b.sliceType || a.sliceQp != b.sliceQp || a.tLayer != b.tLayer || a.ctus.size() != b.ctus.size() ) return false;
  for( size_t i = 0; i < a.ctus.size(); i++ )
  {
    if( a.ctus[i].ctuX != b.ctus[i].ctuX || a.ctus[i].ctuY != b.ctus[i].ctuY ) return false;
    for( int ch = 0; ch < 2; ch++ )
    {
      if( a.ctus[i].cus[ch].size() != b.ctus[i].cus[ch].size() ) return false;
      for( size_t k = 0; k < a.ctus[i].cus[ch].size(); k++ ) if( !( a.ctus[i].cus[ch][k] == b.ctus[i].cus[ch][k] ) ) return false;
    }
  }
  return true;
}

std::vector<char> readAll( const std::string& f )
{
  std::ifstream in( f, std::ios::binary );
  return std::vector<char>( ( std::istreambuf_iterator<char>( in ) ), std::istreambuf_iterator<char>() );
}

void writeAll( const std::string& f, const std::vector<char>& d, size_t n )
{
  std::ofstream out( f, std::ios::binary | std::ios::trunc );
  out.write( d.data(), n );
}

void testRoundTrip( const std::string& file, uint32_t version )
{
  std::vector<MRPictureData> pics;
  const int pocs[] = { 0, 16, 8, 4, 2, 1, 3, 6, 5, 7 };          // out of order, like a random-access GOP
  for( int poc : pocs ) pics.push_back( randomPicture( poc ) );

  std::string err, info;
  {
    MRAnalysisWriter w;
    MR_EXPECT( w.open( file, makeFp( 22 ), err, version ) );
    for( auto& p : pics ) w.writePicture( p );
    w.close();
  }
  MRAnalysisReader r;
  MR_EXPECT( r.open( file, makeFp( 37 ), err, info ) );        // different QP is fine
  MR_EXPECT( info.empty() );
  MR_EXPECT( r.numPictures() == pics.size() );
  MR_EXPECT( r.version() == version );
  MR_EXPECT( r.fingerprint().qp == 22 );
  for( auto it = pics.rbegin(); it != pics.rend(); ++it )      // load in a different order than written
  {
    auto loaded = r.loadPicture( it->poc, CTU );
    MR_EXPECT( loaded != nullptr );
    if( loaded ) MR_EXPECT( samePicture( *it, *loaded ) );
  }
  MR_EXPECT( r.loadPicture( 99, CTU ) == nullptr );
}

void testRewriteTruncates( const std::string& file )
{
  std::string err, info;
  { MRAnalysisWriter w; w.open( file, makeFp( 22 ), err ); w.writePicture( randomPicture( 0 ) ); w.writePicture( randomPicture( 1 ) ); }
  { MRAnalysisWriter w; w.open( file, makeFp( 22 ), err ); w.writePicture( randomPicture( 5 ) ); }   // closed by destructor
  MRAnalysisReader r;
  MR_EXPECT( r.open( file, makeFp( 22 ), err, info ) );
  MR_EXPECT( r.numPictures() == 1 );
  MR_EXPECT( r.loadPicture( 0, CTU ) == nullptr );
  MR_EXPECT( r.loadPicture( 5, CTU ) != nullptr );
}

void testIncompatible( const std::string& file )
{
  std::string err, info;
  { MRAnalysisWriter w; w.open( file, makeFp( 22 ), err ); w.writePicture( randomPicture( 0 ) ); }
  MRFingerprint other = makeFp( 22 );
  other.width = 1920;
  MRAnalysisReader r;
  MR_EXPECT( !r.open( file, other, err, info ) );
  MR_EXPECT( err.find( "width" ) != std::string::npos );

  // a file in the old (v1) format: starts with a raw POC, no magic
  std::ofstream( file, std::ios::binary | std::ios::trunc ) << std::string( "\x00\x00\x00\x00garbage", 11 );
  MRAnalysisReader r2;
  MR_EXPECT( !r2.open( file, makeFp( 22 ), err, info ) );
}

void testMissingFooter( const std::string& file )
{
  std::string err, info;
  std::vector<MRPictureData> pics = { randomPicture( 0 ), randomPicture( 8 ), randomPicture( 4 ) };
  { MRAnalysisWriter w; w.open( file, makeFp( 22 ), err ); for( auto& p : pics ) w.writePicture( p ); }
  std::vector<char> full = readAll( file );

  // find the start of the index: everything before it is header + pictures
  size_t indexPos = 0;
  for( size_t i = 0; i + 4 <= full.size(); i++ ) if( !memcmp( &full[i], "INDX", 4 ) ) indexPos = i;
  MR_EXPECT( indexPos > 0 );

  // 1. writer interrupted after the last picture: index is rebuilt by scanning
  writeAll( file, full, indexPos );
  {
    MRAnalysisReader r;
    MR_EXPECT( r.open( file, makeFp( 22 ), err, info ) );
    MR_EXPECT( !info.empty() );
    MR_EXPECT( r.numPictures() == 3 );
    auto p = r.loadPicture( 4, CTU );
    MR_EXPECT( p && samePicture( *p, pics[2] ) );
  }
  // 2. writer interrupted inside the last picture: earlier pictures still load
  writeAll( file, full, indexPos - 50 );
  {
    MRAnalysisReader r;
    MR_EXPECT( r.open( file, makeFp( 22 ), err, info ) );
    MR_EXPECT( r.numPictures() == 2 );
    MR_EXPECT( r.loadPicture( 4, CTU ) == nullptr );
    auto p = r.loadPicture( 8, CTU );
    MR_EXPECT( p && samePicture( *p, pics[1] ) );
  }
}

// realistic records (inter CU with one MV, or intra CU) must be much smaller in v3 than in v2
void testCompactSize( const std::string& file )
{
  MRPictureData pic;
  pic.poc = 0;
  pic.ctus.resize( 1 );
  MRCtuData& c = pic.ctus[0];
  for( int i = 0; i < 64; i++ )
  {
    MRCuRecord r;
    r.x = ( i % 8 ) * 16; r.y = ( i / 8 ) * 16; r.w = r.h = 16;
    r.depth = 3; r.qtDepth = 3; r.qp = 32; r.splitSeries = 0x1111;
    if( i % 4 )
    {
      r.predMode = 0; r.mergeFlag = i % 2; r.interDir = 1; r.refIdx[0] = 0;
      r.mv[0][0][0] = rnd( -64, 64 ); r.mv[0][0][1] = rnd( -64, 64 );
    }
    else
    {
      r.predMode = 1; r.intraDir[0] = rnd( 0, 66 ); r.intraDir[1] = 0;
    }
    c.cus[0].push_back( r );
  }
  c.buildGrid( CTU );
  size_t sz[2];
  for( uint32_t v = 2; v <= 3; v++ )
  {
    std::string err;
    { MRAnalysisWriter w; w.open( file, makeFp( 22 ), err, v ); w.writePicture( pic ); }
    sz[v - 2] = readAll( file ).size();
    std::string info;
    MRAnalysisReader r;
    MR_EXPECT( r.open( file, makeFp( 22 ), err, info ) );
    auto p = r.loadPicture( 0, CTU );
    MR_EXPECT( p && samePicture( *p, pic ) );
  }
  MR_EXPECT( sz[1] * 3 < sz[0] );
}

void testGridLookup()
{
  for( int iter = 0; iter < 50; iter++ )
  {
    MRCtuData c;
    c.ctuX = 256; c.ctuY = 128;
    randomQuadTree( c.cus[0], c.ctuX, c.ctuY, CTU, 0 );
    c.buildGrid( CTU );
    for( int y = c.ctuY; y < c.ctuY + CTU; y += 4 )
      for( int x = c.ctuX; x < c.ctuX + CTU; x += 4 )
      {
        const MRCuRecord* g = c.lumaCuAt( x, y );
        const MRCuRecord* lin = nullptr;
        for( auto& r : c.cus[0] ) if( r.area().contains( Position( x, y ) ) ) { lin = &r; break; }
        MR_EXPECT( g == lin );
      }
    MR_EXPECT( c.lumaCuAt( c.ctuX - 1, c.ctuY ) == nullptr );
  }
}

void testDepthDecision()
{
  // HQ: one 32x32 CU at the CTU origin, rest 64x64 / 32x32
  MRCtuData hq; hq.ctuX = 0; hq.ctuY = 0;
  hq.cus[0].push_back( randomRecord( 0, 0, 32, 32, 0 ) );
  hq.cus[0].push_back( randomRecord( 32, 0, 32, 32, 0 ) );
  hq.cus[0].push_back( randomRecord( 0, 32, 32, 32, 0 ) );
  hq.cus[0].push_back( randomRecord( 32, 32, 32, 32, 0 ) );
  hq.cus[0].push_back( randomRecord( 64, 0, 64, 64, 0 ) );
  hq.cus[0].push_back( randomRecord( 0, 64, 64, 64, 0 ) );
  hq.cus[0].push_back( randomRecord( 64, 64, 64, 64, 0 ) );
  hq.buildGrid( CTU );
  const int l2 = 7;

  // whole CTU is not inside a single HQ CU: no constraint
  MRDepthDecision d = mrDecideDepth( &hq, nullptr, Area( 0, 0, 128, 128 ), 0, 0, l2, false );
  MR_EXPECT( !d.forceNotSplit && !d.forceSplit );
  // 64x64 at (64,0) equals an HQ CU: do not split further
  d = mrDecideDepth( &hq, nullptr, Area( 64, 0, 64, 64 ), 0, 1, l2, false );
  MR_EXPECT( d.forceNotSplit && !d.forceSplit );
  // 32x32 at origin equals an HQ CU: do not split further
  d = mrDecideDepth( &hq, nullptr, Area( 0, 0, 32, 32 ), 0, 2, l2, false );
  MR_EXPECT( d.forceNotSplit );
  // 64x64 at origin contains several HQ CUs: free
  d = mrDecideDepth( &hq, nullptr, Area( 0, 0, 64, 64 ), 0, 1, l2, false );
  MR_EXPECT( !d.forceNotSplit && !d.forceSplit );

  // LQ: a single 64x64 CU at origin
  MRCtuData lq; lq.ctuX = 0; lq.ctuY = 0;
  lq.cus[0].push_back( randomRecord( 0, 0, 64, 64, 0 ) );
  lq.buildGrid( CTU );
  d = mrDecideDepth( nullptr, &lq, Area( 0, 0, 128, 128 ), 0, 0, l2, false );
  MR_EXPECT( d.forceSplit && !d.forceNotSplit );               // must split down to 64x64
  d = mrDecideDepth( nullptr, &lq, Area( 0, 0, 64, 64 ), 0, 1, l2, false );
  MR_EXPECT( !d.forceSplit && !d.forceNotSplit );
  d = mrDecideDepth( nullptr, &lq, Area( 0, 0, 64, 64 ), 0, 2, l2, true );
  MR_EXPECT( d.forceNotSplit );                                // relaxed: at most one level below LQ

  // chroma tree with no chroma data: no constraint
  d = mrDecideDepth( &hq, &lq, Area( 0, 0, 32, 32 ), 1, 2, l2, true );
  MR_EXPECT( !d.forceNotSplit && !d.forceSplit );
}
} // namespace

bool test_MultiRateAnalysis()
{
  g_failures = 0;
  const std::string file = "mr_unit_test.vvmr";
  testRoundTrip( file, 3 );
  testRoundTrip( file, 2 );            // v2 files stay readable
  testCompactSize( file );
  testRewriteTruncates( file );
  testIncompatible( file );
  testMissingFooter( file );
  testGridLookup();
  testDepthDecision();
  std::remove( file.c_str() );
  std::cout << ( g_failures ? "  multi-rate analysis tests FAILED\n" : "  multi-rate analysis tests passed\n" );
  return g_failures == 0;
}
