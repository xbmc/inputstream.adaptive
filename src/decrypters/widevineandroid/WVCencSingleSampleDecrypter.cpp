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
#include "decrypters/HelperWv.h"
#include "decrypters/Helpers.h"
#include "utils/Base64Utils.h"
#include "utils/Bento4Utils.h"
#include "utils/CurlUtils.h"
#include "utils/DigestMD5Utils.h"
#include "utils/FileUtils.h"
#include "utils/GUIUtils.h"
#include "utils/StringUtils.h"
#include "utils/log.h"

#include <algorithm>
#include <chrono>
#include <thread>

#include <androidjni/MediaDrm.h>

using namespace UTILS;

namespace
{
constexpr size_t MAX_OLD_SESSIONS = 2;
constexpr std::chrono::seconds KEY_REQUEST_RETRY_DELAY{2};
} // unnamed namespace

CWVCencSingleSampleDecrypterA::CWVCencSingleSampleDecrypterA(
    IWVCdmAdapter<CJNIMediaDrm>* cdmAdapter,
    const std::vector<uint8_t>& defaultKeyId)
  : m_cdmAdapter(cdmAdapter),
    m_isProvisioningRequested(false),
    m_isKeyUpdateRequested(false),
    m_defaultKeyId{defaultKeyId}
{
  SetParentIsOwner(false);

  m_cdmAdapter->AttachObserver(this);

  if (m_cdmAdapter->GetKeySystem() == DRM::KS_PLAYREADY)
  {
    for (auto& [keyName, keyValue] : m_cdmAdapter->GetConfig().optKeyReqParams)
    {
      if (keyName == "custom_data")
        m_optParams["PRCustomData"] = keyValue;
    }
  }

  /*
  std::vector<char> pui = m_cdmAdapter->GetCDM()->getPropertyByteArray("provisioningUniqueId");
  xbmc_jnienv()->ExceptionClear();
  if (pui.size() > 0)
  {
    std::string encoded = BASE64::Encode(pui);
    m_optParams["CDMID"] = encoded;
  }
  */
}

CWVCencSingleSampleDecrypterA::~CWVCencSingleSampleDecrypterA()
{
  // This decrypter can be used/shared with more streams "sessions"
  // since it is used wrapped in a shared_ptr the destructor will be called only
  // when the last stream "session" will be deleted, and so it can close the CDM session.
  for (const std::string& sessionId : m_oldSessions)
    CloseSession(sessionId);

  if (!m_sessionId.empty())
  {
    /*
    m_cdmAdapter->GetCDM()->removeKeys(m_sessionIdVec);
    if (xbmc_jnienv()->ExceptionCheck())
    {
      LOG::LogF(LOGERROR, "removeKeys has raised an exception");
      xbmc_jnienv()->ExceptionClear();
    }
    */
    CloseSession(m_sessionId);

    m_sessionIdVec.clear();
    m_sessionId.clear();
  }

  m_cdmAdapter->DetachObserver(this);
}

void CWVCencSingleSampleDecrypterA::CloseSession(const std::string& sessionId)
{
  m_cdmAdapter->GetCDM()->closeSession(std::vector<char>(sessionId.cbegin(), sessionId.cend()));
  if (xbmc_jnienv()->ExceptionCheck())
  {
    LOG::LogF(LOGERROR, "closeSession has raised an exception");
    xbmc_jnienv()->ExceptionClear();
  }
  else
    LOG::LogF(LOGDEBUG, "MediaDrm Session ID %s closed", sessionId.c_str());

  std::lock_guard<std::mutex> keysLock(m_keysMutex);
  std::erase_if(m_keys,
                [&sessionId](const DRM::KeyInfo& key) { return key.sessionId == sessionId; });
}

SResult CWVCencSingleSampleDecrypterA::CreateSession(const std::vector<uint8_t>& pssh,
                                                     std::string_view licenseUrl,
                                                     bool skipSessionMessage)
{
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
    std::string fileName =
        STRING::ToUpper(DRM::KeySystemToUUIDstr(m_cdmAdapter->GetKeySystem())) + ".init";
    std::string debugFilePath = FILESYS::PathCombine(m_cdmAdapter->GetLibraryPath(), fileName);
    FILESYS::SaveFile(debugFilePath, {m_pssh.cbegin(), m_pssh.cend()}, true);
  }

  m_initialPssh = m_pssh;

  bool L3FallbackRequested = false;
RETRY_OPEN:
  m_sessionIdVec = m_cdmAdapter->GetCDM()->openSession();
  {
    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    m_sessionId.assign(m_sessionIdVec.cbegin(), m_sessionIdVec.cend());
  }
  if (xbmc_jnienv()->ExceptionCheck())
  {
    xbmc_jnienv()->ExceptionClear();
    if (!m_isProvisioningRequested)
    {
      LOG::LogF(LOGWARNING, "Exception during open session - provisioning...");
      m_isProvisioningRequested = true;
      if (!ProvisionRequest())
      {
        if (!L3FallbackRequested &&
            m_cdmAdapter->GetCDM()->getPropertyString("securityLevel") == "L1")
        {
          LOG::LogF(LOGWARNING, "L1 provisioning failed - retrying with L3...");
          L3FallbackRequested = true;
          m_isProvisioningRequested = false;
          m_cdmAdapter->GetCDM()->setPropertyString("securityLevel", "L3");
          goto RETRY_OPEN;
        }
        else
          return SResult::Error(GUI::GetLocalizedString(30303));
      }
      goto RETRY_OPEN;
    }
    else
    {
      LOG::LogF(LOGERROR, "Exception during open session - abort");
      return SResult::Error(GUI::GetLocalizedString(30303));
    }
  }

  if (m_sessionId.empty())
  {
    LOG::LogF(LOGERROR, "No session ID available");
    return SResult::Error(GUI::GetLocalizedString(30303));
  }

  if (m_cdmAdapter->GetKeySystem() != DRM::KS_PLAYREADY)
  {
    int maxSecuritylevel = m_cdmAdapter->GetCDM()->getMaxSecurityLevel();
    xbmc_jnienv()->ExceptionClear();

    LOG::Log(LOGDEBUG, "Session ID: %s, Max security level: %d", m_sessionId.c_str(),
             maxSecuritylevel);
  }

  if (StartSession(skipSessionMessage))
    return SResult::Ok();
  else
    return SResult::Error(GUI::GetLocalizedString(30303));
}

std::string CWVCencSingleSampleDecrypterA::GetSessionId()
{
  return m_sessionId;
}

std::vector<uint8_t> CWVCencSingleSampleDecrypterA::GetChallengeData()
{
  return m_keyRequestData;
}

bool CWVCencSingleSampleDecrypterA::HasKeyId(const std::vector<uint8_t>& keyid)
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

void CWVCencSingleSampleDecrypterA::GetCapabilities(const std::vector<uint8_t>& keyId,
                                                    DRM::Capabilities& caps)
{
  caps = {DRM::Capabilities::SECURE_PATH | DRM::Capabilities::ANNEXB_REQUIRED, m_hdcpVersion,
          m_hdcpLimit};

  if (caps.hdcpLimit == 0)
    caps.hdcpLimit = m_resolutionLimit;

  // Note: Currently we check for L1 only, Kodi core at later time check if secure decoder is needed
  // by using requiresSecureDecoderComponent method of MediaDrm API
  // https://github.com/xbmc/xbmc/blob/Nexus/xbmc/cores/VideoPlayer/DVDCodecs/Video/DVDVideoCodecAndroidMediaCodec.cpp#L639-L641
  if (m_cdmAdapter->GetCDM()->getPropertyString("securityLevel") == "L1")
  {
    caps.hdcpLimit = m_resolutionLimit; //No restriction
    caps.flags |= DRM::Capabilities::SECURE_DECODER;
  }
  LOG::LogF(LOGDEBUG, "hdcpLimit: %i", caps.hdcpLimit);
}

void CWVCencSingleSampleDecrypterA::OnNotify(const CdmMessage& message)
{
  {
    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    if (!m_sessionId.empty() && m_sessionId != message.sessionId)
      return;
  }

  if (message.type == CdmMessageType::EVENT_KEY_REQUIRED)
  {
    RequestNewKeys();
  }
}

void CWVCencSingleSampleDecrypterA::OnKeyStatusChangeNotify(
    const std::string& sessionId, const std::vector<DRM::KeyInfo>& keysInfo)
{
  std::lock_guard<std::mutex> keysLock(m_keysMutex);
  if (!m_sessionId.empty() && m_sessionId != sessionId)
    return;

  // Updates the local status of session keys
  //! @todo: this code does not check keys that are no longer listed in the session, should to be removed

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

  m_isKeyStatusNotified = true;
}

std::string CWVCencSingleSampleDecrypterA::RequestKey(const std::vector<uint8_t>& keyId,
                                                      AP4_ContainerAtom* moof)
{
  if (m_cdmAdapter->GetKeySystem() != DRM::KS_WIDEVINE)
    return {};

  std::lock_guard<std::mutex> lock(m_keyRequestMutex);

  const auto hasKey = [this, &keyId](const std::string& sessionId)
  {
    std::lock_guard<std::mutex> keysLock(m_keysMutex);
    return std::any_of(m_keys.cbegin(), m_keys.cend(), [&](const DRM::KeyInfo& k) {
      return k.kid == keyId && k.sessionId == sessionId &&
             (k.status == DRM::KeyStatus::USABLE || k.status == DRM::KeyStatus::USABLE_IN_FUTURE ||
              k.status == DRM::KeyStatus::PENDING);
    });
  };

  // MediaCrypto is tied to a single session, so the player has to use the one that owns the key
  if (hasKey(m_sessionId))
    return m_sessionId;

  const auto oldSession = std::find_if(m_oldSessions.crbegin(), m_oldSessions.crend(), hasKey);
  if (oldSession != m_oldSessions.crend())
    return *oldSession;

  if (!moof)
    return {};

  AP4_PsshAtom* psshAtom = BENTO4::FindMoofPssh(moof, DRM::ID_WIDEVINE);
  if (!psshAtom)
    return {};

  const AP4_DataBuffer& data = psshAtom->GetData();
  const std::vector<uint8_t> pssh =
      DRM::PSSH::Make(DRM::ID_WIDEVINE, {}, {data.GetData(), data.GetData() + data.GetDataSize()});

  // The PSSH is repeated on each segment, do not request again a license that has just failed
  const auto now = std::chrono::steady_clock::now();
  if (pssh == m_initialPssh && now - m_keyRequestTime < KEY_REQUEST_RETRY_DELAY)
    return {};
  m_keyRequestTime = now;

  LOG::LogF(LOGDEBUG, "Key rotation, requesting the license for KID %s",
            STRING::ToHexadecimal(keyId).c_str());

  const std::string prevSession = m_sessionId;
  const std::vector<uint8_t> prevKeyId = m_defaultKeyId;
  m_defaultKeyId = keyId;

  if (!CreateSession(pssh, "", false) || !hasKey(m_sessionId))
  {
    LOG::LogF(LOGERROR, "Cannot get the license for KID %s",
              STRING::ToHexadecimal(keyId).c_str());
    m_defaultKeyId = prevKeyId;
    if (m_sessionId != prevSession)
    {
      if (!m_sessionId.empty())
        CloseSession(m_sessionId);
      std::lock_guard<std::mutex> keysLock(m_keysMutex);
      m_sessionId = prevSession;
      m_sessionIdVec.assign(prevSession.cbegin(), prevSession.cend());
    }
    return {};
  }

  if (!prevSession.empty())
    m_oldSessions.emplace_back(prevSession);

  // The first session is kept open, its ID is given to the streams when they are opened
  if (m_oldSessions.size() > MAX_OLD_SESSIONS + 1)
  {
    CloseSession(m_oldSessions[1]);
    m_oldSessions.erase(m_oldSessions.begin() + 1);
  }
  return m_sessionId;
}

bool CWVCencSingleSampleDecrypterA::ProvisionRequest()
{
  LOG::Log(LOGWARNING, "Provision data request (MediaDrm instance: %p)", m_cdmAdapter->GetCDM().get());

  CJNIMediaDrmProvisionRequest request = m_cdmAdapter->GetCDM()->getProvisionRequest();
  if (xbmc_jnienv()->ExceptionCheck())
  {
    LOG::LogF(LOGERROR, "getProvisionRequest has raised an exception");
    xbmc_jnienv()->ExceptionClear();
    return false;
  }

  std::vector<uint8_t> provData = request.getData();
  std::string url = request.getDefaultUrl();

  LOG::Log(LOGDEBUG, "Provision data size: %lu, url: %s", provData.size(), url.c_str());

  std::string reqData("{\"signedRequest\":\"");
  reqData += std::string(provData.cbegin(), provData.cend());
  reqData += "\"}";
  reqData = BASE64::Encode(reqData);

  CURL::CUrl file(url);
  file.AddHeader("Content-Type", "application/json");
  file.AddHeader("postdata", reqData.c_str());

  int statusCode = file.Open();
  if (statusCode == -1 || statusCode >= 400)
  {
    LOG::Log(LOGERROR, "Provisioning server returned failure");
    return false;
  }
  provData.clear();

  // read the file
  std::string response;
  CURL::ReadStatus downloadStatus = CURL::ReadStatus::CHUNK_READ;
  while (downloadStatus == CURL::ReadStatus::CHUNK_READ)
  {
    downloadStatus = file.Read(response);
  }
  std::copy(response.begin(), response.end(), std::back_inserter(provData));

  m_cdmAdapter->GetCDM()->provideProvisionResponse(provData);
  if (xbmc_jnienv()->ExceptionCheck())
  {
    LOG::LogF(LOGERROR, "provideProvisionResponse has raised an exception");
    xbmc_jnienv()->ExceptionClear();
    return false;
  }
  return true;
}

bool CWVCencSingleSampleDecrypterA::GetKeyRequest(std::vector<uint8_t>& keyRequestData)
{
  CJNIMediaDrmKeyRequest keyRequest = m_cdmAdapter->GetCDM()->getKeyRequest(
      m_sessionIdVec, m_pssh, "video/mp4", CJNIMediaDrm::KEY_TYPE_STREAMING, m_optParams);

  if (xbmc_jnienv()->ExceptionCheck())
  {
    xbmc_jnienv()->ExceptionClear();
    if (!m_isProvisioningRequested)
    {
      LOG::Log(LOGWARNING, "Key request not successful - trying provisioning");
      m_isProvisioningRequested = true;
      return GetKeyRequest(keyRequestData);
    }
    else
      LOG::LogF(LOGERROR, "Key request not successful");
    return false;
  }

  keyRequestData = keyRequest.getData();
  LOG::Log(LOGDEBUG, "Key request successful size: %lu", keyRequestData.size());
  return true;
}

bool CWVCencSingleSampleDecrypterA::KeyUpdateRequest(bool waitKeys, bool skipSessionMessage)
{
  if (!GetKeyRequest(m_keyRequestData))
    return false;

  m_pssh.clear();
  m_optParams.clear();

  if (skipSessionMessage)
    return true;

  //! @todo: exists ways to wait callbacks without make uses of wait loop and thread sleep
  m_isKeyUpdateRequested = false;
  m_isKeyStatusNotified = false;
  if (!SendSessionMessage(m_keyRequestData))
    return false;

  if (waitKeys && m_keyRequestData.size() == 2) // Service Certificate call
  {
    for (unsigned int i(0); i < 100 && !m_isKeyUpdateRequested; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));

    if (m_isKeyUpdateRequested)
      KeyUpdateRequest(false, false);
    else
    {
      LOG::LogF(LOGERROR, "Timeout waiting for EVENT_KEYS_REQUIRED!");
      return false;
    }
  }

  // MediaDrm notifies the keys of the license from another thread,
  // they must be known before the session is checked for a KID
  if (waitKeys)
  {
    for (unsigned int i(0); i < 100 && !m_isKeyStatusNotified; ++i)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));

    if (!m_isKeyStatusNotified)
      LOG::LogF(LOGWARNING, "Timeout waiting for the key status of the license");
  }

  if (m_cdmAdapter->GetKeySystem() != DRM::KS_PLAYREADY)
  {
    int securityLevel = m_cdmAdapter->GetCDM()->getSecurityLevel(m_sessionIdVec);
    xbmc_jnienv()->ExceptionClear();
    LOG::Log(LOGDEBUG, "Security level: %d", securityLevel);

    std::map<std::string, std::string> keyStatus =
        m_cdmAdapter->GetCDM()->queryKeyStatus(m_sessionIdVec);
    LOG::Log(LOGDEBUG, "Key status (%ld):", keyStatus.size());
    for (auto const& ks : keyStatus)
    {
      LOG::Log(LOGDEBUG, "-> %s -> %s", ks.first.c_str(), ks.second.c_str());
    }
  }
  return true;
}

bool CWVCencSingleSampleDecrypterA::SendSessionMessage(const std::vector<uint8_t>& challenge)
{
  if (CSrvBroker::GetSettings().IsDebugLicense())
  {
    std::string fileName =
        STRING::ToUpper(DRM::KeySystemToUUIDstr(m_cdmAdapter->GetKeySystem())) + ".challenge";
    std::string debugFilePath = FILESYS::PathCombine(m_cdmAdapter->GetLibraryPath(), fileName);
    UTILS::FILESYS::SaveFile(debugFilePath, {challenge.cbegin(), challenge.cend()}, true);
  }

  const DRM::Config drmCfg = m_cdmAdapter->GetConfig();
  const DRM::Config::License& licConfig = drmCfg.license;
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
          !DRM::WvWrapLicense(reqData, challenge, m_sessionId, m_defaultKeyId, m_pssh,
                              licConfig.wrapper))
      {
        return false;
      }
    }
  }

  if (CSrvBroker::GetSettings().IsDebugLicense())
  {
    std::string fileName =
        STRING::ToUpper(DRM::KeySystemToUUIDstr(m_cdmAdapter->GetKeySystem())) + ".request";
    std::string debugFilePath = FILESYS::PathCombine(m_cdmAdapter->GetLibraryPath(), fileName);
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
  const bool isCertRequest = challenge.size() == 2 && challenge[0] == 0x08 && challenge[1] == 0x04;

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

  if (!isCertRequest)
  {
    if (m_cdmAdapter->GetKeySystem() == DRM::KS_PLAYREADY &&
        respData.find("<LicenseNonce>") == std::string::npos)
    {
      size_t dstPos = respData.find("</Licenses>");
      std::string challengeStr(challenge.cbegin(), challenge.cend());
      size_t srcPosS = challengeStr.find("<LicenseNonce>");
      if (dstPos != std::string::npos && srcPosS != std::string::npos)
      {
        LOG::Log(LOGDEBUG, "Injecting missing PlayReady <LicenseNonce> tag to license response");
        size_t srcPosE = challengeStr.find("</LicenseNonce>", srcPosS);
        if (srcPosE != std::string::npos)
          respData.insert(dstPos + 11, challengeStr.c_str() + srcPosS, srcPosE - srcPosS + 15);
      }
    }
  }

  if (CSrvBroker::GetSettings().IsDebugLicense())
  {
    std::string fileName = STRING::ToUpper(DRM::KeySystemToUUIDstr(m_cdmAdapter->GetKeySystem()));
    if (isCertRequest)
      fileName += ".cert.response";
    else
      fileName += ".response";

    std::string debugFilePath = FILESYS::PathCombine(m_cdmAdapter->GetLibraryPath(), fileName);
    FILESYS::SaveFile(debugFilePath, respData, true);
  }

  // if offline request, will return keysetid for offline keys, otherwise empty
  std::vector<uint8_t> keySetId = m_cdmAdapter->GetCDM()->provideKeyResponse(
      m_sessionIdVec, std::vector<uint8_t>(respData.data(), respData.data() + respData.size()));
  if (xbmc_jnienv()->ExceptionCheck())
  {
    LOG::LogF(LOGERROR, "MediaDrm: provideKeyResponse has raised an exception");
    xbmc_jnienv()->ExceptionClear();
    return false;
  }

  if (isCertRequest)
    m_cdmAdapter->SaveServiceCertificate();

  LOG::Log(LOGDEBUG, "License update successful");
  return true;
}

AP4_Result CWVCencSingleSampleDecrypterA::SetFragmentInfo(AP4_UI32 poolId,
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

  if (m_isKeyUpdateRequested)
    KeyUpdateRequest(false, false);

  return AP4_SUCCESS;
}

AP4_UI32 CWVCencSingleSampleDecrypterA::AddPool()
{
  for (size_t i(0); i < m_fragmentPool.size(); ++i)
    if (m_fragmentPool[i].m_nalLengthSize == 99)
    {
      m_fragmentPool[i].m_nalLengthSize = 0;
      return i;
    }
  m_fragmentPool.push_back(FINFO());
  m_fragmentPool.back().m_nalLengthSize = 0;
  return static_cast<AP4_UI32>(m_fragmentPool.size() - 1);
}


void CWVCencSingleSampleDecrypterA::RemovePool(AP4_UI32 poolId)
{
  m_fragmentPool[poolId].m_nalLengthSize = 99;
  m_fragmentPool[poolId].m_key.clear();
}

AP4_Result CWVCencSingleSampleDecrypterA::DecryptSampleData(AP4_UI32 poolId,
                                                           AP4_DataBuffer& dataIn,
                                                           AP4_DataBuffer& dataOut,
                                                           const AP4_UI08* iv,
                                                           unsigned int subsampleCount,
                                                           const AP4_UI16* bytesOfCleartextData,
                                                           const AP4_UI32* bytesOfEncryptedData,
                                                           DRM::DRMMediaType streamType)
{
  if (!m_cdmAdapter->GetCDM())
    return AP4_ERROR_INVALID_STATE;

  FINFO& fragInfo(m_fragmentPool[poolId]);

  if (fragInfo.m_nalLengthSize > 4)
  {
    LOG::LogF(LOGERROR, "Nalu length size > 4 not supported");
    return AP4_ERROR_NOT_SUPPORTED;
  }

  AP4_DataBuffer payload;
  std::vector<SubsampleEntry> rebuiltSubs;
  const bool convertAnnexB = fragInfo.capabilities.HasFlag(DRM::Capabilities::ANNEXB_REQUIRED);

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

    for (AP4_UI32 i = 0; i < subsOut; ++i)
    {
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
    fragInfo.m_annexbSpsPps.clear();
  }

  // Prefix (if IV) + raw payload
  dataOut.AppendData(payload.GetData(), payload.GetDataSize());

  return AP4_SUCCESS;
}

AP4_Result CWVCencSingleSampleDecrypterA::ConvertToAnnexBandInject(
    AP4_DataBuffer& dataIn,
    AP4_DataBuffer& dataOut,
    unsigned int subsampleCount,
    FINFO& fragInfo,
    const AP4_UI08* iv,
    const AP4_UI16* bytesOfCleartextData,
    const AP4_UI32* bytesOfEncryptedData,
    bool convertAnnexB,
    std::vector<SubsampleEntry>& rebuiltSubs)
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
      SubsampleEntry e;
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

      if (iv && curSub < rebuiltSubs.size())
      {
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

    if (!iv)
    {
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

      if (nalSize + fragInfo.m_nalLengthSize + nalUnitSum > summedBytes)
      {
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

  if (packetIn != packetInEnd || subsampleCount)
  {
    LOG::Log(LOGERROR, "NAL Unit definition incomplete (nls: %u) %u -> %u ",
             static_cast<unsigned>(fragInfo.m_nalLengthSize),
             static_cast<unsigned>(packetInEnd - packetIn), subsampleCount);
    return AP4_ERROR_NOT_SUPPORTED;
  }

  return AP4_SUCCESS;
}
