// Union plugin for Gothic II NK 2.6 fix (any mod): builds the engine's ray acceleration trees
// ("RayTurbo") for the big BSP leaves of the world while the world is being loaded, instead of
// in the middle of play.
//
// Engine behaviour (Gothic2.exe 2.6 fix, decompilation + disassembly):
//   zCBspBase::RayIntersection 0x5321F0, nearest-hit branch (0x53243E..0x532499): for a BSP leaf
//   with more polygons than zCRayTurboAdmin::s_iPolyTreshold (int at 0x89FE9C, Gothic.ini
//   [ENGINE] zRayTurboPolyTreshold, Kroniki: 500) it looks the leaf up in the admin's hash map
//   (object 0x8D7E70, zTRayTurboValMap<zCBspNode*,zCRayTurbo*>::GetAt 0x53BC20) and, when not
//   found, calls zCRayTurboAdmin::CreateRayTurboItem 0x53AA00: new zCRayTurbo, copy of the leaf's
//   polygon list (leaf+0x1C, count +0x20), zCMeshOctreeNode::Build(polys, threshold / 6), insert
//   into the map. The tree is then used for this and every later ray through that leaf.
//   The map is emptied only in zCBspTree::DisposeTree (inlined release at 0x52BE30..), i.e. when
//   the world goes away. So every big leaf costs one Build (measured: 20-35 ms each in the town,
//   HitchLog 2026-11-11) the first time a ray of AI / physics / camera passes through it.
// This plugin, at the end of loading a world, calls the same CreateRayTurboItem for every leaf of
// the world's BSP tree (world+0x1AC: leafList +0x18, numLeafs +0x20, leaf size 0x5C, node type
// +0x24 == 1) that passes the same threshold test and is not in the map yet - exactly the item
// the engine would create on the first ray. Ray results are unchanged (same tree from the same
// input); what changes: loading takes longer, and trees also exist for leaves no ray ever
// reaches (memory). Builds stop when free address space falls below MinFreeMB or the private
// memory grew by MaxMB. The engine function does not check allocation failure (operator new
// result used unchecked at 0x53AB35, Build children 0x53B77B..): out of memory crashes it the same
// way as the engine's own lazy build would, so the budget must stay well inside the free memory.
//
// Settings (System\UnionRayTurboPrebuild.ini [Settings], all optional):
//   Mode=count (default: original game; logs every build during play with time and memory, and at
//        each load end how many leaves would be prebuilt) | prebuild (the fix) | off (no patch)
//   Keep=1          1 (default) = the fix for the real cause found 2026-11-14: a disposed world without big
//                   leaves (inventory item rendering) no longer empties the map (see dispose_tree);
//                   0 = original
//   LogFrameMs=3    log frames whose builds took at least this many ms in total (first 200 per load)
//   MaxMB=150       prebuild stops after the private memory grew by this much
//   MinFreeMB=700   prebuild stops when the process has less free virtual address space
//   LogBuildsMs=5   log every build during play that takes at least this many ms (0 = none)
//   Log=0           1 = write System\UnionRayTurboPrebuild.log. Nothing runs per frame.
#include <Windows.h>
#include <psapi.h>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>

static_assert(sizeof(void*) == 4, "This source targets x86 only");

namespace {
constexpr std::uintptr_t kCreateItem = 0x0053AA00;  // zCRayTurbo* __thiscall zCRayTurboAdmin::CreateRayTurboItem(zCBspNode*), ret 4
constexpr std::uintptr_t kGetAt = 0x0053BC20;       // int __thiscall zTRayTurboValMap::GetAt(zCBspNode* const&, zCRayTurbo*&), ret 8
constexpr std::uintptr_t kGetInstance = 0x0053A970;  // zCRayTurboAdmin& zCRayTurboAdmin::GetInstance() (static init, returns 0x8D7E70)
constexpr std::uintptr_t kThreshold = 0x0089FE9C;   // int zCRayTurboAdmin::s_iPolyTreshold
constexpr std::uintptr_t kOgame = 0x00AB0884;       // oCGame* ogame
constexpr std::uint32_t kSessionWorld = 0x08;       // zCSession::world (zCSession::GetWorld 0x5DECF0: mov eax,[ecx+8])
constexpr std::uint32_t kWorldBspTree = 0x1AC;      // zCWorld::bspTree (zCVob::EndMovement: lea ecx,[world+1AC] -> AdjustVob)
constexpr std::uint32_t kTreeLeafList = 0x18, kTreeNumLeafs = 0x20, kLeafSize = 0x5C;
constexpr std::uint32_t kTreeNodeList = 0x14, kTreeNumNodes = 0x1C, kNodeSize = 0x4C;  // LoadBIN: nodes step 0x4C
constexpr std::uint32_t kNodeNumPolys = 0x20, kNodeType = 0x24;

// first bytes of every engine function the plugin calls or hooks (fingerprint)
const std::uint8_t kCreateEntry[] = {0x6A, 0xFF, 0x68, 0xA9, 0xED, 0x7F, 0x00};  // push -1; push 007FEDA9 (hooked: 7 bytes)
const std::uint8_t kCreateAfter[] = {0x64, 0xA1, 0x00, 0x00, 0x00, 0x00};
const std::uint8_t kGetAtBytes[] = {0x56, 0x57, 0x8B, 0x79, 0x08, 0x85, 0xFF};
const std::uint8_t kGetInstanceBytes[] = {0x8A, 0x0D, 0x90, 0x49, 0x8D, 0x00, 0xB0, 0x01};

constexpr std::uintptr_t kDisposeTree = 0x0052BCD0;   // void __thiscall zCBspTree::DisposeTree()
const std::uint8_t kDisposeEntry[] = {0x51, 0x55, 0x56, 0x8B, 0xF1};  // push ecx; push ebp; push esi; mov esi,ecx
const std::uint8_t kDisposeAfter[] = {0x8B, 0x46, 0x0C, 0x33, 0xED};  // mov eax,[esi+C]; xor ebp,ebp
constexpr std::uintptr_t kReleaseInline = 0x0052BE2B;  // inlined RayTurbo release in DisposeTree
const std::uint8_t kReleaseBytes[] = {0xA0, 0x90, 0x49, 0x8D, 0x00, 0xA8, 0x01, 0x75, 0x22};  // mov al,[8D4990]; test al,1; jne
constexpr std::uintptr_t kMap = 0x008D7E70;            // admin = hash map: buckets +0, allocated +4, count +8
constexpr std::uintptr_t kDeleteArray = 0x00565F80;    // operator delete[] (jmp free), used by the release at 0x52BEBB

enum class Mode { off, count, prebuild };

HMODULE self_module = nullptr;
wchar_t log_path[MAX_PATH] = L"";
Mode mode = Mode::count;  // only an explicit Mode=prebuild in the ini enables building
constexpr std::uintptr_t kAdminGuard = 0x008D4990;  // static-init guard byte, bit 0 = admin 0x8D7E70 constructed
unsigned min_free_mb = 700;
unsigned log_builds_ms = 5;
bool installed = false;
DWORD main_thread = 0;
std::uint8_t* trampoline = nullptr;
double qpc_to_ms = 0.0;
bool in_prebuild = false;

struct Stats {
  unsigned long long builds = 0, polys = 0;
  double ms = 0, max_ms = 0, kb = 0;
} play, total_play;
unsigned max_mb = 150;
bool keep = true;  // Keep=0 in the ini restores the original
unsigned log_frame_ms = 3;
std::uint8_t* dispose_tramp = nullptr;
unsigned long long disposals_cleared = 0, trees_lost = 0, disposals_kept = 0, keep_failed = 0;
unsigned dispose_lines = 0, frame_lines = 0;
struct FrameStats {
  unsigned builds = 0;
  double ms = 0;
} frame;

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
  if (!system_folder(dir) || std::wcslen(dir) + 40 >= MAX_PATH) return;
  wcscpy_s(log_path, dir);
  wcscat_s(log_path, L"\\UnionRayTurboPrebuild.log");
  wchar_t ini[MAX_PATH];
  wcscpy_s(ini, dir);
  wcscat_s(ini, L"\\UnionRayTurboPrebuild.ini");
  if (GetPrivateProfileIntW(L"Settings", L"Log", 0, ini) == 0) log_path[0] = L'\0';  // Log=1: System\UnionRayTurboPrebuild.log
  wchar_t text[32] = L"";
  GetPrivateProfileStringW(L"Settings", L"Mode", L"count", text, 32, ini);
  mode = _wcsicmp(text, L"off") == 0 ? Mode::off : (_wcsicmp(text, L"prebuild") == 0 ? Mode::prebuild : Mode::count);
  min_free_mb = GetPrivateProfileIntW(L"Settings", L"MinFreeMB", 700, ini);
  max_mb = GetPrivateProfileIntW(L"Settings", L"MaxMB", 150, ini);
  keep = GetPrivateProfileIntW(L"Settings", L"Keep", 1, ini) != 0;
  log_frame_ms = GetPrivateProfileIntW(L"Settings", L"LogFrameMs", 3, ini);
  log_builds_ms = GetPrivateProfileIntW(L"Settings", L"LogBuildsMs", 5, ini);
}

double now_ms() noexcept {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return static_cast<double>(t.QuadPart) * qpc_to_ms;
}

template <class T>
T read(std::uintptr_t address) {
  T v;
  std::memcpy(&v, reinterpret_cast<const void*>(address), sizeof(T));
  return v;
}

unsigned free_virtual_mb() noexcept {
  MEMORYSTATUSEX m{};
  m.dwLength = sizeof(m);
  if (!GlobalMemoryStatusEx(&m)) return 0;
  return static_cast<unsigned>(m.ullAvailVirtual >> 20);
}

using CreateFn = void*(__fastcall*)(void* admin, void* edx, void* leaf);

// thiscall with one stack argument == fastcall with an unused edx
SIZE_T private_bytes() noexcept {
  PROCESS_MEMORY_COUNTERS_EX m{};
  m.cb = sizeof(m);
  if (!K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&m), sizeof(m))) return 0;
  return m.PrivateUsage;
}

void* __fastcall create_item(void* admin, void* edx, void* leaf) {
  const auto call = reinterpret_cast<CreateFn>(trampoline);
  if (in_prebuild || GetCurrentThreadId() != main_thread) return call(admin, edx, leaf);
  const SIZE_T m0 = private_bytes();
  const double t0 = now_ms();
  void* result = call(admin, edx, leaf);
  const double ms = now_ms() - t0;
  const double kb = (static_cast<double>(private_bytes()) - static_cast<double>(m0)) / 1024.0;  // rough: heap may reuse free blocks
  const int polys = read<int>(reinterpret_cast<std::uintptr_t>(leaf) + kNodeNumPolys);
  ++play.builds;
  play.polys += polys;
  play.ms += ms;
  play.kb += kb;
  if (ms > play.max_ms) play.max_ms = ms;
  ++frame.builds;
  frame.ms += ms;
  if (log_builds_ms && ms >= log_builds_ms)
    note("build during play: leaf %p, %d polygons, %.1f ms, private memory %+.0f KB", leaf, polys, ms, kb);
  return result;
}

void report_play(const char* event) noexcept {
  if (!installed) return;
  note("%s: builds during play since last load %llu (%.0f ms, max %.1f ms, %llu polygons, private memory %+.1f MB)", event,
       play.builds, play.ms, play.max_ms, play.polys, play.kb / 1024.0);
  total_play.builds += play.builds;
  total_play.ms += play.ms;
  play = Stats{};
}

// Builds every item the engine would build lazily. Main thread, end of loading.
// In count mode only counts (what would be built, how many polygons) and builds nothing.
void prebuild(const char* what) noexcept {
  if (!installed || GetCurrentThreadId() != main_thread) return;
  const bool build = mode == Mode::prebuild;
  const std::uintptr_t game = read<std::uintptr_t>(kOgame);
  if (!game) { note("%s: no game object, nothing built", what); return; }
  const std::uintptr_t world = read<std::uintptr_t>(game + kSessionWorld);
  if (!world) { note("%s: no world, nothing built", what); return; }
  const std::uintptr_t tree = world + kWorldBspTree;
  const std::uintptr_t leaves = read<std::uintptr_t>(tree + kTreeLeafList);
  const int num_leaves = read<int>(tree + kTreeNumLeafs);
  const int threshold = read<int>(kThreshold);
  if (!leaves || num_leaves <= 0 || threshold < 1) {
    note("%s: leaves %d, threshold %d: nothing to build", what, num_leaves, threshold);
    return;
  }
  // count mode must not run the engine's static init: without it no item exists yet
  const bool admin_exists = (read<std::uint8_t>(kAdminGuard) & 1) != 0;
  void* admin = (build || admin_exists) ? reinterpret_cast<void*(__cdecl*)()>(kGetInstance)() : nullptr;
  const auto get_at = reinterpret_cast<int(__fastcall*)(void*, void*, void* const*, void**)>(kGetAt);
  PROCESS_MEMORY_COUNTERS_EX mem_before{}, mem_after{};
  mem_before.cb = mem_after.cb = sizeof(mem_before);
  K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem_before), sizeof(mem_before));
  const unsigned free_before = free_virtual_mb();
  int big = 0, built = 0, present = 0, not_leaf = 0, missing = 0;
  unsigned long long polys = 0, missing_polys = 0;
  double max_ms = 0;
  const char* stopped = "";
  const double t0 = now_ms();
  in_prebuild = true;
  for (int i = 0; i < num_leaves; ++i) {
    void* leaf = reinterpret_cast<void*>(leaves + static_cast<std::uintptr_t>(i) * kLeafSize);
    const std::uintptr_t a = reinterpret_cast<std::uintptr_t>(leaf);
    if (read<int>(a + kNodeType) != 1) { ++not_leaf; continue; }
    const int n = read<int>(a + kNodeNumPolys);
    if (n <= threshold) continue;  // same test as RayIntersection (0x53244C: setg)
    ++big;
    void* existing = nullptr;
    if (admin && get_at(admin, nullptr, &leaf, &existing) && existing) { ++present; continue; }
    ++missing;
    missing_polys += n;
    if (!build || *stopped) continue;
    if (free_virtual_mb() < min_free_mb) { stopped = ", STOPPED: free address space below MinFreeMB"; continue; }
    if (private_bytes() > mem_before.PrivateUsage + static_cast<SIZE_T>(max_mb) * 1048576u) {
      stopped = ", STOPPED: MaxMB reached";
      continue;
    }
    const double b0 = now_ms();
    reinterpret_cast<CreateFn>(kCreateItem)(admin, nullptr, leaf);  // through the hook (counted as prebuild)
    const double ms = now_ms() - b0;
    if (ms > max_ms) max_ms = ms;
    ++built;
    polys += n;
  }
  in_prebuild = false;
  const double ms = now_ms() - t0;
  K32GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&mem_after), sizeof(mem_after));
  note("%s: leaves %d, over threshold (%d polygons) %d: already built %d, not built %d (%llu polygons); %s %d (%llu "
       "polygons, %.0f ms, max %.1f ms)%s%s; memory %+.0f MB (private %.0f MB), free address space %u -> %u MB",
       what, num_leaves, threshold, big, present, missing, missing_polys, build ? "built now" : "count mode, built", built,
       polys, ms, max_ms, not_leaf ? " (some entries not leaves!)" : "", stopped,
       (static_cast<double>(mem_after.PrivateUsage) - static_cast<double>(mem_before.PrivateUsage)) / 1048576.0,
       mem_after.PrivateUsage / 1048576.0, free_before, free_virtual_mb());
}

// ---- Keep: a world without big leaves must not empty the map of the game world ----
// zCBspTree::DisposeTree 0x52BCD0 (thiscall, no args, single 'ret' at 0x52BF01) ends with an
// inlined zCRayTurboAdmin release (0x52BE2B..0x52BEFB): static init if needed, delete every node
// and zCRayTurbo of the map (buckets: array [0x8D7E70], allocated [0x8D7E74], count [0x8D7E78]),
// delete[] the bucket array, then a new array of 97 empty buckets. It runs for EVERY tree,
// including the temporary worlds of oCItem::RenderItem 0x7133C0 (inventory / item info: a new
// zCWorld per call, released at the end) - so opening the inventory throws away the trees of the
// game world, which the engine then rebuilds leaf by leaf during play.
// Ownership is checked on the map keys: if no key points into the disposed tree's leaf or node
// array, none of the entries belongs to it: the wrapper gives the release an
// empty map (all three fields 0: nothing to delete, delete[] nullptr), lets the function run
// unchanged, deletes the fresh 97-bucket array it made and puts the real map back. A tree that
// owns an entry (the game world on load / level change) is disposed exactly as before.
// Ownership by the map keys themselves (independent of the threshold, Codex): number of entries
// whose key (zCBspNode*) lies in this tree's leaf array [leafList, +numLeafs*0x5C) or node array
// [nodeList, +numNodes*0x4C); -1 = arrays unknown (treat as owner).
int owned_entries(std::uintptr_t tree) {
  const std::uintptr_t leaves = read<std::uintptr_t>(tree + kTreeLeafList);
  const int num_leaves = read<int>(tree + kTreeNumLeafs);
  const std::uintptr_t nodes = read<std::uintptr_t>(tree + kTreeNodeList);
  const int num_nodes = read<int>(tree + kTreeNumNodes);
  if ((num_leaves > 0 && !leaves) || (num_nodes > 0 && !nodes) || num_leaves < 0 || num_nodes < 0) return -1;
  const std::uintptr_t leaves_end = leaves + static_cast<std::uintptr_t>(num_leaves > 0 ? num_leaves : 0) * kLeafSize;
  const std::uintptr_t nodes_end = nodes + static_cast<std::uintptr_t>(num_nodes > 0 ? num_nodes : 0) * kNodeSize;
  const std::uintptr_t buckets = read<std::uintptr_t>(kMap);
  const int count = read<int>(kMap + 8);
  if (!buckets) return 0;
  int owned = 0;
  for (int i = 0; i < count; ++i)
    for (std::uintptr_t node = read<std::uintptr_t>(buckets + 4u * i); node; node = read<std::uintptr_t>(node + 0xC)) {
      const std::uintptr_t key = read<std::uintptr_t>(node);
      if ((key >= leaves && key < leaves_end) || (key >= nodes && key < nodes_end)) ++owned;
    }
  return owned;
}

int map_entries() {
  const std::uintptr_t buckets = read<std::uintptr_t>(kMap);
  const int count = read<int>(kMap + 8);
  if (!buckets) return 0;
  int entries = 0;
  for (int i = 0; i < count; ++i)
    for (std::uintptr_t node = read<std::uintptr_t>(buckets + 4u * i); node; node = read<std::uintptr_t>(node + 0xC))
      ++entries;
  return entries;
}

using DisposeFn = void(__fastcall*)(void* tree, void* edx);
void __fastcall dispose_tree(void* tree, void* edx) {
  const auto call = reinterpret_cast<DisposeFn>(dispose_tramp);
  const bool admin_exists = (read<std::uint8_t>(kAdminGuard) & 1) != 0;
  if (GetCurrentThreadId() != main_thread || !admin_exists) {
    call(tree, edx);
    return;
  }
  const int entries = map_entries();
  const int owned = entries ? owned_entries(reinterpret_cast<std::uintptr_t>(tree)) : 0;
  if (!keep || owned != 0 || entries == 0) {
    if (entries) {
      ++disposals_cleared;
      trees_lost += entries;
      if (dispose_lines < 30) {
        ++dispose_lines;
        note("dispose tree %p (owns %d of the entries): map cleared, %d trees lost%s", tree, owned, entries,
             owned == 0 ? " (Keep=0: original)" : "");
      }
    }
    call(tree, edx);
    return;
  }
  std::uint32_t saved[3];
  std::memcpy(saved, reinterpret_cast<const void*>(kMap), sizeof(saved));
  std::memset(reinterpret_cast<void*>(kMap), 0, sizeof(saved));
  call(tree, edx);
  std::uint32_t fresh[3];
  std::memcpy(fresh, reinterpret_cast<const void*>(kMap), sizeof(fresh));
  if (map_entries() != 0) {
    // not expected (the release ends with an empty map): leave the engine's map, like the original
    ++keep_failed;
    note("dispose tree %p: unexpected entries after the release, real map dropped (%d trees, original behaviour)", tree,
         entries);
    return;
  }
  std::memcpy(reinterpret_cast<void*>(kMap), saved, sizeof(saved));
  reinterpret_cast<void(__cdecl*)(void*)>(kDeleteArray)(reinterpret_cast<void*>(static_cast<std::uintptr_t>(fresh[0])));
  ++disposals_kept;
}

// builds per frame (Game_Loop): only to show how they bunch up
void on_frame() noexcept {
  if (!installed || GetCurrentThreadId() != main_thread) return;
  if (frame.builds && frame.ms >= log_frame_ms && frame_lines < 200) {
    ++frame_lines;
    note("frame with %u builds, %.1f ms", frame.builds, frame.ms);
  }
  frame = FrameStats{};
}

void on_load_begin(const char* what) noexcept {
  report_play(what);
  if (installed)
    note("%s: map disposals cleared %llu (%llu trees lost), kept %llu, keep failed %llu", what, disposals_cleared, trees_lost,
         disposals_kept, keep_failed);
  disposals_cleared = trees_lost = disposals_kept = keep_failed = 0;
  dispose_lines = 0;
  frame_lines = 0;
}
void on_load_end(const char* what) noexcept {
  if (!installed) return;
  if (play.builds)
    note("%s: builds during loading %llu (%.0f ms, %llu polygons)", what, play.builds, play.ms, play.polys);
  play = Stats{};  // builds during loading are not play
  prebuild(what);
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
  const auto* at = reinterpret_cast<const std::uint8_t*>(kCreateItem);
  if (std::memcmp(at, kCreateEntry, sizeof(kCreateEntry)) != 0 ||
      std::memcmp(at + sizeof(kCreateEntry), kCreateAfter, sizeof(kCreateAfter)) != 0 ||
      std::memcmp(reinterpret_cast<const void*>(kGetAt), kGetAtBytes, sizeof(kGetAtBytes)) != 0 ||
      std::memcmp(reinterpret_cast<const void*>(kGetInstance), kGetInstanceBytes, sizeof(kGetInstanceBytes)) != 0) {
    note("inactive: RayTurbo functions differ from Gothic2.exe 2.6 fix (first bytes %02X %02X %02X; patched by another "
         "plugin?), nothing changed",
         at[0], at[1], at[2]);
    return;
  }
  LARGE_INTEGER freq;
  QueryPerformanceFrequency(&freq);
  qpc_to_ms = 1000.0 / static_cast<double>(freq.QuadPart);

  if (std::memcmp(reinterpret_cast<const void*>(kDisposeTree), kDisposeEntry, sizeof(kDisposeEntry)) != 0 ||
      std::memcmp(reinterpret_cast<const void*>(kDisposeTree + sizeof(kDisposeEntry)), kDisposeAfter,
                  sizeof(kDisposeAfter)) != 0 ||
      std::memcmp(reinterpret_cast<const void*>(kReleaseInline), kReleaseBytes, sizeof(kReleaseBytes)) != 0) {
    note("inactive: zCBspTree::DisposeTree differs from Gothic2.exe 2.6 fix, nothing changed");
    return;
  }

  struct Hook {
    std::uintptr_t at;
    const std::uint8_t* entry;
    std::size_t len;
    void* wrapper;
    std::uint8_t** trampoline;
  } hooks[] = {
      {kCreateItem, kCreateEntry, sizeof(kCreateEntry), reinterpret_cast<void*>(&create_item), &trampoline},
      {kDisposeTree, kDisposeEntry, sizeof(kDisposeEntry), reinterpret_cast<void*>(&dispose_tree), &dispose_tramp},
  };
  auto* memory = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  if (!memory) { note("inactive: no memory for the trampolines"); return; }
  for (std::size_t i = 0; i < 2; ++i) {  // copied entry instructions are position independent
    std::uint8_t* t = memory + i * 64;
    std::memcpy(t, hooks[i].entry, hooks[i].len);
    t[hooks[i].len] = 0xE9;
    const std::int32_t back = static_cast<std::int32_t>((hooks[i].at + hooks[i].len) -
                                                        (reinterpret_cast<std::uintptr_t>(t) + hooks[i].len + 5));
    std::memcpy(t + hooks[i].len + 1, &back, 4);
  }
  DWORD old = 0;
  if (!VirtualProtect(memory, 4096, PAGE_EXECUTE_READ, &old)) {
    note("inactive: trampoline protection failed (error %lu), nothing changed", GetLastError());
    VirtualFree(memory, 0, MEM_RELEASE);
    return;
  }
  FlushInstructionCache(GetCurrentProcess(), memory, 4096);
  for (std::size_t i = 0; i < 2; ++i) *hooks[i].trampoline = memory + i * 64;

  HMODULE pinned = nullptr;  // the patches stay until process exit
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(&install), &pinned)) {
    note("inactive: pin failed");
    return;
  }
  // all or nothing (the two entries are on different pages)
  DWORD protect[2] = {};
  for (std::size_t i = 0; i < 2; ++i) {
    if (!VirtualProtect(reinterpret_cast<void*>(hooks[i].at), hooks[i].len, PAGE_EXECUTE_READWRITE, &protect[i])) {
      if (i == 1) {
        DWORD ignored = 0;
        VirtualProtect(reinterpret_cast<void*>(hooks[0].at), hooks[0].len, protect[0], &ignored);
      }
      note("inactive: VirtualProtect failed, nothing changed");
      return;
    }
  }
  for (std::size_t i = 0; i < 2; ++i) {
    std::uint8_t jump[16];
    std::memset(jump, 0x90, sizeof(jump));
    jump[0] = 0xE9;
    const std::int32_t rel =
        static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(hooks[i].wrapper) - (hooks[i].at + 5));
    std::memcpy(jump + 1, &rel, 4);
    std::memcpy(reinterpret_cast<void*>(hooks[i].at), jump, hooks[i].len);  // Game_Init, main thread, no world yet
    DWORD ignored = 0;
    VirtualProtect(reinterpret_cast<void*>(hooks[i].at), hooks[i].len, protect[i], &ignored);
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(hooks[i].at), hooks[i].len);
  }
  installed = true;
  note("active: mode %s, Keep=%d, threshold %d polygons, MinFreeMB %u",
       mode == Mode::prebuild ? "prebuild" : "count (original)", keep ? 1 : 0, read<int>(kThreshold), min_free_mb);
}

void on_game_init() noexcept {
  static bool once = false;
  if (once) return;
  once = true;
  main_thread = GetCurrentThreadId();
  read_settings();
  if (mode == Mode::off) { note("mode off: no patch"); return; }
  install();
}
}  // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) self_module = module;
  return TRUE;
}

extern "C" __declspec(dllexport) void Game_Init() { on_game_init(); }
extern "C" __declspec(dllexport) void Game_Loop() { on_frame(); }
extern "C" __declspec(dllexport) void Game_LoadBegin_NewGame() { on_load_begin("load begin (new game)"); }
extern "C" __declspec(dllexport) void Game_LoadBegin_SaveGame() { on_load_begin("load begin (save)"); }
extern "C" __declspec(dllexport) void Game_LoadBegin_ChangeLevel() { on_load_begin("load begin (change level)"); }
extern "C" __declspec(dllexport) void Game_LoadEnd_NewGame() { on_load_end("load end (new game)"); }
extern "C" __declspec(dllexport) void Game_LoadEnd_SaveGame() { on_load_end("load end (save)"); }
extern "C" __declspec(dllexport) void Game_LoadEnd_ChangeLevel() { on_load_end("load end (change level)"); }
extern "C" __declspec(dllexport) void Game_Exit() { on_load_begin("exit"); }
