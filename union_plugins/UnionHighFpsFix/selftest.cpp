// Selftest of the pure logic (highfps_math.h). Exit code 0 = all checks passed.
#include <cmath>
#include <cstdio>
#include <initializer_list>

#include "highfps_math.h"

static int failures = 0;
static void check(bool ok, const char* what) {
  std::printf("%s %s\n", ok ? "OK  " : "FAIL", what);
  if (!ok) ++failures;
}

// Velocity left after one second of water damping when every frame lasts frame_ms.
static double after_one_second(float frame_ms) {
  const int frames = static_cast<int>(std::lround(1000.0 / frame_ms));
  double v = 1.0;
  for (int i = 0; i < frames; ++i) v *= highfps::water_factor(frame_ms);
  return v;
}

int main() {
  using highfps::water_factor;
  check(std::fabs(water_factor(1000.0f / 60.0f) - 0.8f) < 1e-5f, "60 fps frame gives the original 0.8");
  check(water_factor(0.0f) == 1.0f, "0 ms frame does not damp");
  check(water_factor(NAN) == 1.0f, "NaN frame does not damp");
  check(water_factor(-5.0f) == 1.0f, "negative frame does not damp");
  check(water_factor(250.0f) == water_factor(100.0f), "frames above 100 ms clamp like the engine");
  check(water_factor(7.0f) > water_factor(16.0f), "shorter frame damps less");
  const double ref = after_one_second(1000.0f / 60.0f);
  for (float fps : {30.0f, 144.0f, 240.0f, 500.0f}) {
    char name[96];
    std::snprintf(name, sizeof name, "one second at %.0f fps damps like at 60 fps", fps);
    check(std::fabs(after_one_second(1000.0f / fps) - ref) < 0.01 * ref, name);
  }
  // --- cutscene cap ---
  check(std::fabs(highfps::cap_wait_ms(4.0, 60) - (1000.0 / 60 - 4.0)) < 1e-9, "cap: 4 ms frame waits up to 16.67 ms");
  check(highfps::cap_wait_ms(20.0, 60) == 0.0, "cap: slow frame does not wait");
  check(highfps::cap_wait_ms(4.0, 0) == 0.0, "cap: limit 0 = off");
  check(highfps::cap_wait_ms(-1.0, 60) == 0.0 && highfps::cap_wait_ms(NAN, 60) == 0.0, "cap: bad elapsed does not wait");
  using highfps::cutscene_cap;  // (engine camera, mod camera, dialog, cap in dialogs)
  check(cutscene_cap(true, false, false, false), "cap: engine cutscene camera outside a dialogue");
  check(!cutscene_cap(true, false, true, false), "cap: ordinary dialogue camera stays uncapped");
  check(cutscene_cap(true, false, true, true), "cap: CutsceneFpsLimitInDialogs=1 caps dialogues");
  check(cutscene_cap(false, true, true, false), "cap: mod cutscene (ISINCAMERA) with a dialogue is capped");
  check(cutscene_cap(true, true, true, false), "cap: mod cutscene + engine camera in a dialogue is capped");
  check(cutscene_cap(false, true, false, false), "cap: mod cutscene alone is capped");
  check(!cutscene_cap(false, false, true, true) && !cutscene_cap(false, false, false, false), "cap: no camera, no cap");
  // --- velocity window ---
  using highfps::VelocityHistory;
  const float window = 8 * 1000.0f / 60.0f;
  {
    VelocityHistory h;
    float out[3] = {7, 7, 7};
    check(!h.average(window, out) && out[0] == 7, "empty history: no result, output untouched");
    const float zero[3] = {100, 0, 0};
    h.push(zero, 0.0f);
    check(h.average(window, out) && out[0] == 0.0f, "only 0 ms samples: zero (missing time counts as standing)");
  }
  {
    VelocityHistory h;  // 60 fps: exactly the engine's 8-sample mean
    double mean = 0;
    for (int i = 0; i < 12; ++i) {
      const float v[3] = {static_cast<float>(i * 10), 0, 0};
      h.push(v, 1000.0f / 60.0f);
      if (i >= 4) mean += v[0] / 8.0;
    }
    float out[3];
    check(h.average(window, out) && std::fabs(out[0] - mean) < 1e-3, "60 fps: equals mean of last 8 samples");
  }
  {
    // Jump-up: vertical speed rises linearly 0 -> 600 over 0.3 s. The engine's 8-frame mean depends
    // on fps; the time window must give (nearly) the same value at 60 and 250 fps.
    auto at_fps = [&](float fps, bool engine_mean) {
      VelocityHistory h;
      const float dt = 1000.0f / fps;
      const int frames = static_cast<int>(300.0f / dt);
      double last8 = 0;
      for (int i = 0; i < frames; ++i) {
        const float v[3] = {0, 2.0f * (i + 1) * dt, 0};
        h.push(v, dt);
        if (i >= frames - 8) last8 += v[1] / 8.0;
      }
      float out[3];
      h.average(window, out);
      return engine_mean ? last8 : static_cast<double>(out[1]);
    };
    const double slow = at_fps(60, false), fast = at_fps(250, false);
    check(std::fabs(fast - slow) < 0.05 * slow, "jump-up: 250 fps window average matches 60 fps");
    check(at_fps(250, true) > 1.1 * slow, "jump-up: engine 8-frame mean at 250 fps is clearly higher (the bug)");
  }
  {
    VelocityHistory h;  // oldest sample counted only partially
    const float a[3] = {0, 0, 0}, b[3] = {90, 0, 0};
    h.push(a, 100.0f);
    h.push(b, 90.0f);
    float out[3];
    check(h.average(100.0f, out) && std::fabs(out[0] - 81.0f) < 1e-3, "partial oldest sample (90*90+0*10)/100");
  }
  {
    // After a reset the engine ring is zero-filled: first sample 600 at 60 fps gives 600/8 = 75.
    VelocityHistory h;
    const float v[3] = {600, 0, 0};
    h.push(v, 1000.0f / 60.0f);
    float out[3];
    check(h.average(window, out) && std::fabs(out[0] - 75.0f) < 1e-3, "after reset at 60 fps: like the zeroed engine ring");
    VelocityHistory g;  // same first 16.7 ms of motion at 250 fps: same 75
    for (int i = 0; i < 4; ++i) g.push(v, 1000.0f / 240.0f);
    check(g.average(window, out) && std::fabs(out[0] - 75.0f) < 1e-3, "after reset at 240 fps: same build-up as at 60 fps");
  }
  {
    VelocityHistory h;  // the maximum window is fully covered even with 1 ms frames
    for (int i = 0; i < 300; ++i) {
      const float v[3] = {i < 50 ? 0.0f : 100.0f, 0, 0};
      h.push(v, 1.0f);
    }
    float out[3];
    check(h.average(VelocityHistory::kMaxWindowMs, out) && std::fabs(out[0] - 100.0f) < 1e-3,
          "250 ms window at 1000 fps uses only real samples");
    check(h.newest(0) && h.newest(0)[0] == 100.0f && !h.newest(VelocityHistory::kCapacity), "newest() indexing");
  }
  {
    VelocityHistory h;  // overflow keeps the newest samples
    for (int i = 0; i < 600; ++i) {
      const float v[3] = {static_cast<float>(i), 0, 0};
      h.push(v, 1.0f);
    }
    float out[3];
    check(h.count() == VelocityHistory::kCapacity, "history capped at capacity");
    check(h.average(10.0f, out) && std::fabs(out[0] - 594.5f) < 1e-3, "after overflow: mean of newest 10");
  }
  std::printf(failures ? "%d FAILED\n" : "all passed\n", failures);
  return failures ? 1 : 0;
}
