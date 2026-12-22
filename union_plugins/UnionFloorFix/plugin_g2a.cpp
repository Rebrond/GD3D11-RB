// Union plugin for Gothic II NK 2.6 fix (any mod, any renderer): fast floor() for the particle
// effects and texture / light animation code.
//
// Problem (optymalizacja\FINDINGS.md 2026-11-12): the C runtime linked into Gothic2.exe implements
// floor (0x007D3FCC) by switching the x87 control word to "round down" (constant 0x173F at
// 0x008BE6C0), running frndint and switching the control word back: __ctrlfp (0x007DA1A4,
// fnstcw + fldcw) is called twice per floor. fldcw is slow on every modern CPU. In the profile
// __ctrlfp alone is 1.7 % of the game thread, 95 % of it under zCParticleFX::CreateParticles
// (GetNumParticlesThisFrame, GetShapeScaleThisFrame call floor for every particle effect, every
// frame).
//
// Fix: the "call floor" instructions listed in kSites (particle effects, texture animation,
// light animation - all code the game runs on its main thread) get a new call target,
// fast_floor below, which computes the result from the bits of the argument with integer
// operations only: no control word change, no dependence on x87 or SSE rounding state. The
// returned double is bit-for-bit the one the original returns, including -0.0, denormals and
// values without a fractional part.
// The floor function itself is NOT modified: every other caller, on any thread, keeps using the
// original. Only the 4-byte call displacement of each site is rewritten, with one store, and only
// if those 4 bytes do not cross a 64-byte cache line (such a site keeps calling the original), so
// a thread running through a site sees either the old or the new target, never a mix.
// fast_floor itself calls the original floor when
//   - the argument is infinite or NaN (the original has its own special handling), or
//   - the caller runs with the x87 "inexact" exception unmasked (control word bit 0x20 clear):
//     the original then raises a math exception for a non-integer argument.
// Not reproduced: the sticky "inexact" flag in the x87 STATUS word, which the original sets
// when the argument was not an integer.
// If floor, its control word constant or a call site differs from Gothic2.exe 2.6 fix, the
// plugin leaves that site (or everything) unchanged.
//
// Settings (System\UnionFloorFix.ini [Settings], all optional):
//   Mode=on (default) | off (no patch, exactly the original game) | verify (test: every call
//        also runs the original and compares the 64 result bits; the original result is used)
//   ToggleKey=0   Windows key code that switches fix/original while playing (0 = none);
//                 sound: Windows "ding" = fix on, error sound = original
// Log: System\UnionFloorFix.log (start; in verify mode call counts, mismatches and average CPU
// cycles of both versions at every load begin and at exit; toggles).
// Per-call cost in Mode=on: about 20 integer instructions instead of the original; nothing is
// counted.
#include <Windows.h>
#include <intrin.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

static_assert(sizeof(void*) == 4, "This source targets x86 only");

namespace {
// ---- the arithmetic (pure; shared with the selftest) ----
constexpr std::uint64_t kSignBit = 0x8000000000000000ull;
constexpr std::uint64_t kMinusOne = 0xBFF0000000000000ull;  // -1.0

// floor of a FINITE double given as bits (what frndint under "round down" returns, as a double)
std::uint64_t floor_bits(std::uint64_t b) noexcept {
  const unsigned e = static_cast<unsigned>(b >> 52) & 0x7FF;
  if (e < 1023) {                       // |x| < 1 (zero and denormals included)
    if ((b << 1) == 0) return b;        // +0.0 / -0.0 stay
    return (b & kSignBit) ? kMinusOne : 0;
  }
  if (e >= 1075) return b;              // no fractional bits
  const std::uint64_t mask = (1ull << (1075 - e)) - 1;  // fractional bits
  if (!(b & mask)) return b;
  if (b & kSignBit) b += mask;          // negative: away from zero (a carry into the exponent is right)
  return b & ~mask;
}

#ifndef FLOORFIX_SELFTEST
// ---- plugin ----
constexpr std::uintptr_t kFloor = 0x007D3FCC;  // double __cdecl floor(double)
constexpr std::size_t kFloorLength = 207;      // up to and including ret
constexpr std::uint64_t kFloorHash = 0xCFC054899E27558Full;  // FNV-1a 64 of those bytes
constexpr std::uintptr_t kFloorControlWord = 0x008BE6C0;     // 0x173F: round down, 64-bit precision, all masked

// "call floor" (E8 rel32) instructions in code that only the game thread runs
struct Site {
  std::uintptr_t at;
  const char* where;
};
const Site kSites[] = {
    {0x005B1AD0, "zCParticleFX::GetNumParticlesThisFrame"}, {0x005B1B3D, "zCParticleFX::GetNumParticlesThisFrame"},
    {0x005B1B6E, "zCParticleFX::GetNumParticlesThisFrame"}, {0x005B1B91, "zCParticleFX::GetNumParticlesThisFrame"},
    {0x005B1BF3, "zCParticleFX::GetNumParticlesThisFrame"}, {0x005B1C11, "zCParticleFX::GetNumParticlesThisFrame"},
    {0x005B1963, "zCParticleFX::GetShapeScaleThisFrame"},   {0x005B19F1, "zCParticleFX::GetShapeScaleThisFrame"},
    {0x005B1A21, "zCParticleFX::GetShapeScaleThisFrame"},   {0x005B1A44, "zCParticleFX::GetShapeScaleThisFrame"},
    {0x005B2061, "zCParticleFX::CreateParticles"},          {0x00565E0F, "zCTexAniCtrl::AdvanceAni"},
    {0x00608203, "zCVobLight::DoAnimation"},                {0x006082DA, "zCVobLight::DoAnimation"},
    {0x00608306, "zCVobLight::DoAnimation"},
};

enum class Mode { off, on, verify };
// The argument is taken as two 32-bit words (same stack layout as a double), so that it never
// passes through an x87 or SSE register on the way to the original (a signalling NaN would
// change there).
using MathFn = double(__cdecl*)(std::uint32_t lo, std::uint32_t hi);
const MathFn original_floor = reinterpret_cast<MathFn>(kFloor);  // never modified by this plugin

HMODULE self_module = nullptr;
wchar_t log_path[MAX_PATH] = L"";
Mode mode = Mode::on;
volatile LONG fix_on = 1;  // runtime toggle
UINT toggle_key = 0;
HHOOK key_hook = nullptr;
unsigned patched_sites = 0;
ULONGLONG since = 0;

struct VerifyStats {  // verify mode only
  volatile LONG64 calls = 0, compared = 0, to_original = 0, mismatches = 0, cycles_fix = 0, cycles_original = 0;
} stats;

void note(const char* format, ...) noexcept {
  if (!log_path[0]) return;
  HANDLE file = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  char line[640];
  SYSTEMTIME t{};
  GetLocalTime(&t);
  int length = std::snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u ", t.wYear, t.wMonth, t.wDay, t.wHour,
                             t.wMinute, t.wSecond);
  va_list args;
  va_start(args, format);
  const int body = std::vsnprintf(line + length, sizeof(line) - length - 2, format, args);
  va_end(args);
  if (body > 0) length += (body < static_cast<int>(sizeof(line)) - length - 3) ? body : static_cast<int>(sizeof(line)) - length - 3;
  line[length++] = '\r';
  line[length++] = '\n';
  DWORD written = 0;
  WriteFile(file, line, static_cast<DWORD>(length), &written, nullptr);
  CloseHandle(file);
}

bool system_folder(wchar_t (&path)[MAX_PATH]) noexcept {
  const DWORD count = GetModuleFileNameW(self_module, path, MAX_PATH);
  if (!count || count >= MAX_PATH) return false;
  wchar_t* slash = std::wcsrchr(path, L'\\');
  if (!slash) return false;
  *slash = 0;
  slash = std::wcsrchr(path, L'\\');
  if (slash && _wcsicmp(slash + 1, L"autorun") == 0) *slash = 0;
  return true;
}

void read_settings() noexcept {
  wchar_t dir[MAX_PATH];
  if (!system_folder(dir) || std::wcslen(dir) + 32 >= MAX_PATH) return;
  wcscpy_s(log_path, dir);
  wcscat_s(log_path, L"\\UnionFloorFix.log");
  wchar_t ini[MAX_PATH];
  wcscpy_s(ini, dir);
  wcscat_s(ini, L"\\UnionFloorFix.ini");
  if (GetPrivateProfileIntW(L"Settings", L"Log", 0, ini) == 0) log_path[0] = L'\0';  // Log=1: System\UnionFloorFix.log
  wchar_t text[32] = L"";
  GetPrivateProfileStringW(L"Settings", L"Mode", L"on", text, 32, ini);
  mode = _wcsicmp(text, L"off") == 0 ? Mode::off : (_wcsicmp(text, L"verify") == 0 ? Mode::verify : Mode::on);
  toggle_key = GetPrivateProfileIntW(L"Settings", L"ToggleKey", 0, ini);
}

void report(const char* event) noexcept {
  if (!patched_sites) return;
  if (mode == Mode::verify) {
    const LONG64 compared = stats.compared;
    note("%s: floor calls from the patched sites %lld, compared %lld, MISMATCHES %lld, sent to the original "
         "(inf/NaN/unmasked exception) %lld; average CPU cycles fix %.0f, original %.0f",
         event, stats.calls, compared, stats.mismatches, stats.to_original,
         compared ? static_cast<double>(stats.cycles_fix) / compared : 0.0,
         compared ? static_cast<double>(stats.cycles_original) / compared : 0.0);
  } else {
    note("%s: %.0f s, fix %s", event, (GetTickCount64() - since) / 1000.0, fix_on ? "on" : "off (original)");
  }
}

// true: the fast result is exactly what the original would return for this call
__forceinline bool fast_path_applies(std::uint32_t hi) noexcept {
  if ((hi & 0x7FF00000u) == 0x7FF00000u) return false;  // infinite or NaN
  unsigned short cw;
  __asm { fnstcw cw }
  return (cw & 0x20) != 0;  // "inexact" masked, as always in the game
}

double verified(std::uint32_t lo, std::uint32_t hi) noexcept {
  InterlockedIncrement64(&stats.calls);
  if (!fast_path_applies(hi)) {
    InterlockedIncrement64(&stats.to_original);
    return original_floor(lo, hi);
  }
  const std::uint64_t arg = (static_cast<std::uint64_t>(hi) << 32) | lo;
  const unsigned long long t0 = __rdtsc();
  const std::uint64_t mine = floor_bits(arg);
  const unsigned long long t1 = __rdtsc();
  const double theirs = original_floor(lo, hi);
  const unsigned long long t2 = __rdtsc();
  std::uint64_t theirs_bits;
  std::memcpy(&theirs_bits, &theirs, sizeof(theirs_bits));
  InterlockedIncrement64(&stats.compared);
  InterlockedAdd64(&stats.cycles_fix, static_cast<LONG64>(t1 - t0));
  InterlockedAdd64(&stats.cycles_original, static_cast<LONG64>(t2 - t1));
  if (mine != theirs_bits) {
    const LONG64 n = InterlockedIncrement64(&stats.mismatches);
    if (n <= 20)
      note("MISMATCH %lld: argument %08X%08X -> fix %08X%08X, original %08X%08X", n, hi, lo,
           static_cast<unsigned>(mine >> 32), static_cast<unsigned>(mine), static_cast<unsigned>(theirs_bits >> 32),
           static_cast<unsigned>(theirs_bits));
  }
  return theirs;
}

// New target of the patched call sites: double __cdecl (double), result in st(0).
double __cdecl fast_floor(std::uint32_t lo, std::uint32_t hi) {
  if (!fix_on) return original_floor(lo, hi);  // toggled off: the original only, also in verify mode
  if (mode == Mode::verify) return verified(lo, hi);
  if (!fast_path_applies(hi)) return original_floor(lo, hi);
  const std::uint64_t bits = floor_bits((static_cast<std::uint64_t>(hi) << 32) | lo);
  double result;
  std::memcpy(&result, &bits, sizeof(result));
  return result;  // finite: loading it into st(0) for the return is exact
}

bool compatible_image() noexcept {
  const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
  if (base != 0x00400000) return false;
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
  return nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.TimeDateStamp == 0x3F966D87 &&
         nt->OptionalHeader.SizeOfImage == 0x752000;
}

void install() noexcept {
  if (!compatible_image()) { note("inactive: unsupported Gothic2.exe (needs Gothic II NK 2.6 fix)"); return; }
  const auto* code = reinterpret_cast<const std::uint8_t*>(kFloor);
  std::uint64_t hash = 0xCBF29CE484222325ull;
  for (std::size_t i = 0; i < kFloorLength; ++i) hash = (hash ^ code[i]) * 0x100000001B3ull;
  const std::uint32_t control_word = *reinterpret_cast<const std::uint32_t*>(kFloorControlWord);
  if (hash != kFloorHash || control_word != 0x173F) {
    note("inactive: floor differs from Gothic2.exe 2.6 fix (first bytes %02X %02X %02X %02X %02X, control word %04X; "
         "patched by another plugin?), nothing changed",
         code[0], code[1], code[2], code[3], code[4], control_word);
    return;
  }
  HMODULE pinned = nullptr;  // the call sites point into this DLL until process exit
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(&install), &pinned)) {
    note("inactive: pin failed");
    return;
  }
  unsigned skipped_line = 0, skipped_other = 0;
  for (const Site& site : kSites) {
    auto* at = reinterpret_cast<std::uint8_t*>(site.at);
    std::int32_t rel;
    std::memcpy(&rel, at + 1, 4);
    if (at[0] != 0xE8 || site.at + 5 + rel != kFloor) {
      ++skipped_other;
      note("site 0x%08X (%s) is not 'call floor' any more: left unchanged", static_cast<unsigned>(site.at), site.where);
      continue;
    }
    // the 4 displacement bytes must lie in one cache line so that the single store below is
    // seen whole by any thread that happens to execute this call
    if (((site.at + 1) >> 6) != ((site.at + 4) >> 6)) { ++skipped_line; continue; }
    DWORD old = 0;
    if (!VirtualProtect(at + 1, 4, PAGE_EXECUTE_READWRITE, &old)) { ++skipped_other; continue; }
    const std::int32_t fresh = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(&fast_floor) - (site.at + 5));
    *reinterpret_cast<volatile std::int32_t*>(at + 1) = fresh;  // one 32-bit store
    DWORD ignored = 0;
    VirtualProtect(at + 1, 4, old, &ignored);
    FlushInstructionCache(GetCurrentProcess(), at, 5);
    ++patched_sites;
  }
  if (!patched_sites) { note("inactive: no call site patched"); return; }
  note("active: %u of %u 'call floor' sites use the fast floor (%u left on the original: displacement crosses a cache "
       "line; %u: other reason)%s",
       patched_sites, static_cast<unsigned>(sizeof(kSites) / sizeof(kSites[0])), skipped_line, skipped_other,
       mode == Mode::verify ? ", VERIFY mode (the original runs too)" : "");
}

LRESULT CALLBACK key_proc(int code, WPARAM removed, LPARAM lparam) {
  if (code == HC_ACTION && removed == PM_REMOVE) {
    const MSG* m = reinterpret_cast<const MSG*>(lparam);
    if (m->message == WM_KEYDOWN && m->wParam == toggle_key && !(m->lParam & (1 << 30))) {
      const LONG on = fix_on ? 0 : 1;
      InterlockedExchange(&fix_on, on);
      MessageBeep(on ? MB_OK : MB_ICONHAND);
      report(on ? "key: fix ON" : "key: fix OFF (original)");
    }
  }
  return CallNextHookEx(key_hook, code, removed, lparam);
}

void on_game_init() noexcept {
  static bool once = false;
  if (once) return;
  once = true;
  read_settings();
  since = GetTickCount64();
  if (mode == Mode::off) { note("mode off: no patch"); return; }
  install();
  if (!patched_sites) return;
  if (toggle_key) {
    key_hook = SetWindowsHookExW(WH_GETMESSAGE, key_proc, nullptr, GetCurrentThreadId());
    note("toggle key 0x%02X %s", toggle_key, key_hook ? "active" : "NOT available");
  }
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) self_module = module;
  return TRUE;
}

extern "C" __declspec(dllexport) void Game_Init() { on_game_init(); }
extern "C" __declspec(dllexport) void Game_LoadBegin_NewGame() { report("load begin (new game)"); }
extern "C" __declspec(dllexport) void Game_LoadBegin_SaveGame() { report("load begin (save)"); }
extern "C" __declspec(dllexport) void Game_LoadBegin_ChangeLevel() { report("load begin (change level)"); }
extern "C" __declspec(dllexport) void Game_Exit() { report("exit"); }
#else
}  // namespace
#include "test/selftest.inl"
#endif
