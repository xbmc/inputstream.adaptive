/*
 *  Copyright (C) 2027 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "../CompResources.h"
#include "../SrvBroker.h"
#include "../common/AdaptationSet.h"
#include "../common/Representation.h"
#include "TestHelper.h"

#include <memory>

#include <gtest/gtest.h>

using namespace PLAYLIST;

class ChooserDefaultTest : public ::testing::Test
{
protected:
  void SetUp() override
  {
    CSrvBroker::GetInstance()->Initialize();
    kodi::gui::stubAdjustRefreshRateStatus = ADJUST_REFRESHRATE_STATUS_ON_START;

    m_adpSet = CAdaptationSet::MakeUniquePtr();
    m_adpSet->SetStreamType(StreamType::VIDEO);
  }

  void TearDown() override
  {
    kodi::gui::stubAdjustRefreshRateStatus = ADJUST_REFRESHRATE_STATUS_OFF;
  }

  void AddRepresentation(uint32_t bandwidth, int width, int height)
  {
    auto repr = CRepresentation::MakeUniquePtr(m_adpSet.get());
    repr->SetBandwidth(bandwidth);
    repr->SetResWidth(width);
    repr->SetResHeight(height);
    m_adpSet->AddRepresentation(repr);
  }

  // Starts the playback on a 1080p screen that can be switched to 2160p,
  // with a bandwidth of 3.6 Mbit/s available for the video stream
  void StartPlayback()
  {
    SetScreenRes(1920, 1080);
    m_reprChooser = std::make_unique<CTestRepresentationChooserDefault>();
    m_reprChooser->OnUpdateScreenRes(true);
    m_reprChooser->PostInit();
    m_reprChooser->SetDownloadSpeed(500000);
  }

  void SetScreenRes(int width, int height)
  {
    CSrvBroker::GetResources().SetScreenInfo({width, height, 3840, 2160});
  }

  std::unique_ptr<CAdaptationSet> m_adpSet;
  std::unique_ptr<CHOOSER::IRepresentationChooser> m_reprChooser;
};

TEST_F(ChooserDefaultTest, ScreenResUpdateKeepsBandwidthLimit)
{
  AddRepresentation(3321280, 1920, 1080);
  AddRepresentation(8000000, 3840, 2160);
  StartPlayback();

  // The playback starts with the max allowed resolution, whatever the bandwidth
  CRepresentation* repr = m_reprChooser->GetRepresentation(m_adpSet.get());
  EXPECT_EQ(repr->GetBandwidth(), 8000000U);

  repr = m_reprChooser->GetNextRepresentation(m_adpSet.get(), repr);
  EXPECT_EQ(repr->GetBandwidth(), 3321280U);

  // Kodi has switched the display mode to the stream resolution
  SetScreenRes(1920, 1080);
  m_reprChooser->OnUpdateScreenRes();

  repr = m_reprChooser->GetNextRepresentation(m_adpSet.get(), repr);
  EXPECT_EQ(repr->GetBandwidth(), 3321280U);
}

TEST_F(ChooserDefaultTest, ScreenResUpdateUnknownResolutions)
{
  // HLS master playlist without RESOLUTION attributes
  AddRepresentation(640930, 0, 0);
  AddRepresentation(3321280, 0, 0);
  StartPlayback();

  CRepresentation* repr = m_reprChooser->GetRepresentation(m_adpSet.get());
  repr = m_reprChooser->GetNextRepresentation(m_adpSet.get(), repr);
  EXPECT_EQ(repr->GetBandwidth(), 3321280U);

  SetScreenRes(1920, 1080);
  m_reprChooser->OnUpdateScreenRes();

  repr = m_reprChooser->GetNextRepresentation(m_adpSet.get(), repr);
  EXPECT_EQ(repr->GetBandwidth(), 3321280U);
}

TEST_F(ChooserDefaultTest, StartUnknownResolutions)
{
  AddRepresentation(640930, 0, 0);
  AddRepresentation(3321280, 0, 0);
  AddRepresentation(8000000, 0, 0);
  StartPlayback();

  CRepresentation* repr = m_reprChooser->GetRepresentation(m_adpSet.get());
  EXPECT_EQ(repr->GetBandwidth(), 3321280U);
}
