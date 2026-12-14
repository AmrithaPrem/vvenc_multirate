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
/** \file     MultiRateAnalysis.h
    \brief    Multi-rate encoding: save/load of encoder analysis data (file format v2)

    One encoder run writes the final coding decisions of every CU into an analysis
    file. Later runs of the same sequence (same resolution / CTU size / GOP structure,
    different QP or rate) read it back and use it to restrict their own search.

    File layout (header/index integers little-endian, fixed width; CU data see below):

      FileHeader    magic "VVMR", version, header size, fingerprint of the encoder config
      Picture block (repeated, in the order pictures finish encoding):
                    magic "PICT", poc, slice type, slice QP, temporal layer, number of CTUs,
                    then per CTU: number of CU records followed by the records
                    v2: fixed 107-byte records; v3: variable-length records (varints, CTU-relative
                    geometry, field groups only written when they differ from their defaults)
      Index         magic "INDX", number of pictures, then (poc, byte offset) pairs
      Footer        byte offset of the index, magic "VVMREND\0"

    The index makes loading O(1) per picture. If the footer is missing (e.g. the
    writer was interrupted) the reader rebuilds the index by scanning the picture blocks.
*/

#pragma once

#include "CommonLib/CommonDef.h"
#include "CommonLib/Common.h"

#include <cstdint>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

//! \ingroup EncoderLib
//! \{

namespace vvenc {

struct Picture;
struct VVEncCfg;

static constexpr uint32_t MR_FORMAT_VERSION     = 3;   // written by default: compact, variable-length CU records
static constexpr uint32_t MR_FORMAT_VERSION_MIN = 2;   // oldest version that can still be read

// load mode bits (vvenc_multirate_cfg::m_loadMode)
enum MRLoadModeBits
{
  MR_LOAD_HQ      = 1,   // use a higher-quality reference: upper bound on split depth
  MR_LOAD_LQ      = 2,   // use a lower-quality reference:  lower bound on split depth
  MR_LOAD_RELAXED = 4,   // turn each single bound into a +/-1 depth window
  MR_LOAD_LOG_ONLY = 8,  // load the references (for the comparison log) but do not constrain the search
};

// ====================================================================================================================
// Data
// ====================================================================================================================

// Everything the encoder decided for one CU. Saved in full; how much of it is used is decided on load.
struct MRCuRecord
{
  // geometry (luma sample units; for chroma-tree CUs the collocated luma area)
  uint16_t x = 0, y = 0, w = 0, h = 0;
  uint8_t  chType = 0, treeType = 0, modeType = 0;
  uint8_t  depth = 0, qtDepth = 0, btDepth = 0, mtDepth = 0;
  int8_t   qp = 0;
  uint64_t splitSeries = 0;

  // prediction
  uint8_t  predMode = 0;
  uint8_t  skip = 0, mmvdSkip = 0, mergeFlag = 0, mmvdMergeFlag = 0, ciip = 0, geo = 0, affine = 0;
  uint8_t  mergeIdx = 0, mergeType = 0, mmvdMergeIdx = 0, geoSplitDir = 0;
  int8_t   geoMergeIdx[2] = { 0, 0 };
  uint8_t  affineType = 0, imv = 0, bcwIdx = 0, smvdMode = 0, interDir = 0;
  int16_t  refIdx[2] = { -1, -1 };
  int32_t  mv[2][3][2] = {};                         // [list][control point][hor,ver], internal MV precision

  // intra
  uint8_t  intraDir[2] = { 0, 0 };                   // [luma, chroma]
  uint8_t  mipFlag = 0, mipTransposed = 0, multiRefIdx = 0, ispMode = 0;
  uint8_t  bdpcm[2] = { 0, 0 };

  // transform / residual
  uint8_t  mtsFlag = 0, lfnstIdx = 0, sbtInfo = 0, rootCbf = 0;

  Area area() const { return Area( x, y, w, h ); }
  bool operator==( const MRCuRecord& o ) const;

  static constexpr size_t SERIALIZED_SIZE = 4 * 2 + 3 + 4 + 1 + 8
                                          + 1 + 7 + 4 + 2 + 5 + 2 * 2 + 2 * 3 * 2 * 4
                                          + 2 + 4 + 2
                                          + 4;
};

// The parts of the encoder configuration that must match between the saving and the loading run.
struct MRFingerprint
{
  // must match
  int32_t width = 0, height = 0;
  int32_t ctuSize = 0;
  int32_t chromaFormat = 0;
  int32_t bitDepth = 0;
  int32_t gopSize = 0;
  int32_t intraPeriod = 0;
  int32_t dualITree = 0;
  // informational (expected to differ between rungs)
  int32_t qp = 0;
  int32_t targetBitrate = 0;
  int32_t framesToEncode = 0;

  static MRFingerprint fromCfg( const VVEncCfg& cfg );

  // returns an empty string if compatible, otherwise a description of the first mismatch
  std::string incompatibility( const MRFingerprint& other ) const;
  std::string toString() const;
};

struct MRCtuData
{
  std::vector<MRCuRecord> cus[MAX_NUM_CH];          // in coding order, per channel type
  std::vector<uint16_t>   lumaGrid;                 // CU index covering each 4x4 luma block of the CTU (0xFFFF = none)
  int                     ctuX = 0, ctuY = 0;       // top-left luma position of the CTU
  int                     gridStride = 0;           // CTU size / 4

  void buildGrid( int ctuSize );
  const MRCuRecord* lumaCuAt( int x, int y ) const; // O(1) lookup of the luma CU covering a luma sample
};

struct MRPictureData
{
  int32_t  poc        = -1;
  uint8_t  sliceType  = 0;
  int8_t   sliceQp    = 0;
  uint8_t  tLayer     = 0;
  std::vector<MRCtuData> ctus;                      // raster-scan CTU order
};

// ====================================================================================================================
// File I/O
// ====================================================================================================================

class MRAnalysisWriter
{
public:
  ~MRAnalysisWriter();
  bool open( const std::string& filename, const MRFingerprint& fp, std::string& err, uint32_t version = MR_FORMAT_VERSION );
  // thread-safe; pictures may arrive in any order
  void writePicture( const MRPictureData& pic );
  void close();                                     // writes index + footer
  bool isOpen() const { return m_file.is_open(); }

private:
  std::ofstream                 m_file;
  std::mutex                    m_mutex;
  std::vector<std::pair<int32_t, uint64_t>> m_index;
  uint32_t                      m_version = MR_FORMAT_VERSION;
};

class MRAnalysisReader
{
public:
  bool open( const std::string& filename, const MRFingerprint& expected, std::string& err, std::string& info );
  // thread-safe; returns nullptr if the POC is not in the file
  std::shared_ptr<const MRPictureData> loadPicture( int poc, int ctuSize );
  const MRFingerprint& fingerprint() const { return m_fp; }
  size_t numPictures() const { return m_index.size(); }
  uint32_t version() const { return m_version; }

private:
  bool xReadIndexFromFooter();
  bool xRebuildIndexByScan();

  std::ifstream                 m_file;
  std::mutex                    m_mutex;
  std::map<int32_t, uint64_t>   m_index;
  uint64_t                      m_dataStart = 0;
  uint64_t                      m_dataEnd   = 0;
  MRFingerprint                 m_fp;
  uint32_t                      m_version = 0;
};

// CSV log for the agreement study: one line per final luma CU of the current encode, together with the
// co-located CU (the one covering the CU's top-left sample) of the HQ and LQ references.
class MRCompareLog
{
public:
  ~MRCompareLog() { close(); }
  bool open( const std::string& filename, int qp, int qpHQ, int qpLQ, std::string& err );
  void writePicture( const MRPictureData& cur, const MRPictureData* hq, const MRPictureData* lq );   // thread-safe
  void close();
  static std::string header();

private:
  std::ofstream m_file;
  std::mutex    m_mutex;
  int           m_qp = 0, m_qpHQ = -1, m_qpLQ = -1;
};

// ====================================================================================================================
// Collect / apply
// ====================================================================================================================

// Collects the final CU decisions of a reconstructed picture.
std::shared_ptr<MRPictureData> mrCollectPicture( const Picture& pic );

// Split-depth bounds for the current CU, derived from the references (format-v1 behaviour, level 1).
struct MRDepthDecision
{
  bool forceNotSplit = false;   // reference says: do not split further (only honoured once a valid non-split mode exists)
  bool forceSplit    = false;   // reference says: must split further (non-split modes are skipped)
};

MRDepthDecision mrDecideDepth( const MRCtuData* hq, const MRCtuData* lq, const Area& lumaArea, int chType,
                               int currDepth, int log2CtuSize, bool relaxed );

} // namespace vvenc

//! \}
