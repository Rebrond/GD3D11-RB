// Selftest of UnionAniTexFix (included by plugin_g2a.cpp when ANITEXFIX_SELFTEST is defined).
// Runs the ORIGINAL machine code of zCTexture::GetAniTexture (kGetAniTextureCode, the same
// bytes the plugin requires in the game) on fake textures and compares every result with
// get_ani_texture(). Chains are changed between rounds the way the engine does it, each change
// followed by invalidate() like the plugin's hooks.
#include <cstdlib>
#include <random>
#include <vector>

namespace {
struct FakeTexture {
  std::uint8_t bytes[0x90];
};

using OriginalFn = void*(__fastcall*)(void*);

void** next_of(FakeTexture* t) { return reinterpret_cast<void**>(t->bytes + kOffNextFrame); }
int* act_of(FakeTexture* t) { return reinterpret_cast<int*>(t->bytes + kOffActAniFrame); }
int* num_of(FakeTexture* t) { return reinterpret_cast<int*>(t->bytes + kOffAniFrames); }
}  // namespace

int main() {
  void* code = VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
  if (!code) return 2;
  std::memcpy(code, kGetAniTextureCode, sizeof(kGetAniTextureCode));
  FlushInstructionCache(GetCurrentProcess(), code, 4096);
  const OriginalFn original = reinterpret_cast<OriginalFn>(code);

  std::mt19937 rng(12345);
  const unsigned kTextures = 3000;
  std::vector<FakeTexture> tex(kTextures);
  unsigned long long compared = 0, failures = 0;
  int longest = 0;

  auto relink = [&] {
    for (auto& t : tex) {
      std::memset(t.bytes, 0, sizeof(t.bytes));
      t.bytes[kOffFlags] = static_cast<std::uint8_t>((rng() % 8 != 0 ? 2 : 0) | (rng() & 1));
    }
    // three independent chain sets; some long (up to 2500), most short
    for (int ch = 0; ch < 3; ++ch) {
      unsigned i = 0;
      while (i + 1 < kTextures) {
        unsigned len = (rng() % 20 == 0) ? 1 + rng() % 2500 : 1 + rng() % 12;
        for (unsigned k = 0; k + 1 < len && i + 1 < kTextures; ++k, ++i) next_of(&tex[i])[ch] = &tex[i + 1];
        ++i;  // chain end: next stays null
      }
    }
  };
  auto set_indices = [&](FakeTexture& t) {
    for (int ch = 0; ch < 3; ++ch) {
      const unsigned kind = rng() % 16;
      int a;
      if (kind == 0) a = -static_cast<int>(rng() % 5);            // zero / negative
      else if (kind == 1) a = 3000 + static_cast<int>(rng() % 5000);  // beyond any chain
      else if (kind < 6) a = static_cast<int>(rng() % 2600);
      else a = static_cast<int>(rng() % 9);
      act_of(&t)[ch] = a;
      const unsigned nk = rng() % 10;
      num_of(&t)[ch] = nk == 0 ? 0 : (nk == 1 ? -1 : 1 + static_cast<int>(rng() % 3000));
    }
  };

  for (int round = 0; round < 12; ++round) {
    relink();
    invalidate();  // like the hooks after the engine changed chains
    fix_on.store(round != 5);  // one round with the fix switched off (original walk path)
    verify_mode = (round == 7);
    for (unsigned n = 0; n < 400000; ++n) {
      // few bases with few index sets, so that remembered results are really reused
      FakeTexture& t = tex[(rng() % 64) * 40 % kTextures];
      if (rng() % 4 == 0) set_indices(t);
      if (n % 50000 == 49999) {  // the engine appends to a chain: AddAniTex + hook
        FakeTexture& a = tex[rng() % kTextures];
        FakeTexture& b = tex[rng() % kTextures];
        const int ch = static_cast<int>(rng() % 3);
        if (&a != &b && !next_of(&a)[ch]) {
          // only link if it cannot create a cycle: b must not reach a
          bool cycle = false;
          for (void* p = &b; p; p = next_of(static_cast<FakeTexture*>(p))[ch])
            if (p == &a) { cycle = true; break; }
          if (!cycle) next_of(&a)[ch] = &b;
        }
        invalidate();
      }
      void* expected = original(&t);
      void* got = get_ani_texture(&t);
      ++compared;
      if (expected != got) {
        if (++failures <= 10)
          std::printf("MISMATCH round %d: act %d/%d/%d num %d/%d/%d\n", round, act_of(&t)[0], act_of(&t)[1], act_of(&t)[2],
                      num_of(&t)[0], num_of(&t)[1], num_of(&t)[2]);
      }
    }
  }
  // Mutation window: a writer (engine function) has started (mutation_begin) but not finished.
  // Chains change in the middle; lookups in that window must not use or fill the table.
  unsigned long long window_compared = 0, window_failures = 0, stale_seen = 0;
  fix_on.store(true);
  verify_mode = false;
  for (int round = 0; round < 200; ++round) {
    relink();
    invalidate();
    FakeTexture& t = tex[(rng() % 64) * 40 % kTextures];
    t.bytes[kOffFlags] |= 2;
    for (int ch = 0; ch < 3; ++ch) { act_of(&t)[ch] = 5 + static_cast<int>(rng() % 30); num_of(&t)[ch] = 100; }
    void* before = get_ani_texture(&t);          // remembered now (if the chain is long enough)
    if (get_ani_texture(&t) != original(&t)) ++window_failures;
    mutation_begin();                            // writer enters
    const unsigned long long hits_before = counters.hits, lookups_before = counters.lookups;
    for (int k = 0; k < 20; ++k) {               // lookups before the writer's change: must not be remembered
      ++window_compared;
      if (get_ani_texture(&t) != original(&t)) ++window_failures;
    }
    for (int ch = 0; ch < 3; ++ch) next_of(&t)[ch] = nullptr;  // the writer cuts the chains at the base
    for (int k = 0; k < 20; ++k) {               // lookups after the change, writer still inside
      ++window_compared;
      void* got = get_ani_texture(&t);
      if (got != original(&t)) ++window_failures;
      if (got == before && before != &t) ++stale_seen;
    }
    if (counters.hits != hits_before || counters.lookups != lookups_before) ++window_failures;  // table was used
    mutation_end(true);                          // writer leaves
    for (int k = 0; k < 5; ++k) {
      ++window_compared;
      if (get_ani_texture(&t) != original(&t)) ++window_failures;
    }
  }
  std::printf("mutation window: compared %llu, failures %llu, stale results %llu, active writers left %d\n", window_compared,
              window_failures, stale_seen, mutations_active.load());
  failures += window_failures + stale_seen + (mutations_active.load() != 0 ? 1 : 0);
  longest = counters.longest;
  std::printf("compared %llu, failures %llu; long lookups %llu, remembered %llu, steps saved %llu, longest %d, resets %llu, "
              "verify %llu mismatches %llu\n",
              compared, failures, counters.lookups, counters.hits, counters.steps_saved, longest, counters.resets,
              counters.verify, counters.mismatches);
  const bool ok = failures == 0 && counters.mismatches == 0 && counters.hits > 100000 && longest > 1000;
  std::printf(ok ? "SELFTEST PASSED\n" : "SELFTEST FAILED\n");
  return ok ? 0 : 1;
}
