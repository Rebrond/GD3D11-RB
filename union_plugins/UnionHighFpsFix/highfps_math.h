// Pure logic of UnionHighFpsFix (no engine access), shared by the plugin and selftest.cpp.
#pragma once
#include <cmath>

namespace highfps {
// The engine damps velocity in deep water by 0.8 every frame. The mod is tuned at 60 fps
// (FPS_Limit=61), so 0.8 per 1/60 s is the reference: factor = 0.8^(dt / 16.667 ms).
constexpr double kWaterPerFrame = 0.8;
constexpr double kReferenceFrameMs = 1000.0 / 60.0;

inline float water_factor(float frame_ms) {
  if (!(frame_ms > 0.0f)) return 1.0f;            // 0 ms frame or NaN: no time passed, no damping
  if (frame_ms > 100.0f) frame_ms = 100.0f;       // engine clamps frames to 100 ms anyway
  return static_cast<float>(std::pow(kWaterPerFrame, frame_ms / kReferenceFrameMs));
}

// Cutscene frame cap: how long to wait so that a frame lasts at least 1000/limit_fps ms.
inline double cap_wait_ms(double elapsed_ms, int limit_fps) {
  if (limit_fps <= 0 || !(elapsed_ms >= 0)) return 0.0;
  const double wait = 1000.0 / limit_fps - elapsed_ms;
  return wait > 0 ? wait : 0.0;
}

// Whether to cap now. Gothic II plays cutscene cameras in ordinary dialogues too, so during a dialogue
// the engine camera alone does not count (unless cap_in_dialogs); the mod's own cutscene variables
// (Kroniki ISINCAMERA, Q306_FUNERAL_HACKCAMERASYSTEM) mark a real cutscene, also one with a dialogue.
inline bool cutscene_cap(bool engine_camera, bool mod_camera, bool dialog, bool cap_in_dialogs) {
  return mod_camera || (engine_camera && (cap_in_dialogs || !dialog));
}

// zCModel keeps the root-motion velocity of its last 8 frames and zCModel::GetVelocityRing returns
// their plain mean. That is 133 ms at 60 fps but only 32 ms at 250 fps, so jumps, falls and slides
// start with an almost instantaneous velocity (e.g. the upward peak of a jump-up). This history
// keeps velocity samples with their frame time and averages over a fixed time window instead.
class VelocityHistory {
 public:
  static constexpr int kCapacity = 256;  // window up to 250 ms even at 1000 fps (1 ms frames)
  static constexpr float kMaxWindowMs = 250.0f;

  void clear() { count_ = 0; }
  int count() const { return count_; }

  void push(const float v[3], float dt_ms) {
    head_ = (head_ + 1) % kCapacity;
    for (int i = 0; i < 3; ++i) samples_[head_].v[i] = v[i];
    samples_[head_].dt = dt_ms > 0.0f ? dt_ms : 0.0f;  // 0 ms frames carry no weight
    if (count_ < kCapacity) ++count_;
  }

  // k = 0 is the newest sample; nullptr when there are fewer than k + 1 samples.
  const float* newest(int k) const {
    if (k < 0 || k >= count_) return nullptr;
    return samples_[(head_ - k + kCapacity) % kCapacity].v;
  }

  // Time-weighted mean of the newest samples covering window_ms (the oldest one partially).
  // While the history is younger than the window (started after a reset), the missing time counts
  // as zero velocity, like the engine's zero-filled ring. Returns false only for an empty history.
  bool average(float window_ms, float out[3]) const {
    if (count_ == 0) return false;
    double sum[3] = {0, 0, 0}, weight = 0;
    for (int n = 0, i = head_; n < count_ && weight < window_ms; ++n, i = (i + kCapacity - 1) % kCapacity) {
      double w = samples_[i].dt;
      if (weight + w > window_ms) w = window_ms - weight;
      for (int k = 0; k < 3; ++k) sum[k] += samples_[i].v[k] * w;
      weight += w;
    }
    const double divisor = count_ < kCapacity ? window_ms : weight;  // full buffer: real data only
    if (!(divisor > 0)) return false;
    for (int k = 0; k < 3; ++k) out[k] = static_cast<float>(sum[k] / divisor);
    return true;
  }

 private:
  struct Sample { float v[3]; float dt; };
  Sample samples_[kCapacity]{};
  int head_ = kCapacity - 1;
  int count_ = 0;
};
}  // namespace highfps
