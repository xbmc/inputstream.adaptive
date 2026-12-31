/*
 *  Copyright (C) 2023 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "DrmFactory.h"

#include "CompKodiProps.h"
#include "Helpers.h"
#include "clearkey/ClearKeyDecrypter.h"
#include "utils/Base64Utils.h"
#include "utils/StringUtils.h"
#include "utils/log.h"

#if defined(TARGET_WASM)
#include "eme/EmeDecrypter.h"
#endif
#if ANDROID
#include "widevineandroid/WVDecrypter.h"
#else
#if !defined(TARGET_DARWIN_EMBEDDED) && !defined(TARGET_WASM)
#include "widevine/WVDecrypter.h"
#endif
#endif

#include <kodi/addon-instance/inputstream/StreamCrypto.h>

using namespace UTILS;

namespace
{
// \brief Fill in missing drm configuration info with defaults
void FillDrmConfigDefaults(std::string_view keySystem, DRM::Config& cfg)
{
  auto& licCfg = cfg.license;

  if (keySystem == DRM::KS_WIDEVINE)
  {
    if (!licCfg.isHttpGetRequest)
    {
      if (!STRING::KeyExists(licCfg.reqHeaders, "Content-Type"))
        licCfg.reqHeaders["Content-Type"] = "application/octet-stream";
    }
  }
  else if (keySystem == DRM::KS_PLAYREADY)
  {
    if (!licCfg.isHttpGetRequest)
    {
      if (!STRING::KeyExists(licCfg.reqHeaders, "Content-Type"))
        licCfg.reqHeaders["Content-Type"] = "text/xml";
      if (!STRING::KeyExists(licCfg.reqHeaders, "SOAPAction"))
        licCfg.reqHeaders["SOAPAction"] =
            "http://schemas.microsoft.com/DRM/2007/03/protocols/AcquireLicense";
    }
  }
  else if (keySystem == DRM::KS_WISEPLAY)
  {
    if (!licCfg.isHttpGetRequest)
    {
      if (!STRING::KeyExists(licCfg.reqHeaders, "Content-Type"))
        licCfg.reqHeaders["Content-Type"] = "application/json";
    }
  }
}
} // unnamed namespace

DRM::Config DRM::CreateDRMConfig(std::string_view keySystem, const ADP::KODI_PROPS::DrmCfg& propCfg)
{
  DRM::Config cfg;

  cfg.keySystem = keySystem;
  cfg.isPersistentStorage = propCfg.isPersistentStorage;
  cfg.optKeyReqParams = propCfg.optKeyReqParams;

  auto& propLicCfg = propCfg.license;
  auto& licCfg = cfg.license;

  licCfg.serverCert = BASE64::Decode(propLicCfg.serverCert);
  licCfg.serverUri = propLicCfg.serverUri;
  licCfg.isHttpGetRequest = propLicCfg.isHttpGetRequest;

  if (!propLicCfg.reqData.empty() && !BASE64::IsValidBase64(propLicCfg.reqData))
  {
    LOG::LogF(LOGERROR, "The license \"req_data\" parameter must have data encoded as base 64.");
  }
  else
  {
    licCfg.reqData = propLicCfg.reqData;
  }

  licCfg.reqHeaders = propLicCfg.reqHeaders;
  licCfg.reqParams = propLicCfg.reqParams;
  licCfg.wrapper = propLicCfg.wrapper;
  licCfg.unwrapper = propLicCfg.unwrapper;
  licCfg.unwrapperParams = propLicCfg.unwrapperParams;
  licCfg.keys = propLicCfg.keys;

  FillDrmConfigDefaults(keySystem, cfg);

  return cfg;
}

std::shared_ptr<DRM::IDecrypter> DRM::FACTORY::GetDecrypter(STREAM_CRYPTO_KEY_SYSTEM keySystem)
{
  if (keySystem == STREAM_CRYPTO_KEY_SYSTEM_CLEARKEY)
  {
    return std::make_shared<CClearKeyDecrypter>();
  }
#if defined(TARGET_WASM)
  else if (keySystem == STREAM_CRYPTO_KEY_SYSTEM_WIDEVINE ||
           keySystem == STREAM_CRYPTO_KEY_SYSTEM_PLAYREADY)
  {
    return std::make_shared<CEmeDecrypter>();
  }
#endif
  else if (keySystem == STREAM_CRYPTO_KEY_SYSTEM_WIDEVINE)
  {
#if ANDROID
    return std::make_shared<CWVDecrypterA>();
#else
// Darwin embedded are apple platforms different than MacOS (e.g. IOS); like WebAssembly
// they cannot load the Widevine CDM library
#if !defined(TARGET_DARWIN_EMBEDDED) && !defined(TARGET_WASM)
    return std::make_shared<CWVDecrypter>();
#endif
#endif
  }
  else if (keySystem == STREAM_CRYPTO_KEY_SYSTEM_PLAYREADY ||
           keySystem == STREAM_CRYPTO_KEY_SYSTEM_WISEPLAY)
  {
#if ANDROID
    return std::make_shared<CWVDecrypterA>();
#endif
  }

  return nullptr;
}

std::vector<std::shared_ptr<DRM::IDecrypter>> DRM::FACTORY::GetDecrypters()
{
  std::vector<std::shared_ptr<DRM::IDecrypter>> drms;

  drms.emplace_back(std::make_shared<CClearKeyDecrypter>());

#if defined(TARGET_WASM)
  drms.emplace_back(std::make_shared<CEmeDecrypter>());
#endif

#if ANDROID
  drms.emplace_back(std::make_shared<CWVDecrypterA>());
#else
// Darwin embedded are apple platforms different than MacOS (e.g. IOS); like WebAssembly
// they cannot load the Widevine CDM library
#if !defined(TARGET_DARWIN_EMBEDDED) && !defined(TARGET_WASM)
  drms.emplace_back(std::make_shared<CWVDecrypter>());
#endif
#endif

  return drms;
}
