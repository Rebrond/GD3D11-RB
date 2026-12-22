// Union plugin for Gothic II NK 2.6 fix (written for Kroniki Myrtany): keeps the
// engine sound cache (zCResourceManager class zCSoundFX) bounded.
//
// Problem (notes/FINDINGS.md, R1 / "Plan: plugin cache dźwięków"):
// zCResourceManager::Evict (0x5DD580) looks only at the least recently used
// resource of each class. Animation and hit sounds clear the "may be evicted by
// time" bit (+0x52 bit 0); once such a sound is the oldest one, no sound is ever
// evicted again. Measured: 430-513 MiB of sounds in a 3 h session against a
// 38 MiB limit, ~85 % of the lost address space.
//
// Fix, gentle on purpose (an evicted sound must be reloaded synchronously the
// next time it plays, which can be a short hitch):
//  - event-driven: a pass is requested only when the engine loads a sound
//    (the cache grew); it runs right after the engine's own Evict on the game
//    thread and only while the class is above HighMiB (hysteresis to LowMiB,
//    rechecked after every eviction);
//  - a pass runs only while the resource loader thread is idle (suspended by
//    itself or not running); the plugin never writes loader state nor wakes it,
//    so no list or byte-counter mutation can race with the loader;
//  - walks from the oldest resource, skips instead of stopping, and evicts
//    through the engine's own zCResourceManager::CacheOut only resources that
//    are loaded, not locked, not playing, at least MinSizeKiB (size read from
//    the wave data without GetResSizeBytes, which touches the timestamp and
//    moves the resource) and unused for at least MinAgeSec; at most
//    MaxEvictPerPass per pass, the whole list is walked;
//  - learns (idea from the Attila pack prefetch: a list built from what the game
//    really used): a sound evicted here and loaded again later becomes "hot" and
//    is never evicted again; the list persists in System\UnionSoundCacheFix.hot;
//  - logs every reload of an evicted sound with its load time.
// Settings: System\UnionSoundCacheFix.ini [Settings], all optional.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <string>
#include <unordered_map>
#include <unordered_set>

static_assert(sizeof(void*) == 4, "This source targets x86 only");

namespace {
// ---- policy (pure, used by the selftest) ----
struct Settings {
  std::uint32_t high_bytes = 160u << 20, low_bytes = 120u << 20;
  std::uint32_t min_age_ms = 600000, min_size = 64u << 10;
  unsigned max_evict = 8;
  bool learn = true;
};

struct Candidate {
  unsigned state;          // +0x4C
  std::uint32_t stamp;     // +0x2C, ms
  std::uint32_t size;      // sum of loaded wave data
  bool playing;            // in zCActiveSnd::activeSndList
  bool hot;                // learned
};

bool eligible(const Candidate& c, std::uint32_t now, const Settings& s) noexcept {
  if ((c.state & 3) != 3 || (c.state & 4)) return false;  // not loaded, or cacheOutLock
  if (c.playing || c.hot) return false;
  if (c.stamp > now || now - c.stamp < s.min_age_ms) return false;
  return c.size >= s.min_size;
}

// Hysteresis: start above high, keep going until at or below low.
bool next_active(bool active, std::uint32_t bytes, const Settings& s) noexcept {
  return active ? bytes > s.low_bytes : bytes > s.high_bytes;
}

std::string normalize(const char* text, std::size_t length) {
  std::string name(text, length);
  for (char& ch : name) if (ch >= 'a' && ch <= 'z') ch = static_cast<char>(ch - 'a' + 'A');
  while (!name.empty() && (name.back() == ' ' || name.back() == '\r' || name.back() == '\n')) name.pop_back();
  return name;
}

#ifndef SOUNDFIX_SELFTEST
using ThisFn = void(__thiscall*)(void*);
using CacheOutFn = void(__thiscall*)(void*, void*);
using LoadFn = int(__thiscall*)(void*);

constexpr std::uintptr_t kImageBase = 0x00400000;
constexpr std::uintptr_t kResMan = 0x0099AB30;         // zCResourceManager* zresMan
constexpr std::uintptr_t kEvictCall = 0x005DD556;      // DoFrameActivity: call Evict
constexpr unsigned char kEvictCallBytes[5] = {0xE8, 0x25, 0x00, 0x00, 0x00};
const auto game_evict = reinterpret_cast<ThisFn>(0x005DD580);
const auto game_cache_out = reinterpret_cast<CacheOutFn>(0x005DD350);  // zCResourceManager::CacheOut
constexpr std::uintptr_t kSndLoadSlot = 0x0083132C;    // zCSndFX_MSS vtable +0x10
constexpr std::uintptr_t kSndLoad = 0x004F59C0;        // zCSndFX_MSS::LoadResourceData
// zCResourceManager (zCThread base: +0xC suspend count, +0x10 running)
constexpr std::uintptr_t kCacheArray = 0x18, kCacheCount = 0x20, kNow = 0x2C;
constexpr std::uintptr_t kSuspended = 0x0C, kRunning = 0x10, kThreaded = 0x30;
// zCClassCache (0x1C each)
constexpr std::uintptr_t kCacheSize = 0x1C, kClassDef = 0x00, kTail = 0x08, kCount = 0x0C, kBytes = 0x10;
constexpr std::uintptr_t kClassNamePtr = 0x08;         // zCClassDef: className zSTRING text
// zCResource
constexpr std::uintptr_t kNewer = 0x28, kStamp = 0x2C, kState = 0x4C;
// zCSndFX_MSS sample data (GetResSizeBytes 0x4F63C0 without its TouchTimeStamp):
// channels at +0x78 (count +0x80), channel: frames +0xC (count +0x14),
// frame: zCWaveData* +0x68, zCWaveData: size +0.
constexpr std::uintptr_t kChannels = 0x78, kChannelCount = 0x80, kFrames = 0x0C, kFrameCount = 0x14;
constexpr std::uintptr_t kFrameWave = 0x68;
constexpr std::uintptr_t kNamePtr = 0x18, kNameLen = 0x1C;  // zCObject objectName (+0x10)
// zCActiveSnd::activeSndList (sorted array) and zCActiveSnd::sfx
constexpr std::uintptr_t kActiveArray = 0x008D2198, kActiveCount = 0x008D21A0, kActiveSfx = 0x5C;

HMODULE self_module = nullptr;
wchar_t dir[MAX_PATH]{};
volatile LONG attempted = 0;
unsigned compatibility_check = 0;
bool installed = false;
Settings settings;
LoadFn prev_load = nullptr;

// Game thread only (Evict runs there).
bool active = false;
int sound_class = -2;  // -2 unknown, -1 not found
unsigned long passes = 0, evicted_total = 0, loader_busy = 0;
volatile LONG load_generation = 0;  // +1 per sound load (any thread)
LONG consumed_generation = 0;       // game thread
unsigned long long evicted_bytes = 0;
std::uint32_t peak_bytes = 0;

// Shared with the loader thread (LoadResourceData can run there).
SRWLOCK lock = SRWLOCK_INIT;
std::unordered_set<std::string> hot;
std::unordered_map<std::string, unsigned> evicted;  // evicted this session -> times
bool hot_dirty = false;
unsigned long reloads = 0;
double reload_max_ms = 0, reload_total_ms = 0;
volatile LONG log_lines = 0;
constexpr LONG kMaxLogLines = 3000;
bool log_enabled = false;  // Log=1 in the ini
constexpr std::size_t kMaxHot = 8000;

void log_line(const char* format, ...) noexcept {
  if (!log_enabled) return;
  if (InterlockedIncrement(&log_lines) > kMaxLogLines) return;
  wchar_t path[MAX_PATH];
  if (swprintf_s(path, L"%s\\UnionSoundCacheFix.log", dir) < 0) return;
  char line[512];
  SYSTEMTIME t{};
  GetLocalTime(&t);
  int n = std::snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u ", t.wYear, t.wMonth, t.wDay, t.wHour,
                        t.wMinute, t.wSecond);
  va_list args;
  va_start(args, format);
  const int m = std::vsnprintf(line + n, sizeof(line) - n - 2, format, args);
  va_end(args);
  if (m < 0) return;
  n = static_cast<int>(std::strlen(line));
  line[n] = '\r';
  line[n + 1] = '\n';
  HANDLE file = CreateFileW(path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  DWORD written = 0;
  WriteFile(file, line, static_cast<DWORD>(n + 2), &written, nullptr);
  CloseHandle(file);
}

template <class T> T read(std::uintptr_t address) noexcept {
  T value;
  std::memcpy(&value, reinterpret_cast<const void*>(address), sizeof(T));
  return value;
}

std::string resource_name(std::uintptr_t res) {
  const auto text = read<const char*>(res + kNamePtr);
  const auto length = read<std::uint32_t>(res + kNameLen);
  if (!text || !length || length > 260) return {};
  return normalize(text, length);
}

// ---- settings and hot list ----
void load_settings() noexcept {
  wchar_t ini[MAX_PATH];
  if (swprintf_s(ini, L"%s\\UnionSoundCacheFix.ini", dir) < 0) return;
  // Every value is clamped before it is scaled, so nothing can overflow.
  auto get = [&](const wchar_t* key, UINT fallback, UINT low, UINT high) {
    const UINT v = GetPrivateProfileIntW(L"Settings", key, fallback, ini);
    return v < low || v > high ? fallback : v;
  };
  const UINT high_mib = get(L"HighMiB", 160, 32, 1024);
  UINT low_mib = get(L"LowMiB", 120, 16, 1024);
  if (low_mib >= high_mib) low_mib = high_mib - high_mib / 4;
  settings.high_bytes = high_mib << 20;
  settings.low_bytes = low_mib << 20;
  settings.min_age_ms = get(L"MinAgeSec", 600, 60, 86400) * 1000;
  settings.min_size = get(L"MinSizeKiB", 64, 0, 65536) << 10;
  settings.max_evict = get(L"MaxEvictPerPass", 8, 1, 64);
  settings.learn = get(L"Learn", 1, 0, 1) != 0;
  log_enabled = get(L"Log", 0, 0, 1) != 0;
}

void load_hot() {
  wchar_t path[MAX_PATH];
  if (swprintf_s(path, L"%s\\UnionSoundCacheFix.hot", dir) < 0) return;
  FILE* file = nullptr;
  if (_wfopen_s(&file, path, L"rb") || !file) return;
  char line[300];
  while (std::fgets(line, sizeof(line), file) && hot.size() < kMaxHot) {
    if (line[0] == '#') continue;
    std::string name = normalize(line, std::strlen(line));
    if (!name.empty()) hot.insert(std::move(name));
  }
  std::fclose(file);
}

// Game thread (Game_SaveEnd / Game_Exit). Written to a temp file, then replaced.
void save_hot() {
  std::string text = "# UnionSoundCacheFix: sounds reloaded after eviction; never evicted again\n";
  AcquireSRWLockExclusive(&lock);
  if (!hot_dirty) { ReleaseSRWLockExclusive(&lock); return; }
  for (const std::string& name : hot) { text += name; text += '\n'; }
  hot_dirty = false;
  ReleaseSRWLockExclusive(&lock);
  bool ok = false;
  wchar_t path[MAX_PATH], temp[MAX_PATH];
  if (swprintf_s(path, L"%s\\UnionSoundCacheFix.hot", dir) >= 0 &&
      swprintf_s(temp, L"%s\\UnionSoundCacheFix.hot.tmp", dir) >= 0) {
    HANDLE file = CreateFileW(temp, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file != INVALID_HANDLE_VALUE) {
      DWORD written = 0;
      ok = WriteFile(file, text.data(), static_cast<DWORD>(text.size()), &written, nullptr) && written == text.size();
      CloseHandle(file);
      ok = ok && MoveFileExW(temp, path, MOVEFILE_REPLACE_EXISTING);
      if (!ok) DeleteFileW(temp);
    }
  }
  if (!ok) {  // any failure: keep it dirty so the next save or exit tries again
    AcquireSRWLockExclusive(&lock);
    hot_dirty = true;
    ReleaseSRWLockExclusive(&lock);
  }
}

// ---- the eviction pass (game thread, right after the engine's Evict) ----
int find_sound_class(std::uintptr_t manager) noexcept {
  const auto array = read<std::uintptr_t>(manager + kCacheArray);
  const int count = read<int>(manager + kCacheCount);
  for (int i = 0; array && i < count && i < 64; ++i) {
    const auto def = read<std::uintptr_t>(array + static_cast<std::uintptr_t>(i) * kCacheSize + kClassDef);
    const auto name = def ? read<const char*>(def + kClassNamePtr) : nullptr;
    if (name && std::strcmp(name, "zCSoundFX") == 0) return i;
  }
  return -1;
}

bool is_playing(std::uintptr_t res) noexcept {
  const auto list = read<std::uintptr_t>(kActiveArray);
  const int count = read<int>(kActiveCount);
  for (int i = 0; list && i < count && i < 1024; ++i) {
    const auto snd = read<std::uintptr_t>(list + static_cast<std::uintptr_t>(i) * 4);
    if (snd && read<std::uintptr_t>(snd + kActiveSfx) == res) return true;
  }
  return false;
}

// Loaded sample bytes, read only (GetResSizeBytes would touch the timestamp
// and could cache data in).
std::uint32_t sound_size(std::uintptr_t res) noexcept {
  const auto channels = read<std::uintptr_t>(res + kChannels);
  const int channel_count = read<int>(res + kChannelCount);
  std::uint32_t total = 0;
  for (int i = 0; channels && i < channel_count && i < 256; ++i) {
    const auto channel = read<std::uintptr_t>(channels + static_cast<std::uintptr_t>(i) * 4);
    if (!channel) continue;
    const auto frames = read<std::uintptr_t>(channel + kFrames);
    const int frame_count = read<int>(channel + kFrameCount);
    for (int j = 0; frames && j < frame_count && j < 256; ++j) {
      const auto frame = read<std::uintptr_t>(frames + static_cast<std::uintptr_t>(j) * 4);
      const auto wave = frame ? read<std::uintptr_t>(frame + kFrameWave) : 0;
      if (wave) total += read<std::uint32_t>(wave);
    }
  }
  return total;
}

// The pass runs only while the resource loader thread is idle: not running, or
// suspended by itself (+0xC > 0; zCThread::SuspendThread publishes it after the
// loader finished dequeue, load, InsertRes and unlock). The plugin never writes
// loader state and never wakes it: only the game thread (this thread) wakes the
// loader, through InsertCacheInQueue/CacheIn, and nothing in a pass does that
// (state-3 CacheOut does not touch the queue). If the loader is busy, the pass
// waits for a later frame.
bool loader_idle(std::uintptr_t manager) noexcept {
  if (!read<int>(manager + kThreaded)) return true;  // no loader thread
  return !read<int>(manager + kRunning) || read<int>(manager + kSuspended) > 0;
}

void eviction_pass(std::uintptr_t manager) {
  // A request is pending while sound loads happened after the last consumed one.
  const LONG requested = load_generation;
  if (requested == consumed_generation) return;  // only after the engine loaded a sound
  if (!loader_idle(manager)) { ++loader_busy; return; }  // inserts may still be running: later
  if (sound_class == -2) {
    sound_class = find_sound_class(manager);
    log_line(sound_class >= 0 ? "sound class cache index %d" : "zCSoundFX class cache not found (%d), idle",
             sound_class);
  }
  if (sound_class < 0) { consumed_generation = requested; return; }
  // Loader idle: every load counted in `requested` has been inserted, so the
  // class bytes below include them.
  const auto cache = read<std::uintptr_t>(manager + kCacheArray) + static_cast<std::uintptr_t>(sound_class) * kCacheSize;
  const auto bytes_before = read<std::uint32_t>(cache + kBytes);
  if (bytes_before > peak_bytes) peak_bytes = bytes_before;
  const bool was_active = active;
  active = next_active(active, bytes_before, settings);
  if (!active) {
    consumed_generation = requested;
    if (was_active) log_line("at LowMiB: %.1f MiB, %lu evicted so far", bytes_before / 1048576.0, evicted_total);
    return;
  }
  ++passes;
  const auto now = read<std::uint32_t>(manager + kNow);
  const auto count = read<std::uint32_t>(cache + kCount);
  // Whole list every pass (bounded by the class count as a corruption guard):
  // hot or young entries near the tail cannot hide eligible ones behind them.
  unsigned visited = 0, done = 0;
  std::uintptr_t res = read<std::uintptr_t>(cache + kTail);
  while (res && visited <= count && done < settings.max_evict) {
    ++visited;
    const auto newer = read<std::uintptr_t>(res + kNewer);  // read before CacheOut may delete res
    Candidate c{};
    c.state = read<std::uint8_t>(res + kState);
    c.stamp = read<std::uint32_t>(res + kStamp);
    if ((c.state & 3) == 3 && !(c.state & 4) && c.stamp <= now && now - c.stamp >= settings.min_age_ms) {
      c.size = sound_size(res);
      c.playing = is_playing(res);
      std::string name = resource_name(res);
      AcquireSRWLockShared(&lock);
      c.hot = !name.empty() && hot.count(name) != 0;
      ReleaseSRWLockShared(&lock);
      if (!name.empty() && eligible(c, now, settings)) {
        AcquireSRWLockExclusive(&lock);
        ++evicted[name];
        ReleaseSRWLockExclusive(&lock);
        game_cache_out(reinterpret_cast<void*>(manager), reinterpret_cast<void*>(res));
        ++done;
        if (read<std::uint32_t>(cache + kBytes) <= settings.low_bytes) break;  // target reached
      }
    }
    res = newer;
  }
  const auto bytes_after = read<std::uint32_t>(cache + kBytes);
  evicted_total += done;
  evicted_bytes += bytes_before > bytes_after ? bytes_before - bytes_after : 0;
  // Consume only the generation seen at the start: loads that happen later stay
  // pending. Keep going next frame while this request still makes progress.
  if (!done || bytes_after <= settings.low_bytes) consumed_generation = requested;
  if (done && (passes % 50 == 1 || bytes_after <= settings.low_bytes))
    log_line("pass %lu: evicted %u of %u visited; class %.1f -> %.1f MiB (loader busy %lu)", passes, done, visited,
             bytes_before / 1048576.0, bytes_after / 1048576.0, loader_busy);
}

void __fastcall hk_evict(void* manager, void*) {
  game_evict(manager);
  eviction_pass(reinterpret_cast<std::uintptr_t>(manager));
}

// zCSndFX_MSS::LoadResourceData, game or loader thread. Logging only, plus the
// learning step: a sound evicted by this plugin and needed again becomes hot.
int __fastcall hk_load(void* res, void*) {
  std::string name = resource_name(reinterpret_cast<std::uintptr_t>(res));
  bool reload = false;
  if (!name.empty()) {
    AcquireSRWLockShared(&lock);
    reload = evicted.count(name) != 0;
    ReleaseSRWLockShared(&lock);
  }
  LARGE_INTEGER start{}, end{}, freq{};
  if (reload) QueryPerformanceCounter(&start);
  const int result = prev_load(res);
  InterlockedIncrement(&load_generation);  // the cache grew: let the game thread check it
  if (reload) {
    QueryPerformanceCounter(&end);
    QueryPerformanceFrequency(&freq);
    const double ms = freq.QuadPart ? (end.QuadPart - start.QuadPart) * 1000.0 / freq.QuadPart : 0.0;
    bool added = false;
    AcquireSRWLockExclusive(&lock);
    ++reloads;
    reload_total_ms += ms;
    if (ms > reload_max_ms) reload_max_ms = ms;
    if (settings.learn && hot.size() < kMaxHot && hot.insert(name).second) added = hot_dirty = true;
    ReleaseSRWLockExclusive(&lock);
    log_line("reload %s: %.2f ms%s", name.c_str(), ms, added ? ", now hot" : "");
  }
  return result;
}

// ---- install ----
std::uint32_t fingerprint(const unsigned char* bytes, std::size_t size) noexcept {
  std::uint32_t result = 2166136261u;
  for (std::size_t i = 0; i < size; ++i) result = (result ^ bytes[i]) * 16777619u;
  return result;
}

bool compatible_image() noexcept {
  compatibility_check = 1;
  const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
  if (base != kImageBase) return false;
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  compatibility_check = 2;
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
  compatibility_check = 3;
  if (nt->Signature != IMAGE_NT_SIGNATURE || nt->FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
      nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR32_MAGIC || nt->FileHeader.TimeDateStamp != 0x3F966D87 ||
      nt->OptionalHeader.SizeOfImage != 0x752000)
    return false;
  struct Expected { std::uintptr_t rva; std::size_t size; std::uint32_t hash; };
  constexpr Expected expected[] = {
      {0x1DD4F0, 0x090, 0xD8206059},  // zCResourceManager::DoFrameActivity: calls Evict at 0x5DD556
      {0x1DD580, 0x0C0, 0xDA11B9D2},  // zCResourceManager::Evict
      {0x1DD350, 0x130, 0xE66D35F8},  // zCResourceManager::CacheOut
      {0x1DC7F0, 0x020, 0xE317926C},  // zCResource::CacheOut: zresMan 0x99AB30
      {0x1DE390, 0x060, 0x8FA13611},  // zCClassCache::InsertRes: inserts at head
      {0x1DE3F0, 0x070, 0xF22587CA},  // zCClassCache::RemoveRes: tail +8, older +0x24, newer +0x28, bytes +0x10
      {0x1DE460, 0x070, 0x01E50AB9},  // zCClassCache::TouchRes
      {0x1DD640, 0x120, 0x8F4CAAF8},  // zCResourceManager::ThreadProc: loader only inserts at head
      {0x1DD040, 0x310, 0xF4EC5B5C},  // zCResourceManager::CacheIn
      {0x0F59C0, 0x350, 0xF8F10AA4},  // zCSndFX_MSS::LoadResourceData
      {0x0F63C0, 0x0B0, 0x14F4F560},  // zCSndFX_MSS::GetResSizeBytes
      {0x1A9CD0, 0x010, 0xA43A71B6},  // zCObject::GetObjectName: name at +0x10
      {0x0F2410, 0xDE0, 0x103CC378},  // zCSndSys_MSS::UpdateSound3D: active snd +0x5C
      {0x0F6E70, 0x090, 0xC2B72F82},  // zCActiveSnd::GetSoundActive: list 0x8D2198/0x8D21A0
      {0x1F9370, 0x030, 0x7C7A0FA5},  // zCThread::SuspendThread: +0xC count before ::SuspendThread
      {0x1DC950, 0x010, 0x151BAAF0},  // zCThread::IsThreadRunning: +0x10
  };
  compatibility_check = 10;
  for (const auto& item : expected) {
    if (fingerprint(reinterpret_cast<const unsigned char*>(base + item.rva), item.size) != item.hash) return false;
    ++compatibility_check;
  }
  compatibility_check = 0;
  return true;
}

bool write_code(std::uintptr_t address, const void* bytes, std::size_t size) noexcept {
  void* const target = reinterpret_cast<void*>(address);
  DWORD old_protect = 0;
  if (!VirtualProtect(target, size, PAGE_EXECUTE_READWRITE, &old_protect)) return false;
  std::array<unsigned char, 8> original{};
  std::memcpy(original.data(), target, size);
  std::memcpy(target, bytes, size);
  DWORD ignored = 0;
  if (!FlushInstructionCache(GetCurrentProcess(), target, size) ||
      !VirtualProtect(target, size, old_protect, &ignored)) {
    std::memcpy(target, original.data(), size);
    FlushInstructionCache(GetCurrentProcess(), target, size);
    VirtualProtect(target, size, old_protect, &ignored);
    return false;
  }
  return true;
}

void install() {
  if (InterlockedCompareExchange(&attempted, 1, 0) != 0) return;
  if (!compatible_image()) { log_line("inactive: executable or functions differ; check=%u", compatibility_check); return; }
  if (std::memcmp(reinterpret_cast<const void*>(kEvictCall), kEvictCallBytes, sizeof(kEvictCallBytes)) != 0 ||
      read<std::uintptr_t>(kSndLoadSlot) != kSndLoad) {
    log_line("inactive: Evict call or zCSndFX_MSS vtable already changed by something else");
    return;
  }
  HMODULE pinned = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(&hk_evict), &pinned)) {
    log_line("inactive: pin failed");
    return;
  }
  load_settings();
  load_hot();
  // Learning hook first: alone it only logs. The vtable slot is data.
  prev_load = reinterpret_cast<LoadFn>(kSndLoad);
  const auto load = reinterpret_cast<std::uintptr_t>(&hk_load);
  if (!write_code(kSndLoadSlot, &load, sizeof(load))) { log_line("inactive: vtable patch failed"); return; }
  std::array<unsigned char, 5> call{0xE8, 0, 0, 0, 0};
  const auto delta = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&hk_evict) - (kEvictCall + 5));
  std::memcpy(call.data() + 1, &delta, sizeof(delta));
  if (!write_code(kEvictCall, call.data(), call.size())) {
    const std::uintptr_t original = kSndLoad;
    write_code(kSndLoadSlot, &original, sizeof(original));
    log_line("inactive: Evict call patch failed, vtable restored");
    return;
  }
  installed = true;
  log_line("active: high %u MiB, low %u MiB, min age %u s, min size %u KiB, evict %u/pass, learn %d, "
           "%u hot sounds loaded",
           settings.high_bytes >> 20, settings.low_bytes >> 20, settings.min_age_ms / 1000, settings.min_size >> 10,
           settings.max_evict, settings.learn ? 1 : 0, static_cast<unsigned>(hot.size()));
}

void summary(const char* event) {
  AcquireSRWLockShared(&lock);
  const unsigned long r = reloads;
  const double mx = reload_max_ms, avg = reloads ? reload_total_ms / reloads : 0.0;
  const auto hot_count = static_cast<unsigned>(hot.size());
  ReleaseSRWLockShared(&lock);
  log_line("%s: evicted %lu (%.1f MiB) in %lu passes, loader busy %lu, reloads %lu (avg %.2f ms, max %.2f ms), "
           "hot %u, class peak %.1f MiB",
           event, evicted_total, evicted_bytes / 1048576.0, passes, loader_busy, r, avg, mx, hot_count,
           peak_bytes / 1048576.0);
}
#endif
} // namespace

#ifdef SOUNDFIX_SELFTEST
int main() {
  int failures = 0;
  auto check = [&](bool ok, const char* what) { if (!ok) { std::printf("FAIL %s\n", what); ++failures; } };
  Settings s;
  const std::uint32_t now = 10000000;
  Candidate old{3, now - 700000, 200000, false, false};
  check(eligible(old, now, s), "old loaded sound is eligible");
  Candidate c = old; c.state = 3 | 4; check(!eligible(c, now, s), "cacheOutLock");
  c = old; c.state = 1; check(!eligible(c, now, s), "queued, not loaded");
  c = old; c.stamp = now - 1000; check(!eligible(c, now, s), "too young");
  c = old; c.stamp = now + 5; check(!eligible(c, now, s), "stamp in the future");
  c = old; c.size = 1000; check(!eligible(c, now, s), "too small");
  c = old; c.playing = true; check(!eligible(c, now, s), "playing");
  c = old; c.hot = true; check(!eligible(c, now, s), "hot");
  check(!next_active(false, s.high_bytes, s), "not active at exactly high");
  check(next_active(false, s.high_bytes + 1, s), "starts above high");
  check(next_active(true, s.low_bytes + 1, s), "continues above low");
  check(!next_active(true, s.low_bytes, s), "stops at low");
  check(normalize("svm_15_hey.wav \r\n", 17) == "SVM_15_HEY.WAV", "normalize");
  std::printf(failures ? "selftest FAILED\n" : "selftest OK\n");
  return failures ? 1 : 0;
}
#else
BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) {
    self_module = module;
    if (GetModuleFileNameW(module, dir, MAX_PATH)) {
      if (wchar_t* slash = std::wcsrchr(dir, L'\\')) *slash = 0;
      wchar_t* slash = std::wcsrchr(dir, L'\\');
      if (slash && _wcsicmp(slash + 1, L"autorun") == 0) *slash = 0;
    }
  }
  return TRUE;
}

extern "C" __declspec(dllexport) void Game_Init() { install(); }
extern "C" __declspec(dllexport) void Game_SaveEnd() {
  if (installed) save_hot();
}
extern "C" __declspec(dllexport) void Game_Exit() {
  if (!installed) return;
  save_hot();
  summary("exit");
}
#endif
