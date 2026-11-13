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
#include "utils/CurlUtils.h"
#include "utils/DigestMD5Utils.h"
#include "utils/FileUtils.h"
#include "utils/GUIUtils.h"
#include "utils/StringUtils.h"
#include "utils/Utils.h"
#include "utils/log.h"

#include <algorithm>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>

using namespace UTILS;

namespace
{
#ifdef TARGET_WEBOS
constexpr size_t DECRYPTION_SVP_MARGIN = 64;
#endif

// In-band key rotation: max wait for the CDM to open the new session
constexpr std::chrono::seconds RENEWAL_SESSION_WAIT{10};
constexpr std::chrono::milliseconds RENEWAL_SESSION_WAIT_STEP{100};
// Open sessions, the current one and the replaced ones. The keys of the replaced ones can be
// still needed by the samples buffered in the decoder, or by another stream that shares the
// decrypter and is in an older crypto period
constexpr size_t MAX_SESSIONS = 5;
// Max session messages kept while a session is being opened
constexpr size_t MAX_OPENING_MESSAGES = 4;

// The CDM adapter keeps the pending session promises by their ID, the decrypters of the
// streams share the adapter and can open sessions at the same time, so the IDs must be unique
std::atomic<uint32_t> g_promiseId{1};

// \brief Get the Data field of a PSSH box
std::vector<uint8_t> GetPsshData(const std::vector<uint8_t>& pssh)
{
  DRM::PSSH parser;
  return parser.Parse(pssh) ? parser.GetInitData() : std::vector<uint8_t>{};
}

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

CWVCencSingleSampleDecrypter::CWVCencSingleSampleDecrypter(
    IWVCdmAdapter<media::CdmAdapter>* cdmAdapter,
    const std::vector<uint8_t>& defaultKeyId,
    CryptoMode cryptoMode)
  : m_cdmAdapter(cdmAdapter),
    m_isDrained(true),
    m_defaultKeyId(defaultKeyId),
    m_keyRequests(defaultKeyId,
                  [this](const std::vector<uint8_t>& keyId) { return GetKeyStatusLocked(keyId); }),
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

  // Stop the in-band renewal worker first. A license HTTP request in progress is not
  // interrupted, the join waits for its end
  {
    std::lock_guard<std::mutex> lock(m_stateLock);
    m_isStopping = true;
  }
  m_requestsCv.notify_all();
  if (m_renewalThread.joinable())
    m_renewalThread.join();

  while (const SessionPtr session = GetCurrentSession())
    CloseSession(session);

  m_cdmAdapter->DetachObserver(this);
}

SResult CWVCencSingleSampleDecrypter::CreateSession(const std::vector<uint8_t>& pssh,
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

  if (CSrvBroker::GetSettings().IsDebugLicense())
  {
    std::string debugFilePath = FILESYS::PathCombine(m_cdmAdapter->GetLibraryPath(),
                                                     "EDEF8BA9-79D6-4ACE-A3C8-27DCD51D21ED.init");
    UTILS::FILESYS::SaveFile(debugFilePath, {pssh.cbegin(), pssh.cend()}, true);
  }

  std::lock_guard<std::mutex> action(m_sessionActionLock);

  std::vector<uint8_t> defaultKeyId;
  {
    std::lock_guard<std::mutex> lock(m_stateLock);
    defaultKeyId = m_defaultKeyId;
  }

  const SessionPtr session = OpenSession(pssh, defaultKeyId, std::nullopt);
  if (!session)
    return SResult::Error(GUI::GetLocalizedString(30303));

  {
    std::lock_guard<std::mutex> lock(m_stateLock);
    m_openingSession.reset();
    m_sessions.emplace_back(session);
    m_keyRequests.SetInitialPssh(GetPsshData(pssh), std::chrono::steady_clock::now());
  }

  if (skipSessionMessage)
    return SResult::Ok();

  //! @todo: this loop is not so clear
  while (HasChallenge(session) && SendSessionMessage(session))
    ;

  return SResult::Ok();
}

CWVCencSingleSampleDecrypter::SessionPtr CWVCencSingleSampleDecrypter::OpenSession(
    const std::vector<uint8_t>& pssh,
    const std::vector<uint8_t>& keyId,
    std::optional<std::chrono::seconds> timeout)
{
  const uint32_t pid = g_promiseId++;

  // prepare the promise before calling into CDM
  std::future<std::string> sessionFut = m_cdmAdapter->GetCDM()->PrepareSessionFuture(pid);

  {
    std::lock_guard<std::mutex> lock(m_stateLock);
    m_isOpeningSession = true;
  }

  m_cdmAdapter->GetCDM()->CreateSessionAndGenerateRequest(pid, cdm::SessionType::kTemporary,
                                                          cdm::InitDataType::kCenc, pssh.data(),
                                                          static_cast<uint32_t>(pssh.size()));

  std::string sessionId;
  try
  {
    // block until CDM resolves or rejects the promise. The Widevine CDM does it inside the call
    // above, the timeout is only a safeguard against a CDM that does not
    if (timeout.has_value())
    {
      const auto deadline = std::chrono::steady_clock::now() + *timeout;
      while (sessionFut.wait_for(RENEWAL_SESSION_WAIT_STEP) != std::future_status::ready)
      {
        if (m_isStopping || std::chrono::steady_clock::now() >= deadline)
          throw std::runtime_error("no answer from the CDM");
      }
    }
    sessionId = sessionFut.get(); // throws if CDM rejected
    if (sessionId.empty())
      LOG::LogF(LOGERROR, "No session ID available");
  }
  catch (const std::exception& e)
  {
    LOG::LogF(LOGERROR, "Session creation failed: %s", e.what());
  }

  SessionPtr session;
  std::lock_guard<std::mutex> lock(m_stateLock);
  if (!sessionId.empty())
  {
    session = std::make_shared<CdmSession>();
    session->id = sessionId;
    session->pssh = pssh;
    session->keyId = keyId;
    for (const auto& [msgSessionId, data] : m_openingMessages)
    {
      if (msgSessionId == sessionId)
        session->challenge = data;
    }
    LOG::LogF(LOGDEBUG, "Opened widevine session ID: %s", sessionId.c_str());
  }
  m_openingSession = session;
  m_isOpeningSession = false;
  m_openingMessages.clear();
  return session;
}

void CWVCencSingleSampleDecrypter::GetCapabilities(const std::vector<uint8_t>& keyId,
                                                   Capabilities& caps,
                                                   DRMMediaType mediaType)
{
  std::vector<uint8_t> firstKid;
  bool hasSession{false};
  {
    std::lock_guard<std::mutex> lock(m_stateLock);
    caps = {0, m_hdcpVersion, m_hdcpLimit};
    if (!caps.hdcpLimit)
      caps.hdcpLimit = m_resolutionLimit;
    hasSession = !m_sessions.empty();
    // The most recent usable key, otherwise the most recent one
    bool isUsable{false};
    for (auto session = m_sessions.crbegin(); session != m_sessions.crend() && !isUsable; ++session)
    {
      for (const DRM::KeyInfo& key : (*session)->keys)
      {
        isUsable = key.status == DRM::KeyStatus::USABLE;
        if (isUsable || firstKid.empty())
          firstKid = key.kid;
        if (isUsable)
          break;
      }
    }
  }

  if (!hasSession)
  {
    LOG::LogF(LOGDEBUG, "Session empty");
    caps.flags = Capabilities::INVALID_STATUS;
    return;
  }

  caps.flags = Capabilities::SUPPORTS_DECODING;

  if (firstKid.empty())
  {
    LOG::LogF(LOGDEBUG, "Keys empty");
    caps.flags = Capabilities::INVALID_STATUS;
    return;
  }

#ifdef TARGET_WEBOS
  LOG::LogF(LOGDEBUG, "Overriding settings to: SECURE_PATH | ANNEXB_REQUIRED | SECURE_DECODER");
  caps = {DRM::Capabilities::SECURE_PATH | DRM::Capabilities::ANNEXB_REQUIRED,
          DRM::Capabilities::SECURE_DECODER};
  caps.hdcpVersion = DRM::HDCP_V_MAX;
  return;
#endif

  if (caps.HasFlag(Capabilities::SUPPORTS_DECODING))
  {
    const AP4_UI32 poolId = AddPool();
    FINFO* fragInfo = GetPool(poolId);
    fragInfo->m_key = keyId.empty() ? firstKid : keyId;
    fragInfo->m_cryptoInfo.m_mode = m_EncryptionMode;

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

      // Ignore the unusable keys reported to OnKeyStatusChangeNotify when testing capabilities,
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
        // The decryption can have renewed the license, with another limit
        std::lock_guard<std::mutex> lock(m_stateLock);
        caps.hdcpLimit = m_resolutionLimit;
      }
    }
    catch (const std::exception& e)
    {
      LOG::LogF(LOGDEBUG, "Decrypt error, assuming secure path: %s", e.what());
      caps.flags |= (Capabilities::SECURE_PATH | Capabilities::ANNEXB_REQUIRED);
    }
    m_isTestingCapabilities = false;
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
  const SessionPtr session = GetCurrentSession();
  return session ? session->id : "";
}

CWVCencSingleSampleDecrypter::SessionPtr CWVCencSingleSampleDecrypter::GetCurrentSession()
{
  std::lock_guard<std::mutex> lock(m_stateLock);
  return m_sessions.empty() ? nullptr : m_sessions.back();
}

CWVCencSingleSampleDecrypter::SessionPtr CWVCencSingleSampleDecrypter::FindSessionLocked(
    const std::string& sessionId) const
{
  if (m_openingSession && m_openingSession->id == sessionId)
    return m_openingSession;

  auto it = std::find_if(m_sessions.cbegin(), m_sessions.cend(),
                         [&sessionId](const SessionPtr& item) { return item->id == sessionId; });
  return it == m_sessions.cend() ? nullptr : *it;
}

DRM::KeyStatus CWVCencSingleSampleDecrypter::GetKeyStatusLocked(
    const std::vector<uint8_t>& keyId) const
{
  // More sessions can have the key, the newest one has the current status
  auto findKey = [&keyId](const CdmSession& session) -> const DRM::KeyInfo*
  {
    auto it = std::find_if(session.keys.cbegin(), session.keys.cend(),
                           [&keyId](const DRM::KeyInfo& key) { return key.kid == keyId; });
    return it == session.keys.cend() ? nullptr : &*it;
  };

  if (m_openingSession)
  {
    if (const DRM::KeyInfo* key = findKey(*m_openingSession))
      return key->status;
  }
  for (auto session = m_sessions.crbegin(); session != m_sessions.crend(); ++session)
  {
    if (const DRM::KeyInfo* key = findKey(**session))
      return key->status;
  }
  return DRM::KeyStatus::UNKNOWN;
}

void CWVCencSingleSampleDecrypter::CloseSession(const SessionPtr& session)
{
  {
    // Its keys are dropped with it. If the playback goes back to them (seek backwards)
    // the license is requested again
    std::lock_guard<std::mutex> lock(m_stateLock);
    if (m_openingSession == session)
      m_openingSession.reset();
    auto it = std::find(m_sessions.begin(), m_sessions.end(), session);
    if (it != m_sessions.end())
    {
      m_sessions.erase(it);
      m_keyRequests.ForgetPssh(GetPsshData(session->pssh));
    }
    m_keyRequests.OnKeysChanged(); // A reader can be waiting for one of them
  }

  LOG::LogF(LOGDEBUG, "Closing widevine session ID: %s", session->id.c_str());
  m_cdmAdapter->GetCDM()->CloseSession(g_promiseId++, session->id.data(),
                                       static_cast<uint32_t>(session->id.size()));
  LOG::LogF(LOGDEBUG, "Widevine session ID %s closed", session->id.c_str());
}

AP4_DataBuffer CWVCencSingleSampleDecrypter::GetChallengeData()
{
  AP4_DataBuffer data;
  std::lock_guard<std::mutex> lock(m_stateLock);
  if (!m_sessions.empty() && !m_sessions.back()->challenge.empty())
  {
    const std::vector<uint8_t>& challenge = m_sessions.back()->challenge;
    data.SetData(challenge.data(), static_cast<AP4_Size>(challenge.size()));
  }
  return data;
}

void CWVCencSingleSampleDecrypter::CheckLicenseRenewal()
{
  // Called before every decrypt, by the audio and the video decoding threads.
  // Only try the lock: while another thread makes a license request, skip this round,
  // blocking would stall the decoding for the whole license HTTP round-trip
  std::unique_lock<std::mutex> action(m_sessionActionLock, std::try_to_lock);
  if (!action.owns_lock())
    return;

  // The CDM can ask to renew the license of any open session. The replaced ones come first,
  // each message of them is sent once and so they cannot delay the current session
  SessionPtr session;
  std::vector<uint8_t> challenge;
  bool isCurrent{false};
  {
    std::lock_guard<std::mutex> lock(m_stateLock);
    auto it = std::find_if(m_sessions.cbegin(), m_sessions.cend(),
                           [](const SessionPtr& item) { return !item->challenge.empty(); });
    if (it == m_sessions.cend())
      return;
    session = *it;
    challenge = session->challenge;
    isCurrent = session == m_sessions.back();
  }

  if (!SendSessionMessage(session) && !isCurrent)
  {
    // The server can refuse to renew an old key. Trying again before every decrypt would
    // stall the playback of the current key, the CDM sends another message if it needs to
    std::lock_guard<std::mutex> lock(m_stateLock);
    if (session->challenge == challenge)
      session->challenge.clear();
  }
}

bool CWVCencSingleSampleDecrypter::HasChallenge(const SessionPtr& session)
{
  std::lock_guard<std::mutex> lock(m_stateLock);
  return !session->challenge.empty();
}

bool CWVCencSingleSampleDecrypter::SendSessionMessage(const SessionPtr& session)
{
  // The CDM callbacks can set a new challenge meanwhile, work on a copy.
  // The ID and the PSSH of the session never change
  std::vector<uint8_t> challenge;
  std::vector<uint8_t> keyId;
  int hdcpLimit{0};
  uint16_t hdcpVersion{0};
  {
    std::lock_guard<std::mutex> lock(m_stateLock);
    challenge = session->challenge;
    keyId = session->keyId;
    hdcpLimit = m_hdcpLimit;
    hdcpVersion = m_hdcpVersion;
  }

  if (CSrvBroker::GetSettings().IsDebugLicense())
  {
    std::string debugFilePath = FILESYS::PathCombine(
        m_cdmAdapter->GetLibraryPath(), "EDEF8BA9-79D6-4ACE-A3C8-27DCD51D21ED.challenge");
    std::string data{challenge.cbegin(), challenge.cend()};
    UTILS::FILESYS::SaveFile(debugFilePath, data, true);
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
      else //! @todo: this fallback as plain text must be removed when the deprecated DRM properties are removed, and so replace it to return error
        reqData = licConfig.reqData;

      // Some services have a customized license server that require data to be wrapped with their formats (e.g. JSON).
      // Here we provide a built-in way to customize the license data to be sent, this avoid force add-ons to integrate
      // an HTTP server proxy to manage the license data request/response, and so use Kodi properties to set wrappers.
      if (m_cdmAdapter->GetKeySystem() == DRM::KS_WIDEVINE &&
          !DRM::WvWrapLicense(reqData, challenge, session->id, keyId, session->pssh,
                              licConfig.wrapper, drmCfg.isNewConfig))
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
  DRM::TranslateLicenseUrlPh(url, challenge, drmCfg.isNewConfig);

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
    std::lock_guard<std::mutex> lock(m_stateLock);
    m_resolutionLimit = DRM::ParseXLimitVideoHeader(resLimit);
  }

  // The first request could be the license certificate request
  // this request is done by sending a challenge of 2 bytes, 0x08 0x04 (CAQ=)
  //! @todo: compare data not only by size but also by bytes
  const bool isCertChallenge = challenge.size() == 2;
  const bool isCertRequest = isCertChallenge && respContentType == "application/octet-stream";
  {
    // The CDM can have set a new challenge (e.g. a renewal retry) during the request, keep it
    std::lock_guard<std::mutex> lock(m_stateLock);
    if (session->challenge == challenge)
      session->challenge.clear();
  }

  // Unwrap license response
  if (!licConfig.unwrapper.empty() && m_cdmAdapter->GetKeySystem() == DRM::KS_WIDEVINE)
  {
    std::string unwrappedData;
    // Some services have a customized license server that require data to be wrapped with their formats (e.g. JSON).
    // Here we provide a built-in way to unwrap the license data received, this avoid force add-ons to integrate
    // a HTTP server proxy to manage the license data request/response, and so use Kodi properties to set wrappers.
    if (!DRM::WvUnwrapLicense(licConfig.unwrapper, licConfig.unwrapperParams, respContentType,
                              respData, unwrappedData, hdcpLimit, hdcpVersion))
    {
      return false;
    }
    {
      std::lock_guard<std::mutex> lock(m_stateLock);
      m_hdcpLimit = hdcpLimit;
      m_hdcpVersion = hdcpVersion;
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
      g_promiseId++, session->id.data(), static_cast<uint32_t>(session->id.size()),
      reinterpret_cast<const uint8_t*>(respData.c_str()), static_cast<uint32_t>(respData.size()));

  bool isOpening;
  {
    std::lock_guard<std::mutex> lock(m_stateLock);
    if (!session->keys.empty())
    {
      LOG::Log(LOGDEBUG, "License update successful");
      return true;
    }
    // After the service certificate, the CDM makes the license request
    if (isCertChallenge && !session->challenge.empty())
      return true;
    isOpening = session == m_openingSession;
  }

  LOG::LogF(LOGERROR, "License update not successful (no keys)");
  if (!isOpening) // Otherwise closed by who is opening it
    CloseSession(session);
  return false;
}

void CWVCencSingleSampleDecrypter::OnNotify(const CdmMessage& message)
{
  if (message.type != CdmMessageType::SESSION_MESSAGE)
    return;

  std::lock_guard<std::mutex> lock(m_stateLock);
  const SessionPtr session = FindSessionLocked(message.sessionId);
  if (session)
    session->challenge = message.data;
  else if (m_isOpeningSession && m_openingMessages.size() < MAX_OPENING_MESSAGES)
    m_openingMessages.emplace_back(message.sessionId, message.data);
}

void CWVCencSingleSampleDecrypter::OnKeyStatusChangeNotify(const std::string& sessionId, const std::vector<DRM::KeyInfo>& keysInfo)
{
  // Updates the local status of session keys
  //! @todo: this code does not check keys that are no longer listed in the session, should to be removed
  std::lock_guard<std::mutex> lock(m_stateLock);
  const SessionPtr session = FindSessionLocked(sessionId);
  if (!session)
    return;

  for (const DRM::KeyInfo& keyInfo : keysInfo)
  {
    if (m_isTestingCapabilities && keyInfo.status != DRM::KeyStatus::USABLE)
      continue;

    LOG::Log(LOGDEBUG, "OnKeyStatusChangeNotify: KID %s, status %s",
             STRING::ToHexadecimal(keyInfo.kid).c_str(), KeyStatusToStr(keyInfo.status));

    auto keyFound = std::find(session->keys.begin(), session->keys.end(), keyInfo);
    if (keyFound != session->keys.end())
      *keyFound = keyInfo; // update properties
    else
      session->keys.emplace_back(keyInfo);
  }
  m_keyRequests.OnKeysChanged();
}

bool CWVCencSingleSampleDecrypter::HasKeyId(const std::vector<uint8_t>& keyid)
{
  if (keyid.empty())
    return false;

  std::lock_guard<std::mutex> lock(m_stateLock);
  const DRM::KeyStatus status = GetKeyStatusLocked(keyid);
  return status == DRM::KeyStatus::USABLE || status == DRM::KeyStatus::USABLE_IN_FUTURE ||
         status == DRM::KeyStatus::PENDING;
}

AP4_Result CWVCencSingleSampleDecrypter::SetFragmentInfo(AP4_UI32 poolId,
                                                         const std::vector<uint8_t>& keyId,
                                                         const AP4_UI08 nalLengthSize,
                                                         const std::vector<uint8_t>& annexbSpsPps,
                                                         DRM::Capabilities caps,
                                                         CryptoInfo cryptoInfo)
{
  FINFO* fragInfo = GetPool(poolId);
  if (!fragInfo)
    return AP4_ERROR_OUT_OF_RANGE;

  fragInfo->m_key = keyId;
  fragInfo->m_nalLengthSize = nalLengthSize;
  fragInfo->m_annexbSpsPps = annexbSpsPps;
  fragInfo->capabilities = caps;
  fragInfo->m_cryptoInfo = cryptoInfo;

  return AP4_SUCCESS;
}

AP4_UI32 CWVCencSingleSampleDecrypter::AddPool()
{
  std::lock_guard<std::mutex> lock(m_fragmentPoolLock);

  const AP4_UI32 poolId = m_nextPoolId++;
  m_fragmentPool.try_emplace(poolId);
  return poolId;
}

void CWVCencSingleSampleDecrypter::RemovePool(AP4_UI32 poolId)
{
  std::lock_guard<std::mutex> lock(m_fragmentPoolLock);
  m_fragmentPool.erase(poolId);
}

CWVCencSingleSampleDecrypter::FINFO* CWVCencSingleSampleDecrypter::GetPool(AP4_UI32 poolId)
{
  std::lock_guard<std::mutex> lock(m_fragmentPoolLock);

  auto itPool = m_fragmentPool.find(poolId);
  return itPool == m_fragmentPool.end() ? nullptr : &itPool->second;
}

void CWVCencSingleSampleDecrypter::LogDecryptError(const cdm::Status status,
                                                   const std::vector<uint8_t>& keyId)
{
  LOG::LogF(LOGDEBUG, "Decrypt failed with error code: %d and KID: %s", status,
            STRING::ToHexadecimal(keyId).c_str());
}

void CWVCencSingleSampleDecrypter::SetCdmSubsamples(const FINFO& fragInfo,
                                                    std::vector<cdm::SubsampleEntry>& subsamples,
                                                    bool isCbc)
{
  if (isCbc)
  {
    subsamples.resize(1);
    subsamples[0] = {0, fragInfo.m_decryptIn.GetDataSize()};
  }
  else
  {
    subsamples.push_back({0, fragInfo.m_decryptIn.GetDataSize()});
  }
}

void CWVCencSingleSampleDecrypter::RepackSubsampleData(const FINFO& fragInfo,
                                                       AP4_DataBuffer& dataIn,
                                                       AP4_DataBuffer& dataOut,
                                                       size_t& pos,
                                                       size_t& cipherPos,
                                                       const size_t subsamplePos,
                                                       const AP4_UI16* bytesOfCleartextData,
                                                       const AP4_UI32* bytesOfEncryptedData)
{
  dataOut.AppendData(dataIn.GetData() + pos, bytesOfCleartextData[subsamplePos]);
  pos += bytesOfCleartextData[subsamplePos];
  dataOut.AppendData(fragInfo.m_decryptOut.GetData() + cipherPos,
                     bytesOfEncryptedData[subsamplePos]);
  pos += bytesOfEncryptedData[subsamplePos];
  cipherPos += bytesOfEncryptedData[subsamplePos];
}

void CWVCencSingleSampleDecrypter::UnpackSubsampleData(FINFO& fragInfo,
                                                       AP4_DataBuffer& dataIn,
                                                       size_t& pos,
                                                       const size_t subsamplePos,
                                                       const AP4_UI16* bytesOfCleartextData,
                                                       const AP4_UI32* bytesOfEncryptedData)
{
  pos += bytesOfCleartextData[subsamplePos];
  fragInfo.m_decryptIn.AppendData(dataIn.GetData() + pos, bytesOfEncryptedData[subsamplePos]);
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

  FINFO* pool = GetPool(poolId);
  if (!pool)
  {
    LOG::LogF(LOGERROR, "Cannot decrypt data, the pool id %u does not exist", poolId);
    return AP4_ERROR_INVALID_PARAMETERS;
  }
  FINFO& fragInfo = *pool;

  if (fragInfo.capabilities.HasFlag(Capabilities::SECURE_PATH)) //we can not decrypt only
  {
    if (fragInfo.m_nalLengthSize > 4)
    {
      LOG::LogF(LOGERROR, "Nalu length size > 4 not supported");
      return AP4_ERROR_NOT_SUPPORTED;
    }

    // The prefix of an encrypted sample has a fixed size, its reader expects a 16 byte KID
    if (iv && fragInfo.m_key.size() != 16)
    {
      LOG::LogF(LOGDEBUG, "No Key");
      return AP4_ERROR_INVALID_PARAMETERS;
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

    fragInfo.m_decryptOut.Reserve(payload.GetDataSize() + dataOut.GetDataSize() +
                                  DECRYPTION_SVP_MARGIN);
    fragInfo.m_decryptOut.SetDataSize(0);

    CdmBuffer buf = &fragInfo.m_decryptOut;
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
    dataOut.AppendData(fragInfo.m_decryptOut.GetData(), fragInfo.m_decryptOut.GetDataSize());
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
    fragInfo.m_decryptIn.Reserve(dataIn.GetDataSize());
    fragInfo.m_decryptIn.SetDataSize(0);
    size_t decryptInPos = absPos;
    if (useCbcDecrypt)
    {
      UnpackSubsampleData(fragInfo, dataIn, decryptInPos, i, bytesOfCleartextData,
                          bytesOfEncryptedData);
    }
    else
    {
      for (size_t subsamplePos = 0; subsamplePos < subsampleCount; ++subsamplePos)
      {
        UnpackSubsampleData(fragInfo, dataIn, absPos, subsamplePos, bytesOfCleartextData,
                            bytesOfEncryptedData);
      }
    }

    if (fragInfo.m_decryptIn.GetDataSize() > 0) // remember to include when calling setcdmsubsamples
    {
      SetCdmSubsamples(fragInfo, subsamples, useCbcDecrypt);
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
    SetInput(cdmIn, fragInfo.m_decryptIn, 1, iv, fragInfo, subsamples);
    fragInfo.m_decryptOut.SetDataSize(fragInfo.m_decryptIn.GetDataSize());
    CdmBuffer buf = &fragInfo.m_decryptOut;
    CdmDecryptedBlock cdmOut;
    cdmOut.SetDecryptedBuffer(&buf);

    CheckLicenseRenewal();
    ret = m_cdmAdapter->GetCDM()->Decrypt(cdmIn, &cdmOut, ToCdmStreamType(streamType));

    if (ret == cdm::Status::kSuccess)
    {
      size_t cipherPos = 0;
      if (useCbcDecrypt)
      {
        RepackSubsampleData(fragInfo, dataIn, dataOut, absPos, cipherPos, i,
                            bytesOfCleartextData, bytesOfEncryptedData);
      }
      else
      {
        size_t absPos = 0;
        for (unsigned int i{0}; i < subsampleCount; ++i)
        {
          RepackSubsampleData(fragInfo, dataIn, dataOut, absPos, cipherPos, i,
                              bytesOfCleartextData, bytesOfEncryptedData);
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
    // In-band key rotation: the license of the key is being requested. This only avoids
    // the error log, the packet is dropped anyway
    {
      std::lock_guard<std::mutex> lock(m_stateLock);
      if (m_keyRequests.IsKeyPending(
              {inputBuffer.key_id, inputBuffer.key_id + inputBuffer.key_id_size}))
        return VC_NONE;
    }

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
  std::lock_guard<std::mutex> lock(m_stateLock);
  m_defaultKeyId = keyId;
  m_keyRequests.SetDefaultKeyId(keyId);
  if (!m_sessions.empty())
    m_sessions.back()->keyId = keyId;
}

void CWVCencSingleSampleDecrypter::AddKeyId(const std::vector<uint8_t>& keyId)
{
  DRM::KeyInfo key;
  key.kid = keyId;
  key.status = DRM::KeyStatus::USABLE;

  std::lock_guard<std::mutex> lock(m_stateLock);
  if (m_sessions.empty())
    return;
  std::vector<DRM::KeyInfo>& keys = m_sessions.back()->keys;
  if (std::find(keys.begin(), keys.end(), key) == keys.end())
    keys.push_back(key);
}

void CWVCencSingleSampleDecrypter::OnFragmentDrmInfo(
    const std::vector<uint8_t>& keyId,
    bool isSeigKid,
    const std::vector<std::vector<uint8_t>>& psshList)
{
  {
    std::lock_guard<std::mutex> lock(m_stateLock);
    const auto now = std::chrono::steady_clock::now();
    if (!m_keyRequests.AddFragment(keyId, isSeigKid, psshList, now))
      return;

    if (!StartRenewalThreadLocked())
    {
      m_keyRequests.CancelRequests(now);
      return;
    }
  }
  m_requestsCv.notify_one();
}

std::shared_future<void> CWVCencSingleSampleDecrypter::GetPendingKey(
    const std::vector<uint8_t>& keyId)
{
  std::lock_guard<std::mutex> lock(m_stateLock);
  return m_keyRequests.GetPendingKey(keyId);
}

bool CWVCencSingleSampleDecrypter::StartRenewalThreadLocked()
{
  // Started with the first request, it runs until the destructor joins it
  if (m_renewalThread.joinable())
    return true;

  try
  {
    m_renewalThread = std::thread(&CWVCencSingleSampleDecrypter::RenewalThreadLoop, this);
  }
  catch (const std::system_error& e)
  {
    LOG::LogF(LOGERROR, "Cannot start the license renewal thread: %s", e.what());
    return false;
  }
  return true;
}

void CWVCencSingleSampleDecrypter::RenewalThreadLoop()
{
  std::unique_lock<std::mutex> lock(m_stateLock);
  while (!m_isStopping)
  {
    const auto request = m_keyRequests.TakeRequest(std::chrono::steady_clock::now());
    if (request.has_value())
    {
      lock.unlock();
      const bool isSuccess = RenewSession(*request);
      lock.lock();
      m_keyRequests.FinishRequest(request->psshData, isSuccess, std::chrono::steady_clock::now());
    }
    else if (const auto nextTime = m_keyRequests.GetNextRequestTime())
      m_requestsCv.wait_until(lock, *nextTime);
    else
      m_requestsCv.wait(lock);
  }
}

bool CWVCencSingleSampleDecrypter::IsRenewedLocked(const CdmSession& session,
                                                   const CWVKeyRequests::Request& request) const
{
  // On an early request the key of the fragment can be of another session,
  // the license brings the key of the next crypto period
  return std::any_of(session.keys.cbegin(), session.keys.cend(),
                     [](const DRM::KeyInfo& key) { return DRM::IsKeyGranted(key.status); }) &&
         (!request.isKeyExpected || DRM::IsKeyGranted(GetKeyStatusLocked(request.keyId)));
}

bool CWVCencSingleSampleDecrypter::RenewSession(const CWVKeyRequests::Request& request)
{
  const std::string kidHex = STRING::ToHexadecimal(request.keyId);
  const std::vector<uint8_t> pssh = DRM::PSSH::Make(DRM::ID_WIDEVINE, {}, request.psshData);
  if (pssh.size() < 4 || pssh.size() > 4096)
  {
    LOG::LogF(LOGERROR, "Unexpected PSSH size (%zu) for KID %s", pssh.size(), kidHex.c_str());
    return false;
  }

  LOG::LogF(LOGDEBUG, "Requesting the license for KID %s (attempt %d)", kidHex.c_str(),
            request.attempt);

  // The automatic license renewal of the open sessions (CheckLicenseRenewal) skips
  // its turn meanwhile
  std::lock_guard<std::mutex> action(m_sessionActionLock);

  const SessionPtr session = OpenSession(pssh, request.keyId, RENEWAL_SESSION_WAIT);
  if (!session)
    return false;

  // Same loop as CreateSession, the first request can be the service certificate request
  while (!m_isStopping && HasChallenge(session) && SendSessionMessage(session))
    ;

  bool isRenewed{false};
  SessionPtr oldSession;
  {
    // The CDM has reported the keys inside the license update call
    std::lock_guard<std::mutex> lock(m_stateLock);
    isRenewed = !m_isStopping && IsRenewedLocked(*session, request);
    if (isRenewed)
    {
      m_openingSession.reset();
      if (m_sessions.size() >= MAX_SESSIONS)
      {
        // Close the oldest one, but not when it has the key of the fragment. The first session
        // is never closed: it has the default key, that can be used by another stream that
        // shares the decrypter without key rotation and so never requests it again
        auto it = std::find_if(m_sessions.cbegin() + 1, m_sessions.cend(),
                               [&request](const SessionPtr& item)
                               {
                                 return std::none_of(item->keys.cbegin(), item->keys.cend(),
                                                     [&request](const DRM::KeyInfo& key)
                                                     { return key.kid == request.fragmentKeyId; });
                               });
        oldSession = it == m_sessions.cend() ? m_sessions[1] : *it;
      }
      m_sessions.emplace_back(session);
    }
  }

  if (!isRenewed)
  {
    if (!m_isStopping)
      LOG::LogF(LOGERROR, "No usable key in the license for KID %s", kidHex.c_str());
    CloseSession(session);
    return false;
  }

  if (oldSession)
    CloseSession(oldSession);

  LOG::LogF(LOGDEBUG, "License received for KID %s, session ID: %s", kidHex.c_str(),
            session->id.c_str());
  return true;
}
