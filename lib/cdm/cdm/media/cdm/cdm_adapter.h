/*
 *  Copyright (C) 2015 The Chromium Authors. All rights reserved.
 *  This file is part of Kodi - https://kodi.tv
 *
 *  SPDX-License-Identifier: BSD-3-Clause
 *  See LICENSES/README.md for more information.
 */

#ifndef MEDIA_CDM_CDM_ADAPTER_H_
#define MEDIA_CDM_CDM_ADAPTER_H_

#include "../../base/compiler_specific.h"
#include "../../base/macros.h"
#include "../../base/native_library.h"
#include "../base/cdm_config.h"
#include "api/content_decryption_module.h"

#include <atomic>
#include <future>
#include <inttypes.h>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace media {

uint64_t gtc();

class CdmAdapterClient
{
public:
  enum CDMADPMSG
  {
    kError,
    kSessionMessage,
    kSessionExpired,
    kSessionKeysChange,
    kSessionClosed,
    kLegacySessionError
  };

  // \brief Common Key status enum values (depending on the CDM version there are different enums)
  enum class CDMKeyStatus
  {
    kUsable,
    kInternalError,
    kExpired,
    kOutputRestricted,
    kOutputDownscaled,
    kStatusPending,
    kReleased,
    kUsableInFuture,
  };

  struct KeyInfo
  {
    std::vector<uint8_t> kid;
    CDMKeyStatus status;
  };

  virtual void OnCDMMessage(const char* session, uint32_t session_size, CDMADPMSG msg, const uint8_t *data, size_t data_size, uint32_t status) = 0;
  virtual void OnKeyStatusChange(const std::string& sessionId,
                                 const std::vector<CdmAdapterClient::KeyInfo>& keysInfo) = 0;
  virtual cdm::Buffer *AllocateBuffer(size_t sz) = 0;
};

class CdmVideoFrame : public cdm::VideoFrame, public cdm::VideoFrame_2 {
public:
  CdmVideoFrame() = default;

  void SetFormat(cdm::VideoFormat format) override { m_format = format; }
  cdm::VideoFormat Format() const override { return m_format; }
  void SetSize(cdm::Size size) override { m_size = size; }
  cdm::Size Size() const override { return m_size; }
  void SetFrameBuffer(cdm::Buffer* frame_buffer) override { m_buffer = frame_buffer; }
  cdm::Buffer* FrameBuffer() override { return m_buffer; }
  void SetPlaneOffset(cdm::VideoPlane plane, uint32_t offset) override { m_planeOffsets[plane] = offset; }
  void SetColorSpace(cdm::ColorSpace color_space) override { m_colorSpace = color_space; }

  virtual uint32_t PlaneOffset(cdm::VideoPlane plane) override { return m_planeOffsets[plane]; }
  virtual void SetStride(cdm::VideoPlane plane, uint32_t stride) override { m_stride[plane] = stride; }
  virtual uint32_t Stride(cdm::VideoPlane plane) override { return m_stride[plane]; }
  virtual void SetTimestamp(int64_t timestamp) override { m_pts = timestamp; }

  virtual int64_t Timestamp() const override { return m_pts; }
private:
  cdm::VideoFormat m_format;
  cdm::Buffer *m_buffer = nullptr;
  cdm::Size m_size;
  cdm::ColorSpace m_colorSpace;

  uint32_t m_planeOffsets[cdm::kMaxPlanes];
  uint32_t m_stride[cdm::kMaxPlanes];

  uint64_t m_pts;
};

class CdmAdapter : public std::enable_shared_from_this<CdmAdapter>,
                   public cdm::Host_10,
                   public cdm::Host_11,
                   public cdm::Host_12
{
 public:
   void timerfunc(CdmAdapter* adp, int64_t delay, void* context);
   CdmAdapter(const std::string& key_system,
    const std::string& cdm_path,
    const std::string& base_path,
    const CdmConfig& cdm_config,
    CdmAdapterClient *client);

	void RemoveClient();

	void SetServerCertificate(uint32_t promise_id,
		const uint8_t* server_certificate_data,
		uint32_t server_certificate_data_size);

	void CreateSessionAndGenerateRequest(uint32_t promise_id,
		cdm::SessionType session_type,
		cdm::InitDataType init_data_type,
		const uint8_t* init_data,
		uint32_t init_data_size);

	void LoadSession(uint32_t promise_id,
		cdm::SessionType session_type,
		const char* session_id,
		uint32_t session_id_size);

	void UpdateSession(uint32_t promise_id,
		const char* session_id,
		uint32_t session_id_size,
		const uint8_t* response,
		uint32_t response_size);

	void CloseSession(uint32_t promise_id,
		const char* session_id,
		uint32_t session_id_size);

  void RemoveSession(uint32_t promise_id,
		const char* session_id,
		uint32_t session_id_size);

	void TimerExpired(void* context);

	cdm::Status Decrypt(const cdm::InputBuffer_2& encrypted_buffer,
                      cdm::DecryptedBlock* decrypted_buffer,
                      cdm::StreamType streamType = cdm::StreamType::kStreamTypeVideo);

  cdm::Status InitializeAudioDecoder(
		const cdm::AudioDecoderConfig_2& audio_decoder_config);

	cdm::Status InitializeVideoDecoder(
		const cdm::VideoDecoderConfig_3& video_decoder_config);

	void DeinitializeDecoder(cdm::StreamType decoder_type);

	void ResetDecoder(cdm::StreamType decoder_type);

	cdm::Status DecryptAndDecodeFrame(const cdm::InputBuffer_2& encrypted_buffer,
		CdmVideoFrame* video_frame);

	cdm::Status DecryptAndDecodeSamples(const cdm::InputBuffer_2& encrypted_buffer,
		cdm::AudioFrames* audio_frames);

	void OnPlatformChallengeResponse(
		const cdm::PlatformChallengeResponse& response);

	void OnQueryOutputProtectionStatus(cdm::QueryResult result,
		uint32_t link_mask,
		uint32_t output_protection_mask);

  // cdm::Host implementation.

	cdm::Buffer* Allocate(uint32_t capacity) override;

	void SetTimer(int64_t delay_ms, void* context) override;

	cdm::Time GetCurrentWallTime() override;

  void OnResolveKeyStatusPromise(uint32_t promise_id,
    cdm::KeyStatus key_status) override;

  // Used by CDM12 and beyond
  void OnResolveKeyStatusPromise(uint32_t promise_id, cdm::KeyStatus_2 key_status) override;

	void OnResolveNewSessionPromise(uint32_t promise_id,
    const char* session_id,
    uint32_t session_id_size) override;

	void OnResolvePromise(uint32_t promise_id) override;

  void OnRejectPromise(uint32_t promise_id,
    cdm::Exception exception,
    uint32_t system_code,
    const char* error_message,
    uint32_t error_message_size) override;

  void OnSessionMessage(const char* session_id,
    uint32_t session_id_size,
    cdm::MessageType message_type,
    const char* message,
    uint32_t message_size) override;

	void OnSessionKeysChange(const char* session_id,
    uint32_t session_id_size,
    bool has_additional_usable_key,
    const cdm::KeyInformation* keys_info,
    uint32_t keys_info_count) override;

  // Used by CDM12 and beyond
	void OnSessionKeysChange(const char* session_id,
    uint32_t session_id_size,
    bool has_additional_usable_key,
    const cdm::KeyInformation_2* keys_info,
    uint32_t keys_info_count) override;

	void OnExpirationChange(const char* session_id,
    uint32_t session_id_size,
    cdm::Time new_expiry_time) override;

	void OnSessionClosed(const char* session_id,
    uint32_t session_id_size) override;

	void SendPlatformChallenge(const char* service_id,
    uint32_t service_id_size,
    const char* challenge,
    uint32_t challenge_size) override;

	void EnableOutputProtection(uint32_t desired_protection_mask) override;

	void QueryOutputProtectionStatus() override;

	void OnDeferredInitializationDone(cdm::StreamType stream_type,
    cdm::Status decoder_status) override;

	cdm::FileIO* CreateFileIO(cdm::FileIOClient* client) override;

	void RequestStorageId(uint32_t version) override;

  void ReportMetrics(cdm::MetricName metric_name, uint64_t value) override;

  void OnInitialized(bool success) override;

  std::future<std::string> PrepareSessionFuture(uint32_t promiseId);

  //Misc
  ~CdmAdapter();
  bool LoadCDM();
  bool Initialize();
  std::string GetVersion() const;

protected:
  std::mutex m_sessionMx;
  std::unordered_map<uint32_t, std::promise<std::string>> m_sessionPromises;

private:
  void UnloadCDM();
  using InitializeCdmModuleFunc = void(*)();
  using DeinitializeCdmModuleFunc = void(*)();
  using GetCdmVersionFunc = char* (*)();
  using CreateCdmFunc = void* (*)(int cdm_interface_version,
    const char* key_system,
    uint32_t key_system_size,
    GetCdmHostFunc get_cdm_host_func,
    void* user_data);

  InitializeCdmModuleFunc init_cdm_func{nullptr};
  CreateCdmFunc create_cdm_func{nullptr};
  GetCdmVersionFunc get_cdm_verion_func{nullptr};
  DeinitializeCdmModuleFunc deinit_cdm_func{nullptr};

  void SendClientMessage(const char* session, uint32_t session_size, CdmAdapterClient::CDMADPMSG msg, const uint8_t *data, size_t data_size, uint32_t status);
  void SendOnKeyStatusChange(const std::string& sessionId,
                             const std::vector<CdmAdapterClient::KeyInfo>& keysInfo);

  // Keep a reference to the CDM.
  base::NativeLibrary library_{nullptr};

  std::string cdm_path_;
  std::string cdm_base_path_;
  CdmAdapterClient* client_{nullptr};
  std::mutex client_mutex_;
  // Serializes the calls into the CDM that handle sessions and timers. The calls come from
  // the demux/decode threads, the session handling and the timer threads.
  // Recursive because the CDM calls the host synchronously, and a host callback
  // could call into the CDM again on the same thread
  std::recursive_mutex session_mutex_;
  // Decoding has its own lock, so that it goes on while the CDM computes a license request or
  // processes a license, that may take hundreds of milliseconds. The calls that change the decoder
  // or drop keys take both, always session_mutex_ first
  std::recursive_mutex decode_mutex_;

  void WaitSessionCall();
  cdm::Status DecryptLocked(const cdm::InputBuffer_2& encrypted_buffer,
                            cdm::DecryptedBlock* decrypted_buffer,
                            cdm::StreamType streamType);
  cdm::Status DecryptAndDecodeFrameLocked(const cdm::InputBuffer_2& encrypted_buffer,
                                          CdmVideoFrame* video_frame);
  cdm::Status DecryptAndDecodeSamplesLocked(const cdm::InputBuffer_2& encrypted_buffer,
                                            cdm::AudioFrames* audio_frames);
  std::mutex m_timerMutex;
  std::atomic<bool> m_isStoppingTimers{false};
  std::condition_variable m_timerCond;
  std::vector<std::future<void>> m_asyncTimerTasks;

  std::string key_system_;
  CdmConfig cdm_config_;

  cdm::Buffer* active_buffer_{nullptr};

  std::promise<void> m_initPromise;
  std::future<void> m_initFuture;
  std::atomic<bool> m_provisioningCompleteOrStarted;

  cdm::ContentDecryptionModule_10* cdm10_{nullptr};
  cdm::ContentDecryptionModule_11* cdm11_{nullptr};
  cdm::ContentDecryptionModule_12* cdm12_{nullptr};

  DISALLOW_COPY_AND_ASSIGN(CdmAdapter);
};

class CdmFileIoImpl : NON_EXPORTED_BASE(public cdm::FileIO)
{
public:
  CdmFileIoImpl(std::string base_path, cdm::FileIOClient* client);

  virtual void Open(const char* file_name, uint32_t file_name_size) override;
  virtual void Read() override;
  virtual void Write(const uint8_t* data, uint32_t data_size) override;
  virtual void Close() override;

private:
  std::string base_path_;
  std::string m_filepath;
  cdm::FileIOClient* client_;
  FILE *file_descriptor_;
  uint8_t *data_buffer_;
  bool opened_;
};


}  // namespace media

#endif  // MEDIA_CDM_CDM_ADAPTER_H_
