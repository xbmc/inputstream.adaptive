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


class HLSTreeTest : public ::testing::Test
{
protected:
  void SetUp() override
  {
    CSrvBroker::GetInstance()->Initialize();
    m_reprChooser = new CTestRepresentationChooserDefault();
    tree = new HLSTestTree();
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

TEST_F(HLSTreeTest, LiveUpdateWithUnknownDiscontinuitySequence)
{
  OpenTestFileMaster("hls/1v_master.m3u8", "https://foo.bar/master.m3u8");
  std::string var_download_url = tree->m_currentRepr->GetSourceUrl();

  bool ret = OpenTestFileVariant("hls/ts_live_discseq_upd_1.m3u8", var_download_url,
                                 tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);
  EXPECT_EQ(ret, true);
  EXPECT_EQ(tree->m_periods.size(), 1);

  // The update belongs to a discontinuity that has never been seen as EXT-X-DISCONTINUITY tag
  ret = OpenTestFileVariant("hls/ts_live_discseq_upd_2.m3u8", var_download_url,
                            tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);
  EXPECT_EQ(ret, true);

  auto& periods = tree->m_periods;
  ASSERT_EQ(periods.size(), 2);

  // the outdated period in use is emptied to force the switch to the next one
  auto& p1repr = periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0];
  EXPECT_EQ(p1repr->Timeline().IsEmpty(), true);

  EXPECT_EQ(periods[1]->GetSequence(), 1);
  EXPECT_EQ(periods[1]->GetTlDuration() * 1000 / periods[1]->GetTimescale(), 15000);
  auto& p2repr = periods[1]->GetAdaptationSets()[0]->GetRepresentations()[0];
  ASSERT_EQ(p2repr->Timeline().GetSize(), 3);
  EXPECT_EQ(p2repr->Timeline().GetFront()->url, "clip_b/seg_00000.ts");
  EXPECT_EQ(p2repr->GetStartNumber(), 240);
}

TEST_F(HLSTreeTest, LiveWaitingStreamLeavesOutdatedPeriod)
{
  OpenTestFileMaster("hls/1v_master.m3u8", "https://foo.bar/master.m3u8");
  std::string var_download_url = tree->m_currentRepr->GetSourceUrl();

  bool ret = OpenTestFileVariant("hls/ts_live_discseq_upd_1.m3u8", var_download_url,
                                 tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);
  ASSERT_EQ(ret, true);

  TestAdaptiveStream stream(tree, tree->m_currentAdpSet, tree->m_currentRepr);
  stream.start_stream();

  // Consume all segments, so that the stream waits for new ones
  uint8_t buf[16];
  for (int i = 0; i < 10 && !stream.IsWaitingForSegment(); ++i)
  {
    stream.read(buf, sizeof(buf));
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_EQ(stream.IsWaitingForSegment(), true);
  EXPECT_EQ(stream.OnSampleRequested(), true);

  // The update moves the segments to a new period and empties the one in use
  ret = OpenTestFileVariant("hls/ts_live_discseq_upd_2.m3u8", var_download_url,
                            tree->m_currentPeriod, tree->m_currentAdpSet, tree->m_currentRepr);
  ASSERT_EQ(ret, true);

  // OnSampleRequested checks the state at intervals of 500 ms
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  EXPECT_EQ(stream.OnSampleRequested(), false);
  EXPECT_EQ(stream.read(buf, sizeof(buf)), 0);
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

TEST_F(HLSTreeTest, LiveStalePlaylistUpdateIgnored)
{
  OpenTestFileMaster("hls/1v_master.m3u8", "https://foo.bar/master.m3u8");

  auto& period = tree->m_periods[0];
  auto adp = period->GetAdaptationSets()[0].get();
  auto rep = adp->GetRepresentations()[0].get();
  const std::string url = rep->GetSourceUrl();

  // Segments 100 to 105
  EXPECT_EQ(OpenTestFileVariant("hls/live_stream_seq100.m3u8", url, period.get(), adp, rep), true);
  EXPECT_EQ(rep->GetStartNumber(), 100);
  EXPECT_EQ(rep->Timeline().GetSize(), 6);

  const std::string baseUrl = rep->GetBaseUrl();

  // A stale update (segments 98 to 103), here from another location, must not move the timeline
  // backwards nor change the base url and the initialization segment of the segments kept
  EXPECT_EQ(OpenTestFileVariant("hls/live_stream_seq98_stale.m3u8",
                                "https://foo.bar/stale/stream.m3u8", period.get(), adp, rep),
            false);
  EXPECT_EQ(rep->GetBaseUrl(), baseUrl);
  EXPECT_EQ(rep->GetInitSegment()->url, "init.mp4");
  EXPECT_EQ(rep->GetStartNumber(), 100);
  EXPECT_EQ(rep->Timeline().GetSize(), 6);
  EXPECT_EQ(rep->Timeline().GetBack()->url, "segment_105.m4s");

  // The next regular update (segments 101 to 106) is applied
  EXPECT_EQ(OpenTestFileVariant("hls/live_stream_seq101.m3u8", url, period.get(), adp, rep), true);
  EXPECT_EQ(rep->GetStartNumber(), 101);
  EXPECT_EQ(rep->Timeline().GetSize(), 6);
}
