// Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
// SPDX-License-Identifier: BSD-3-Clause-Clear

#include "qrb_audio_common_lib/pulse_stream.hpp"

#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <chrono>
#include <map>
#include <stdexcept>
#include <thread>

using namespace std;

#define PLAYBACK_BUFFER_DURATION_MS 300
#define CAPTURE_FRAGMENT_DURATION_MS 80
#define RECORD_GAIN 8
#define PULSE_WAIT_TIMEOUT_MS 5000

namespace qrb
{
namespace audio_common_lib
{

unsigned int log_lvl = (LOG_DEBUG | LOG_INFO | LOG_ERROR);

pa_threaded_mainloop * PulseCommonStream::pulse_mainloop_ = nullptr;
pa_mainloop_api * PulseCommonStream::pulse_mainloop_api_ = nullptr;
pa_context * PulseCommonStream::pulse_context_ = nullptr;
pa_time_event * PulseCommonStream::pulse_context_time_event_ = nullptr;
pa_context_state_t PulseCommonStream::pulse_context_state_ = PA_CONTEXT_UNCONNECTED;
std::set<PulseCommonStream *> PulseCommonStream::timestamp_streams_;
std::mutex PulseCommonStream::pulse_env_mutex_;

static const std::multimap<pa_sample_format_t, int> playback_format_map{
    {PA_SAMPLE_S16NE, SF_FORMAT_PCM_S8},
    {PA_SAMPLE_S16NE, SF_FORMAT_PCM_U8},
    {PA_SAMPLE_S16NE, SF_FORMAT_PCM_16},
    {PA_SAMPLE_S24NE, SF_FORMAT_PCM_24},
    {PA_SAMPLE_S32NE, SF_FORMAT_PCM_32},
    {PA_SAMPLE_ULAW, SF_FORMAT_ULAW},
    {PA_SAMPLE_ALAW, SF_FORMAT_ALAW},
    {PA_SAMPLE_FLOAT32NE, SF_FORMAT_FLOAT},
    {PA_SAMPLE_FLOAT32NE, SF_FORMAT_DOUBLE},
};

static const std::multimap<pa_sample_format_t, int> capture_format_map{
    {PA_SAMPLE_U8, SF_FORMAT_PCM_U8},
    {PA_SAMPLE_S16NE, SF_FORMAT_PCM_16},
    {PA_SAMPLE_S24NE, SF_FORMAT_PCM_24},
    {PA_SAMPLE_S32NE, SF_FORMAT_PCM_32},
    {PA_SAMPLE_ULAW, SF_FORMAT_ULAW},
    {PA_SAMPLE_ALAW, SF_FORMAT_ALAW},
    {PA_SAMPLE_FLOAT32NE, SF_FORMAT_FLOAT},
};

// userdata of the sink and source info callbacks
struct DeviceInfoResult
{
  bool done = false;
  bool found = false;
};

void PulseCommonStream::pulse_stream_update_timing_callback(pa_stream * stream,
    int success,
    void * userdata)
{
  pa_usec_t latency = 0;
  pa_usec_t usec = 0;
  int negative = 0;

  PulseCommonStream * current_stream = static_cast<PulseCommonStream *>(userdata);
  uint32_t stream_handle = IAudioStream::get_handle(current_stream);

  if (!success || pa_stream_get_time(stream, &usec) < 0 ||
      pa_stream_get_latency(stream, &latency, &negative) < 0) {
    LOGE("failed to get latency: %s", pa_strerror(pa_context_errno(pulse_context_)));
    return;
  }

  StreamEventData stream_event_data = {
      .usec = usec - current_stream->start_usec,
  };

  current_stream->event_cb(StreamEvent::StreamTimestamp, stream_event_data, (void *)stream_handle);
}

void PulseCommonStream::pulse_context_time_event_callback(pa_mainloop_api * m,
    pa_time_event * e,
    const struct timeval * t,
    void * userdata)
{
  for (PulseCommonStream * stream : timestamp_streams_) {
    if (stream && stream->get_stream_state() == PA_STREAM_READY) {
      pa_operation * o;
      if (!(o = pa_stream_update_timing_info(
                stream->get_stream_handle(), pulse_stream_update_timing_callback, stream))) {
        LOGE("pa_stream_update_timing_info() failed: %s",
            pa_strerror(pa_context_errno(pulse_context_)));
      } else {
        pa_operation_unref(o);
      }
    }
  }

  pa_context_rttime_restart(pulse_context_, e, pa_rtclock_now() + TIME_EVENT_USEC);
}

int PulseCommonStream::register_stream_timestamp_event(PulseCommonStream * stream_handle)
{
  timestamp_streams_.insert(stream_handle);

  if (pulse_context_time_event_ == nullptr) {
    pulse_context_time_event_ = pa_context_rttime_new(pulse_context_,
        pa_rtclock_now() + TIME_EVENT_USEC, pulse_context_time_event_callback, nullptr);
    if (!pulse_context_time_event_) {
      LOGE("pa_context_rttime_new failed");
      return -1;
    } else {
      LOGD("init context time event succeed");
    }
  }

  return 0;
}

void PulseCommonStream::deregister_stream_timestamp_event(PulseCommonStream * stream_handle)
{
  timestamp_streams_.erase(stream_handle);

  if ((timestamp_streams_.size() == 0) && pulse_context_time_event_) {
    pulse_mainloop_api_->time_free(pulse_context_time_event_);
    pulse_context_time_event_ = nullptr;
  }
}

void PulseCommonStream::pulse_context_state_callback(pa_context * context, void * userdata)
{
  assert(context);

  pulse_context_state_ = pa_context_get_state(context);
  LOGD("pulse_context_state_ = %d", pulse_context_state_);
  switch (pulse_context_state_) {
    case PA_CONTEXT_CONNECTING:
    case PA_CONTEXT_AUTHORIZING:
    case PA_CONTEXT_SETTING_NAME:
      break;
    case PA_CONTEXT_READY:
      break;
    case PA_CONTEXT_TERMINATED:
      break;
    case PA_CONTEXT_FAILED:
      LOGI("pulse context state PA_CONTEXT_FAILED");
      break;
    default:
      LOGE("pulse context state update error: %s", pa_strerror(pa_context_errno(context)));
  }

  if (pulse_mainloop_)
    pa_threaded_mainloop_signal(pulse_mainloop_, 0);
}

void PulseCommonStream::pulse_stream_state_callback(pa_stream * stream, void * userdata)
{
  assert(stream);

  PulseCommonStream * current_stream = static_cast<PulseCommonStream *>(userdata);
  uint32_t stream_handle = IAudioStream::get_handle(current_stream);

  current_stream->set_stream_state(pa_stream_get_state(stream));
  LOGD("enter status = %d", current_stream->get_stream_state());

  StreamEventData dummy_data{};

  switch (current_stream->get_stream_state()) {
    case PA_STREAM_CREATING:
      break;
    case PA_STREAM_TERMINATED:
      if (current_stream->repeat_count == 0)
        current_stream->event_cb(StreamEvent::StreamStoped, dummy_data, (void *)stream_handle);
      break;
    case PA_STREAM_READY:
      current_stream->event_cb(
          StreamEvent::StreamStart, dummy_data, (void *)(intptr_t)stream_handle);
      break;
    case PA_STREAM_FAILED:
      current_stream->event_cb(StreamEvent::StreamAbort, dummy_data, (void *)stream_handle);
      break;
    default:
      LOGE("pulse stream state update failed");
  }

  if (pulse_mainloop_)
    pa_threaded_mainloop_signal(pulse_mainloop_, 0);
}

void PulseCommonStream::stream_underflow_callback(pa_stream * stream, void * userdata)
{
  assert(stream);
  LOGD("Stream underrun.");

  PulseCommonStream * current_stream = static_cast<PulseCommonStream *>(userdata);
  uint32_t stream_handle = IAudioStream::get_handle(current_stream);
  StreamEventData dummy_data{};

  current_stream->event_cb(
      StreamEvent::StreamUnderflow, dummy_data, (void *)(intptr_t)stream_handle);
}

void PulseCommonStream::stream_overflow_callback(pa_stream * stream, void * userdata)
{
  assert(stream);
  LOGD("Stream overrun.");

  PulseCommonStream * current_stream = static_cast<PulseCommonStream *>(userdata);
  uint32_t stream_handle = IAudioStream::get_handle(current_stream);
  StreamEventData dummy_data{};

  current_stream->event_cb(
      StreamEvent::StreamOverflow, dummy_data, (void *)(intptr_t)stream_handle);
}

void PulseCommonStream::pulse_sink_info_callback(pa_context * context,
    const pa_sink_info * info,
    int eol,
    void * userdata)
{
  (void)context;

  DeviceInfoResult * result = static_cast<DeviceInfoResult *>(userdata);
  if (info)
    result->found = true;
  if (eol != 0)
    result->done = true;

  pa_threaded_mainloop_signal(pulse_mainloop_, 0);
}

void PulseCommonStream::pulse_source_info_callback(pa_context * context,
    const pa_source_info * info,
    int eol,
    void * userdata)
{
  (void)context;

  DeviceInfoResult * result = static_cast<DeviceInfoResult *>(userdata);
  if (info)
    result->found = true;
  if (eol != 0)
    result->done = true;

  pa_threaded_mainloop_signal(pulse_mainloop_, 0);
}

void PulseCommonStream::wait_timeout_callback(pa_mainloop_api * m,
    pa_time_event * e,
    const struct timeval * t,
    void * userdata)
{
  (void)m;
  (void)e;
  (void)t;

  *static_cast<bool *>(userdata) = true;
  pa_threaded_mainloop_signal(pulse_mainloop_, 0);
}

// must be called with the mainloop lock held, not in the mainloop thread
int PulseCommonStream::wait_mainloop_event(uint32_t timeout_ms, std::function<bool()> condition)
{
  bool timeout = false;
  pa_time_event * time_event = nullptr;

  if (pulse_context_ == nullptr)
    return -EIO;

  time_event = pa_context_rttime_new(pulse_context_,
      pa_rtclock_now() + timeout_ms * PA_USEC_PER_MSEC, wait_timeout_callback, &timeout);
  if (time_event == nullptr) {
    LOGE("pa_context_rttime_new failed");
    return -ENOMEM;
  }

  while (!condition() && !timeout)
    pa_threaded_mainloop_wait(pulse_mainloop_);

  pulse_mainloop_api_->time_free(time_event);

  return condition() ? 0 : -ETIMEDOUT;
}

pa_threaded_mainloop * PulseCommonStream::init_pulse_env()
{
  if (pulse_mainloop_ != nullptr && pulse_context_ != nullptr)
    return pulse_mainloop_;

  if (pulse_mainloop_ == nullptr) {
    pulse_mainloop_ = pa_threaded_mainloop_new();
    if (!pulse_mainloop_) {
      LOGE("create pulse_mainloop_ fail");
      return nullptr;
    }

    pulse_mainloop_api_ = pa_threaded_mainloop_get_api(pulse_mainloop_);

    if (pa_threaded_mainloop_start(pulse_mainloop_) < 0) {
      LOGE("pa_threaded_mainloop_start() failed.");
      pa_threaded_mainloop_free(pulse_mainloop_);
      pulse_mainloop_ = nullptr;
      pulse_mainloop_api_ = nullptr;
      return nullptr;
    }

    atexit(clean_pulse_mainloop);
  }

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);

  pulse_context_ = pa_context_new(pulse_mainloop_api_, "ros_context");
  if (pulse_context_ == nullptr) {
    LOGE("pulseaudio context init fail");
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return nullptr;
  }

  pa_context_set_state_callback(pulse_context_, pulse_context_state_callback, nullptr);

  if (pa_context_connect(pulse_context_, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
    LOGE("connect pulseaudio server fail %s", pa_strerror(pa_context_errno(pulse_context_)));
    release_pulse_context();
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return nullptr;
  }

  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  return pulse_mainloop_;
}

// must be called with the mainloop lock held
void PulseCommonStream::release_pulse_context()
{
  if (pulse_context_time_event_) {
    pulse_mainloop_api_->time_free(pulse_context_time_event_);
    pulse_context_time_event_ = nullptr;
  }

  if (pulse_context_) {
    pa_context_set_state_callback(pulse_context_, nullptr, nullptr);
    pa_context_disconnect(pulse_context_);
    pa_context_unref(pulse_context_);
    pulse_context_ = nullptr;
  }
}

void PulseCommonStream::clean_pulse_mainloop()
{
  std::lock_guard<std::mutex> lock(pulse_env_mutex_);

  LOGD("enter");
  if (pulse_mainloop_ == nullptr)
    return;

  pa_threaded_mainloop_stop(pulse_mainloop_);

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  release_pulse_context();
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  pa_threaded_mainloop_free(pulse_mainloop_);
  pulse_mainloop_ = nullptr;
  pulse_mainloop_api_ = nullptr;
}

int PulseCommonStream::check_context_ready(uint32_t timeout_ms)
{
  int ret = 0;
  pa_context_state_t state = PA_CONTEXT_UNCONNECTED;

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  ret = wait_mainloop_event(timeout_ms, [&state] {
    state = pa_context_get_state(pulse_context_);
    return (state == PA_CONTEXT_READY) || !PA_CONTEXT_IS_GOOD(state);
  });
  if (ret < 0) {
    LOGE("wait pulseaudio context ready failed(%d)", ret);
  } else if (state != PA_CONTEXT_READY) {
    LOGE("pulseaudio context state(%d) error: %s", state,
        pa_strerror(pa_context_errno(pulse_context_)));
    ret = -EIO;
  }
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  return ret;
}

int PulseCommonStream::prepare_pulse_env(uint32_t timeout_ms)
{
  std::lock_guard<std::mutex> lock(pulse_env_mutex_);
  int ret = 0;

  if (pulse_mainloop_ != nullptr && pulse_context_ != nullptr) {
    pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
    if (pa_context_get_state(pulse_context_) == PA_CONTEXT_READY) {
      pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
      return 0;
    }

    LOGI("pulseaudio context is not ready, reconnect");
    release_pulse_context();
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
  }

  if (init_pulse_env() == nullptr)
    return -EIO;

  ret = check_context_ready(timeout_ms);
  if (ret < 0) {
    pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
    release_pulse_context();
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
  }

  return ret;
}

bool PulseCommonStream::audio_device_exists(StreamType type, const std::string & name)
{
  std::lock_guard<std::mutex> lock(pulse_env_mutex_);
  DeviceInfoResult result;
  pa_operation * op = nullptr;
  int ret = 0;

  if (name.empty())
    return true;

  if (type != StreamType::Playback && type != StreamType::Capture) {
    LOGE("Wrong stream type");
    return false;
  }

  if (pulse_mainloop_ == nullptr || pulse_context_ == nullptr) {
    LOGE("pulseaudio context is not ready");
    return false;
  }

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (type == StreamType::Playback)
    op = pa_context_get_sink_info_by_name(
        PulseCommonStream::pulse_context_, name.c_str(), pulse_sink_info_callback, &result);
  else
    op = pa_context_get_source_info_by_name(
        PulseCommonStream::pulse_context_, name.c_str(), pulse_source_info_callback, &result);

  if (op == nullptr) {
    LOGE("get device(%s) info failed: %s", name.c_str(),
        pa_strerror(pa_context_errno(PulseCommonStream::pulse_context_)));
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return false;
  }

  ret = wait_mainloop_event(PULSE_WAIT_TIMEOUT_MS, [&result, op] {
    return result.done || (pa_operation_get_state(op) != PA_OPERATION_RUNNING);
  });
  // the callback must not be called after result is released
  if (pa_operation_get_state(op) == PA_OPERATION_RUNNING) {
    LOGE("wait device(%s) info failed(%d)", name.c_str(), ret);
    pa_operation_cancel(op);
  }
  pa_operation_unref(op);
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  LOGD("device(%s) %s", name.c_str(), result.found ? "found" : "not found");

  return result.found;
}

PulseCommonStream::PulseCommonStream(string filepath, std::shared_ptr<pa_sample_spec> sample_spec)
  : file_path(filepath), sample_spec(sample_spec)
{
  if (PulseCommonStream::prepare_pulse_env(PULSE_WAIT_TIMEOUT_MS) < 0)
    throw std::runtime_error("pulseaudio context is not ready");
}

PulseCommonStream::~PulseCommonStream()
{
  pa_stream_state_t stream_state = PA_STREAM_UNCONNECTED;

  LOGD("delete Stream handle %u", IAudioStream::get_handle(this));
  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  stream_state = stream_state_;
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  switch (stream_state) {
    case PA_STREAM_CREATING:
    case PA_STREAM_READY:
      stop_stream();
    case PA_STREAM_TERMINATED:
    case PA_STREAM_UNCONNECTED:
      close_stream();
      break;
    case PA_STREAM_FAILED:
      stop_stream();
      close_stream();
      break;
    default:
      break;
  }

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (stream_handle_) {
    LOGE("stream state(%d) error, force release", stream_state_);
    release_stream_handle();
  }
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  if (snd_file) {
    sf_close(snd_file);
    snd_file = nullptr;
  }
  if (file_fd_) {
    close(file_fd_);
  }
}

uint32_t PulseCommonStream::audio_stream_open(const AudioStreamInfo & stream_info,
    stream_event_callback_func event_callback)
{
  uint32_t stream_handle = 0;
  PulseCommonStream * stream = nullptr;
  std::shared_ptr<pa_sample_spec> streasample_spec = std::make_shared<pa_sample_spec>();

  streasample_spec->rate = stream_info.rate;
  streasample_spec->channels = stream_info.channels;

  switch (stream_info.format) {
    case 8:
      streasample_spec->format = PA_SAMPLE_U8;
      break;
    case 16:
      streasample_spec->format = PA_SAMPLE_S16NE;
      break;
    case 24:
      streasample_spec->format = PA_SAMPLE_S24NE;
      break;
    case 32:
      streasample_spec->format = PA_SAMPLE_S32NE;
      break;
    default:
      streasample_spec->format = PA_SAMPLE_S16NE;
      break;
  }

  if (stream_info.file_path.empty() && (!pa_sample_spec_valid(streasample_spec.get()))) {
    LOGE("Stream sample spec is invalid");
    return stream_handle;
  }

  try {
    if (stream_info.type == StreamType::Playback)
      stream = new PlaybackStream(string(stream_info.file_path), streasample_spec);
    else if (stream_info.type == StreamType::Capture)
      stream = new CaptureStream(string(stream_info.file_path), streasample_spec);
    else
      stream = nullptr;
  } catch (const std::runtime_error & e) {
    LOGE("create stream error:%s", e.what());
    stream = nullptr;
  }

  if (!stream)
    return stream_handle;

  LOGD("create stream succeed");

  if (stream_info.volume && stream_info.volume > STREAM_VOL_MIN &&
      stream_info.volume <= STREAM_VOL_MAX)
    stream->stream_volume = stream_info.volume;
  else {
    LOGE("Wrong volume");
    delete stream;
    return stream_handle;
  }

  if (stream_info.gain < 0 || PA_VOLUME_NORM * stream_info.gain > PA_VOLUME_MAX) {
    LOGE("Wrong gain");
    delete stream;
    return stream_handle;
  }

  stream->repeat_count = stream_info.repeat;
  stream->event_cb = event_callback;
  stream->pcm_mode = stream_info.pcm_mode;
  stream->device = stream_info.device;
  stream->fragment_ms = stream_info.fragment_ms;
  stream->buffer_ms = stream_info.buffer_ms;
  stream->gain = stream_info.gain;

  if (stream_info.need_timestamp) {
    pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
    register_stream_timestamp_event(stream);
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
  }

  return IAudioStream::register_stream(stream);
}

void PulseCommonStream::init_pulse_stream()
{
  pa_channel_map channel_map;

  pa_channel_map_init_extend(&channel_map, sample_spec->channels, PA_CHANNEL_MAP_DEFAULT);

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (PulseCommonStream::pulse_context_ != nullptr) {
    stream_handle_ = pa_stream_new(PulseCommonStream::pulse_context_,
        std::to_string(intptr_t(this)).c_str(), sample_spec.get(), &channel_map);
  }
  if (stream_handle_ == nullptr) {
    LOGE("create stream:%s", pa_strerror(pa_context_errno(PulseCommonStream::pulse_context_)));
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    throw std::runtime_error("create pulseaudio stream return nullptr");
  }

  pa_stream_set_state_callback(
      stream_handle_, PulseCommonStream::pulse_stream_state_callback, this);
  pa_stream_set_underflow_callback(
      stream_handle_, PulseCommonStream::stream_underflow_callback, this);
  pa_stream_set_overflow_callback(
      stream_handle_, PulseCommonStream::stream_overflow_callback, this);
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
}

int PulseCommonStream::pause_stream(bool pause)
{
  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (stream_state_ != PA_STREAM_READY) {
    LOGE("stream state(%d) error, pause fail", stream_state_);
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -1;
  }

  pa_operation * op_pause = pa_stream_cork(stream_handle_, pause, nullptr, nullptr);
  if (op_pause)
    pa_operation_unref(op_pause);
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  return 0;
}

int PulseCommonStream::mute_stream(bool mute)
{
  int ret = 0;

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (stream_state_ != PA_STREAM_READY) {
    LOGE("stream state(%d) error, mute fail", stream_state_);
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -EPERM;
  }

  uint32_t stream_index = pa_stream_get_index(stream_handle_);
  pa_operation * op = pa_context_set_sink_input_mute(
      PulseCommonStream::pulse_context_, stream_index, mute, nullptr, nullptr);
  if (!op) {
    LOGE("failed to set stream(%p) to %s", static_cast<void *>(stream_handle_),
        mute ? "mute" : "unmute");
    ret = -EIO;
  } else {
    pa_operation_unref(op);
  }
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  return ret;
}

int PulseCommonStream::stop_stream()
{
  int ret = 0;

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  LOGD("stream state(%d)", stream_state_);

  if (stream_state_ == PA_STREAM_CREATING)
    wait_mainloop_event(
        PULSE_WAIT_TIMEOUT_MS, [this] { return stream_state_ != PA_STREAM_CREATING; });

  if (stream_state_ == PA_STREAM_TERMINATED) {
    LOGI("stream state(%d) already in stop", stream_state_);
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return 0;
  }

  if (stream_state_ != PA_STREAM_READY || stream_state_ == PA_STREAM_FAILED) {
    LOGE("stream state(%d) error, Stop fail", stream_state_);
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -EPERM;
  }

  internal_stopstream();

  ret = wait_mainloop_event(PULSE_WAIT_TIMEOUT_MS, [this] {
    return (stream_state_ == PA_STREAM_TERMINATED) || (stream_state_ == PA_STREAM_FAILED);
  });

  LOGD("complete, stream_state_ = %d", stream_state_);
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  return ret;
}

// must be called with the mainloop lock held
void PulseCommonStream::internal_stopstream()
{
  if (disconnecting_)
    return;

  disconnecting_ = true;
  PulseCommonStream::deregister_stream_timestamp_event(this);
  repeat_count = 0;

  if (pa_stream_disconnect(stream_handle_) < 0) {
    LOGE("Disconnect Stream fail");
  }
}

// must be called with the mainloop lock held
void PulseCommonStream::release_stream_handle()
{
  PulseCommonStream::deregister_stream_timestamp_event(this);

  if (stream_handle_) {
    pa_stream_set_state_callback(stream_handle_, nullptr, nullptr);
    pa_stream_set_underflow_callback(stream_handle_, nullptr, nullptr);
    pa_stream_set_overflow_callback(stream_handle_, nullptr, nullptr);
    pa_stream_set_write_callback(stream_handle_, nullptr, nullptr);
    pa_stream_set_read_callback(stream_handle_, nullptr, nullptr);

    pa_stream_unref(stream_handle_);
    stream_handle_ = nullptr;
  }
}

int PulseCommonStream::close_stream()
{
  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  LOGD("stream state(%d), handle(%u)", stream_state_, IAudioStream::get_handle(this));

  if ((stream_state_ == PA_STREAM_CREATING) || (stream_state_ == PA_STREAM_READY)) {
    LOGE("stream state(%d) error, Close fail", stream_state_);
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -EPERM;
  }
  release_stream_handle();
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  if (stream_handle_ == nullptr)
    return 0;

  return -EPERM;
}

static void stream_drain_complete(pa_stream * stream, int success, void * userdata)
{
  PlaybackStream * current_stream = static_cast<PlaybackStream *>(userdata);

  LOGD("drain complete");

  if ((current_stream->repeat_count == -1) || (current_stream->repeat_count > 0)) {
    size_t writable = 0;
    pa_operation * op_trigger = nullptr;

    LOGV("Repeat Count %d", current_stream->repeat_count);
    sf_seek(current_stream->snd_file, 0, SEEK_SET);
    if (current_stream->repeat_count > 0)
      current_stream->repeat_count--;
    pa_stream_get_time(stream, &current_stream->start_usec);

    pa_stream_set_write_callback(stream, PlaybackStream::stream_data_callback, current_stream);
    writable = pa_stream_writable_size(stream);
    PlaybackStream::stream_data_callback(stream, writable, current_stream);
    op_trigger = pa_stream_trigger(stream, nullptr, nullptr);
    if (op_trigger)
      pa_operation_unref(op_trigger);
  } else {
    LOGI("EOS\n");
    uint32_t stream_handle = IAudioStream::get_handle(current_stream);
    StreamEventData dummy_data{};
    current_stream->event_cb(StreamEvent::StreamEos, dummy_data, (void *)(intptr_t)stream_handle);
    current_stream->internal_stopstream();
  }
}

PlaybackStream::PlaybackStream(string filepath, std::shared_ptr<pa_sample_spec> sample_spec)
  : PulseCommonStream(filepath, sample_spec)
{
  if (!filepath.empty()) {
    if (sndfile_open())
      throw std::runtime_error("Open file failed");
  } else {
    LOGD("no file path passed, PCM data mode\n");
  }

  init_pulse_stream();

  if (!file_path.empty()) {
    pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
    pa_stream_set_write_callback(get_stream_handle(), PlaybackStream::stream_data_callback, this);
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
  }
}

int PlaybackStream::start_stream()
{
  pa_buffer_attr buffer_attr;
  // the stream is started unmuted, the mute state restored by the server isn't used
  pa_stream_flags_t flags = static_cast<pa_stream_flags_t>(
      PA_STREAM_NOFLAGS | PA_STREAM_EARLY_REQUESTS | PA_STREAM_START_UNMUTED);
  pa_cvolume volume;
  uint32_t buffer_duration_ms = (buffer_ms > 0) ? buffer_ms : PLAYBACK_BUFFER_DURATION_MS;

  LOGD("enter");

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (get_stream_handle() == nullptr || get_stream_state() == PA_STREAM_READY) {
    LOGE("stream handle(%p) state(%d) error, start fail", static_cast<void *>(get_stream_handle()),
        get_stream_state());
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -EPERM;
  }

  buffer_attr.maxlength = (uint32_t)-1;
  buffer_attr.tlength = (uint32_t)-1;
  buffer_attr.prebuf = pa_usec_to_bytes(buffer_duration_ms * PA_USEC_PER_MSEC, sample_spec.get());
  buffer_attr.minreq = pa_usec_to_bytes(buffer_duration_ms * PA_USEC_PER_MSEC, sample_spec.get());
  buffer_attr.fragsize = (uint32_t)-1;

  pa_cvolume_set(&volume, sample_spec->channels, PA_VOLUME_NORM * stream_volume / STREAM_VOL_MAX);

  if (pa_stream_connect_playback(get_stream_handle(), device.empty() ? nullptr : device.c_str(),
          &buffer_attr, flags, &volume, nullptr)) {
    LOGE("pa_stream_connect_playback() failed: %s",
        pa_strerror(pa_context_errno(PulseCommonStream::pulse_context_)));
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -EIO;
  }
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  return 0;
}

int PlaybackStream::sndfile_open()
{
  SF_INFO snd_file_info;
  int sf_errno;
  pa_channel_map channel_map;
  bool match_format = false;

  LOGI("opening %s", file_path.c_str());
  if ((file_fd_ = open(file_path.c_str(), O_RDONLY, 0666)) < 0) {
    LOGE("open %s failed", file_path.c_str());
    return -ENOENT;
  }

  snd_file = sf_open_fd(file_fd_, SFM_READ, &snd_file_info, 0);
  if (snd_file == nullptr) {
    LOGE("snd file open failed");
    return -SF_ERR_MALFORMED_FILE;
  }

  sf_errno = sf_command(snd_file, SFC_GET_CURRENT_SF_INFO, &snd_file_info, sizeof(snd_file_info));
  if (sf_errno) {
    LOGE("snd file SFC_GET_CURRENT_SF_INFO failed");
    return -SF_ERR_UNRECOGNISED_FORMAT;
  }

  for (auto it = playback_format_map.begin(); it != playback_format_map.end(); ++it) {
    if (it->second == (snd_file_info.format & SF_FORMAT_SUBMASK)) {
      sample_spec->format = it->first;
      match_format = true;
      break;
    }
  }
  if (!match_format) {
    LOGE("snd file format not support");
    return SF_ERR_UNRECOGNISED_FORMAT;
  }

  sample_spec->rate = (uint32_t)snd_file_info.samplerate;
  sample_spec->channels = (uint8_t)snd_file_info.channels;

  pa_channel_map_init_extend(&channel_map, sample_spec->channels, PA_CHANNEL_MAP_DEFAULT);

  LOGD("open %s succeed", file_path.c_str());

  return SF_ERR_NO_ERROR;
}

size_t PlaybackStream::sndfile_transfer_data(void * data, size_t length)
{
  sf_count_t bytes = 0;
  if (data == nullptr || snd_file == nullptr) {
    LOGE("data or snd_file is nullptr");
    return -SF_ERR_SYSTEM;
  }

  bytes = sf_read_raw(snd_file, data, length);
  return bytes;
}

int PlaybackStream::write_data(const void * buf, size_t length)
{
  if (!pcm_mode)
    return -EINVAL;

  pa_stream * pulse_stream = get_stream_handle();
  void * pulse_buf;
  size_t bytes_written;
  int bytes_total_written = 0;

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (get_stream_state() == PA_STREAM_READY) {
    size_t remaining = length;
    while (remaining > 0) {
      bytes_written = remaining;
      if (pa_stream_begin_write(pulse_stream, &pulse_buf, &bytes_written) < 0) {
        pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
        return -EIO;
      }
      if (bytes_written > 0) {
        memcpy(pulse_buf, static_cast<const uint8_t *>(buf) + bytes_total_written, bytes_written);
        pa_stream_write(pulse_stream, pulse_buf, bytes_written, nullptr, 0, PA_SEEK_RELATIVE);
        bytes_total_written += static_cast<int>(bytes_written);
        remaining -= bytes_written;
      } else {
        break;
      }
    }
  }
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
  return bytes_total_written;
}

static void pcm_drain_complete(pa_stream * stream, int success, void * userdata)
{
  (void)stream;
  PlaybackStream * current_stream = static_cast<PlaybackStream *>(userdata);
  uint32_t stream_handle = IAudioStream::get_handle(current_stream);
  StreamEventData dummy_data{};

  LOGD("pcm drain complete, success(%d)", success);
  if (success)
    current_stream->event_cb(
        StreamEvent::StreamDrained, dummy_data, (void *)(intptr_t)stream_handle);
}

int PlaybackStream::drain_stream()
{
  if (!pcm_mode)
    return -EINVAL;

  int ret = 0;
  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (get_stream_state() != PA_STREAM_READY) {
    LOGE("stream state(%d) error, drain fail", get_stream_state());
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -EPERM;
  }

  // the operation is cancelled without the callback when the stream is closed
  pa_operation * op = pa_stream_drain(get_stream_handle(), pcm_drain_complete, this);
  if (!op) {
    LOGE("pa_stream_drain failed(%s)", pa_strerror(pa_context_errno(pulse_context_)));
    ret = -EIO;
  } else {
    pa_operation_unref(op);
  }
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  return ret;
}

int PlaybackStream::set_stream_volume(uint8_t volume)
{
  int ret = 0;
  pa_cvolume cvolume;

  if (volume <= STREAM_VOL_MIN || volume > STREAM_VOL_MAX) {
    LOGE("volume(%d) out of range", volume);
    return -EINVAL;
  }

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (get_stream_state() != PA_STREAM_READY) {
    LOGE("stream state(%d) error, set volume fail", get_stream_state());
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -EPERM;
  }

  pa_cvolume_set(&cvolume, sample_spec->channels, PA_VOLUME_NORM * volume / STREAM_VOL_MAX);
  uint32_t stream_index = pa_stream_get_index(get_stream_handle());
  pa_operation * op = pa_context_set_sink_input_volume(
      PulseCommonStream::pulse_context_, stream_index, &cvolume, nullptr, nullptr);
  if (!op) {
    LOGE("failed to set stream(%p) volume to %d", static_cast<void *>(get_stream_handle()), volume);
    ret = -EIO;
  } else {
    stream_volume = volume;
    pa_operation_unref(op);
  }
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  return ret;
}

void PlaybackStream::stream_data_callback(pa_stream * stream, size_t length, void * userdata)
{
  assert(stream);
  assert(length > 0);

  PlaybackStream * current_stream = static_cast<PlaybackStream *>(userdata);

  void * buf_pulse = nullptr;
  size_t bytes_written = 0;
  size_t bytes_read = 0;

  for (;;) {
    bytes_written = length;
    if ((pa_stream_begin_write(stream, &buf_pulse, &bytes_written)) < 0) {
      LOGE("pa_stream_begin_write failed(%s)", pa_strerror(pa_context_errno(pulse_context_)));
      current_stream->internal_stopstream();
      return;
    }

    bytes_read = current_stream->sndfile_transfer_data(buf_pulse, (sf_count_t)bytes_written);

    if (bytes_read > 0) {
      if (pa_stream_write(stream, buf_pulse, bytes_written, nullptr, 0, PA_SEEK_RELATIVE)) {
        LOGE("pa_stream_write failed(%s)\n", pa_strerror(pa_context_errno(pulse_context_)));
      }
    } else {
      pa_stream_cancel_write(stream);
    }

    if (bytes_read < bytes_written) {
      pa_operation * o;
      pa_stream_set_write_callback(stream, nullptr, nullptr);
      if (!(o = pa_stream_drain(stream, stream_drain_complete, current_stream))) {
        LOGE("pa_stream_drain failed(%s)", pa_strerror(pa_context_errno(pulse_context_)));
      } else {
        pa_operation_unref(o);
      }
      break;
    }

    if (bytes_written >= length) {
      break;
    }
    length -= bytes_written;
  }
}

CaptureStream::CaptureStream(string filepath, std::shared_ptr<pa_sample_spec> sample_spec)
  : PulseCommonStream(filepath, sample_spec)
{
  if (!file_path.empty()) {
    if (sndfile_open()) {
      throw std::runtime_error("Open file failed");
    }
  } else {
    LOGD("no file path passed, PCM data mode");
  }

  repeat_count = 0;

  init_pulse_stream();

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  pa_stream_set_read_callback(get_stream_handle(), CaptureStream::stream_data_callback, this);
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
}

int CaptureStream::start_stream()
{
  int ret = 0;
  pa_buffer_attr buffer_attr;
  pa_stream_flags_t flags = PA_STREAM_NOFLAGS;
  pa_cvolume volume;
  pa_stream * stream = get_stream_handle();
  uint32_t fragment_duration_ms = (fragment_ms > 0) ? fragment_ms : CAPTURE_FRAGMENT_DURATION_MS;
  float record_gain = (gain > 0) ? gain : RECORD_GAIN;

  LOGD("enter");

  pa_threaded_mainloop_lock(PulseCommonStream::pulse_mainloop_);
  if (stream == nullptr || get_stream_state() != PA_STREAM_UNCONNECTED) {
    LOGE("stream handle(%p) state(%d) error, start fail", static_cast<void *>(stream),
        get_stream_state());
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -EPERM;
  }

  buffer_attr.maxlength = (uint32_t)-1;
  buffer_attr.fragsize =
      pa_usec_to_bytes(fragment_duration_ms * PA_USEC_PER_MSEC, sample_spec.get());
  buffer_attr.prebuf = (uint32_t)-1;
  buffer_attr.tlength = (uint32_t)-1;
  buffer_attr.minreq = (uint32_t)-1;

  pa_cvolume_set(&volume, sample_spec->channels,
      PA_VOLUME_NORM * stream_volume / STREAM_VOL_MAX * record_gain);

  if (pa_stream_connect_record(
          stream, device.empty() ? nullptr : device.c_str(), &buffer_attr, flags)) {
    LOGE("pa_stream_connect_record() failed: %s",
        pa_strerror(pa_context_errno(PulseCommonStream::pulse_context_)));
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return -EIO;
  }

  ret = wait_mainloop_event(
      PULSE_WAIT_TIMEOUT_MS, [this] { return get_stream_state() != PA_STREAM_CREATING; });
  if (ret < 0 || get_stream_state() != PA_STREAM_READY) {
    LOGE("wait stream ready failed(%d), state(%d)", ret, get_stream_state());
    pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);
    return ret < 0 ? ret : -EIO;
  }

  uint32_t stream_index = pa_stream_get_index(stream);
  pa_operation * op = pa_context_set_source_output_volume(
      PulseCommonStream::pulse_context_, stream_index, &volume, nullptr, nullptr);
  if (op)
    pa_operation_unref(op);
  pa_threaded_mainloop_unlock(PulseCommonStream::pulse_mainloop_);

  return 0;
}

int CaptureStream::sndfile_open()
{
  SF_INFO snd_file_info;
  bool match_format = false;

  snd_file_info.samplerate = sample_spec->rate;
  snd_file_info.channels = sample_spec->channels;

  for (auto it = capture_format_map.begin(); it != capture_format_map.end(); ++it) {
    if (it->first == (sample_spec->format)) {
      snd_file_info.format = it->second;
      match_format = true;
      break;
    }
  }

  if (!match_format) {
    LOGE("snd file format not support");
    return SF_ERR_UNRECOGNISED_FORMAT;
  }

  snd_file_info.format |= SF_FORMAT_WAV;

  LOGI("opening %s", file_path.c_str());
  if ((file_fd_ = open(file_path.c_str(), O_WRONLY | O_TRUNC | O_CREAT, 0666)) < 0) {
    LOGE("open %s failed", file_path.c_str());
    return -ENOMEM;
  }

  snd_file = sf_open_fd(file_fd_, SFM_WRITE, &snd_file_info, 0);
  if (snd_file == nullptr) {
    LOGE("snd file open failed");
    return -SF_ERR_MALFORMED_FILE;
  }

  LOGD("open %s succeed", file_path.c_str());

  return SF_ERR_NO_ERROR;
}

size_t CaptureStream::sndfile_transfer_data(const void * data, size_t length)
{
  sf_count_t bytes = 0;
  if (data == nullptr || snd_file == nullptr) {
    LOGE("data or snd_file is nullptr");
    return -SF_ERR_SYSTEM;
  }

  bytes = sf_write_raw(snd_file, data, length);
  return bytes;
}

void CaptureStream::stream_data_callback(pa_stream * stream, size_t length, void * userdata)
{
  assert(stream);
  assert(length > 0);

  CaptureStream * current_stream = static_cast<CaptureStream *>(userdata);

  while (pa_stream_readable_size(stream) > 0) {
    sf_count_t bytes;
    const void * data;
    std::chrono::steady_clock::time_point read_start = std::chrono::steady_clock::now();

    if (pa_stream_peek(stream, &data, &length) < 0) {
      LOGE("pa_stream_peek() failed(%s)",
          pa_strerror(pa_context_errno(PulseCommonStream::pulse_context_)));
      current_stream->internal_stopstream();
      return;
    }

    assert(length > 0);

    if (current_stream->snd_file)
      bytes = current_stream->sndfile_transfer_data(data, length);

    if (current_stream->pcm_mode) {
      StreamEventData s_event_data;
      uint32_t stream_handle = IAudioStream::get_handle(current_stream);

      s_event_data.data_buf = std::make_shared<std::vector<uint8_t>>(
          static_cast<const uint8_t *>(data), static_cast<const uint8_t *>(data) + length);

      auto read_usec = std::chrono::duration_cast<std::chrono::microseconds>(
          std::chrono::steady_clock::now() - read_start)
                           .count();
      s_event_data.usec = static_cast<uint64_t>(read_usec);

      current_stream->event_cb(StreamEvent::StreamData, s_event_data, (void *)stream_handle);
      bytes = length;
    }

    if (bytes < (sf_count_t)length) {
      LOGE("write to file fail");
      current_stream->internal_stopstream();
    }

    pa_stream_drop(stream);
  }
}

}  // namespace audio_common_lib
}  // namespace qrb