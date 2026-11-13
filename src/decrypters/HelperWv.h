/*
 *  Copyright (C) 2024 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#ifdef INPUTSTREAM_TEST_BUILD
#include "test/KodiStubs.h"
#else
#include <kodi/AddonBase.h>
#endif

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// forward
namespace DRM
{
struct Config;
}

//! @todo: cleanup to extend the namespace to the other things
namespace DRM
{
enum class KeyStatus
{
  UNKNOWN,
  USABLE,
  EXPIRED,
  OUTPUT_NOT_ALLOWED,
  PENDING,
  INTERNAL_ERROR,
  USABLE_IN_FUTURE
};

struct KeyInfo
{
  bool operator==(KeyInfo const& other) const { return kid == other.kid; };
  std::vector<uint8_t> kid;
  KeyStatus status{KeyStatus::UNKNOWN};
};

const char* KeyStatusToStr(const KeyStatus status);

// \brief Check if a license has granted a key. A restricted key (e.g. HDCP) or a key of a
//        future crypto period is not usable, but requesting the license again changes nothing
bool IsKeyGranted(const KeyStatus status);

} // namespace DRM

enum class CdmMessageType
{
  UNKNOWN,
  SESSION_MESSAGE,
  EVENT_KEY_REQUIRED,
};

struct CdmMessage
{
  std::string sessionId;
  CdmMessageType type{CdmMessageType::UNKNOWN};
  std::vector<uint8_t> data;
  uint32_t status{0};
};

class ATTR_DLL_LOCAL IWVObserver // Observer called by IWVSubject interface
{
public:
  virtual ~IWVObserver() = default;
  virtual void OnNotify(const CdmMessage& message) = 0;
  virtual void OnKeyStatusChangeNotify(const std::string& sessionId,
                                       const std::vector<DRM::KeyInfo>& keysInfo) = 0;
};

class ATTR_DLL_LOCAL IWVSubject // Subject to make callbacks to IWVObserver interfaces
{
public:
  virtual ~IWVSubject() = default;
  virtual void AttachObserver(IWVObserver* observer) = 0;
  virtual void DetachObserver(IWVObserver* observer) = 0;
  virtual void NotifyObservers(const CdmMessage& message) = 0;
  virtual void NotifyOnKeyStatusChange(const std::string& sessionId,
                                       const std::vector<DRM::KeyInfo>& keysInfo) = 0;
};

template<class T>
class ATTR_DLL_LOCAL IWVCdmAdapter : public IWVSubject
{
public:
  virtual ~IWVCdmAdapter() = default;

  virtual std::shared_ptr<T> GetCDM() = 0;

  virtual const DRM::Config& GetConfig() = 0;

  virtual void SetCodecInstance(void* instance) {}
  virtual void ResetCodecInstance() {}

  virtual std::string_view GetKeySystem() = 0;

  virtual std::string_view GetLibraryPath() const { return ""; }
  //! @todo: add here this method for convenience needed investigate better to better cleanup,
  //! also Load/Save certificate methods need a full code cleanup
  virtual void SaveServiceCertificate() {}
};

namespace DRM
{

/*!
 * \brief Generate a synthesized Widevine PSSH.
 *        (WidevinePsshData as google protobuf format
 *        https://github.com/devine-dl/pywidevine/blob/master/pywidevine/license_protocol.proto)
 * \param kid The KeyId
 * \param contentIdData Custom content for the "content_id" field as bytes
 *                      Placeholders allowed:
 *                      {KID} To inject the KID as bytes
 *                      {UUID} To inject the KID as UUID string format
 * \return The pssh if has success, otherwise empty value.
 */
std::vector<uint8_t> MakeWidevinePsshData(const std::vector<std::vector<uint8_t>>& keyIds,
                                          std::vector<uint8_t> contentIdData);

/*!
 * \brief Get the key ids from the Data field of a Widevine PSSH box
 *        (WidevinePsshData as google protobuf format
 *        https://github.com/devine-dl/pywidevine/blob/master/pywidevine/license_protocol.proto)
 *        Malformed data does not read out of bounds, the parsing stops at the bad field.
 * \param wvPsshData The PSSH Data field (without the box header)
 * \param keyIds[OUT] The key ids found, in order
 * \param hasCryptoPeriodIndex[OUT][OPT] Set true if the crypto_period_index field
 *        (key rotation) is found, otherwise false
 */
void ParseWidevinePssh(const std::vector<uint8_t>& wvPsshData,
                       std::vector<std::vector<uint8_t>>& keyIds,
                       bool* hasCryptoPeriodIndex = nullptr);

bool WvWrapLicense(std::string& data,
                   const std::vector<uint8_t>& challenge,
                   std::string_view sessionId,
                   const std::vector<uint8_t>& kid,
                   const std::vector<uint8_t>& pssh,
                   std::string_view wrapper,
                   const bool isNewConfig);

bool WvUnwrapLicense(std::string_view wrapper,
                     const std::map<std::string, std::string>& params,
                     std::string_view contentType,
                     std::string data,
                     std::string& dataOut,
                     int& hdcpResLimit,
                     uint16_t& hdcpVerLimit);

void TranslateLicenseUrlPh(std::string& url,
                           const std::vector<uint8_t>& challenge,
                           const bool isNewConfig);

/*!
 * \brief Parse the value of "X-Limit-Video" HTTP header.
 * \param value The header value
 * \return The value of "max" parameter, otherwise 0
 */
int ParseXLimitVideoHeader(std::string_view value);

} // namespace DRM
