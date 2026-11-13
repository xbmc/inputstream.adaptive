/*
 *  Copyright (C) 2025 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#ifdef INPUTSTREAM_TEST_BUILD
#include "test/KodiStubs.h"
#else
#include <kodi/AddonBase.h>
#endif

#include <cstdint>
#include <vector>

#include <bento4/Ap4.h>
#include <bento4/Ap4SgpdAtom.h>

namespace UTILS
{
namespace BENTO4
{

// \brief Accessor for accessing AP4_UnknownUuidAtom data
class ATTR_DLL_LOCAL FMP4UnknownUuidAtom : public AP4_UnknownUuidAtom
{
public:
  const AP4_DataBuffer& GetData() { return m_Data; }
};

struct CencSeigKeySet
{
  std::uint8_t perSampleIvSize = 0;
  std::vector<std::uint8_t> kid;
  std::uint8_t constantIvSize = 0; // Only when per_sample_iv_size==0
  std::vector<std::uint8_t> constantIv;
};

struct CencSeigGroupEntry // CencSampleEncryptionInformationGroupEntry
{
  bool multiKeyFlag = false;
  std::uint8_t cryptByteBlock = 0; // Encryption pattern (4 bit)
  std::uint8_t skipByteBlock = 0; // Encryption pattern (4 bit)
  std::uint8_t isProtected = 0; // 0=unprotected, 1=protected, other reserved
  std::vector<CencSeigKeySet> keySets;
};

// \brief Accessor for accessing AP4_SgpdAtom data
class ATTR_DLL_LOCAL FMP4SgpdAtom : public AP4_SgpdAtom
{
public:
  AP4_UI32 GetGroupingType() const { return m_GroupingType; }

  std::vector<CencSeigGroupEntry> GetSeigEntries();
};

// \brief Find all the PSSH boxes of a DRM system in a media segment's MOOF. The boxes
//        normally are direct children of the MOOF, but some packagers place them inside
//        a TRAF, so both are searched. PSSH boxes of other DRM systems are skipped.
//        A fragment can have more of them, e.g. one for each key.
// \param moof The MOOF atom
// \param systemId The 16-byte DRM system ID to look for
// \return The Data field of each PSSH box (no box header), without empty or repeated ones
std::vector<std::vector<std::uint8_t>> FindMoofPsshList(AP4_ContainerAtom* moof,
                                                        const std::uint8_t* systemId);

// \brief Get the KID that the SEIG sample group assigns to the samples of a fragment
//        (key rotation, ISO/IEC 23001-7). The SBGP box maps the samples to the entries
//        of the SGPD box of the fragment. Only one KID per fragment is supported: when the
//        samples use more KIDs, the KID of the first protected entry is returned and
//        isPartial is set. Groups of the init segment (SBGP index up to 0x10000) are
//        not resolved.
// \param traf The TRAF atom
// \param isPartial[OUT] Set when the fragment uses also other KIDs than the returned one
// \return The 16-byte KID, or empty when the fragment has no KID of its own
//         (the default KID of the track applies)
std::vector<std::uint8_t> GetTrafSeigKid(AP4_ContainerAtom* traf, bool& isPartial);

// \brief Find the TRAF of a track in a MOOF, a MOOF can contain the TRAFs of several tracks
// \param moof The MOOF atom
// \param trackId The track ID
// \return The TRAF of the track, otherwise the first TRAF, nullptr if there is none
AP4_ContainerAtom* FindTrackTraf(AP4_ContainerAtom* moof, AP4_UI32 trackId);

// \brief The DRM data that a media segment carries for the fragment of a track
struct FragmentDrmInfo
{
  // KID from the SEIG sample group, empty when the default KID of the track applies
  std::vector<std::uint8_t> kid;
  // The samples use also other KIDs than the one above, this is not supported
  bool hasOtherKids{false};
  // Data field of the PSSH boxes of the DRM system asked for, see FindMoofPsshList
  std::vector<std::vector<std::uint8_t>> psshList;
};

// \brief Read the DRM data of a fragment from its MOOF
// \param moof The MOOF atom
// \param trackId The track ID
// \param systemId The 16-byte ID of the DRM system whose PSSH boxes are returned
FragmentDrmInfo ParseFragmentDrmInfo(AP4_ContainerAtom* moof,
                                     AP4_UI32 trackId,
                                     const std::uint8_t* systemId);

} // namespace BENTO4
} // namespace UTILS
