/*
 *  Copyright (C) 2016 peak3d (http://www.peak3d.de)
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: GPL-2.0-or-later
 *  See LICENSES/README.md for more information.
 */

#pragma once

#include "AdaptationSet.h"
#include "Period.h"
#include "Representation.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#ifdef INPUTSTREAM_TEST_BUILD
#include "test/KodiStubs.h"
#else
#include <kodi/AddonBase.h>
#endif

// Forward namespace/class
namespace CHOOSER
{
class IRepresentationChooser;
}

namespace adaptive
{

// \brief Adaptive tree types
enum class TreeType
{
  UNKNOWN,
  DASH,
  HLS,
  SMOOTH_STREAMING
};

class ATTR_DLL_LOCAL AdaptiveTree
{
public:
  struct Settings
  {
    uint32_t m_bufferAssuredDuration{60};
    uint32_t m_bufferMaxDuration{120};
  };

  std::vector<std::unique_ptr<PLAYLIST::CPeriod>> m_periods;
  PLAYLIST::CPeriod* m_currentPeriod{nullptr};
  PLAYLIST::CPeriod* m_nextPeriod{nullptr};
  PLAYLIST::CAdaptationSet* m_currentAdpSet{nullptr};
  PLAYLIST::CRepresentation* m_currentRepr{nullptr};

  std::string manifest_url_;
  std::string base_url_;

  uint64_t m_totalTime{0}; // Total playing time in ms (can include all periods/chapters or timeshift)
  uint64_t stream_start_{0}; // in ms
  uint64_t available_time_{0}; // in ms
  uint64_t m_liveDelay{0}; // Apply a delay in seconds from the live edge

  // Default live delay in secs, used when neither the manifest nor the add-on provide one
  static constexpr uint64_t LIVE_DELAY_DEFAULT_SECS{16};
  // Lowest live delay in secs accepted from the add-on
  static constexpr uint64_t LIVE_DELAY_MIN_SECS{4};
  // With a live delay below the default, the minimum number of segments
  // to keep from the live edge (as RFC 8216 section 6.3.3 for HLS)
  static constexpr size_t LIVE_DELAY_MIN_SEGMENTS{3};
  // Max distance in secs before its own start position that a stream
  // moves its live start to, to start at the same position of the other streams
  static constexpr double LIVE_START_ALIGN_MAX_SECS{30.0};
  // Tolerance in seconds for the rounding of the segment times of different streams
  static constexpr double LIVE_START_ALIGN_TOLERANCE_SECS{0.001};
  // Max difference in secs between the presentation time offsets of two streams
  // to consider them the same (e.g. offsets rounded to the audio frames)
  static constexpr double LIVE_PTS_OFFSET_TOLERANCE_SECS{0.1};

  AdaptiveTree() = default;
  AdaptiveTree(const AdaptiveTree& left);
  virtual ~AdaptiveTree() = default;

  virtual TreeType GetTreeType() const { return TreeType::UNKNOWN; }

  /*!
   * \brief Configure the adaptive tree.
   * \param reprChooser The representation chooser
   * \param manifestUpdParams Parameters to be add to manifest request url, depends on manifest implementation
   */
  virtual void Configure(CHOOSER::IRepresentationChooser* reprChooser,
                         const std::string& manifestUpdParams);

  /*
   * \brief Get the current timestamp in ms, overridable method for test project
   */
  virtual uint64_t GetTimestamp();

  /*!
   * \brief Performs operations to stop running process and release resources.
   */
  virtual void Uninitialize();

  /*!
   * \brief Open manifest data for parsing.
   * \param url Effective url where the manifest is downloaded
   * \param headers Headers provided in the HTTP response
   * \param data The manifest data
   */
  virtual bool Open(const std::string& url,
                    const std::map<std::string, std::string>& headers,
                    const std::string& data) = 0;

  /*!
   * \brief Performs tasks after opening the manifest
   * \param kodiProps The Kodi properties
   */
  virtual void PostOpen();

  /*!
   * \brief Prepare the representation data by downloading and parsing manifest
   * \return True if has success, otherwise false
   */
  virtual bool PrepareRepresentation(PLAYLIST::CPeriod* period,
                                     PLAYLIST::CAdaptationSet* adp,
                                     PLAYLIST::CRepresentation* rep)
  {
    return false;
  }

  virtual std::chrono::time_point<std::chrono::system_clock> GetRepLastUpdated(
      const PLAYLIST::CRepresentation* rep)
  {
    return std::chrono::system_clock::now();
  }

  virtual void OnDataArrived(uint64_t segNum,
                             std::optional<CAesKeyInfo>& aesKey,
                             uint8_t iv[16],
                             const uint8_t* srcData,
                             size_t srcDataSize,
                             std::vector<uint8_t>& segBuffer,
                             size_t segBufferSize,
                             bool isLastChunk);

  /*!
   * \brief Callback that request new segments each time the demuxer reads, for the specified representation.
   *        Intended for live streaming that does not have a defined update time interval.
   * \param period Current period
   * \param adpSet Current adaptation set
   * \param repr The representation where update the timeline
   */
  virtual void OnRequestSegments(PLAYLIST::CPeriod* period,
                                 PLAYLIST::CAdaptationSet* adp,
                                 PLAYLIST::CRepresentation* rep)
  {
  }

  /*!
   * \brief Callback done when the stream (representation) quality has been changed.
   * \param period Current period
   * \param adpSet Current adaptation set
   * \param previousRep The previous representation
   * \param currentRep The new current representation
   */
  virtual void OnStreamChange(PLAYLIST::CPeriod* period,
                              PLAYLIST::CAdaptationSet* adp,
                              PLAYLIST::CRepresentation* previousRep,
                              PLAYLIST::CRepresentation* currentRep)
  {
  }

  /*!
   * \brief Callback to align a segment from an representation to another,
   *        this usually occurs on quality change.
   * \param period Current period
   * \param adpSet Current adaptation set
   * \param oldRep The old representation
   * \param nextRep The other representation
   * \param seg[IN][OUT] The segment to be aligned,
   *        it will be updated with a reference of the same segment but contained in the nextRep,
   *        if fails nullptr will be set.
   */
  virtual void OnAlignSegment(PLAYLIST::CPeriod* period,
                              PLAYLIST::CAdaptationSet* adp,
                              PLAYLIST::CRepresentation* oldRep,
                              PLAYLIST::CRepresentation* nextRep,
                              const PLAYLIST::CSegment*& seg)
  {
    if (!seg)
      return;
    // Find same segment on the new rep
    seg = nextRep->Timeline().Find(*seg);
  }

  /*!
   * \brief Callback done when the period has been changed.
   */
  virtual void OnPeriodChange() {}

  /*!
   * \brief Some types of live manifests do not include segments, so the client must create them,
   *        this method could be used in conjunction with manifest updates.
   * \param period Current period
   * \param adpSet Current adaptation set
   * \param repr Current representation
   */
  virtual void InsertLiveSegment(PLAYLIST::CPeriod* period,
                                 PLAYLIST::CAdaptationSet* adpSet,
                                 PLAYLIST::CRepresentation* repr)
  {
  }

  /*!
   * \brief Some types of live manifests might include only the initial segments,
   *        so the client by parsing the packet data (usually MP4) can get the
   *        info to create future segments.
   * \param adpSet Current adaptation set
   * \param repr Current representation
   * \param fTimestamp Fragment start timestamp
   * \param fDuration Fragment duration
   * \param fTimescale Fragment timescale
   */
  virtual bool InsertLiveFragment(PLAYLIST::CAdaptationSet* adpSet,
                                  PLAYLIST::CRepresentation* repr,
                                  uint64_t fTimestamp,
                                  uint64_t fDuration,
                                  uint32_t fTimescale)
  {
    return false;
  }

  /*!
   * \brief Checks if a period change is in progress (m_nextPeriod is set).
   * \return True the period will be changed, otherwise false.
   */
  bool IsChangingPeriod() const { return m_nextPeriod; }

  /*!
   * \brief Check if the period change has been made.
   * \return True the period is changed, otherwise false.
   */
  bool IsChangingPeriodDone() const { return m_nextPeriod == m_currentPeriod; }

  /*!
   * \brief Check for live streaming content (timeshift buffer)
   * \return True for live streaming content, otherwise false for VOD content
   */
  bool IsLive() const { return m_isLive; }

  /*!
   * \brief Check if the segment times of the live streams are on a common time base,
   *        so a position of a stream can be found in the timeline of another stream.
   * \return True if the streams share the time base, otherwise false
   */
  virtual bool HasAbsoluteLiveTimeline() const { return true; }

  /*!
   * \brief Check if the timeshift window of live content slides,
   *        so its oldest segments are removed from the server over time.
   * \return True if the timeshift window slides, otherwise false
   */
  virtual bool HasSlidingTimeshiftWindow() const { return m_isLive; }

  /*!
   * \brief Get the margin to keep on seek from the start of a sliding timeshift window.
   * \param windowSecs The duration of the window in secs
   * \param liveDelaySecs The live delay in secs
   * \param lastReadSecs The position of the last sample read in secs from the window start,
   *        if known. The player buffers the samples, so it is ahead of the displayed one.
   * \return The margin in secs
   */
  static double GetTimeshiftStartMarginSecs(double windowSecs,
                                            double liveDelaySecs,
                                            std::optional<double> lastReadSecs);

  /*!
   * \brief Get the live start position chosen by the first stream started,
   *        used to start the other streams (e.g. audio and video) at the same position.
   * \return The start position in secs, if set
   */
  std::optional<double> GetLiveStartSecs() const;

  /*!
   * \brief Set the live start position chosen by a stream.
   * \param secs The start position in secs
   */
  void SetLiveStartSecs(double secs);

  /*!
   * \brief Check if a stream has the same presentation time offset of the first stream started,
   *        whose offset is saved. The segment times do not take the offset into account,
   *        so with different offsets they cannot be compared between the streams.
   * \param offsetSecs The presentation time offset of the stream in secs
   * \return True if the offset is the same or this is the first stream, otherwise false
   */
  bool MatchLivePtsOffset(double offsetSecs);

  /*!
   * \brief Determines if a live manifest needs updates when new segments are requested
   */
  bool HasManifestUpdatesSegs() const { return m_isLive && m_updateInterval == 0; }

  /*!
   * \brief Determines if a live manifest needs updates that are handled automatically
   *        by using time intervals
   */
  bool HasManifestUpdates() const
  {
    return m_isLive && m_updateInterval != PLAYLIST::NO_VALUE && m_updateInterval > 0;
  }

  const std::chrono::time_point<std::chrono::system_clock> GetLastUpdated() const { return lastUpdated_; };

  CHOOSER::IRepresentationChooser* GetRepChooser() { return m_reprChooser; }

  int SecondsSinceRepUpdate(PLAYLIST::CRepresentation* rep)
  {
    return static_cast<int>(
      std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now() - GetRepLastUpdated(rep))
      .count());
  }

  virtual AdaptiveTree* Clone() const = 0;

  Settings m_settings;

  class TreeUpdateThread
  {
  public:
    TreeUpdateThread() = default;
    ~TreeUpdateThread();

    void Initialize(AdaptiveTree* tree);

    // \brief Reset start time (make exit the condition variable m_cvUpdInterval and re-start the timeout)
    void ResetStartTime() { m_cvUpdInterval.notify_all(); }

    // \brief At next update reset the interval value to NO_VALUE, before make OnUpdateSegments callback
    void ResetInterval() { m_resetInterval = true; }

    // \brief As "std::mutex" lock, but put in pause the manifest updates (support std::lock_guard).
    //        If an update is in progress, block the code until the update is finished.
    void lock() { Pause(); }

    // \brief As "std::mutex" unlock, but resume the manifest updates (support std::lock_guard).
    void unlock() { Resume(); }

    // \brief As "std::mutex" try_lock: pause the manifest updates unless one is in progress,
    //        in which case return false without waiting (support std::unique_lock try_to_lock).
    bool try_lock();

    // \brief Stop performing new updates.
    void Stop();

  private:
    void Worker();
    void Pause();
    void Resume();

    std::thread m_thread;
    AdaptiveTree* m_tree{nullptr};

    // Reentrant mode to pause updates, which will be resumed as soon as the queue is removed,
    // each time Pause() is called will add a wait queue
    // each time Resume() is called remove a wait queue
    // when there are no more wait queue, the updates will be resumed.
    std::atomic<uint32_t> m_waitQueue{0};

    std::mutex m_updMutex;
    std::condition_variable m_cvUpdInterval;
    std::mutex m_waitMutex;
    std::condition_variable m_cvWait;
    bool m_threadStop{false};
    bool m_resetInterval{false};
  };

  /*!
   * \brief Get the tree manifest update thread to be used like an "std::mutex"
   *        to put in pause/resume tree manifest updates betweeen other operations.
   *        NOTE: this is a custom mutex that act as reentrant way,
   *        then can be used at same time by different threads, the code that call the mutex lock
   *        will be blocked only when the manifest updates are already in progress.
   */
  TreeUpdateThread& GetTreeUpdMutex() { return m_updThread; };

  /*!
   * \brief Immutable description of a period, used to serve the chapter
   *        callbacks that Kodi core makes on the player thread.
   */
  struct ChapterInfo
  {
    std::string id;
    uint64_t tlDuration{0};
    uint64_t timescale{0};
  };

  /*!
   * \brief Snapshot of the period layout at a given point in time.
   *        m_periods must never be accessed directly to serve Kodi core
   *        callbacks: the manifest update thread can add and remove periods
   *        at any time, which invalidates both indices and element pointers.
   */
  struct ChaptersSnapshot
  {
    std::vector<ChapterInfo> chapters;
    int currentIndex{-1}; //!< 0 based index of the period being played, -1 if unknown
  };

  /*!
   * \brief Get the current chapter snapshot. Safe to call from any thread.
   * \return A snapshot, never nullptr.
   */
  std::shared_ptr<const ChaptersSnapshot> GetChaptersSnapshot() const;

  /*!
   * \brief Rebuild the chapter snapshot from m_periods.
   *        Must be called with manifest updates blocked, i.e. either from the
   *        update thread itself or while holding GetTreeUpdMutex().
   *        Every code path that adds or removes periods must call this, otherwise
   *        the Kodi core chapter callbacks will keep serving stale data.
   */
  void RefreshChaptersSnapshot();

  /*!
   * \brief Specifies if TTML subtitle time is relative to sample time.
   * \return True if relative to sample time, otherwise false.
   */
  bool IsTTMLTimeRelative() const { return m_isTTMLTimeRelative; }

  /*!
   * \brief Specifies if the manifest parser require to prepare the stream representation.
   *        Usually this is needed for protocols that use separate manifests
   *        for each stream such as HLS.
   * \return True if prepare the stream is required, otherwise false.
   */
  bool IsReqPrepareStream() const { return m_isReqPrepareStream; }

  /*!
   * \brief Check if specified segment is the last of current period.
   * \param segPeriod The period relative to the segment
   * \param segRep The representation relative to the segment
   * \param segment The segment.
   * \return True if it is the last segment, otherwise false.
   */
  bool IsLastSegment(const PLAYLIST::CPeriod* segPeriod,
                     const PLAYLIST::CRepresentation* segRep,
                     std::optional<PLAYLIST::CSegment> segment) const;

protected:
  /*!
   * \brief Save manifest data to a file for debugging purpose.
   * \param fileNameSuffix Suffix to add to the filename generated.
   * \param data The manifest data to save.
   * \param info Additionals info to be add before the data.
   */
  virtual void SaveManifest(const std::string& fileNameSuffix,
                            const std::string& data,
                            std::string_view info);

  /*!
   * \brief Override streams media flags.
   * \param periods The periods to override the media flags.
   */
  void OverrideStreamsMediaFlags(std::vector<std::unique_ptr<PLAYLIST::CPeriod>>& periods);

  void SortTree();

  // Live segment update section
  bool m_isLive{false};
  virtual void StartUpdateThread();

  /*!
   * \brief Callback that request new segments, used with TreeUpdateThread worker.
   *        Intended for live streaming that does have a defined update time interval.
   */
  virtual void OnUpdateSegments() { lastUpdated_ = std::chrono::system_clock::now(); }

  // Manifest update interval in ms,
  // Non-zero value: refresh interval starting from the moment mpd download was initiated
  // Value 0: refresh each time we need to make new segments
  std::atomic<uint64_t> m_updateInterval{PLAYLIST::NO_VALUE};

  // Last update interval that came from a manifest, as opposed to one a parser
  // applied as a temporary backoff. Since m_updateInterval is set to NO_VALUE
  // before each update, a parser that backs off has no other usable base value.
  std::atomic<uint64_t> m_lastValidUpdateInterval{0};
  TreeUpdateThread m_updThread;
  std::atomic<std::chrono::time_point<std::chrono::system_clock>> lastUpdated_{std::chrono::system_clock::now()};

  // Optionals URL parameters to add to the manifest update requests
  std::string m_manifestUpdParams;
  std::string m_manifestParams;
  std::map<std::string, std::string> m_manifestHeaders;
  CHOOSER::IRepresentationChooser* m_reprChooser{nullptr};

  // Provide the path where the manifests will be saved, if debug enabled
  std::string m_pathSaveManifest;

  bool m_isTTMLTimeRelative{false};
  bool m_isReqPrepareStream{false};

private:
  std::shared_ptr<const ChaptersSnapshot> m_chaptersSnapshot{
      std::make_shared<const ChaptersSnapshot>()};
  // Guards the m_chaptersSnapshot pointer only, never held while doing any work
  mutable std::mutex m_chaptersSnapshotMutex;

  // Live start position shared between the streams, streams can start from different threads
  std::optional<double> m_liveStartSecs;
  std::optional<double> m_livePtsOffsetSecs;
  mutable std::mutex m_liveStartMutex;
};

} // namespace adaptive
