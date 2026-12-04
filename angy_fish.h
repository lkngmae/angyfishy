#pragma once
// Angy Fish core logic, kept independent of ESP32 APIs for host-side testing.

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace angy_fish {

// ---------------------------------------------------------------------------
// Phrase bank entry. The PCM is 16 kHz, mono, signed 16-bit (see phrases.h).
// ---------------------------------------------------------------------------
struct Phrase {
  const char *text;
  const int16_t *pcm;
  uint32_t samples;
};

static constexpr uint32_t PHRASE_SAMPLE_RATE = 16000;

// ---------------------------------------------------------------------------
// LoudnessDetector: decides when the room has gotten *relatively* louder.
//
// It tracks a slow "baseline" (ambient level) and a fast level. A trigger fires
// when the fast level stays above  max(baseline * ratio, floor)  for hold_ms.
// Using a ratio instead of a fixed number means the same firmware works in a
// quiet dorm room and at a noisy party. All levels are RMS, 0.0 .. 1.0 of full
// scale.
// ---------------------------------------------------------------------------
class LoudnessDetector {
 public:
  // Tunables (set from YAML substitutions at boot).
  float ratio{2.0f};        // fast level must exceed baseline * ratio (2.0 = +6 dB)
  float floor{0.004f};      // ...and this absolute level (~ -48 dBFS), so silence never triggers
  float hold_ms{120.0f};    // must stay loud this long (ignores single clicks/pops)
  float sample_rate{16000.0f};

  // Time constants (ms).
  float fast_tau_ms{150.0f};
  float baseline_rise_tau_ms{10000.0f};  // ambient creeping up slowly
  float baseline_fall_tau_ms{2000.0f};   // ambient dropping quickly
  float baseline_loud_tau_ms{60000.0f};  // while "loud", baseline barely moves

  // Feed one block of little-endian signed 16-bit mono PCM.
  // `armed` must be false while the fish is talking / cooling down, so it never
  // reacts to its own voice. Returns true when the room just got too loud.
  bool feed(const uint8_t *bytes, size_t len, bool armed) {
    const size_t n = len / sizeof(int16_t);
    if (n == 0) return false;

    // Block RMS with the DC offset removed (the INMP441 has a sizeable one).
    double sum = 0.0;
    for (size_t i = 0; i < n; i++) sum += read_sample(bytes, i);
    const double mean = sum / static_cast<double>(n);
    double sumsq = 0.0;
    for (size_t i = 0; i < n; i++) {
      const double d = read_sample(bytes, i) - mean;
      sumsq += d * d;
    }
    const float rms = static_cast<float>(std::sqrt(sumsq / static_cast<double>(n)) / 32768.0);
    const float dt_ms = 1000.0f * static_cast<float>(n) / sample_rate;

    if (!initialised_) {
      baseline_ = std::max(rms, MIN_BASELINE);
      fast_ = rms;
      initialised_ = true;
    }

    if (!armed) {
      // Freeze. Resume from the baseline so we don't instantly re-trigger.
      fast_ = baseline_;
      above_ms_ = 0.0f;
      return false;
    }

    fast_ += alpha(dt_ms, fast_tau_ms) * (rms - fast_);

    const float threshold = std::max(baseline_ * ratio, floor);
    const bool loud = fast_ > threshold;

    const float base_tau = loud ? baseline_loud_tau_ms : (rms < baseline_ ? baseline_fall_tau_ms : baseline_rise_tau_ms);
    baseline_ += alpha(dt_ms, base_tau) * (rms - baseline_);
    baseline_ = std::max(baseline_, MIN_BASELINE);

    above_ms_ = loud ? above_ms_ + dt_ms : 0.0f;
    if (above_ms_ >= hold_ms) {
      above_ms_ = 0.0f;
      trigger_rms_ = fast_;
      return true;
    }
    return false;
  }

  float baseline() const { return baseline_; }
  float fast() const { return fast_; }
  float trigger_rms() const { return trigger_rms_; }  // level that caused the last trigger

  static float to_dbfs(float level) { return 20.0f * std::log10(std::max(level, 1e-6f)); }

 private:
  static constexpr float MIN_BASELINE = 0.0005f;

  static float alpha(float dt_ms, float tau_ms) { return 1.0f - std::exp(-dt_ms / tau_ms); }

  static double read_sample(const uint8_t *bytes, size_t i) {
    int16_t v;
    std::memcpy(&v, bytes + i * sizeof(int16_t), sizeof(v));  // alignment-safe
    return static_cast<double>(v);
  }

  bool initialised_{false};
  float baseline_{MIN_BASELINE};
  float fast_{0.0f};
  float above_ms_{0.0f};
  float trigger_rms_{0.0f};
};

// ---------------------------------------------------------------------------
// PhrasePlayer: picks a phrase and hands it out in small chunks so the speaker
// ring buffer (smaller than a phrase) is never overrun. Non-blocking.
// ---------------------------------------------------------------------------
class PhrasePlayer {
 public:
  PhrasePlayer(const Phrase *bank, size_t count) : bank_(bank), count_(count) {}

  size_t count() const { return count_; }

  // Choose a random phrase, never the same one twice in a row.
  size_t pick(uint32_t random) {
    if (count_ == 0) return 0;
    size_t idx = random % count_;
    if (count_ > 1 && idx == last_) idx = (idx + 1) % count_;
    last_ = idx;
    return idx;
  }

  void start(size_t idx) {
    if (idx >= count_) return;
    current_ = &bank_[idx];
    offset_bytes_ = 0;
    active_ = true;
  }

  bool active() const { return active_; }
  const Phrase *current() const { return current_; }

  uint32_t duration_ms() const {
    return current_ ? static_cast<uint32_t>((static_cast<uint64_t>(current_->samples) * 1000ULL) / PHRASE_SAMPLE_RATE) : 0;
  }

  // Next piece of audio to write, or nullptr / *len == 0 when everything has been queued.
  const uint8_t *next_chunk(size_t max_bytes, size_t *len) const {
    *len = 0;
    if (!active_ || current_ == nullptr) return nullptr;
    const size_t total = static_cast<size_t>(current_->samples) * sizeof(int16_t);
    if (offset_bytes_ >= total) return nullptr;
    *len = std::min(max_bytes & ~static_cast<size_t>(1), total - offset_bytes_);  // keep sample-aligned
    return reinterpret_cast<const uint8_t *>(current_->pcm) + offset_bytes_;
  }

  // Call with the number of bytes the speaker actually accepted.
  void advance(size_t bytes_written) { offset_bytes_ += bytes_written; }

  // Stop (finished, or giving up after a timeout).
  void finish() {
    active_ = false;
    offset_bytes_ = 0;
  }

 private:
  const Phrase *bank_;
  size_t count_;
  const Phrase *current_{nullptr};
  size_t offset_bytes_{0};
  size_t last_{static_cast<size_t>(-1)};
  bool active_{false};
};

// The one detector used by the firmware.
inline LoudnessDetector detector;

}  // namespace angy_fish
