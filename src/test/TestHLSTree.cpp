/*
 *  Copyright (C) 2021 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "TestHelper.h"
#include "../decrypters/Helpers.h"
#include "../CompKodiProps.h"
#include "../SrvBroker.h"

#include <gtest/gtest.h>

#include <utility>

// Period duration as updated by the HLS parser on live manifest updates
#define PERIOD_DURATION(period) ((period)->GetTlDuration())


class HLSTreeTest : public ::testing::Test
{
protected:
  void SetUp() override
  {
    CSrvBroker::GetInstance()->Initialize();
    m_reprChooser = new CTestRepresentationChooserDefault();
    tree = new HLSTestTree();
    // Tests drive manifest updates manually; prevent the live update thread from racing fixtures.
    tree->GetTreeUpdMutex().Stop();
  }

  void TearDown() override
  {
    tree->Uninitialize();
    testHelper::effectiveUrl.clear();
    delete tree;
    tree = nullptr;
    delete m_reprChooser;
    m_reprChooser = nullptr;
  }

  void OpenTestFileMaster(std::string filePath)
  {
    OpenTestFileMaster(filePath, "http://foo.bar/" + filePath);
  }

  bool OpenTestFileMaster(std::string filePath, std::string url)
  {
    return OpenTestFileMaster(filePath, url, {});
  }

  bool OpenTestFileMaster(std::string filePath,
                          std::string url,
                          std::map<std::string, std::string> manifestHeaders)
  {
    testHelper::testFile = filePath;

    CSrvBroker::GetInstance()->InitStage1(m_kodiProps);

    // Download the manifest
    UTILS::CURL::HTTPResponse resp;
    if (!testHelper::DownloadFile(url, {}, {}, resp))
    {
      LOG::Log(LOGERROR, "Cannot download \"%s\" DASH manifest file.", url.c_str());
      return false;
    }

    ADP::KODI_PROPS::ChooserProps chooserProps;
    m_reprChooser->Initialize(chooserProps);
    // We set the download speed to calculate the initial network bandwidth
    m_reprChooser->SetDownloadSpeed(500000);

    tree->Configure(m_reprChooser, "");

    // Parse the manifest
    if (!tree->Open(resp.effectiveUrl, resp.headers, resp.data))
    {
      LOG::Log(LOGERROR, "Cannot open \"%s\" HLS manifest.", url.c_str());
      return false;
    }

    tree->PostOpen();
    tree->m_currentAdpSet = tree->m_periods[0]->GetAdaptationSets()[0].get();
    tree->m_currentRepr = tree->m_currentAdpSet->GetRepresentations()[0].get();
    return true;
  }

  bool OpenTestFileVariant(std::string filePath,
                           std::string url,
                           PLAYLIST::CPeriod* per,
                           PLAYLIST::CAdaptationSet* adp,
                           PLAYLIST::CRepresentation* rep)
  {
    if (!url.empty())
      rep->SetSourceUrl(url);

    testHelper::testFile = filePath;
    return tree->PrepareRepresentation(per, adp, rep);
  }

  void RunManifestUpdate(std::string filePath)
  {
    static_cast<HLSTestTree*>(tree)->RunManifestUpdate(filePath);
  }

  // Open hls/live_ads/master.m3u8 (video and audio), enable the representations
  // of the given adaptation sets (as the streams do when playback starts), then
  // load the first variant for each of them
  bool OpenLiveAdsVariant(std::string filePath, size_t adpSetCount)
  {
    if (!OpenTestFileMaster("hls/live_ads/master.m3u8", "https://foo.bar/master.m3u8"))
      return false;
    PLAYLIST::CPeriod* period = tree->m_periods[0].get();
    if (period->GetAdaptationSets().size() < adpSetCount)
      return false;
    for (size_t i = 0; i < adpSetCount; ++i)
      period->GetAdaptationSets()[i]->GetRepresentations()[0]->SetIsEnabled(true);
    for (size_t i = 0; i < adpSetCount; ++i)
    {
      PLAYLIST::CAdaptationSet* adp = period->GetAdaptationSets()[i].get();
      PLAYLIST::CRepresentation* rep = adp->GetRepresentations()[0].get();
      if (!OpenTestFileVariant(filePath, rep->GetSourceUrl(), period, adp, rep))
        return false;
    }
    return true;
  }

  // To set custom Kodi properties, must be called before OpenTestFile method
  void SetKodiProps(bool hlsAddOrphansRenditions)
  {
    const std::string hlsAddOrphansRenditionsStr = hlsAddOrphansRenditions ? "true" : "false";
    m_kodiProps.emplace("inputstream.adaptive.manifest_config",
                        "{\"hls_add_orphans_renditions\":" + hlsAddOrphansRenditionsStr + "}");
  }

  adaptive::CHLSTree* tree;
  CHOOSER::IRepresentationChooser* m_reprChooser{nullptr};
  std::map<std::string, std::string> m_kodiProps;
};


TEST_F(HLSTreeTest, CalculateSourceUrl)
{
  OpenTestFileMaster("hls/1a2v_master.m3u8", "https://foo.bar/master.m3u8?param=foo");

  bool ret = OpenTestFileVariant("hls/fmp4_noenc_v_stream_2.m3u8", "https://foo.bar/stream_2/out.m3u8",
                                 tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);
  EXPECT_EQ(ret, true);

  std::string rep_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();
  EXPECT_EQ(rep_url, "https://foo.bar/stream_2/out.m3u8");
}

TEST_F(HLSTreeTest, CalculateSourceUrlFromRedirectedMasterRelativeUri)
{
  testHelper::effectiveUrl = "https://foo.bar/master.m3u8";

  OpenTestFileMaster("hls/1a2v_master.m3u8", "https://baz.qux/master.m3u8");

  std::string rep_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();

  EXPECT_EQ(rep_url, "https://foo.bar/stream_2/out.m3u8");

  bool ret = OpenTestFileVariant("hls/fmp4_noenc_v_stream_2.m3u8", "https://foo.bar/stream_2/out.m3u8", tree->m_currentPeriod,
                                 tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);

  rep_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();
  EXPECT_EQ(rep_url, "https://foo.bar/stream_2/out.m3u8");
}

TEST_F(HLSTreeTest, CalculateSourceUrlFromRedirectedVariantAbsoluteUri)
{
  OpenTestFileMaster("hls/redirect_absolute_1v_master.m3u8", "https://baz.qux/master.m3u8");

  std::string rep_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();

  EXPECT_EQ(rep_url, "https://bit.ly/abcd");

  testHelper::effectiveUrl = "https://foo.bar/stream_2/out.m3u8";

  bool ret = OpenTestFileVariant(
      "hls/fmp4_noenc_v_stream_2.m3u8", "https://bit.ly/abcd",
      tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);

  rep_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();
  EXPECT_EQ(rep_url, "https://bit.ly/abcd");
}

TEST_F(HLSTreeTest, CalculateSourceUrlFromRedirectedMasterAndRedirectedVariantAbsoluteUri)
{
  testHelper::effectiveUrl = "https://baz.qux/master.m3u8";

  OpenTestFileMaster("hls/redirect_absolute_1v_master.m3u8", "https://link.to/1234");

  std::string rep_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();

  EXPECT_EQ(rep_url, "https://bit.ly/abcd");

  testHelper::effectiveUrl = "https://foo.bar/stream_2/out.m3u8";

  bool ret = OpenTestFileVariant(
      "hls/fmp4_noenc_v_stream_2.m3u8", "https://bit.ly/abcd", tree->m_currentPeriod,
      tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);

  rep_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();
  EXPECT_EQ(rep_url, "https://bit.ly/abcd");
}

TEST_F(HLSTreeTest,
       CalculateSourceUrlFromRedirectedMasterAndRedirectedVariantAbsoluteUriSameDomains)
{
  testHelper::effectiveUrl = "https://baz.qux/master.m3u8";

  OpenTestFileMaster("hls/redirect_absolute_1v_master.m3u8", "https://bit.ly/1234");

  std::string rep_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();

  EXPECT_EQ(rep_url, "https://bit.ly/abcd");

  testHelper::effectiveUrl = "https://foo.bar/stream_2/out.m3u8";

  bool ret = OpenTestFileVariant(
      "hls/fmp4_noenc_v_stream_2.m3u8", "https://bit.ly/abcd", tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);

  rep_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();
  EXPECT_EQ(rep_url, "https://bit.ly/abcd");
}

TEST_F(HLSTreeTest, OpenVariant)
{
  OpenTestFileMaster("hls/1a2v_master.m3u8", "https://foo.bar/master.m3u8");

  bool ret = OpenTestFileVariant(
      "hls/fmp4_noenc_v_stream_2.m3u8", "https://foo.bar/stream_2.m3u8", tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);
  EXPECT_EQ(tree->base_url_, "https://foo.bar/");
}

TEST_F(HLSTreeTest, ParseKeyUriStartingWithSlash)
{
  OpenTestFileMaster("hls/1v_master.m3u8", "https://foo.bar/hls/video/stream_name/master.m3u8");

  bool ret = OpenTestFileVariant(
      "hls/ts_aes_keyuriwithslash_stream_0.m3u8",
      "https://foo.bar/hls/video/stream_name/chunklist.m3u8", tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);

  auto& timeline = tree->m_currentRepr->Timeline();
  EXPECT_EQ(timeline.GetSize(), 6);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo().has_value(), true);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo()->keyUrl, "https://foo.bar/hls/key/key.php?stream=stream_name");
}

TEST_F(HLSTreeTest, ParseKeyUriStartingWithSlashFromRedirect)
{
  testHelper::effectiveUrl = "https://foo.bar/hls/video/stream_name/master.m3u8";

  OpenTestFileMaster("hls/1v_master.m3u8", "https://baz.qux/hls/video/stream_name/master.m3u8");

  bool ret = OpenTestFileVariant(
      "hls/ts_aes_keyuriwithslash_stream_0.m3u8",
      "https://foo.bar/hls/video/stream_name/chunklist.m3u8", tree->m_currentPeriod,
      tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);

  auto& timeline = tree->m_currentRepr->Timeline();
  EXPECT_EQ(timeline.GetSize(), 6);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo().has_value(), true);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo()->keyUrl, "https://foo.bar/hls/key/key.php?stream=stream_name");
}

TEST_F(HLSTreeTest, ParseKeyUriAbsolute)
{
  OpenTestFileMaster("hls/1v_master.m3u8", "https://foo.bar/hls/video/stream_name/master.m3u8");

  bool ret = OpenTestFileVariant(
      "hls/ts_aes_keyuriabsolute_stream_0.m3u8",
      "https://foo.bar/hls/video/stream_name/chunklist.m3u8", tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);

  auto& timeline = tree->m_currentRepr->Timeline();
  EXPECT_EQ(timeline.GetSize(), 6);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo().has_value(), true);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo()->keyUrl, "https://foo.bar/hls/key/key.php?stream=stream_name");
}

TEST_F(HLSTreeTest, ParseKeyUriRelative)
{
  OpenTestFileMaster("hls/1v_master.m3u8", "https://foo.bar/hls/video/stream_name/master.m3u8");

  bool ret = OpenTestFileVariant(
      "hls/ts_aes_keyurirelative_stream_0.m3u8",
      "https://foo.bar/hls/video/stream_name/chunklist.m3u8", tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);

  auto& timeline = tree->m_currentRepr->Timeline();
  EXPECT_EQ(timeline.GetSize(), 6);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo().has_value(), true);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo()->keyUrl, "https://foo.bar/hls/key/key.php?stream=stream_name");
}

TEST_F(HLSTreeTest, ParseKeyUriRelativeFromRedirect)
{
  testHelper::effectiveUrl = "https://foo.bar/hls/video/stream_name/master.m3u8";

  OpenTestFileMaster("hls/1v_master.m3u8", "https://baz.qux/hls/video/stream_name/master.m3u8");
  std::string var_download_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl(); // https://baz.qux/hls/video/stream_name/ts_aes_uriwithslash_chunklist.m3u8

  bool ret = OpenTestFileVariant(
      "hls/ts_aes_keyurirelative_stream_0.m3u8",
      var_download_url,
      tree->m_currentPeriod,
      tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);

  auto& timeline = tree->m_currentRepr->Timeline();
  EXPECT_EQ(timeline.GetSize(), 6);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo().has_value(), true);
  EXPECT_EQ(timeline.GetFront()->AESKeyInfo()->keyUrl, "https://foo.bar/hls/key/key.php?stream=stream_name");
}

TEST_F(HLSTreeTest, PtsSetInMultiPeriod)
{
  OpenTestFileMaster("hls/1a2v_master.m3u8", "https://foo.bar/master.m3u8");
  std::string var_download_url = tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();

  {
    auto& periodFirst = tree->m_periods[0];

    bool ret =
        OpenTestFileVariant("hls/disco_fmp4_noenc_v_stream_1.m3u8", var_download_url,
                            periodFirst.get(), periodFirst->GetAdaptationSets()[0].get(),
                            periodFirst->GetAdaptationSets()[0]->GetRepresentations()[0].get());

    EXPECT_EQ(ret, true);

    auto& periodSecond = tree->m_periods[1];
    auto& adp0rep1 = periodSecond->GetAdaptationSets()[0]->GetRepresentations()[0];
    auto adp0rep1seg1 = adp0rep1->Timeline().GetFront();
    EXPECT_EQ(adp0rep1seg1->startPTS_, 0);
  }
  {
    auto& periodFirst = tree->m_periods[0];
    var_download_url =
        tree->m_currentPeriod->GetAdaptationSets()[1]->GetRepresentations()[0]->GetSourceUrl();
    bool ret =
        OpenTestFileVariant("hls/disco_fmp4_noenc_a_stream_0.m3u8", var_download_url,
                              periodFirst.get(), periodFirst->GetAdaptationSets()[1].get(),
                              periodFirst->GetAdaptationSets()[1]->GetRepresentations()[0].get());

    EXPECT_EQ(ret, true);

    auto& periodSecond = tree->m_periods[1];
    auto& adp1rep0 = periodSecond->GetAdaptationSets()[1]->GetRepresentations()[0];
    auto adp1rep0seg1 = adp1rep0->Timeline().GetFront();
    EXPECT_EQ(adp1rep0seg1->startPTS_, 0);
  }
}

TEST_F(HLSTreeTest, MultipleEncryptionSequence)
{
  testHelper::effectiveUrl = "https://foo.bar/hls/video/stream_name/master.m3u8";

  OpenTestFileMaster("hls/encrypt_master.m3u8", "https://baz.qux/hls/video/stream_name/master.m3u8");
  std::string var_download_url =
      tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();

  bool ret = OpenTestFileVariant("hls/encrypt_seq_stream.m3u8", var_download_url,
                                 tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);
  auto& periods = tree->m_periods;
  EXPECT_EQ(periods.size(), 3);

  // the first period have unencrypted segments
  auto& p1repr = periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0];
  EXPECT_EQ(p1repr->Timeline().GetSize(), 4);
  for (auto& seg : p1repr->Timeline())
  {
    EXPECT_EQ(seg.AESKeyInfo().has_value(), false);
  }

  // the second period have segments AES-128 encrypted
  auto& p2repr = periods[1]->GetAdaptationSets()[0]->GetRepresentations()[0];
  EXPECT_EQ(p2repr->Timeline().GetSize(), 2);
  for (auto& seg : p2repr->Timeline())
  {
    EXPECT_EQ(seg.AESKeyInfo().has_value(), true);
    EXPECT_EQ(seg.AESKeyInfo()->keyUrl.empty(), false);
    EXPECT_EQ(seg.AESKeyInfo()->iv.empty(), false);
  }

  // the third period have unencrypted segments
  auto& p3repr = periods[2]->GetAdaptationSets()[0]->GetRepresentations()[0];
  EXPECT_EQ(p3repr->Timeline().GetSize(), 4);
  for (auto& seg : p3repr->Timeline())
  {
    EXPECT_EQ(seg.AESKeyInfo().has_value(), false);
  }
}

TEST_F(HLSTreeTest, MultipleEncryptionSequenceDrmNoKSMaster)
{
  // master manifest contains EXT-X-SESSION-KEY that can be used to check supported DRM's
  // but currently this check is not performed, so the open operation return true
  testHelper::effectiveUrl = "https://foo.bar/hls/video/stream_name/master.m3u8";

  bool ret = OpenTestFileMaster("hls/encrypt_master_drm.m3u8",
                                "https://baz.qux/hls/video/stream_name/master.m3u8", {});
  EXPECT_EQ(ret, true);
}

TEST_F(HLSTreeTest, MultipleEncryptionSequenceDrm)
{
  // The child manifest support multiple DRM's, but have an unsupported KEYFORMAT that should be ignored
  // the representation's of each period must contains the DRM info
  testHelper::effectiveUrl = "https://foo.bar/hls/video/stream_name/master.m3u8";

  bool ret = OpenTestFileMaster("hls/encrypt_master.m3u8",
                                "https://baz.qux/hls/video/stream_name/master.m3u8", {});

  EXPECT_EQ(ret, true);

  std::string var_download_url =
      tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();

  ret = OpenTestFileVariant("hls/encrypt_seq_stream_drm.m3u8", var_download_url,
                            tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);

  EXPECT_EQ(ret, true);
  auto& periods = tree->m_periods;
  EXPECT_EQ(periods.size(), 2);

  auto& p1rep = periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0];
  EXPECT_EQ(p1rep->DrmInfos().size(), 2);
  std::set<std::string_view> ks1{DRM::KS_WIDEVINE, DRM::KS_PLAYREADY};
  for (auto& drmInfo : p1rep->DrmInfos()) // Do not rely on the order of DrmInfos items
  {
    ks1.erase(drmInfo.keySystem);
  }
  EXPECT_TRUE(ks1.empty());

  auto& p2rep = periods[1]->GetAdaptationSets()[0]->GetRepresentations()[0];
  EXPECT_EQ(p2rep->DrmInfos().size(), 2);
  std::set<std::string_view> ks2{DRM::KS_WIDEVINE, DRM::KS_PLAYREADY};
  for (auto& drmInfo : p1rep->DrmInfos()) // Do not rely on the order of DrmInfos items
  {
    ks2.erase(drmInfo.keySystem);
  }
  EXPECT_TRUE(ks2.empty());
}

TEST_F(HLSTreeTest, FairPlaySkdUriProvidesClearKeyKid)
{
  testHelper::effectiveUrl = "https://foo.bar/hls/video/stream_name/master.m3u8";

  bool ret = OpenTestFileMaster("hls/encrypt_master.m3u8",
                                "https://baz.qux/hls/video/stream_name/master.m3u8", {});
  ASSERT_TRUE(ret);

  std::string varDownloadUrl =
      tree->m_currentPeriod->GetAdaptationSets()[0]->GetRepresentations()[0]->GetSourceUrl();
  ret = OpenTestFileVariant("hls/encrypt_fairplay_cbcs.m3u8", varDownloadUrl,
                            tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);
  ASSERT_TRUE(ret);

  const auto& drmInfos = tree->m_periods[0]
                             ->GetAdaptationSets()[0]
                             ->GetRepresentations()[0]
                             ->DrmInfos();
  ASSERT_EQ(drmInfos.size(), 1);
  EXPECT_EQ(drmInfos[0].keySystem, DRM::KS_FAIRPLAY);
  EXPECT_EQ(drmInfos[0].defaultKid, "11111111123412341234000000000000");
  EXPECT_EQ(drmInfos[0].cryptoMode, CryptoMode::AES_CBC);
}

TEST_F(HLSTreeTest, ReferencedRenditionSharedUriWithOrphanGroup)
{
  // The orphaned group is listed first and shares its uri with the referenced one,
  // the orphaned group should be skipped and the referenced one should be used.
  SetKodiProps(false); // explicit hls_add_orphans_renditions to false, to ensure the test is not affected by the default value
  OpenTestFileMaster("hls/1a1v_master_orphan_shared_uri.m3u8");

  size_t audioAdpSets = 0;
  for (const auto& adpSet : tree->m_periods[0]->GetAdaptationSets())
  {
    if (adpSet->GetStreamType() == PLAYLIST::StreamType::AUDIO)
      audioAdpSets++;
  }

  EXPECT_EQ(audioAdpSets, 1);
}

TEST_F(HLSTreeTest, ReferencedRenditionOrphanGroup)
{
  // The orphaned group should be skipped and the referenced one should be used.
  SetKodiProps(false); // explicit hls_add_orphans_renditions to false, to ensure the test is not affected by the default value
  OpenTestFileMaster("hls/1a1v_master_orphan_audio_group.m3u8");

  size_t audioAdpSets = 0;
  PLAYLIST::CAdaptationSet* audioAdpSet{nullptr};

  for (const auto& adpSet : tree->m_periods[0]->GetAdaptationSets())
  {
    if (adpSet->GetStreamType() == PLAYLIST::StreamType::AUDIO)
    {
      ++audioAdpSets;
      audioAdpSet = adpSet.get();
    }
  }

  EXPECT_EQ(audioAdpSets, 1);
  if (audioAdpSet)
  {
    auto& repr = audioAdpSet->GetRepresentations()[0];
    EXPECT_EQ(repr->GetSourceUrl(), "http://foo.bar/hls/stream_0/out_low.m3u8");
  }
}

TEST_F(HLSTreeTest, ReferencedRenditionOrphanGroupIncluded)
{
  // The orphaned group is listed,
  // the orphaned group should be included as set by hls_add_orphans_renditions.
  SetKodiProps(true); // set hls_add_orphans_renditions to include orphaned renditions
  OpenTestFileMaster("hls/1a1v_master_orphan_audio_group.m3u8");

  size_t audioAdpSets = 0;

  for (const auto& adpSet : tree->m_periods[0]->GetAdaptationSets())
  {
    if (adpSet->GetStreamType() == PLAYLIST::StreamType::AUDIO)
    {
      ++audioAdpSets;
    }
  }

  EXPECT_EQ(audioAdpSets, 2);
}

namespace
{
size_t PeriodIndex(adaptive::CHLSTree* tree, const PLAYLIST::CPeriod* period)
{
  for (size_t i = 0; i < tree->m_periods.size(); ++i)
  {
    if (tree->m_periods[i].get() == period)
      return i;
  }
  return std::string::npos;
}

PLAYLIST::CRepresentation* Repr(PLAYLIST::CPeriod* period, size_t adpSet = 0)
{
  return period->GetAdaptationSets()[adpSet]->GetRepresentations()[0].get();
}

std::string FirstSegUrl(PLAYLIST::CPeriod* period, size_t adpSet = 0)
{
  const PLAYLIST::CSegment* seg = std::as_const(*Repr(period, adpSet)).Timeline().GetFront();
  return seg ? seg->url : "";
}

// Same choice as CSession::SeekChapter(GetChapter() + 1) at the end of a period
PLAYLIST::CPeriod* SwitchToNextPeriod(adaptive::CHLSTree* tree)
{
  const size_t next = PeriodIndex(tree, tree->m_currentPeriod) + 1;
  if (next >= tree->m_periods.size())
    return nullptr;
  tree->m_currentPeriod = tree->m_periods[next].get();
  return tree->m_currentPeriod;
}

// Periods are ordered by sequence number, and the periods after the current one
// (the ones the player switches to) have segments in all given adaptation sets
void CheckPeriods(adaptive::CHLSTree* tree, size_t adpSetCount, const std::string& label)
{
  SCOPED_TRACE(label);
  const size_t current = PeriodIndex(tree, tree->m_currentPeriod);
  ASSERT_NE(current, std::string::npos);
  for (size_t i = 1; i < tree->m_periods.size(); ++i)
  {
    EXPECT_LT(tree->m_periods[i - 1]->GetSequence(), tree->m_periods[i]->GetSequence());
  }
  for (size_t i = current + 1; i < tree->m_periods.size(); ++i)
  {
    for (size_t adp = 0; adp < adpSetCount; ++adp)
      EXPECT_FALSE(Repr(tree->m_periods[i].get(), adp)->Timeline().IsEmpty());
  }
}
} // namespace

// With EXT-X-DISCONTINUITY-SEQUENCE, the outdated period in use is cleared, not deleted:
// then the position of the last parsed period in m_periods is not the number of
// discontinuities in the update
TEST_F(HLSTreeTest, LiveDurationOfLastPeriodWithOutdatedPeriodInUse)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/discseq_1.m3u8", 1));
  ASSERT_EQ(tree->m_periods.size(), 3);

  RunManifestUpdate("hls/live_ads/discseq_2.m3u8");
  ASSERT_EQ(tree->m_periods.size(), 3);
  EXPECT_TRUE(Repr(tree->m_periods[0].get())->Timeline().IsEmpty()); // Cleared, in use

  // Period of discontinuity 1: s2 s3 (4 s), period of discontinuity 2: s4 s5 s6 (6 s)
  EXPECT_EQ(PERIOD_DURATION(tree->m_periods[1]) * 3, PERIOD_DURATION(tree->m_periods[2]) * 2);
  EXPECT_EQ(FirstSegUrl(tree->m_periods[2].get()), "https://foo.bar/s4.ts");
}

// EXT-X-DISCONTINUITY-SEQUENCE newer than all known periods (e.g. after missed updates):
// the segments of the unknown period are skipped up to the next discontinuity.
// The skipped part contains EXT-X-MAP after an AES-128 EXT-X-KEY.
TEST_F(HLSTreeTest, LiveDiscontinuitySequenceNotFound)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/notfound_1.m3u8", 1));
  ASSERT_EQ(tree->m_periods.size(), 2);
  PLAYLIST::CPeriod* inUse = tree->m_currentPeriod;

  testHelper::effectiveUrl = "https://foo.bar/new/index.m3u8";
  RunManifestUpdate("hls/live_ads/notfound_2.m3u8");

  // The skipped EXT-X-MAP must not replace the init segment of the period in use
  ASSERT_TRUE(Repr(inUse)->GetInitSegment().has_value());
  EXPECT_EQ(Repr(inUse)->GetInitSegment()->url, "https://foo.bar/init0.mp4");

  // The next discontinuity gets a period with its segment and init segment
  PLAYLIST::CPeriod* last = tree->m_periods.back().get();
  EXPECT_EQ(last->GetSequence(), 6);
  EXPECT_EQ(FirstSegUrl(last), "https://foo.bar/s21.m4s");
  ASSERT_TRUE(Repr(last)->GetInitSegment().has_value());
  EXPECT_EQ(Repr(last)->GetInitSegment()->url, "https://foo.bar/init6.mp4");
  EXPECT_EQ(Repr(last)->GetBaseUrl(), "https://foo.bar/new/");
}

TEST_F(HLSTreeTest, LiveInferredPeriodUsesRedirectedBaseUrl)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/preroll_3.m3u8", 1));
  ASSERT_GE(tree->m_periods.size(), 3);
  PLAYLIST::CPeriod* inferredPeriod = tree->m_periods.back().get();
  ASSERT_EQ(inferredPeriod->GetSequence(), 2);

  testHelper::effectiveUrl = "https://foo.bar/new/index.m3u8";
  RunManifestUpdate("hls/live_ads/midroll_2.m3u8");

  EXPECT_EQ(Repr(inferredPeriod)->GetBaseUrl(), "https://foo.bar/new/");
}

TEST_F(HLSTreeTest, LiveInferredPeriodUsesUpdatedInitSegmentBeforeMediaSequence)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/map_sequences_1.m3u8", 1));
  ASSERT_EQ(tree->m_periods.size(), 3);
  PLAYLIST::CPeriod* callerPeriod = tree->m_periods[0].get();
  PLAYLIST::CPeriod* inferredPeriod = tree->m_periods[2].get();
  ASSERT_EQ(callerPeriod->GetSequence(), 0);
  ASSERT_EQ(inferredPeriod->GetSequence(), 2);
  ASSERT_TRUE(Repr(callerPeriod)->GetInitSegment().has_value());
  ASSERT_TRUE(Repr(inferredPeriod)->GetInitSegment().has_value());
  ASSERT_EQ(Repr(inferredPeriod)->GetInitSegment()->url, "https://foo.bar/init2.mp4");

  RunManifestUpdate("hls/live_ads/map_sequences_update.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 2);
  EXPECT_EQ(tree->m_periods[0].get(), callerPeriod);
  EXPECT_EQ(tree->m_periods.back().get(), inferredPeriod);
  ASSERT_TRUE(Repr(callerPeriod)->GetInitSegment().has_value());
  ASSERT_TRUE(Repr(inferredPeriod)->GetInitSegment().has_value());
  EXPECT_EQ(Repr(callerPeriod)->GetInitSegment()->url, "https://foo.bar/init0.mp4");
  EXPECT_EQ(Repr(inferredPeriod)->GetInitSegment()->url, "https://foo.bar/init2_updated.mp4");
}

TEST_F(HLSTreeTest, LiveExplicitDiscontinuitySequenceAppliesPendingInitSegment)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/map_sequences_1.m3u8", 1));
  ASSERT_EQ(tree->m_periods.size(), 3);
  PLAYLIST::CPeriod* callerPeriod = tree->m_periods[0].get();
  PLAYLIST::CPeriod* selectedPeriod = tree->m_periods[2].get();

  RunManifestUpdate("hls/live_ads/map_sequences_explicit_update.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 2);
  EXPECT_EQ(tree->m_periods[0].get(), callerPeriod);
  EXPECT_EQ(tree->m_periods.back().get(), selectedPeriod);
  ASSERT_TRUE(Repr(callerPeriod)->GetInitSegment().has_value());
  ASSERT_TRUE(Repr(selectedPeriod)->GetInitSegment().has_value());
  EXPECT_EQ(Repr(callerPeriod)->GetInitSegment()->url, "https://foo.bar/init0.mp4");
  EXPECT_EQ(Repr(selectedPeriod)->GetInitSegment()->url, "https://foo.bar/init2_explicit.mp4");
}

TEST_F(HLSTreeTest, LiveMediaSequenceCorrectionBeforeParsing)
{
  m_kodiProps.emplace("inputstream.adaptive.manifest_config",
                      "{\"hls_fix_mediasequence\":true}");
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/media_sequence_fix_1.m3u8", 1));

  RunManifestUpdate("hls/live_ads/media_sequence_fix_2.m3u8");

  const auto& timeline = Repr(tree->m_periods[0].get())->Timeline();
  ASSERT_EQ(timeline.GetSize(), 3);
  EXPECT_EQ(timeline.GetFront()->m_number, 0);
  EXPECT_EQ(timeline.GetBack()->m_number, 2);
  EXPECT_EQ(timeline.GetFront()->url, "https://foo.bar/fix0_updated.ts");
}

TEST_F(HLSTreeTest, LiveKeyBeforeMediaSequenceInfersDiscontinuitySequence)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/media_sequence_key_1.m3u8", 1));
  ASSERT_EQ(tree->m_periods.size(), 2);

  RunManifestUpdate("hls/live_ads/media_sequence_key_2.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 2);
  const auto& timeline = Repr(tree->m_periods.back().get())->Timeline();
  ASSERT_EQ(timeline.GetSize(), 2);
  EXPECT_EQ(timeline.GetBack()->url, "https://foo.bar/s102.ts");
}

TEST_F(HLSTreeTest, LiveLeadingDiscontinuityBeforeMediaSequenceKeepsSequence)
{
  const std::string manifest = "hls/live_ads/leading_discontinuity_media_sequence.m3u8";
  ASSERT_TRUE(OpenLiveAdsVariant(manifest, 1));
  ASSERT_EQ(tree->m_periods.size(), 2);
  PLAYLIST::CPeriod* segmentPeriod = tree->m_periods.back().get();
  ASSERT_EQ(segmentPeriod->GetSequence(), 1);
  ASSERT_EQ(FirstSegUrl(segmentPeriod), "s0.ts");

  RunManifestUpdate(manifest);

  ASSERT_EQ(tree->m_periods.size(), 2);
  EXPECT_EQ(tree->m_periods.back().get(), segmentPeriod);
  EXPECT_EQ(segmentPeriod->GetSequence(), 1);
  EXPECT_EQ(FirstSegUrl(segmentPeriod), "s0.ts");
}

TEST_F(HLSTreeTest, LiveRestartTimestampBeforeMediaSequenceIsRejected)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/preroll_1.m3u8", 1));
  PLAYLIST::CPeriod* segmentPeriod = SwitchToNextPeriod(tree);
  ASSERT_NE(segmentPeriod, nullptr);
  const auto& cachedTimeline = Repr(segmentPeriod)->Timeline();
  ASSERT_EQ(cachedTimeline.GetSize(), 3);
  const uint64_t cachedStartPts = cachedTimeline.Get(1)->startPTS_;

  RunManifestUpdate("hls/live_ads/restart_before_media_sequence_1.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 2);
  const auto& updatedTimeline = Repr(segmentPeriod)->Timeline();
  ASSERT_EQ(updatedTimeline.GetSize(), 3);
  EXPECT_EQ(updatedTimeline.Get(1)->startPTS_, cachedStartPts);
  EXPECT_EQ(updatedTimeline.Get(1)->url, "https://foo.bar/ad1.ts");
}

TEST_F(HLSTreeTest, LiveUnresolvedRepresentationDoesNotReuseInferredSequence)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/period_sequences_1.m3u8", 2));
  ASSERT_EQ(tree->m_periods.size(), 3);
  PLAYLIST::CPeriod* currentPeriod = tree->m_periods[0].get();
  ASSERT_EQ(currentPeriod->GetSequence(), 0);
  ASSERT_EQ(tree->m_periods[1]->GetSequence(), 1);
  ASSERT_EQ(tree->m_periods[2]->GetSequence(), 2);

  size_t videoAdpPos = std::string::npos;
  size_t audioAdpPos = std::string::npos;
  for (size_t i = 0; i < currentPeriod->GetAdaptationSets().size(); ++i)
  {
    const PLAYLIST::StreamType streamType = currentPeriod->GetAdaptationSets()[i]->GetStreamType();
    if (streamType == PLAYLIST::StreamType::VIDEO)
      videoAdpPos = i;
    else if (streamType == PLAYLIST::StreamType::AUDIO)
      audioAdpPos = i;
  }
  ASSERT_NE(videoAdpPos, std::string::npos);
  ASSERT_NE(audioAdpPos, std::string::npos);

  PLAYLIST::CRepresentation* videoRep = Repr(currentPeriod, videoAdpPos);
  PLAYLIST::CRepresentation* audioRep = Repr(currentPeriod, audioAdpPos);
  videoRep->SetIsEnabled(true);
  audioRep->SetIsEnabled(false);

  RunManifestUpdate("hls/live_ads/period_sequences_video_2.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 2);
  EXPECT_EQ(tree->m_periods[0].get(), currentPeriod);
  EXPECT_EQ(tree->m_periods[0]->GetSequence(), 0);
  EXPECT_EQ(tree->m_periods[1]->GetSequence(), 2);
  const PLAYLIST::CSegment* videoSegment =
      Repr(tree->m_periods[1].get(), videoAdpPos)->Timeline().GetFront();
  ASSERT_NE(videoSegment, nullptr);
  EXPECT_EQ(videoSegment->m_number, 102);

  videoRep->SetIsEnabled(false);
  audioRep->SetIsEnabled(true);
  RunManifestUpdate("hls/live_ads/period_sequences_audio_2.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 2);
  EXPECT_EQ(tree->m_periods[0].get(), currentPeriod);
  EXPECT_EQ(tree->m_periods[0]->GetSequence(), 0);
  EXPECT_EQ(tree->m_periods[1]->GetSequence(), 2);
  const PLAYLIST::CSegment* currentAudioSegment =
      Repr(tree->m_periods[0].get(), audioAdpPos)->Timeline().GetFront();
  const PLAYLIST::CSegment* futureAudioSegment =
      Repr(tree->m_periods[1].get(), audioAdpPos)->Timeline().GetFront();
  ASSERT_NE(currentAudioSegment, nullptr);
  ASSERT_NE(futureAudioSegment, nullptr);
  EXPECT_EQ(currentAudioSegment->m_number, 100);
  EXPECT_EQ(futureAudioSegment->m_number, 102);
}

TEST_F(HLSTreeTest, LiveStreamChangeInfersSequenceFromPreviousRepresentation)
{
  ASSERT_TRUE(OpenTestFileMaster("hls/1a2v_master.m3u8", "https://foo.bar/master.m3u8"));
  PLAYLIST::CPeriod* initialPeriod = tree->m_periods[0].get();
  size_t videoAdpPos = std::string::npos;
  for (size_t i = 0; i < initialPeriod->GetAdaptationSets().size(); ++i)
  {
    if (initialPeriod->GetAdaptationSets()[i]->GetStreamType() == PLAYLIST::StreamType::VIDEO)
      videoAdpPos = i;
  }
  ASSERT_NE(videoAdpPos, std::string::npos);
  PLAYLIST::CAdaptationSet* videoAdp = initialPeriod->GetAdaptationSets()[videoAdpPos].get();
  ASSERT_EQ(videoAdp->GetRepresentations().size(), 2);

  PLAYLIST::CRepresentation* initialRep = videoAdp->GetRepresentations()[0].get();
  initialRep->SetIsEnabled(true);
  ASSERT_TRUE(OpenTestFileVariant("hls/live_ads/period_sequences_1.m3u8",
                                  initialRep->GetSourceUrl(), initialPeriod, videoAdp, initialRep));
  ASSERT_EQ(tree->m_periods.size(), 3);
  PLAYLIST::CPeriod* currentPeriod = tree->m_periods.back().get();
  ASSERT_EQ(currentPeriod->GetSequence(), 2);

  PLAYLIST::CAdaptationSet* currentAdp =
      currentPeriod->GetAdaptationSets()[videoAdpPos].get();
  PLAYLIST::CRepresentation* previousRep = currentAdp->GetRepresentations()[0].get();
  PLAYLIST::CRepresentation* currentRep = currentAdp->GetRepresentations()[1].get();
  ASSERT_FALSE(previousRep->Timeline().IsEmpty());
  ASSERT_TRUE(currentRep->Timeline().IsEmpty());

  tree->m_currentPeriod = currentPeriod;
  static_cast<HLSTestTree*>(tree)->RunStreamChange(
      "hls/live_ads/period_sequences_video_2.m3u8", currentPeriod, currentAdp, previousRep,
      currentRep);

  ASSERT_EQ(tree->m_periods.size(), 1);
  EXPECT_EQ(tree->m_periods[0].get(), currentPeriod);
  EXPECT_EQ(currentPeriod->GetSequence(), 2);
  const PLAYLIST::CSegment* segment = currentRep->Timeline().GetFront();
  ASSERT_NE(segment, nullptr);
  EXPECT_EQ(segment->m_number, 102);
}

TEST_F(HLSTreeTest, LiveRequestSegmentsInfersSequenceFromPreviousRepresentation)
{
  ASSERT_TRUE(OpenTestFileMaster("hls/1a2v_master.m3u8", "https://foo.bar/master.m3u8"));
  PLAYLIST::CPeriod* initialPeriod = tree->m_periods[0].get();
  size_t videoAdpPos = std::string::npos;
  for (size_t i = 0; i < initialPeriod->GetAdaptationSets().size(); ++i)
  {
    if (initialPeriod->GetAdaptationSets()[i]->GetStreamType() == PLAYLIST::StreamType::VIDEO)
      videoAdpPos = i;
  }
  ASSERT_NE(videoAdpPos, std::string::npos);
  PLAYLIST::CAdaptationSet* videoAdp = initialPeriod->GetAdaptationSets()[videoAdpPos].get();
  ASSERT_EQ(videoAdp->GetRepresentations().size(), 2);

  PLAYLIST::CRepresentation* initialRep = videoAdp->GetRepresentations()[0].get();
  initialRep->SetIsEnabled(true);
  ASSERT_TRUE(OpenTestFileVariant("hls/live_ads/period_sequences_1.m3u8",
                                  initialRep->GetSourceUrl(), initialPeriod, videoAdp, initialRep));
  ASSERT_EQ(tree->m_periods.size(), 3);
  PLAYLIST::CPeriod* currentPeriod = tree->m_periods.back().get();
  ASSERT_EQ(currentPeriod->GetSequence(), 2);

  PLAYLIST::CAdaptationSet* currentAdp =
      currentPeriod->GetAdaptationSets()[videoAdpPos].get();
  PLAYLIST::CRepresentation* previousRep = currentAdp->GetRepresentations()[0].get();
  PLAYLIST::CRepresentation* currentRep = currentAdp->GetRepresentations()[1].get();
  ASSERT_FALSE(previousRep->Timeline().IsEmpty());
  ASSERT_TRUE(currentRep->Timeline().IsEmpty());

  tree->m_currentPeriod = currentPeriod;
  static_cast<HLSTestTree*>(tree)->RunRequestSegments(
      "hls/live_ads/period_sequences_video_2.m3u8", currentPeriod, currentAdp, currentRep,
      previousRep);

  ASSERT_EQ(tree->m_periods.size(), 1);
  EXPECT_EQ(tree->m_periods[0].get(), currentPeriod);
  EXPECT_EQ(currentPeriod->GetSequence(), 2);
  const PLAYLIST::CSegment* segment = currentRep->Timeline().GetFront();
  ASSERT_NE(segment, nullptr);
  EXPECT_EQ(segment->m_number, 102);
}

TEST_F(HLSTreeTest, LiveUnresolvedInitialRepresentationPreservesPeriodSequence)
{
  ASSERT_TRUE(OpenTestFileMaster("hls/live_ads/master.m3u8", "https://foo.bar/master.m3u8"));
  PLAYLIST::CPeriod* period = tree->m_periods[0].get();
  PLAYLIST::CAdaptationSet* videoAdp{nullptr};
  PLAYLIST::CAdaptationSet* audioAdp{nullptr};
  for (const auto& adp : period->GetAdaptationSets())
  {
    if (adp->GetStreamType() == PLAYLIST::StreamType::VIDEO)
      videoAdp = adp.get();
    else if (adp->GetStreamType() == PLAYLIST::StreamType::AUDIO)
      audioAdp = adp.get();
  }
  ASSERT_NE(videoAdp, nullptr);
  ASSERT_NE(audioAdp, nullptr);

  PLAYLIST::CRepresentation* videoRep = videoAdp->GetRepresentations()[0].get();
  videoRep->SetIsEnabled(true);
  ASSERT_TRUE(OpenTestFileVariant("hls/live_ads/preroll_3.m3u8", videoRep->GetSourceUrl(), period,
                                  videoAdp, videoRep));
  RunManifestUpdate("hls/live_ads/midroll_2.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 3);
  ASSERT_EQ(tree->m_periods[0]->GetSequence(), 0);
  ASSERT_EQ(tree->m_periods[1]->GetSequence(), 2);
  ASSERT_EQ(tree->m_periods[2]->GetSequence(), 3);

  PLAYLIST::CRepresentation* audioRep = audioAdp->GetRepresentations()[0].get();
  EXPECT_FALSE(OpenTestFileVariant("hls/live_ads/restart_1.m3u8", audioRep->GetSourceUrl(),
                                   tree->m_periods[0].get(), audioAdp, audioRep));

  EXPECT_EQ(tree->m_periods[0]->GetSequence(), 0);
  size_t sequenceTwoCount{0};
  for (const auto& currentPeriod : tree->m_periods)
  {
    if (currentPeriod->GetSequence() == 2)
      ++sequenceTwoCount;
  }
  EXPECT_EQ(sequenceTwoCount, 1);
}

TEST_F(HLSTreeTest, LiveUnknownDiscontinuitySequenceWithTrailingDiscontinuity)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/notfound_1.m3u8", 1));
  ASSERT_EQ(tree->m_periods.size(), 2);
  uint16_t nextPeriodIndex{1};
  for (const auto& period : tree->m_periods)
  {
    if (period->GetIndex() >= nextPeriodIndex)
      nextPeriodIndex = period->GetIndex() + 1;
  }

  RunManifestUpdate("hls/live_ads/notfound_error.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 1);
  EXPECT_EQ(tree->m_periods.back()->GetSequence(), 0);

  testHelper::effectiveUrl = "https://foo.bar/new/index.m3u8";
  RunManifestUpdate("hls/live_ads/notfound_2.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 2);
  EXPECT_EQ(tree->m_periods.back()->GetSequence(), 6);
  EXPECT_EQ(tree->m_periods.back()->GetIndex(), nextPeriodIndex);
}

// Live playlist with a server-side inserted ad (pattern of Twitch): the playlist starts with
// EXT-X-DISCONTINUITY and the ad, at the end of the ad an EXT-X-DISCONTINUITY comes before
// the first live segment exists (only EXT-X-TWITCH-PREFETCH follows it).
// Video and audio playlists are updated each, as in playback.
TEST_F(HLSTreeTest, LiveTrailingDiscontinuityWithoutSegments)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/preroll_1.m3u8", 2));

  // The leading discontinuity leaves the first period without segments, the ad is the second
  ASSERT_EQ(tree->m_periods.size(), 2);
  PLAYLIST::CPeriod* adPeriod = SwitchToNextPeriod(tree);
  ASSERT_NE(adPeriod, nullptr);
  EXPECT_EQ(adPeriod->GetSequence(), 1);

  // Trailing discontinuity: no period without segments, the ad segments stay
  RunManifestUpdate("hls/live_ads/preroll_2.m3u8");
  EXPECT_EQ(tree->m_periods.size(), 2);
  for (size_t adp = 0; adp < 2; ++adp)
    EXPECT_EQ(Repr(adPeriod, adp)->Timeline().GetSize(), 3);
  CheckPeriods(tree, 2, "preroll_2");

  RunManifestUpdate("hls/live_ads/preroll_3.m3u8");
  ASSERT_EQ(tree->m_periods.size(), 3);
  CheckPeriods(tree, 2, "preroll_3");

  // At the end of the ad, the next period is the live one, for video and audio
  PLAYLIST::CPeriod* livePeriod = SwitchToNextPeriod(tree);
  ASSERT_NE(livePeriod, nullptr);
  EXPECT_EQ(livePeriod->GetSequence(), 2);
  for (size_t adp = 0; adp < 2; ++adp)
    EXPECT_EQ(FirstSegUrl(livePeriod, adp), "https://foo.bar/live3.ts");

  RunManifestUpdate("hls/live_ads/preroll_4.m3u8");
  EXPECT_EQ(Repr(livePeriod)->Timeline().GetSize(), 3);
}

// Twitch has no EXT-X-DISCONTINUITY-SEQUENCE: when an ad and its discontinuities leave the
// playlist at once (MEDIA-SEQUENCE jumps), the counting from the first segment changes.
// Pre-roll, then a mid-roll of two ads: the live segments leave the playlist first, then
// MEDIA-SEQUENCE stays the same while the ads accumulate behind a leading discontinuity.
TEST_F(HLSTreeTest, LiveAdBreaksWithoutDiscontinuitySequence)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/preroll_1.m3u8", 2));
  ASSERT_NE(SwitchToNextPeriod(tree), nullptr); // Pre-roll ad
  RunManifestUpdate("hls/live_ads/preroll_2.m3u8");
  RunManifestUpdate("hls/live_ads/preroll_3.m3u8");
  PLAYLIST::CPeriod* live = SwitchToNextPeriod(tree);
  ASSERT_NE(live, nullptr);
  const uint32_t liveSeq = live->GetSequence();

  RunManifestUpdate("hls/live_ads/preroll_4.m3u8");
  RunManifestUpdate("hls/live_ads/preroll_5.m3u8"); // The ad left the playlist

  // The live period keeps its sequence number, the outdated periods are removed
  ASSERT_EQ(tree->m_periods.size(), 1);
  EXPECT_EQ(tree->m_periods[0].get(), live);
  EXPECT_EQ(live->GetSequence(), liveSeq);
  for (size_t adp = 0; adp < 2; ++adp)
    EXPECT_EQ(FirstSegUrl(live, adp), "https://foo.bar/live4.ts");

  RunManifestUpdate("hls/live_ads/midroll_1.m3u8"); // Trailing discontinuity
  EXPECT_EQ(tree->m_periods.size(), 1);

  // The update that brings a period, then the switch to it
  struct
  {
    std::vector<std::string> updates;
    std::string firstSeg;
  } steps[] = {{{"midroll_2"}, "ad8.ts"},
               {{"midroll_3", "midroll_4"}, "ad11.ts"},
               {{"midroll_5", "midroll_6"}, "live14.ts"}};
  for (size_t i = 0; i < std::size(steps); ++i)
  {
    SCOPED_TRACE(steps[i].firstSeg);
    for (const std::string& file : steps[i].updates)
    {
      RunManifestUpdate("hls/live_ads/" + file + ".m3u8");
      CheckPeriods(tree, 2, file);
    }
    PLAYLIST::CPeriod* next = SwitchToNextPeriod(tree);
    ASSERT_NE(next, nullptr);
    EXPECT_EQ(next->GetSequence(), liveSeq + 1 + i);
    for (size_t adp = 0; adp < 2; ++adp)
      EXPECT_EQ(FirstSegUrl(next, adp), "https://foo.bar/" + steps[i].firstSeg);
  }

  // The ads left the playlist: only the live period stays, with its sequence number
  PLAYLIST::CPeriod* liveAgain = tree->m_currentPeriod;
  RunManifestUpdate("hls/live_ads/midroll_7.m3u8");
  ASSERT_EQ(tree->m_periods.size(), 1);
  EXPECT_EQ(tree->m_periods[0].get(), liveAgain);
  EXPECT_EQ(liveAgain->GetSequence(), liveSeq + 3);
  EXPECT_EQ(FirstSegUrl(liveAgain), "https://foo.bar/live15.ts");
}

// Updates missed (e.g. network outage) right after an ad: all segments of the update are newer
// than the known ones, the playback continues with the newest period, outdated ones are removed
TEST_F(HLSTreeTest, LiveDiscontinuitySequenceAfterMissedUpdates)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/preroll_1.m3u8", 1));
  ASSERT_NE(SwitchToNextPeriod(tree), nullptr);
  for (const char* file : {"preroll_3", "midroll_1", "midroll_2", "midroll_6"})
    RunManifestUpdate(std::string("hls/live_ads/") + file + ".m3u8");
  ASSERT_GE(tree->m_periods.size(), 3);
  PLAYLIST::CPeriod* live = tree->m_periods.back().get();
  const uint32_t liveSeq = live->GetSequence();
  tree->m_currentPeriod = live;

  RunManifestUpdate("hls/live_ads/gap_1.m3u8");

  ASSERT_EQ(tree->m_periods.size(), 1);
  EXPECT_EQ(tree->m_periods[0].get(), live);
  EXPECT_EQ(live->GetSequence(), liveSeq);
  EXPECT_EQ(FirstSegUrl(live), "https://foo.bar/live30.ts");
}

// The discontinuity sequence is only taken from a known segment with the same number and time
TEST_F(HLSTreeTest, LiveDiscontinuitySequenceFromKnownSegment)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/preroll_1.m3u8", 1));
  ASSERT_NE(SwitchToNextPeriod(tree), nullptr);
  RunManifestUpdate("hls/live_ads/preroll_4.m3u8"); // Live period with live3 to live5
  auto* testTree = static_cast<HLSTestTree*>(tree);

  // Same segments, as after the ad left the playlist
  EXPECT_EQ(testTree->FindDiscSequenceInFile("hls/live_ads/preroll_5.m3u8", 4), 2);
  // Leading discontinuity before the ad: the parser counts it, one less
  EXPECT_EQ(testTree->FindDiscSequenceInFile("hls/live_ads/preroll_4.m3u8", 0), 0);
  // Two leading discontinuities before the live segment: subtract both from its known period
  EXPECT_EQ(testTree->FindDiscSequenceInFile("hls/live_ads/two_leading_discontinuities.m3u8", 3),
            0);
  // The matched sequence is smaller than the number of leading discontinuities
  EXPECT_EQ(testTree->FindDiscSequenceInFile(
                "hls/live_ads/two_leading_discontinuities_underflow.m3u8", 0),
            std::nullopt);
  // Same numbers, other times (numbering restarted): not determined
  EXPECT_EQ(testTree->FindDiscSequenceInFile("hls/live_ads/restart_1.m3u8", 4), std::nullopt);
}

TEST_F(HLSTreeTest, LiveDiscontinuitySequenceIgnoresProgramDateTimeForRelativePts)
{
  ASSERT_TRUE(OpenLiveAdsVariant("hls/live_ads/media_sequence_key_1.m3u8", 1));
  ASSERT_EQ(tree->m_periods.size(), 2);

  auto* testTree = static_cast<HLSTestTree*>(tree);
  EXPECT_EQ(testTree->FindDiscSequenceInFile("hls/live_ads/restart_1.m3u8", 100), 0);
}
