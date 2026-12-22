// Union plugin for Gothic II NK 2.6 fix (any mod): makes the once-per-second search for routine
// NPCs near the player fast.
//
// Problem: oCSpawnManager::CheckInsertNpc (0x7780B0, every SPAWN_INSERTTIME_MAX = 1 s) asks
// oCRtnManager::CollidesWithWayBox (0x00776E90, its only caller is 0x00778639) for all NPCs whose
// routine "way box" touches the box around the player. The routine manager keeps every way box in
// three lists sorted by min x / min y / min z (list heads at this+0x34, +0x40, +0x4C; node: data
// +4, next +8; way box: min xyz +0, max xyz +0xC, npc +0x18, counter +0x1C). The original:
//   1. walks the x list (until min.x > query max.x), sets counter = 0 for every box it visits
//      and puts the boxes that overlap in x into a temporary LINKED LIST;
//   2. walks the y list (until min.y > query max.y) and, for every box that overlaps in y,
//      searches that linked list from its start; if found: counter + 1;
//   3. walks the z list the same way; a box found with counter == 2 after the increment adds its
//      NPC to the result list (new node at the head) unless a search through the whole result
//      list finds the NPC already there.
// Steps 2 and 3 are (boxes overlapping in y or z) x (boxes overlapping in x) pointer steps, and
// step 3 adds (results x results): quadratic. A mod with thousands of routine entries pays for
// that once per second in one frame.
//
// Fix: the first 7 bytes of 0x00776E90 jump to collides_with_way_box below: the same three
// walks in the same order with the same comparisons, counter writes and result nodes (allocated
// from the engine's list pool like the original), but "is this box in the x set" and "is this
// NPC already in the result" are hash lookups. Result list (content and order), return value and
// every way box counter are identical; the temporary linked list is not built.
// If the 506 bytes of the function differ from the expected ones (other exe, another patch),
// the plugin stays inactive and changes nothing.
//
// Settings (System\UnionWayBoxFix.ini [Settings], all optional):
//   Mode=on (default) | off (no patch, exactly the original game) | verify (test: every call
//        runs the original code too and compares result order, return value and all counters;
//        differences are logged and the original result is used)
//   ToggleKey=0   Windows key code that switches fix/original while playing (0 = none);
//                 sound: Windows "ding" = fix on, error sound = original
// Log: System\UnionWayBoxFix.log (start, statistics with call times at every load begin and at
// exit, toggles). Nothing runs per frame; the hooked function runs once per second.
#include <Windows.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <new>
#include <vector>

static_assert(sizeof(void*) == 4, "This source targets x86 only");

namespace {
// ---- engine layout (Gothic2.exe 2.6 fix) ----
constexpr std::uint32_t kListX = 0x34, kListY = 0x40, kListZ = 0x4C;  // oCRtnManager: first node of each sorted list
constexpr std::uint32_t kNodeData = 4, kNodeNext = 8;                 // zCListSort node
constexpr std::uint32_t kBoxNpc = 0x18, kBoxCounter = 0x1C;           // TRtn_WayBox (floats: min xyz at 0, max xyz at 0xC)
constexpr std::uint32_t kOutNext = 4;                                 // zCList<oCNpc>: data +0, next +4

void* field_ptr(void* obj, std::uint32_t off) { return *reinterpret_cast<void**>(static_cast<std::uint8_t*>(obj) + off); }
const float* box_floats(void* box) { return static_cast<const float*>(box); }
int& box_counter(void* box) { return *reinterpret_cast<int*>(static_cast<std::uint8_t*>(box) + kBoxCounter); }

// Set of pointers with O(1) reset (generation stamps); grows on demand (may throw bad_alloc).
// One vector of slots: a failed allocation leaves the set exactly as it was (strong guarantee),
// so a caught bad_alloc cannot leave it half resized for the next call.
class PtrSet {
 public:
  void begin(std::size_t expected) {
    std::size_t want = 64;
    while (want < expected * 2 + 16) want <<= 1;
    if (want > slots_.size()) {
      std::vector<Slot> fresh(want);  // may throw; nothing changed yet
      slots_.swap(fresh);
      gen_ = 0;
    }
    if (++gen_ == 0) {  // stamp wrapped
      for (Slot& s : slots_) s.gen = 0;
      gen_ = 1;
    }
    count_ = 0;
  }
  bool contains(void* p) const {
    const std::size_t mask = slots_.size() - 1;
    for (std::size_t i = hash(p) & mask;; i = (i + 1) & mask) {
      if (slots_[i].gen != gen_) return false;
      if (slots_[i].key == p) return true;
    }
  }
  // true if newly inserted
  bool insert(void* p) {
    if ((count_ + 1) * 2 > slots_.size()) grow();
    return place(slots_, gen_, p) ? (++count_, true) : false;
  }

 private:
  struct Slot {
    void* key = nullptr;
    unsigned gen = 0;
  };
  static std::size_t hash(void* p) {
    std::uint32_t h = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(p)) >> 3;
    h *= 0x9E3779B1u;
    return h ^ (h >> 15);
  }
  static bool place(std::vector<Slot>& slots, unsigned gen, void* p) noexcept {
    const std::size_t mask = slots.size() - 1;
    for (std::size_t i = hash(p) & mask;; i = (i + 1) & mask) {
      if (slots[i].gen != gen) {
        slots[i].gen = gen;
        slots[i].key = p;
        return true;
      }
      if (slots[i].key == p) return false;
    }
  }
  void grow() {
    std::vector<Slot> bigger(slots_.size() * 2);  // may throw; nothing changed yet
    for (const Slot& s : slots_)
      if (s.gen == gen_) place(bigger, 1, s.key);
    slots_.swap(bigger);
    gen_ = 1;
  }
  std::vector<Slot> slots_;
  unsigned gen_ = 0;
  std::size_t count_ = 0;
};

struct Work {
  std::vector<void*> x_boxes;  // boxes overlapping in x, in list order
  PtrSet in_x;
  PtrSet in_result;
};

struct CallInfo {
  unsigned visited_x = 0, in_x = 0, overlap_y = 0, overlap_z = 0, added = 0;
};

// Same result as oCRtnManager::CollidesWithWayBox(self, query, out). 'alloc' returns a new
// zCList<oCNpc> node from the engine's list pool. Throws std::bad_alloc only BEFORE the first
// change of 'out' (the caller then runs the original, which starts by redoing the x walk).
// Comparisons as in the original (x87 fcomp + flag tests): "stop" when box.min > query.max,
// "overlaps" when NOT (box.max < query.min) - both also in the same way for NaN.
int collides_core(void* self, const float* query, void* out, void* (*alloc)(), Work& work, CallInfo& info) {
  const float qmin_x = query[0], qmin_y = query[1], qmin_z = query[2];
  const float qmax_x = query[3], qmax_y = query[4], qmax_z = query[5];

  // 1. x list: reset counters, collect the x set
  work.x_boxes.clear();
  for (void* node = field_ptr(self, kListX); node;) {
    void* box = field_ptr(node, kNodeData);
    node = field_ptr(node, kNodeNext);
    box_counter(box) = 0;
    ++info.visited_x;
    if (box_floats(box)[0] > qmax_x) break;
    if (!(box_floats(box)[3] < qmin_x)) work.x_boxes.push_back(box);
  }
  info.in_x = static_cast<unsigned>(work.x_boxes.size());
  work.in_x.begin(work.x_boxes.size());
  for (void* box : work.x_boxes) work.in_x.insert(box);
  // NPCs already in the result list count as "already there", like the original's search
  std::size_t existing = 0;
  for (void* n = field_ptr(out, kOutNext); n; n = field_ptr(n, kOutNext)) ++existing;
  work.in_result.begin(existing + work.x_boxes.size());
  for (void* n = field_ptr(out, kOutNext); n; n = field_ptr(n, kOutNext)) work.in_result.insert(field_ptr(n, 0));
  // (no allocation of ours below this line)

  // 2. y list
  for (void* node = field_ptr(self, kListY); node;) {
    void* box = field_ptr(node, kNodeData);
    node = field_ptr(node, kNodeNext);
    if (box_floats(box)[1] > qmax_y) break;
    if (!(box_floats(box)[4] < qmin_y)) {
      ++info.overlap_y;
      if (work.in_x.contains(box)) ++box_counter(box);
    }
  }

  // 3. z list
  for (void* node = field_ptr(self, kListZ); node;) {
    void* box = field_ptr(node, kNodeData);
    node = field_ptr(node, kNodeNext);
    if (box_floats(box)[2] > qmax_z) break;
    if (!(box_floats(box)[5] < qmin_z)) {
      ++info.overlap_z;
      if (!work.in_x.contains(box)) continue;
      if (++box_counter(box) != 2) continue;
      void* npc = field_ptr(box, kBoxNpc);
      // a second way box of an NPC that is already in the result: PtrSet::insert returns false
      // without growing (the set was sized for existing + all x boxes)
      if (!work.in_result.insert(npc)) continue;
      void** fresh = static_cast<void**>(alloc());
      fresh[0] = npc;
      fresh[1] = field_ptr(out, kOutNext);
      *reinterpret_cast<void**>(static_cast<std::uint8_t*>(out) + kOutNext) = fresh;
      ++info.added;
    }
  }

  int count = 0;
  for (void* n = field_ptr(out, kOutNext); n; n = field_ptr(n, kOutNext)) ++count;
  return count > 0 ? 1 : 0;
}

#ifndef WAYBOXFIX_SELFTEST
// ---- plugin ----
constexpr std::uintptr_t kCollidesWithWayBox = 0x00776E90;  // int __thiscall (zTBBox3D&, zCList<oCNpc>&), ret 8
constexpr std::size_t kFunctionLength = 506;                // up to and including "ret 8" at 0x00777087
constexpr std::uint64_t kFunctionHash = 0x957E93D058DAD3CEull;  // FNV-1a 64 of those bytes in Gothic2.exe 2.6 fix
const std::uint8_t kEntry[] = {0x6A, 0xFF, 0x68, 0x28, 0x87, 0x82, 0x00};  // push -1; push 00828728
constexpr std::uintptr_t kPoolAlloc = 0x005664E0;  // void* __thiscall zCMemPoolBase::Alloc()
constexpr std::uintptr_t kPoolFree = 0x00566680;   // void __thiscall zCMemPoolBase::Free(void*)
constexpr std::uintptr_t kListPool = 0x008D8398;   // pool of zCList nodes used by the function

enum class Mode { off, on, verify };

HMODULE self_module = nullptr;
wchar_t log_path[MAX_PATH] = L"";
Mode mode = Mode::on;
bool fix_on = true;  // runtime toggle (game thread)
UINT toggle_key = 0;
HHOOK key_hook = nullptr;
bool installed = false;
std::uint8_t* trampoline = nullptr;  // original entry instructions + jump back
ULONGLONG since = 0;
double qpc_to_us = 0.0;
Work work;

struct Stats {
  unsigned long long calls = 0, fast = 0, original = 0, fallbacks = 0, verified = 0, mismatches = 0;
  unsigned long long sum_visited_x = 0, sum_in_x = 0, sum_overlap_y = 0, sum_overlap_z = 0, sum_added = 0;
  unsigned max_in_x = 0;
  double fast_us = 0, original_us = 0, max_fast_us = 0, max_original_us = 0;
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
  wcscat_s(log_path, L"\\UnionWayBoxFix.log");
  wchar_t ini[MAX_PATH];
  wcscpy_s(ini, dir);
  wcscat_s(ini, L"\\UnionWayBoxFix.ini");
  if (GetPrivateProfileIntW(L"Settings", L"Log", 0, ini) == 0) log_path[0] = L'\0';  // Log=1: System\UnionWayBoxFix.log
  wchar_t text[32] = L"";
  GetPrivateProfileStringW(L"Settings", L"Mode", L"on", text, 32, ini);
  mode = _wcsicmp(text, L"off") == 0 ? Mode::off : (_wcsicmp(text, L"verify") == 0 ? Mode::verify : Mode::on);
  toggle_key = GetPrivateProfileIntW(L"Settings", L"ToggleKey", 0, ini);
}

double now_us() noexcept {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return static_cast<double>(t.QuadPart) * qpc_to_us;
}

void report(const char* event) noexcept {
  if (!installed) return;
  const double seconds = (GetTickCount64() - since) / 1000.0;
  const double n = stats.calls ? static_cast<double>(stats.calls) : 1.0;
  note("%s: %.0f s, calls %llu (fix %llu, original %llu, fallbacks %llu); per call: x list visited %.0f, in x set %.0f "
       "(max %u), overlapping y %.0f, z %.0f, NPCs added %.1f; time fix avg %.1f us max %.0f, original avg %.1f us max "
       "%.0f; verified %llu MISMATCHES %llu; fix %s",
       event, seconds, stats.calls, stats.fast, stats.original, stats.fallbacks, stats.sum_visited_x / n, stats.sum_in_x / n,
       stats.max_in_x, stats.sum_overlap_y / n, stats.sum_overlap_z / n, stats.sum_added / n,
       stats.fast ? stats.fast_us / stats.fast : 0.0, stats.max_fast_us,
       stats.original ? stats.original_us / stats.original : 0.0, stats.max_original_us, stats.verified, stats.mismatches,
       fix_on ? "on" : "off (original)");
}

void* pool_alloc() { return reinterpret_cast<void*(__thiscall*)(void*)>(kPoolAlloc)(reinterpret_cast<void*>(kListPool)); }
void pool_free(void* node) {
  reinterpret_cast<void(__thiscall*)(void*, void*)>(kPoolFree)(reinterpret_cast<void*>(kListPool), node);
}

int call_original(void* self, const float* query, void* out) {
  return reinterpret_cast<int(__thiscall*)(void*, const float*, void*)>(trampoline)(self, query, out);
}

// Verify mode: counters of every way box (x list holds all of them), in list order.
void snapshot_counters(void* self, std::vector<int>& into) {
  into.clear();
  for (void* node = field_ptr(self, kListX); node; node = field_ptr(node, kNodeNext))
    into.push_back(box_counter(field_ptr(node, kNodeData)));
}

int timed_original(void* self, const float* query, void* out) {
  const double t0 = now_us();
  const int r = call_original(self, query, out);
  const double us = now_us() - t0;
  ++stats.original;
  stats.original_us += us;
  if (us > stats.max_original_us) stats.max_original_us = us;
  return r;
}

// Replaces the function (thiscall with two stack arguments == fastcall with unused edx).
int __fastcall collides_with_way_box(void* self, void* /*edx*/, const float* query, void* out) {
  ++stats.calls;
  if (!fix_on) return timed_original(self, query, out);

  if (mode == Mode::verify) {
    // The original runs on the caller's list (its result is what the game gets); the fix then
    // runs on a scratch list that starts with the same content the caller's list had.
    // Scratch list of engine pool nodes; every node goes back to the pool on any exit.
    struct Scratch {
      void* head[2] = {nullptr, nullptr};  // zCList head: data, next
      ~Scratch() {
        for (void* n = head[1]; n;) {
          void* next = field_ptr(n, kOutNext);
          pool_free(n);
          n = next;
        }
      }
    };
    bool original_done = false;
    int r_original = 0;
    try {
      std::vector<void*> before, expected, got;
      for (void* n = field_ptr(out, kOutNext); n; n = field_ptr(n, kOutNext)) before.push_back(field_ptr(n, 0));
      r_original = timed_original(self, query, out);
      original_done = true;  // from here on the game's result is final; the rest only checks
      for (void* n = field_ptr(out, kOutNext); n; n = field_ptr(n, kOutNext)) expected.push_back(field_ptr(n, 0));
      std::vector<int> counters_original, counters_fix;
      snapshot_counters(self, counters_original);
      // Whatever the check below does to the counters (also when it runs out of memory half
      // way), the engine keeps exactly the counters the original left.
      struct RestoreCounters {
        void* self;
        const std::vector<int>& saved;
        ~RestoreCounters() {
          std::size_t i = 0;
          for (void* node = field_ptr(self, kListX); node && i < saved.size(); node = field_ptr(node, kNodeNext), ++i)
            box_counter(field_ptr(node, kNodeData)) = saved[i];
        }
      } restore_counters{self, counters_original};

      Scratch scratch_list;
      void** scratch = scratch_list.head;
      for (std::size_t i = before.size(); i-- > 0;) {  // rebuild the same order
        void** node = static_cast<void**>(pool_alloc());
        node[0] = before[i];
        node[1] = scratch[1];
        scratch[1] = node;
      }
      CallInfo info;
      const double t0 = now_us();
      const int r_fix = collides_core(self, query, scratch, &pool_alloc, work, info);
      const double us = now_us() - t0;
      ++stats.fast;
      stats.fast_us += us;
      if (us > stats.max_fast_us) stats.max_fast_us = us;
      for (void* n = scratch[1]; n; n = field_ptr(n, kOutNext)) got.push_back(field_ptr(n, 0));
      snapshot_counters(self, counters_fix);
      stats.sum_visited_x += info.visited_x;
      stats.sum_in_x += info.in_x;
      stats.sum_overlap_y += info.overlap_y;
      stats.sum_overlap_z += info.overlap_z;
      stats.sum_added += info.added;
      if (info.in_x > stats.max_in_x) stats.max_in_x = info.in_x;
      ++stats.verified;
      if (r_fix != r_original || got != expected || counters_fix != counters_original) {
        if (++stats.mismatches <= 20)
          note("MISMATCH %llu: return %d vs original %d, result %zu vs %zu NPCs (%s), counters %s", stats.mismatches, r_fix,
               r_original, got.size(), expected.size(), got == expected ? "same" : "DIFFERENT",
               counters_fix == counters_original ? "same" : "DIFFERENT");
      }
      return r_original;
    } catch (const std::bad_alloc&) {
      ++stats.fallbacks;
      // out of memory while checking: the original's result stands; it must not run twice
      // (a second run would add nothing but would be a second pass over the counters)
      if (original_done) return r_original;
      return call_original(self, query, out);
    }
  }

  CallInfo info;
  int result;
  const double t0 = now_us();
  try {
    result = collides_core(self, query, out, &pool_alloc, work, info);
  } catch (const std::bad_alloc&) {
    ++stats.fallbacks;  // thrown before 'out' was touched; the original redoes the x walk itself
    return timed_original(self, query, out);
  }
  const double us = now_us() - t0;
  ++stats.fast;
  stats.fast_us += us;
  if (us > stats.max_fast_us) stats.max_fast_us = us;
  stats.sum_visited_x += info.visited_x;
  stats.sum_in_x += info.in_x;
  stats.sum_overlap_y += info.overlap_y;
  stats.sum_overlap_z += info.overlap_z;
  stats.sum_added += info.added;
  if (info.in_x > stats.max_in_x) stats.max_in_x = info.in_x;
  return result;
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
  const auto* code = reinterpret_cast<const std::uint8_t*>(kCollidesWithWayBox);
  std::uint64_t hash = 0xCBF29CE484222325ull;
  for (std::size_t i = 0; i < kFunctionLength; ++i) hash = (hash ^ code[i]) * 0x100000001B3ull;
  if (hash != kFunctionHash || std::memcmp(code, kEntry, sizeof(kEntry)) != 0) {
    note("inactive: oCRtnManager::CollidesWithWayBox differs from Gothic2.exe 2.6 fix (first bytes %02X %02X %02X %02X %02X; "
         "already patched by another plugin?), nothing changed",
         code[0], code[1], code[2], code[3], code[4]);
    return;
  }
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);
  qpc_to_us = 1000000.0 / static_cast<double>(freq.QuadPart);

  auto* memory = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
  if (!memory) { note("inactive: no memory for the trampoline"); return; }
  std::memcpy(memory, kEntry, sizeof(kEntry));
  memory[sizeof(kEntry)] = 0xE9;
  const std::int32_t back = static_cast<std::int32_t>((kCollidesWithWayBox + sizeof(kEntry)) -
                                                      (reinterpret_cast<std::uintptr_t>(memory) + sizeof(kEntry) + 5));
  std::memcpy(memory + sizeof(kEntry) + 1, &back, 4);
  DWORD old = 0;
  VirtualProtect(memory, 4096, PAGE_EXECUTE_READ, &old);
  FlushInstructionCache(GetCurrentProcess(), memory, 4096);
  trampoline = memory;

  HMODULE pinned = nullptr;  // the patch stays until process exit
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(&install), &pinned)) {
    note("inactive: pin failed");
    return;
  }
  auto* at = reinterpret_cast<std::uint8_t*>(kCollidesWithWayBox);
  if (!VirtualProtect(at, sizeof(kEntry), PAGE_EXECUTE_READWRITE, &old)) { note("inactive: VirtualProtect failed"); return; }
  std::uint8_t jump[sizeof(kEntry)];
  jump[0] = 0xE9;
  const std::int32_t rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(&collides_with_way_box) -
                                                     (kCollidesWithWayBox + 5));
  std::memcpy(jump + 1, &rel, 4);
  jump[5] = 0x90;
  jump[6] = 0x90;
  std::memcpy(at, jump, sizeof(jump));  // Game_Init, game thread: the function is not running
  DWORD ignored = 0;
  VirtualProtect(at, sizeof(kEntry), old, &ignored);
  FlushInstructionCache(GetCurrentProcess(), at, sizeof(kEntry));
  installed = true;
  note("active: oCRtnManager::CollidesWithWayBox replaced%s", mode == Mode::verify ? ", VERIFY mode (original runs too)" : "");
}

LRESULT CALLBACK key_proc(int code, WPARAM removed, LPARAM lparam) {
  if (code == HC_ACTION && removed == PM_REMOVE) {
    const MSG* m = reinterpret_cast<const MSG*>(lparam);
    if (m->message == WM_KEYDOWN && m->wParam == toggle_key && !(m->lParam & (1 << 30))) {
      fix_on = !fix_on;
      MessageBeep(fix_on ? MB_OK : MB_ICONHAND);
      report(fix_on ? "key: fix ON" : "key: fix OFF (original)");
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
