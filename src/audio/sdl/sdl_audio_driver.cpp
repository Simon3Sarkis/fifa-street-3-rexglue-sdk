/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <rex/assert.h>
#include <rex/audio/conversion.h>
#include <rex/audio/downmix.h>
#include <rex/audio/flags.h>
#include <rex/audio/sdl/sdl_audio_driver.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/logging.h>
#include <rex/perf/counter.h>
#include <SDL3/SDL.h>

REXCVAR_DEFINE_BOOL(audio_mute, false, "Audio", "Mute audio output");
REXCVAR_DEFINE_INT32(audio_volume, 100, "Audio",
                     "Output volume in percent (on top of the game's own levels; 100 = as made)")
    .range(0, 100);
REXCVAR_DEFINE_BOOL(audio_force_stereo, false, "Audio",
                    "Always fold the guest's 5.1 mix to stereo here (ITU/Dolby Lo/Ro weights, LFE "
                    "dropped), even if the output reports more channels; off = pass 5.1 through to "
                    "multichannel outputs");

REXCVAR_DEFINE_BOOL(audio_realtime_credit_pacing, true, "Audio",
                    "Limit the rate at which consumed audio frames release guest submission "
                    "credits to slightly above real time. Prevents a misbehaving audio device "
                    "(e.g. a Bluetooth headset in a broken state) from running the guest audio "
                    "clock - and anything synchronized to it, like video playback - several "
                    "times too fast.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(audio_stats, false, "Audio",
                    "Log a 5-second audio pipeline stats line: device callback rate/gaps, "
                    "frames consumed vs real time, silence insertions (underruns), queue "
                    "depth and pacing state. Turn on when diagnosing robotic/slowed/"
                    "crackling audio reports.")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_STRING(audio_dump_wav, "", "Audio",
                      "Testing: write everything handed to the audio device (after the downmix "
                      "and volume, inserted silence included) to this WAV file (32-bit float). "
                      "Empty = off.");

REXCVAR_DEFINE_INT32(audio_device_sample_frames, 0, "Audio",
                     "Requested audio device buffer size in sample frames (0 = backend default). "
                     "Larger values (e.g. 1024 or 2048) add latency but tolerate scheduling "
                     "hiccups better - try this against crackling, especially on Linux.")
    .range(0, 8192);

namespace {

// The open drivers, for the speakers setting's change callback.
std::mutex g_live_mutex;
std::vector<rex::audio::sdl::SDLAudioDriver*> g_live_drivers;

uint64_t AudioNowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

}  // namespace

namespace rex::audio::sdl {

SDLAudioDriver::SDLAudioDriver(memory::Memory* memory, rex::thread::Semaphore* semaphore)
    : AudioDriver(memory), semaphore_(semaphore) {}

SDLAudioDriver::~SDLAudioDriver() {
  assert_true(frames_queued_.empty());
  assert_true(frames_unused_.empty());
}

bool SDLAudioDriver::Initialize() {
  // Set audio category for proper OS audio handling
  SDL_SetHint(SDL_HINT_AUDIO_CATEGORY, "playback");

  // Set app name for audio device identification
  SDL_SetAppMetadataProperty(SDL_PROP_APP_METADATA_NAME_STRING, "rexglue");

  int32_t requested_sample_frames = REXCVAR_GET(audio_device_sample_frames);
  if (requested_sample_frames > 0) {
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_SAMPLE_FRAMES,
                std::to_string(requested_sample_frames).c_str());
  }

  if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) {
    REXAPU_ERROR("SDL_InitSubSystem(SDL_INIT_AUDIO) failed: {}", SDL_GetError());
    return false;
  }
  sdl_initialized_ = true;

  if (!OpenStream()) {
    return false;
  }
  SDL_AudioDeviceID sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
  {
    std::lock_guard lock(g_live_mutex);
    g_live_drivers.push_back(this);
  }
  // Speakers (audio_force_stereo) apply while the game runs: the output is opened again with the
  // new channel count. The queued guest frames stay; the gap is a few milliseconds.
  static std::once_flag registered;
  std::call_once(registered, []() {
    rex::cvar::RegisterChangeCallback("audio_force_stereo", [](std::string_view, std::string_view) {
      std::lock_guard lock(g_live_mutex);
      for (SDLAudioDriver* driver : g_live_drivers) {
        driver->ReopenStream();
      }
    });
  });

  // Publish the buffer length the backend chose so the settings UI can show
  // what "auto" resolves to, only meaningful when no explicit size was
  // requested (the device otherwise just reflects the request). Queried
  // after the stereo fallback so it reflects the device actually in use.
  if (requested_sample_frames <= 0) {
    SDL_AudioSpec active_spec = {};
    int device_sample_frames = 0;
    if (SDL_GetAudioDeviceFormat(sdl_device, &active_spec, &device_sample_frames) &&
        device_sample_frames > 0) {
      SetAutoDeviceSampleFrames(device_sample_frames);
    }
  }

  return true;
}

// Opens the default output with the guest's 5.1, or stereo (a stereo device, or
// audio_force_stereo), and starts it.
bool SDLAudioDriver::OpenStream() {
  SDL_AudioSpec desired_spec = {};
  SDL_AudioSpec obtained_spec = {};
  desired_spec.freq = frame_frequency_;
  desired_spec.format = SDL_AUDIO_F32LE;
  desired_spec.channels = frame_channels_;
  sdl_device_channels_ = frame_channels_;
  sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                          SDLCallback, this);
  if (!sdl_stream_) {
    REXAPU_ERROR("SDL_OpenAudioDeviceStream() failed: {}", SDL_GetError());
    return false;
  }

  SDL_AudioDeviceID sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
  if (!sdl_device) {
    REXAPU_ERROR("SDL_GetAudioStreamDevice() failed: {}", SDL_GetError());
    return false;
  }

  if (!SDL_GetAudioDeviceFormat(sdl_device, &obtained_spec, NULL)) {
    REXAPU_WARN("SDL_GetAudioDeviceFormat() failed: {}", SDL_GetError());
    obtained_spec = desired_spec;
  }

  // A 1-channel device gets the stereo fold too, then SDL collapses to mono.
  // Handing it a 6ch stream instead would use SDL's own downmix.
  // audio_force_stereo: fold to stereo here even when the endpoint reports more channels. PipeWire
  // reports a docked Steam Deck's stereo HDMI sink as 6 ch; the 5.1 passthrough then left the
  // downmix to PipeWire, which folds the LFE in and doesn't normalise (~5 dB hotter than the
  // standard fold, clipping, bass-heavy - measured against the Proton build).
  if (obtained_spec.channels <= 2 || REXCVAR_GET(audio_force_stereo)) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
    desired_spec.channels = 2;
    sdl_device_channels_ = 2;
    sdl_stream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &desired_spec,
                                            SDLCallback, this);
    if (!sdl_stream_) {
      REXAPU_ERROR("SDL_OpenAudioDeviceStream() stereo fallback failed: {}", SDL_GetError());
      return false;
    }
    sdl_device = SDL_GetAudioStreamDevice(sdl_stream_);
    if (!sdl_device) {
      REXAPU_ERROR("SDL_GetAudioStreamDevice() failed after stereo fallback: {}", SDL_GetError());
      return false;
    }
  }

  // The endpoint layout decides which mix the callback runs, and it is the
  // first thing worth knowing when a report says the balance is wrong on one
  // speaker setup and right on another.
  const char* device_name = SDL_GetAudioDeviceName(sdl_device);
  REXAPU_INFO("audio endpoint '{}': {} ch, {} Hz, format 0x{:04X}; submitting {} ch",
              device_name ? device_name : "?", obtained_spec.channels, obtained_spec.freq,
              static_cast<uint32_t>(obtained_spec.format), static_cast<int>(sdl_device_channels_));

  const std::string dump_path = REXCVAR_GET(audio_dump_wav);
  if (!dump_path.empty()) {
    dump_file_ = std::fopen(dump_path.c_str(), "wb");
    if (dump_file_) {
      DumpWrite(nullptr, 0);  // header
      REXAPU_INFO("audio_dump_wav: writing {} ch {} Hz float to {}",
                  static_cast<int>(sdl_device_channels_), frame_frequency_, dump_path);
    } else {
      REXAPU_WARN("audio_dump_wav: cannot open {}", dump_path);
    }
  }

  if (!SDL_ResumeAudioDevice(sdl_device)) {
    REXAPU_ERROR("SDL_ResumeAudioDevice() failed: {}", SDL_GetError());
    return false;
  }

  return true;
}

void SDLAudioDriver::ReopenStream() {
  if (!sdl_stream_) {
    return;
  }
  // Unbinding waits for a callback in progress; none runs on the old stream after this.
  SDL_DestroyAudioStream(sdl_stream_);
  sdl_stream_ = nullptr;
  if (!OpenStream()) {
    REXAPU_ERROR("Audio: couldn't open the output again after the speakers setting changed");
    return;
  }
  REXAPU_INFO("Audio: output opened again for the new speakers setting ({} ch)",
              static_cast<int>(sdl_device_channels_));
}

void SDLAudioDriver::SubmitFrame(uint32_t frame_ptr) {
  const auto input_frame = memory_->TranslateVirtual<float*>(frame_ptr);
  float* output_frame;
  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    if (frames_unused_.empty()) {
      output_frame = new float[frame_samples_];
    } else {
      output_frame = frames_unused_.top();
      frames_unused_.pop();
    }
  }

  std::memcpy(output_frame, input_frame, frame_samples_ * sizeof(float));

  static uint32_t sdl_submit_count = 0;
  if (sdl_submit_count < 10) {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    REXAPU_DEBUG("SDLAudioDriver::SubmitFrame: frame_ptr={:08X} queued_count={}", frame_ptr,
                 frames_queued_.size() + 1);
    sdl_submit_count++;
  }

  {
    std::unique_lock<std::mutex> guard(frames_mutex_);
    frames_queued_.push(output_frame);
    PROFILE_BUFFER_QUEUE_DEPTH(static_cast<int64_t>(frames_queued_.size()));
  }
  frames_available_cv_.notify_one();
}

void SDLAudioDriver::DumpWrite(const float* data, size_t bytes) {
  if (!dump_file_) {
    return;
  }
  if (data && bytes) {
    std::fseek(dump_file_, 0, SEEK_END);
    std::fwrite(data, 1, bytes, dump_file_);
    dump_bytes_ += bytes;
  }
  // RIFF header, WAVE_FORMAT_IEEE_FLOAT; rewritten each time so a run that is killed still leaves
  // a readable file.
  const uint16_t channels = std::max<uint8_t>(sdl_device_channels_, 1);
  const uint32_t rate = frame_frequency_;
  const uint32_t data_bytes = uint32_t(std::min<uint64_t>(dump_bytes_, 0xFFFFFFF0u));
  uint8_t header[44];
  auto put32 = [&](int at, uint32_t v) { std::memcpy(header + at, &v, 4); };
  auto put16 = [&](int at, uint16_t v) { std::memcpy(header + at, &v, 2); };
  std::memcpy(header, "RIFF", 4);
  put32(4, 36 + data_bytes);
  std::memcpy(header + 8, "WAVEfmt ", 8);
  put32(16, 16);
  put16(20, 3);  // IEEE float
  put16(22, channels);
  put32(24, rate);
  put32(28, rate * channels * 4);
  put16(32, uint16_t(channels * 4));
  put16(34, 32);
  std::memcpy(header + 36, "data", 4);
  put32(40, data_bytes);
  std::fseek(dump_file_, 0, SEEK_SET);
  std::fwrite(header, 1, sizeof(header), dump_file_);
  std::fflush(dump_file_);
}

void SDLAudioDriver::Shutdown() {
  {
    std::lock_guard lock(g_live_mutex);
    g_live_drivers.erase(std::remove(g_live_drivers.begin(), g_live_drivers.end(), this),
                         g_live_drivers.end());
  }
  if (sdl_stream_) {
    SDL_DestroyAudioStream(sdl_stream_);
    sdl_stream_ = nullptr;
  }
  if (dump_file_) {
    std::fclose(dump_file_);
    dump_file_ = nullptr;
  }
  if (sdl_initialized_) {
    SDL_QuitSubSystem(SDL_INIT_AUDIO);
    sdl_initialized_ = false;
  }
  std::unique_lock<std::mutex> guard(frames_mutex_);
  while (!frames_unused_.empty()) {
    delete[] frames_unused_.top();
    frames_unused_.pop();
  }
  while (!frames_queued_.empty()) {
    delete[] frames_queued_.front();
    frames_queued_.pop();
  }
}

void SDLAudioDriver::SDLCallback(void* userdata, SDL_AudioStream* stream, int additional_amount,
                                 [[maybe_unused]] int total_amount) {
  SCOPE_profile_cpu_f("apu");
  if (!userdata || !stream) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback called with nullptr.");
    return;
  }
  const auto driver = static_cast<SDLAudioDriver*>(userdata);
  const int sample_count =
      static_cast<int>(channel_samples_ * std::max<uint8_t>(driver->sdl_device_channels_, 1));
  const int len = static_cast<int>(sizeof(float) * sample_count);
  float* data = SDL_stack_alloc(float, sample_count);
  if (!data) {
    REXAPU_ERROR("SDLAudioDriver::SDLCallback failed to allocate {} samples", sample_count);
    return;
  }
  const bool stats_enabled = REXCVAR_GET(audio_stats);
  if (stats_enabled) {
    const uint64_t now_ns = AudioNowNs();
    if (!driver->stats_window_start_ns_) {
      driver->stats_window_start_ns_ = now_ns;
    }
    if (driver->stats_last_callback_ns_) {
      driver->stats_max_callback_gap_ns_ =
          std::max(driver->stats_max_callback_gap_ns_, now_ns - driver->stats_last_callback_ns_);
    }
    driver->stats_last_callback_ns_ = now_ns;
    driver->stats_callbacks_++;
    {
      std::unique_lock<std::mutex> guard(driver->frames_mutex_);
      const size_t depth = driver->frames_queued_.size();
      driver->stats_queue_min_ = std::min(driver->stats_queue_min_, depth);
      driver->stats_queue_max_ = std::max(driver->stats_queue_max_, depth);
    }
  }
  // Bounded budget for waiting on frames the guest owes us: a large device
  // quantum (PipeWire force-quantum / Bluetooth / HDMI sinks) can request more
  // audio per callback than the credit pool depth, so the queue legitimately
  // runs dry mid-request while the guest is mixing the frames we just
  // credited. Waiting a few ms for those beats splicing silence. Scaled to
  // half the request duration so small-buffer backends never risk their own
  // deadline; only spent when credits were released this callback (an idle
  // guest - loading screens, shutdown - never engages it).
  const int64_t request_chunks = (int64_t(additional_amount) + len - 1) / len;
  int64_t wait_budget_ns =
      std::min<int64_t>(15000000, request_chunks * int64_t(channel_samples_) * 1000000000ll /
                                      int64_t(frame_frequency_) / 2);
  // Grant credits deferred by the real-time pacer once enough time has passed.
  uint64_t credits_released = driver->ReleasePacedCredits(0);
  // Snapshot once. A change mid-callback would split the frame across two mixes.
  const StereoFold fold = GetStereoFold();
  const SurroundMix mix = GetSurroundMix();
  // audio_volume on a square curve (closer to how loud it sounds than a straight line).
  const float volume = std::clamp(REXCVAR_GET(audio_volume), 0, 100) / 100.0f;
  const float gain = GetOutputGain() * volume * volume;
  while (additional_amount > 0) {
    static uint32_t sdl_callback_count = 0;
    float* buffer = nullptr;
    {
      std::unique_lock<std::mutex> guard(driver->frames_mutex_);
      if (driver->frames_queued_.empty() && credits_released && wait_budget_ns > 0) {
        const auto wait_start = std::chrono::steady_clock::now();
        driver->frames_available_cv_.wait_for(guard, std::chrono::nanoseconds(wait_budget_ns),
                                              [&] { return !driver->frames_queued_.empty(); });
        wait_budget_ns -= std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now() - wait_start)
                              .count();
      }
      if (!driver->frames_queued_.empty()) {
        buffer = driver->frames_queued_.front();
        driver->frames_queued_.pop();
        PROFILE_BUFFER_QUEUE_DEPTH(static_cast<int64_t>(driver->frames_queued_.size()));
      }
    }

    if (buffer && stats_enabled) {
      // Is this guest frame digital silence (all six channels exactly zero)?
      const size_t bytes = size_t(driver->channel_samples_) * driver->frame_channels_ * sizeof(float);
      const uint8_t* p = reinterpret_cast<const uint8_t*>(buffer);
      bool silent = true;
      for (size_t i = 0; i < bytes; ++i) {
        if (p[i]) {
          silent = false;
          break;
        }
      }
      if (silent && !driver->stats_prev_frame_silent_) {
        driver->stats_guest_zero_frames_++;
        if (driver->stats_guest_zero_logged_ < 20) {
          driver->stats_guest_zero_logged_++;
          REXAPU_INFO("Audio: guest frame all-zero after sound (t={} ms)", AudioNowNs() / 1000000);
        }
      }
      driver->stats_prev_frame_silent_ = silent;
    }

    if (!buffer) {
      if (sdl_callback_count < 10) {
        REXAPU_DEBUG("SDLCallback: no frames queued (silence)");
        sdl_callback_count++;
      }
      if (stats_enabled) {
        driver->stats_silence_chunks_++;
      }
      std::memset(data, 0, len);
      driver->DumpWrite(data, size_t(len));
      if (!SDL_PutAudioStreamData(stream, data, len)) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed while filling silence: {}", SDL_GetError());
        break;
      }
      additional_amount -= len;
    } else {
      if (REXCVAR_GET(audio_mute)) {
        std::memset(data, 0, len);
      } else {
        switch (driver->sdl_device_channels_) {
          case 2:
            conversion::sequential_6_BE_to_interleaved_2_LE(data, buffer, channel_samples_, fold,
                                                            gain);
            break;
          case 6:
            conversion::sequential_6_BE_to_interleaved_6_LE(data, buffer, channel_samples_, mix,
                                                            gain);
            break;
          default:
            assert_unhandled_case(driver->sdl_device_channels_);
            break;
        }
      }
      driver->DumpWrite(data, size_t(len));
      bool submitted = SDL_PutAudioStreamData(stream, data, len);
      {
        std::unique_lock<std::mutex> guard(driver->frames_mutex_);
        driver->frames_unused_.push(buffer);
      }
      if (!submitted) {
        REXAPU_ERROR("SDL_PutAudioStreamData() failed: {}", SDL_GetError());
        break;
      }

      credits_released += driver->ReleasePacedCredits(1);
      if (stats_enabled) {
        driver->stats_frames_++;
      }
      additional_amount -= len;
    }
  }

  if (stats_enabled) {
    const uint64_t now_ns = AudioNowNs();
    const uint64_t window_ns = now_ns - driver->stats_window_start_ns_;
    if (window_ns >= 5000000000ull) {
      const double window_s = double(window_ns) * 1e-9;
      REXAPU_INFO(
          "Audio stats ({:.1f}s): callbacks={} frames={} ({:.1f}/s, real-time={:.1f}/s) "
          "silence_chunks={} queue_depth={}..{} deferred_credits={} allowance={:.1f} "
          "max_callback_gap={}ms guest_zero_frames={}",
          window_s, driver->stats_callbacks_, driver->stats_frames_,
          double(driver->stats_frames_) / window_s,
          double(frame_frequency_) / double(channel_samples_), driver->stats_silence_chunks_,
          driver->stats_queue_min_ == SIZE_MAX ? 0 : driver->stats_queue_min_,
          driver->stats_queue_max_, driver->pace_deferred_credits_,
          driver->pace_allowance_frames_, driver->stats_max_callback_gap_ns_ / 1000000ull,
          driver->stats_guest_zero_frames_);
      driver->stats_guest_zero_frames_ = 0;
      driver->stats_window_start_ns_ = now_ns;
      driver->stats_callbacks_ = 0;
      driver->stats_frames_ = 0;
      driver->stats_silence_chunks_ = 0;
      driver->stats_queue_min_ = SIZE_MAX;
      driver->stats_queue_max_ = 0;
      driver->stats_max_callback_gap_ns_ = 0;
    }
  }

  SDL_stack_free(data);
}

uint64_t SDLAudioDriver::ReleasePacedCredits(uint32_t new_credits) {
  pace_deferred_credits_ += new_credits;
  if (!pace_deferred_credits_) {
    return 0;
  }
  uint64_t releasable = pace_deferred_credits_;
  if (REXCVAR_GET(audio_realtime_credit_pacing)) {
    const uint64_t now_ns = AudioNowNs();
    if (pace_last_ns_) {
      // 1% above real time so a device clock running slightly faster than the
      // host clock can't slowly drain the pipeline; the allowance cap keeps
      // catch-up bursts after pauses or stalls to a fraction of the guest's
      // credit pool instead of an unbounded replay.
      pace_allowance_frames_ += double(now_ns - pace_last_ns_) * 1e-9 *
                                (double(frame_frequency_) / double(channel_samples_)) * 1.01;
    }
    pace_last_ns_ = now_ns;
    // The bank must cover the largest burst a HEALTHY device consumes in one
    // callback cluster, or steady-state playback is throttled below real time
    // (the guest audio clock slows down and the queue underruns into
    // interleaved 5.3ms silence chunks - reported as "robotic"/"slowed down"
    // audio). PipeWire fires the callback once per graph quantum, which
    // force-quantum / Bluetooth / HDMI sinks can raise to 8192 device frames
    // (~170ms = 32 guest frames); loaded low-spec machines can delay the
    // audio thread similarly. 64 frames covers those with margin. Runaway
    // devices are still bounded by the 1.01x real-time accrual above - the
    // bank only sizes the transient catch-up burst after a stall (<=340ms of
    // guest audio clock, and the release is further clamped by the credit
    // pool depth).
    constexpr double kMaxBankedFrames = 64.0;
    pace_allowance_frames_ = std::min(pace_allowance_frames_, kMaxBankedFrames);
    releasable = std::min(releasable, uint64_t(pace_allowance_frames_));
  }
  if (releasable) {
    auto ret = semaphore_->Release(int(releasable), nullptr);
    assert_true(ret);
    if (!ret) {
      return 0;
    }
    pace_deferred_credits_ -= releasable;
    pace_allowance_frames_ -= double(releasable);
    if (pace_allowance_frames_ < 0.0) {
      pace_allowance_frames_ = 0.0;
    }
  }
  return releasable;
}

}  // namespace rex::audio::sdl
