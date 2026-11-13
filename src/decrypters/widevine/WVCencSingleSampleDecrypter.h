/*
 *  Copyright (C) 2023 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "WVKeyRequests.h"
#include "cdm/media/cdm/api/content_decryption_module.h"
#include "common/AdaptiveCencSampleDecrypter.h"
#include "decrypters/HelperWv.h"
#include "decrypters/IDecrypter.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <future>
#include <list>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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
  AP4_DataBuffer GetChallengeData();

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

  void OnFragmentDrmInfo(const std::vector<uint8_t>& keyId,
                         bool isSeigKid,
                         const std::vector<std::vector<uint8_t>>& psshList) override;
  std::shared_future<void> GetPendingKey(const std::vector<uint8_t>& keyId) override;

  // IWVObserver interface
  void OnNotify(const CdmMessage& message) override;
  void OnKeyStatusChangeNotify(const std::string& sessionId,
                               const std::vector<DRM::KeyInfo>& keysInfo) override;

private:
  // A session of the CDM with the keys of its license
  struct CdmSession
  {
    std::string id;
    std::vector<uint8_t> pssh; // The PSSH box used to open it
    std::vector<uint8_t> keyId; // KID the license is requested for, used by the license wrapper
    std::vector<uint8_t> challenge; // Message to be sent to the license server, empty if none
    std::vector<DRM::KeyInfo> keys;
  };
  using SessionPtr = std::shared_ptr<CdmSession>;

  /*!
   * \brief Open a CDM session. It is set as m_openingSession, to get its messages and keys,
   *        the caller must then add it to m_sessions or close it.
   * \param timeout[OPT] Max time to wait for the CDM
   * \return The session, nullptr if failed
   */
  SessionPtr OpenSession(const std::vector<uint8_t>& pssh,
                         const std::vector<uint8_t>& keyId,
                         std::optional<std::chrono::seconds> timeout);
  void CloseSession(const SessionPtr& session);
  SessionPtr GetCurrentSession();
  void CheckLicenseRenewal();
  bool SendSessionMessage(const SessionPtr& session);
  bool HasChallenge(const SessionPtr& session);

  // In-band key rotation, the license requests are made on a worker thread
  bool StartRenewalThreadLocked();
  void RenewalThreadLoop();
  bool RenewSession(const CWVKeyRequests::Request& request);

  // The "Locked" methods require m_stateLock
  SessionPtr FindSessionLocked(const std::string& sessionId) const;
  DRM::KeyStatus GetKeyStatusLocked(const std::vector<uint8_t>& keyId) const;
  bool IsRenewedLocked(const CdmSession& session, const CWVKeyRequests::Request& request) const;

  IWVCdmAdapter<media::CdmAdapter>* m_cdmAdapter;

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

  bool m_isDrained;

  std::list<media::CdmVideoFrame> m_videoFrames;

  // Serializes the license requests, the decrypter is shared by the audio and video streams
  std::mutex m_sessionActionLock;

  // Guards the members below, the data of the sessions and the HDCP limits. They are used by
  // the CDM callbacks, the demux and decoding threads and the renewal worker. Never held while
  // calling the CDM, that runs the callbacks synchronously.
  // It can be taken while holding m_sessionActionLock, never the opposite
  std::mutex m_stateLock;
  std::vector<uint8_t> m_defaultKeyId;
  // From the oldest to the newest, the last one is the current one. The replaced sessions are
  // kept open for a while, the buffered samples can still need their keys
  std::deque<SessionPtr> m_sessions;
  SessionPtr m_openingSession; // Without a license yet, the current session stays in use
  // The CDM sends the message of a new session before its ID is known, and the CDM adapter
  // sends the messages of all the sessions to all the decrypters: kept until the ID is known
  bool m_isOpeningSession{false};
  std::vector<std::pair<std::string, std::vector<uint8_t>>> m_openingMessages;
  CWVKeyRequests m_keyRequests;
  std::condition_variable m_requestsCv; // New request, or stop
  std::atomic<bool> m_isStopping{false};
  std::thread m_renewalThread;

  CryptoMode m_EncryptionMode;

  std::optional<cdm::VideoDecoderConfig_3> m_currentVideoDecConfig;
  std::atomic<bool> m_isTestingCapabilities{false};
};
