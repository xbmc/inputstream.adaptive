/*
 *  Copyright (C) 2023 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "cdm/media/cdm/api/content_decryption_module.h"
#include "common/AdaptiveCencSampleDecrypter.h"
#include "decrypters/HelperWv.h"
#include "decrypters/IDecrypter.h"

#include <list>
#include <map>
#include <mutex>
#include <optional>

namespace media
{
class CdmAdapter;
class CdmVideoFrame;
}

using namespace DRM;

class ATTR_DLL_LOCAL CWVCencSingleSampleDecrypter : public Adaptive_CencSingleSampleDecrypter,
                                                    public IWVObserver
{
public:
  CWVCencSingleSampleDecrypter(IWVCdmAdapter<media::CdmAdapter>* cdmAdapter,
                               const std::vector<uint8_t>& defaultKeyId,
                               CryptoMode cryptoMode);
  virtual ~CWVCencSingleSampleDecrypter();

  virtual SResult CreateSession(const std::vector<uint8_t>& pssh,
                                std::string_view licenseUrl,
                                bool skipSessionMessage) override;

  void GetCapabilities(const std::vector<uint8_t>& keyId,
                       Capabilities& caps,
                       DRMMediaType mediaType);
  virtual std::string GetSessionId() override;
  void CloseSessionId();
  AP4_DataBuffer GetChallengeData();

  void SetSession(const std::string sessionId, const uint8_t* data, const size_t dataSize);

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

  bool OpenVideoDecoder(const VIDEOCODEC_INITDATA* initData);
  VIDEOCODEC_RETVAL DecryptAndDecodeVideo(kodi::addon::CInstanceVideoCodec* codecInstance,
                                          const DEMUX_PACKET* sample);
  VIDEOCODEC_RETVAL VideoFrameDataToPicture(kodi::addon::CInstanceVideoCodec* codecInstance,
                                            VIDEOCODEC_PICTURE* picture);
  void ResetVideo();
  void SetDefaultKeyId(const std::vector<uint8_t>& keyId) override;
  void AddKeyId(const std::vector<uint8_t>& keyId) override;

  // IWVObserver interface
  void OnNotify(const CdmMessage& message) override;
  void OnKeyStatusChangeNotify(const std::string& sessionId,
                               const std::vector<DRM::KeyInfo>& keysInfo) override;

private:
  void CheckLicenseRenewal();
  bool SendSessionMessage();

  IWVCdmAdapter<media::CdmAdapter>* m_cdmAdapter;
  std::string m_strSession;
  std::vector<uint8_t> m_pssh;
  AP4_DataBuffer m_challenge;
  std::vector<uint8_t> m_defaultKeyId;
  std::vector<DRM::KeyInfo> m_keys;

  uint16_t m_hdcpVersion{DRM::HDCP_V_MAX};
  int m_hdcpLimit{0};
  int m_resolutionLimit{0};

  struct FINFO
  {
    std::vector<uint8_t> m_key;
    AP4_UI08 m_nalLengthSize{0};
    DRM::Capabilities capabilities;
    std::vector<uint8_t> m_annexbSpsPps;
    CryptoInfo m_cryptoInfo;
    // Working buffers of DecryptSampleData
    AP4_DataBuffer m_decryptIn;
    AP4_DataBuffer m_decryptOut;
  };

  // Get the data of a pool, nullptr if the pool id does not exist
  FINFO* GetPool(AP4_UI32 poolId);

  // The decrypter can be shared between streams, a stream can be opened (AddPool, GetCapabilities)
  // while the sample reader of another one is decrypting. Each pool is used by its owner only,
  // so the lock protects the container and not the data of the pool, whose address never changes.
  std::map<AP4_UI32, FINFO> m_fragmentPool;
  AP4_UI32 m_nextPoolId{0};
  std::mutex m_fragmentPoolLock;

  void LogDecryptError(const cdm::Status status, const std::vector<uint8_t>& keyId);
  void SetCdmSubsamples(const FINFO& fragInfo,
                        std::vector<cdm::SubsampleEntry>& subsamples,
                        bool isCbc);
  void RepackSubsampleData(const FINFO& fragInfo,
                           AP4_DataBuffer& dataIn,
                           AP4_DataBuffer& dataOut,
                           size_t& startPos,
                           size_t& cipherPos,
                           const size_t subsamplePos,
                           const AP4_UI16* bytesOfCleartextData,
                           const AP4_UI32* bytesOfEncryptedData);
  void UnpackSubsampleData(FINFO& fragInfo,
                           AP4_DataBuffer& dataIn,
                           size_t& startPos,
                           const size_t subsamplePos,
                           const AP4_UI16* bytesOfCleartextData,
                           const AP4_UI32* bytesOfEncryptedData);
  void SetInput(cdm::InputBuffer_2& cdmInputBuffer,
                const AP4_DataBuffer& inputData,
                const unsigned int subsampleCount,
                const uint8_t* iv,
                const FINFO& fragInfo,
                const std::vector<cdm::SubsampleEntry>& subsamples);
  AP4_Result ConvertToAnnexBandInject(AP4_DataBuffer& dataIn,
                                      AP4_DataBuffer& dataOut,
                                      unsigned int subsampleCount,
                                      FINFO& fragInfo,
                                      const AP4_UI08* iv,
                                      const AP4_UI16* bytesOfCleartextData,
                                      const AP4_UI32* bytesOfEncryptedData,
                                      bool convertAnnexB,
                                      std::vector<cdm::SubsampleEntry>& rebuiltSubs);

  uint32_t m_promiseId;
  bool m_isDrained;

  std::list<media::CdmVideoFrame> m_videoFrames;
  std::mutex m_renewalLock;
  CryptoMode m_EncryptionMode;

  std::optional<cdm::VideoDecoderConfig_3> m_currentVideoDecConfig;
  bool m_isTestingCapabilities{false};
};
