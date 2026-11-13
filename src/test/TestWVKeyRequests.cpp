/*
 *  Copyright (C) 2026 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "../decrypters/widevine/WVKeyRequests.h"

#include <chrono>
#include <map>

#include <gtest/gtest.h>

using namespace std::chrono_literals;
using DRM::KeyStatus;

class WVKeyRequestsTest : public ::testing::Test
{
protected:
  using Data = std::vector<uint8_t>;

  static Data Kid(uint8_t value) { return Data(16, value); }

  // PSSH data with KIDs and a crypto_period_index
  static Data Pssh(const std::vector<Data>& kids, uint8_t period)
  {
    Data data = kids.empty() ? Data{} : DRM::MakeWidevinePsshData(kids, {});
    data.insert(data.end(), {0x38, period});
    return data;
  }

  static bool IsReady(const std::shared_future<void>& future)
  {
    return future.wait_for(0s) == std::future_status::ready;
  }

  void SetKey(const Data& kid, KeyStatus status)
  {
    m_keys[kid] = status;
    m_requests.OnKeysChanged();
  }

  // Take the request that is expected to be the next one
  void ExpectRequest(const Data& pssh, int attempt = 1)
  {
    const auto request = m_requests.TakeRequest(m_now);
    ASSERT_TRUE(request.has_value());
    EXPECT_EQ(request->psshData, pssh);
    EXPECT_EQ(request->attempt, attempt);
  }

  std::map<Data, KeyStatus> m_keys;
  std::chrono::steady_clock::time_point m_now{std::chrono::hours(1)};
  CWVKeyRequests m_requests{Data(16, 0), [this](const Data& kid)
                            {
                              auto it = m_keys.find(kid);
                              return it == m_keys.end() ? KeyStatus::UNKNOWN : it->second;
                            }};
};

TEST_F(WVKeyRequestsTest, NoKeyRotation)
{
  const Data pssh = DRM::MakeWidevinePsshData({Kid(1)}, {});
  m_requests.SetDefaultKeyId(Kid(1));

  // The SEIG KID is the default KID
  EXPECT_FALSE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
  // Another KID that is not from SEIG
  EXPECT_FALSE(m_requests.AddFragment(Kid(2), false, {Pssh({Kid(2)}, 1)}, m_now));
  EXPECT_FALSE(m_requests.AddFragment({}, false, {pssh}, m_now));
  EXPECT_FALSE(m_requests.GetNextRequestTime().has_value());
  EXPECT_FALSE(m_requests.GetPendingKey(Kid(1)).valid());

  // Once the rotation is seen, also the default KID is requested
  EXPECT_TRUE(m_requests.AddFragment(Kid(2), true, {Pssh({Kid(2)}, 1)}, m_now));
  EXPECT_TRUE(m_requests.AddFragment(Kid(1), false, {pssh}, m_now));
}

TEST_F(WVKeyRequestsTest, KeyArrives)
{
  const Data pssh = Pssh({Kid(1)}, 1);
  EXPECT_TRUE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
  EXPECT_FALSE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now)); // Already queued

  const auto key = m_requests.GetPendingKey(Kid(1));
  ASSERT_TRUE(key.valid());
  EXPECT_FALSE(m_requests.GetPendingKey(Kid(9)).valid());

  ExpectRequest(pssh);
  EXPECT_FALSE(m_requests.TakeRequest(m_now).has_value());
  EXPECT_TRUE(m_requests.IsKeyPending(Kid(1)));
  EXPECT_FALSE(IsReady(key));

  // The key can be used before the request ends
  SetKey(Kid(1), KeyStatus::USABLE);
  EXPECT_TRUE(IsReady(key));
  EXPECT_FALSE(m_requests.GetPendingKey(Kid(1)).valid());

  m_requests.FinishRequest(pssh, true, m_now);
  EXPECT_FALSE(m_requests.IsKeyPending(Kid(1)));
  EXPECT_FALSE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
}

TEST_F(WVKeyRequestsTest, RetryThenGiveUp)
{
  const Data pssh = Pssh({Kid(1)}, 1);
  const Data otherPssh = Pssh({Kid(2)}, 1);
  m_requests.AddFragment(Kid(1), true, {pssh}, m_now);
  const auto key = m_requests.GetPendingKey(Kid(1));

  ExpectRequest(pssh, 1);
  m_requests.FinishRequest(pssh, false, m_now);
  EXPECT_FALSE(m_requests.TakeRequest(m_now).has_value());
  EXPECT_EQ(m_requests.GetNextRequestTime(), m_now + 1s);

  // The pause does not delay another request
  EXPECT_TRUE(m_requests.AddFragment(Kid(2), true, {otherPssh}, m_now));
  ExpectRequest(otherPssh, 1);
  SetKey(Kid(2), KeyStatus::USABLE);
  m_requests.FinishRequest(otherPssh, true, m_now);

  m_now += 1s;
  ExpectRequest(pssh, 2);
  m_requests.FinishRequest(pssh, false, m_now);
  m_now += 2s;
  EXPECT_FALSE(IsReady(key));
  ExpectRequest(pssh, 3);
  m_requests.FinishRequest(pssh, false, m_now);

  // Given up, the reader does not wait anymore
  EXPECT_TRUE(IsReady(key));
  EXPECT_FALSE(m_requests.GetNextRequestTime().has_value());

  // Requested again only after a while
  EXPECT_FALSE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now + 29s));
  EXPECT_TRUE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now + 30s));
  m_now += 30s;
  ExpectRequest(pssh, 1);
}

TEST_F(WVKeyRequestsTest, AllThePsshAreUsed)
{
  // The keys of the first PSSH are granted, the one of the fragment is in the second PSSH
  const Data pssh1 = Pssh({Kid(1)}, 1);
  const Data pssh2 = Pssh({Kid(2)}, 1);
  const Data pssh3 = Pssh({Kid(3)}, 1);
  SetKey(Kid(1), KeyStatus::USABLE);

  EXPECT_TRUE(m_requests.AddFragment(Kid(2), true, {pssh1, pssh3, pssh2}, m_now));

  // The key of the fragment is requested first
  const auto request = m_requests.TakeRequest(m_now);
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->psshData, pssh2);
  EXPECT_TRUE(request->isKeyExpected);

  // The other license is requested early, but the fragment does not wait for it
  const auto other = m_requests.TakeRequest(m_now);
  ASSERT_TRUE(other.has_value());
  EXPECT_EQ(other->psshData, pssh3);
  EXPECT_FALSE(other->isKeyExpected);
  EXPECT_FALSE(m_requests.TakeRequest(m_now).has_value());

  const auto key = m_requests.GetPendingKey(Kid(2));
  ASSERT_TRUE(key.valid());
  m_requests.FinishRequest(pssh2, true, m_now);
  EXPECT_TRUE(IsReady(key));
}

TEST_F(WVKeyRequestsTest, PsshWithoutKeyIds)
{
  const Data pssh1 = Pssh({}, 1);
  const Data pssh2 = Pssh({}, 2);

  // One PSSH, its license must have the key
  m_requests.AddFragment(Kid(1), true, {pssh1}, m_now);
  auto request = m_requests.TakeRequest(m_now);
  ASSERT_TRUE(request.has_value());
  EXPECT_TRUE(request->isKeyExpected);
  SetKey(Kid(1), KeyStatus::USABLE);
  m_requests.FinishRequest(pssh1, true, m_now);

  // Two PSSH, the key can be in any of them: the wait ends with the last request
  EXPECT_TRUE(m_requests.AddFragment(Kid(2), true, {pssh2, Pssh({}, 3)}, m_now));
  const auto key = m_requests.GetPendingKey(Kid(2));
  request = m_requests.TakeRequest(m_now);
  ASSERT_TRUE(request.has_value());
  EXPECT_FALSE(request->isKeyExpected);
  m_requests.FinishRequest(pssh2, true, m_now);
  EXPECT_FALSE(IsReady(key));
  ExpectRequest(Pssh({}, 3));
  m_requests.FinishRequest(Pssh({}, 3), true, m_now);
  EXPECT_TRUE(IsReady(key));
}

TEST_F(WVKeyRequestsTest, EarlyRequestOfTheNextKey)
{
  // The PSSH has also the key of the next crypto period
  const Data pssh = Pssh({Kid(1), Kid(2)}, 1);
  SetKey(Kid(1), KeyStatus::USABLE);
  EXPECT_TRUE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
  EXPECT_FALSE(m_requests.GetPendingKey(Kid(1)).valid()); // Nothing to wait for
  ExpectRequest(pssh);
  m_requests.FinishRequest(pssh, true, m_now);

  // The license did not have it: not requested again while the current key is in use,
  // at once when the next period starts, then after a while
  EXPECT_FALSE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now + 60s));
  EXPECT_TRUE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now + 1s));
  EXPECT_TRUE(m_requests.GetPendingKey(Kid(2)).valid());
  m_now += 1s;
  ExpectRequest(pssh);
  m_requests.FinishRequest(pssh, true, m_now);
  EXPECT_FALSE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now + 1s));
}

TEST_F(WVKeyRequestsTest, EarlyRequestHasTheMissingKeyId)
{
  // The KID to request is the one of the missing key, listed or not with the key in use
  SetKey(Kid(1), KeyStatus::USABLE);
  for (const Data& pssh : {Pssh({Kid(1), Kid(2)}, 1), Pssh({Kid(2)}, 2)})
  {
    EXPECT_TRUE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
    const auto request = m_requests.TakeRequest(m_now);
    ASSERT_TRUE(request.has_value());
    EXPECT_EQ(request->keyId, Kid(2));
    EXPECT_EQ(request->fragmentKeyId, Kid(1));
    EXPECT_FALSE(request->isKeyExpected);
    m_requests.FinishRequest(pssh, true, m_now);
  }

  // The key of the fragment is missing too
  const Data pssh = Pssh({Kid(4), Kid(3)}, 3);
  EXPECT_TRUE(m_requests.AddFragment(Kid(3), true, {pssh}, m_now));
  const auto request = m_requests.TakeRequest(m_now);
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->keyId, Kid(3));
  EXPECT_EQ(request->fragmentKeyId, Kid(3));
  EXPECT_TRUE(request->isKeyExpected);
}

TEST_F(WVKeyRequestsTest, KeyJoinsAnEarlyRequest)
{
  // The next period starts while its key is being requested early
  const Data pssh = Pssh({Kid(1), Kid(2)}, 1);
  SetKey(Kid(1), KeyStatus::USABLE);
  EXPECT_TRUE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
  ExpectRequest(pssh);
  EXPECT_FALSE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now));
  const auto key = m_requests.GetPendingKey(Kid(2));
  ASSERT_TRUE(key.valid());

  // The license did not have it: requested again at once, the reader goes on waiting
  m_requests.FinishRequest(pssh, true, m_now);
  EXPECT_FALSE(IsReady(key));
  const auto request = m_requests.TakeRequest(m_now);
  ASSERT_TRUE(request.has_value());
  EXPECT_EQ(request->keyId, Kid(2));
  EXPECT_EQ(request->fragmentKeyId, Kid(2));
  EXPECT_TRUE(request->isKeyExpected);
  EXPECT_EQ(request->attempt, 1);

  // Only once, then after a while
  m_requests.FinishRequest(pssh, true, m_now);
  EXPECT_TRUE(IsReady(key));
  EXPECT_FALSE(m_requests.TakeRequest(m_now).has_value());
  EXPECT_FALSE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now + 29s));
  EXPECT_TRUE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now + 30s));
}

TEST_F(WVKeyRequestsTest, WaitForAKeyUsableInFuture)
{
  // Without key rotation there is no wait
  SetKey(Kid(1), KeyStatus::USABLE_IN_FUTURE);
  EXPECT_FALSE(m_requests.GetPendingKey(Kid(1)).valid());

  const Data pssh = Pssh({Kid(2)}, 1);
  EXPECT_TRUE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now));
  const auto key = m_requests.GetPendingKey(Kid(2));
  ASSERT_TRUE(key.valid());
  ExpectRequest(pssh);
  SetKey(Kid(2), KeyStatus::USABLE_IN_FUTURE);
  m_requests.FinishRequest(pssh, true, m_now);

  // The license has been received, the wait goes on and there are no other requests
  EXPECT_FALSE(IsReady(key));
  EXPECT_FALSE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now + 60s));
  EXPECT_TRUE(m_requests.GetPendingKey(Kid(2)).valid());

  SetKey(Kid(2), KeyStatus::USABLE);
  EXPECT_TRUE(IsReady(key));
  EXPECT_FALSE(m_requests.GetPendingKey(Kid(2)).valid());

  // It never becomes usable
  SetKey(Kid(3), KeyStatus::USABLE_IN_FUTURE);
  const auto expiredKey = m_requests.GetPendingKey(Kid(3));
  ASSERT_TRUE(expiredKey.valid());
  SetKey(Kid(3), KeyStatus::EXPIRED);
  EXPECT_TRUE(IsReady(expiredKey));
}

TEST_F(WVKeyRequestsTest, WaitForAnAnnouncedKey)
{
  // The PSSH of the next key is not repeated by the fragments that use the key
  const Data pssh = Pssh({Kid(2)}, 2);
  SetKey(Kid(1), KeyStatus::USABLE);
  EXPECT_TRUE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
  EXPECT_FALSE(m_requests.AddFragment(Kid(2), true, {}, m_now));

  const auto key = m_requests.GetPendingKey(Kid(2));
  ASSERT_TRUE(key.valid());
  EXPECT_FALSE(m_requests.GetPendingKey(Kid(3)).valid());

  ExpectRequest(pssh);
  EXPECT_FALSE(IsReady(key));
  SetKey(Kid(2), KeyStatus::USABLE);
  EXPECT_TRUE(IsReady(key));
}

TEST_F(WVKeyRequestsTest, GrantedKeyIsNotRequested)
{
  const Data pssh = Pssh({Kid(1)}, 1);
  for (const KeyStatus status : {KeyStatus::OUTPUT_NOT_ALLOWED, KeyStatus::USABLE_IN_FUTURE})
  {
    SetKey(Kid(1), status);
    EXPECT_FALSE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
  }
  SetKey(Kid(1), KeyStatus::EXPIRED);
  EXPECT_TRUE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
}

TEST_F(WVKeyRequestsTest, InitialPsshAndClosedSession)
{
  const Data pssh = Pssh({}, 1);
  m_requests.SetInitialPssh(pssh, m_now);
  EXPECT_FALSE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now + 29s));

  // The session has been closed, a seek goes back to its key
  m_requests.ForgetPssh(pssh);
  EXPECT_TRUE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now + 29s));
}

TEST_F(WVKeyRequestsTest, InitialLicenseWithoutTheNextKey)
{
  // The initial license has only the first key, the next period starts soon after.
  // The KID of the initial license can be the default one, or known from the first fragment
  const Data pssh = Pssh({Kid(1), Kid(2)}, 1);
  for (const Data& defaultKid : {Kid(1), Kid(0)})
  {
    m_requests.SetDefaultKeyId(defaultKid);
    m_requests.SetInitialPssh(pssh, m_now);
    EXPECT_FALSE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now + 1s)); // Refused
    SetKey(Kid(1), KeyStatus::USABLE);
    EXPECT_FALSE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now + 2s));

    EXPECT_TRUE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now + 5s));
    EXPECT_TRUE(m_requests.GetPendingKey(Kid(2)).valid());
    m_requests.CancelRequests(m_now + 5s);
    EXPECT_FALSE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now + 34s));

    m_requests.ForgetPssh(pssh);
    m_keys.clear();
  }
}

TEST_F(WVKeyRequestsTest, SharedLicenseAndCancel)
{
  // Two tracks with their own KID and the same PSSH
  const Data pssh = Pssh({Kid(1), Kid(2)}, 1);
  EXPECT_TRUE(m_requests.AddFragment(Kid(1), true, {pssh}, m_now));
  EXPECT_FALSE(m_requests.AddFragment(Kid(2), true, {pssh}, m_now));
  const auto key1 = m_requests.GetPendingKey(Kid(1));
  const auto key2 = m_requests.GetPendingKey(Kid(2));
  ASSERT_TRUE(key1.valid());
  ASSERT_TRUE(key2.valid());

  SetKey(Kid(1), KeyStatus::USABLE);
  EXPECT_TRUE(IsReady(key1));
  EXPECT_FALSE(IsReady(key2));

  m_requests.CancelRequests(m_now);
  EXPECT_TRUE(IsReady(key2));
  EXPECT_FALSE(m_requests.TakeRequest(m_now).has_value());
}
