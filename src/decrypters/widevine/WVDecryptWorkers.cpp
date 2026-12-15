/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "WVDecryptWorkers.h"

#include <algorithm>
#include <exception>

namespace
{
constexpr unsigned int MAX_THREADS = 4;
} // unnamed namespace

CWVDecryptWorkers::CWVDecryptWorkers()
{
  const unsigned int count = std::clamp(std::thread::hardware_concurrency(), 1U, MAX_THREADS);

  m_threads.reserve(count);
  try
  {
    for (unsigned int i = 0; i < count; ++i)
      m_threads.emplace_back(&CWVDecryptWorkers::Process, this);
  }
  catch (const std::exception&)
  {
    // Continue with the threads that have been started, if any
    if (m_threads.empty())
      throw;
  }
}

CWVDecryptWorkers::~CWVDecryptWorkers()
{
  {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_stop = true;
  }
  m_wake.notify_all();
  for (auto& thread : m_threads)
    thread.join();
}

bool CWVDecryptWorkers::Run(size_t jobs, const std::function<void(size_t)>& func)
{
  std::lock_guard<std::mutex> runLock(m_runMutex);
  std::unique_lock<std::mutex> lock(m_mutex);
  m_func = &func;
  m_jobs = jobs;
  m_next = 0;
  m_pending = jobs;
  m_isFailed = false;
  m_wake.notify_all();
  m_done.wait(lock, [this] { return m_pending == 0; });
  m_func = nullptr;
  return !m_isFailed;
}

void CWVDecryptWorkers::Process()
{
  std::unique_lock<std::mutex> lock(m_mutex);
  while (true)
  {
    m_wake.wait(lock, [this] { return m_stop || (m_func && m_next < m_jobs); });
    if (m_stop)
      return;

    const size_t job = m_next++;
    const auto& func = *m_func;
    lock.unlock();
    bool isFailed{false};
    try
    {
      func(job);
    }
    catch (...)
    {
      // An exception must not leave the thread, Run reports the failure
      isFailed = true;
    }
    lock.lock();

    if (isFailed)
      m_isFailed = true;
    if (--m_pending == 0)
      m_done.notify_all();
  }
}
