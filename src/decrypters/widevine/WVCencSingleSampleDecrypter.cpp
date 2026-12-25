/*
 *  Copyright (C) 2023 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "WVCencSingleSampleDecrypter.h"

#include "CompSettings.h"
#include "SrvBroker.h"
#include "CdmDecryptedBlock.h"
#include "CdmFixedBuffer.h"
#include "CdmTypeConversion.h"
#include "WVCdmAdapter.h"
#include "cdm/media/cdm/cdm_adapter.h"
#include "decrypters/Helpers.h"
#include "utils/Base64Utils.h"
#include "utils/Bento4Utils.h"
#include "utils/CurlUtils.h"
#include "utils/DigestMD5Utils.h"
#include "utils/FileUtils.h"
#include "utils/GUIUtils.h"
#include "utils/StringUtils.h"
#include "utils/Utils.h"
#include "utils/log.h"

#include <mutex>
#include <thread>

using namespace UTILS;

namespace
{
#ifdef TARGET_WEBOS
constexpr size_t DECRYPTION_SVP_MARGIN = 64;
#endif

constexpr size_t MAX_OLD_SESSIONS = 2;
// Min time before requesting again the license with the same PSSH of a media segment
constexpr std::chrono::seconds KEY_REQUEST_RETRY_DELAY{2};

// Serializes the session creation and the license requests of all the decrypters,
// with key rotation they are made also by the threads of the stream readers
std::recursive_mutex g_sessionMutex;

cdm::StreamType ToCdmStreamType(DRM::DRMMediaType stream_type)
{
  switch (stream_type)
  {
    case DRM::DRMMediaType::AUDIO:
      return cdm::StreamType::kStreamTypeAudio;
    case DRM::DRMMediaType::VIDEO:
      return cdm::StreamType::kStreamTypeVideo;
    default:
      return cdm::StreamType::kStreamTypeVideo;
  }
}
} // unnamed namespace

void CWVCencSingleSampleDecrypter::SetSession(const std::string sessionId,
                                              const uint8_t* data,
                                              const size_t dataSize)
{
  std::lock_guard<std::mutex> lock(m_renewalLock);

  {
    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    m_strSession = sessionId;
  }
  m_challenge.SetData(data, static_cast<AP4_Size>(dataSize));
  LOG::LogF(LOGDEBUG, "Opened widevine session ID: %s", m_strSession.c_str());
}

CWVCencSingleSampleDecrypter::CWVCencSingleSampleDecrypter(
    IWVCdmAdapter<media::CdmAdapter>* cdmAdapter,
    const std::vector<uint8_t>& defaultKeyId,
    CryptoMode cryptoMode)
  : m_cdmAdapter(cdmAdapter),
    m_promiseId(1),
    m_defaultKeyId(defaultKeyId),
    m_isDrained(true),
    m_EncryptionMode(cryptoMode)
{
  SetParentIsOwner(false);

  m_cdmAdapter->AttachObserver(this);
}

CWVCencSingleSampleDecrypter::~CWVCencSingleSampleDecrypter()
{
  // This decrypter can be used/shared with more streams "sessions"
  // since it is used wrapped in a shared_ptr the destructor will be called only
  // when the last stream "session" will be deleted, and so it can close the CDM session.
  CloseSessionId();
  for (const std::string& sessionId : m_oldSessions)
    CloseSession(sessionId);

  m_cdmAdapter->DetachObserver(this);
}

SResult CWVCencSingleSampleDecrypter::CreateSession(const std::vector<uint8_t>& pssh,
                                                    std::string_view licenseUrl,
                                                    bool skipSessionMessage)
{
  std::lock_guard<std::recursive_mutex> lock(g_sessionMutex);

  if (m_cdmAdapter->GetConfig().license.serverUri.empty())
  {
    LOG::LogF(LOGERROR, "The DRM license server url has not been configured");
    return SResult::Error(GUI::GetLocalizedString(30306));
  }

  if (pssh.size() < 4 || pssh.size() > 4096)
  {
    LOG::LogF(LOGERROR, "Cannot request license, PSSH init data has unexpected size (%zu)",
              pssh.size());
    return SResult::Error(GUI::GetLocalizedString(30303));
  }

  m_pssh = pssh;

  if (CSrvBroker::GetSettings().IsDebugLicense())
  {
    std::string debugFilePath = FILESYS::PathCombine(m_cdmAdapter->GetLibraryPath(),
                                                     "EDEF8BA9-79D6-4ACE-A3C8-27DCD51D21ED.init");
    UTILS::FILESYS::SaveFile(debugFilePath, {m_pssh.cbegin(), m_pssh.cend()}, true);
  }

  const uint32_t pid = m_promiseId++;

  // prepare the promise before calling into CDM
  std::future<std::string> sessionFut = m_cdmAdapter->GetCDM()->PrepareSessionFuture(pid);

  m_cdmAdapter->GetCDM()->CreateSessionAndGenerateRequest(pid, cdm::SessionType::kTemporary,
                                                          cdm::InitDataType::kCenc, m_pssh.data(),
                                                          static_cast<uint32_t>(m_pssh.size()));

  // block until CDM resolves or rejects the promise
  try
  {
    const std::string sessionId = sessionFut.get(); // throws if CDM rejected
    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    m_strSession = sessionId;
  }
  catch (const std::exception& e)
  {
    LOG::LogF(LOGERROR, "Session creation failed: %s", e.what());
    return SResult::Error(GUI::GetLocalizedString(30303));
  }

  if (m_strSession.empty())
  {
    LOG::LogF(LOGERROR, "No session ID available");
    return SResult::Error(GUI::GetLocalizedString(30303));
  }

  if (skipSessionMessage)
    return SResult::Ok();

  //! @todo: this loop is not so clear
  while (m_challenge.GetDataSize() > 0 && SendSessionMessage())
    ;

  return SResult::Ok();
}

void CWVCencSingleSampleDecrypter::GetCapabilities(const std::vector<uint8_t>& keyId,
                                                   Capabilities& caps,
                                                   DRMMediaType mediaType)
{
  caps = {0, m_hdcpVersion, m_hdcpLimit};

  if (m_strSession.empty())
  {
    LOG::LogF(LOGDEBUG, "Session empty");
    caps.flags = Capabilities::INVALID_STATUS;
    return;
  }

  caps.flags = Capabilities::SUPPORTS_DECODING;

  if (m_keys.empty())
  {
    LOG::LogF(LOGDEBUG, "Keys empty");
    caps.flags = Capabilities::INVALID_STATUS;
    return;
  }

  if (!caps.hdcpLimit)
    caps.hdcpLimit = m_resolutionLimit;

#ifdef TARGET_WEBOS
  LOG::LogF(LOGDEBUG, "Overriding settings to: SECURE_PATH | ANNEXB_REQUIRED | SECURE_DECODER");
  caps = {DRM::Capabilities::SECURE_PATH | DRM::Capabilities::ANNEXB_REQUIRED,
          DRM::Capabilities::SECURE_DECODER};
  caps.hdcpVersion = DRM::HDCP_V_MAX;
  return;
#endif

  if (caps.HasFlag(Capabilities::SUPPORTS_DECODING))
  {
    AP4_UI32 poolId(AddPool());
    m_fragmentPool[poolId].m_key = keyId.empty() ? m_keys.front().kid : keyId;
    m_fragmentPool[poolId].m_cryptoInfo.m_mode = m_EncryptionMode;

    AP4_DataBuffer in;
    AP4_DataBuffer out;
    AP4_UI32 encryptedBytes[2] = {1, 1};
    AP4_UI16 clearBytes[2] = {5, 5};
    AP4_Byte testData[12] = {0, 0, 0, 1, 9, 255, 0, 0, 0, 1, 10, 255};
    const AP4_UI08 iv[] = {1, 2, 3, 4, 5, 6, 7, 8, 0, 0, 0, 0, 0, 0, 0, 0};
    in.SetBuffer(testData, 12);
    in.SetDataSize(12);

    try
    {
      encryptedBytes[0] = 12;
      clearBytes[0] = 0;

      // Ignore callbacks to OnKeyStatusChangeNotify when testing capabilities,
      // when the decryption fails CDM trigger a key status change with keys as unusable but this is expected
      m_isTestingCapabilities = true;

      if (DecryptSampleData(poolId, in, out, iv, 1, clearBytes, encryptedBytes, mediaType) !=
          AP4_SUCCESS)
      {
        LOG::LogF(LOGDEBUG, "Single decrypt failed, secure path only");
        caps.flags |= (Capabilities::SECURE_PATH | Capabilities::ANNEXB_REQUIRED);
      }
      else
      {
        LOG::LogF(LOGDEBUG, "Single decrypt possible");
        caps.flags |= Capabilities::SINGLE_DECRYPT;
        caps.hdcpVersion = DRM::HDCP_V_MAX;
        caps.hdcpLimit = m_resolutionLimit;
      }

      m_isTestingCapabilities = false;
    }
    catch (const std::exception& e)
    {
      LOG::LogF(LOGDEBUG, "Decrypt error, assuming secure path: %s", e.what());
      caps.flags |= (Capabilities::SECURE_PATH | Capabilities::ANNEXB_REQUIRED);
    }
    RemovePool(poolId);
  }
  else
  {
    LOG::LogF(LOGDEBUG, "Decoding not supported");
    caps.flags = Capabilities::INVALID_STATUS;
  }
}

std::string CWVCencSingleSampleDecrypter::GetSessionId()
{
  return m_strSession;
}

void CWVCencSingleSampleDecrypter::CloseSessionId()
{
  if (!m_strSession.empty())
  {
    CloseSession(m_strSession);
    m_strSession.clear();
  }
}

void CWVCencSingleSampleDecrypter::CloseSession(const std::string& sessionId)
{
  LOG::LogF(LOGDEBUG, "Closing widevine session ID: %s", sessionId.c_str());
  m_cdmAdapter->GetCDM()->CloseSession(++m_promiseId, sessionId.data(),
                                       static_cast<uint32_t>(sessionId.size()));
  {
    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    std::erase_if(m_keys, [&sessionId](const DRM::KeyInfo& key)
                  { return key.sessionId == sessionId; });
  }

  LOG::LogF(LOGDEBUG, "Widevine session ID %s closed", sessionId.c_str());
}

AP4_DataBuffer CWVCencSingleSampleDecrypter::GetChallengeData()
{
  return m_challenge;
}

void CWVCencSingleSampleDecrypter::CheckLicenseRenewal()
{
  // Skipped while another thread is requesting a license
  std::unique_lock<std::recursive_mutex> sessionLock(g_sessionMutex, std::try_to_lock);
  if (!sessionLock.owns_lock())
    return;

  {
    std::lock_guard<std::mutex> lock(m_renewalLock);
    if (!m_challenge.GetDataSize())
      return;
  }
  SendSessionMessage();
}

bool CWVCencSingleSampleDecrypter::SendSessionMessage()
{
  if (CSrvBroker::GetSettings().IsDebugLicense())
  {
    std::string debugFilePath = FILESYS::PathCombine(
        m_cdmAdapter->GetLibraryPath(), "EDEF8BA9-79D6-4ACE-A3C8-27DCD51D21ED.challenge");
    std::string data{reinterpret_cast<const char*>(m_challenge.GetData()),
                     m_challenge.GetDataSize()};
    UTILS::FILESYS::SaveFile(debugFilePath, data, true);
  }

  const DRM::Config drmCfg = m_cdmAdapter->GetConfig();
  const DRM::Config::License& licConfig = drmCfg.license;
  //! @todo: cleanup this var
  std::vector<uint8_t> challenge(reinterpret_cast<const uint8_t*>(m_challenge.GetData()),
                                 reinterpret_cast<const uint8_t*>(m_challenge.GetData()) +
                                     m_challenge.GetDataSize());
  std::string reqData;

  if (!licConfig.isHttpGetRequest) // Make HTTP POST request
  {
    if (licConfig.reqData.empty()) // By default add raw challenge
    {
      reqData.assign(challenge.cbegin(), challenge.cend());
    }
    else
    {
      if (BASE64::IsValidBase64(licConfig.reqData))
        reqData = BASE64::DecodeToStr(licConfig.reqData);
      else
      {
        LOG::Log(LOGERROR, "The license request data is not in a valid base64 format");
        return false;
      }

      // Some services have a customized license server that require data to be wrapped with their formats (e.g. JSON).
      // Here we provide a built-in way to customize the license data to be sent, this avoid force add-ons to integrate
      // an HTTP server proxy to manage the license data request/response, and so use Kodi properties to set wrappers.
      if (m_cdmAdapter->GetKeySystem() == DRM::KS_WIDEVINE &&
          !DRM::WvWrapLicense(reqData, challenge, m_strSession, m_defaultKeyId, m_pssh,
                              licConfig.wrapper))
      {
        return false;
      }
    }
  }

  if (CSrvBroker::GetSettings().IsDebugLicense())
  {
    std::string debugFilePath = FILESYS::PathCombine(
        m_cdmAdapter->GetLibraryPath(), "EDEF8BA9-79D6-4ACE-A3C8-27DCD51D21ED.request");
    UTILS::FILESYS::SaveFile(debugFilePath, reqData, true);
  }

  std::string url = licConfig.serverUri;
  DRM::TranslateLicenseUrlPh(url, challenge);

  CURL::CUrl cUrl{url, reqData};
  cUrl.AddHeaders(licConfig.reqHeaders);

  const int statusCode = cUrl.Open();

  if (statusCode == -1 || statusCode >= 400)
  {
    LOG::Log(LOGERROR, "License server returned failure (HTTP error %i)", statusCode);
    return false;
  }

  std::string respData;
  if (cUrl.Read(respData) == CURL::ReadStatus::ERROR)
  {
    LOG::LogF(LOGERROR, "Cannot read license server response");
    return false;
  }

  const std::string resLimit = cUrl.GetResponseHeader("X-Limit-Video"); // Custom header
  const std::string respContentType = cUrl.GetResponseHeader("Content-Type");

  if (m_cdmAdapter->GetKeySystem() == DRM::KS_WIDEVINE)
  {
    // Force limit playable streams resolutions
    m_resolutionLimit = DRM::ParseXLimitVideoHeader(resLimit);
  }

  // The first request could be the license certificate request
  // this request is done by sending a challenge of 2 bytes, 0x08 0x04 (CAQ=)
  //! @todo: compare data not only by size but also by bytes
  const bool isCertRequest =
      m_challenge.GetDataSize() == 2 && respContentType == "application/octet-stream";
  m_challenge.SetDataSize(0);

  // Unwrap license response
  if (!licConfig.unwrapper.empty() && m_cdmAdapter->GetKeySystem() == DRM::KS_WIDEVINE)
  {
    std::string unwrappedData;
    // Some services have a customized license server that require data to be wrapped with their formats (e.g. JSON).
    // Here we provide a built-in way to unwrap the license data received, this avoid force add-ons to integrate
    // a HTTP server proxy to manage the license data request/response, and so use Kodi properties to set wrappers.
    if (!DRM::WvUnwrapLicense(licConfig.unwrapper, licConfig.unwrapperParams, respContentType,
                              respData, unwrappedData, m_hdcpLimit, m_hdcpVersion))
    {
      return false;
    }
    respData = unwrappedData;
  }

  if (CSrvBroker::GetSettings().IsDebugLicense())
  {
    std::string debugFilePath = FILESYS::PathCombine(m_cdmAdapter->GetLibraryPath(),
                                                     "EDEF8BA9-79D6-4ACE-A3C8-27DCD51D21ED");
    if (isCertRequest)
      debugFilePath += ".cert.response";
    else
      debugFilePath += ".response";

    FILESYS::SaveFile(debugFilePath, respData, true);
  }

  m_cdmAdapter->GetCDM()->UpdateSession(
      ++m_promiseId, m_strSession.data(), static_cast<uint32_t>(m_strSession.size()),
      reinterpret_cast<const uint8_t*>(respData.c_str()), static_cast<uint32_t>(respData.size()));

  if (m_keys.empty())
  {
    LOG::LogF(LOGERROR, "License update not successful (no keys)");
    CloseSessionId();
    return false;
  }

  LOG::Log(LOGDEBUG, "License update successful");
  return true;
}

bool CWVCencSingleSampleDecrypter::IsSessionAccepted(const std::string& sessionId)
{
  std::lock_guard<std::mutex> keysLock(m_keysMutex);
  // The ID of a session that is being created is not known yet
  if (m_strSession.empty())
    return std::find(m_oldSessions.cbegin(), m_oldSessions.cend(), sessionId) ==
           m_oldSessions.cend();
  return m_strSession == sessionId;
}

void CWVCencSingleSampleDecrypter::OnNotify(const CdmMessage& message)
{
  if (!IsSessionAccepted(message.sessionId))
    return;

  if (message.type == CdmMessageType::SESSION_MESSAGE)
  {
    SetSession(message.sessionId, message.data.data(), message.data.size());
  }
}

void CWVCencSingleSampleDecrypter::OnKeyStatusChangeNotify(const std::string& sessionId, const std::vector<DRM::KeyInfo>& keysInfo)
{
  if (m_isTestingCapabilities)
    return;

  if (!IsSessionAccepted(sessionId))
    return;

  // Updates the local status of session keys
  //! @todo: this code does not check keys that are no longer listed in the session, should to be removed

  std::lock_guard<std::mutex> keysLock(m_keysMutex);
  for (const DRM::KeyInfo& keyInfo : keysInfo)
  {
    LOG::Log(LOGDEBUG, "OnKeyStatusChangeNotify: KID %s, status %s",
             STRING::ToHexadecimal(keyInfo.kid).c_str(), KeyStatusToStr(keyInfo.status));

    // The same KID can be provided by more sessions
    auto keyFound = std::find_if(m_keys.begin(), m_keys.end(), [&keyInfo](const DRM::KeyInfo& k)
                                 { return k.kid == keyInfo.kid && k.sessionId == keyInfo.sessionId; });
    if (keyFound != m_keys.end())
      *keyFound = keyInfo; // update properties
    else
      m_keys.emplace_back(keyInfo);
  }
}

bool CWVCencSingleSampleDecrypter::HasKeyId(const std::vector<uint8_t>& keyid)
{
  if (!keyid.empty())
  {
    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    for (const DRM::KeyInfo& key : m_keys)
    {
      if (key.kid == keyid &&
          (key.status == DRM::KeyStatus::USABLE || key.status == DRM::KeyStatus::USABLE_IN_FUTURE ||
           key.status == DRM::KeyStatus::PENDING))
      {
        return true;
      }
    }
  }
  return false;
}

AP4_Result CWVCencSingleSampleDecrypter::SetFragmentInfo(AP4_UI32 poolId,
                                                         const std::vector<uint8_t>& keyId,
                                                         const AP4_UI08 nalLengthSize,
                                                         const std::vector<uint8_t>& annexbSpsPps,
                                                         DRM::Capabilities caps,
                                                         CryptoInfo cryptoInfo)
{
  if (poolId >= m_fragmentPool.size())
    return AP4_ERROR_OUT_OF_RANGE;

  m_fragmentPool[poolId].m_key = keyId;
  m_fragmentPool[poolId].m_nalLengthSize = nalLengthSize;
  m_fragmentPool[poolId].m_annexbSpsPps = annexbSpsPps;
  m_fragmentPool[poolId].capabilities = caps;
  m_fragmentPool[poolId].m_cryptoInfo = cryptoInfo;

  return AP4_SUCCESS;
}

AP4_UI32 CWVCencSingleSampleDecrypter::AddPool()
{
  for (size_t i(0); i < m_fragmentPool.size(); ++i)
    if (m_fragmentPool[i].m_nalLengthSize == 99)
    {
      m_fragmentPool[i].m_nalLengthSize = 0;
      return static_cast<AP4_UI32>(i);
    }
  m_fragmentPool.push_back(FINFO());
  m_fragmentPool.back().m_nalLengthSize = 0;
  return static_cast<AP4_UI32>(m_fragmentPool.size() - 1);
}


void CWVCencSingleSampleDecrypter::RemovePool(AP4_UI32 poolId)
{
  m_fragmentPool[poolId].m_nalLengthSize = 99;
  m_fragmentPool[poolId].m_key.clear();
}

void CWVCencSingleSampleDecrypter::LogDecryptError(const cdm::Status status,
                                                   const std::vector<uint8_t>& keyId)
{
  LOG::LogF(LOGDEBUG, "Decrypt failed with error code: %d and KID: %s", status,
            STRING::ToHexadecimal(keyId).c_str());
}

void CWVCencSingleSampleDecrypter::SetCdmSubsamples(std::vector<cdm::SubsampleEntry>& subsamples,
                                                    bool isCbc)
{
  if (isCbc)
  {
    subsamples.resize(1);
    subsamples[0] = {0, m_decryptIn.GetDataSize()};
  }
  else
  {
    subsamples.push_back({0, m_decryptIn.GetDataSize()});
  }
}

void CWVCencSingleSampleDecrypter::RepackSubsampleData(AP4_DataBuffer& dataIn,
                                                       AP4_DataBuffer& dataOut,
                                                       size_t& pos,
                                                       size_t& cipherPos,
                                                       const size_t subsamplePos,
                                                       const AP4_UI16* bytesOfCleartextData,
                                                       const AP4_UI32* bytesOfEncryptedData)
{
  dataOut.AppendData(dataIn.GetData() + pos, bytesOfCleartextData[subsamplePos]);
  pos += bytesOfCleartextData[subsamplePos];
  dataOut.AppendData(m_decryptOut.GetData() + cipherPos, bytesOfEncryptedData[subsamplePos]);
  pos += bytesOfEncryptedData[subsamplePos];
  cipherPos += bytesOfEncryptedData[subsamplePos];
}

void CWVCencSingleSampleDecrypter::UnpackSubsampleData(AP4_DataBuffer& dataIn,
                                                       size_t& pos,
                                                       const size_t subsamplePos,
                                                       const AP4_UI16* bytesOfCleartextData,
                                                       const AP4_UI32* bytesOfEncryptedData)
{
  pos += bytesOfCleartextData[subsamplePos];
  m_decryptIn.AppendData(dataIn.GetData() + pos, bytesOfEncryptedData[subsamplePos]);
  pos += bytesOfEncryptedData[subsamplePos];
}

void CWVCencSingleSampleDecrypter::SetInput(cdm::InputBuffer_2& cdmInputBuffer,
                                            const AP4_DataBuffer& inputData,
                                            const unsigned int subsampleCount,
                                            const uint8_t* iv,
                                            const FINFO& fragInfo,
                                            const std::vector<cdm::SubsampleEntry>& subsamples)
{
  cdmInputBuffer.data = inputData.GetData();
  cdmInputBuffer.data_size = inputData.GetDataSize();
  cdmInputBuffer.num_subsamples = subsampleCount;
  cdmInputBuffer.iv = iv;
  cdmInputBuffer.iv_size = 16; //Always 16, see AP4_CencSingleSampleDecrypter declaration.
  cdmInputBuffer.key_id = fragInfo.m_key.data();
  cdmInputBuffer.key_id_size = static_cast<uint32_t>(fragInfo.m_key.size());
  cdmInputBuffer.subsamples = subsamples.data();
  cdmInputBuffer.encryption_scheme = media::ToCdmEncryptionScheme(fragInfo.m_cryptoInfo.m_mode);
  cdmInputBuffer.timestamp = 0;
  cdmInputBuffer.pattern = {fragInfo.m_cryptoInfo.m_cryptBlocks,
                            fragInfo.m_cryptoInfo.m_skipBlocks};
}

/*----------------------------------------------------------------------
|   CWVCencSingleSampleDecrypter::DecryptSampleData
+---------------------------------------------------------------------*/
AP4_Result CWVCencSingleSampleDecrypter::DecryptSampleData(AP4_UI32 poolId,
                                                           AP4_DataBuffer& dataIn,
                                                           AP4_DataBuffer& dataOut,
                                                           const AP4_UI08* iv,
                                                           unsigned int subsampleCount,
                                                           const AP4_UI16* bytesOfCleartextData,
                                                           const AP4_UI32* bytesOfEncryptedData,
                                                           DRM::DRMMediaType streamType)
{
  if (!m_cdmAdapter->GetCDM())
  {
    dataOut.SetData(dataIn.GetData(), dataIn.GetDataSize());
    return AP4_SUCCESS;
  }

  FINFO& fragInfo(m_fragmentPool[poolId]);

  if (fragInfo.capabilities.HasFlag(Capabilities::SECURE_PATH)) //we can not decrypt only
  {
    if (fragInfo.m_nalLengthSize > 4)
    {
      LOG::LogF(LOGERROR, "Nalu length size > 4 not supported");
      return AP4_ERROR_NOT_SUPPORTED;
    }

    AP4_DataBuffer payload;
    std::vector<cdm::SubsampleEntry> rebuiltSubs;
    const bool convertAnnexB = fragInfo.capabilities.HasFlag(Capabilities::ANNEXB_REQUIRED);

    // Convert only when safe to look at clear_bytes[0]
    if (fragInfo.m_nalLengthSize && (!iv || (subsampleCount > 0 && bytesOfCleartextData[0] > 0)))
    {
      AP4_Result res = ConvertToAnnexBandInject(dataIn, payload, subsampleCount, fragInfo, iv,
                                                bytesOfCleartextData, bytesOfEncryptedData,
                                                convertAnnexB, rebuiltSubs);
      if (res != AP4_SUCCESS)
      {
        LOG::LogF(LOGERROR, "ConvertToAnnexBandInject failed: %d", res);
        return res;
      }
    }
    else
    {
      payload.AppendData(dataIn.GetData(), dataIn.GetDataSize());
      if (subsampleCount)
      {
        rebuiltSubs.reserve(subsampleCount);
        for (unsigned i = 0; i < subsampleCount; ++i)
        {
          rebuiltSubs.push_back({bytesOfCleartextData[i], bytesOfEncryptedData[i]});
        }
      }
    }

    // If IV present but no subs were provided, treat as fully encrypted payload
    if (iv && rebuiltSubs.empty())
    {
      rebuiltSubs.push_back({0u, static_cast<uint32_t>(payload.GetDataSize())});
    }

    dataOut.SetDataSize(0);

    if (iv)
    {
      const AP4_UI32 subsOut = static_cast<AP4_UI32>(rebuiltSubs.size());

      std::vector<AP4_UI16> rebuiltBytesOfCleartextData(subsOut);
      std::vector<AP4_UI32> rebuiltBytesOfEncryptedData(subsOut);
      for (AP4_UI32 i = 0; i < subsOut; ++i) {
        rebuiltBytesOfCleartextData[i] = rebuiltSubs[i].clear_bytes;
        rebuiltBytesOfEncryptedData[i] = rebuiltSubs[i].cipher_bytes;
      }

      // CENC-like prefix: [count:32][clear[]:16*N][cipher[]:32*N][IV:16][key]
      dataOut.SetData(reinterpret_cast<const AP4_Byte*>(&subsOut), sizeof(AP4_UI32));
      dataOut.AppendData(reinterpret_cast<const AP4_Byte*>(rebuiltBytesOfCleartextData.data()),
                         subsOut * sizeof(AP4_UI16));
      dataOut.AppendData(reinterpret_cast<const AP4_Byte*>(rebuiltBytesOfEncryptedData.data()),
                         subsOut * sizeof(AP4_UI32));
      dataOut.AppendData(reinterpret_cast<const AP4_Byte*>(iv), 16);
      dataOut.AppendData(fragInfo.m_key.data(), static_cast<AP4_Size>(fragInfo.m_key.size()));
    }
    else
    {
      dataOut.SetDataSize(0);
    }

#ifdef TARGET_WEBOS
    // Prepare CDM input using rebuiltSubs
    cdm::InputBuffer_2 cdmIn;
    SetInput(cdmIn, payload, static_cast<uint32_t>(rebuiltSubs.size()), iv, fragInfo, rebuiltSubs);

    m_decryptOut.Reserve(payload.GetDataSize() + dataOut.GetDataSize() + DECRYPTION_SVP_MARGIN);
    m_decryptOut.SetDataSize(0);

    CdmBuffer buf = &m_decryptOut;
    CdmDecryptedBlock cdmOut;
    cdmOut.SetDecryptedBuffer(&buf);

    CheckLicenseRenewal();

    cdm::Status ret = m_cdmAdapter->GetCDM()->Decrypt(cdmIn, &cdmOut, ToCdmStreamType(streamType));
    if (ret != cdm::kSuccess)
    {
      LOG::LogF(LOGERROR, "[DecryptSampleData] CDM->Decrypt failed, status=%d",
                static_cast<int>(ret));
      return AP4_ERROR_INVALID_FORMAT;
    }

    // Prefix (if any) + SVP-wrapped payload
    dataOut.AppendData(m_decryptOut.GetData(), m_decryptOut.GetDataSize());
#else
    // Prefix (if IV) + raw payload
    dataOut.AppendData(payload.GetData(), payload.GetDataSize());
#endif

    return AP4_SUCCESS;
  }

  if (fragInfo.m_key.empty())
  {
    LOG::LogF(LOGDEBUG, "No Key");
    return AP4_ERROR_INVALID_PARAMETERS;
  }

  dataOut.SetDataSize(0);

  uint16_t clearBytes = 0;
  uint32_t encryptedBytes = dataIn.GetDataSize();

  // check input parameters
  if (iv == NULL)
    return AP4_ERROR_INVALID_PARAMETERS;
  if (subsampleCount)
  {
    if (bytesOfCleartextData == NULL || bytesOfEncryptedData == NULL)
    {
      LOG::LogF(LOGDEBUG, "Invalid input params");
      return AP4_ERROR_INVALID_PARAMETERS;
    }
  }
  else
  {
    subsampleCount = 1;
    bytesOfCleartextData = &clearBytes;
    bytesOfEncryptedData = &encryptedBytes;
  }
  cdm::Status ret{cdm::Status::kSuccess};
  std::vector<cdm::SubsampleEntry> subsamples;
  subsamples.reserve(subsampleCount);

  bool useCbcDecrypt = fragInfo.m_cryptoInfo.m_mode == CryptoMode::AES_CBC;

  // We can only decrypt with subsamples set to 1
  // This must be handled differently for CENC and CBCS
  // CENC:
  // CDM should get 1 block of encrypted data per sample, encrypted data
  // from all subsamples should be formed into a contiguous block.
  // Even if there is only 1 subsample, we should remove cleartext data
  // from it before passing to CDM.
  // CBCS:
  // Due to the nature of this cipher subsamples must be decrypted separately

  const size_t iterations = useCbcDecrypt ? subsampleCount : 1;
  size_t absPos = 0;

  for (size_t i = 0; i < iterations; ++i)
  {
    m_decryptIn.Reserve(dataIn.GetDataSize());
    m_decryptIn.SetDataSize(0);
    size_t decryptInPos = absPos;
    if (useCbcDecrypt)
    {
      UnpackSubsampleData(dataIn, decryptInPos, i, bytesOfCleartextData, bytesOfEncryptedData);
    }
    else
    {
      for (size_t subsamplePos = 0; subsamplePos < subsampleCount; ++subsamplePos)
      {
        UnpackSubsampleData(dataIn, absPos, subsamplePos, bytesOfCleartextData,
                            bytesOfEncryptedData);
      }
    }

    if (m_decryptIn.GetDataSize() > 0) // remember to include when calling setcdmsubsamples
    {
      SetCdmSubsamples(subsamples, useCbcDecrypt);
    }

    else // we have nothing to decrypt in this iteration
    {
      if (useCbcDecrypt)
      {
        dataOut.AppendData(dataIn.GetData() + absPos, bytesOfCleartextData[i]);
        absPos += bytesOfCleartextData[i];
        continue;
      }
      else // we can exit here for CENC and just return the input buffer
      {
        dataOut.AppendData(dataIn.GetData(), dataIn.GetDataSize());
        return AP4_SUCCESS;
      }
    }

    cdm::InputBuffer_2 cdmIn;
    SetInput(cdmIn, m_decryptIn, 1, iv, fragInfo, subsamples);
    m_decryptOut.SetDataSize(m_decryptIn.GetDataSize());
    CdmBuffer buf = &m_decryptOut;
    CdmDecryptedBlock cdmOut;
    cdmOut.SetDecryptedBuffer(&buf);

    CheckLicenseRenewal();
    ret = m_cdmAdapter->GetCDM()->Decrypt(cdmIn, &cdmOut, ToCdmStreamType(streamType));

    if (ret == cdm::Status::kSuccess)
    {
      size_t cipherPos = 0;
      if (useCbcDecrypt)
      {
        RepackSubsampleData(dataIn, dataOut, absPos, cipherPos, i, bytesOfCleartextData,
                            bytesOfEncryptedData);
      }
      else
      {
        size_t absPos = 0;
        for (unsigned int i{0}; i < subsampleCount; ++i)
        {
          RepackSubsampleData(dataIn, dataOut, absPos, cipherPos, i, bytesOfCleartextData,
                              bytesOfEncryptedData);
        }
      }
    }
    else
    {
      LogDecryptError(ret, fragInfo.m_key);
    }
  }
  return (ret == cdm::Status::kSuccess) ? AP4_SUCCESS : AP4_ERROR_INVALID_PARAMETERS;
}

AP4_Result CWVCencSingleSampleDecrypter::ConvertToAnnexBandInject(
    AP4_DataBuffer& dataIn,
    AP4_DataBuffer& dataOut,
    unsigned int subsampleCount,
    CWVCencSingleSampleDecrypter::FINFO& fragInfo,
    const AP4_UI08* iv,
    const AP4_UI16* bytesOfCleartextData,
    const AP4_UI32* bytesOfEncryptedData,
    bool convertAnnexB,
    std::vector<cdm::SubsampleEntry>& rebuiltSubs)
{
  //check NAL / subsample
  const AP4_Byte *packetIn(dataIn.GetData()), *packetInEnd(dataIn.GetData() + dataIn.GetDataSize());
  // Byte position of "bytesOfCleartextData" where to set the size of the data,
  // by default starts after the subsample count data (so the size of subsampleCount data type)
  size_t clrDataBytePos = sizeof(subsampleCount);
  // size_t nalUnitCount = 0; // is there a use for this?
  size_t nalUnitSum = 0;

  // Prepare subs from originals
  rebuiltSubs.clear();
  if (iv && subsampleCount)
  {
    rebuiltSubs.reserve(subsampleCount);
    for (unsigned i = 0; i < subsampleCount; ++i)
    {
      cdm::SubsampleEntry e;
      e.clear_bytes = bytesOfCleartextData[i];
      e.cipher_bytes = bytesOfEncryptedData[i];
      rebuiltSubs.push_back(e);
    }
  }

  size_t curSub = 0;
  bool injectedStartupNALs = false;

  while (packetIn < packetInEnd)
  {
    // Read length-prefixed NAL size
    uint32_t nalSize = 0;
    for (size_t i = 0; i < fragInfo.m_nalLengthSize; ++i)
    {
      nalSize = (nalSize << 8) + *packetIn++;
    }

    // Inject SPS/PPS once before first non-AUD
    if (!injectedStartupNALs && !fragInfo.m_annexbSpsPps.empty() &&
        ((*packetIn & 0x1F) != 9 /*AVC_NAL_AUD*/))
    {
      dataOut.AppendData(fragInfo.m_annexbSpsPps.data(),
                         static_cast<AP4_Size>(fragInfo.m_annexbSpsPps.size()));

      if (iv && curSub < rebuiltSubs.size()) {
        // attribute injected bytes to clear region of current subsample
        rebuiltSubs[curSub].clear_bytes += static_cast<uint32_t>(fragInfo.m_annexbSpsPps.size());
      }

      fragInfo.m_annexbSpsPps.clear();
      injectedStartupNALs = true;
    }

    // Write Annex-B start code and payload
    static const AP4_Byte annexbStartCode[4] = {0x00, 0x00, 0x00, 0x01};
    if (convertAnnexB && !(nalSize >= 4 && packetIn[0] == 0x00 && packetIn[1] == 0x00 &&
                           packetIn[2] == 0x00 && packetIn[3] == 0x01))
    {
      dataOut.AppendData(annexbStartCode, 4);
    }

    dataOut.AppendData(packetIn, nalSize);
    packetIn += nalSize;

    if (iv)
    {
      // Start-code delta: 4 - nalLengthSize (0,2,3) goes to clear_bytes of current subsample
      if (curSub < rebuiltSubs.size())
      {
        rebuiltSubs[curSub].clear_bytes += static_cast<uint32_t>(4 - fragInfo.m_nalLengthSize);
      }
    }

    if (!iv) {
      nalUnitSum = 0;
    }
    else if (nalSize + fragInfo.m_nalLengthSize + nalUnitSum >=
             *bytesOfCleartextData + *bytesOfEncryptedData)
    {
      // We may cross one or more subsample boundaries; advance pointers and curSub in lockstep
      AP4_UI32 summedBytes = 0;
      size_t advanced = 0;

      do
      {
        summedBytes += *bytesOfCleartextData + *bytesOfEncryptedData;
        ++bytesOfCleartextData;
        ++bytesOfEncryptedData;
        ++advanced;
        --subsampleCount;
      } while (subsampleCount && nalSize + fragInfo.m_nalLengthSize + nalUnitSum > summedBytes);

      if (nalSize + fragInfo.m_nalLengthSize + nalUnitSum > summedBytes) {
        LOG::LogF(LOGERROR, "NAL Unit exceeds subsample definition (nls: %u) %u -> %u ",
                  static_cast<unsigned>(fragInfo.m_nalLengthSize),
                  static_cast<unsigned>(nalSize + fragInfo.m_nalLengthSize + nalUnitSum),
                  summedBytes);
        return AP4_ERROR_NOT_SUPPORTED;
      }

      curSub += advanced;
      nalUnitSum = 0;
    }
    else
    {
      nalUnitSum += nalSize + fragInfo.m_nalLengthSize;
    }
  }

  if (packetIn != packetInEnd || subsampleCount) {
    LOG::Log(LOGERROR, "NAL Unit definition incomplete (nls: %u) %u -> %u ",
             static_cast<unsigned>(fragInfo.m_nalLengthSize),
             static_cast<unsigned>(packetInEnd - packetIn), subsampleCount);
    return AP4_ERROR_NOT_SUPPORTED;
  }

  return AP4_SUCCESS;
}


bool CWVCencSingleSampleDecrypter::OpenVideoDecoder(const VIDEOCODEC_INITDATA* initData)
{
  cdm::VideoDecoderConfig_3 vconfig = media::ToCdmVideoDecoderConfig(initData, m_EncryptionMode);

  // InputStream interface call OpenVideoDecoder also during playback when stream quality
  // change, so we reinitialize the decoder only when the codec change
  if (m_currentVideoDecConfig.has_value())
  {
    cdm::VideoDecoderConfig_3& currVidConfig = *m_currentVideoDecConfig;
    if (currVidConfig.codec == vconfig.codec && currVidConfig.profile == vconfig.profile)
      return true;

    m_cdmAdapter->GetCDM()->DeinitializeDecoder(cdm::StreamType::kStreamTypeVideo);
  }

  m_currentVideoDecConfig = vconfig;

  cdm::Status ret = m_cdmAdapter->GetCDM()->InitializeVideoDecoder(vconfig);
  m_videoFrames.clear();
  m_isDrained = true;

  LOG::LogF(LOGDEBUG, "Initialization returned status: %s", media::CdmStatusToString(ret).c_str());
  return ret == cdm::Status::kSuccess;
}

VIDEOCODEC_RETVAL CWVCencSingleSampleDecrypter::DecryptAndDecodeVideo(
    kodi::addon::CInstanceVideoCodec* codecInstance, const DEMUX_PACKET* sample)
{
  // if we have an picture waiting, or not yet get the dest buffer, do nothing
  if (m_videoFrames.size() == 4)
    return VC_ERROR;

  if (sample->cryptoInfo && sample->cryptoInfo->numSubSamples > 0 &&
      (!sample->cryptoInfo->clearBytes || !sample->cryptoInfo->cipherBytes))
  {
    LOG::LogF(LOGERROR, "Missing crypting clear/cipher bytes info");
    return VC_ERROR;
  }

  cdm::InputBuffer_2 inputBuffer{};
  std::vector<cdm::SubsampleEntry> subsamples;

  media::ToCdmInputBuffer(sample, &subsamples, &inputBuffer);

  if (sample->iSize > 0)
    m_isDrained = false;

  //LICENSERENEWAL:
  CheckLicenseRenewal();

  media::CdmVideoFrame videoFrame;

  // DecryptAndDecodeFrame calls CdmAdapter::Allocate which calls Host->GetBuffer
  // that cast hostInstance to CInstanceVideoCodec to get the frame buffer
  // so we have temporary set the host instance
  m_cdmAdapter->SetCodecInstance(codecInstance);
  cdm::Status status = m_cdmAdapter->GetCDM()->DecryptAndDecodeFrame(inputBuffer, &videoFrame);
  m_cdmAdapter->ResetCodecInstance();

  if (status == cdm::Status::kSuccess)
  {
    std::list<media::CdmVideoFrame>::iterator f(m_videoFrames.begin());
    while (f != m_videoFrames.end() && f->Timestamp() < videoFrame.Timestamp())
    {
      ++f;
    }
    m_videoFrames.insert(f, videoFrame);
    return VC_NONE;
  }
  else if (status == cdm::Status::kNeedMoreData && inputBuffer.data)
  {
    return VC_NONE;
  }
  else if (status == cdm::Status::kNoKey)
  {
    LOG::LogF(LOGERROR, "Returned CDM status \"kNoKey\" for KID: %s",
              STRING::ToHexadecimal(inputBuffer.key_id, inputBuffer.key_id_size).c_str());
    return VC_EOF;
  }

  LOG::LogF(LOGDEBUG, "Returned CDM status: %i", status);
  return VC_ERROR;
}

VIDEOCODEC_RETVAL CWVCencSingleSampleDecrypter::VideoFrameDataToPicture(
    kodi::addon::CInstanceVideoCodec* codecInstance, VIDEOCODEC_PICTURE* picture)
{
  if (m_videoFrames.size() == 4 ||
      (m_videoFrames.size() > 0 && (picture->flags & VIDEOCODEC_PICTURE_FLAG_DRAIN)))
  {
    media::CdmVideoFrame& videoFrame(m_videoFrames.front());

    picture->width = videoFrame.Size().width;
    picture->height = videoFrame.Size().height;
    picture->pts = videoFrame.Timestamp();
    picture->decodedData = videoFrame.FrameBuffer()->Data();
    picture->decodedDataSize = videoFrame.FrameBuffer()->Size();
    picture->videoBufferHandle = static_cast<CdmFixedBuffer*>(videoFrame.FrameBuffer())->Buffer();

    for (size_t i = 0; i < cdm::kMaxPlanes; ++i)
    {
      picture->planeOffsets[i] = videoFrame.PlaneOffset(static_cast<cdm::VideoPlane>(i));
      picture->stride[i] = videoFrame.Stride(static_cast<cdm::VideoPlane>(i));
    }
    picture->videoFormat = media::ToSSDVideoFormat(videoFrame.Format());
    videoFrame.SetFrameBuffer(nullptr); //marker for "No Picture"

    delete (CdmFixedBuffer*)(videoFrame.FrameBuffer());
    m_videoFrames.pop_front();

    return VC_PICTURE;
  }
  else if ((picture->flags & VIDEOCODEC_PICTURE_FLAG_DRAIN))
  {
    static DEMUX_PACKET drainSample{};
    if (m_isDrained || DecryptAndDecodeVideo(codecInstance, &drainSample) == VC_ERROR)
    {
      m_isDrained = true;
      return VC_EOF;
    }
    else
      return VC_NONE;
  }

  return VC_BUFFER;
}

void CWVCencSingleSampleDecrypter::ResetVideo()
{
  m_cdmAdapter->GetCDM()->ResetDecoder(cdm::kStreamTypeVideo);
  m_isDrained = true;
}

void CWVCencSingleSampleDecrypter::SetDefaultKeyId(const std::vector<uint8_t>& keyId)
{
  m_defaultKeyId = keyId;
}

void CWVCencSingleSampleDecrypter::AddKeyId(const std::vector<uint8_t>& keyId)
{
  DRM::KeyInfo key;
  key.kid = keyId;
  key.status = DRM::KeyStatus::USABLE;

  if (std::find(m_keys.begin(), m_keys.end(), key) == m_keys.end())
  {
    m_keys.push_back(key);
  }
}

std::string CWVCencSingleSampleDecrypter::RequestKey(const std::vector<uint8_t>& keyId,
                                                     AP4_ContainerAtom* moof)
{
  if (!moof)
    return {};

  std::lock_guard<std::recursive_mutex> lock(g_sessionMutex);

  if (HasKeyId(keyId))
    return {};

  AP4_PsshAtom* psshAtom = BENTO4::FindMoofPssh(moof, DRM::ID_WIDEVINE);
  if (!psshAtom)
    return {};

  const AP4_DataBuffer& data = psshAtom->GetData();
  const std::vector<uint8_t> pssh =
      DRM::PSSH::Make(DRM::ID_WIDEVINE, {}, {data.GetData(), data.GetData() + data.GetDataSize()});

  // The PSSH is repeated on each segment, do not request again a license that has just failed
  const auto now = std::chrono::steady_clock::now();
  if (pssh == m_keyRequestPssh && now - m_keyRequestTime < KEY_REQUEST_RETRY_DELAY)
    return {};
  m_keyRequestPssh = pssh;
  m_keyRequestTime = now;

  LOG::LogF(LOGDEBUG, "Key rotation, requesting the license for KID %s",
            STRING::ToHexadecimal(keyId).c_str());

  const std::string prevSession = m_strSession;
  const std::vector<uint8_t> prevPssh = m_pssh;
  const std::vector<uint8_t> prevKeyId = m_defaultKeyId;
  AP4_DataBuffer prevChallenge; // A renewal request of the previous session not yet sent
  {
    std::lock_guard<std::mutex> renewalLock(m_renewalLock);
    prevChallenge.SetData(m_challenge.GetData(), m_challenge.GetDataSize());
  }
  {
    // The messages of the previous session are ignored while the new one is created
    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    if (!prevSession.empty())
      m_oldSessions.emplace_back(prevSession);
    m_strSession.clear();
  }
  m_defaultKeyId = keyId;
  CreateSession(pssh, "", false);

  if (!HasKeyId(keyId))
  {
    LOG::LogF(LOGERROR, "The license does not provide the key for KID %s",
              STRING::ToHexadecimal(keyId).c_str());
    if (!m_strSession.empty())
      CloseSession(m_strSession);
    {
      std::lock_guard<std::mutex> renewalLock(m_renewalLock);
      m_challenge.SetData(prevChallenge.GetData(), prevChallenge.GetDataSize());
    }
    m_pssh = prevPssh;
    m_defaultKeyId = prevKeyId;

    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    m_strSession = prevSession;
    if (!prevSession.empty())
      m_oldSessions.pop_back();
    return {};
  }

  if (m_oldSessions.size() > MAX_OLD_SESSIONS)
  {
    CloseSession(m_oldSessions.front());
    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    m_oldSessions.pop_front();
  }

  return {};
}
