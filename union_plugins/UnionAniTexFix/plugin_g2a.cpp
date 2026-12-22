// Union plugin for Gothic II NK 2.6 fix (any mod, any renderer): makes the engine's lookup of
// the current texture variant / animation frame fast.
//
// Problem (optymalizacja\FINDINGS.md 2026-11-10): a texture with variants or animation frames
// (names ..._V<n>_C<m>, ..._A<n>) is a linked list of zCTexture objects. zCTexture::GetAniTexture
// (0x005F35C0, called through zCMaterial::GetAniTexture 0x0064BA20 for every draw of such a
// material) walks it from the base texture: per channel ch = 0..2, if numAniFrames[ch]
// (base+0x7C) != 0, it follows nextFrame[ch] (cur+0x58) actAniFrame[ch] (base+0x70) times and
// stops early at the end of the chain. Variant number = number of steps. Mods with many head /
// body variants walk hundreds of objects per call (Kroniki Myrtany, measured in the renderer:
// ~4400 long lookups per second, ~930 steps each, longest chain 7665).
//
// Fix: the first 5 bytes of 0x005F35C0 become a jump to get_ani_texture below, which does the
// same walk but remembers the result per (base texture, 3 step counts). Walks of up to
// kDirectWalkSteps steps are done directly. Everything remembered is dropped whenever the engine
// may change a chain or free a texture; for that the entries of these functions are hooked
// (decompilation: the only writers of nextFrame[]):
//   zCTexture::~zCTexture 0x005F34A0, AddAniTex 0x005F3620, CreateTextureTile 0x005F7420,
//   static Load 0x005F36A0 - only when it called LoadSingle 0x005F4360 during that call (Load
//   links only textures it got from LoadSingle in the same call; a Load that returns an already
//   loaded texture, e.g. zCView::InsertBack every frame in the inventory, changes nothing).
// While one of these functions runs (also on the engine's resource loader thread), lookups are
// not remembered and nothing remembered is used: they walk like the original.
// If any of the six entries differs from the expected code - including a jump placed there by
// another component (e.g. a GD3D11 build with its own [AniTextureCache] Enabled=1, which hooks
// the same five functions) - the plugin stays inactive and changes nothing: it cannot know that
// the other hook stays for the whole process, and without its own hooks a remembered result
// could outlive a chain change.
//
// The returned texture is always the one the original code would return (the selftest runs the
// original machine code against this implementation; Verify=1 compares every remembered result
// with a fresh walk in the game).
//
// Settings (System\UnionAniTexFix.ini [Settings], all optional):
//   Mode=on (default) | off (no patch, exactly the original game)
//   Verify=0 | 1   test mode: every remembered result is compared with a fresh walk (slow)
//   ToggleKey=0    Windows key code that switches fix/original walk while playing (0 = none);
//                  sound: Windows "ding" = fix on, error sound = original walk
// Log: System\UnionAniTexFix.log (start, statistics at every load begin and at exit, toggles).
// Per-call cost: one jump; short chains: the walk itself; long chains: one lock + one table
// lookup instead of the walk. Nothing runs per frame.
#include <Windows.h>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

static_assert(sizeof(void*) == 4, "This source targets x86 only");

namespace {
// ---- engine layout / addresses (Gothic2.exe 2.6 fix, TimeDateStamp 0x3F966D87) ----
constexpr std::uint32_t kOffNextFrame = 0x58;    // zCTexture* nextFrame[3]
constexpr std::uint32_t kOffActAniFrame = 0x70;  // int actAniFrame[3]
constexpr std::uint32_t kOffAniFrames = 0x7C;    // int numAniFrames[3]
constexpr std::uint32_t kOffFlags = 0x88;        // bit 1 (& 2): has chains
constexpr std::uintptr_t kGetAniTexture = 0x005F35C0;

// Whole zCTexture::GetAniTexture (0x005F35C0..0x005F3615): position independent, no calls.
const std::uint8_t kGetAniTextureCode[] = {
    0x51, 0x8B, 0xC1, 0xF6, 0x80, 0x88, 0x00, 0x00, 0x00, 0x02, 0x74, 0x48, 0x53, 0x55, 0x56, 0xBD, 0xE8, 0xFF,
    0xFF, 0xFF, 0x57, 0x8D, 0x58, 0x70, 0x2B, 0xE8, 0xC7, 0x44, 0x24, 0x10, 0x03, 0x00, 0x00, 0x00, 0x8B, 0x4B,
    0x0C, 0x85, 0xC9, 0x74, 0x19, 0x8B, 0x33, 0x33, 0xD2, 0x85, 0xF6, 0x7E, 0x11, 0x8D, 0x3C, 0x2B, 0x8B, 0x0C,
    0x07, 0x85, 0xC9, 0x74, 0x07, 0x42, 0x3B, 0xD6, 0x8B, 0xC1, 0x7C, 0xF2, 0x8B, 0x4C, 0x24, 0x10, 0x83, 0xC3,
    0x04, 0x49, 0x89, 0x4C, 0x24, 0x10, 0x75, 0xD2, 0x5F, 0x5E, 0x5D, 0x5B, 0x59, 0xC3};

constexpr int kDirectWalkSteps = 4;  // up to this many steps: walk, no table
constexpr unsigned kTableSize = 4096;  // power of two
constexpr unsigned kProbe = 8;

// ---- lookup (pure; shared with the selftest) ----
struct Slot {
  unsigned generation;  // 0 = never used
  void* base;
  int steps[3];
  void* result;
};

struct Counters {
  unsigned long long lookups = 0, hits = 0, steps_walked = 0, steps_saved = 0, resets = 0, verify = 0, mismatches = 0;
  int longest = 0;
};

Slot table[kTableSize];                  // guarded by table_lock
unsigned table_generation = 0;           // guarded by table_lock; generation the counters saw last
Counters counters;                       // guarded by table_lock
SRWLOCK table_lock = SRWLOCK_INIT;
std::atomic<unsigned> generation{1};     // bumped by the engine hooks (any thread)
std::atomic<int> mutations_active{0};    // engine functions that change chains / free textures, running now
std::atomic<bool> fix_on{true};          // runtime toggle
bool verify_mode = false;

void invalidate() noexcept { generation.fetch_add(1); }

// Brackets an engine function that may change chains or free a texture. While any is running,
// no result is taken from or put into the table (a lookup racing with the writer behaves like
// the original walk racing with it).
void mutation_begin() noexcept {
  mutations_active.fetch_add(1);
  invalidate();
}
void mutation_end(bool changed) noexcept {
  if (changed) invalidate();
  mutations_active.fetch_sub(1);
}

// The walk of the original function for given step counts.
void* walk(void* base, const int steps[3]) noexcept {
  void* cur = base;
  for (int ch = 0; ch < 3; ++ch) {
    for (int i = 0; i < steps[ch]; ++i) {
      void* next = reinterpret_cast<void**>(static_cast<std::uint8_t*>(cur) + kOffNextFrame)[ch];
      if (!next) break;
      cur = next;
    }
  }
  return cur;
}

unsigned slot_hash(void* base, const int steps[3]) noexcept {
  std::uint32_t h = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(base)) >> 3;
  h = h * 0x9E3779B1u ^ static_cast<std::uint32_t>(steps[0]);
  h = h * 0x9E3779B1u ^ static_cast<std::uint32_t>(steps[1]);
  h = h * 0x9E3779B1u ^ static_cast<std::uint32_t>(steps[2]);
  h ^= h >> 15;
  return h & (kTableSize - 1);
}

// Same result as zCTexture::GetAniTexture(self). Replaces it (thiscall without arguments =
// fastcall with one argument: ecx = this, nothing on the stack).
void* __fastcall get_ani_texture(void* self) noexcept {
  const std::uint8_t* b = static_cast<const std::uint8_t*>(self);
  if (!(b[kOffFlags] & 2)) return self;
  const int* act = reinterpret_cast<const int*>(b + kOffActAniFrame);
  const int* num = reinterpret_cast<const int*>(b + kOffAniFrames);
  int steps[3];
  int total = 0;
  bool overflow = false;
  for (int ch = 0; ch < 3; ++ch) {
    steps[ch] = (num[ch] != 0 && act[ch] > 0) ? act[ch] : 0;
    if (steps[ch] > 0x3FFFFFFF - total) overflow = true; else total += steps[ch];
  }
  if (overflow || total <= kDirectWalkSteps || !fix_on.load(std::memory_order_relaxed) || mutations_active.load() != 0)
    return walk(self, steps);

  void* result = nullptr;
  bool found = false;
  const unsigned first = slot_hash(self, steps);
  AcquireSRWLockExclusive(&table_lock);
  const unsigned gen = generation.load();
  if (mutations_active.load() != 0) {  // a writer started: no table use (its begin already bumped the generation)
    ReleaseSRWLockExclusive(&table_lock);
    return walk(self, steps);
  }
  if (table_generation != gen) {
    table_generation = gen;
    ++counters.resets;
  }
  Slot* free_slot = nullptr;
  for (unsigned i = 0; i < kProbe; ++i) {
    Slot& s = table[(first + i) & (kTableSize - 1)];
    if (s.generation != gen) {
      if (!free_slot) free_slot = &s;
      continue;
    }
    if (s.base == self && s.steps[0] == steps[0] && s.steps[1] == steps[1] && s.steps[2] == steps[2]) {
      result = s.result;
      found = true;
      break;
    }
  }
  ++counters.lookups;
  if (total > counters.longest) counters.longest = total;
  if (found) {
    ++counters.hits;
    counters.steps_saved += static_cast<unsigned>(total);
    if (verify_mode) {
      ++counters.verify;
      void* fresh = walk(self, steps);
      if (fresh != result) {
        ++counters.mismatches;
        result = fresh;
      }
    }
  } else {
    result = walk(self, steps);
    counters.steps_walked += static_cast<unsigned>(total);
    // remember it only if no writer ran or started during the walk
    if (generation.load() == gen && mutations_active.load() == 0) {
      Slot& s = free_slot ? *free_slot : table[first];
      s.generation = gen;
      s.base = self;
      s.steps[0] = steps[0];
      s.steps[1] = steps[1];
      s.steps[2] = steps[2];
      s.result = result;
    }
  }
  ReleaseSRWLockExclusive(&table_lock);
  return result;
}

#ifndef ANITEXFIX_SELFTEST
// ---- plugin ----
constexpr std::uintptr_t kDestructor = 0x005F34A0;         // __thiscall zCTexture::~zCTexture()
constexpr std::uintptr_t kAddAniTex = 0x005F3620;          // void __thiscall AddAniTex(int, zCTexture*)
constexpr std::uintptr_t kCreateTextureTile = 0x005F7420;  // int __thiscall CreateTextureTile(zCTextureExchange*)
constexpr std::uintptr_t kLoad = 0x005F36A0;               // static zCTexture* __cdecl Load(zSTRING&, int)
constexpr std::uintptr_t kLoadSingle = 0x005F4360;         // static zCTexture* __cdecl LoadSingle(zSTRING&, int)

// First whole instructions (>= 5 bytes, position independent) of the hooked entries.
const std::uint8_t kDestructorEntry[] = {0x6A, 0xFF, 0x68, 0xCF, 0x93, 0x80, 0x00};         // push -1; push 008093CF
const std::uint8_t kAddAniTexEntry[] = {0x8B, 0x54, 0x24, 0x04, 0x8B, 0x44, 0x91, 0x58};   // mov edx,[esp+4]; mov eax,[ecx+edx*4+58h]
const std::uint8_t kCreateTextureTileEntry[] = {0x6A, 0xFF, 0x68, 0xFD, 0x98, 0x80, 0x00};  // push -1; push 008098FD
const std::uint8_t kLoadEntry[] = {0x64, 0xA1, 0x00, 0x00, 0x00, 0x00};                     // mov eax,fs:[0]
const std::uint8_t kLoadSingleEntry[] = {0x64, 0xA1, 0x00, 0x00, 0x00, 0x00};               // mov eax,fs:[0]

HMODULE self_module = nullptr;
wchar_t log_path[MAX_PATH] = L"";
bool mode_on = true;
UINT toggle_key = 0;
HHOOK key_hook = nullptr;
bool installed = false;
ULONGLONG since = 0;
std::atomic<unsigned> load_single_calls{0};

struct Site {
  std::uintptr_t at;
  const std::uint8_t* entry;
  std::size_t entry_len;
  const void* hook;
  const char* name;
  std::uint8_t* trampoline;  // runs the replaced instructions and continues
};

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
  wcscat_s(log_path, L"\\UnionAniTexFix.log");
  wchar_t ini[MAX_PATH];
  wcscpy_s(ini, dir);
  wcscat_s(ini, L"\\UnionAniTexFix.ini");
  if (GetPrivateProfileIntW(L"Settings", L"Log", 0, ini) == 0) log_path[0] = L'\0';  // Log=1: System\UnionAniTexFix.log
  wchar_t text[32] = L"";
  GetPrivateProfileStringW(L"Settings", L"Mode", L"on", text, 32, ini);
  mode_on = _wcsicmp(text, L"off") != 0;
  verify_mode = GetPrivateProfileIntW(L"Settings", L"Verify", 0, ini) != 0;
  toggle_key = GetPrivateProfileIntW(L"Settings", L"ToggleKey", 0, ini);
}

void report(const char* event) noexcept {
  if (!installed) return;
  Counters c;
  AcquireSRWLockExclusive(&table_lock);
  c = counters;
  ReleaseSRWLockExclusive(&table_lock);
  const double seconds = (GetTickCount64() - since) / 1000.0;
  note("%s: %.0f s, long lookups %llu, remembered %llu (%.1f%%), steps walked %llu, steps saved %llu, longest chain %d, "
       "resets %llu, verify %llu mismatches %llu, fix %s",
       event, seconds, c.lookups, c.hits, c.lookups ? 100.0 * c.hits / c.lookups : 0.0, c.steps_walked, c.steps_saved,
       c.longest, c.resets, c.verify, c.mismatches, fix_on.load() ? "on" : "off (original walk)");
}

// ---- engine hooks: drop everything remembered ----
Site sites[5];
enum { kSiteDestructor, kSiteAddAniTex, kSiteCreateTextureTile, kSiteLoad, kSiteLoadSingle };

void* __fastcall destructor_hook(void* self, void* edx) {
  mutation_begin();
  void* r = reinterpret_cast<void*(__fastcall*)(void*, void*)>(sites[kSiteDestructor].trampoline)(self, edx);
  mutation_end(true);
  return r;
}

void __fastcall add_ani_tex_hook(void* self, void* edx, int channel, void* texture) {
  mutation_begin();
  reinterpret_cast<void(__fastcall*)(void*, void*, int, void*)>(sites[kSiteAddAniTex].trampoline)(self, edx, channel, texture);
  mutation_end(true);
}

int __fastcall create_texture_tile_hook(void* self, void* edx, void* exchange) {
  mutation_begin();
  const int r = reinterpret_cast<int(__fastcall*)(void*, void*, void*)>(sites[kSiteCreateTextureTile].trampoline)(self, edx, exchange);
  mutation_end(true);
  return r;
}

// Load links chains only with textures it got from LoadSingle in the same call. A Load that
// returns an already loaded texture (every frame from zCView::InsertBack in the inventory)
// calls no LoadSingle and changes nothing: it must not drop what is remembered. A LoadSingle on
// any thread during this Load counts (more dropping than needed, never less).
void* __cdecl load_hook(void* name, int flags) {
  const unsigned before = load_single_calls.load();
  mutations_active.fetch_add(1);
  void* r = reinterpret_cast<void*(__cdecl*)(void*, int)>(sites[kSiteLoad].trampoline)(name, flags);
  mutation_end(load_single_calls.load() != before);
  return r;
}

// The first LoadSingle of a Load comes before that Load's first chain write, so the generation
// is bumped here already; the enclosing Load holds mutations_active until it returns.
void* __cdecl load_single_hook(void* name, int flags) {
  load_single_calls.fetch_add(1);
  invalidate();
  return reinterpret_cast<void*(__cdecl*)(void*, int)>(sites[kSiteLoadSingle].trampoline)(name, flags);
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

void put_jump(std::uint8_t* at, std::uintptr_t to) noexcept {
  at[0] = 0xE9;
  const std::int32_t rel = static_cast<std::int32_t>(to - (reinterpret_cast<std::uintptr_t>(at) + 5));
  std::memcpy(at + 1, &rel, 4);
}

void describe(std::uintptr_t at, std::size_t len, char (&text)[64]) noexcept {
  text[0] = 0;
  for (std::size_t i = 0; i < len && i < 16; ++i)
    std::snprintf(text + 3 * i, 4, "%02X ", reinterpret_cast<const std::uint8_t*>(at)[i]);
}

// Builds the trampoline of one site; false = not the expected code there.
bool prepare(Site& s, std::uint8_t* memory) noexcept {
  const auto* code = reinterpret_cast<const std::uint8_t*>(s.at);
  s.trampoline = memory;
  if (std::memcmp(code, s.entry, s.entry_len) == 0) {
    std::memcpy(memory, s.entry, s.entry_len);
    put_jump(memory + s.entry_len, s.at + s.entry_len);
    return true;
  }
  char found[64];
  describe(s.at, s.entry_len, found);
  if (code[0] == 0xE9) {  // somebody's entry jump: name the module it leads to
    std::int32_t rel;
    std::memcpy(&rel, code + 1, 4);
    const std::uintptr_t target = s.at + 5 + rel;
    HMODULE owner = nullptr;
    wchar_t path[MAX_PATH] = L"?";
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(target), &owner) && owner) {
      const DWORD n = GetModuleFileNameW(owner, path, MAX_PATH);
      if (!n || n >= MAX_PATH) wcscpy_s(path, L"?");
    }
    const wchar_t* file = std::wcsrchr(path, L'\\');
    note("already hooked: %s at 0x%08X jumps into %ls (if that is GD3D11 with [AniTextureCache] Enabled=1, the renderer "
         "already does this fix; set it to 0 there to use this plugin instead)",
         s.name, static_cast<unsigned>(s.at), file ? file + 1 : path);
  } else {
    note("differs: %s at 0x%08X, found %s", s.name, static_cast<unsigned>(s.at), found);
  }
  return false;
}

bool write_jump(std::uintptr_t at, const void* to, std::size_t len) noexcept {
  DWORD old = 0;
  if (!VirtualProtect(reinterpret_cast<void*>(at), len, PAGE_EXECUTE_READWRITE, &old)) return false;
  auto* p = reinterpret_cast<std::uint8_t*>(at);
  std::uint8_t jump[5];
  jump[0] = 0xE9;
  const std::int32_t rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(to) - (at + 5));
  std::memcpy(jump + 1, &rel, 4);
  // displacement first, opcode last is not atomic either; hooks are installed in Game_Init on
  // the game thread before any world or texture work of that thread continues
  std::memcpy(p, jump, 5);
  for (std::size_t i = 5; i < len; ++i) p[i] = 0x90;
  DWORD ignored = 0;
  VirtualProtect(reinterpret_cast<void*>(at), len, old, &ignored);
  FlushInstructionCache(GetCurrentProcess(), p, len);
  return true;
}

void install() noexcept {
  if (!compatible_image()) { note("inactive: unsupported Gothic2.exe (needs Gothic II NK 2.6 fix)"); return; }
  if (std::memcmp(reinterpret_cast<const void*>(kGetAniTexture), kGetAniTextureCode, sizeof(kGetAniTextureCode)) != 0) {
    char found[64];
    describe(kGetAniTexture, 16, found);
    note("inactive: zCTexture::GetAniTexture differs (already patched by another plugin?), found %s", found);
    return;
  }
  sites[kSiteDestructor] = {kDestructor, kDestructorEntry, sizeof(kDestructorEntry), &destructor_hook, "~zCTexture", nullptr};
  sites[kSiteAddAniTex] = {kAddAniTex, kAddAniTexEntry, sizeof(kAddAniTexEntry), &add_ani_tex_hook, "AddAniTex", nullptr};
  sites[kSiteCreateTextureTile] = {kCreateTextureTile, kCreateTextureTileEntry, sizeof(kCreateTextureTileEntry),
                                   &create_texture_tile_hook, "CreateTextureTile", nullptr};
  sites[kSiteLoad] = {kLoad, kLoadEntry, sizeof(kLoadEntry), &load_hook, "Load", nullptr};
  sites[kSiteLoadSingle] = {kLoadSingle, kLoadSingleEntry, sizeof(kLoadSingleEntry), &load_single_hook, "LoadSingle", nullptr};

  auto* memory = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
  if (!memory) { note("inactive: no memory for trampolines"); return; }
  bool ok = true;
  for (unsigned i = 0; i < 5; ++i) ok = prepare(sites[i], memory + 32 * i) && ok;
  if (!ok) {
    VirtualFree(memory, 0, MEM_RELEASE);
    note("inactive: nothing changed (see the lines above)");
    return;
  }
  DWORD old = 0;
  VirtualProtect(memory, 4096, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), memory, 4096);

  HMODULE pinned = nullptr;  // patches stay until process exit
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(&install), &pinned)) {
    note("inactive: pin failed");
    return;
  }
  // Order: the five "forget" hooks first (alone they only bump a counter), the lookup last.
  for (unsigned i = 0; i < 5; ++i) {
    if (!write_jump(sites[i].at, sites[i].hook, sites[i].entry_len)) {
      note("VirtualProtect failed at %s: lookup not patched (the hooks placed so far only count)", sites[i].name);
      return;
    }
  }
  if (!write_jump(kGetAniTexture, reinterpret_cast<const void*>(&get_ani_texture), 5)) {
    note("VirtualProtect failed at GetAniTexture: lookup not patched");
    return;
  }
  installed = true;
  note("active: zCTexture::GetAniTexture remembers chain walks longer than %d steps%s", kDirectWalkSteps,
       verify_mode ? ", VERIFY mode" : "");
}

LRESULT CALLBACK key_proc(int code, WPARAM removed, LPARAM lparam) {
  if (code == HC_ACTION && removed == PM_REMOVE) {
    const MSG* m = reinterpret_cast<const MSG*>(lparam);
    if (m->message == WM_KEYDOWN && m->wParam == toggle_key && !(m->lParam & (1 << 30))) {
      const bool on = !fix_on.load();
      fix_on.store(on);
      MessageBeep(on ? MB_OK : MB_ICONHAND);
      report(on ? "key: fix ON" : "key: fix OFF (original walk)");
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
  if (!mode_on) { note("mode off: no patch"); return; }
  install();
  if (!installed) return;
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
