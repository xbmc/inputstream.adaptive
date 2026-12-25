/*
 *  Copyright (C) 2023 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "common/AdaptiveCencSampleDecrypter.h"
#include "decrypters/HelperWv.h"
#include "decrypters/IDecrypter.h"

#include <atomic>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <string_view>

class CJNIMediaDrm;

class ATTR_DLL_LOCAL CWVCencSingleSampleDecrypterA : public Adaptive_CencSingleSampleDecrypter,
                                                     public IWVObserver
{
public:
  CWVCencSingleSampleDecrypterA(IWVCdmAdapter<CJNIMediaDrm>* cdmAdapter,
                                const std::vector<uint8_t>& defaultKeyId);
  virtual ~CWVCencSingleSampleDecrypterA();

  virtual SResult CreateSession(const std::vector<uint8_t>& pssh,
                                std::string_view licenseUrl,
                                bool skipSessionMessage) override;

  bool StartSession(bool skipSessionMessage) { return KeyUpdateRequest(true, skipSessionMessage); };

  virtual std::string GetSessionId() override;
  std::vector<uint8_t> GetChallengeData();

  bool HasKeyId(const std::vector<uint8_t>& keyid);

  virtual AP4_Result SetFragmentInfo(AP4_UI32 poolId,
                                     const std::vector<uint8_t>& keyId,
                                     const AP4_UI08 nalLengthSize,
                                     const std::vector<uint8_t>& annexbSpsPps,
                                     DRM::Capabilities caps,
                                     CryptoInfo cryptoInfo) override;
  virtual AP4_UI32 AddPool() override;
  virtual void RemovePool(AP4_UI32 poolId) override;

  virtual AP4_Result DecryptSampleData(
      AP4_UI32 poolId,
      AP4_DataBuffer& dataIn,
      AP4_DataBuffer& dataOut,

      // always 16 bytes
      const AP4_UI08* iv,

      // pass 0 for full decryption
      unsigned int subsampleCount,

      // array of <subsample_count> integers. NULL if subsample_count is 0
      const AP4_UI16* bytesOfCleartextData,

      // array of <subsample_count> integers. NULL if subsample_count is 0
      const AP4_UI32* bytesOfEncryptedData,
      DRM::DRMMediaType streamType) override;

  void GetCapabilities(const std::vector<uint8_t>& keyId, DRM::Capabilities& caps);

  void RequestNewKeys() { m_isKeyUpdateRequested = true; };

  std::string RequestKey(const std::vector<uint8_t>& keyId, AP4_ContainerAtom* moof) override;

  // IWVObserver interface
  void OnNotify(const CdmMessage& message) override;
  void OnKeyStatusChangeNotify(const std::string& sessionId,
                               const std::vector<DRM::KeyInfo>& keysInfo) override;

private:
  struct FINFO
  {
    std::vector<uint8_t> m_key;
    AP4_UI08 m_nalLengthSize;
    DRM::Capabilities capabilities;
    std::vector<uint8_t> m_annexbSpsPps;
  };
  
  struct SubsampleEntry
  {
    uint32_t clear_bytes;
    uint32_t cipher_bytes;
  };

  void CloseSession(const std::string& sessionId);
  bool ProvisionRequest();
  bool GetKeyRequest(std::vector<uint8_t>& keyRequestData);
  bool KeyUpdateRequest(bool waitForKeys, bool skipSessionMessage);
  bool SendSessionMessage(const std::vector<uint8_t>& challenge);
  AP4_Result ConvertToAnnexBandInject(AP4_DataBuffer& dataIn,
                                      AP4_DataBuffer& dataOut,
                                      unsigned int subsampleCount,
                                      FINFO& fragInfo,
                                      const AP4_UI08* iv,
                                      const AP4_UI16* bytesOfCleartextData,
                                      const AP4_UI32* bytesOfEncryptedData,
                                      bool convertAnnexB,
                                      std::vector<SubsampleEntry>& rebuiltSubs);

  IWVCdmAdapter<CJNIMediaDrm>* m_cdmAdapter;

  std::vector<uint8_t> m_pssh;
  std::vector<uint8_t> m_initialPssh;
  std::map<std::string, std::string> m_optParams;

  std::string m_sessionId;
  std::vector<char> m_sessionIdVec;
  // Sessions replaced by key rotation, kept open for the samples that are still buffered
  std::deque<std::string> m_oldSessions;
  std::mutex m_keyRequestMutex;
  std::mutex m_keysMutex; // Guards m_keys and m_sessionId, MediaDrm notifies from another thread
  std::chrono::steady_clock::time_point m_keyRequestTime; // Last license request of RequestKey
  std::vector<uint8_t> m_keyRequestData;
  std::vector<DRM::KeyInfo> m_keys;

  bool m_isProvisioningRequested;
  bool m_isKeyUpdateRequested;
  std::atomic<bool> m_isKeyStatusNotified{false};

  std::vector<uint8_t> m_defaultKeyId;

  std::vector<FINFO> m_fragmentPool;

  uint16_t m_hdcpVersion{DRM::HDCP_V_MAX};
  int m_hdcpLimit{0};
  int m_resolutionLimit{0};
};
