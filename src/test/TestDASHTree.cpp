/*
 *  Copyright (C) 2021 Team Kodi
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#include "../CompKodiProps.h"
#include "../SrvBroker.h"
#include "../decrypters/Helpers.h"
#include "../utils/Base64Utils.h"
#include "../utils/UrlUtils.h"
#include "../utils/Utils.h"
#include "TestHelper.h"

#include <gtest/gtest.h>

using namespace UTILS;

class DASHTreeTest : public ::testing::Test
{
protected:
  void SetUp() override
  {
    CSrvBroker::GetInstance()->Initialize();
    m_reprChooser = new CTestRepresentationChooserDefault();
    tree = new DASHTestTree();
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

  void OpenTestFile(std::string filePath) { OpenTestFile(filePath, "http://foo.bar/" + filePath); }

  void OpenTestFile(std::string filePath, std::string url) { OpenTestFile(filePath, url, {}, ""); }

  void OpenTestFile(std::string filePath, std::string url, std::map<std::string, std::string> manifestHeaders)
  {
    OpenTestFile(filePath, url, manifestHeaders, "");
  }

  void OpenTestFile(std::string filePath,
                    std::string url,
                    std::map<std::string, std::string> manifestHeaders,
                    std::string manifestUpdParams)
  {
    testHelper::testFile = filePath;

    CSrvBroker::GetInstance()->InitStage1(m_kodiProps);

    // Download the manifest
    UTILS::CURL::HTTPResponse resp;
    if (!testHelper::DownloadFile(url, {}, {}, resp))
    {
      LOG::Log(LOGERROR, "Cannot download \"%s\" DASH manifest file.", url.c_str());
      exit(1);
    }

    ADP::KODI_PROPS::ChooserProps chooserProps;
    m_reprChooser->Initialize(chooserProps);
    // We set the download speed to calculate the initial network bandwidth
    m_reprChooser->SetDownloadSpeed(500000);

    tree->Configure(m_reprChooser, manifestUpdParams);

    // Parse the manifest
    if (!tree->Open(resp.effectiveUrl, resp.headers, resp.data))
    {
      LOG::Log(LOGERROR, "Cannot open \"%s\" DASH manifest.", url.c_str());
      exit(1);
    }
    tree->PostOpen();
  }

  // To set custom Kodi properties, must be called before OpenTestFile method
  void SetKodiProps(bool isPlayTimeshift)
  {
    m_kodiProps.emplace("inputstream.adaptive.play_timeshift_buffer", isPlayTimeshift ? "true" : "false");
  }

  DASHTestTree* tree;
  CHOOSER::IRepresentationChooser* m_reprChooser{nullptr};
  std::map<std::string, std::string> m_kodiProps;
};

class DASHTreeAdaptiveStreamTest : public DASHTreeTest
{
protected:
  void SetUp() override
  {
    DASHTreeTest::SetUp();
  }

  void TearDown() override
  {
    delete testStream;
    DASHTreeTest::TearDown();
  }

  void SetTestStream(TestAdaptiveStream* newStream)
  {
    delete testStream;
    testHelper::downloadList.clear();
    testStream = newStream;
  }

  TestAdaptiveStream* NewStream(PLAYLIST::CAdaptationSet* adp)
  {
    return NewStream(adp, nullptr);
  }

  TestAdaptiveStream* NewStream(PLAYLIST::CAdaptationSet* adp, PLAYLIST::CRepresentation* repr)
  {
    PLAYLIST::CRepresentation* initialRepr = repr;
    if (!repr)
      initialRepr = tree->GetRepChooser()->GetRepresentation(adp);

    return new TestAdaptiveStream(tree, adp, initialRepr);
  }

  void StartStream(TestAdaptiveStream* stream)
  {
    stream->start_stream();
    // prevent race condition leading to deadlock, see ReadSegments
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  void ReadSegments(TestAdaptiveStream* stream,
                    uint32_t bytesToRead,
                    uint32_t reads)
  {
    // Rudimentary simulation of running a stream and consuming segment data.
    // Normally AdaptiveStream::read is called from a sample reader for the exact
    // amount of bytes needed to supply the next sample until the segment is
    // exhausted. Here our segments are a fixed size (16 bytes) and for testing we can
    // optimally call to read 1 segment per AdaptiveStream::read
    bool ret;
    for (unsigned int i = 0; i < reads; i++)
    {
      ret = stream->read(&buf, bytesToRead);
      // prevent race condition leading to deadlock
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      if (!ret)
        break;
    }

    // Decrement last updated time so live manifest will always refresh on each segment
    // in order to test manifest update changes
    tree->SetLastUpdated(std::chrono::system_clock::now() - std::chrono::seconds(2));
    stream->SetLastUpdated(std::chrono::system_clock::now() - std::chrono::seconds(2));
  }

  TestAdaptiveStream* testStream = nullptr;
  TestAdaptiveStream* newStream = nullptr;
  std::vector<std::string> downloadedUrls;
  std::map<std::string, std::string> mediaHeaders;
  unsigned char buf[16];
};

TEST_F(DASHTreeTest, CalculateBaseURL)
{
  // No BaseURL tags
  OpenTestFile("mpd/segtpl.mpd", "https://foo.bar/mpd/test.mpd");
  EXPECT_EQ(tree->base_url_, "https://foo.bar/mpd/");
}

TEST_F(DASHTreeTest, CalculateBaseUrlFromRedirect)
{
  testHelper::effectiveUrl = "https://foo.bar/mpd/stream.mpd";
  OpenTestFile("mpd/segtpl.mpd", "https://bit.ly/abcd.mpd");
  EXPECT_EQ(tree->base_url_, "https://foo.bar/mpd/");
  EXPECT_EQ(tree->manifest_url_, "https://foo.bar/mpd/stream.mpd");
}

TEST_F(DASHTreeTest, CalculateBaseURLFromBaseURLTag)
{
  OpenTestFile("mpd/segtpl_baseurlinmpd.mpd", "https://bit.ly/abcd");
  EXPECT_EQ(tree->m_currentPeriod->GetBaseUrl(), "https://foo.bar/mpd/");
}

TEST_F(DASHTreeAdaptiveStreamTest, CalculateBaseURLWithNoSlashOutsidePeriod)
{
  SetKodiProps(true);

  // BaseURL outside period with no trailing slash
  OpenTestFile("mpd/segtpl_baseurl_noslash_outside.mpd", "https://bit.ly/abcd");

  EXPECT_EQ(tree->m_currentPeriod->GetBaseUrl(), "https://foo.bar/mpd/");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));

  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/mpd/V300/init.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/mpd/V300/4999850.m4s");
}

TEST_F(DASHTreeAdaptiveStreamTest, CalculateSegTplWithNoSlashes)
{
  // BaseURL inside period with no trailing slash, uses segtpl, media/init doesn't start with slash
  OpenTestFile("mpd/segtpl_baseurl_noslashs.mpd", "https://foo.bar/initialpath/test.mpd");

  EXPECT_EQ(tree->m_currentPeriod->GetBaseUrl(), "https://foo.bar/guid.ism/dash/");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));

  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/guid.ism/dash/media-video=66000.dash");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/guid.ism/dash/media-video=66000-1.m4s");
}

TEST_F(DASHTreeAdaptiveStreamTest, CalculateSegTplWithMediaInitSlash)
{
  // BaseURL inside period with no trailing slash, uses segtpl, media/init starts with slash
  OpenTestFile("mpd/segtpl_slash_baseurl_noslash.mpd", "https://foo.bar/initialpath/test.mpd");

  EXPECT_EQ(tree->m_currentPeriod->GetBaseUrl(), "https://foo.bar/guid.ism/dash/");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));

  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/media-video=66000.dash");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/media-video=66000-1.m4s");
}

TEST_F(DASHTreeAdaptiveStreamTest, CalculateSegTplWithBaseURLSlash)
{
  // BaseURL inside period with trailing slash, uses segtpl, media/init doesn't start with slash
  OpenTestFile("mpd/segtpl_noslash_baseurl_slash.mpd", "https://foo.bar/initialpath/test.mpd");

  EXPECT_EQ(tree->m_currentPeriod->GetBaseUrl(), "https://foo.bar/guid.ism/dash/");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));

  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/guid.ism/dash/media-video=66000.dash");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/guid.ism/dash/media-video=66000-1.m4s");
}

TEST_F(DASHTreeAdaptiveStreamTest, CalculateSegTplWithBaseURLAndMediaInitSlash)
{
  // BaseURL inside period with trailing slash, uses segtpl, media/init starts with slash
  OpenTestFile("mpd/segtpl_slash_baseurl_slash.mpd", "https://foo.bar/initialpath/test.mpd");

  EXPECT_EQ(tree->m_currentPeriod->GetBaseUrl(), "https://foo.bar/guid.ism/dash/");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));

  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/media-video=66000.dash");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/media-video=66000-1.m4s");
}

TEST_F(DASHTreeTest, CalculateBaseURLInRepRangeBytes)
{
  // Byteranged indexing
  OpenTestFile("mpd/segmentbase.mpd", "https://foo.bar/test.mpd");
  EXPECT_EQ(tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0]->GetBaseUrl(),
            "https://foo.bar/video/23.98p/r0/vid10.mp4");
}

TEST_F(DASHTreeTest, CalculateCorrectSegmentNumbersFromSegmentTimeline)
{
  // SegmentTimeline, availabilityStartTime is greater than epoch
  OpenTestFile("mpd/segtimeline_live_ast.mpd");

  auto& segments =
      tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(segments.GetSize(), 13);
  EXPECT_EQ(segments.Get(0)->m_number, 487050);
  EXPECT_EQ(segments.Get(12)->m_number, 487062);
}

TEST_F(DASHTreeTest, CalculateCorrectSegmentNumbersFromSegmentTemplateWithOldPublishTime)
{
  tree->SetNowTime(1617229334000);

  OpenTestFile("mpd/segtpl_old_publish_time.mpd");

  auto& segments = tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(segments.GetSize(), 31);
  EXPECT_EQ(segments.Get(0)->m_number, 603271);
}

TEST_F(DASHTreeTest, CalculateCorrectFpsScaleFromAdaptionSet)
{
  OpenTestFile("mpd/fps_scale_adaptset.mpd");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetFrameRate(), 24000);
  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetFrameRateScale(), 1001);

  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->GetFrameRate(), 30);
  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->GetFrameRateScale(), 1);

  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->GetFrameRate(), 25);
  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->GetFrameRateScale(), 1);

  EXPECT_EQ(adpSets[3]->GetRepresentations()[0]->GetFrameRate(), 25000);
  EXPECT_EQ(adpSets[3]->GetRepresentations()[0]->GetFrameRateScale(), 1000);

  EXPECT_EQ(adpSets[4]->GetRepresentations()[0]->GetFrameRate(), 25);
  EXPECT_EQ(adpSets[4]->GetRepresentations()[0]->GetFrameRateScale(), 1);

  EXPECT_EQ(adpSets[5]->GetRepresentations()[0]->GetFrameRate(), 30);
  EXPECT_EQ(adpSets[5]->GetRepresentations()[0]->GetFrameRateScale(), 1);

  EXPECT_EQ(adpSets[6]->GetRepresentations()[0]->GetFrameRate(), 25000);
  EXPECT_EQ(adpSets[6]->GetRepresentations()[0]->GetFrameRateScale(), 1000);
}

TEST_F(DASHTreeAdaptiveStreamTest, replacePlaceHolders)
{
  SetKodiProps(true);
  OpenTestFile("mpd/placeholders.mpd", "https://foo.bar/placeholders.mpd");
  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));

  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/videosd-400x224/init.mp4");
  EXPECT_EQ(testHelper::downloadList[4], "https://foo.bar/videosd-400x224/segment_487053.m4s");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[1].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/videosd-400x224/segment_00487050.m4s");
  EXPECT_EQ(testHelper::downloadList[4], "https://foo.bar/videosd-400x224/segment_00487053.m4s");
  
  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[2].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/videosd-400x224/segment_263007000000.m4s");
  EXPECT_EQ(testHelper::downloadList[4], "https://foo.bar/videosd-400x224/segment_263008620000.m4s");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[3].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/videosd-400x224/segment_00263007000000");
  EXPECT_EQ(testHelper::downloadList[4], "https://foo.bar/videosd-400x224/segment_00263008620000");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[4].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/videosd-400x224/segment_487050.m4s?t=263007000000");
  EXPECT_EQ(testHelper::downloadList[4], "https://foo.bar/videosd-400x224/segment_487053.m4s?t=263008620000");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[5].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/videosd-400x224/segment_00487050.m4s?t=00263007000000");
  EXPECT_EQ(testHelper::downloadList[4], "https://foo.bar/videosd-400x224/segment_00487053.m4s?t=00263008620000");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[6].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/videosd-400x224/init.mp4");
  EXPECT_EQ(testHelper::downloadList[4], "https://foo.bar/videosd-400x224/segment.m4s");
}

TEST_F(DASHTreeTest, isLiveManifestOnLiveSegmentTimeline)
{
  OpenTestFile("mpd/segtimeline_live_pd.mpd");
  EXPECT_EQ(tree->IsLive(), true);
}

TEST_F(DASHTreeTest, isLiveManifestOnVODSegmentTimeline)
{
  OpenTestFile("mpd/segtimeline_vod.mpd");
  EXPECT_EQ(tree->IsLive(), false);
}

TEST_F(DASHTreeTest, CalculatePsshDefaultKid)
{
  OpenTestFile("mpd/pssh_default_kid.mpd");

  const std::string kid1 = "0101f49e117cec8ed60627d7cb46ae38";
  const std::vector<uint8_t> pssh1 = BASE64::Decode("AAAANHBzc2gAAAAA7e+LqXnWSs6jyCfc1R0h7QAAABQIARIQblodJidXR9eARuql0dNLWg==");
  auto& adp1repr1 = tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0];
  
  EXPECT_EQ(adp1repr1->DrmInfos().size(), 1);
  // The following KID on manifest is represented as UUID and dashes must be deleted (string size 36 to 32)
  EXPECT_EQ(adp1repr1->DrmInfos()[0].defaultKid.size(), 32);
  EXPECT_EQ(adp1repr1->DrmInfos()[0].defaultKid, kid1);
  EXPECT_EQ(adp1repr1->DrmInfos()[0].initData, pssh1);

  const std::string kid2 = "01004b6f0835b8079098c070dc30a6c7";
  const std::vector<uint8_t> pssh2 = BASE64::Decode("AAAANHBzc2gAAAAA7e+LqXnWSs6jyCfc1R0h7QAAABQIARIQnrQFDeRLSAKTLifXUIPiZg==");
  auto& adp2repr1 = tree->m_periods[0]->GetAdaptationSets()[1]->GetRepresentations()[0];

  EXPECT_EQ(adp2repr1->DrmInfos().size(), 1);
  EXPECT_EQ(adp2repr1->DrmInfos()[0].defaultKid.size(), 32);
  EXPECT_EQ(adp2repr1->DrmInfos()[0].defaultKid, kid2);
  EXPECT_EQ(adp2repr1->DrmInfos()[0].initData, pssh2);
}

TEST_F(DASHTreeTest, PsshNoCenc)
{
  OpenTestFile("mpd/adaptation_set_merge.mpd");

  // This manifest provides on ContentProtection the PSSH data without using the CENC PSSH format,
  // on parsing the PSSH is expected to be converted to the CENC standard

  const std::string kidCommon = "16b2ee1ac691450ea19c84e40f8e6221";
  const std::vector<uint8_t> psshWidevine = BASE64::Decode("AAAAeXBzc2gAAAAA7e+LqXnWSs6jyCfc1R0h7QAAAFkIARIQFrLuGsaRRQ6hnITkD45iIRoGYW1hem9uIjVjaWQ6RnJMdUdzYVJSUTZobklUa0Q0NWlJUT09LDgwdVhRbEhiVENTenI1K25RcU5MclE9PSoCU0QyAA==");
  const std::vector<uint8_t> psshPlayready = BASE64::Decode("AAACjHBzc2gAAAAAmgTweZhAQoarkuZb4IhflQAAAmxsAgAAAQABAGICPABXAFIATQBIAEUAQQBEAEUAUgAgAHgAbQBsAG4AcwA9ACIAaAB0AHQAcAA6AC8ALwBzAGMAaABlAG0AYQBzAC4AbQBpAGMAcgBvAHMAbwBmAHQALgBjAG8AbQAvAEQAUgBNAC8AMgAwADAANwAvADAAMwAvAFAAbABhAHkAUgBlAGEAZAB5AEgAZQBhAGQAZQByACIAIAB2AGUAcgBzAGkAbwBuAD0AIgA0AC4AMAAuADAALgAwACIAPgA8AEQAQQBUAEEAPgA8AFAAUgBPAFQARQBDAFQASQBOAEYATwA+ADwASwBFAFkATABFAE4APgAxADYAPAAvAEsARQBZAEwARQBOAD4APABBAEwARwBJAEQAPgBBAEUAUwBDAFQAUgA8AC8AQQBMAEcASQBEAD4APAAvAFAAUgBPAFQARQBDAFQASQBOAEYATwA+ADwASwBJAEQAPgBHAHUANgB5AEYAcABIAEcARABrAFcAaABuAEkAVABrAEQANAA1AGkASQBRAD0APQA8AC8ASwBJAEQAPgA8AEMASABFAEMASwBTAFUATQA+AFAAUwBFAFEAcQA1ADAASgAzAHcAZwA9ADwALwBDAEgARQBDAEsAUwBVAE0APgA8AEwAQQBfAFUAUgBMAD4AaAB0AHQAcABzADoALwAvAHAAcgBsAHMALgBhAHQAdgAtAHAAcwAuAGEAbQBhAHoAbwBuAC4AYwBvAG0ALwBjAGQAcAA8AC8ATABBAF8AVQBSAEwAPgA8AC8ARABBAFQAQQA+ADwALwBXAFIATQBIAEUAQQBEAEUAUgA+AA==");
  auto& adp1repr1 = tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0];

  EXPECT_EQ(adp1repr1->DrmInfos().size(), 2);
  for (auto& drmInfo : adp1repr1->DrmInfos())
  {
    if (drmInfo.keySystem == DRM::KS_WIDEVINE)
    {
      EXPECT_EQ(drmInfo.defaultKid.size(), 32);
      EXPECT_EQ(drmInfo.defaultKid, kidCommon);
      EXPECT_EQ(drmInfo.initData, psshWidevine);
    }
    else if (drmInfo.keySystem == DRM::KS_PLAYREADY)
    {
      EXPECT_EQ(drmInfo.defaultKid.size(), 32);
      EXPECT_EQ(drmInfo.defaultKid, kidCommon);
      EXPECT_EQ(drmInfo.initData, psshPlayready);
    }
    else
    {
      FAIL() << "Error unexpected Key System";
    }
  }
}

TEST_F(DASHTreeAdaptiveStreamTest, subtitles)
{
  OpenTestFile("mpd/subtitles.mpd", "https://foo.bar/subtitles.mpd");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  EXPECT_EQ(adpSets[1]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[1]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_TTML), true);
  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[2]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[2]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_TTML), true);
  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[3]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[3]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[3]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_TTML), true);
  EXPECT_EQ(adpSets[3]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[4]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[4]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[4]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_TTML), true);
  EXPECT_EQ(adpSets[4]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[5]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[5]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[5]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_WVTT), true);
  EXPECT_EQ(adpSets[5]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[6]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[6]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[6]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_WVTT), true);
  EXPECT_EQ(adpSets[6]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[7]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[7]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[7]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_WVTT), true);
  EXPECT_EQ(adpSets[7]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[8]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[8]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[8]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_WVTT), true);
  EXPECT_EQ(adpSets[8]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[9]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[9]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[9]->GetRepresentations()[0]->GetCodecs(), "my_codec"), true);
  EXPECT_EQ(adpSets[9]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[10]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[10]->GetRepresentations()[0]->IsSubtitleFileStream(), true);
  EXPECT_EQ(CODEC::Contains(adpSets[10]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_TTML), true);
  EXPECT_EQ(adpSets[10]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::TEXT);

  EXPECT_EQ(adpSets[11]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[11]->GetRepresentations()[0]->GetMimeType(), "application/mp4");
  EXPECT_EQ(CODEC::Contains(adpSets[11]->GetRepresentations()[0]->GetCodecs(), CODEC::FOURCC_STPP), true);
  EXPECT_EQ(adpSets[11]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::MP4);

  SetTestStream(NewStream(adpSets[11].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/11/init.mp4");
  EXPECT_EQ(testHelper::downloadList[4], "https://foo.bar/11/0004.m4s");

  EXPECT_EQ(adpSets[12]->GetStreamType(), PLAYLIST::StreamType::SUBTITLE);
  EXPECT_EQ(adpSets[12]->GetMimeType(), "application/mp4");
  EXPECT_EQ(CODEC::Contains(adpSets[12]->GetRepresentations()[0]->GetCodecs(), "stpp.ttml.im1t"), true);
  EXPECT_EQ(adpSets[12]->GetRepresentations()[0]->GetContainerType(), PLAYLIST::ContainerType::MP4);

  SetTestStream(NewStream(adpSets[12].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/tears-of-steel-multiple-subtitles-12.dash");
  EXPECT_EQ(testHelper::downloadList[4], "https://foo.bar/tears-of-steel-multiple-subtitles-12-12000.dash");
}

TEST_F(DASHTreeTest, CalculateMultipleSegTpl)
{
  OpenTestFile("mpd/segtpl_multiple.mpd", "https://foo.bar/dash/multiple.mpd");

  EXPECT_EQ(tree->base_url_, "https://foo.bar/dash/");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetSegmentTemplate()->GetInitialization(), "3c1055cb-a842-4449-b393-7f31693b4a8f_1_448x252init.mp4");
  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetSegmentTemplate()->GetMedia(), "3c1055cb-a842-4449-b393-7f31693b4a8f_1_448x252_$Number%09d$.mp4");
  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetSegmentTemplate()->GetTimescale(), 120000);
  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->Timeline().Get(0)->m_number, 3);

  EXPECT_EQ(adpSets[0]->GetRepresentations()[1]->GetSegmentTemplate()->GetInitialization(), "3c1055cb-a842-4449-b393-7f31693b4a8f_2_1920x1080init.mp4");
  EXPECT_EQ(adpSets[0]->GetRepresentations()[1]->GetSegmentTemplate()->GetMedia(), "3c1055cb-a842-4449-b393-7f31693b4a8f_2_1920x1080_$Number%09d$.mp4");
  EXPECT_EQ(adpSets[0]->GetRepresentations()[1]->GetSegmentTemplate()->GetTimescale(), 90000);
  EXPECT_EQ(adpSets[0]->GetRepresentations()[1]->Timeline().Get(0)->m_number, 5);

  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->GetSegmentTemplate()->GetInitialization(), "3c1055cb-a842-4449-b393-7f31693b4a8f_aac1init.mp4");
  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->GetSegmentTemplate()->GetMedia(), "3c1055cb-a842-4449-b393-7f31693b4a8f_aac1_$Number%09d$.mp4");
  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->GetSegmentTemplate()->GetTimescale(), 48000);
  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->Timeline().Get(0)->m_number, 1);

  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->GetSegmentTemplate()->GetInitialization(), "abc_aac1init.mp4");
  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->GetSegmentTemplate()->GetMedia(), "abc2_$Number%09d$.mp4");
  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->GetSegmentTemplate()->GetTimescale(), 68000);
  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->Timeline().Get(0)->m_number, 5);
}

TEST_F(DASHTreeAdaptiveStreamTest, CalculateRedirectSegTpl)
{
  SetKodiProps(true);
  testHelper::effectiveUrl = "https://foo.bar/mpd/stream.mpd";
  OpenTestFile("mpd/segtpl.mpd", "https://bit.ly/abcd.mpd");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  SetTestStream(NewStream(adpSets[0].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);

  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/mpd/V300/init.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/mpd/V300/4999850.m4s");

  SetTestStream(NewStream(adpSets[1].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/A48/init.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/A48/4999850.m4s");
}

TEST_F(DASHTreeAdaptiveStreamTest, CalculateReprensentationBaseURL)
{
  SetKodiProps(true);
  OpenTestFile("mpd/rep_base_url.mpd", "https://bit.ly/mpd/abcd.mpd");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();
  auto adpSet0 = adpSets[0].get();

  SetTestStream(NewStream(adpSet0, adpSet0->GetRepresentations()[0].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/mpd/slices/A_init.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/mpd/slices/A00000714.m4f");

  SetTestStream(NewStream(adpSet0, adpSet0->GetRepresentations()[1].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://bit.ly/mpd/B_init.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://bit.ly/mpd/B00000714.m4f");

  auto adpSet1 = adpSets[1].get();

  SetTestStream(NewStream(adpSet1, adpSet1->GetRepresentations()[0].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/mpd/slices/A_init.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/mpd/slices/A00000714.m4f");

  SetTestStream(NewStream(adpSet1, adpSet1->GetRepresentations()[1].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/mpd/slices2/B_init.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/mpd/slices2/B00000714.m4f");

  SetTestStream(NewStream(adpSet1, adpSet1->GetRepresentations()[2].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://foo.bar/mpd/slices2/C_init.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://foo.bar/mpd/slices2/C00000714.m4f");
}

TEST_F(DASHTreeAdaptiveStreamTest, CalculateReprensentationBaseURLMultiple)
{
  OpenTestFile(
      "mpd/rep_base_url_multiple.mpd",
      "https://pl.foobar.com/assets/p/c30668ab1d7d10166938f06b9643a254.urlset/manifest.mpd");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  SetTestStream(NewStream(adpSets[0].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);

  EXPECT_EQ(testHelper::downloadList[0], "https://prod.foobar.com/video/assets/p/c30668ab1d7d10166938f06b9643a254.urlset/init-f1-v1-x3.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://prod.foobar.com/video/assets/p/c30668ab1d7d10166938f06b9643a254.urlset/fragment-1-f1-v1-x3.m4s");

  SetTestStream(NewStream(adpSets[1].get()));
  testStream->start_stream();
  ReadSegments(testStream, 16, 5);
  EXPECT_EQ(testHelper::downloadList[0], "https://prod.foobar.com/audio/assets/p/c30668ab1d7d10166938f06b9643a254.urlset/init-f1-a1-x3.mp4");
  EXPECT_EQ(testHelper::downloadList[1], "https://prod.foobar.com/audio/assets/p/c30668ab1d7d10166938f06b9643a254.urlset/fragment-1-f1-a1-x3.m4s");
}

TEST_F(DASHTreeAdaptiveStreamTest, MisalignedSegmentTimeline)
{
  OpenTestFile("mpd/bad_segtimeline_1.mpd", "https://foo.bar/placeholders.mpd");

  auto& repr = tree->m_currentPeriod->GetAdaptationSets()[1]->GetRepresentations()[0];
  // Set the last segment to the current segment to simulate reaching the last segment
  repr->current_segment_ = *repr->Timeline().GetBack();

  EXPECT_EQ(repr->current_segment_->m_time, 95687379264);
  EXPECT_EQ(repr->Timeline().GetPos(*repr->current_segment_), 4);

  tree->RunManifestUpdate("mpd/bad_segtimeline_2.mpd");
  EXPECT_EQ(repr->current_segment_->m_time, 95687381280);
  EXPECT_EQ(repr->Timeline().GetPos(*repr->current_segment_), 2);

  tree->RunManifestUpdate("mpd/bad_segtimeline_3.mpd");
  EXPECT_EQ(repr->current_segment_->m_time, 95687382336);
  EXPECT_EQ(repr->Timeline().GetPos(*repr->current_segment_), 1);

  tree->RunManifestUpdate("mpd/bad_segtimeline_4.mpd");
  EXPECT_EQ(repr->current_segment_->m_time, 95687382337);
  EXPECT_EQ(repr->Timeline().GetPos(*repr->current_segment_), 0);
}

TEST_F(DASHTreeTest, AdaptionSetSwitching)
{
  OpenTestFile("mpd/adaptation_set_switching.mpd");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  EXPECT_EQ(adpSets.size(), 6);
  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetId(), "3");
  EXPECT_EQ(adpSets[0]->GetRepresentations()[1]->GetId(), "1");
  EXPECT_EQ(adpSets[0]->GetRepresentations()[2]->GetId(), "2");
  // Below adaptation set (id 6) should be merged with previous one
  // but since has a different codec will not be merged
  // see note on related DASH parser code
  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->GetId(), "4");

  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->GetId(), "5");
  EXPECT_EQ(adpSets[2]->GetRepresentations()[1]->GetId(), "6");

  EXPECT_EQ(adpSets[3]->GetRepresentations()[0]->GetId(), "7");

  EXPECT_EQ(adpSets[4]->GetRepresentations()[0]->GetId(), "8");

  EXPECT_EQ(adpSets[5]->GetRepresentations()[0]->GetId(), "9");
}

TEST_F(DASHTreeTest, AdaptionSetMerge)
{
  OpenTestFile("mpd/adaptation_set_merge.mpd");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  EXPECT_EQ(adpSets.size(), 6);
  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetId(), "video=100000");
  EXPECT_EQ(adpSets[1]->GetRepresentations()[0]->GetId(), "audio_ja-JP_3=128000");
  EXPECT_EQ(adpSets[2]->GetRepresentations()[0]->GetId(), "audio_es-419_3=128000");
  EXPECT_EQ(adpSets[3]->GetRepresentations()[0]->GetId(), "audio_en-GB_3=96000");
  EXPECT_EQ(adpSets[4]->GetRepresentations()[0]->GetId(), "audio_es-ES=20000");
  // Below two adaptation sets merged
  EXPECT_EQ(adpSets[5]->GetRepresentations()[0]->GetId(), "audio_es-ES_1=64000");
  EXPECT_EQ(adpSets[5]->GetRepresentations()[1]->GetId(), "audio_es-ES_1=64000"); 
}

TEST_F(DASHTreeTest, SuggestedPresentationDelay)
{
  OpenTestFile("mpd/segtpl_spd.mpd", "https://foo.bar/segtpl_spd.mpd");
  EXPECT_EQ(tree->m_liveDelay, 32);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartExactSegmentDurations)
{
  // Video segments 1000-1029 of 1.92 secs, default live delay of 16 secs
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");
  EXPECT_EQ(tree->m_liveDelay, 16);

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));
  StartStream(testStream);
  // Playback starts 9 segments (17.28 secs) from the live edge with segment 1021,
  // the current segment is the one before
  auto& currentSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(currentSeg.has_value());
  EXPECT_EQ(currentSeg->m_number, 1020);
}

TEST_F(DASHTreeTest, LiveSlidingTimeshiftWindow)
{
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");
  EXPECT_TRUE(tree->HasSlidingTimeshiftWindow());
}

TEST_F(DASHTreeTest, LiveNoTimeshiftBufferDepthNotSliding)
{
  // Without the timeShiftBufferDepth attribute the timeshift buffer is infinite
  OpenTestFile("mpd/segtimeline_live_no_tsb.mpd");
  EXPECT_TRUE(tree->IsLive());
  EXPECT_FALSE(tree->HasSlidingTimeshiftWindow());
}

TEST_F(DASHTreeTest, LiveTimeshiftStartMargin)
{
  // 30 secs at most, a quarter of the window, never beyond the live delay limit
  EXPECT_DOUBLE_EQ(adaptive::AdaptiveTree::GetTimeshiftStartMarginSecs(3600, 16, std::nullopt), 30);
  EXPECT_DOUBLE_EQ(adaptive::AdaptiveTree::GetTimeshiftStartMarginSecs(60, 16, std::nullopt), 15);
  EXPECT_DOUBLE_EQ(adaptive::AdaptiveTree::GetTimeshiftStartMarginSecs(20, 16, std::nullopt), 4);
  EXPECT_DOUBLE_EQ(adaptive::AdaptiveTree::GetTimeshiftStartMarginSecs(10, 16, std::nullopt), 0);
  // Far from the start of the window the position has no effect
  EXPECT_DOUBLE_EQ(adaptive::AdaptiveTree::GetTimeshiftStartMarginSecs(3600, 16, 1800), 30);
  // Last read at 34 secs, the displayed position can be at 24 secs
  EXPECT_DOUBLE_EQ(adaptive::AdaptiveTree::GetTimeshiftStartMarginSecs(3600, 16, 34), 24);
  EXPECT_DOUBLE_EQ(adaptive::AdaptiveTree::GetTimeshiftStartMarginSecs(3600, 16, 4), 0);
}

TEST_F(DASHTreeTest, LiveDelayFromAddon)
{
  m_kodiProps.emplace("inputstream.adaptive.manifest_config", "{\"live_delay\":8}");
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");
  EXPECT_EQ(tree->m_liveDelay, 8);
}

TEST_F(DASHTreeTest, LiveDelayFromAddonBelowMinimum)
{
  m_kodiProps.emplace("inputstream.adaptive.manifest_config", "{\"live_delay\":2}");
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");
  EXPECT_EQ(tree->m_liveDelay, 4);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartLowDelayShortSegments)
{
  // Video segments 1000-1029 of 1.92 secs, 3 segments (5.76 secs) exceed the 4 secs delay
  m_kodiProps.emplace("inputstream.adaptive.manifest_config", "{\"live_delay\":4}");
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));
  StartStream(testStream);
  // Playback starts with segment 1027, the current segment is the one before
  auto& currentSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(currentSeg.has_value());
  EXPECT_EQ(currentSeg->m_number, 1026);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartLowDelayMinSegments)
{
  // Video segments 1000-1009 of 6 secs, a single segment exceeds the 4 secs delay
  // but a delay below the default requires at least 3 segments from the live edge
  m_kodiProps.emplace("inputstream.adaptive.manifest_config", "{\"live_delay\":4}");
  OpenTestFile("mpd/segtimeline_live_long_segs.mpd");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));
  StartStream(testStream);
  // Playback starts with segment 1007, the current segment is the one before
  auto& currentSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(currentSeg.has_value());
  EXPECT_EQ(currentSeg->m_number, 1006);
}

// Segment times of segtimeline_live_short_segs.mpd include the period start (PT1588628086S)
// and the availabilityStartTime (6 secs)
constexpr double LIVE_TEST_BASE_SECS = 1588628092.0;

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartSharedByStreams)
{
  // Video segments of 1.92 secs and audio segments of 2 secs, both from 2922007 secs
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");
  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  // The video starts first with segment 1021 (2922047.32 secs) and sets the position
  SetTestStream(NewStream(adpSets[0].get()));
  StartStream(testStream);
  ASSERT_TRUE(tree->GetLiveStartSecs().has_value());
  EXPECT_NEAR(*tree->GetLiveStartSecs(), LIVE_TEST_BASE_SECS + 2922047.32, 0.001);

  // The audio starts with the segment that contains the position, 1020 (2922047-2922049 secs)
  SetTestStream(NewStream(adpSets[1].get()));
  StartStream(testStream);
  auto& currentSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(currentSeg.has_value());
  EXPECT_EQ(currentSeg->m_number, 1019);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartSharedByStreamsAudioFirst)
{
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");
  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  // The audio starts first with segment 1020 (2922047 secs) and sets the position
  SetTestStream(NewStream(adpSets[1].get()));
  StartStream(testStream);
  ASSERT_TRUE(tree->GetLiveStartSecs().has_value());
  EXPECT_NEAR(*tree->GetLiveStartSecs(), LIVE_TEST_BASE_SECS + 2922047.0, 0.001);

  // The video own start is segment 1021, it starts with the segment
  // that contains the position, 1020 (2922045.4-2922047.32 secs)
  SetTestStream(NewStream(adpSets[0].get()));
  StartStream(testStream);
  auto& currentSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(currentSeg.has_value());
  EXPECT_EQ(currentSeg->m_number, 1019);
  EXPECT_NEAR(*tree->GetLiveStartSecs(), LIVE_TEST_BASE_SECS + 2922047.0, 0.001);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartAlignedRoundedPosition)
{
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");
  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  // The position is rounded down just below the start of the audio segment 1020
  // (2922047 secs), the audio must not start from the previous one
  tree->SetLiveStartSecs(LIVE_TEST_BASE_SECS + 2922046.9995);
  SetTestStream(NewStream(adpSets[1].get()));
  StartStream(testStream);
  auto& currentSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(currentSeg.has_value());
  EXPECT_EQ(currentSeg->m_number, 1019);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartAlignedToEarlierPosition)
{
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");
  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  // Another stream started earlier at 2922040 secs, before the audio own start
  // (segment 1020 at 2922047 secs), the audio starts with segment 1016 (2922039-2922041 secs)
  tree->SetLiveStartSecs(LIVE_TEST_BASE_SECS + 2922040.0);
  SetTestStream(NewStream(adpSets[1].get()));
  StartStream(testStream);
  auto& currentSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(currentSeg.has_value());
  EXPECT_EQ(currentSeg->m_number, 1015);
  EXPECT_NEAR(*tree->GetLiveStartSecs(), LIVE_TEST_BASE_SECS + 2922040.0, 0.001);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartNotAlignedOutOfRange)
{
  OpenTestFile("mpd/segtimeline_live_short_segs.mpd");
  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  // A position more than 30 secs before the audio own start is ignored
  tree->SetLiveStartSecs(LIVE_TEST_BASE_SECS + 2922010.0);
  SetTestStream(NewStream(adpSets[1].get()));
  StartStream(testStream);
  auto& currentSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(currentSeg.has_value());
  EXPECT_EQ(currentSeg->m_number, 1019);
  // The audio own start replaces it
  EXPECT_NEAR(*tree->GetLiveStartSecs(), LIVE_TEST_BASE_SECS + 2922047.0, 0.001);

  // A position closer to the live edge than the own start is ignored
  tree->SetLiveStartSecs(LIVE_TEST_BASE_SECS + 2922060.0);
  SetTestStream(NewStream(adpSets[0].get()));
  StartStream(testStream);
  auto& videoSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(videoSeg.has_value());
  EXPECT_EQ(videoSeg->m_number, 1020);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartNotSharedWithSegmentList)
{
  // The times of each SegmentList are from zero, the video list starts with
  // the segment 101 and the audio list with the segment 99
  OpenTestFile("mpd/segmentlist_live.mpd");
  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  SetTestStream(NewStream(adpSets[0].get()));
  StartStream(testStream);
  auto& videoSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(videoSeg.has_value());
  EXPECT_EQ(videoSeg->m_number, 104);
  EXPECT_FALSE(tree->GetLiveStartSecs().has_value());

  SetTestStream(NewStream(adpSets[1].get()));
  StartStream(testStream);
  auto& audioSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(audioSeg.has_value());
  EXPECT_EQ(audioSeg->m_number, 104);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartNotAlignedDifferentPtsOffset)
{
  // Same presentation time offset for the video and the first audio,
  // the times and the offset of the second audio are 10 secs ahead
  OpenTestFile("mpd/segtimeline_live_pts_offset.mpd");
  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  SetTestStream(NewStream(adpSets[0].get()));
  StartStream(testStream);
  const std::optional<double> sharedStart = tree->GetLiveStartSecs();
  ASSERT_TRUE(sharedStart.has_value());

  // With another offset the stream keeps its own start, segment 1020,
  // and does not replace the position of the other streams
  SetTestStream(NewStream(adpSets[2].get()));
  StartStream(testStream);
  auto& otherSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(otherSeg.has_value());
  EXPECT_EQ(otherSeg->m_number, 1019);
  EXPECT_EQ(tree->GetLiveStartSecs(), sharedStart);

  // With the same offset the stream is aligned to an earlier position, segment 1016
  tree->SetLiveStartSecs(LIVE_TEST_BASE_SECS + 2922040.0);
  SetTestStream(NewStream(adpSets[1].get()));
  StartStream(testStream);
  auto& currentSeg = testStream->getRepresentation()->current_segment_;
  ASSERT_TRUE(currentSeg.has_value());
  EXPECT_EQ(currentSeg->m_number, 1015);
}

TEST_F(DASHTreeAdaptiveStreamTest, LiveStartDelayLongerThanTimeline)
{
  // Video segments 1000-1009 of 6 secs (60 secs), the delay cannot be satisfied
  m_kodiProps.emplace("inputstream.adaptive.manifest_config", "{\"live_delay\":90}");
  OpenTestFile("mpd/segtimeline_live_long_segs.mpd");

  SetTestStream(NewStream(tree->m_periods[0]->GetAdaptationSets()[0].get()));
  StartStream(testStream);
  // Playback starts with the oldest segment, its start is shared with the other streams
  EXPECT_FALSE(testStream->getRepresentation()->current_segment_.has_value());
  ASSERT_TRUE(tree->GetLiveStartSecs().has_value());
  EXPECT_NEAR(*tree->GetLiveStartSecs(), LIVE_TEST_BASE_SECS + 2922007.0, 0.001);
}

TEST_F(DASHTreeTest, SegmentTemplateStartNumber)
{
  OpenTestFile("mpd/segmenttemplate_startnumber.mpd", "https://vod.service.net/SGP1/highlightpost/1234567890/1/web/dash/segtpl_sn.mpd");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetSegmentTemplate()->GetStartNumber(), 0);
  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetSegmentTemplate()->GetTimescale(), 25000);
  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetSegmentTemplate()->GetDuration(), 48000);

  // Verify segments
  auto& rep1Timeline = adpSets[0]->GetRepresentations()[0]->Timeline();
  EXPECT_EQ(rep1Timeline.GetSize(), 144);

  EXPECT_EQ(rep1Timeline.Get(0)->startPTS_, 0);
  EXPECT_EQ(rep1Timeline.Get(0)->m_number, 0);

  EXPECT_EQ(rep1Timeline.Get(1)->startPTS_, 48000);
  EXPECT_EQ(rep1Timeline.Get(1)->m_number, 1);

  EXPECT_EQ(rep1Timeline.Get(143)->startPTS_, 6864000);
  EXPECT_EQ(rep1Timeline.Get(143)->m_number, 143);
}

TEST_F(DASHTreeTest, TSBMiddlePeriods)
{
  // At playback start the TSB fall in the middle of the two periods
  // TSB segments must be generated for the second period
  // NOTE: UTCTiming ignored, mainly to check the number of segments generated
  tree->SetNowTime(1712130845000);

  OpenTestFile("mpd/tsb_middle_periods.mpd");

  auto& tlPeriod1 =
      tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(tlPeriod1.GetSize(), 28);
  EXPECT_EQ(tlPeriod1.GetFront()->m_number, 856065392);
  EXPECT_EQ(tlPeriod1.GetBack()->m_number, 856065419);

  auto& tlPeriod2 =
      tree->m_periods[1]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(tlPeriod2.GetSize(), 3);
  EXPECT_EQ(tlPeriod2.GetFront()->m_number, 856065420);
  EXPECT_EQ(tlPeriod2.GetBack()->m_number, 856065422);
}

TEST_F(DASHTreeTest, TSBMiddlePeriodsPastNowTime)
{
  // Simulate a playback that has already started with a past NOW time (MPD update is assumed)
  // no TSB segments must be generated on the periods.
  tree->SetNowTime(1712030845000);

  OpenTestFile("mpd/tsb_middle_periods.mpd");

  auto& tlPeriod1 =
      tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(tlPeriod1.GetSize(), 0);

  auto& tlPeriod2 =
      tree->m_periods[1]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(tlPeriod2.GetSize(), 0);
}

TEST_F(DASHTreeTest, TSBAvailabilityStartTime)
{
  // The TSB of 2h with MPD availabilityStartTime to be taken in to account
  // NOTE: no UTCTiming
  tree->SetNowTime(1712130845000);

  OpenTestFile("mpd/tsb_availstarttime.mpd");

  auto& tl =
      tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(tl.GetSize(), 1201);
  EXPECT_EQ(tl.GetFront()->m_number, 129069);
  EXPECT_EQ(tl.GetBack()->m_number, 130269);
}

TEST_F(DASHTreeTest, TSBUTCTimingDirect1)
{
  // In this case the manifest has a SegmentTemplate startNumber
  // that could be a result of (period start / SegmentTemplate->duration)
  // NOTE: TSB of 24h, limited by default to 4h, no "availabilityStartTime"
  tree->SetNowTime(1745569648008); // -10 seconds of difference between UTCTiming
  tree->EnableUTCTiming();

  OpenTestFile("mpd/tsb_UTCTiming_direct_1.mpd");

  auto& tlPeriod1 = tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(tlPeriod1.GetSize(), 2400);
  EXPECT_EQ(tlPeriod1.GetFront()->m_number, 290925873);
}

TEST_F(DASHTreeTest, TSBUTCTimingDirect2)
{
  // In this case the manifest has a SegmentTemplate startNumber
  // that is not a result of (period start / SegmentTemplate->duration)
  // NOTE: TSB of 24h, limited by default to 4h, no "availabilityStartTime"
  tree->SetNowTime(1745569676703); // -10 seconds of difference between UTCTiming
  tree->EnableUTCTiming();

  OpenTestFile("mpd/tsb_UTCTiming_direct_2.mpd");

  auto& tlPeriod1 = tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(tlPeriod1.GetSize(), 2400);
  EXPECT_EQ(tlPeriod1.GetFront()->m_number, 290925853);
}

TEST_F(DASHTreeTest, TSBUTCTimingDirect3)
{
  // In this case the manifest has a SegmentTemplate startNumber
  // that is not a result of (period start / SegmentTemplate->duration)
  // NOTE: TSB of 30m, with "availabilityStartTime"
  tree->SetNowTime(1617223977000); // +10 seconds of difference between UTCTiming
  tree->EnableUTCTiming();

  OpenTestFile("mpd/tsb_UTCTiming_direct_3.mpd");

  auto& segments = tree->m_periods[0]->GetAdaptationSets()[0]->GetRepresentations()[0]->Timeline();

  EXPECT_EQ(segments.GetSize(), 450);
  EXPECT_EQ(segments.Get(0)->m_number, 404305539);
}

TEST_F(DASHTreeTest, SkipTrickModeAdaptationSet)
{
  OpenTestFile("mpd/trickmode.mpd");

  auto& adpSets = tree->m_periods[0]->GetAdaptationSets();

  EXPECT_EQ(adpSets.size(), 2);
  EXPECT_EQ(adpSets[0]->GetId(), "2");
  EXPECT_EQ(adpSets[0]->GetRepresentations()[0]->GetId(), "2");
  EXPECT_EQ(adpSets[1]->GetId(), "3");
}
