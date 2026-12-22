// Selftest for UnionWaynetFix: the grid + "original on candidates" answer must equal
// the original GetNearestWaypoint over the whole list. The original code (0x8D bytes
// at 0x7AD660) is read from Gothic2.exe and run from an executable buffer.
// Usage: selftest.exe <Gothic2.exe>
#define WAYNETFIX_SELFTEST
#include "../plugin_g2a.cpp"

#include <float.h>
#include <cstdlib>
#include <random>

// Allocation failure injection: the n-th allocation after arming throws std::bad_alloc.
static long alloc_countdown = -1;
void* operator new(std::size_t size) {
  if (alloc_countdown >= 0 && alloc_countdown-- == 0) throw std::bad_alloc();
  if (void* p = std::malloc(size ? size : 1)) return p;
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }

namespace {
constexpr std::uint32_t kFuncRva = 0x7AD660 - 0x400000;
constexpr std::size_t kFuncSize = 0x8D;
NearestFn original = nullptr;
int failures = 0;

// Reads the original function from the exe file. Every header and section access is
// bounds-checked, and the copied bytes must equal kNearestBody (the exact bytes the
// plugin requires in memory), so the test runs the implementation the plugin accepts.
const char* load_original(const char* exe) {
  FILE* f = nullptr;
  if (fopen_s(&f, exe, "rb") || !f) return "cannot open the exe";
  std::vector<std::uint8_t> file;
  std::uint8_t buf[65536];
  for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), f)) > 0;) file.insert(file.end(), buf, buf + n);
  std::fclose(f);
  const std::size_t size = file.size();
  if (size < sizeof(IMAGE_DOS_HEADER)) return "file too small";
  IMAGE_DOS_HEADER dos;
  std::memcpy(&dos, file.data(), sizeof(dos));
  if (dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew <= 0) return "no DOS header";
  const std::size_t nt_at = static_cast<std::size_t>(dos.e_lfanew);
  if (nt_at > size || size - nt_at < sizeof(IMAGE_NT_HEADERS32)) return "NT headers out of the file";
  IMAGE_NT_HEADERS32 nt;
  std::memcpy(&nt, file.data() + nt_at, sizeof(nt));
  if (nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
      nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC)
    return "not a 32-bit PE";
  const std::size_t sections_at =
      nt_at + offsetof(IMAGE_NT_HEADERS32, OptionalHeader) + nt.FileHeader.SizeOfOptionalHeader;
  const std::size_t count = nt.FileHeader.NumberOfSections;
  if (sections_at > size || (size - sections_at) / sizeof(IMAGE_SECTION_HEADER) < count)
    return "section table out of the file";
  for (std::size_t i = 0; i < count; ++i) {
    IMAGE_SECTION_HEADER sec;
    std::memcpy(&sec, file.data() + sections_at + i * sizeof(sec), sizeof(sec));
    const std::uint64_t va = sec.VirtualAddress, raw_size = sec.SizeOfRawData, raw_at = sec.PointerToRawData;
    if (kFuncRva < va || std::uint64_t{kFuncRva} + kFuncSize > va + raw_size) continue;
    const std::uint64_t at = raw_at + (kFuncRva - va);
    if (at > size || size - at < kFuncSize) return "function bytes out of the file";
    if (std::memcmp(file.data() + at, kNearestBody, kFuncSize) != 0)
      return "GetNearestWaypoint differs from the bytes the plugin requires";
    auto* code = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!code) return "VirtualAlloc failed";
    std::memcpy(code, file.data() + at, kFuncSize);
    original = reinterpret_cast<NearestFn>(code);
    return nullptr;
  }
  return "function not in any section";
}

struct World {
  std::vector<std::vector<std::uint8_t>> wps;  // waypoint objects, pos at +0x44
  std::vector<WpNode> nodes;
  std::uint8_t net[kNetFirstNode + 4] = {};

  void add(float x, float y, float z) {
    std::vector<std::uint8_t> wp(0x80, 0);
    std::memcpy(wp.data() + kWpPos, &x, 4);
    std::memcpy(wp.data() + kWpPos + 4, &y, 4);
    std::memcpy(wp.data() + kWpPos + 8, &z, 4);
    wps.push_back(std::move(wp));
  }
  void move(std::size_t i, float x, float y, float z) {
    std::memcpy(wps[i].data() + kWpPos, &x, 4);
    std::memcpy(wps[i].data() + kWpPos + 4, &y, 4);
    std::memcpy(wps[i].data() + kWpPos + 8, &z, 4);
  }
  void link() {
    nodes.resize(wps.size());
    for (std::size_t i = 0; i < wps.size(); ++i)
      nodes[i] = {nullptr, wps[i].data(), i + 1 < wps.size() ? &nodes[i + 1] : nullptr};
    WpNode* first = nodes.empty() ? nullptr : &nodes[0];
    std::memcpy(net + kNetFirstNode, &first, 4);
  }
  const WpNode* first() const {
    WpNode* f;
    std::memcpy(&f, net + kNetFirstNode, 4);
    return f;
  }
};

// Compares one query; returns false on a mismatch. Fallbacks (non-ok) are counted, not failures.
std::uint64_t compared = 0, fallbacks = 0;
bool check(const World& w, const Grid& g, const float* p, const char* what) {
  void* expected = original(const_cast<std::uint8_t*>(w.net), p);
  std::vector<const Entry*> cands;
  std::uint32_t cells = 0;
  const Query q = g.candidates(p, cands, cells);
  if (q != Query::kOk) { ++fallbacks; return true; }
  void* got = pick_with_original(original, cands, p);
  ++compared;
  if (got != expected) {
    if (++failures <= 20)
      std::printf("FAIL %s: pos (%.9g %.9g %.9g) expected %p got %p (%zu candidates)\n", what, p[0], p[1], p[2],
                  expected, got, cands.size());
    return false;
  }
  return true;
}

void run_queries(const World& w, const Grid& g, std::mt19937& rng, int count, float range, const char* what) {
  std::uniform_real_distribution<float> d(-range, range), dy(-3000.f, 3000.f);
  for (int i = 0; i < count; ++i) {
    const float p[3] = {d(rng), dy(rng), d(rng)};
    check(w, g, p, what);
  }
}

// ---- hook engine test functions (fixed prologues of >= 5 bytes, no branches in them) ----
extern "C" __declspec(naked) int __stdcall t_ret4(int) {  // a + 1, ret 4
  __asm { push ebp
          mov ebp, esp
          mov eax, [ebp + 8]
          add eax, 1
          pop ebp
          ret 4 }
}
extern "C" __declspec(naked) int __stdcall t_ret8(int, int) {  // a + b, ret 8
  __asm { push ebp
          mov ebp, esp
          mov eax, [ebp + 8]
          add eax, [ebp + 12]
          pop ebp
          ret 8 }
}
extern "C" __declspec(naked) int __cdecl t_ret0(int) {  // 3a, plain ret
  __asm { push ebp
          mov ebp, esp
          mov eax, [ebp + 8]
          imul eax, eax, 3
          pop ebp
          ret }
}
extern "C" __declspec(naked) int __stdcall t_nest(int) {  // t_ret8(t_ret4(a), 10) = a + 11
  __asm { push ebp
          mov ebp, esp
          push dword ptr [ebp + 8]
          call t_ret4
          push 10
          push eax
          call t_ret8
          pop ebp
          ret 4 }
}
extern "C" __declspec(naked) int __stdcall t_tail(int) {  // tail-jumps into t_ret4: a + 1
  __asm { mov eax, eax
          mov ecx, ecx
          nop
          jmp t_ret4 }
}
extern "C" __declspec(naked) float __stdcall t_float(float) {  // 2x in st0
  __asm { push ebp
          mov ebp, esp
          fld dword ptr [ebp + 8]
          fadd st, st
          pop ebp
          ret 4 }
}
extern "C" __declspec(naked) int __fastcall t_this(void*, int) {  // ecx + edx (thiscall/fastcall registers kept)
  __asm { mov eax, ecx
          mov eax, eax
          add eax, edx
          ret }
}
extern "C" __declspec(naked) void __stdcall t_fault(int) {  // access violation inside a hooked call
  __asm { push ebp
          mov ebp, esp
          xor eax, eax
          mov [eax], eax
          pop ebp
          ret 4 }
}

extern "C" __declspec(naked) int __stdcall t_chain(int) {  // 5a, ret 4
  __asm { push ebp
          mov ebp, esp
          mov eax, [ebp + 8]
          imul eax, eax, 5
          pop ebp
          ret 4 }
}

std::uintptr_t real_address(const void* f);
std::uint8_t chain_saved[5];  // t_chain's original first bytes (the "KmLib" copy)
std::uintptr_t chain_at = 0;  // resolved once, before the foreign jmp exists
int foreign_calls = 0;

void foreign_hook_t_chain();
// Like KmLib.dll's detours: copy the saved bytes back, call the target, re-hook.
int __stdcall foreign_detour(int a) {
  ++foreign_calls;
  const std::uintptr_t at = chain_at;
  std::memcpy(reinterpret_cast<void*>(at), chain_saved, 5);
  FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), 5);
  const int r = reinterpret_cast<int(__stdcall*)(int)>(at)(a) + 100;
  foreign_hook_t_chain();
  return r;
}

void foreign_hook_t_chain() {
  const std::uintptr_t at = chain_at;
  auto* p = reinterpret_cast<std::uint8_t*>(at);
  p[0] = 0xE9;
  const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(&foreign_detour) - (at + 5));
  std::memcpy(p + 1, &rel, 4);
  FlushInstructionCache(GetCurrentProcess(), p, 5);
}

std::uintptr_t real_address(const void* f) {
  auto p = reinterpret_cast<std::uintptr_t>(f);
  if (*reinterpret_cast<const std::uint8_t*>(p) == 0xE9)  // incremental-link thunk
    p += 5 + *reinterpret_cast<const std::int32_t*>(p + 1);
  return p;
}

// Calls fn(arg) through stdcall and checks esp is restored exactly.
int call_checked(const void* fn, int arg, int args, bool& esp_ok) {
  int result = 0, before = 0, after = 0;
  __asm {
    mov before, esp
    mov eax, args
    cmp eax, 2
    jne one
    push 10
  one:
    push arg
    call fn
    mov result, eax
    mov ecx, args
    cmp ecx, 0   // cdecl variant: caller pops
    jne done
    add esp, 4
  done:
    mov after, esp
  }
  esp_ok = before == after;
  return result;
}

void test_engine() {
  static Site sites[8];
  struct Fn { const void* f; std::uint8_t len; const char* name; };
  const Fn fns[] = {{reinterpret_cast<const void*>(&t_ret4), 6, "t_ret4"},
                    {reinterpret_cast<const void*>(&t_ret8), 6, "t_ret8"},
                    {reinterpret_cast<const void*>(&t_ret0), 6, "t_ret0"},
                    {reinterpret_cast<const void*>(&t_nest), 6, "t_nest"},
                    {reinterpret_cast<const void*>(&t_tail), 5, "t_tail"},
                    {reinterpret_cast<const void*>(&t_float), 6, "t_float"},
                    {reinterpret_cast<const void*>(&t_fault), 5, "t_fault"},
                    {reinterpret_cast<const void*>(&t_chain), 6, "t_chain"}};
  for (int i = 0; i < 8; ++i) {
    sites[i].at = real_address(fns[i].f);
    sites[i].len = fns[i].len;
    std::memcpy(sites[i].bytes, reinterpret_cast<const void*>(sites[i].at), fns[i].len);
    sites[i].name = fns[i].name;
    sites[i].filter = Filter::kAll;
  }
  main_thread = GetCurrentThreadId();
  auto fail = [](const char* what) { ++failures; std::printf("FAIL engine: %s\n", what); };
  // The foreign detour goes in first (KmLib loads before this plugin); its page stays writable.
  {
    DWORD old = 0;
    chain_at = sites[7].at;  // real_address() resolved before any patch
    VirtualProtect(reinterpret_cast<void*>(sites[7].at), 16, PAGE_EXECUTE_READWRITE, &old);
    std::memcpy(chain_saved, reinterpret_cast<const void*>(sites[7].at), 5);
    foreign_hook_t_chain();
    if (t_chain(2) != 110 || foreign_calls != 1) fail("foreign detour setup");
  }
  if (!code_area_begin()) return fail("code area");
  if (const char* bad = engine_prepare(sites, 8)) return fail(bad);
  if (!site_state[7].chained || site_state[7].write_len != 5) fail("t_chain not chained");
  if (!code_area_end() || !engine_activate()) return fail("activate");

  bool ok = false;
  if (call_checked(reinterpret_cast<const void*>(&t_ret4), 41, 1, ok) != 42 || !ok) fail("ret 4");
  if (call_checked(reinterpret_cast<const void*>(&t_ret8), 5, 2, ok) != 15 || !ok) fail("ret 8");
  if (call_checked(reinterpret_cast<const void*>(&t_ret0), 7, 0, ok) != 21 || !ok) fail("plain ret");
  if (call_checked(reinterpret_cast<const void*>(&t_nest), 1, 1, ok) != 12 || !ok) fail("nested");
  if (call_checked(reinterpret_cast<const void*>(&t_tail), 9, 1, ok) != 10 || !ok) fail("tail call");
  if (t_float(1.25f) != 2.5f) fail("x87 return value");
  // Chained site: our hook -> foreign detour (unhook, original, re-hook) -> our jump restored.
  for (int i = 1; i <= 3; ++i) {
    if (call_checked(reinterpret_cast<const void*>(&t_chain), 4, 1, ok) != 120 || !ok) fail("chained result");
    if (site_hits[7] != static_cast<std::uint64_t>(i)) fail("chained call not tracked");
    if (site_state[7].repatched != static_cast<std::uint64_t>(i)) fail("our jump not restored after re-hook");
  }
  if (foreign_calls != 4) fail("foreign detour not called through the chain");
  if (frame_count != 0 || mutating != 0) fail("frames left after normal returns");
  if (site_hits[0] != 3 || site_hits[1] != 2 || site_hits[3] != 1 || site_hits[4] != 1) fail("hit counts");
  if (tracking_lost) fail("tracking lost without a reason");
  // Recursion depth: nested calls up to near the frame limit.
  for (int i = 0; i < 100; ++i)
    if (t_nest(i) != i + 11) { fail("repeat"); break; }

  // Unwind: a fault inside a hooked call, caught outside, then a normal call.
  __try {
    t_fault(0);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
  }
  if (frame_count != 1) fail("faulted frame not recorded");
  if (t_nest(1) != 12) fail("call after unwind");
  // The faulted frame (depth 0) is still below; t_nest used depths 1.. and returned.
  if (frame_count != 1) fail("frames after unwind");
  // A later return at depth 0 cannot happen (that frame is gone); tracking stays usable,
  // but the plugin treats mutating > 0 as "mutation in progress" (fallback): safe side.
  if (mutating != 1) fail("mutating after unwind");
  std::printf("engine: hits ret4 %llu ret8 %llu nest %llu tail %llu chain %llu (restored %llu), frames %u, lost %d\n",
              site_hits[0], site_hits[1], site_hits[3], site_hits[4], site_hits[7], site_state[7].repatched,
              frame_count, tracking_lost ? 1 : 0);
}

Grid build(const World& w, double cell) {
  Grid g;
  char why[96];
  if (!g.build(w.first(), cell, why, sizeof(why))) {
    std::printf("build failed: %s\n", why);
    ++failures;
  }
  return g;
}
}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::printf("usage: selftest.exe <Gothic2.exe>\n");
    return 2;
  }
  if (const char* error = load_original(argv[1])) {
    std::printf("cannot use %s: %s\n", argv[1], error);
    return 2;
  }
  test_engine();
  std::mt19937 rng(12345);

  // 1. Random city-like waynet.
  World w;
  {
    std::uniform_real_distribution<float> d(-60000.f, 60000.f), dy(-2000.f, 2000.f);
    for (int i = 0; i < 5000; ++i) w.add(d(rng), dy(rng), d(rng));
    w.link();
    for (double cell : {500.0, 2000.0, 10000.0}) {
      Grid g = build(w, cell);
      run_queries(w, g, rng, 20000, 80000.f, "random");
    }
  }

  // 2. Ties: duplicate positions and points at equal Manhattan distance.
  {
    World t;
    for (int i = 0; i < 200; ++i) {
      const float base = static_cast<float>(i % 20) * 1000.f;
      t.add(base, 0.f, base);
      t.add(base, 0.f, base);          // exact duplicate (earlier must win)
      t.add(base + 100.f, 0.f, base);  // equal distance from (base+50, 0, base)
      t.add(base, 0.f, base + 100.f);
    }
    t.link();
    Grid g = build(t, 2000.0);
    for (int i = 0; i < 20; ++i) {
      const float base = static_cast<float>(i) * 1000.f;
      const float a[3] = {base + 50.f, 0.f, base}, b[3] = {base, 0.f, base}, c[3] = {base + 50.f, 0.f, base + 50.f};
      check(t, g, a, "tie");
      check(t, g, b, "duplicate");
      check(t, g, c, "tie3");
    }
    run_queries(t, g, rng, 5000, 25000.f, "tie-random");
  }

  // 3. Queries on cell boundaries.
  {
    Grid g = build(w, 2000.0);
    for (int i = -30; i <= 30; ++i)
      for (int k = -30; k <= 30; ++k) {
        const float p[3] = {i * 2000.f, 0.f, k * 2000.f};
        check(w, g, p, "boundary");
        const float q[3] = {std::nextafter(i * 2000.f, -1e9f), 0.f, std::nextafter(k * 2000.f, 1e9f)};
        check(w, g, q, "boundary-ulp");
      }
  }

  // 4. Large coordinates near the domain limit (rounding errors largest there).
  {
    World big;
    std::uniform_real_distribution<float> d(9.0e6f, 1.0e7f), s(-1.0f, 1.0f);
    for (int i = 0; i < 3000; ++i) big.add(d(rng) * (s(rng) < 0 ? -1.f : 1.f), d(rng) * 0.1f, d(rng));
    big.link();
    Grid g = build(big, 50000.0);
    std::uniform_real_distribution<float> q(-1.0e7f, 1.0e7f);
    for (int i = 0; i < 20000; ++i) {
      const float p[3] = {q(rng), q(rng) * 0.1f, q(rng)};
      check(big, g, p, "large");
    }
    // Near-ties at large magnitude: two waypoints differing by a few ulp.
    World nt;
    for (int i = 0; i < 500; ++i) {
      const float x = 9.5e6f + i * 37.f;
      nt.add(x, 0.f, 9.5e6f);
      nt.add(std::nextafter(x, 2e7f), 0.f, std::nextafter(9.5e6f, 0.f));
    }
    nt.link();
    Grid gn = build(nt, 2000.0);
    for (int i = 0; i < 500; ++i) {
      const float p[3] = {9.5e6f + i * 37.f + 0.5f, 3.f, 9.5e6f - 0.25f};
      check(nt, gn, p, "near-tie-large");
    }
  }

  // 5. FPU precision and rounding modes (x87 control word).
  {
    Grid g = build(w, 2000.0);
    const unsigned pcs[] = {_PC_24, _PC_53, _PC_64};
    const unsigned rcs[] = {_RC_NEAR, _RC_DOWN, _RC_UP, _RC_CHOP};
    unsigned saved = 0;
    _controlfp_s(&saved, 0, 0);
    for (unsigned pc : pcs)
      for (unsigned rc : rcs) {
        unsigned cur = 0;
        _controlfp_s(&cur, pc | rc, _MCW_PC | _MCW_RC);
        run_queries(w, g, rng, 3000, 80000.f, "fpu-mode");
      }
    unsigned cur = 0;
    _controlfp_s(&cur, saved, _MCW_PC | _MCW_RC);
  }

  // 6. Domain: non-finite or huge queries must fall back; a bad waypoint disables the grid.
  {
    Grid g = build(w, 2000.0);
    const float nan = std::numeric_limits<float>::quiet_NaN(), inf = std::numeric_limits<float>::infinity();
    const float bad[][3] = {{nan, 0, 0}, {0, inf, 0}, {0, 0, -inf}, {2e7f, 0, 0}, {0, 0, -1.5e7f}};
    for (const auto& p : bad) {
      std::vector<const Entry*> c;
      std::uint32_t cells = 0;
      if (g.candidates(p, c, cells) != Query::kDomain) {
        ++failures;
        std::printf("FAIL domain: (%g %g %g) not rejected\n", p[0], p[1], p[2]);
      }
    }
    World badw = w;
    badw.add(nan, 0, 0);
    badw.link();
    Grid gb;
    char why[96];
    if (gb.build(badw.first(), 2000.0, why, sizeof(why))) {
      ++failures;
      std::printf("FAIL domain: NaN waypoint accepted\n");
    }
  }

  // 7. Far query: either exact or a budget fallback, never a wrong answer.
  {
    World small;
    small.add(0, 0, 0);
    small.add(100, 0, 0);
    small.link();
    Grid g = build(small, 100.0);
    const float far_pos[3] = {9.9e6f, 0, -9.9e6f};  // `far` is a Windows macro
    check(small, g, far_pos, "far");
  }

  // 8. Mutations followed by a rebuild (the plugin rebuilds after every invalidation).
  {
    World m = w;
    m.link();
    std::uniform_real_distribution<float> d(-60000.f, 60000.f);
    for (int round = 0; round < 20; ++round) {
      for (int i = 0; i < 50; ++i) m.add(d(rng), 0.f, d(rng));
      for (int i = 0; i < 50; ++i) m.move(static_cast<std::size_t>(rng() % m.wps.size()), d(rng), 0.f, d(rng));
      m.wps.erase(m.wps.begin() + (rng() % m.wps.size()));
      m.link();
      Grid g = build(m, 2000.0);
      run_queries(m, g, rng, 1000, 80000.f, "mutation");
    }
  }

  // 9. Out of memory. No exception may leave nearest_hook; after a failure the original
  //    answers and the grid stays off (no rebuild) for the rest of the session.
  {
    World m = w;
    m.link();
    original_nearest = original;
    main_thread = GetCurrentThreadId();
    mode = Mode::kFast;
    spot_check_every = 0;
    const float p[3] = {123.f, 4.f, -567.f};
    void* const expected = original(m.net, p);
    auto reset = [] {
      grid.clear();
      grid_net = nullptr;
      grid_dirty = true;
      out_of_memory = false;
      tracking_lost = false;
      mutating = 0;
    };
    // Arms a failure at the n-th allocation, runs the hook, reports whether it fired.
    auto run = [&](long n, void*& got, bool& escaped) {
      alloc_countdown = n;
      try {
        got = nearest_hook(m.net, p);
      } catch (...) {
        escaped = true;
      }
      const bool fired = alloc_countdown < 0;
      alloc_countdown = -1;
      return fired;
    };
    auto after_failure = [&](const char* what, long n) {
      if (!out_of_memory) {
        ++failures;
        std::printf("FAIL %s: grid not switched off (%ld)\n", what, n);
      }
      const auto builds = stats.builds;
      if (nearest_hook(m.net, p) != expected || stats.builds != builds) {
        ++failures;
        std::printf("FAIL %s: grid rebuilt or wrong answer after failure (%ld)\n", what, n);
      }
    };
    // 9a. Failure during the grid build.
    long n = 0;
    for (;; ++n) {
      reset();
      void* got = nullptr;
      bool escaped = false;
      const bool fired = run(n, got, escaped);
      if (escaped || got != expected) {
        ++failures;
        std::printf("FAIL oom build: escaped=%d wrong=%d at allocation %ld\n", escaped, got != expected, n);
      }
      if (!fired) break;  // the call finished without reaching allocation n
      after_failure("oom build", n);
    }
    std::printf("oom build: %ld allocation points tested\n", n);
    // 9b. Failure during a query on a built grid; the scratch buffers are released
    //     first, so candidates / seen_ / nodes must allocate again.
    for (n = 0;; ++n) {
      reset();
      if (nearest_hook(m.net, p) != expected || !grid.valid()) {
        ++failures;
        std::printf("FAIL oom query: setup\n");
        break;
      }
      grid.release_scratch();
      std::vector<const Entry*>().swap(query_candidates);
      std::vector<WpNode>().swap(pick_nodes);
      void* got = nullptr;
      bool escaped = false;
      const bool fired = run(n, got, escaped);
      if (escaped || got != expected) {
        ++failures;
        std::printf("FAIL oom query: escaped=%d wrong=%d at allocation %ld\n", escaped, got != expected, n);
      }
      if (!fired) break;
      after_failure("oom query", n);
    }
    std::printf("oom query: %ld allocation points tested\n", n);
    if (n < 3) {
      ++failures;
      std::printf("FAIL oom query: too few allocations reached (%ld)\n", n);
    }
    mode = Mode::kVerify;
  }

  std::printf("compared %llu, fallbacks %llu, failures %d\n", compared, fallbacks, failures);
  return failures ? 1 : 0;
}
