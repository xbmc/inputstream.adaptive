/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "EmeDecrypter.h"

#include "EmeCencSingleSampleDecrypter.h"
#include "decrypters/Helpers.h"
#include "utils/Base64Utils.h"
#include "utils/CryptoUtils.h"
#include "utils/log.h"

#include <chrono>
#include <thread>

using namespace UTILS;

namespace
{
constexpr auto PROBE_TIMEOUT = std::chrono::seconds(5);
constexpr auto POLL_INTERVAL = std::chrono::milliseconds(20);
constexpr auto MESSAGE_INTERVAL = std::chrono::seconds(1);
} // unnamed namespace

CEmeDecrypter::~CEmeDecrypter()
{
  if (!m_thread.joinable())
    return;
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_stop = true;
  }
  m_wake.notify_one();
  m_thread.join();
}

bool CEmeDecrypter::IsKeySystemSupported(std::string_view keySystem)
{
  if (keySystem != DRM::KS_WIDEVINE && keySystem != DRM::KS_PLAYREADY)
    return false;

  const auto known = m_keySystems.find(keySystem);
  if (known != m_keySystems.end())
    return known->second;

  const std::string name{keySystem};
  const auto end = std::chrono::steady_clock::now() + PROBE_TIMEOUT;
  int available = m_eme.ProbeKeySystem(name);
  while (available < 0 && std::chrono::steady_clock::now() < end)
  {
    std::this_thread::sleep_for(POLL_INTERVAL);
    available = m_eme.ProbeKeySystem(name);
  }
  LOG::Log(LOGDEBUG, "Browser key system %s: %s", name.c_str(),
           available == 1 ? "available" : "not available");
  m_keySystems.emplace(name, available == 1);
  return available == 1;
}

std::shared_ptr<Adaptive_CencSingleSampleDecrypter> CEmeDecrypter::CreateSingleSampleDecrypter(
    const DRM::Config& config, const std::vector<uint8_t>& defaultKeyId, CryptoMode cryptoMode)
{
  if (cryptoMode != CryptoMode::AES_CTR && cryptoMode != CryptoMode::AES_CBC)
  {
    LOG::LogF(LOGERROR, "Only \"cenc\" and \"cbcs\" encryptions are supported");
    return nullptr;
  }
  auto session = std::make_shared<CEmeCencSingleSampleDecrypter>(config, defaultKeyId, cryptoMode);
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_sessions.emplace_back(session);
  }
  if (!m_thread.joinable())
    m_thread = std::thread(&CEmeDecrypter::AnswerMessages, this);
  return session;
}

void CEmeDecrypter::AnswerMessages()
{
  std::unique_lock<std::mutex> lock(m_mutex);
  while (!m_wake.wait_for(lock, MESSAGE_INTERVAL, [this] { return m_stop; }))
  {
    std::erase_if(m_sessions, [](const auto& session) { return session.expired(); });
    const auto sessions = m_sessions;
    lock.unlock();
    for (const auto& weak : sessions)
    {
      if (const auto session = weak.lock())
        session->AnswerMessages();
    }
    lock.lock();
  }
}

void CEmeDecrypter::GetCapabilities(std::shared_ptr<Adaptive_CencSingleSampleDecrypter> decrypter,
                                    const std::vector<uint8_t>& keyId,
                                    DRM::Capabilities& caps,
                                    DRM::DRMMediaType mediaType)
{
  auto emeDecrypter = std::dynamic_pointer_cast<CEmeCencSingleSampleDecrypter>(decrypter);
  if (!emeDecrypter)
  {
    caps = {0, 0, 0};
    return;
  }
  emeDecrypter->GetCapabilities(keyId, caps);
}

std::optional<bool> CEmeDecrypter::HasLicenseKey(
    std::shared_ptr<Adaptive_CencSingleSampleDecrypter> decrypter,
    const std::vector<uint8_t>& keyId)
{
  auto emeDecrypter = std::dynamic_pointer_cast<CEmeCencSingleSampleDecrypter>(decrypter);
  if (!emeDecrypter)
    return std::nullopt;
  return emeDecrypter->HasKeyId(keyId);
}

std::string CEmeDecrypter::GetChallengeB64Data(
    std::shared_ptr<Adaptive_CencSingleSampleDecrypter> decrypter)
{
  auto emeDecrypter = std::dynamic_pointer_cast<CEmeCencSingleSampleDecrypter>(decrypter);
  if (!emeDecrypter)
    return "";
  return BASE64::Encode(emeDecrypter->GetChallengeData());
}
