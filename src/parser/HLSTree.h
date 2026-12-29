/*
 *  Copyright (C) 2023 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "Iaes_decrypter.h"
#include "common/AdaptiveTree.h"
#include "common/AdaptiveUtils.h"
#include "utils/CurlUtils.h"

#include <unordered_map>

namespace adaptive
{

class ATTR_DLL_LOCAL CHLSTree : public AdaptiveTree
{
public:
  enum class ParseStatus
  {
    SUCCESS,
    ERROR,
    INVALID, // Invalid manifest e.g. without segments
  };

  CHLSTree();
  virtual ~CHLSTree() {}

  virtual TreeType GetTreeType() const override { return TreeType::HLS; }

  CHLSTree(const CHLSTree& left);

  virtual CHLSTree* Clone() const override { return new CHLSTree{*this}; }

  virtual void Configure(CHOOSER::IRepresentationChooser* reprChooser,
                         const std::string& manifestUpdateParam) override;

  virtual bool Open(const std::string& url,
                    const std::map<std::string, std::string>& headers,
                    const std::string& data) override;

  virtual bool PrepareRepresentation(PLAYLIST::CPeriod* period,
                                     PLAYLIST::CAdaptationSet* adp,
                                     PLAYLIST::CRepresentation* rep) override;

  virtual void OnDataArrived(uint64_t segNum,
                             std::optional<CAesKeyInfo>& aesKey,
                             uint8_t iv[16],
                             const uint8_t* srcData,
                             size_t srcDataSize,
                             std::vector<uint8_t>& segBuffer,
                             size_t segBufferSize,
                             bool isLastChunk) override;

  virtual void OnStreamChange(PLAYLIST::CPeriod* period,
                              PLAYLIST::CAdaptationSet* adp,
                              PLAYLIST::CRepresentation* previousRep,
                              PLAYLIST::CRepresentation* currentRep) override;

  virtual void OnAlignSegment(PLAYLIST::CPeriod* period,
                              PLAYLIST::CAdaptationSet* adp,
                              PLAYLIST::CRepresentation* previousRep,
                              PLAYLIST::CRepresentation* newRep,
                              const PLAYLIST::CSegment*& currSeg) override;

  virtual void OnRequestSegments(PLAYLIST::CPeriod* period,
                                 PLAYLIST::CAdaptationSet* adp,
                                 PLAYLIST::CRepresentation* rep,
                                 PLAYLIST::CRepresentation* previousRep) override;

  virtual void OnPeriodChange() override;

protected:
  // \brief Rendition features
  enum REND_FEATURE
  {
    REND_FEATURE_NONE,
    REND_FEATURE_EC3_JOC = 1 << 0
  };

  // \brief Usually refer to an EXT-X-MEDIA tag
  struct Variant;

  struct Rendition
  {
    std::string m_type;
    std::string m_groupId;
    const Variant* m_variant{nullptr}; // The first variant found related to GROUP-ID, if any
    std::string m_language;
    std::string m_name;
    bool m_isDefault{false};
    bool m_isForced{false};
    uint32_t m_channels{0};
    std::string m_characteristics;
    std::string m_uri;
    int m_features{REND_FEATURE_NONE};
  };

  // \brief Usually refer to an EXT-X-STREAM-INF tag
  struct Variant
  {
    uint32_t m_bandwidth{0};
    std::string m_codecs;
    std::string m_resolution;
    float m_frameRate{0};
    std::string m_groupIdAudio;
    std::string m_groupIdSubtitles;
    std::string m_videoRange;
    std::string m_uri;
  };

  struct MultivariantPlaylist
  {
    std::vector<Rendition> m_audioRenditions;
    std::vector<Rendition> m_subtitleRenditions;
    std::vector<Variant> m_variants;
  };

  /*!
   * \brief Download the key from media initialization section, overridable method for test project
   */
  virtual bool DownloadKey(const std::string& url,
                           const std::map<std::string, std::string>& reqHeaders,
                           const std::vector<std::string>& respHeaders,
                           UTILS::CURL::HTTPResponse& resp);

  /*!
   * \brief Download manifest child, overridable method for test project
   */
  virtual bool DownloadManifestChild(const std::string& url,
                                     const std::map<std::string, std::string>& reqHeaders,
                                     const std::vector<std::string>& respHeaders,
                                     UTILS::CURL::HTTPResponse& resp);

  bool DownloadChildManifest(PLAYLIST::CAdaptationSet* adp,
                             PLAYLIST::CRepresentation* rep,
                             UTILS::CURL::HTTPResponse& resp);

  /*
   * \brief Check for inconsistent EXT-X-MEDIA-SEQUENCE value on manifest update,
   *        then correct the media sequence number.
   *        The corrected value is determined by finding the corresponding segment (PTS) in the updated playlist
   *        in order to work EXT-X-PROGRAM-DATE-TIME tag is needed.
   */
  void FixMediaSequence(std::stringstream& streamData,
                        uint64_t& mediaSeqNumber,
                        size_t adpSetPos,
                        size_t reprPos);

  /*
   * \brief Check for inconsistent EXT-X-DISCONTINUITY-SEQUENCE value on manifest update,
   *        then correct the discontinuity sequence number.
   *        The corrected value is determined by checking whether a segment falls within an existing period
   *        if found use that sequence number to fix EXT-X-DISCONTINUITY-SEQUENCE
   *        in order to work EXT-X-PROGRAM-DATE-TIME tag is needed.
   */
  void FixDiscSequence(std::stringstream& streamData, uint32_t& discSeqNumber);

  /*!
   * \brief Find the discontinuity sequence number of a live playlist update without
   *        EXT-X-DISCONTINUITY-SEQUENCE tag (e.g. Twitch). Without the tag, discontinuities
   *        are counted from the first segment in the playlist, so the count changes when
   *        a discontinuity leaves the playlist window.
   *        The value is the sequence of the period that already contains the first segment
   *        of the update: same media sequence number and, when EXT-X-PROGRAM-DATE-TIME is
   *        available, same start time. If all segments are newer than the known ones
   *        (updates missed), the sequence of the period with the newest known segment.
   * \param streamData The manifest data, positioned after the current line
   * \param currentLine The current line, the first one of the media segments
   * \param firstSegNumber The media sequence number of the first segment in the update
   * \param adpSetPos The adaptation set position
   * \param reprPos The representation position
   * \return The discontinuity sequence number, or nullopt if it cannot be determined
   */
  std::optional<uint32_t> FindDiscSequence(std::stringstream& streamData,
                                           const std::string& currentLine,
                                           uint64_t firstSegNumber,
                                           size_t adpSetPos,
                                           size_t reprPos);

  /*!
   * \brief Set the discontinuity sequence number of the update: delete the periods
   *        of older discontinuities, the period in use or being switched to is cleared
   *        instead (its segments are deleted to force switching to the next period).
   * \param discontSeq The discontinuity sequence number
   * \param adpSetPos The adaptation set position
   * \param reprPos The representation position
   * \return The period of the discontinuity sequence number, nullptr if not found
   */
  PLAYLIST::CPeriod* ApplyDiscontSequence(uint32_t discontSeq, size_t adpSetPos, size_t reprPos);

  bool ProcessChildManifest(PLAYLIST::CPeriod* period,
                            PLAYLIST::CAdaptationSet* adp,
                            PLAYLIST::CRepresentation* rep,
                            uint64_t currentSegNumber = PLAYLIST::SEGMENT_NO_NUMBER,
                            bool isInitialChild = false,
                            std::optional<size_t> inferenceReprPos = std::nullopt);

  ParseStatus ParseChildManifest(const std::string& data,
                                 std::string_view sourceUrl,
                                 PLAYLIST::CPeriod* period,
                                 PLAYLIST::CAdaptationSet* adp,
                                 PLAYLIST::CRepresentation* rep,
                                 bool isInitialChild,
                                 std::optional<size_t> inferenceReprPos);

  void PrepareSegments(PLAYLIST::CPeriod* period,
                       PLAYLIST::CAdaptationSet* adp,
                       PLAYLIST::CRepresentation* rep,
                       uint64_t segNumber);

  virtual void OnUpdateSegments() override;

  virtual bool ParseManifest(const std::string& stream);

  void ProcessEncryption(std::string baseUrl,
                         std::map<std::string, std::string>& attribs,
                         std::optional<CAesKeyInfo>& aesKey,
                         std::unordered_map<std::string_view, DRM::DRMInfo>& drmInfos);

  /*!
   * \brief Parse a rendition and set the data to the AdaptationSet and Representation.
   * \param r The rendition
   * \param adpSet The adaptation set where set the data
   * \param repr The representation where set the data
   * \return True if success, otherwise false
   */
  bool ParseRenditon(const Rendition& r,
                     std::unique_ptr<PLAYLIST::CAdaptationSet>& adpSet,
                     std::unique_ptr<PLAYLIST::CRepresentation>& repr);

  /*!
   * \brief Parse a multivariant playlist
   * \param data The manifest data
   * \return True if success, otherwise false
   */
  bool ParseMultivariantPlaylist(const std::string& data);

  using AdaptiveTree::SaveManifest; // Make visible original and derived method
  virtual void SaveManifest(PLAYLIST::CAdaptationSet* adpSet,
                            const std::string& data,
                            std::string_view info);

  std::unique_ptr<IAESDecrypter> m_decrypter;

  // Temporary cache to store the downloaded AES KEY's
  std::unordered_map<std::string, std::vector<uint8_t>> m_aesUrlKeyCache;

private:
  /*!
   * \brief Find the first variant with the specified audio group id.
   * \param groupId The group id
   * \param variants The variants where search for
   * \return The variant if found, otherwise nullptr
   */
  const Variant* FindVariantByAudioGroupId(std::string groupId,
                                           std::vector<Variant>& variants) const;

  /*!
   * \brief Find the first variant with the specified audio group id.
   * \param groupId The group id
   * \param variants The variants where search for
   * \return The variant if found, otherwise nullptr
   */
  const adaptive::CHLSTree::Variant* FindVariantBySubtitleGroupId(
      std::string groupId, std::vector<Variant>& variants) const;

  /*!
   * \brief Find the first rendition with the specified group id.
   * \param groupId The group id
   * \param renditions The renditions where search for
   * \return The rendition if found, otherwise nullptr
   */
  const Rendition* FindRenditionByGroupId(std::string groupId,
                                          std::vector<Rendition>& renditions) const;

  /*!
   * \brief Create and add a new adaptation set with an audio representaton,
   *        intended as included in the video, to the specified period.
   * \param period The period
   * \param codec The codec string of the audio stream
   */
  void AddIncludedAudioStream(std::unique_ptr<PLAYLIST::CPeriod>& period, std::string codec);

  /*!
   * \brief Find the period related to the specified discontinuity sequence number.
   * \param discNumber The sequence number
   * \return The period if found, otherwise nullptr
   */
  PLAYLIST::CPeriod* FindDiscontinuityPeriod(const uint32_t seqNumber);

  uint8_t m_segmentIntervalSec = 4;
  std::optional<uint32_t> m_discontSeq;

  // Period index incremented to every new period added
  uint16_t m_periodIndex{1};
};

} // namespace
