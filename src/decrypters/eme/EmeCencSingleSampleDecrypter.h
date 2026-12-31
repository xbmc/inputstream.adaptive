/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "common/AdaptiveDecrypter.h"
#include "decrypters/DrmEngineDefines.h"

#include <atomic>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <kodi/platform/wasm/Eme.h>

/*!
 * \brief A key session of the browser. It does not decrypt: every sample leaves with its
 * encryption info in front, for Kodi to hand to the browser.
 */
class CEmeCencSingleSampleDecrypter : public Adaptive_CencSingleSampleDecrypter
{
public:
  CEmeCencSingleSampleDecrypter(const DRM::Config& config,
                                const std::vector<uint8_t>& defaultKeyId,
                                CryptoMode cryptoMode);
  ~CEmeCencSingleSampleDecrypter() override;

  SResult CreateSession(const std::vector<uint8_t>& pssh,
                        std::string_view licenseUrl,
                        bool skipSessionMessage) override;
  std::string GetSessionId() override { return m_sessionId; }
  const std::vector<uint8_t>& GetChallengeData() const { return m_challenge; }
  //! \return true also for a key that the browser has but does not let play.
  bool HasKeyId(const std::vector<uint8_t>& keyId);
  void GetCapabilities(const std::vector<uint8_t>& keyId, DRM::Capabilities& caps);
  //! Carries what the session asks after it got its keys to the licence server.
  void AnswerMessages();

  void AddKeyId(const std::vector<uint8_t>& keyId) override {}
  void SetDefaultKeyId(const std::vector<uint8_t>& keyId) override {}
  AP4_UI32 AddPool() override;
  void RemovePool(AP4_UI32 poolId) override;
  AP4_Result SetFragmentInfo(AP4_UI32 poolId,
                             const std::vector<uint8_t>& keyId,
                             const AP4_UI08 nalLengthSize,
                             const std::vector<uint8_t>& annexbSpsPps,
                             DRM::Capabilities caps,
                             CryptoInfo cryptoInfo) override;
  AP4_Result DecryptSampleData(AP4_UI32 poolId,
                               AP4_DataBuffer& dataIn,
                               AP4_DataBuffer& dataOut,
                               const AP4_UI08* iv,
                               unsigned int subsampleCount,
                               const AP4_UI16* bytesOfCleartextData,
                               const AP4_UI32* bytesOfEncryptedData,
                               DRM::DRMMediaType streamType) override;

private:
  //! \return 1 with the next message, 0 if there is none, -1 on a failed session.
  int NextMessage(std::vector<uint8_t>& message);
  //! \return false on a failed session or when no message came in time.
  bool ReadMessage(std::vector<uint8_t>& message);
  /*!
   * \brief Wait for what follows a licence.
   * \return 1 the session has keys, 0 it has another message for the server (in
   * \p message), -1 it failed or nothing came in time.
   */
  int WaitForKeys(std::vector<uint8_t>& message);
  bool RequestLicense(const std::vector<uint8_t>& challenge, std::vector<uint8_t>& response);

  kodi::platform::CInterfaceWasmEme m_eme;
  DRM::Config m_config;
  std::vector<uint8_t> m_defaultKeyId;
  CryptoMode m_cryptoMode;
  std::vector<uint8_t> m_pssh;
  std::vector<uint8_t> m_challenge;
  std::string m_licenseUrl;
  int m_handle{0};
  std::string m_sessionId;
  std::atomic<bool> m_hasKeys{false};
  // Limits that came with the licence, as in DRM::Capabilities.
  std::atomic<uint16_t> m_hdcpVersion{DRM::HDCP_V_MAX};
  std::atomic<int> m_hdcpLimit{0};
  //! The key ID of the fragment each pool reads.
  std::map<AP4_UI32, std::vector<uint8_t>> m_pool;
  AP4_UI32 m_nextPoolId{0};
};
