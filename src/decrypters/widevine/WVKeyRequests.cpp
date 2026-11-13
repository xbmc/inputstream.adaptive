/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "WVKeyRequests.h"

#include "decrypters/Helpers.h"
#include "utils/StringUtils.h"
#include "utils/log.h"

#include <algorithm>

using namespace UTILS;

namespace
{
// Attempts of a license request, then it is given up
constexpr int MAX_ATTEMPTS = 3;
// Pause before retrying a failed request, multiplied by the attempt number
constexpr std::chrono::seconds RETRY_DELAY{1};
// When the key is still missing, the request can be made again after this time
constexpr std::chrono::seconds REQUEST_AGAIN_DELAY{30};
// Number of PSSH kept, to not request them again
constexpr size_t MAX_ENTRIES = 8;
// Max KIDs kept in each list
constexpr size_t MAX_KIDS = 16;

bool Contains(const std::vector<CWVKeyRequests::KeyId>& kids, const CWVKeyRequests::KeyId& kid)
{
  return std::find(kids.cbegin(), kids.cend(), kid) != kids.cend();
}

void AddKid(std::vector<CWVKeyRequests::KeyId>& kids, const CWVKeyRequests::KeyId& kid)
{
  if (Contains(kids, kid))
    return;
  if (kids.size() >= MAX_KIDS)
    kids.erase(kids.begin());
  kids.emplace_back(kid);
}
} // unnamed namespace

bool CWVKeyRequests::IsKeyUsable(const KeyId& keyId) const
{
  return m_getKeyStatus(keyId) == DRM::KeyStatus::USABLE;
}

bool CWVKeyRequests::IsKeyGranted(const KeyId& keyId) const
{
  return DRM::IsKeyGranted(m_getKeyStatus(keyId));
}

bool CWVKeyRequests::AddFragment(const KeyId& keyId,
                                 bool isSeigKid,
                                 const std::vector<std::vector<uint8_t>>& psshList,
                                 TimePoint now)
{
  if (keyId.empty())
    return false;

  struct Pssh
  {
    const std::vector<uint8_t>* data{nullptr};
    std::vector<KeyId> keyIds;
  };
  std::vector<Pssh> psshs;
  bool hasCryptoPeriodIndex{false};
  bool isKeyListed{false}; // One of the PSSH has the KID of the fragment
  for (const std::vector<uint8_t>& psshData : psshList)
  {
    std::vector<KeyId> keyIds;
    bool hasIndex{false};
    DRM::ParseWidevinePssh(psshData, keyIds, &hasIndex);
    hasCryptoPeriodIndex |= hasIndex;
    // The license with the key of the fragment is requested first
    const bool hasKeyId = Contains(keyIds, keyId);
    isKeyListed |= hasKeyId;
    psshs.insert(hasKeyId ? psshs.begin() : psshs.end(), Pssh{&psshData, std::move(keyIds)});
  }

  // Streams without key rotation can also have SEIG boxes and PSSH boxes in the media segments,
  // their license must not be requested again. The default KID can differ from the one of a
  // shared decrypter also without key rotation (e.g. audio and video with their own keys),
  // so only a SEIG KID can start it. Once seen, the rotation is kept: a seek can go back
  // to a crypto period that uses the default KID
  if (!m_isKeyRotation && isSeigKid)
  {
    m_isKeyRotation =
        hasCryptoPeriodIndex || DRM::IsAllZeroKey(m_defaultKeyId) || keyId != m_defaultKeyId;
  }
  if (!m_isKeyRotation)
    return false;

  // Without a default KID the initial license was requested for the first fragment
  for (Entry& entry : m_entries)
  {
    if (entry.isInitial)
      AddKid(entry.requestedKeyIds, keyId);
    entry.isInitial = false;
  }

  if (psshs.empty())
  {
    if (!IsKeyUsable(keyId) && !Contains(m_noPsshWarnedKids, keyId))
    {
      AddKid(m_noPsshWarnedKids, keyId);
      LOG::LogF(LOGWARNING,
                "No Widevine PSSH in the media segment, the license of KID %s cannot be requested",
                STRING::ToHexadecimal(keyId).c_str());
    }
    return false;
  }

  bool isAdded{false};
  for (const Pssh& pssh : psshs)
  {
    // Any key not granted yet is requested, not only the one of the fragment: the license
    // can bring the key of the next crypto period before it starts
    const bool hasMissingKey = std::any_of(pssh.keyIds.cbegin(), pssh.keyIds.cend(),
                                           [this](const KeyId& id) { return !IsKeyGranted(id); });
    // When no PSSH has the KID of the fragment, its key can be in the license of any of them
    const bool isForKeyId = !isKeyListed || Contains(pssh.keyIds, keyId);
    if (!hasMissingKey && (isKeyListed || IsKeyGranted(keyId)))
      continue;

    Request request;
    request.psshData = *pssh.data;
    request.fragmentKeyId = keyId;
    if (isForKeyId && !IsKeyGranted(keyId))
    {
      request.keyId = keyId;
      request.isKeyExpected = isKeyListed || psshs.size() == 1;
    }
    else
    {
      // Early request, the license server can need the KID of the key that is missing.
      // The license could not have it yet
      request.keyId = *std::find_if(pssh.keyIds.cbegin(), pssh.keyIds.cend(),
                                    [this](const KeyId& id) { return !IsKeyGranted(id); });
    }
    isAdded |= AddPssh(request, pssh.keyIds, isForKeyId, now);
  }
  return isAdded;
}

bool CWVKeyRequests::AddPssh(const Request& request,
                             const std::vector<KeyId>& psshKeyIds,
                             bool isForKeyId,
                             TimePoint now)
{
  auto entry = FindEntry(request.psshData);
  if (entry != m_entries.end())
  {
    if (entry->IsPending())
    {
      // One license can carry the keys of several KIDs (e.g. of the tracks that share
      // the decrypter), the readers of all of them wait for it
      if (isForKeyId)
        AddKid(entry->keyIds, request.fragmentKeyId);
      return false;
    }

    // A license already requested is requested again only for a missing key of the fragment.
    // At once if no request was started for this key (e.g. an early request, made while
    // the previous key was in use), otherwise after a while
    if (!isForKeyId || IsKeyGranted(request.fragmentKeyId))
      return false;
    if (Contains(entry->requestedKeyIds, request.fragmentKeyId) && now < entry->notBefore)
      return false;

    LOG::LogF(LOGDEBUG, "Requesting again the license for KID %s",
              STRING::ToHexadecimal(request.keyId).c_str());
  }
  else
  {
    entry = m_entries.insert(m_entries.end(), Entry{});
  }

  entry->request = request;
  entry->psshKeyIds = psshKeyIds;
  entry->state = State::QUEUED;
  entry->notBefore = now;
  if (isForKeyId)
  {
    AddKid(entry->keyIds, request.fragmentKeyId);
    AddKid(entry->requestedKeyIds, request.fragmentKeyId);
  }

  DropOldEntries();
  return true;
}

std::optional<CWVKeyRequests::Request> CWVKeyRequests::TakeRequest(TimePoint now)
{
  // A retry waits for its time without delaying the other requests
  for (Entry& entry : m_entries)
  {
    if (entry.state == State::QUEUED && entry.notBefore <= now)
    {
      entry.state = State::RUNNING;
      ++entry.request.attempt;
      return entry.request;
    }
  }
  return std::nullopt;
}

std::optional<CWVKeyRequests::TimePoint> CWVKeyRequests::GetNextRequestTime() const
{
  std::optional<TimePoint> time;
  for (const Entry& entry : m_entries)
  {
    if (entry.state == State::QUEUED && (!time.has_value() || entry.notBefore < *time))
      time = entry.notBefore;
  }
  return time;
}

void CWVKeyRequests::FinishRequest(const std::vector<uint8_t>& psshData,
                                   bool isSuccess,
                                   TimePoint now)
{
  auto entry = FindEntry(psshData);
  if (entry == m_entries.end() || entry->state != State::RUNNING)
    return;

  Request& request = entry->request;
  if (!isSuccess && request.attempt < MAX_ATTEMPTS)
  {
    // The KIDs stay pending, the readers keep waiting for their keys
    entry->state = State::QUEUED;
    entry->notBefore = now + RETRY_DELAY * request.attempt;
    return;
  }

  // A fragment has joined the request in progress (e.g. an early request, when the next crypto
  // period starts), but the license does not have its key. Request it now, once: the reader
  // is waiting, and the next fragment that could request it comes after all the samples of this
  auto joinedKeyId = entry->keyIds.cend();
  if (isSuccess)
  {
    joinedKeyId = std::find_if(entry->keyIds.cbegin(), entry->keyIds.cend(),
                               [&](const KeyId& id)
                               {
                                 return !IsKeyGranted(id) && Contains(entry->psshKeyIds, id) &&
                                        !Contains(entry->requestedKeyIds, id);
                               });
  }

  if (joinedKeyId != entry->keyIds.cend())
  {
    request.keyId = *joinedKeyId;
    request.fragmentKeyId = *joinedKeyId;
    request.isKeyExpected = true;
    request.attempt = 0;
    AddKid(entry->requestedKeyIds, *joinedKeyId);
    entry->state = State::QUEUED;
    entry->notBefore = now;
  }
  else
  {
    if (!isSuccess)
    {
      LOG::LogF(LOGWARNING, "License request for KID %s given up after %d attempts",
                STRING::ToHexadecimal(request.keyId).c_str(), request.attempt);
    }
    EndRequest(*entry, now);
  }
  OnKeysChanged();
  DropOldEntries();
}

void CWVKeyRequests::CancelRequests(TimePoint now)
{
  for (Entry& entry : m_entries)
  {
    if (entry.IsPending())
      EndRequest(entry, now);
  }
  OnKeysChanged();
}

void CWVKeyRequests::SetInitialPssh(const std::vector<uint8_t>& psshData, TimePoint now)
{
  Entry entry;
  entry.request.psshData = psshData;
  if (m_defaultKeyId.empty() || DRM::IsAllZeroKey(m_defaultKeyId))
    entry.isInitial = true;
  else
    AddKid(entry.requestedKeyIds, m_defaultKeyId);
  EndRequest(entry, now);
  m_entries.emplace_back(std::move(entry));
}

void CWVKeyRequests::ForgetPssh(const std::vector<uint8_t>& psshData)
{
  auto entry = FindEntry(psshData);
  if (entry != m_entries.end() && !entry->IsPending())
    m_entries.erase(entry);
}

bool CWVKeyRequests::IsKeyPending(const KeyId& keyId) const
{
  // The CDM reports when the key becomes usable
  if (m_isKeyRotation && m_getKeyStatus(keyId) == DRM::KeyStatus::USABLE_IN_FUTURE)
    return true;

  return std::any_of(m_entries.cbegin(), m_entries.cend(),
                     [&keyId](const Entry& entry)
                     {
                       return entry.IsPending() && (Contains(entry.keyIds, keyId) ||
                                                    Contains(entry.psshKeyIds, keyId));
                     });
}

std::shared_future<void> CWVKeyRequests::GetPendingKey(const KeyId& keyId)
{
  if (IsKeyUsable(keyId) || !IsKeyPending(keyId))
    return {};

  auto wait = std::find_if(m_keyWaits.begin(), m_keyWaits.end(),
                           [&keyId](const KeyWait& item) { return item.keyId == keyId; });
  if (wait == m_keyWaits.end())
  {
    KeyWait newWait;
    newWait.keyId = keyId;
    newWait.future = newWait.promise.get_future().share();
    wait = m_keyWaits.insert(m_keyWaits.end(), std::move(newWait));
  }
  return wait->future;
}

void CWVKeyRequests::OnKeysChanged()
{
  for (auto wait = m_keyWaits.begin(); wait != m_keyWaits.end();)
  {
    if (IsKeyUsable(wait->keyId) || !IsKeyPending(wait->keyId))
    {
      wait->promise.set_value();
      wait = m_keyWaits.erase(wait);
    }
    else
      ++wait;
  }
}

void CWVKeyRequests::EndRequest(Entry& entry, TimePoint now)
{
  entry.state = State::ENDED;
  entry.notBefore = now + REQUEST_AGAIN_DELAY;
}

std::deque<CWVKeyRequests::Entry>::iterator CWVKeyRequests::FindEntry(
    const std::vector<uint8_t>& psshData)
{
  return std::find_if(m_entries.begin(), m_entries.end(), [&psshData](const Entry& entry)
                      { return entry.request.psshData == psshData; });
}

void CWVKeyRequests::DropOldEntries()
{
  while (m_entries.size() > MAX_ENTRIES)
  {
    auto oldest = std::find_if(m_entries.begin(), m_entries.end(),
                               [](const Entry& entry) { return !entry.IsPending(); });
    if (oldest == m_entries.end())
      break;
    m_entries.erase(oldest);
  }
}
