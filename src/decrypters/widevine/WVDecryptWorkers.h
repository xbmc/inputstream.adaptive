/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <thread>
#include <vector>

#include <kodi/AddonBase.h>

/*!
 * \brief Worker threads to decrypt parts of one sample at the same time.
 */
class ATTR_DLL_LOCAL CWVDecryptWorkers
{
public:
  /*!
   * \brief Start the threads. Throws an exception if not a single thread can be started.
   */
  CWVDecryptWorkers();
  ~CWVDecryptWorkers();

  CWVDecryptWorkers(const CWVDecryptWorkers&) = delete;
  CWVDecryptWorkers& operator=(const CWVDecryptWorkers&) = delete;

  /*!
   * \brief Call func(0) ... func(jobs - 1) on the workers and wait until all calls have returned.
   * \return False if a call was ended by an exception, otherwise true.
   */
  bool Run(size_t jobs, const std::function<void(size_t)>& func);

private:
  void Process();

  std::vector<std::thread> m_threads;
  std::mutex m_runMutex; // One Run at a time
  std::mutex m_mutex; // Protects the members below
  std::condition_variable m_wake;
  std::condition_variable m_done;
  const std::function<void(size_t)>* m_func{nullptr};
  size_t m_jobs{0};
  size_t m_next{0};
  size_t m_pending{0};
  bool m_isFailed{false};
  bool m_stop{false};
};
