/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "decrypters/HelperWv.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <future>
#include <optional>
#include <vector>

/*!
 * \brief In-band key rotation: decides which PSSH of the media segments need a license
 *        request, and tells when a key that is being requested can be waited for.
 *        It makes no requests on its own, and it is not thread safe: the owner guards it.
 */
class ATTR_DLL_LOCAL CWVKeyRequests
{
public:
  using KeyId = std::vector<uint8_t>;
  using TimePoint = std::chrono::steady_clock::time_point;
  // Get the current status of a key, UNKNOWN if there is no such key
  using KeyStatusFunc = std::function<DRM::KeyStatus(const KeyId& keyId)>;

  struct Request
  {
    std::vector<uint8_t> psshData;
    KeyId keyId; // KID to request the license for, on an early request not the one in use
    KeyId fragmentKeyId; // KID of the fragment, its key is in use
    bool isKeyExpected{false}; // The license must have the key of keyId
    int attempt{0}; // Starts from 1
  };

  CWVKeyRequests(const KeyId& defaultKeyId, KeyStatusFunc getKeyStatus)
    : m_defaultKeyId(defaultKeyId), m_getKeyStatus(std::move(getKeyStatus))
  {
  }

  void SetDefaultKeyId(const KeyId& keyId) { m_defaultKeyId = keyId; }

  /*!
   * \brief Queue the license requests needed by a fragment. Does nothing for the streams
   *        without key rotation.
   * \param keyId The KID of the fragment
   * \param isSeigKid True if the KID is from the SEIG sample group, only such a KID can tell
   *                  that the stream has key rotation
   * \param psshList The data of the Widevine PSSH boxes of the media segment
   * \param now The current time
   * \return True if a request has been queued
   */
  bool AddFragment(const KeyId& keyId,
                   bool isSeigKid,
                   const std::vector<std::vector<uint8_t>>& psshList,
                   TimePoint now);

  // \brief Take the next request to be made. To be followed by FinishRequest
  std::optional<Request> TakeRequest(TimePoint now);

  // \brief When TakeRequest will have a request, not set if there are none
  std::optional<TimePoint> GetNextRequestTime() const;

  // \brief Set the result of a request, a failed one is queued again for a few times
  void FinishRequest(const std::vector<uint8_t>& psshData, bool isSuccess, TimePoint now);

  // \brief Drop all the requests, nobody is going to make them
  void CancelRequests(TimePoint now);

  // \brief The first license is requested by who opens the session, do not request it again
  void SetInitialPssh(const std::vector<uint8_t>& psshData, TimePoint now);

  // \brief The session of the PSSH has been closed, its license can be requested again
  void ForgetPssh(const std::vector<uint8_t>& psshData);

  // \brief Check if a license that can have the key is being requested, or if the key
  //        has been received but cannot be used yet
  bool IsKeyPending(const KeyId& keyId) const;

  /*!
   * \brief Get a future to wait for a key that is being requested.
   * \return The future, ready when the key is usable or when its requests have ended.
   *         Not valid when there is nothing to wait for.
   */
  std::shared_future<void> GetPendingKey(const KeyId& keyId);

  // \brief To be called when the status of the keys changes
  void OnKeysChanged();

private:
  enum class State
  {
    QUEUED,
    RUNNING,
    ENDED, // With or without success
  };
  struct Entry
  {
    Request request;
    State state{State::QUEUED};
    // When the request can be made, or made again if it has ended
    TimePoint notBefore;
    // KIDs of the fragments that have needed this license
    std::vector<KeyId> keyIds;
    // Those that have started a request, the others have only joined one already in progress
    std::vector<KeyId> requestedKeyIds;
    // KIDs listed by the PSSH, a fragment can need them later without repeating the PSSH
    std::vector<KeyId> psshKeyIds;
    // The initial license, when the KID it was requested for is not known yet
    bool isInitial{false};

    bool IsPending() const { return state != State::ENDED; }
  };
  struct KeyWait
  {
    KeyId keyId;
    std::promise<void> promise;
    std::shared_future<void> future;
  };

  bool IsKeyUsable(const KeyId& keyId) const;
  bool IsKeyGranted(const KeyId& keyId) const;
  bool AddPssh(const Request& request,
               const std::vector<KeyId>& psshKeyIds,
               bool isForKeyId,
               TimePoint now);
  void EndRequest(Entry& entry, TimePoint now);
  std::deque<Entry>::iterator FindEntry(const std::vector<uint8_t>& psshData);
  void DropOldEntries();

  KeyId m_defaultKeyId;
  KeyStatusFunc m_getKeyStatus;
  bool m_isKeyRotation{false};
  std::deque<Entry> m_entries; // Requests to make and made, from the oldest
  std::vector<KeyWait> m_keyWaits;
  std::vector<KeyId> m_noPsshWarnedKids;
};
