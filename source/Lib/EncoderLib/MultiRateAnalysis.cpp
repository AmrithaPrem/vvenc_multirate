/* -----------------------------------------------------------------------------
The copyright in this software is being made available under the Clear BSD
License, included below. No patent rights, trademark rights and/or 
other Intellectual Property Rights other than the copyrights concerning 
the Software are granted under this license.

The Clear BSD License

Copyright (c) 2019-2026, Fraunhofer-Gesellschaft zur Förderung der angewandten Forschung e.V. & The VVenC Authors.
All rights reserved.

Redistribution and use in source and binary forms, with or without modification,
are permitted (subject to the limitations in the disclaimer below) provided that
the following conditions are met:

     * Redistributions of source code must retain the above copyright notice,
     this list of conditions and the following disclaimer.

     * Redistributions in binary form must reproduce the above copyright
     notice, this list of conditions and the following disclaimer in the
     documentation and/or other materials provided with the distribution.

     * Neither the name of the copyright holder nor the names of its
     contributors may be used to endorse or promote products derived from this
     software without specific prior written permission.

NO EXPRESS OR IMPLIED LICENSES TO ANY PARTY'S PATENT RIGHTS ARE GRANTED BY
THIS LICENSE. THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND
CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A
PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR
BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER
IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
POSSIBILITY OF SUCH DAMAGE.


------------------------------------------------------------------------------------------- */
/** \file     MultiRateAnalysis.cpp
    \brief    Multi-rate encoding: save/load of encoder analysis data (file format v2)
*/

#include "MultiRateAnalysis.h"
#include "EncCfg.h"
#include "CommonLib/Picture.h"
#include "CommonLib/CodingStructure.h"
#include "CommonLib/Unit.h"
#include "CommonLib/UnitTools.h"

#include <algorithm>
#include <cstring>
#include <sstream>

//! \ingroup EncoderLib
//! \{

namespace vvenc {

namespace
{
const char     FILE_MAGIC[4]   = { 'V', 'V', 'M', 'R' };
const char     PIC_MAGIC[4]    = { 'P', 'I', 'C', 'T' };
const char     INDEX_MAGIC[4]  = { 'I', 'N', 'D', 'X' };
const char     FOOTER_MAGIC[8] = { 'V', 'V', 'M', 'R', 'E', 'N', 'D', '\0' };
const uint16_t NO_CU           = 0xFFFF;

// ---------------------------------------------------------------------------------------------
// little-endian serialization, independent of host byte order and struct padding
// ---------------------------------------------------------------------------------------------
class ByteWriter
{
public:
  template<typename T> void put( T v )
  {
    typename std::make_unsigned<T>::type u = static_cast<typename std::make_unsigned<T>::type>( v );
    for( size_t i = 0; i < sizeof( T ); i++ ) { m_buf.push_back( static_cast<char>( ( u >> ( 8 * i ) ) & 0xFF ) ); }
  }
  void putBytes( const char* p, size_t n ) { m_buf.insert( m_buf.end(), p, p + n ); }
  void putUV( uint64_t v )                                    // unsigned LEB128
  {
    while( v >= 0x80 ) { m_buf.push_back( static_cast<char>( ( v & 0x7F ) | 0x80 ) ); v >>= 7; }
    m_buf.push_back( static_cast<char>( v ) );
  }
  void putSV( int64_t v ) { putUV( ( static_cast<uint64_t>( v ) << 1 ) ^ static_cast<uint64_t>( v >> 63 ) ); }   // zig-zag
  const std::vector<char>& data() const { return m_buf; }
  size_t size() const { return m_buf.size(); }
private:
  std::vector<char> m_buf;
};

class ByteReader
{
public:
  ByteReader( const char* p, size_t n ) : m_p( p ), m_n( n ) {}
  template<typename T> T get()
  {
    if( m_pos + sizeof( T ) > m_n ) { m_ok = false; return T( 0 ); }
    typename std::make_unsigned<T>::type u = 0;
    for( size_t i = 0; i < sizeof( T ); i++ )
    {
      u |= static_cast<typename std::make_unsigned<T>::type>( static_cast<uint8_t>( m_p[m_pos + i] ) ) << ( 8 * i );
    }
    m_pos += sizeof( T );
    return static_cast<T>( u );
  }
  bool getBytes( char* dst, size_t n )
  {
    if( m_pos + n > m_n ) { m_ok = false; return false; }
    memcpy( dst, m_p + m_pos, n ); m_pos += n; return true;
  }
  uint64_t getUV()
  {
    uint64_t v = 0;
    for( int shift = 0; shift < 64; shift += 7 )
    {
      if( m_pos >= m_n ) { m_ok = false; return 0; }
      const uint8_t b = static_cast<uint8_t>( m_p[m_pos++] );
      v |= static_cast<uint64_t>( b & 0x7F ) << shift;
      if( !( b & 0x80 ) ) return v;
    }
    m_ok = false;
    return 0;
  }
  int64_t getSV() { const uint64_t u = getUV(); return static_cast<int64_t>( u >> 1 ) ^ -static_cast<int64_t>( u & 1 ); }
  bool ok() const { return m_ok; }
  size_t pos() const { return m_pos; }
private:
  const char* m_p;
  size_t      m_n;
  size_t      m_pos = 0;
  bool        m_ok  = true;
};

void putCu( ByteWriter& bw, const MRCuRecord& r )
{
  bw.put( r.x ); bw.put( r.y ); bw.put( r.w ); bw.put( r.h );
  bw.put( r.chType ); bw.put( r.treeType ); bw.put( r.modeType );
  bw.put( r.depth ); bw.put( r.qtDepth ); bw.put( r.btDepth ); bw.put( r.mtDepth );
  bw.put( r.qp );
  bw.put( r.splitSeries );

  bw.put( r.predMode );
  bw.put( r.skip ); bw.put( r.mmvdSkip ); bw.put( r.mergeFlag ); bw.put( r.mmvdMergeFlag ); bw.put( r.ciip ); bw.put( r.geo ); bw.put( r.affine );
  bw.put( r.mergeIdx ); bw.put( r.mergeType ); bw.put( r.mmvdMergeIdx ); bw.put( r.geoSplitDir );
  bw.put( r.geoMergeIdx[0] ); bw.put( r.geoMergeIdx[1] );
  bw.put( r.affineType ); bw.put( r.imv ); bw.put( r.bcwIdx ); bw.put( r.smvdMode ); bw.put( r.interDir );
  bw.put( r.refIdx[0] ); bw.put( r.refIdx[1] );
  for( int l = 0; l < 2; l++ ) for( int c = 0; c < 3; c++ ) { bw.put( r.mv[l][c][0] ); bw.put( r.mv[l][c][1] ); }

  bw.put( r.intraDir[0] ); bw.put( r.intraDir[1] );
  bw.put( r.mipFlag ); bw.put( r.mipTransposed ); bw.put( r.multiRefIdx ); bw.put( r.ispMode );
  bw.put( r.bdpcm[0] ); bw.put( r.bdpcm[1] );

  bw.put( r.mtsFlag ); bw.put( r.lfnstIdx ); bw.put( r.sbtInfo ); bw.put( r.rootCbf );
}

MRCuRecord getCu( ByteReader& br )
{
  MRCuRecord r;
  r.x = br.get<uint16_t>(); r.y = br.get<uint16_t>(); r.w = br.get<uint16_t>(); r.h = br.get<uint16_t>();
  r.chType = br.get<uint8_t>(); r.treeType = br.get<uint8_t>(); r.modeType = br.get<uint8_t>();
  r.depth = br.get<uint8_t>(); r.qtDepth = br.get<uint8_t>(); r.btDepth = br.get<uint8_t>(); r.mtDepth = br.get<uint8_t>();
  r.qp = br.get<int8_t>();
  r.splitSeries = br.get<uint64_t>();

  r.predMode = br.get<uint8_t>();
  r.skip = br.get<uint8_t>(); r.mmvdSkip = br.get<uint8_t>(); r.mergeFlag = br.get<uint8_t>(); r.mmvdMergeFlag = br.get<uint8_t>();
  r.ciip = br.get<uint8_t>(); r.geo = br.get<uint8_t>(); r.affine = br.get<uint8_t>();
  r.mergeIdx = br.get<uint8_t>(); r.mergeType = br.get<uint8_t>(); r.mmvdMergeIdx = br.get<uint8_t>(); r.geoSplitDir = br.get<uint8_t>();
  r.geoMergeIdx[0] = br.get<int8_t>(); r.geoMergeIdx[1] = br.get<int8_t>();
  r.affineType = br.get<uint8_t>(); r.imv = br.get<uint8_t>(); r.bcwIdx = br.get<uint8_t>(); r.smvdMode = br.get<uint8_t>(); r.interDir = br.get<uint8_t>();
  r.refIdx[0] = br.get<int16_t>(); r.refIdx[1] = br.get<int16_t>();
  for( int l = 0; l < 2; l++ ) for( int c = 0; c < 3; c++ ) { r.mv[l][c][0] = br.get<int32_t>(); r.mv[l][c][1] = br.get<int32_t>(); }

  r.intraDir[0] = br.get<uint8_t>(); r.intraDir[1] = br.get<uint8_t>();
  r.mipFlag = br.get<uint8_t>(); r.mipTransposed = br.get<uint8_t>(); r.multiRefIdx = br.get<uint8_t>(); r.ispMode = br.get<uint8_t>();
  r.bdpcm[0] = br.get<uint8_t>(); r.bdpcm[1] = br.get<uint8_t>();

  r.mtsFlag = br.get<uint8_t>(); r.lfnstIdx = br.get<uint8_t>(); r.sbtInfo = br.get<uint8_t>(); r.rootCbf = br.get<uint8_t>();
  return r;
}

// ---------------------------------------------------------------------------------------------
// v3: compact, lossless record coding
//   geometry   : x,y relative to the CTU (varint), log2 width/height in one byte (0xFF escape for
//                non power-of-two sizes, followed by varint width/height)
//   always     : chType|treeType|modeType, depth, qtDepth|btDepth, mtDepth, qp, splitSeries, predMode,
//                flag byte, presence byte
//   presence 1 : merge/inter side info + reference indices (field mask, then the non-default fields as varints)
//   presence 2 : motion vectors (per list: number of control points, then zig-zag varint pairs)
//   presence 4 : intra fields (field mask, then the non-zero fields)
//   presence 8 : transform fields
// ---------------------------------------------------------------------------------------------
enum : uint8_t { P_INTER = 1, P_MV = 2, P_INTRA = 4, P_TRAFO = 8 };

int numCtrlPts( const MRCuRecord& r, int l )
{
  for( int c = 2; c >= 0; c-- ) if( r.mv[l][c][0] || r.mv[l][c][1] ) return c + 1;
  return 0;
}

bool isPow2( int v ) { return v > 0 && ( v & ( v - 1 ) ) == 0; }

void putCuV3( ByteWriter& bw, const MRCuRecord& r, int ctuX, int ctuY )
{
  bw.putSV( (int)r.x - ctuX );
  bw.putSV( (int)r.y - ctuY );
  if( isPow2( r.w ) && isPow2( r.h ) && r.w <= ( 1 << 14 ) && r.h <= ( 1 << 14 ) )
  {
    bw.put( static_cast<uint8_t>( floorLog2( (int)r.w ) | ( floorLog2( (int)r.h ) << 4 ) ) );
  }
  else
  {
    bw.put( uint8_t( 0xFF ) ); bw.putUV( r.w ); bw.putUV( r.h );
  }
  bw.put( static_cast<uint8_t>( ( r.chType & 3 ) | ( ( r.treeType & 3 ) << 2 ) | ( ( r.modeType & 3 ) << 4 ) ) );
  bw.putUV( r.depth );
  bw.put( static_cast<uint8_t>( ( r.qtDepth & 15 ) | ( ( r.btDepth & 15 ) << 4 ) ) );
  bw.putUV( r.mtDepth );
  bw.putSV( r.qp );
  bw.putUV( r.splitSeries );
  bw.put( r.predMode );
  bw.put( static_cast<uint8_t>( ( r.skip ? 1 : 0 ) | ( r.mmvdSkip ? 2 : 0 ) | ( r.mergeFlag ? 4 : 0 ) | ( r.mmvdMergeFlag ? 8 : 0 ) |
                                ( r.ciip ? 16 : 0 ) | ( r.geo ? 32 : 0 ) | ( r.affine ? 64 : 0 ) | ( r.rootCbf ? 128 : 0 ) ) );

  const bool hasInter = r.mergeIdx || r.mergeType || r.mmvdMergeIdx || r.geoSplitDir || r.geoMergeIdx[0] || r.geoMergeIdx[1] ||
                        r.affineType || r.imv || r.bcwIdx || r.smvdMode || r.interDir || r.refIdx[0] != -1 || r.refIdx[1] != -1;
  const int  nCp[2]   = { numCtrlPts( r, 0 ), numCtrlPts( r, 1 ) };
  const bool hasMv    = nCp[0] || nCp[1];
  const bool hasIntra = r.intraDir[0] || r.intraDir[1] || r.mipFlag || r.mipTransposed || r.multiRefIdx || r.ispMode || r.bdpcm[0] || r.bdpcm[1];
  const bool hasTrafo = r.mtsFlag || r.lfnstIdx || r.sbtInfo;
  bw.put( static_cast<uint8_t>( ( hasInter ? P_INTER : 0 ) | ( hasMv ? P_MV : 0 ) | ( hasIntra ? P_INTRA : 0 ) | ( hasTrafo ? P_TRAFO : 0 ) ) );

  if( hasInter )
  {
    const int64_t v[13] = { r.interDir, r.refIdx[0] + 1, r.refIdx[1] + 1, r.mergeIdx, r.imv, r.bcwIdx, r.mergeType, r.mmvdMergeIdx,
                            r.geoSplitDir, r.geoMergeIdx[0], r.geoMergeIdx[1], r.affineType, r.smvdMode };
    uint32_t mask = 0;
    for( int i = 0; i < 13; i++ ) if( v[i] ) mask |= 1u << i;
    bw.putUV( mask );
    for( int i = 0; i < 13; i++ ) if( v[i] ) bw.putSV( v[i] );
  }
  if( hasMv )
  {
    bw.put( static_cast<uint8_t>( nCp[0] | ( nCp[1] << 2 ) ) );
    for( int l = 0; l < 2; l++ ) for( int c = 0; c < nCp[l]; c++ ) { bw.putSV( r.mv[l][c][0] ); bw.putSV( r.mv[l][c][1] ); }
  }
  if( hasIntra )
  {
    const uint8_t v[8] = { r.intraDir[0], r.intraDir[1], r.mipFlag, r.mipTransposed, r.multiRefIdx, r.ispMode, r.bdpcm[0], r.bdpcm[1] };
    uint8_t mask = 0;
    for( int i = 0; i < 8; i++ ) if( v[i] ) mask |= 1u << i;
    bw.put( mask );
    for( int i = 0; i < 8; i++ ) if( v[i] ) bw.put( v[i] );
  }
  if( hasTrafo )
  {
    bw.put( r.mtsFlag ); bw.put( r.lfnstIdx ); bw.put( r.sbtInfo );
  }
}

MRCuRecord getCuV3( ByteReader& br, int ctuX, int ctuY )
{
  MRCuRecord r;
  r.x = static_cast<uint16_t>( ctuX + br.getSV() );
  r.y = static_cast<uint16_t>( ctuY + br.getSV() );
  const uint8_t sz = br.get<uint8_t>();
  if( sz == 0xFF ) { r.w = static_cast<uint16_t>( br.getUV() ); r.h = static_cast<uint16_t>( br.getUV() ); }
  else             { r.w = static_cast<uint16_t>( 1 << ( sz & 15 ) ); r.h = static_cast<uint16_t>( 1 << ( sz >> 4 ) ); }
  const uint8_t types = br.get<uint8_t>();
  r.chType = types & 3; r.treeType = ( types >> 2 ) & 3; r.modeType = ( types >> 4 ) & 3;
  r.depth = static_cast<uint8_t>( br.getUV() );
  const uint8_t qb = br.get<uint8_t>();
  r.qtDepth = qb & 15; r.btDepth = qb >> 4;
  r.mtDepth = static_cast<uint8_t>( br.getUV() );
  r.qp = static_cast<int8_t>( br.getSV() );
  r.splitSeries = br.getUV();
  r.predMode = br.get<uint8_t>();
  const uint8_t f = br.get<uint8_t>();
  r.skip = f & 1; r.mmvdSkip = ( f >> 1 ) & 1; r.mergeFlag = ( f >> 2 ) & 1; r.mmvdMergeFlag = ( f >> 3 ) & 1;
  r.ciip = ( f >> 4 ) & 1; r.geo = ( f >> 5 ) & 1; r.affine = ( f >> 6 ) & 1; r.rootCbf = ( f >> 7 ) & 1;
  const uint8_t p = br.get<uint8_t>();

  if( p & P_INTER )
  {
    const uint64_t mask = br.getUV();
    int64_t v[13] = {};
    for( int i = 0; i < 13; i++ ) if( ( mask >> i ) & 1 ) v[i] = br.getSV();
    r.interDir = (uint8_t)v[0]; r.refIdx[0] = (int16_t)( v[1] - 1 ); r.refIdx[1] = (int16_t)( v[2] - 1 );
    r.mergeIdx = (uint8_t)v[3]; r.imv = (uint8_t)v[4]; r.bcwIdx = (uint8_t)v[5]; r.mergeType = (uint8_t)v[6]; r.mmvdMergeIdx = (uint8_t)v[7];
    r.geoSplitDir = (uint8_t)v[8]; r.geoMergeIdx[0] = (int8_t)v[9]; r.geoMergeIdx[1] = (int8_t)v[10]; r.affineType = (uint8_t)v[11]; r.smvdMode = (uint8_t)v[12];
  }
  if( p & P_MV )
  {
    const uint8_t n = br.get<uint8_t>();
    const int nCp[2] = { std::min( 3, n & 3 ), std::min( 3, ( n >> 2 ) & 3 ) };
    for( int l = 0; l < 2; l++ ) for( int c = 0; c < nCp[l]; c++ )
    {
      r.mv[l][c][0] = static_cast<int32_t>( br.getSV() ); r.mv[l][c][1] = static_cast<int32_t>( br.getSV() );
    }
  }
  if( p & P_INTRA )
  {
    const uint8_t mask = br.get<uint8_t>();
    uint8_t v[8] = {};
    for( int i = 0; i < 8; i++ ) if( ( mask >> i ) & 1 ) v[i] = br.get<uint8_t>();
    r.intraDir[0] = v[0]; r.intraDir[1] = v[1]; r.mipFlag = v[2]; r.mipTransposed = v[3];
    r.multiRefIdx = v[4]; r.ispMode = v[5]; r.bdpcm[0] = v[6]; r.bdpcm[1] = v[7];
  }
  if( p & P_TRAFO )
  {
    r.mtsFlag = br.get<uint8_t>(); r.lfnstIdx = br.get<uint8_t>(); r.sbtInfo = br.get<uint8_t>();
  }
  return r;
}

void putFingerprint( ByteWriter& bw, const MRFingerprint& f )
{
  bw.put( f.width ); bw.put( f.height ); bw.put( f.ctuSize ); bw.put( f.chromaFormat ); bw.put( f.bitDepth );
  bw.put( f.gopSize ); bw.put( f.intraPeriod ); bw.put( f.dualITree );
  bw.put( f.qp ); bw.put( f.targetBitrate ); bw.put( f.framesToEncode );
}

MRFingerprint getFingerprint( ByteReader& br )
{
  MRFingerprint f;
  f.width = br.get<int32_t>(); f.height = br.get<int32_t>(); f.ctuSize = br.get<int32_t>(); f.chromaFormat = br.get<int32_t>();
  f.bitDepth = br.get<int32_t>(); f.gopSize = br.get<int32_t>(); f.intraPeriod = br.get<int32_t>(); f.dualITree = br.get<int32_t>();
  f.qp = br.get<int32_t>(); f.targetBitrate = br.get<int32_t>(); f.framesToEncode = br.get<int32_t>();
  return f;
}

void serializePicture( ByteWriter& bw, const MRPictureData& pic, uint32_t version )
{
  ByteWriter body;
  body.put( pic.poc ); body.put( pic.sliceType ); body.put( pic.sliceQp ); body.put( pic.tLayer ); body.put( uint8_t( 0 ) );
  body.put( static_cast<uint32_t>( pic.ctus.size() ) );
  for( const auto& ctu : pic.ctus )
  {
    body.put( static_cast<uint16_t>( ctu.ctuX ) ); body.put( static_cast<uint16_t>( ctu.ctuY ) );
    for( int ch = 0; ch < MAX_NUM_CH; ch++ )
    {
      if( version >= 3 )
      {
        body.putUV( ctu.cus[ch].size() );
        for( const auto& cu : ctu.cus[ch] ) putCuV3( body, cu, ctu.ctuX, ctu.ctuY );
      }
      else
      {
        body.put( static_cast<uint32_t>( ctu.cus[ch].size() ) );
        for( const auto& cu : ctu.cus[ch] ) putCu( body, cu );
      }
    }
  }
  bw.putBytes( PIC_MAGIC, 4 );
  bw.put( static_cast<uint64_t>( body.size() ) );
  bw.putBytes( body.data().data(), body.size() );
}

bool deserializePictureBody( const std::vector<char>& buf, int ctuSize, uint32_t version, MRPictureData& pic )
{
  ByteReader br( buf.data(), buf.size() );
  pic.poc = br.get<int32_t>(); pic.sliceType = br.get<uint8_t>(); pic.sliceQp = br.get<int8_t>(); pic.tLayer = br.get<uint8_t>(); br.get<uint8_t>();
  const uint32_t numCtus = br.get<uint32_t>();
  if( !br.ok() || numCtus > ( 1u << 20 ) ) return false;
  pic.ctus.resize( numCtus );
  for( auto& ctu : pic.ctus )
  {
    ctu.ctuX = br.get<uint16_t>(); ctu.ctuY = br.get<uint16_t>();
    for( int ch = 0; ch < MAX_NUM_CH; ch++ )
    {
      if( version >= 3 )
      {
        const uint64_t n = br.getUV();
        if( !br.ok() || n > buf.size() ) return false;      // every record takes at least one byte
        ctu.cus[ch].reserve( n );
        for( uint64_t i = 0; i < n && br.ok(); i++ ) ctu.cus[ch].push_back( getCuV3( br, ctu.ctuX, ctu.ctuY ) );
      }
      else
      {
        const uint32_t n = br.get<uint32_t>();
        if( !br.ok() || (uint64_t)n * MRCuRecord::SERIALIZED_SIZE > buf.size() ) return false;
        ctu.cus[ch].reserve( n );
        for( uint32_t i = 0; i < n; i++ ) ctu.cus[ch].push_back( getCu( br ) );
      }
    }
    if( !br.ok() ) return false;
    ctu.buildGrid( ctuSize );
  }
  return br.ok() && br.pos() == buf.size();
}
} // anonymous namespace

bool MRCuRecord::operator==( const MRCuRecord& o ) const
{
  // compare through the serialized form: covers every field and ignores padding
  ByteWriter a, b;
  putCu( a, *this );
  putCu( b, o );
  return a.data() == b.data();
}

// ====================================================================================================================
// MRFingerprint
// ====================================================================================================================

MRFingerprint MRFingerprint::fromCfg( const VVEncCfg& cfg )
{
  MRFingerprint f;
  f.width          = cfg.m_SourceWidth;
  f.height         = cfg.m_SourceHeight;
  f.ctuSize        = cfg.m_CTUSize;
  f.chromaFormat   = (int)cfg.m_internChromaFormat;
  f.bitDepth       = cfg.m_internalBitDepth[0];
  f.gopSize        = cfg.m_GOPSize;
  f.intraPeriod    = cfg.m_IntraPeriod;
  f.dualITree      = cfg.m_dualITree ? 1 : 0;
  f.qp             = cfg.m_QP;
  f.targetBitrate  = cfg.m_RCTargetBitrate;
  f.framesToEncode = cfg.m_framesToBeEncoded;
  return f;
}

std::string MRFingerprint::incompatibility( const MRFingerprint& o ) const
{
  std::stringstream ss;
  auto chk = [&]( const char* name, int a, int b ) { if( a != b && ss.tellp() == 0 ) ss << name << " differs (file: " << b << ", encoder: " << a << ")"; };
  chk( "width",         width,        o.width );
  chk( "height",        height,       o.height );
  chk( "CTU size",      ctuSize,      o.ctuSize );
  chk( "chroma format", chromaFormat, o.chromaFormat );
  chk( "bit depth",     bitDepth,     o.bitDepth );
  chk( "GOP size",      gopSize,      o.gopSize );
  chk( "intra period",  intraPeriod,  o.intraPeriod );
  chk( "dual I tree",   dualITree,    o.dualITree );
  return ss.str();
}

std::string MRFingerprint::toString() const
{
  std::stringstream ss;
  ss << width << "x" << height << ", CTU " << ctuSize << ", GOP " << gopSize << ", IP " << intraPeriod
     << ", QP " << qp << ", rate " << targetBitrate << ", frames " << framesToEncode;
  return ss.str();
}

// ====================================================================================================================
// MRCtuData
// ====================================================================================================================

void MRCtuData::buildGrid( int ctuSize )
{
  gridStride = ctuSize >> 2;
  lumaGrid.assign( gridStride * gridStride, NO_CU );
  const auto& lumaCus = cus[CH_L];
  for( size_t i = 0; i < lumaCus.size() && i < NO_CU; i++ )
  {
    const MRCuRecord& r = lumaCus[i];
    const int x0 = std::max( 0, ( (int)r.x - ctuX ) >> 2 ), y0 = std::max( 0, ( (int)r.y - ctuY ) >> 2 );
    const int x1 = std::min( gridStride, ( (int)r.x + r.w - ctuX + 3 ) >> 2 ), y1 = std::min( gridStride, ( (int)r.y + r.h - ctuY + 3 ) >> 2 );
    for( int gy = y0; gy < y1; gy++ )
      for( int gx = x0; gx < x1; gx++ )
        lumaGrid[gy * gridStride + gx] = (uint16_t)i;
  }
}

const MRCuRecord* MRCtuData::lumaCuAt( int x, int y ) const
{
  const int gx = ( x - ctuX ) >> 2, gy = ( y - ctuY ) >> 2;
  if( gx < 0 || gy < 0 || gx >= gridStride || gy >= gridStride ) return nullptr;
  const uint16_t idx = lumaGrid[gy * gridStride + gx];
  return idx == NO_CU ? nullptr : &cus[CH_L][idx];
}

// ====================================================================================================================
// MRAnalysisWriter
// ====================================================================================================================

MRAnalysisWriter::~MRAnalysisWriter()
{
  close();
}

bool MRAnalysisWriter::open( const std::string& filename, const MRFingerprint& fp, std::string& err, uint32_t version )
{
  if( version < MR_FORMAT_VERSION_MIN || version > MR_FORMAT_VERSION )
  {
    err = "unsupported multi-rate analysis format version " + std::to_string( version );
    return false;
  }
  m_version = version;
  // truncate: a re-run must never mix old and new data
  m_file.open( filename, std::ios::binary | std::ios::out | std::ios::trunc );
  if( !m_file.is_open() )
  {
    err = "cannot open multi-rate analysis file for writing: " + filename;
    return false;
  }
  ByteWriter fpBytes;
  putFingerprint( fpBytes, fp );

  ByteWriter bw;
  bw.putBytes( FILE_MAGIC, 4 );
  bw.put( m_version );
  bw.put( static_cast<uint32_t>( 4 + 4 + 4 + 4 + fpBytes.size() ) );   // total header size
  bw.put( static_cast<uint32_t>( m_version >= 3 ? 0 : MRCuRecord::SERIALIZED_SIZE ) );   // 0: variable-length records
  bw.putBytes( fpBytes.data().data(), fpBytes.size() );
  m_file.write( bw.data().data(), bw.size() );
  m_index.clear();
  return m_file.good();
}

void MRAnalysisWriter::writePicture( const MRPictureData& pic )
{
  ByteWriter bw;
  serializePicture( bw, pic, m_version );

  std::lock_guard<std::mutex> lock( m_mutex );
  if( !m_file.is_open() ) return;
  m_index.emplace_back( pic.poc, static_cast<uint64_t>( m_file.tellp() ) );
  m_file.write( bw.data().data(), bw.size() );
}

void MRAnalysisWriter::close()
{
  std::lock_guard<std::mutex> lock( m_mutex );
  if( !m_file.is_open() ) return;

  const uint64_t indexPos = static_cast<uint64_t>( m_file.tellp() );
  ByteWriter bw;
  bw.putBytes( INDEX_MAGIC, 4 );
  bw.put( static_cast<uint32_t>( m_index.size() ) );
  for( const auto& e : m_index ) { bw.put( e.first ); bw.put( e.second ); }
  bw.put( indexPos );
  bw.putBytes( FOOTER_MAGIC, 8 );
  m_file.write( bw.data().data(), bw.size() );
  m_file.close();
}

// ====================================================================================================================
// MRAnalysisReader
// ====================================================================================================================

bool MRAnalysisReader::open( const std::string& filename, const MRFingerprint& expected, std::string& err, std::string& info )
{
  m_file.open( filename, std::ios::binary | std::ios::in );
  if( !m_file.is_open() )
  {
    err = "cannot open multi-rate analysis file: " + filename;
    return false;
  }
  m_file.seekg( 0, std::ios::end );
  const uint64_t fileSize = static_cast<uint64_t>( m_file.tellg() );
  m_file.seekg( 0, std::ios::beg );

  char fixed[16];
  if( fileSize < 16 || !m_file.read( fixed, 16 ) || memcmp( fixed, FILE_MAGIC, 4 ) != 0 )
  {
    err = filename + " is not a multi-rate analysis file (missing VVMR header; files from the old format are not supported)";
    return false;
  }
  ByteReader hr( fixed + 4, 12 );
  const uint32_t version    = hr.get<uint32_t>();
  const uint32_t headerSize = hr.get<uint32_t>();
  const uint32_t recSize    = hr.get<uint32_t>();
  const bool recSizeOk = version >= 3 ? recSize == 0 : recSize == MRCuRecord::SERIALIZED_SIZE;
  if( version < MR_FORMAT_VERSION_MIN || version > MR_FORMAT_VERSION || !recSizeOk || headerSize < 16 || headerSize > fileSize )
  {
    err = filename + ": unsupported analysis file version " + std::to_string( version );
    return false;
  }
  std::vector<char> fpBuf( headerSize - 16 );
  m_file.read( fpBuf.data(), fpBuf.size() );
  ByteReader fr( fpBuf.data(), fpBuf.size() );
  m_fp = getFingerprint( fr );
  if( !fr.ok() )
  {
    err = filename + ": truncated header";
    return false;
  }
  const std::string mismatch = expected.incompatibility( m_fp );
  if( !mismatch.empty() )
  {
    err = filename + " was written with an incompatible configuration: " + mismatch;
    return false;
  }

  m_version   = version;
  m_dataStart = headerSize;
  m_dataEnd   = fileSize;
  if( !xReadIndexFromFooter() )
  {
    info = "no index found (file not closed properly?), rebuilding it by scanning";
    if( !xRebuildIndexByScan() )
    {
      err = filename + ": corrupt analysis data";
      return false;
    }
  }
  return true;
}

bool MRAnalysisReader::xReadIndexFromFooter()
{
  if( m_dataEnd < m_dataStart + 16 ) return false;
  char tail[16];
  m_file.clear();
  m_file.seekg( m_dataEnd - 16 );
  if( !m_file.read( tail, 16 ) || memcmp( tail + 8, FOOTER_MAGIC, 8 ) != 0 ) return false;
  ByteReader tr( tail, 8 );
  const uint64_t indexPos = tr.get<uint64_t>();
  if( indexPos < m_dataStart || indexPos + 8 > m_dataEnd - 16 ) return false;

  std::vector<char> buf( m_dataEnd - 16 - indexPos );
  m_file.seekg( indexPos );
  if( !m_file.read( buf.data(), buf.size() ) || memcmp( buf.data(), INDEX_MAGIC, 4 ) != 0 ) return false;
  ByteReader br( buf.data() + 4, buf.size() - 4 );
  const uint32_t n = br.get<uint32_t>();
  m_index.clear();
  for( uint32_t i = 0; i < n && br.ok(); i++ )
  {
    const int32_t  poc = br.get<int32_t>();
    const uint64_t off = br.get<uint64_t>();
    m_index[poc] = off;
  }
  m_dataEnd = indexPos;
  return br.ok();
}

bool MRAnalysisReader::xRebuildIndexByScan()
{
  m_index.clear();
  uint64_t pos = m_dataStart;
  m_file.clear();
  while( pos + 12 <= m_dataEnd )
  {
    char hdr[16];
    m_file.seekg( pos );
    if( !m_file.read( hdr, 16 ) ) break;                 // 4 magic + 8 size + 4 poc
    if( memcmp( hdr, PIC_MAGIC, 4 ) != 0 ) break;
    ByteReader br( hdr + 4, 12 );
    const uint64_t size = br.get<uint64_t>();
    const int32_t  poc  = br.get<int32_t>();
    if( pos + 12 + size > m_dataEnd ) break;             // truncated last picture: ignore it
    m_index[poc] = pos;
    pos += 12 + size;
  }
  m_file.clear();
  return !m_index.empty();
}

std::shared_ptr<const MRPictureData> MRAnalysisReader::loadPicture( int poc, int ctuSize )
{
  std::vector<char> body;
  {
    std::lock_guard<std::mutex> lock( m_mutex );
    auto it = m_index.find( poc );
    if( it == m_index.end() ) return nullptr;

    char hdr[12];
    m_file.clear();
    m_file.seekg( it->second );
    if( !m_file.read( hdr, 12 ) || memcmp( hdr, PIC_MAGIC, 4 ) != 0 ) return nullptr;
    ByteReader br( hdr + 4, 8 );
    const uint64_t size = br.get<uint64_t>();
    if( it->second + 12 + size > m_dataEnd ) return nullptr;
    body.resize( size );
    if( !m_file.read( body.data(), size ) ) return nullptr;
  }

  auto pic = std::make_shared<MRPictureData>();
  if( !deserializePictureBody( body, ctuSize, m_version, *pic ) || pic->poc != poc ) return nullptr;
  return pic;
}

// ====================================================================================================================
// MRCompareLog
// ====================================================================================================================

namespace
{
void appendCuFields( std::string& s, const MRCuRecord* r, bool withGeometry )
{
  char buf[256];
  if( !r )
  {
    static const std::string emptyRef = std::string( ",0" ) + std::string( 22, ',' );   // found=0 and 22 empty CU columns
    s += emptyRef;
    return;
  }
  int n = 0;
  if( withGeometry ) n += snprintf( buf + n, sizeof( buf ) - n, ",1,%d,%d,%d,%d", r->x, r->y, r->w, r->h );
  else               n += snprintf( buf + n, sizeof( buf ) - n, ",%d,%d,%d,%d", r->x, r->y, r->w, r->h );
  n += snprintf( buf + n, sizeof( buf ) - n, ",%d,%d,%d,%llu,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d",
                 r->depth, r->qtDepth, r->mtDepth, (unsigned long long)r->splitSeries, r->predMode, r->skip, r->mergeFlag,
                 r->intraDir[0], r->interDir, r->refIdx[0], r->mv[0][0][0], r->mv[0][0][1], r->refIdx[1], r->mv[1][0][0], r->mv[1][0][1],
                 r->affine, r->mtsFlag );
  n += snprintf( buf + n, sizeof( buf ) - n, ",%d", r->lfnstIdx );
  s.append( buf, n );
}

const char* CU_COLS = "x,y,w,h,depth,qt,mt,split,pred,skip,merge,intra,interdir,ref0,mvx0,mvy0,ref1,mvx1,mvy1,affine,mts,lfnst";
} // anonymous namespace

std::string MRCompareLog::header()
{
  std::string h = "qp,qp_hq,qp_lq,poc,tlayer,slice,";
  std::string cols = CU_COLS;
  h += cols;
  for( const char* pre : { "hq_", "lq_" } )
  {
    h += std::string( "," ) + pre + "found";
    std::stringstream ss( cols );
    std::string c;
    while( std::getline( ss, c, ',' ) ) h += std::string( "," ) + pre + c;
  }
  return h;
}

bool MRCompareLog::open( const std::string& filename, int qp, int qpHQ, int qpLQ, std::string& err )
{
  m_file.open( filename, std::ios::out | std::ios::trunc );
  if( !m_file.is_open() )
  {
    err = "cannot open multi-rate log file: " + filename;
    return false;
  }
  m_qp = qp; m_qpHQ = qpHQ; m_qpLQ = qpLQ;
  m_file << header() << "\n";
  return true;
}

void MRCompareLog::writePicture( const MRPictureData& cur, const MRPictureData* hq, const MRPictureData* lq )
{
  std::string out;
  out.reserve( 256 * 1024 );
  char pre[96];
  const int preLen = snprintf( pre, sizeof( pre ), "%d,%d,%d,%d,%d,%d", m_qp, m_qpHQ, m_qpLQ, cur.poc, cur.tLayer, cur.sliceType );
  for( size_t i = 0; i < cur.ctus.size(); i++ )
  {
    const MRCtuData* hqCtu = hq && i < hq->ctus.size() ? &hq->ctus[i] : nullptr;
    const MRCtuData* lqCtu = lq && i < lq->ctus.size() ? &lq->ctus[i] : nullptr;
    for( const MRCuRecord& cu : cur.ctus[i].cus[CH_L] )
    {
      out.append( pre, preLen );
      appendCuFields( out, &cu, false );
      appendCuFields( out, hqCtu ? hqCtu->lumaCuAt( cu.x, cu.y ) : nullptr, true );
      appendCuFields( out, lqCtu ? lqCtu->lumaCuAt( cu.x, cu.y ) : nullptr, true );
      out += '\n';
    }
  }
  std::lock_guard<std::mutex> lock( m_mutex );
  if( m_file.is_open() ) m_file << out;
}

void MRCompareLog::close()
{
  std::lock_guard<std::mutex> lock( m_mutex );
  if( m_file.is_open() ) m_file.close();
}

// ====================================================================================================================
// Collect
// ====================================================================================================================

static MRCuRecord mrMakeRecord( const CodingUnit& cu, const Area& lumaArea )
{
  MRCuRecord r;
  r.x = (uint16_t)lumaArea.x; r.y = (uint16_t)lumaArea.y; r.w = (uint16_t)lumaArea.width; r.h = (uint16_t)lumaArea.height;
  r.chType = (uint8_t)cu.chType; r.treeType = (uint8_t)cu.treeType; r.modeType = (uint8_t)cu.modeType;
  r.depth = cu.depth; r.qtDepth = cu.qtDepth; r.btDepth = cu.btDepth; r.mtDepth = cu.mtDepth;
  r.qp = cu.qp;
  r.splitSeries = cu.splitSeries;

  r.predMode      = (uint8_t)cu.predMode;
  r.rootCbf       = cu.rootCbf;

  // Only copy the fields that are valid for the CU's prediction mode: the CodingUnit struct keeps
  // stale values in the others, which would cost space and mislead any later reuse.
  const bool isInter = CU::isInter( cu );
  const bool isIbc   = CU::isIBC( cu );
  if( isInter || isIbc )
  {
    r.skip          = cu.skip;
    r.mergeFlag     = cu.mergeFlag;
    r.mergeIdx      = cu.mergeIdx;
    r.mergeType     = (uint8_t)cu.mergeType;
    r.interDir      = cu.interDir;
    r.imv           = cu.imv;
  }
  if( isInter )
  {
    r.mmvdSkip      = cu.mmvdSkip;
    r.mmvdMergeFlag = cu.mmvdMergeFlag;
    r.mmvdMergeIdx  = cu.mmvdMergeFlag || cu.mmvdSkip ? cu.mmvdMergeIdx.val : 0;
    r.ciip          = cu.ciip;
    r.geo           = cu.geo;
    if( cu.geo )
    {
      r.geoSplitDir    = cu.geoSplitDir;
      r.geoMergeIdx[0] = cu.geoMergeIdx[0];
      r.geoMergeIdx[1] = cu.geoMergeIdx[1];
    }
    r.affine        = cu.affine;
    r.affineType    = cu.affine ? cu.affineType : 0;
    r.bcwIdx        = cu.BcwIdx;
    r.smvdMode      = cu.smvdMode;
    const int numCp = cu.affine ? ( cu.affineType ? 3 : 2 ) : 1;   // affineType 1: 6-parameter model
    for( int l = 0; l < 2; l++ )
    {
      if( !( cu.interDir & ( 1 << l ) ) ) continue;                   // list not used
      r.refIdx[l] = cu.refIdx[l];
      for( int c = 0; c < numCp; c++ ) { r.mv[l][c][0] = cu.mv[l][c].hor; r.mv[l][c][1] = cu.mv[l][c].ver; }
    }
  }
  else if( isIbc )
  {
    r.mv[0][0][0] = cu.mv[0][0].hor;
    r.mv[0][0][1] = cu.mv[0][0].ver;
  }
  else // intra
  {
    r.intraDir[0]    = cu.intraDir[CH_L];
    r.intraDir[1]    = cu.intraDir[CH_C];
    r.mipFlag        = cu.mipFlag;
    r.mipTransposed  = cu.mipFlag ? cu.mipTransposedFlag : 0;
    r.multiRefIdx    = cu.multiRefIdx;
    r.ispMode        = cu.ispMode;
    r.bdpcm[0]       = cu.bdpcmM[CH_L];
    r.bdpcm[1]       = cu.bdpcmM[CH_C];
  }

  r.mtsFlag  = cu.mtsFlag;
  r.lfnstIdx = cu.lfnstIdx;
  r.sbtInfo  = cu.sbtInfo;
  return r;
}

std::shared_ptr<MRPictureData> mrCollectPicture( const Picture& pic )
{
  const CodingStructure& cs  = *pic.cs;
  const PreCalcValues&   pcv = *cs.pcv;
  const bool dualTree        = CS::isDualITree( cs ) && isChromaEnabled( pcv.chrFormat );

  auto out = std::make_shared<MRPictureData>();
  out->poc       = pic.poc;
  out->sliceType = (uint8_t)cs.slice->sliceType;
  out->sliceQp   = (int8_t)cs.slice->sliceQp;
  out->tLayer    = (uint8_t)cs.slice->TLayer;
  out->ctus.resize( pcv.sizeInCtus );

  for( uint32_t ctuRsAddr = 0; ctuRsAddr < pcv.sizeInCtus; ctuRsAddr++ )
  {
    MRCtuData& ctu = out->ctus[ctuRsAddr];
    ctu.ctuX = ( ctuRsAddr % pcv.widthInCtus ) * pcv.maxCUSize;
    ctu.ctuY = ( ctuRsAddr / pcv.widthInCtus ) * pcv.maxCUSize;
    const UnitArea ctuArea = clipArea( UnitArea( cs.area.chromaFormat, Area( ctu.ctuX, ctu.ctuY, pcv.maxCUSize, pcv.maxCUSize ) ), cs.area );

    for( const CodingUnit& cu : cs.traverseCUs( ctuArea, CH_L ) )
    {
      if( cu.Y().valid() ) ctu.cus[CH_L].push_back( mrMakeRecord( cu, cu.Y() ) );
    }
    if( dualTree )
    {
      for( const CodingUnit& cu : cs.traverseCUs( ctuArea, CH_C ) )
      {
        if( cu.Cb().valid() ) ctu.cus[CH_C].push_back( mrMakeRecord( cu, Area( cu.Cb().lumaPos(), cu.Cb().lumaSize() ) ) );
      }
    }
    ctu.buildGrid( pcv.maxCUSize );
  }
  return out;
}

// ====================================================================================================================
// Apply: split-depth bounds (level 1)
// ====================================================================================================================

static int mrSizeDepth( const MRCuRecord& r, int log2CtuSize )
{
  return log2CtuSize - std::max( floorLog2( (int)r.w ), floorLog2( (int)r.h ) );
}

MRDepthDecision mrDecideDepth( const MRCtuData* hq, const MRCtuData* lq, const Area& lumaArea, int chType,
                               int currDepth, int log2CtuSize, bool relaxed )
{
  MRDepthDecision d;

  // Higher-quality reference: it splits at least as finely as we will. If the whole current
  // area lies inside one of its CUs, we do not need to go deeper than that CU.
  if( hq )
  {
    const MRCuRecord* ref = nullptr;
    if( chType == CH_L )
    {
      ref = hq->lumaCuAt( lumaArea.x, lumaArea.y );
      if( ref && !ref->area().contains( lumaArea ) ) ref = nullptr;
    }
    else
    {
      for( const auto& r : hq->cus[chType] ) { if( r.area().contains( lumaArea ) ) { ref = &r; break; } }
    }
    if( ref )
    {
      const int maxRefDepth = mrSizeDepth( *ref, log2CtuSize );
      if( currDepth >= maxRefDepth ) d.forceNotSplit = true;
      if( relaxed && currDepth < std::max( 0, maxRefDepth - 1 ) ) d.forceSplit = true;
    }
  }

  // Lower-quality reference: it splits at most as finely as we will. If one of its CUs lies
  // inside the current area, we have to split at least down to that CU's depth.
  if( lq )
  {
    const MRCuRecord* ref = nullptr;
    for( const auto& r : lq->cus[chType] ) { if( lumaArea.contains( r.area() ) ) { ref = &r; break; } }
    if( ref )
    {
      const int minRefDepth = mrSizeDepth( *ref, log2CtuSize );
      if( relaxed && currDepth >= minRefDepth + 1 ) d.forceNotSplit = true;
      if( currDepth < minRefDepth ) d.forceSplit = true;
    }
  }
  return d;
}

} // namespace vvenc

//! \}
