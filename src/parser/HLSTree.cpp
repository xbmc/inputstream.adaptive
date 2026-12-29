/*
 *  Copyright (C) 2023 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "HLSTree.h"

#include "CompKodiProps.h"
#include "SrvBroker.h"
#include "aes_decrypter.h"
#include "decrypters/HelperPr.h"
#include "decrypters/Helpers.h"
#include "utils/Base64Utils.h"
#include "utils/StringUtils.h"
#include "utils/UrlUtils.h"
#include "utils/Utils.h"
#include "utils/XMLUtils.h"
#include "utils/log.h"

#include <algorithm>
#include <optional>
#include <sstream>
#include <unordered_set>

using namespace PLAYLIST;
using namespace UTILS;

namespace
{
// Timescale for ms
constexpr uint64_t TIMESCALE = 1000;

// Lower bound for the update interval backoff, in ms, to keep the halving from
// reaching zero and stopping the update thread
constexpr uint64_t MIN_UPDATE_INTERVAL_MS = 500;

// \brief Parse a tag (e.g. #EXT-X-VERSION:1) to extract name and value
void ParseTagNameValue(const std::string& line, std::string& tagName, std::string& tagValue)
{
  tagName.clear();
  tagValue.clear();

  if (line[0] != '#')
    return;

  size_t charPos = line.find(':');
  tagName = line.substr(0, charPos);
  if (charPos != std::string::npos)
    tagValue = line.substr(charPos + 1);
}

// \brief Parse a tag value of attributes, double accent characters will be removed
//        e.g. TYPE=AUDIO,GROUP-ID="audio" the output will be TYPE -> AUDIO and GROUP-ID -> audio
std::map<std::string, std::string> ParseTagAttributes(const std::string& tagValue)
{
  std::map<std::string, std::string> tagAttribs;
  size_t offset{0};
  size_t value;
  size_t end;

  while (offset < tagValue.size() && (value = tagValue.find('=', offset)) != std::string::npos)
  {
    while (offset < tagValue.size() && tagValue[offset] == ' ')
    {
      ++offset;
    }
    end = value;
    uint8_t inValue(0);
    while (++end < tagValue.size() && ((inValue & 1) || tagValue[end] != ','))
    {
      if (tagValue[end] == '\"')
        ++inValue;
    }

    std::string attribName = STRING::TrimRight(tagValue.substr(offset, value - offset));

    std::string attribValue =
        STRING::Trim(tagValue.substr(value + (inValue ? 2 : 1), end - value - (inValue ? 3 : 1)));

    tagAttribs[attribName] = attribValue;
    offset = end + 1;
  }
  return tagAttribs;
}

void ParseResolution(int& width, int& height, std::string_view val)
{
  size_t pos = val.find('x');
  if (pos != std::string::npos)
  {
    width = STRING::ToInt32(val.substr(0, pos));
    height = STRING::ToInt32(val.substr(pos + 1));
  }
}

// \brief Detect container type from file extension
ContainerType DetectContainerTypeFromExt(std::string_view extension)
{
  if (STRING::CompareNoCase(extension, "ts"))
    return ContainerType::TS;
  else if (STRING::CompareNoCase(extension, "aac"))
    return ContainerType::ADTS;
  else if (STRING::CompareNoCase(extension, "mp4") || STRING::CompareNoCase(extension, "m4s") ||
           STRING::CompareNoCase(extension, "m4f"))
    return ContainerType::MP4;
  else if (STRING::CompareNoCase(extension, "vtt") || STRING::CompareNoCase(extension, "webvtt"))
    return ContainerType::TEXT;
  else
    return ContainerType::INVALID;
}

// \brief Get the first audio codec string from CODECS attribute list
std::string GetAudioCodec(std::string_view codecs)
{
  // Some manifests can provide CODECS attribute with more audio codecs
  // it seems that usually the first in order of apparence is the one referring to the specified
  // AUDIO group attribute, so we return the first one found
  // e.g. CODECS="dvh1.05.01,ec-3,mp4a.40.2", ..., AUDIO="eac-3"
  const std::vector<std::string> list = STRING::SplitToVec(codecs, ',');
  for (const std::string& codecStr : list)
  {
    if (CODEC::IsAudio(codecStr))
      return codecStr;
  }
  return "";
}

// \brief Get the video codec string from CODECS attribute list
std::string GetVideoCodec(std::string_view codecs)
{
  const std::vector<std::string> list = STRING::SplitToVec(codecs, ',');
  for (const std::string& codecStr : list)
  {
    if (CODEC::IsVideo(codecStr))
      return codecStr;
  }
  return "";
}

// \brief Get the first subtitle codec string from CODECS attribute list
std::string GetSubtitleCodec(std::string_view codecs)
{
  const std::vector<std::string> list = STRING::SplitToVec(codecs, ',');
  for (const std::string& codecStr : list)
  {
    if (CODEC::IsSubtitleFourCC(codecStr))
      return codecStr;
  }
  return "";
}
} // unnamed namespace

adaptive::CHLSTree::CHLSTree() : AdaptiveTree()
{
  m_isReqPrepareStream = true;
}

adaptive::CHLSTree::CHLSTree(const CHLSTree& left) : AdaptiveTree(left)
{
  m_decrypter = std::make_unique<AESDecrypter>();
}

void adaptive::CHLSTree::Configure(CHOOSER::IRepresentationChooser* reprChooser,
                                   const std::string& manifestUpdateParam)
{
  AdaptiveTree::Configure(reprChooser, manifestUpdateParam);
  m_decrypter = std::make_unique<AESDecrypter>();
}

bool adaptive::CHLSTree::Open(const std::string& url,
                              const std::map<std::string, std::string>& headers,
                              const std::string& data)
{
  SaveManifest(nullptr, data, url);

  manifest_url_ = url;
  base_url_ = URL::GetUrlPath(url);

  if (!ParseManifest(data))
  {
    LOG::LogF(LOGERROR, "Failed to parse the manifest file");
    return false;
  }

  if (m_periods.empty())
  {
    LOG::Log(LOGWARNING, "No periods in the manifest");
    return false;
  }

  m_currentPeriod = m_periods[0].get();

  return true;
}

bool adaptive::CHLSTree::PrepareRepresentation(PLAYLIST::CPeriod* period,
                                               PLAYLIST::CAdaptationSet* adp,
                                               PLAYLIST::CRepresentation* rep)
{
  if (!m_isLive && !rep->Timeline().IsEmpty())
    return true;

  if (!ProcessChildManifest(period, adp, rep, PLAYLIST::SEGMENT_NO_NUMBER, true))
    return false;

  StartUpdateThread();

  return true;
}

bool adaptive::CHLSTree::DownloadChildManifest(PLAYLIST::CAdaptationSet* adp,
                                               PLAYLIST::CRepresentation* rep,
                                               UTILS::CURL::HTTPResponse& resp)
{
  if (rep->GetSourceUrl().empty())
  {
    LOG::LogF(LOGERROR, "Cannot download child manifest, no source url on representation id \"%s\"",
              rep->GetId().c_str());
    return false;
  }

  std::string manifestUrl = rep->GetSourceUrl();
  URL::AppendParameters(manifestUrl, m_manifestParams);

  if (!DownloadManifestChild(manifestUrl, m_manifestHeaders, {}, resp))
    return false;

  SaveManifest(adp, resp.data, manifestUrl);
  return true;
}

void adaptive::CHLSTree::FixMediaSequence(std::stringstream& streamData,
                                          uint64_t& mediaSeqNumber,
                                          size_t adpSetPos,
                                          size_t reprPos)
{
  // Get the last segment PTS and number in the last period
  auto& lastPRep = m_periods.back()->GetAdaptationSets()[adpSetPos]->GetRepresentations()[reprPos];
  if (lastPRep->Timeline().IsEmpty())
    return;
  const CSegment* lastSeg = lastPRep->Timeline().GetBack();
  uint64_t segStartPts = lastSeg->startPTS_; // The start PTS refer to date-time
  uint64_t segNumber = lastSeg->m_number;

  std::streampos streamInitPos = streamData.tellg();
  uint64_t currentDateTime{0};
  uint64_t currentSegDurMs{0};
  uint64_t totalSegs{0};
  bool isSegFound{false};

  // Inspect all manifest data to try to find the segment
  for (std::string line; STRING::GetLine(streamData, line);)
  {
    std::string tagName;
    std::string tagValue;
    ParseTagNameValue(line, tagName, tagValue);

    if (tagName == "#EXT-X-PROGRAM-DATE-TIME")
    {
      currentDateTime = static_cast<uint64_t>(XML::ParseDate(tagValue.c_str(), 0) * 1000);
    }
    else if (tagName == "#EXTINF")
    {
      currentSegDurMs = static_cast<uint64_t>(STRING::ToFloat(tagValue) * 1000);
    }
    else if (!line.empty() && line[0] != '#') // Segment url
    {
      if (currentDateTime >= segStartPts)
      {
        isSegFound = true;
        break;
      }

      currentDateTime += currentSegDurMs;
      ++totalSegs;

      // Reset for next segment
      currentSegDurMs = 0;
    }
  }

  // Rollback the stream reader to the initial position
  // to allow the parser to continue from where it stopped
  streamData.clear();
  streamData.seekg(streamInitPos, std::ios::beg);

  if (isSegFound)
  {
    uint64_t mediaSeqNumberFix = segNumber - totalSegs;

    if (mediaSeqNumber != mediaSeqNumberFix)
    {
      LOG::Log(LOGWARNING, "Inconsistent EXT-X-MEDIA-SEQUENCE of %llu, corrected to %llu",
               mediaSeqNumber, mediaSeqNumberFix);
      mediaSeqNumber = mediaSeqNumberFix;
    }
  }
  else
  {
    LOG::Log(LOGERROR, "Inconsistent EXT-X-MEDIA-SEQUENCE of %llu, cannot be corrected");
  }
}

void adaptive::CHLSTree::FixDiscSequence(std::stringstream& streamData, uint32_t& discSeqNumber)
{
  std::streampos streamInitPos = streamData.tellg();
  uint64_t currentDateTime{0};
  uint64_t currentSegDurMs{0};
  uint32_t discSeqNumberFix = discSeqNumber;
  bool isDiscFound{false};

  // Inspect manifest data to extrapolate the start/end PTS of all periods
  // based on EXT-X-PROGRAM-DATE-TIME
  std::vector<uint64_t> periodsStartTime;
  std::vector<uint64_t> periodsEndTime;

  for (std::string line; STRING::GetLine(streamData, line);)
  {
    std::string tagName;
    std::string tagValue;
    ParseTagNameValue(line, tagName, tagValue);

    if (tagName == "#EXT-X-PROGRAM-DATE-TIME")
    {
      currentDateTime = static_cast<uint64_t>(XML::ParseDate(tagValue.c_str(), 0) * 1000);
    }
    else if (tagName == "#EXTINF")
    {
      currentSegDurMs = static_cast<uint64_t>(STRING::ToFloat(tagValue) * 1000);
    }
    else if (tagName == "#EXT-X-DISCONTINUITY")
    {
      periodsEndTime.emplace_back(currentDateTime);
      periodsStartTime.emplace_back(currentDateTime);
    }
    else if (!line.empty() && line[0] != '#') // Segment url
    {
      if (periodsStartTime.empty())
        periodsStartTime.emplace_back(currentDateTime);

      currentDateTime += currentSegDurMs;

      // Reset for next segment
      currentSegDurMs = 0;
    }
  }
  periodsEndTime.emplace_back(currentDateTime);

  // Update with single period
  if (periodsStartTime.size() == 1)
  {
    // Continue with the last one
    isDiscFound = true;
    discSeqNumberFix = m_periods.back()->GetSequence();
  }
  else // Update with multiple periods
  {
    // Try to find a match with the second period by using period start time,
    // it works only when the EXT-X-PROGRAM-DATE-TIME value is precise
    for (auto& period : m_periods)
    {
      if (period->GetStart() == periodsStartTime[1])
      {
        discSeqNumberFix = period->GetSequence() - 1;
        isDiscFound = true;
        break;
      }
    }

    if (!isDiscFound)
    {
      // Use cases when the discontinuity has not found:
      // 1) The second period is a new period
      // 2) EXT-X-PROGRAM-DATE-TIME is inconsistent (almost impossible determine which period to update)
      // The following cycle tries to check if the first (updated) period
      // can fit one of the existing ones, otherwise fallback to the last one.
      // With a malformed manifest update this could cause any kind of playback oddities,
      // such as segments played multiple times, or periods switched before the end of their playback.
      for (auto itPeriod = m_periods.begin(); itPeriod != m_periods.end(); ++itPeriod)
      {
        if ((*itPeriod)->GetStart() == NO_VALUE)
          continue;

        auto nextPeriod = itPeriod + 1;

        if (nextPeriod != m_periods.end())
        {
          if ((*itPeriod)->GetStart() <= periodsStartTime[0] &&
              (*itPeriod)->GetStart() < periodsEndTime[0] &&
              (*nextPeriod)->GetStart() >= periodsEndTime[0])
          {
            discSeqNumberFix = (*itPeriod)->GetSequence();
            isDiscFound = true;
            break;
          }
        }
        else
        {
          if ((*itPeriod)->GetStart() <= periodsStartTime[0])
          {
            discSeqNumberFix = (*itPeriod)->GetSequence();
            isDiscFound = true;
          }
        }
      }
    }
  }

  if (!isDiscFound)
  {
    LOG::LogF(LOGERROR, "Cannot find appropriate sequence number, try fallback to the last one");
    discSeqNumberFix = m_periods.back()->GetSequence();
  }

  // Rollback the stream reader to the initial position
  // to allow the parser to continue from where it stopped
  streamData.clear();
  streamData.seekg(streamInitPos, std::ios::beg);

  if (discSeqNumber != discSeqNumberFix)
  {
    LOG::Log(LOGWARNING, "Inconsistent EXT-X-DISCONTINUITY-SEQUENCE of %u, corrected to %u",
             discSeqNumber, discSeqNumberFix);
    discSeqNumber = discSeqNumberFix;
  }
}

std::optional<uint32_t> adaptive::CHLSTree::FindDiscSequence(std::stringstream& streamData,
                                                             const std::string& currentLine,
                                                             uint64_t firstSegNumber,
                                                             size_t adpSetPos,
                                                             size_t reprPos)
{
  // Max difference between EXT-X-PROGRAM-DATE-TIME and the start of the known segment
  constexpr uint64_t MAX_TIME_DIFF_MS = 1000;

  // Look ahead up to the first segment: the parser counts an EXT-X-DISCONTINUITY
  // before it, and its EXT-X-PROGRAM-DATE-TIME is used to check the found segment
  size_t leadingDiscontCount{0};
  uint64_t programDateTime{NO_VALUE};
  const std::streampos streamInitPos = streamData.tellg();
  std::string line = currentLine;
  do
  {
    std::string tagName;
    std::string tagValue;
    ParseTagNameValue(line, tagName, tagValue);
    if (!line.empty() && line[0] != '#') // Segment url
      break;
    if (tagName == "#EXT-X-DISCONTINUITY")
      ++leadingDiscontCount;
    else if (tagName == "#EXT-X-PROGRAM-DATE-TIME")
      programDateTime = static_cast<uint64_t>(XML::ParseDate(tagValue.c_str(), 0) * 1000);
  } while (STRING::GetLine(streamData, line));

  // Rollback the stream reader to the initial position
  // to allow the parser to continue from where it stopped
  streamData.clear();
  streamData.seekg(streamInitPos, std::ios::beg);

  CPeriod* lastKnownPeriod{nullptr}; // Period with the newest known segment
  uint64_t lastKnownSegNumber{0};

  for (auto& period : m_periods)
  {
    auto& adpSets = period->GetAdaptationSets();
    if (adpSetPos >= adpSets.size())
      continue;
    auto& reprs = adpSets[adpSetPos]->GetRepresentations();
    if (reprPos >= reprs.size())
      continue;

    const CSegContainer& timeline = reprs[reprPos]->Timeline();
    if (timeline.IsEmpty())
      continue;

    if (!lastKnownPeriod || timeline.GetBack()->m_number >= lastKnownSegNumber)
    {
      lastKnownPeriod = period.get();
      lastKnownSegNumber = timeline.GetBack()->m_number;
    }

    if (firstSegNumber < timeline.GetFront()->m_number ||
        firstSegNumber > timeline.GetBack()->m_number)
      continue;

    const CSegment* seg =
        timeline.Get(static_cast<size_t>(firstSegNumber - timeline.GetFront()->m_number));
    if (programDateTime != NO_VALUE &&
        (!seg || (seg->startPTSIsProgramDateTime_ &&
                  std::max(seg->startPTS_, programDateTime) -
                          std::min(seg->startPTS_, programDateTime) >
                      MAX_TIME_DIFF_MS)))
    {
      // Same number but another time: the numbering has been restarted
      LOG::Log(LOGDEBUG,
               "Segment {} has another time than in period of discontinuity {}, discontinuity "
               "sequence not determined",
               firstSegNumber, period->GetSequence());
      return std::nullopt;
    }

    uint32_t discSeq = period->GetSequence();
    if (leadingDiscontCount > discSeq)
    {
      return std::nullopt;
    }
    discSeq -= static_cast<uint32_t>(leadingDiscontCount);
    return discSeq;
  }

  // All segments are newer than the known ones (e.g. updates missed): the known segments
  // are no longer in the playlist, continue with the period of the newest known segment.
  // A leading discontinuity then starts the next period.
  if (lastKnownPeriod && firstSegNumber > lastKnownSegNumber)
  {
    LOG::Log(LOGDEBUG, "Segment {} is newer than the known segments, continue with the period "
                       "of discontinuity {}",
             firstSegNumber, lastKnownPeriod->GetSequence());
    return lastKnownPeriod->GetSequence();
  }

  return std::nullopt;
}

PLAYLIST::CPeriod* adaptive::CHLSTree::ApplyDiscontSequence(uint32_t discontSeq,
                                                            size_t adpSetPos,
                                                            size_t reprPos)
{
  // Without period in use yet (first parse) nothing is deleted, the period being parsed could be
  if (m_currentPeriod)
  {
    for (auto itPeriod = m_periods.begin(); itPeriod != m_periods.end();)
    {
      CPeriod* period = itPeriod->get();
      if (period->GetSequence() < discontSeq)
      {
        // The period can be in use (or being switched to) when:
        // 1) If you pause the video and after some time you want to continue the playback,
        //    but this period become outdated.
        // 2) Malformed manifest update, corrected by FixDiscSequence force this behavior.
        // So in order to force switching to the next period/sequence the segments must be deleted.
        // Compared by pointer: other periods can have the same sequence number.
        if (period == m_currentPeriod || period == m_nextPeriod)
        {
          auto& rep = period->GetAdaptationSets()[adpSetPos]->GetRepresentations()[reprPos];
          rep->Timeline().Clear();
          rep->current_segment_.reset();
          LOG::Log(LOGDEBUG, "Clear outdated period of discontinuity {}", period->GetSequence());
        }
        else
        {
          LOG::Log(LOGDEBUG, "Deleted period of discontinuity {}", period->GetSequence());
          itPeriod = m_periods.erase(itPeriod);
          continue;
        }
      }
      ++itPeriod;
    }
  }

  m_discontSeq = discontSeq;

  return FindDiscontinuityPeriod(discontSeq);
}

bool adaptive::CHLSTree::ProcessChildManifest(PLAYLIST::CPeriod* period,
                                              PLAYLIST::CAdaptationSet* adp,
                                              PLAYLIST::CRepresentation* rep,
                                              uint64_t currentSegNumber /* = PLAYLIST::SEGMENT_NO_NUMBER */,
                                              bool isInitialChild /* = false */,
                                              std::optional<size_t> inferenceReprPos)
{
  ParseStatus status = ParseStatus::INVALID;
  size_t maxInvalidStatus = 3;

  while (status == ParseStatus::INVALID && maxInvalidStatus > 0)
  {
    UTILS::CURL::HTTPResponse resp;

    if (!DownloadChildManifest(adp, rep, resp))
      return false;

    status = ParseChildManifest(resp.data, URL::GetUrlPath(resp.effectiveUrl), period, adp, rep,
                                isInitialChild, inferenceReprPos);

    if (status == ParseStatus::SUCCESS)
    {
      // If current segment number is not set, we need to set it in order to sync the current segment between playlist updates
      // This is done here because ParseChildManifest in the event of discontinuity can clear the current "outdated" period
      // and so invalidate the current segment
      if (currentSegNumber == PLAYLIST::SEGMENT_NO_NUMBER && rep->current_segment_.has_value())
      {
        currentSegNumber = rep->current_segment_->m_number;
      }

      PrepareSegments(period, adp, rep, currentSegNumber);
    }
    else if (status == ParseStatus::INVALID)
    {
      // Give the provider a minimum amount of time before trying to download it again
      std::this_thread::sleep_for(std::chrono::seconds(1));
      maxInvalidStatus--;
    }
  }

  return status == ParseStatus::SUCCESS;
}

 adaptive::CHLSTree::ParseStatus adaptive::CHLSTree::ParseChildManifest(
    const std::string& data,
    std::string_view sourceUrl,
    PLAYLIST::CPeriod* period,
    PLAYLIST::CAdaptationSet* adp,
    PLAYLIST::CRepresentation* rep,
    bool isInitialChild,
    std::optional<size_t> inferenceReprPos)
{
  const auto& manifestCfg = CSrvBroker::GetKodiProps().GetManifestConfig();
  size_t adpSetPos = GetPtrPosition(period->GetAdaptationSets(), adp);
  size_t reprPos = GetPtrPosition(adp->GetRepresentations(), rep);

  if (!m_isLive)
  {
    // VOD streaming must be updated always from the first period
    period = m_periods[0].get();
    adp = period->GetAdaptationSets()[adpSetPos].get();
    rep = adp->GetRepresentations()[reprPos].get();
  }

  rep->SetBaseUrl(sourceUrl);

  // To know in advance if EXT-X-PROGRAM-DATE-TIME is available
  bool hasProgramDateTime = STRING::Contains(data, "#EXT-X-PROGRAM-DATE-TIME:");
  bool hasEndList{false}; // Determine if there is the EXT-X-ENDLIST tag

  uint64_t programDateTime{NO_VALUE}; // EXT-X-PROGRAM-DATE-TIME in ms or NO_VALUE
  uint64_t currentSegNumber{0};
  uint64_t currentSegDurMs{0};

  uint64_t mediaSequenceNbr{0};
  uint64_t skippedUrlCount{0};

  CSegContainer newSegments;
  std::optional<CSegment> newSegment = CSegment();
  std::optional<CSegment> pendingInitSegment;

  // Encryptions used between segments
  std::unordered_map<std::string_view, DRM::DRMInfo> drmInfos; // Key System - DRM info
  std::optional<CAesKeyInfo> aesKey;

  uint32_t discontCount{0};
  std::optional<uint32_t> parsedDiscontSeq;
  std::optional<uint32_t> unresolvedDiscontBase;
  bool unresolvedDiscontSeq{false};

  bool isExtM3Uformat{false};
  const bool hasDiscontSeqTag = STRING::Contains(data, "#EXT-X-DISCONTINUITY-SEQUENCE:");

  // Skip all segments until an EXT-X-DISCONTINUITY is found, probably a malformed manifest update
  // WARNING: when this is true, the "period" variable is nullptr!
  bool isSkipUntilDiscont{false};

  // Live playlists without EXT-X-DISCONTINUITY-SEQUENCE tag but with discontinuities (e.g. Twitch),
  // or with more known periods (discontinuities have left the playlist window): the discontinuity
  // sequence number must be determined from the periods already known
  bool isDiscSeqToFind =
      m_isLive && !hasDiscontSeqTag && !STRING::Contains(data, "#EXT-X-ENDLIST") &&
      (STRING::Contains(data, "#EXT-X-DISCONTINUITY") || m_periods.size() > 1);

  bool hasSegments{false}; // At least one segment has been parsed
  // Period created by the last EXT-X-DISCONTINUITY of this update, nullptr if it already existed
  CPeriod* newDiscontPeriod{nullptr};
  auto removeNewDiscontPeriod = [&]()
  {
    if (!newDiscontPeriod)
      return;

    auto itPeriod = std::find_if(m_periods.begin(), m_periods.end(),
                                 [&](const auto& p) { return p.get() == newDiscontPeriod; });
    if (itPeriod != m_periods.end())
    {
      if (newDiscontPeriod->GetIndex() == m_periodIndex - 1)
        --m_periodIndex;
      m_periods.erase(itPeriod);
    }
  };
  auto applyPendingInitSegment = [&](CRepresentation* targetRep)
  {
    if (!pendingInitSegment.has_value())
      return;

    targetRep->SetInitSegment(*pendingInitSegment);
    targetRep->SetContainerType(ContainerType::MP4);
    pendingInitSegment.reset();
  };

  // Parse child playlist
  std::stringstream streamData{data};

  for (std::string line; STRING::GetLine(streamData, line);)
  {
    if (STRING::StartsWith(line, "#EXTM3U"))
      break;
  }
  for (std::string line; STRING::GetLine(streamData, line);)
  {
    std::string tagName;
    std::string tagValue;
    ParseTagNameValue(line, tagName, tagValue);
    if (tagName == "#EXT-X-MEDIA-SEQUENCE")
    {
      mediaSequenceNbr = STRING::ToUint64(tagValue);

      if (manifestCfg.hlsFixMediaSequence && hasProgramDateTime)
        FixMediaSequence(streamData, mediaSequenceNbr, adpSetPos, reprPos);

      currentSegNumber = mediaSequenceNbr;
      break;
    }
  }
  streamData.clear();
  streamData.seekg(0, std::ios::beg);

  for (std::string line; STRING::GetLine(streamData, line);)
  {
    // Keep track of current line pos, can be used to go back to previous line
    // if we move forward within the loop code
    std::streampos currentStreamPos = streamData.tellg();

    // Find the extended M3U file initialization tag
    if (!isExtM3Uformat)
    {
      if (STRING::StartsWith(line, "#EXTM3U"))
        isExtM3Uformat = true;
      continue;
    }

    std::string tagName;
    std::string tagValue;
    ParseTagNameValue(line, tagName, tagValue);

    // At the first media segment tag, find the discontinuity sequence number if needed
    if (isDiscSeqToFind &&
        (tagName == "#EXTINF" || tagName == "#EXT-X-DISCONTINUITY" ||
         tagName == "#EXT-X-PROGRAM-DATE-TIME" || tagName == "#EXT-X-KEY" ||
         tagName == "#EXT-X-MAP" || tagName == "#EXT-X-BYTERANGE" ||
         tagName == "#EXT-X-MEDIA-SEQUENCE"))
    {
      isDiscSeqToFind = false;
      const std::optional<uint32_t> discontSeq =
          FindDiscSequence(streamData, line, mediaSequenceNbr, adpSetPos,
                           inferenceReprPos.value_or(reprPos));
      if (discontSeq.has_value())
      {
        parsedDiscontSeq = *discontSeq;
        period = ApplyDiscontSequence(*discontSeq, adpSetPos, reprPos);
        if (period)
        {
          adp = period->GetAdaptationSets()[adpSetPos].get();
          rep = adp->GetRepresentations()[reprPos].get();
          rep->SetBaseUrl(sourceUrl);
        }
        else
        {
          LOG::LogF(LOGERROR, "Period of discontinuity {} not found, attempt to advance to the next",
                    *discontSeq);
          isSkipUntilDiscont = true;
        }
      }
      else if (!isInitialChild || m_discontSeq.has_value())
      {
        unresolvedDiscontSeq = true;
        isSkipUntilDiscont = true;
      }
    }

    if (tagName == "#EXT-X-KEY" && !isSkipUntilDiscont)
    {
      auto attribs = ParseTagAttributes(tagValue);
      // NOTE: Multiple EXT-X-KEYs can be parsed sequentially
      ProcessEncryption(rep->GetBaseUrl(), attribs, aesKey, drmInfos);
    }
    else if (tagName == "#EXT-X-MAP")
    {
      auto attribs = ParseTagAttributes(tagValue);
      CSegment segInit;

      if (STRING::KeyExists(attribs, "BYTERANGE"))
      {
        if (ParseRangeValues(attribs["BYTERANGE"], segInit.range_end_, segInit.range_begin_))
        {
          segInit.range_end_ = segInit.range_begin_ + segInit.range_end_ - 1;
        }
      }

      if (STRING::KeyExists(attribs, "URI"))
      {
        segInit.SetIsInitialization(true);
        segInit.url = attribs["URI"];
        segInit.startPTS_ = NO_PTS_VALUE;
        segInit.AESKeyInfo() = aesKey;
        // A later explicit sequence tag can select another representation.
        if (isSkipUntilDiscont || (hasDiscontSeqTag && !parsedDiscontSeq.has_value()))
          pendingInitSegment = segInit;
        else
        {
          rep->SetInitSegment(segInit);
          rep->SetContainerType(ContainerType::MP4);
          pendingInitSegment.reset();
        }
      }
    }
    else if (tagName == "#EXT-X-PLAYLIST-TYPE")
    {
      if (STRING::CompareNoCase(tagValue, "VOD"))
      {
        m_isLive = false;
        m_updateInterval = NO_VALUE;
      }
    }
    else if (tagName == "#EXT-X-PROGRAM-DATE-TIME" && !isSkipUntilDiscont)
    {
      programDateTime = static_cast<uint64_t>(XML::ParseDate(tagValue.c_str(), 0) * 1000);
    }
    else if (tagName == "#EXT-X-TARGETDURATION")
    {
      // Use segment max duration as interval time to do a manifest update
      // see: Reloading the Media Playlist file
      // https://datatracker.ietf.org/doc/html/draft-pantos-http-live-streaming-16#section-6.3.4
      uint64_t newInterval = STRING::ToUint64(tagValue) * 1000;
      if (newInterval < m_updateInterval)
        m_updateInterval = newInterval;
    }
    else if (tagName == "#EXTINF" && !isSkipUntilDiscont)
    {
      currentSegDurMs = static_cast<uint64_t>(STRING::ToFloat(tagValue) * 1000);
    }
    else if (tagName == "#EXT-X-BYTERANGE" && newSegment.has_value() && !isSkipUntilDiscont)
    {
      ParseRangeValues(tagValue, newSegment->range_end_, newSegment->range_begin_);

      if (newSegment->range_begin_ == NO_VALUE)
      {
        if (newSegments.GetSize() > 0)
          newSegment->range_begin_ = newSegments.Get(newSegments.GetSize() - 1)->range_end_ + 1;
        else
          newSegment->range_begin_ = 0;
      }

      newSegment->range_end_ += newSegment->range_begin_ - 1;
    }
    else if (!line.empty() && line[0] != '#') // Segment url
    {
      if (isSkipUntilDiscont)
      {
        ++skippedUrlCount;
        ++currentSegNumber;
        newSegment = CSegment();
        continue;
      }

      if (rep->GetContainerType() == ContainerType::NOTYPE)
      {
        // Try find the container type on the representation according to the file extension
        std::string url = URL::RemoveParameters(line);
        // Remove domain on absolute url, to not confuse top-level domain as extension
        url = url.substr(URL::GetBaseDomain(url).size());

        std::string extension;
        size_t extPos = url.rfind('.');
        if (extPos != std::string::npos)
          extension = url.substr(extPos + 1);

        ContainerType containerType = ContainerType::INVALID;

        if (!extension.empty())
        {
          containerType = DetectContainerTypeFromExt(extension);

          // Streams that have a media url encoded as a parameter of the url itself
          // e.g. https://cdn-prod.tv/beacon?streamId=1&rp=https%3A%2F%2Ftest.com%2F167037ac3%2Findex_4_0.ts&sessionId=abc&assetId=OD
          // cannot be detected in safe way, so we try fallback to common containers
        }

        if (containerType == ContainerType::INVALID)
        {
          switch (adp->GetStreamType())
          {
            case StreamType::VIDEO:
            case StreamType::AUDIO:
              LOG::LogF(LOGWARNING, "Cannot detect container type from media url, fallback to TS");
              containerType = ContainerType::TS;
              break;
            case StreamType::SUBTITLE:
              LOG::LogF(LOGWARNING,
                        "Cannot detect container type from media url, fallback to TEXT");
              containerType = ContainerType::TEXT;
              break;
            default:
              break;
          }
        }
        rep->SetContainerType(containerType);
      }
      else if (rep->GetContainerType() == ContainerType::INVALID)
      {
        // Skip EXTINF segment
        newSegment.reset();
        continue;
      }

      newSegment->url = line;

      // Set or update the period start, only from the first program date time value
      if (period->GetStart() == 0 || period->GetStart() == NO_VALUE)
        period->SetStart(programDateTime);

      uint64_t startPts{0};
      const CSegment* lastSeg = newSegments.GetBack();
      if (programDateTime != NO_VALUE && period->GetStart() != NO_VALUE)
      {
        startPts = programDateTime;
        newSegment->startPTSIsProgramDateTime_ = true;
      }
      else
      {
        if (lastSeg)
        {
          startPts = lastSeg->m_endPts;
          newSegment->startPTSIsProgramDateTime_ = lastSeg->startPTSIsProgramDateTime_;
        }
      }

      newSegment->startPTS_ = startPts;
      newSegment->m_endPts = startPts + currentSegDurMs;
      newSegment->m_number = currentSegNumber++;

      // The EXT-X-KEY tag might appear before or after the EXTINF tag
      // so its needed set the encryption info just before add the segment to timeline
      newSegment->AESKeyInfo() = aesKey;

      newSegments.Add(*newSegment);
      hasSegments = true;

      // Reset for the next segment
      newSegment = CSegment();
      currentSegDurMs = 0;
      // Reset programDateTime some playlists do not have EXT-X-PROGRAM-DATE-TIME tag on each segment
      programDateTime = NO_VALUE;
    }
    else if (tagName == "#EXT-X-DISCONTINUITY-SEQUENCE")
    {
      uint32_t discontSeq = STRING::ToUint32(tagValue);

      if (manifestCfg.hlsFixDiscontSequence && hasProgramDateTime)
        FixDiscSequence(streamData, discontSeq);

      parsedDiscontSeq = discontSeq;
      if (isInitialChild && !m_discontSeq.has_value())
        period->SetSequence(discontSeq);

      // Delete periods linked to old discontinuities
      period = ApplyDiscontSequence(discontSeq, adpSetPos, reprPos);
      if (period)
      {
        adp = period->GetAdaptationSets()[adpSetPos].get();
        rep = adp->GetRepresentations()[reprPos].get();
        rep->SetBaseUrl(sourceUrl);
        applyPendingInitSegment(rep);
      }
      else
      {
        LOG::LogF(LOGERROR, "Period of discontinuity {} not found, attempt to advance to the next",
                  discontSeq);
        isSkipUntilDiscont = true;
      }
    }
    else if (tagName == "#EXT-X-DISCONTINUITY")
    {
      if (unresolvedDiscontSeq)
      {
        continue;
      }

      if (!newSegments.IsEmpty() && !isSkipUntilDiscont)
      {
        // Set the DRM info
        for (const auto& info : drmInfos)
        {
          rep->AddDrmInfo(info.second);
        }

        if (parsedDiscontSeq.has_value())
          period->SetSequence(*parsedDiscontSeq + discontCount);
        else if (isInitialChild)
          period->SetSequence(m_discontSeq.value_or(0) + discontCount);

        if (adp->GetStreamType() != StreamType::SUBTITLE)
        {
          uint64_t periodDuration =
              (newSegments.GetDuration() * period->GetTimescale()) / rep->GetTimescale();
          period->SetDuration(periodDuration);
          period->SetTlDuration(periodDuration);
        }

        rep->Timeline().Clear();

        rep->SetStartNumber(mediaSequenceNbr);

        // Update MEDIA-SEQUENCE for next period
        mediaSequenceNbr += newSegments.GetSize();

        rep->Timeline().Swap(newSegments);
      }

      isSkipUntilDiscont = false;
      ++discontCount;

      if (skippedUrlCount > 0)
      {
        mediaSequenceNbr += skippedUrlCount;
        skippedUrlCount = 0;
      }
      currentSegNumber = mediaSequenceNbr;

      // When the segments were skipped (period of discontinuity not found) "period" is nullptr,
      // then the last known period is used as template for the new one
      CPeriod* srcPeriod = period ? period : m_periods.back().get();
      CRepresentation* srcRep =
          period ? rep
                 : srcPeriod->GetAdaptationSets()[adpSetPos]->GetRepresentations()[reprPos].get();

      uint32_t newPeriodSeq;
      if (parsedDiscontSeq.has_value())
        newPeriodSeq = *parsedDiscontSeq + discontCount;
      else if (isInitialChild)
        newPeriodSeq = m_discontSeq.value_or(0) + discontCount;
      else
      {
        if (!unresolvedDiscontBase.has_value())
          unresolvedDiscontBase = srcPeriod->GetSequence();
        newPeriodSeq = *unresolvedDiscontBase + discontCount;
      }

      CPeriod* newPeriod = FindDiscontinuityPeriod(newPeriodSeq);
      newDiscontPeriod = nullptr;

      if (!newPeriod) // Create new period
      {
        auto newPeriodPtr = CPeriod::MakeUniquePtr();

        // Clone same data structure from previous period (no segment will be copied)
        newPeriodPtr->CopyHLSData(srcPeriod);
        newPeriod = newPeriodPtr.get();
        newPeriod->SetIndex(m_periodIndex++);
        newDiscontPeriod = newPeriod;
        m_periods.push_back(std::move(newPeriodPtr));
        newPeriod->SetSequence(newPeriodSeq);
      }

      newPeriod->SetStart(0);

      CAdaptationSet* newAdpSet = newPeriod->GetAdaptationSets()[adpSetPos].get();
      CRepresentation* newRep = newAdpSet->GetRepresentations()[reprPos].get();

      newRep->SetBaseUrl(sourceUrl);

      // Copy init segment from previous period/representation
      // it must persist until overrided by a new EXT-X-MAP tag
      if (srcRep->GetInitSegment().has_value())
      {
        newRep->SetInitSegment(*srcRep->GetInitSegment());
        newRep->SetContainerType(srcRep->GetContainerType());
      }
      applyPendingInitSegment(newRep);

      // Set the new period as current
      period = newPeriod;
      adp = newAdpSet;
      rep = newRep;
    }
    else if (tagName == "#EXT-X-ENDLIST")
    {
      hasEndList = true;
    }
  }

  if (!isExtM3Uformat)
  {
    LOG::LogF(LOGERROR, "Non-compliant HLS manifest, #EXTM3U tag not found.");
    return ParseStatus::ERROR;
  }

  if (hasEndList)
  {
    if (manifestCfg.hlsIgnoreEndList)
    {
      LOG::Log(LOGWARNING, "Ignored EXT-X-ENDLIST tag");
    }
    else
    {
      m_isLive = false;
      m_updateInterval = NO_VALUE;
    }
  }

  if (m_isLive && m_updateInterval == NO_VALUE)
    m_updateInterval = 0; // Refresh at each segment

  if (newSegments.IsEmpty() && hasSegments && discontCount > 0 && !isSkipUntilDiscont)
  {
    // The playlist ends with an EXT-X-DISCONTINUITY whose segments are not available yet
    // (e.g. Twitch adds it at the end of an ad before the next segment exists).
    // The periods before it are already updated, but an empty period must not be kept:
    // at the end of the current period it would be chosen as next period, without segments.
    // It is created again by the next update that contains its segments.
    // "period", "adp" and "rep" refer to that period, do not use them after removing it.
    if (newDiscontPeriod)
      LOG::Log(LOGDEBUG, "Discontinuity without segments at the end of the playlist, "
                         "period not added yet");
    removeNewDiscontPeriod();

    uint64_t totalTimeMs{0};
    for (auto& p : m_periods)
    {
      totalTimeMs += p->GetTlDuration() * 1000 / p->GetTimescale();
    }
    m_totalTime = totalTimeMs;

    return ParseStatus::SUCCESS;
  }

  if (newSegments.IsEmpty() || isSkipUntilDiscont)
  {
    LOG::LogF(LOGERROR, "No segments in the manifest.");
    removeNewDiscontPeriod();

    uint64_t totalTimeMs{0};
    for (const auto& p : m_periods)
    {
      totalTimeMs += p->GetTlDuration() * 1000 / p->GetTimescale();
    }
    m_totalTime = totalTimeMs;

    // Faulty live services can send manifest updates with EXT-X-ENDLIST
    // and without segments despite the live stream is not ended
    if (manifestCfg.hlsIgnoreEndList && hasEndList)
      return ParseStatus::INVALID;

    return ParseStatus::ERROR;
  }

  // Set the DRM info
  for (const auto& info : drmInfos)
  {
    rep->AddDrmInfo(info.second);
  }

  rep->Timeline().Clear();
  rep->Timeline().Swap(newSegments);
  rep->SetStartNumber(mediaSequenceNbr);

  if (parsedDiscontSeq.has_value())
    period->SetSequence(*parsedDiscontSeq + discontCount);
  else if (isInitialChild)
    period->SetSequence(m_discontSeq.value_or(0) + discontCount);

  if (adp->GetStreamType() != StreamType::SUBTITLE)
  {
    // The period of the last segments, its position in m_periods is not discontCount
    // when an outdated period in use has been cleared instead of deleted
    uint64_t periodDuration =
        (rep->Timeline().GetDuration() * period->GetTimescale()) / rep->GetTimescale();

    if (hasEndList)
      period->SetDuration(periodDuration);

    period->SetTlDuration(periodDuration);
  }

  uint64_t totalTimeMs{0};

  for (auto& p : m_periods)
  {
    totalTimeMs += p->GetTlDuration() * 1000 / p->GetTimescale();
  }

  m_totalTime = totalTimeMs;

  return ParseStatus::SUCCESS;
}

void adaptive::CHLSTree::PrepareSegments(PLAYLIST::CPeriod* period,
                                         PLAYLIST::CAdaptationSet* adp,
                                         PLAYLIST::CRepresentation* rep,
                                         uint64_t segNumber)
{
  if (segNumber == 0 || segNumber < rep->GetStartNumber() ||
      segNumber == SEGMENT_NO_NUMBER)
  {
    rep->current_segment_.reset();
  }
  else
  {
    if (segNumber >= rep->GetStartNumber() + rep->Timeline().GetSize())
    {
      segNumber = rep->GetStartNumber() + rep->Timeline().GetSize() - 1;
    }

    const CSegment* alignedSeg =
        rep->Timeline().Get(static_cast<size_t>(segNumber - rep->GetStartNumber()));

    if (alignedSeg)
    {
      rep->current_segment_ = *alignedSeg;
    }
    else
    {
      LOG::LogF(LOGWARNING,
                "Cannot align the \"current segment\", segment number %llu not found (timeline "
                "size %zu)",
                segNumber - rep->GetStartNumber(), rep->Timeline().GetSize());
      rep->current_segment_.reset();
    }
  }
}

void adaptive::CHLSTree::OnDataArrived(uint64_t segNum,
                                       std::optional<CAesKeyInfo>& aesKey,
                                       uint8_t iv[16],
                                       const uint8_t* srcData,
                                       size_t srcDataSize,
                                       std::vector<uint8_t>& segBuffer,
                                       size_t segBufferSize,
                                       bool isLastChunk)
{
  if (aesKey.has_value()) // Encrypted media, decrypt it
  {
    std::lock_guard<TreeUpdateThread> lckUpdTree(GetTreeUpdMutex());

    if (aesKey->key.empty())
    {
      if (STRING::KeyExists(m_aesUrlKeyCache, aesKey->keyUrl))
        aesKey->key = m_aesUrlKeyCache[aesKey->keyUrl];

      if (aesKey->key.empty())
      {
        auto drmCfgProp = CSrvBroker::GetKodiProps().GetDrmConfig(DRM::KS_NONE);

        CURL::HTTPResponse resp;

        if (DownloadKey(aesKey->keyUrl, drmCfgProp.license.reqHeaders, {}, resp))
        {
          aesKey->key.assign(resp.data.begin(), resp.data.end());
          m_aesUrlKeyCache[aesKey->keyUrl] = aesKey->key;
        }
      }
    }

    if (!segBufferSize)
    {
      if (aesKey->iv.empty())
        m_decrypter->ivFromSequence(iv, segNum);
      else
      {
        memset(iv, 0, 16);
        memcpy(iv, aesKey->iv.data(), aesKey->iv.size() < 16 ? aesKey->iv.size() : 16);
      }
    }

    // Decrypter needs preallocated data
    segBuffer.resize(srcDataSize);

    m_decrypter->decrypt(aesKey->key.data(), iv,
                         reinterpret_cast<const AP4_UI08*>(srcData), segBuffer, segBufferSize,
                         srcDataSize, isLastChunk);
    if (srcDataSize >= 16)
      memcpy(iv, srcData + (srcDataSize - 16), 16);
  }
  else
    AdaptiveTree::OnDataArrived(segNum, aesKey, iv, srcData, srcDataSize, segBuffer, segBufferSize,
                                isLastChunk);
}

void adaptive::CHLSTree::OnStreamChange(PLAYLIST::CPeriod* period,
                                        PLAYLIST::CAdaptationSet* adp,
                                        PLAYLIST::CRepresentation* previousRep,
                                        PLAYLIST::CRepresentation* currentRep)
{
  if (!m_isLive && !currentRep->Timeline().IsEmpty())
    return;

  const uint64_t currentSegNumber = previousRep->GetCurrentSegNumber();

  std::optional<size_t> inferenceReprPos;
  if (currentRep->Timeline().IsEmpty())
  {
    const size_t previousReprPos = GetPtrPosition(adp->GetRepresentations(), previousRep);
    if (previousReprPos != std::string::npos)
      inferenceReprPos = previousReprPos;
  }

  ProcessChildManifest(period, adp, currentRep, currentSegNumber, false, inferenceReprPos);
}

void adaptive::CHLSTree::OnAlignSegment(PLAYLIST::CPeriod* period,
                                           PLAYLIST::CAdaptationSet* adp,
                                           PLAYLIST::CRepresentation* previousRep,
                                           PLAYLIST::CRepresentation* nextRep,
                                           const PLAYLIST::CSegment*& seg)
{
  if (nextRep->IsIncludedStream())
    return;

  // Get the current segment position
  // to allow align/find the same segment on the different playlist (representation)
  uint64_t segNumber = previousRep->GetSegNumber(*seg);

  if (segNumber == 0 || segNumber < nextRep->GetStartNumber() || segNumber == SEGMENT_NO_NUMBER)
  {
    seg = nullptr;
  }
  else
  {
    if (segNumber >= nextRep->GetStartNumber() + nextRep->Timeline().GetSize())
    {
      segNumber = nextRep->GetStartNumber() + nextRep->Timeline().GetSize() - 1;
    }

    seg = nextRep->Timeline().Get(static_cast<size_t>(segNumber - nextRep->GetStartNumber()));
  }
}

void adaptive::CHLSTree::OnRequestSegments(PLAYLIST::CPeriod* period,
                                           PLAYLIST::CAdaptationSet* adp,
                                           PLAYLIST::CRepresentation* rep,
                                           PLAYLIST::CRepresentation* previousRep)
{
  if (rep->IsIncludedStream())
    return;

  std::optional<size_t> inferenceReprPos;
  if (rep->Timeline().IsEmpty() && previousRep)
  {
    const size_t previousReprPos = GetPtrPosition(adp->GetRepresentations(), previousRep);
    if (previousReprPos != std::string::npos)
      inferenceReprPos = previousReprPos;
  }

  ProcessChildManifest(period, adp, rep, PLAYLIST::SEGMENT_NO_NUMBER, false,
                       inferenceReprPos);
}

void adaptive::CHLSTree::OnPeriodChange()
{
  if (m_isLive)
    m_aesUrlKeyCache.clear();
}

bool adaptive::CHLSTree::DownloadKey(const std::string& url,
                                     const std::map<std::string, std::string>& reqHeaders,
                                     const std::vector<std::string>& respHeaders,
                                     UTILS::CURL::HTTPResponse& resp)
{
  return CURL::DownloadFile(url, reqHeaders, respHeaders, resp);
}

bool adaptive::CHLSTree::DownloadManifestChild(const std::string& url,
                                               const std::map<std::string, std::string>& reqHeaders,
                                               const std::vector<std::string>& respHeaders,
                                               UTILS::CURL::HTTPResponse& resp)
{
  return CURL::DownloadFile(url, reqHeaders, respHeaders, resp);
}

//! @todo: check updated variables that are not thread safe
void adaptive::CHLSTree::OnUpdateSegments()
{
  lastUpdated_ = std::chrono::system_clock::now();

  std::vector<std::tuple<CAdaptationSet*, CRepresentation*>> refreshList;

  for (auto& adpSet : m_currentPeriod->GetAdaptationSets())
  {
    for (auto& repr : adpSet->GetRepresentations())
    {
      if (repr->IsEnabled())
        refreshList.emplace_back(adpSet.get(), repr.get());
    }
  }

  bool isInvalidUpdate = false;

  for (auto& [adpSet, repr] : refreshList)
  {
    if (!ProcessChildManifest(m_currentPeriod, adpSet, repr))
    {
      isInvalidUpdate = true;
    }
  }

  if (isInvalidUpdate)
  {
    // Faulty live services could send malformed manifest updates
    // so avoid requesting updates too quickly but you also need to make sure
    // that we have segments to mitigate a buffering problem
    // so try halve the interval time in a temporary way
    m_updateInterval = std::max<uint64_t>(m_lastValidUpdateInterval / 2, MIN_UPDATE_INTERVAL_MS);
    // Reset the interval on the next update, to restore the original value
    m_updThread.ResetInterval();
  }
}

bool adaptive::CHLSTree::ParseManifest(const std::string& data)
{
  if (data.find("#EXTM3U") == std::string::npos)
  {
    LOG::LogF(LOGERROR, "Non-compliant HLS manifest, #EXTM3U tag not found.");
    return false;
  }

  if (data.find("#EXTINF") == std::string::npos)
  {
    if (!ParseMultivariantPlaylist(data))
      return false;
  }
  else // Media playlist
  {
    //! @todo: we are downloading two times the same manifest
    //! media playlist parsing code could be reused

    std::unique_ptr<CPeriod> period = CPeriod::MakeUniquePtr();
    period->SetIndex(m_periodIndex++);
    // In case of missing EXT-X-PROGRAM-DATE-TIME set start period to 0
    period->SetStart(0);
    period->SetTimescale(TIMESCALE);

    auto newAdpSet = CAdaptationSet::MakeUniquePtr(period.get());
    newAdpSet->SetStreamType(StreamType::VIDEO);

    auto repr = CRepresentation::MakeUniquePtr(newAdpSet.get());
    repr->SetTimescale(TIMESCALE);
    repr->SetSourceUrl(manifest_url_);
    repr->AddCodecs(CODEC::FOURCC_H264);

    repr->SetScaling();

    newAdpSet->AddCodecs(repr->GetCodecs());
    newAdpSet->AddRepresentation(repr);
    period->AddAdaptationSet(newAdpSet);

    // We assume audio is included
    period->m_includedStreamType |= 1U << static_cast<int>(StreamType::AUDIO);
    AddIncludedAudioStream(period, CODEC::FOURCC_MP4A);

    m_periods.push_back(std::move(period));
  }

  // Set Live as default
  m_isLive = true;

  return true;
}

void adaptive::CHLSTree::ProcessEncryption(
    std::string baseUrl,
    std::map<std::string, std::string>& attribs,
    std::optional<CAesKeyInfo>& aesKey,
    std::unordered_map<std::string_view, DRM::DRMInfo>& drmInfos)
{
  std::string_view encryptMethod = attribs["METHOD"];

  // NO ENCRYPTION
  if (encryptMethod == "NONE")
  {
    aesKey.reset();
    drmInfos.clear();
    return;
  }

  // According to specs KEYFORMAT is optional and if not specified defaults implicitly to "identity"
  const std::string keyFormat = attribs["KEYFORMAT"].empty() ? "identity" : attribs["KEYFORMAT"];

  std::vector<uint8_t> uriData;
  std::string uriUrl;

  if (STRING::KeyExists(attribs, "URI"))
  {
    if (!URL::GetUriByteData(attribs["URI"], uriData))
    {
      // No URI with data format, but an URL
      uriUrl = attribs["URI"];
    }
  }

  // AES-128
  if (encryptMethod == "AES-128")
  {
    aesKey = CAesKeyInfo();

    if (!uriData.empty())
    {
      aesKey->key = UTILS::ZeroPadding(uriData, 16);
    }

    if (!uriUrl.empty())
    {
      if (URL::IsUrlRelative(uriUrl))
        uriUrl = URL::Join(baseUrl, uriUrl);

      aesKey->keyUrl = uriUrl;
    }

    aesKey->iv = m_decrypter->convertIV(attribs["IV"]);
  }
  // WIDEVINE
  else if (STRING::CompareNoCase(keyFormat, DRM::URN_WIDEVINE))
  {
    
    DRM::DRMInfo& drmInfo = drmInfos[DRM::KS_WIDEVINE]; // Create or update
    drmInfo.keySystem = DRM::KS_WIDEVINE;
    drmInfo.initData = uriData;

    if (STRING::KeyExists(attribs, "KEYID"))
    {
      std::string keyid = attribs["KEYID"];
      STRING::ToLower(keyid);

      if (STRING::StartsWith(keyid, "0x"))
      {
        keyid.erase(0, 2); // To remove "0x"
        STRING::ReplaceAll(keyid, "-", ""); // UUID format should not be allowed
        drmInfo.defaultKid = keyid;
      }
      else
        LOG::LogF(LOGERROR, "Incorrect KEYID tag format");
    }

    if (encryptMethod == "SAMPLE-AES-CTR")
      drmInfo.cryptoMode = CryptoMode::AES_CTR;
    else if (encryptMethod == "SAMPLE-AES")
      drmInfo.cryptoMode = CryptoMode::AES_CBC;
  }
  // PLAYREADY
  else if (STRING::CompareNoCase(keyFormat, DRM::KS_PLAYREADY))
  {
    if (uriData.empty())
    {
      LOG::LogF(LOGERROR, "Incorrect or unsupported URI tag format");
      return;
    }

    DRM::DRMInfo& drmInfo = drmInfos[DRM::KS_PLAYREADY]; // Create or update
    drmInfo.keySystem = DRM::KS_PLAYREADY;
    drmInfo.initData = DRM::PSSH::Make(DRM::ID_PLAYREADY, {}, uriData);

    DRM::PRHeaderParser parser;

    if (parser.Parse(uriData) && !parser.GetKID().empty())
    {
      drmInfo.licenseServerUri = parser.GetLicenseURL();
      drmInfo.defaultKid = STRING::ToLower(STRING::ToHexadecimal(parser.GetKID()));

      auto encryptionType = parser.GetEncryption();
      if (encryptionType == DRM::PRHeaderParser::EncryptionType::AESCTR)
        drmInfo.cryptoMode = CryptoMode::AES_CTR;
      else if (encryptionType == DRM::PRHeaderParser::EncryptionType::AESCBC)
        drmInfo.cryptoMode = CryptoMode::AES_CBC;
    }
    else
      LOG::LogF(LOGERROR, "Cannot parse Playready header");
  }
  // CLEARKEY
  else if (STRING::CompareNoCase(keyFormat, "identity"))
  {
    DRM::DRMInfo& drmInfo = drmInfos[DRM::KS_CLEARKEY]; // Create or update
    drmInfo.keySystem = DRM::KS_CLEARKEY;

    if (uriUrl.empty())
    {
      drmInfo.initData = uriData;
    }
    else
    {
      if (URL::IsUrlRelative(uriUrl))
        uriUrl = URL::Join(baseUrl, uriUrl);

      UTILS::CURL::HTTPResponse resp;
      if (DownloadKey(uriUrl, {}, {}, resp))
        drmInfo.initData = STRING::ToVecUint8(resp.data);
    }

    if (encryptMethod == "SAMPLE-AES-CTR")
      drmInfo.cryptoMode = CryptoMode::AES_CTR;
    else if (encryptMethod == "SAMPLE-AES")
      drmInfo.cryptoMode = CryptoMode::AES_CBC;
  }
  // FAIRPLAY (key management is unsupported, encrypted MP4 can be used with ClearKey)
  else if (STRING::CompareNoCase(keyFormat, "com.apple.streamingkeydelivery"))
  {
    DRM::DRMInfo& drmInfo = drmInfos[DRM::KS_FAIRPLAY]; // Create or update
    drmInfo.keySystem = DRM::KS_FAIRPLAY;

    // FairPlay HLS can identify the content key with an skd:// URI. Although FairPlay
    // key management is not implemented, preserve a valid KID so a configured
    // ClearKey decrypter can handle SAMPLE-AES fMP4 streams.
    static constexpr std::string_view URI_SKD_SCHEME{"skd://"};
    if (STRING::StartsWith(uriUrl, URI_SKD_SCHEME))
    {
      std::string keyId = uriUrl.substr(URI_SKD_SCHEME.size());
      // e.g. skd://linear/00112233445566778899AABBCCDDEEFF?mt=FOUR_K_H&vendorId=example
      const size_t queryPos = keyId.find_first_of("?#");
      if (queryPos != std::string::npos)
        keyId.erase(queryPos);

      const size_t separatorPos = keyId.find_last_of("/:");
      if (separatorPos != std::string::npos)
        keyId.erase(0, separatorPos + 1);

      if (STRING::StartsWith(keyId, "0x"))
        keyId.erase(0, 2);
      STRING::ReplaceAll(keyId, "-", "");

      if (DRM::IsValidKID(keyId))
        drmInfo.defaultKid = STRING::ToLower(keyId);
    }

    if (encryptMethod == "SAMPLE-AES-CTR")
      drmInfo.cryptoMode = CryptoMode::AES_CTR;
    else if (encryptMethod == "SAMPLE-AES")
      drmInfo.cryptoMode = CryptoMode::AES_CBC;
  }
  else // Unsupported encryption
  {
    LOG::LogF(LOGDEBUG, "Unsupported EXT-X-KEY keyformat \"%s\"", keyFormat.c_str());
  }
}

bool adaptive::CHLSTree::ParseRenditon(const Rendition& r,
                                       std::unique_ptr<PLAYLIST::CAdaptationSet>& adpSet,
                                       std::unique_ptr<PLAYLIST::CRepresentation>& repr)
{
  StreamType streamType = StreamType::NOTYPE;
  if (r.m_type == "AUDIO")
    streamType = StreamType::AUDIO;
  else if (r.m_type == "SUBTITLES")
    streamType = StreamType::SUBTITLE;
  else // Not supported
    return false;

  adpSet->SetStreamType(streamType);
  adpSet->SetLanguage(r.m_language);
  adpSet->SetName(r.m_name);
  adpSet->SetIsDefault(r.m_isDefault);
  adpSet->SetIsForced(r.m_isForced);

  if (!r.m_characteristics.empty())
  {
    if (STRING::Contains(r.m_characteristics, "public.accessibility.describes-music-and-sound") ||
        STRING::Contains(r.m_characteristics, "public.accessibility.describes-video"))
    {
      adpSet->SetIsImpaired(true);
    }
  }

  repr->SetTimescale(TIMESCALE);

  if (!r.m_uri.empty())
  {
    std::string uri = r.m_uri;
    if (URL::IsUrlRelative(uri))
      uri = URL::Join(base_url_, uri);

    repr->SetSourceUrl(uri);
  }

  if (streamType == StreamType::AUDIO)
  {
    repr->SetAudioChannels(r.m_channels);
    // Set channels in the adptation set to help distinguish it from other similar renditions
    adpSet->SetAudioChannels(r.m_channels);

    if ((r.m_features & REND_FEATURE_EC3_JOC) == REND_FEATURE_EC3_JOC)
      repr->AddCodecs(CODEC::NAME_EAC3_JOC);
  }

  repr->SetScaling();

  return true;
}

bool adaptive::CHLSTree::ParseMultivariantPlaylist(const std::string& data)
{
  const auto& manifestCfg = CSrvBroker::GetKodiProps().GetManifestConfig();
  std::stringstream streamData{data};
  MultivariantPlaylist pl;

  // Parse text data

  for (std::string line; STRING::GetLine(streamData, line);)
  {
    // Keep track of current line pos, can be used to go back to previous line
    // if we move forward within the loop code
    std::streampos currentStreamPos = streamData.tellg();

    std::string tagName;
    std::string tagValue;
    ParseTagNameValue(line, tagName, tagValue);

    if (tagName == "#EXT-X-MEDIA")
    {
      auto attribs = ParseTagAttributes(tagValue);

      StreamType streamType = StreamType::NOTYPE;
      if (attribs["TYPE"] == "AUDIO")
        streamType = StreamType::AUDIO;
      else if (attribs["TYPE"] == "SUBTITLES")
        streamType = StreamType::SUBTITLE;
      else
        continue; // Skip, other types are not supported

      Rendition rend;
      rend.m_type = attribs["TYPE"];
      rend.m_groupId = attribs["GROUP-ID"];
      rend.m_name = attribs["NAME"];
      rend.m_language = attribs["LANGUAGE"]; // Language code format IETF RFC 5646 (BCP-47)
      if (streamType == StreamType::AUDIO)
      {
        rend.m_channels = STRING::ToUint32(attribs["CHANNELS"], 2);
        if (STRING::Contains(attribs["CHANNELS"], "/JOC"))
          rend.m_features |= REND_FEATURE_EC3_JOC;
      }
      rend.m_isDefault = attribs["DEFAULT"] == "YES";
      rend.m_isForced = attribs["FORCED"] == "YES";
      rend.m_characteristics = attribs["CHARACTERISTICS"];
      rend.m_uri = attribs["URI"];

      if (streamType == StreamType::AUDIO)
        pl.m_audioRenditions.emplace_back(rend);
      else if (streamType == StreamType::SUBTITLE)
        pl.m_subtitleRenditions.emplace_back(rend);
    }
    else if (tagName == "#EXT-X-STREAM-INF")
    {
      auto attribs = ParseTagAttributes(tagValue);

      if (!STRING::KeyExists(attribs, "BANDWIDTH"))
      {
        LOG::LogF(LOGERROR, "Skipped EXT-X-STREAM-INF due to to missing bandwidth attribute (%s)",
                  tagValue.c_str());
        continue;
      }

      std::string uri;
      // Try read on the next stream line, to get the playlist URL address
      if (STRING::GetLine(streamData, line) && !line.empty() && line.front() != '#')
        uri = line;
      else
      {
        LOG::Log(LOGDEBUG, "Skipped EXT-X-STREAM-INF tag due to missing uri (%s)",
                 tagValue.c_str());
        streamData.seekg(currentStreamPos); // rollback stream to previous line position
        continue;
      }

      Variant var;
      var.m_bandwidth = STRING::ToUint32(attribs["BANDWIDTH"]);
      var.m_codecs = attribs["CODECS"];
      var.m_resolution = attribs["RESOLUTION"];
      if (STRING::KeyExists(attribs, "FRAME-RATE"))
      {
        var.m_frameRate = STRING::ToFloat(attribs["FRAME-RATE"]);
        if (var.m_frameRate == 0)
          LOG::LogF(LOGWARNING, "Cannot get FRAME-RATE attribute");
      }
      var.m_groupIdAudio = attribs["AUDIO"];
      var.m_groupIdSubtitles = attribs["SUBTITLES"];
      var.m_videoRange = attribs["VIDEO-RANGE"];
      var.m_uri = uri;

      pl.m_variants.emplace_back(var);
    }
  }

  // Create Period / Adaptation sets / Representations

  std::unique_ptr<CPeriod> period = CPeriod::MakeUniquePtr();
  period->SetIndex(m_periodIndex++);
  // In case of missing EXT-X-PROGRAM-DATE-TIME set start period to 0
  period->SetStart(0);
  period->SetTimescale(TIMESCALE);

  for (Rendition& r : pl.m_audioRenditions)
  {
    r.m_variant = FindVariantByAudioGroupId(r.m_groupId, pl.m_variants);
  }
  // Sort to give priority to those have a referenced variant
  std::stable_sort(pl.m_audioRenditions.begin(), pl.m_audioRenditions.end(),
                   [](const Rendition& a, const Rendition& b)
                   { return a.m_variant != nullptr && b.m_variant == nullptr; });

  for (Rendition& r : pl.m_subtitleRenditions)
  {
    r.m_variant = FindVariantBySubtitleGroupId(r.m_groupId, pl.m_variants);
  }
  // Sort to give priority to those have a referenced variant
  std::stable_sort(pl.m_subtitleRenditions.begin(), pl.m_subtitleRenditions.end(),
                   [](const Rendition& a, const Rendition& b)
                   { return a.m_variant != nullptr && b.m_variant == nullptr; });

  std::unordered_set<std::string> collectedUris;

  // Add audio renditions
  for (const Rendition& r : pl.m_audioRenditions)
  {
    // There may be multiple renditions with the same uri but different GROUP-ID
    if (collectedUris.contains(r.m_uri))
      continue;

    auto newAdpSet = CAdaptationSet::MakeUniquePtr(period.get());
    auto newRepr = CRepresentation::MakeUniquePtr(newAdpSet.get());

    if (!ParseRenditon(r, newAdpSet, newRepr))
      continue;

    std::string codecStr;
    if (r.m_variant)
      codecStr = GetAudioCodec(r.m_variant->m_codecs);
    else
    {
      if (manifestCfg.hlsAddOrphansRenditions)
      {
        LOG::LogF(LOGDEBUG, "Add AUDIO type variant with orphan GROUP-ID: %s", r.m_groupId.c_str());
      }
      else
      {
        LOG::LogF(LOGWARNING, "Skipped AUDIO type variant with orphan GROUP-ID: %s",
                  r.m_groupId.c_str());
        continue;
      }
    }

    if (!r.m_uri.empty())
      collectedUris.insert(r.m_uri);

    if (codecStr.empty())
      codecStr = CODEC::FOURCC_MP4A; // Fallback

    newRepr->AddCodecs(codecStr);
    newAdpSet->AddCodecs(codecStr);

    if (r.m_uri.empty()) // EXT-X-MEDIA without URI (audio included to video)
    {
      newRepr->SetIsIncludedStream(true);
      period->m_includedStreamType |= 1U << static_cast<int>(StreamType::AUDIO);
    }
    // Ensure that we dont have already an existing adaptation set with same attributes,
    // usually should happens only when we have more EXT-X-MEDIA without URI (audio included to video)
    // and we need to keep just one
    CAdaptationSet* foundAdpSet =
        CAdaptationSet::FindMergeable(period->GetAdaptationSets(), newAdpSet.get());

    if (foundAdpSet)
    {
      if (newRepr->IsIncludedStream())
        continue; // Repr. with included audio already exists

      newRepr->SetParent(foundAdpSet);
      foundAdpSet->AddRepresentation(newRepr);
    }
    else
    {
      newAdpSet->AddRepresentation(newRepr);
      period->AddAdaptationSet(newAdpSet);
    }
  }

  // Add subtitles renditions
  collectedUris.clear();
  for (const Rendition& r : pl.m_subtitleRenditions)
  {
    // There may be multiple renditions with the same uri but different GROUP-ID
    if (collectedUris.contains(r.m_uri))
      continue;

    auto newAdpSet = CAdaptationSet::MakeUniquePtr(period.get());
    auto newRepr = CRepresentation::MakeUniquePtr(newAdpSet.get());

    if (!ParseRenditon(r, newAdpSet, newRepr))
      continue;

    std::string codecStr;
    if (r.m_variant)
      codecStr = GetSubtitleCodec(r.m_variant->m_codecs);
    else
    {
      if (manifestCfg.hlsAddOrphansRenditions)
      {
        LOG::LogF(LOGDEBUG, "Add SUBTITLE type variant with orphan GROUP-ID: %s",
                  r.m_groupId.c_str());
      }
      else
      {
        LOG::LogF(LOGWARNING, "Skipped SUBTITLE type variant with orphan GROUP-ID: %s",
                  r.m_groupId.c_str());
        continue;
      }
    }

    if (!r.m_uri.empty())
      collectedUris.insert(r.m_uri);

    if (codecStr.empty())
      codecStr = CODEC::FOURCC_WVTT; // WebVTT as default subtitle codec

    newRepr->AddCodecs(codecStr);
    newAdpSet->AddCodecs(codecStr);

    newAdpSet->AddRepresentation(newRepr);
    period->AddAdaptationSet(newAdpSet);
  }

  // Add variants
  collectedUris.clear();
  for (const Variant& var : pl.m_variants)
  {
    // There may be multiple variants with the same uri but different AUDIO group
    if (collectedUris.contains(var.m_uri))
      continue;

    if (var.m_bandwidth == 0)
      LOG::LogF(LOGWARNING, "Variant with malformed bandwidth attribute");

    // Try determine the type of stream from codecs
    StreamType streamType = StreamType::NOTYPE;
    std::string codecVideo;
    std::string codecAudio;

    if (!var.m_codecs.empty())
    {
      codecVideo = GetVideoCodec(var.m_codecs);
      codecAudio = GetAudioCodec(var.m_codecs);

      if (!codecVideo.empty()) // Audio/Video stream
        streamType = StreamType::VIDEO;
      else if (!codecAudio.empty()) // Audio only stream
        streamType = StreamType::AUDIO;
    }
    else
    {
      if (var.m_resolution.empty() && var.m_groupIdSubtitles.empty())
      {
        LOG::LogF(LOGDEBUG, "The EXT-X-STREAM-INF variant does not have enough info to "
                            "determine the stream type, will be set as video");
      }
      // We always assume as video type
      streamType = StreamType::VIDEO;
      codecVideo = CODEC::FOURCC_H264;
      if (codecAudio.empty())
        codecAudio = CODEC::FOURCC_MP4A;
    }

    if (streamType == StreamType::AUDIO) // Audio only variant
    {
      auto newAdpSet = CAdaptationSet::MakeUniquePtr(period.get());
      auto newRepr = CRepresentation::MakeUniquePtr(newAdpSet.get());
      // Initialize a rendition with generic info
      Rendition r;
      r.m_channels = 2;
      r.m_language = LANG_CODE::UNDETERMINED;
      r.m_type = "AUDIO";

      if (!var.m_groupIdAudio.empty())
      {
        // Get info from the specified group id rendition
        const Rendition* rFound = FindRenditionByGroupId(var.m_groupIdAudio, pl.m_audioRenditions);
        if (rFound)
          r = *rFound;
        else
          LOG::LogF(LOGWARNING, "Undefined GROUP-ID \"%s\" in EXT-X-STREAM-INF variant",
                    var.m_groupIdAudio.c_str());
      }

      r.m_uri = var.m_uri;

      if (!ParseRenditon(r, newAdpSet, newRepr))
        continue;

      collectedUris.insert(var.m_uri);

      newAdpSet->AddCodecs(codecAudio);
      newRepr->AddCodecs(codecAudio);
      newRepr->SetBandwidth(var.m_bandwidth);

      // Check if it is mergeable with an existing adp set
      CAdaptationSet* foundAdpSet =
          CAdaptationSet::FindMergeable(period->GetAdaptationSets(), newAdpSet.get());
      if (foundAdpSet)
      {
        newRepr->SetParent(foundAdpSet);
        foundAdpSet->AddRepresentation(newRepr);
      }
      else
      {
        newAdpSet->AddRepresentation(newRepr);
        period->AddAdaptationSet(newAdpSet);
      }
    }
    else if (streamType == StreamType::VIDEO) // Video variant
    {
      if (var.m_groupIdAudio.empty())
      {
        // No audio group specified, we assume audio is included to video stream
        period->m_includedStreamType |= 1U << static_cast<int>(StreamType::AUDIO);
        AddIncludedAudioStream(period, codecAudio);
      }

      // We group all video representations by codec fourcc (and TRC) similar to the DASH specs
      std::string codecFourcc = codecVideo.substr(0, codecVideo.find('.'));

      // Determinate the TRC
      ColorTRC colorTRC = ColorTRC::NONE;
      if (var.m_videoRange == "PQ")
        colorTRC = ColorTRC::SMPTE2084;
      else if (var.m_videoRange == "HLG")
        colorTRC = ColorTRC::ARIB_STD_B67;

      // Find existing adaptation set with same codec fourcc ...
      CAdaptationSet* adpSet = CAdaptationSet::FindByCodec(period->GetAdaptationSets(), codecFourcc, colorTRC);
      if (!adpSet) // ... or create a new one
      {
        auto newAdpSet = CAdaptationSet::MakeUniquePtr(period.get());
        newAdpSet->SetStreamType(streamType);
        newAdpSet->AddCodecs(codecFourcc);
        newAdpSet->SetColorTRC(colorTRC);
        adpSet = newAdpSet.get();
        period->AddAdaptationSet(newAdpSet);
      }

      auto repr = CRepresentation::MakeUniquePtr(adpSet);
      repr->SetTimescale(TIMESCALE);
      repr->AddCodecs(codecVideo);
      repr->SetBandwidth(var.m_bandwidth);

      if (!var.m_resolution.empty())
      {
        int resWidth{0};
        int resHeight{0};
        ParseResolution(resWidth, resHeight, var.m_resolution);
        repr->SetResWidth(resWidth);
        repr->SetResHeight(resHeight);
      }
      if (var.m_frameRate != 0)
      {
        repr->SetFrameRate(static_cast<uint32_t>(var.m_frameRate * 1000));
        repr->SetFrameRateScale(1000);
      }

      repr->SetScaling();

      collectedUris.insert(var.m_uri);

      std::string uri = var.m_uri;
      if (URL::IsUrlRelative(uri))
        uri = URL::Join(base_url_, uri);

      repr->SetSourceUrl(uri);
      adpSet->AddRepresentation(repr);
    }
    else
    {
      LOG::LogF(LOGWARNING, "Cannot add EXT-X-STREAM-INF variant due to unhandled data");
    }
  }

  m_periods.push_back(std::move(period));
  return true;
}

void adaptive::CHLSTree::SaveManifest(PLAYLIST::CAdaptationSet* adpSet,
                                      const std::string& data,
                                      std::string_view info)
{
  if (m_pathSaveManifest.empty())
    return;

  std::string fileNameSuffix = "master";
  if (adpSet)
  {
    fileNameSuffix = "child-";
    fileNameSuffix += StreamTypeToString(adpSet->GetStreamType());
  }

  AdaptiveTree::SaveManifest(fileNameSuffix, data, info);
}

void adaptive::CHLSTree::AddIncludedAudioStream(std::unique_ptr<PLAYLIST::CPeriod>& period, std::string codec)
{
  auto newAdpSet = CAdaptationSet::MakeUniquePtr(period.get());
  newAdpSet->SetStreamType(StreamType::AUDIO);
  newAdpSet->SetContainerType(ContainerType::MP4);
  newAdpSet->SetLanguage(LANG_CODE::UNDETERMINED);

  auto repr = CRepresentation::MakeUniquePtr(newAdpSet.get());
  repr->SetTimescale(TIMESCALE);

  repr->AddCodecs(codec);
  repr->SetAudioChannels(2);
  repr->SetIsIncludedStream(true);

  repr->SetScaling();

  newAdpSet->AddCodecs(repr->GetCodecs());
  newAdpSet->AddRepresentation(repr);

  // Ensure that we dont have already an existing adaptation set with same attributes,
  // usually should happens when we have more EXT-X-STREAM-INF with audio included to video
  // and we need to keep just one
  CAdaptationSet* foundAdpSet =
      CAdaptationSet::FindMergeable(period->GetAdaptationSets(), newAdpSet.get());

  if (foundAdpSet && foundAdpSet->GetRepresentations().size() == 1)
  {
    if (foundAdpSet->GetRepresentations()[0]->IsIncludedStream())
      return; // Repr. with included audio already exists
  }
  period->AddAdaptationSet(newAdpSet);
}

PLAYLIST::CPeriod* adaptive::CHLSTree::FindDiscontinuityPeriod(const uint32_t seqNumber)
{
  for (auto& period : m_periods)
  {
    if (period->GetSequence() == seqNumber)
      return period.get();
  }
  return nullptr;
}

const adaptive::CHLSTree::Variant* adaptive::CHLSTree::FindVariantByAudioGroupId(
    std::string groupId, std::vector<Variant>& variants) const
{
  auto itVar =
      std::find_if(variants.cbegin(), variants.cend(),
                   [&groupId](const Variant& item) { return item.m_groupIdAudio == groupId; });
  if (itVar != variants.cend())
    return &(*itVar);

  return nullptr;
}

const adaptive::CHLSTree::Variant* adaptive::CHLSTree::FindVariantBySubtitleGroupId(
    std::string groupId, std::vector<Variant>& variants) const
{
  auto itVar =
      std::find_if(variants.cbegin(), variants.cend(),
                   [&groupId](const Variant& item) { return item.m_groupIdSubtitles == groupId; });
  if (itVar != variants.cend())
    return &(*itVar);

  return nullptr;
}

const adaptive::CHLSTree::Rendition* adaptive::CHLSTree::FindRenditionByGroupId(
    std::string groupId, std::vector<adaptive::CHLSTree::Rendition>& renditions) const
{
  auto itRend =
      std::find_if(renditions.cbegin(), renditions.cend(),
                   [&groupId](const Rendition& item) { return item.m_groupId == groupId; });
  if (itRend != renditions.cend())
    return &(*itRend);

  return nullptr;
}
