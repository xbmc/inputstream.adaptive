/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "decrypters/IDecrypter.h"

#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <kodi/platform/wasm/Eme.h>

class CEmeCencSingleSampleDecrypter;

/*!
 * \brief DRM of the browser Kodi runs in, through its Encrypted Media Extensions. Gets the
 * licence; the samples stay encrypted and the browser decrypts them when it plays them.
 */
class CEmeDecrypter : public DRM::IDecrypter
{
public:
  ~CEmeDecrypter() override;

  const std::string GetName() const override { return "Browser-EME"; }
  bool IsKeySystemSupported(std::string_view keySystem) override;
  std::shared_ptr<Adaptive_CencSingleSampleDecrypter> CreateSingleSampleDecrypter(
      const DRM::Config& config,
      const std::vector<uint8_t>& defaultKeyId,
      CryptoMode cryptoMode) override;
  void GetCapabilities(std::shared_ptr<Adaptive_CencSingleSampleDecrypter> decrypter,
                       const std::vector<uint8_t>& keyId,
                       DRM::Capabilities& caps,
                       DRM::DRMMediaType mediaType) override;
  std::optional<bool> HasLicenseKey(std::shared_ptr<Adaptive_CencSingleSampleDecrypter> decrypter,
                                    const std::vector<uint8_t>& keyId) override;
  std::string GetChallengeB64Data(
      std::shared_ptr<Adaptive_CencSingleSampleDecrypter> decrypter) override;

  bool OpenVideoDecoder(std::shared_ptr<Adaptive_CencSingleSampleDecrypter> decrypter,
                        const VIDEOCODEC_INITDATA* initData) override
  {
    return false;
  }
  VIDEOCODEC_RETVAL DecryptAndDecodeVideo(kodi::addon::CInstanceVideoCodec* codecInstance,
                                          const DEMUX_PACKET* sample) override
  {
    return VC_NONE;
  }
  VIDEOCODEC_RETVAL VideoFrameDataToPicture(kodi::addon::CInstanceVideoCodec* codecInstance,
                                            VIDEOCODEC_PICTURE* picture) override
  {
    return VC_NONE;
  }
  void ResetVideo() override {}
  void SetLibraryPath(std::string_view libraryPath) override { m_libraryPath = libraryPath; }
  std::string_view GetLibraryPath() const override { return m_libraryPath; }

private:
  //! Carries the messages of the running sessions, such as licence renewals, to the server.
  void AnswerMessages();

  kodi::platform::CInterfaceWasmEme m_eme;
  std::map<std::string, bool, std::less<>> m_keySystems;
  std::string m_libraryPath;

  std::mutex m_mutex;
  std::condition_variable m_wake;
  bool m_stop{false};
  std::vector<std::weak_ptr<CEmeCencSingleSampleDecrypter>> m_sessions;
  std::thread m_thread;
};
