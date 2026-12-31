/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "EmeCencSingleSampleDecrypter.h"

#include "decrypters/HelperWv.h"
#include "decrypters/Helpers.h"
#include "utils/Base64Utils.h"
#include "utils/CurlUtils.h"
#include "utils/GUIUtils.h"
#include "utils/StringUtils.h"
#include "utils/log.h"

#include <algorithm>
#include <chrono>
#include <thread>

using namespace UTILS;

namespace
{
constexpr auto SESSION_TIMEOUT = std::chrono::seconds(10);
constexpr auto POLL_INTERVAL = std::chrono::milliseconds(20);
// A licence can take more than one exchange, such as a service certificate first.
constexpr int MAX_EXCHANGES = 4;
constexpr size_t MESSAGE_SIZE = 16 * 1024;

// Ruled out by the screen (HDCP) or by the security level of the browser, which Chrome reports
// as an internal error.
bool IsRestricted(WASM_EME_KEY_STATUS status)
{
  return status == WASM_EME_KEY_STATUS_OUTPUT_RESTRICTED ||
         status == WASM_EME_KEY_STATUS_INTERNAL_ERROR;
}
} // unnamed namespace

CEmeCencSingleSampleDecrypter::CEmeCencSingleSampleDecrypter(
    const DRM::Config& config, const std::vector<uint8_t>& defaultKeyId, CryptoMode cryptoMode)
  : m_config(config), m_defaultKeyId(defaultKeyId), m_cryptoMode(cryptoMode)
{
  SetParentIsOwner(false);
}

CEmeCencSingleSampleDecrypter::~CEmeCencSingleSampleDecrypter()
{
  if (m_handle > 0)
    m_eme.CloseSession(m_handle);
}

SResult CEmeCencSingleSampleDecrypter::CreateSession(const std::vector<uint8_t>& pssh,
                                                     std::string_view licenseUrl,
                                                     bool skipSessionMessage)
{
  if (!DRM::IsValidPsshHeader(pssh))
  {
    LOG::LogF(LOGERROR, "Cannot request license, the init data is not a PSSH");
    return SResult::Error(GUI::GetLocalizedString(30303));
  }
  m_pssh = pssh;
  m_licenseUrl = licenseUrl;

  const std::vector<uint8_t>& certificate = m_config.license.serverCert;
  if (!certificate.empty())
    m_eme.SetServerCertificate(m_config.keySystem, certificate);
  m_handle = m_eme.CreateSession(m_config.keySystem, "cenc", pssh);
  // Kodi marks the tracks as protected before it sees an encrypted sample.
  m_sessionId = "eme_" + std::to_string(m_handle) +
                (m_cryptoMode == CryptoMode::AES_CBC ? ":cbcs:" : ":cenc:") +
                STRING::ToHexadecimal(m_defaultKeyId);

  if (!ReadMessage(m_challenge))
  {
    LOG::LogF(LOGERROR, "The browser gave no license request for %s", m_config.keySystem.c_str());
    return SResult::Error(GUI::GetLocalizedString(30303));
  }
  LOG::Log(LOGDEBUG, "Browser session %s, license request of %zu bytes", m_sessionId.c_str(),
           m_challenge.size());
  if (skipSessionMessage)
    return SResult::Ok();

  std::vector<uint8_t> message = m_challenge;
  for (int exchange = 0; exchange < MAX_EXCHANGES; ++exchange)
  {
    std::vector<uint8_t> response;
    if (!RequestLicense(message, response))
      return SResult::Error(GUI::GetLocalizedString(30303));
    if (!m_eme.Update(m_handle, response))
      break;
    const int result = WaitForKeys(message);
    if (result == 1)
    {
      m_hasKeys = true;
      return SResult::Ok();
    }
    if (result < 0)
      break;
  }
  LOG::LogF(LOGERROR, "The browser did not take the license");
  return SResult::Error(GUI::GetLocalizedString(30303));
}

int CEmeCencSingleSampleDecrypter::NextMessage(std::vector<uint8_t>& message)
{
  message.resize(MESSAGE_SIZE);
  ssize_t size = m_eme.ReadMessage(m_handle, message);
  if (size > static_cast<ssize_t>(message.size()))
  {
    message.resize(size);
    size = m_eme.ReadMessage(m_handle, message);
  }
  message.resize(std::max<ssize_t>(size, 0));
  if (size == 0)
    return 0;
  return size > 0 ? 1 : -1;
}

bool CEmeCencSingleSampleDecrypter::ReadMessage(std::vector<uint8_t>& message)
{
  const auto end = std::chrono::steady_clock::now() + SESSION_TIMEOUT;
  int result = NextMessage(message);
  while (result == 0 && std::chrono::steady_clock::now() < end)
  {
    std::this_thread::sleep_for(POLL_INTERVAL);
    result = NextMessage(message);
  }
  return result == 1;
}

int CEmeCencSingleSampleDecrypter::WaitForKeys(std::vector<uint8_t>& message)
{
  const auto end = std::chrono::steady_clock::now() + SESSION_TIMEOUT;
  while (std::chrono::steady_clock::now() < end)
  {
    const WASM_EME_KEY_STATUS status = m_eme.KeyStatus(m_handle, m_defaultKeyId);
    if (status == WASM_EME_KEY_STATUS_SESSION_FAILED)
      return -1;
    if (status != WASM_EME_KEY_STATUS_NO_KEYS && status != WASM_EME_KEY_STATUS_PENDING)
      return 1;
    const int next = NextMessage(message);
    if (next != 0)
      return next < 0 ? -1 : 0;
    std::this_thread::sleep_for(POLL_INTERVAL);
  }
  return -1;
}

void CEmeCencSingleSampleDecrypter::AnswerMessages()
{
  if (!m_hasKeys)
    return;
  std::vector<uint8_t> message;
  std::vector<uint8_t> response;
  while (NextMessage(message) == 1)
  {
    LOG::Log(LOGDEBUG, "Browser session %s, renewal request of %zu bytes", m_sessionId.c_str(),
             message.size());
    // The browser asks again if this fails.
    if (RequestLicense(message, response))
      m_eme.Update(m_handle, response);
  }
}

bool CEmeCencSingleSampleDecrypter::RequestLicense(const std::vector<uint8_t>& challenge,
                                                   std::vector<uint8_t>& response)
{
  const DRM::Config::License& licConfig = m_config.license;
  std::string url = licConfig.serverUri.empty() ? m_licenseUrl : licConfig.serverUri;
  if (url.empty())
  {
    LOG::LogF(LOGERROR, "The DRM license server url has not been configured");
    return false;
  }

  std::string reqData;
  if (!licConfig.isHttpGetRequest)
  {
    if (licConfig.reqData.empty())
      reqData.assign(challenge.cbegin(), challenge.cend());
    else
    {
      if (!BASE64::IsValidBase64(licConfig.reqData))
      {
        LOG::Log(LOGERROR, "The license request data is not in a valid base64 format");
        return false;
      }
      reqData = BASE64::DecodeToStr(licConfig.reqData);
      if (!DRM::WvWrapLicense(reqData, challenge, m_sessionId, m_defaultKeyId, m_pssh,
                              licConfig.wrapper))
        return false;
    }
  }

  DRM::TranslateLicenseUrlPh(url, challenge);
  CURL::CUrl curl{url, reqData};
  if (m_config.keySystem == DRM::KS_PLAYREADY)
    curl.AddHeader("Content-Type", "text/xml; charset=utf-8");
  curl.AddHeaders(licConfig.reqHeaders);

  const int statusCode = curl.Open();
  if (statusCode == -1 || statusCode >= 400)
  {
    LOG::Log(LOGERROR, "License server returned failure (HTTP error %i)", statusCode);
    return false;
  }
  std::string respData;
  if (curl.Read(respData) == CURL::ReadStatus::ERROR)
  {
    LOG::LogF(LOGERROR, "Cannot read license server response");
    return false;
  }

  // A PlayReady licence is XML itself, which must not be taken for a wrapper.
  const bool isPlayReadyXml = m_config.keySystem == DRM::KS_PLAYREADY &&
                              STRING::StartsWith(respData, "<") &&
                              STRING::Contains(respData, "AcquireLicenseResponse");
  int hdcpLimit = m_hdcpLimit;
  if (!licConfig.unwrapper.empty() && !isPlayReadyXml)
  {
    std::string unwrappedData;
    uint16_t hdcpVersion = m_hdcpVersion;
    if (!DRM::WvUnwrapLicense(licConfig.unwrapper, licConfig.unwrapperParams,
                              curl.GetResponseHeader("Content-Type"), respData, unwrappedData,
                              hdcpLimit, hdcpVersion))
      return false;
    respData = unwrappedData;
    m_hdcpVersion = hdcpVersion;
  }
  if (hdcpLimit == 0)
    hdcpLimit = DRM::ParseXLimitVideoHeader(curl.GetResponseHeader("X-Limit-Video"));
  m_hdcpLimit = hdcpLimit;
  response.assign(respData.cbegin(), respData.cend());
  return true;
}

bool CEmeCencSingleSampleDecrypter::HasKeyId(const std::vector<uint8_t>& keyId)
{
  if (m_handle <= 0)
    return false;
  const WASM_EME_KEY_STATUS status = m_eme.KeyStatus(m_handle, keyId);
  return status == WASM_EME_KEY_STATUS_USABLE || status == WASM_EME_KEY_STATUS_OUTPUT_DOWNSCALED ||
         IsRestricted(status);
}

void CEmeCencSingleSampleDecrypter::GetCapabilities(const std::vector<uint8_t>& keyId,
                                                    DRM::Capabilities& caps)
{
  // The samples go to Kodi as they are, MP4 framing included.
  caps = {DRM::Capabilities::SECURE_PATH, m_hdcpVersion, m_hdcpLimit};
  if (IsRestricted(m_eme.KeyStatus(m_handle, keyId)))
    caps.flags |= DRM::Capabilities::HDCP_RESTRICTED;
}

AP4_UI32 CEmeCencSingleSampleDecrypter::AddPool()
{
  const AP4_UI32 poolId = m_nextPoolId++;
  m_pool[poolId];
  return poolId;
}

void CEmeCencSingleSampleDecrypter::RemovePool(AP4_UI32 poolId)
{
  m_pool.erase(poolId);
}

AP4_Result CEmeCencSingleSampleDecrypter::SetFragmentInfo(AP4_UI32 poolId,
                                                          const std::vector<uint8_t>& keyId,
                                                          const AP4_UI08 nalLengthSize,
                                                          const std::vector<uint8_t>& annexbSpsPps,
                                                          DRM::Capabilities caps,
                                                          CryptoInfo cryptoInfo)
{
  const auto pool = m_pool.find(poolId);
  if (pool == m_pool.end())
    return AP4_ERROR_OUT_OF_RANGE;
  if (keyId.size() != 16)
    return AP4_ERROR_INVALID_PARAMETERS;
  pool->second = keyId;
  return AP4_SUCCESS;
}

AP4_Result CEmeCencSingleSampleDecrypter::DecryptSampleData(AP4_UI32 poolId,
                                                            AP4_DataBuffer& dataIn,
                                                            AP4_DataBuffer& dataOut,
                                                            const AP4_UI08* iv,
                                                            unsigned int subsampleCount,
                                                            const AP4_UI16* bytesOfCleartextData,
                                                            const AP4_UI32* bytesOfEncryptedData,
                                                            DRM::DRMMediaType streamType)
{
  dataOut.SetDataSize(0);
  if (iv)
  {
    const auto pool = m_pool.find(poolId);
    if (pool == m_pool.end() || pool->second.size() != 16)
      return AP4_ERROR_INVALID_STATE;

    // What CInputStreamAdaptive::DemuxRead() expects in front of an encrypted sample:
    // [count:32][clear[]:16*N][cipher[]:32*N][IV:16][key ID:16]
    const AP4_UI16 noClear = 0;
    const AP4_UI32 allEncrypted = dataIn.GetDataSize();
    if (subsampleCount == 0)
    {
      subsampleCount = 1;
      bytesOfCleartextData = &noClear;
      bytesOfEncryptedData = &allEncrypted;
    }
    const AP4_UI32 count = subsampleCount;
    dataOut.AppendData(reinterpret_cast<const AP4_Byte*>(&count), sizeof(count));
    dataOut.AppendData(reinterpret_cast<const AP4_Byte*>(bytesOfCleartextData),
                       count * sizeof(AP4_UI16));
    dataOut.AppendData(reinterpret_cast<const AP4_Byte*>(bytesOfEncryptedData),
                       count * sizeof(AP4_UI32));
    dataOut.AppendData(iv, 16);
    dataOut.AppendData(pool->second.data(), 16);
  }
  dataOut.AppendData(dataIn.GetData(), dataIn.GetDataSize());
  return AP4_SUCCESS;
}
