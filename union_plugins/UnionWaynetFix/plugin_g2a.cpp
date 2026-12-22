// Union plugin for Gothic II NK 2.6 fix (written for Kroniki Myrtany): faster
// zCWayNet::GetNearestWaypoint (0x7AD660) with the same result for every call.
//
// Problem (profile 2026-11-06, PLAN.md): the original walks the whole waypoint
// list on every call (Manhattan |dx|+|dy|+|dz|, x87, strict `<`); 9.8 % of the
// game thread in the city. Callers include oCNpc::RbtCalcTurnDirection (twice
// per call), FindRoute, script external Npc_GetNearestWP and AI.
//
// Fix: a 2D grid (x,z) of the waypoints of one waynet. A query visits rings of
// cells until no unvisited cell can hold a waypoint within min + margin of the
// best distance found, then hands those candidates, in list order, to the
// ORIGINAL code (trampoline) as a temporary list. The final pick therefore uses
// the game's own x87 arithmetic; PLAN.md (point 4) argues why the candidates
// alone give the same pointer.
//
// The grid is invalidated by entry+exit hooks on every zCWayNet / zCWaypoint
// method that can change the list or waypoint positions (PLAN.md point 5);
// while one of them runs, queries go to the original. Anything unusual
// (other thread, other waynet, non-finite or huge coordinates, cell budget,
// lost exit tracking) also goes to the original.
//
// Modes (System\UnionWaynetFix.ini): off = no hooks; verify = every
// call returns the original result and the grid result is compared and logged;
// fast (default) = grid result, the original is also computed every SpotCheckEvery-th
// call (diagnostic only). No timers: statistics are logged at load begin and
// exit. Log (Log=1 only): System\UnionWaynetFix.log.
// ToggleKey (fast mode only, default 0 = no key; e.g. 120 = F9): switches between the grid and the
// original at runtime (hooks stay installed, so the grid stays correct). Read
// from the game thread's message queue (WH_GETMESSAGE hook, no polling); a
// Windows sound confirms the state (OK sound = fast on, error sound = original).
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <intrin.h>
#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <new>
#include <unordered_map>
#include <vector>

static_assert(sizeof(void*) == 4, "This source targets x86 only");

namespace {
// ---- game layout (Gothic2.exe 2.6 fix, see PLAN.md) ----
constexpr std::uintptr_t kNetListHead = 0x28;   // zCListSort<zCWaypoint> wplist
constexpr std::uintptr_t kNetFirstNode = 0x30;  // wplist.next = first node
constexpr std::uintptr_t kWpPos = 0x44;         // zVEC3 pos

struct WpNode {  // zCListSort<T> node layout
  void* compare;
  void* data;
  WpNode* next;
};
static_assert(sizeof(WpNode) == 12 && offsetof(WpNode, data) == 4 && offsetof(WpNode, next) == 8,
              "zCListSort node layout");

using NearestFn = void*(__fastcall*)(void* net, const float* pos);

constexpr double kDomain = 1.0e7;   // |coordinate| limit of the fast path
constexpr double kMarginMin = 64.0;  // PLAN.md: margin > 2 x worst rounding error in the domain
constexpr double kMarginRel = 1.0e-4;
constexpr std::uint32_t kMaxCellsPerQuery = 4096;

inline double margin_for(double best) noexcept { return std::max(kMarginMin, kMarginRel * best); }

inline bool finite_in_domain(float v) noexcept {
  return std::isfinite(v) && std::fabs(static_cast<double>(v)) <= kDomain;
}

inline const float* wp_pos(const void* wp) noexcept {
  return reinterpret_cast<const float*>(reinterpret_cast<const std::uint8_t*>(wp) + kWpPos);
}

// ---- grid (pure; also used by test\selftest.cpp) ----
struct Entry {
  float x, y, z;
  std::uint32_t index;  // position in the waypoint list
  void* wp;
};

enum class Query : std::uint8_t { kOk, kDomain, kBudget, kEmpty, kCount };
const char* const kQueryNames[] = {"ok", "domain", "budget", "empty"};

class Grid {
 public:
  // Builds from the list starting at `first`. false = unusable (reason in `why`).
  bool build(const WpNode* first, double cell, char* why, std::size_t why_size) {
    clear();
    cell_ = cell;
    std::uint32_t index = 0;
    for (const WpNode* n = first; n; n = n->next, ++index) {
      if (!n->data) {
        std::snprintf(why, why_size, "null waypoint at list index %u", index);
        return false;
      }
      const float* p = wp_pos(n->data);
      if (!finite_in_domain(p[0]) || !finite_in_domain(p[1]) || !finite_in_domain(p[2])) {
        std::snprintf(why, why_size, "waypoint %u outside the fast-path domain", index);
        return false;
      }
      entries_.push_back({p[0], p[1], p[2], index, n->data});
    }
    count_ = index;
    if (entries_.empty()) {
      std::snprintf(why, why_size, "empty list");
      return false;
    }
    // Sort by cell, then list index; a cell is a contiguous range.
    std::vector<std::pair<std::uint64_t, std::uint32_t>> keyed;
    keyed.reserve(entries_.size());
    for (std::uint32_t i = 0; i < entries_.size(); ++i) {
      const std::int32_t cx = cell_of(entries_[i].x), cz = cell_of(entries_[i].z);
      min_x_ = std::min(min_x_, cx), max_x_ = std::max(max_x_, cx);
      min_z_ = std::min(min_z_, cz), max_z_ = std::max(max_z_, cz);
      keyed.push_back({key(cx, cz), i});
    }
    std::sort(keyed.begin(), keyed.end(), [this](const auto& a, const auto& b) {
      return a.first != b.first ? a.first < b.first : entries_[a.second].index < entries_[b.second].index;
    });
    std::vector<Entry> sorted;
    sorted.reserve(entries_.size());
    for (std::size_t i = 0; i < keyed.size(); ++i) {
      if (i == 0 || keyed[i].first != keyed[i - 1].first)
        cells_[keyed[i].first] = {static_cast<std::uint32_t>(sorted.size()), 0};
      ++cells_[keyed[i].first].second;
      sorted.push_back(entries_[keyed[i].second]);
    }
    entries_.swap(sorted);
    valid_ = true;
    return true;
  }

  void clear() {
    valid_ = false;
    entries_.clear();
    cells_.clear();
    count_ = 0;
    min_x_ = min_z_ = INT32_MAX;
    max_x_ = max_z_ = INT32_MIN;
  }

  bool valid() const noexcept { return valid_; }
  void release_scratch() noexcept { std::vector<std::pair<double, const Entry*>>().swap(seen_); }
  std::uint32_t count() const noexcept { return count_; }
  std::size_t cells() const noexcept { return cells_.size(); }

  // Candidates (all waypoints within best + margin), sorted by list index.
  Query candidates(const float* p, std::vector<const Entry*>& out, std::uint32_t& visited) const {
    out.clear();
    visited = 0;
    if (!finite_in_domain(p[0]) || !finite_in_domain(p[1]) || !finite_in_domain(p[2])) return Query::kDomain;
    const std::int32_t qx = cell_of(p[0]), qz = cell_of(p[2]);
    const std::int64_t reach = std::max<std::int64_t>(
        std::max<std::int64_t>(std::llabs(std::int64_t{qx} - min_x_), std::llabs(std::int64_t{qx} - max_x_)),
        std::max<std::int64_t>(std::llabs(std::int64_t{qz} - min_z_), std::llabs(std::int64_t{qz} - max_z_)));
    double best = INFINITY;
    seen_.clear();
    for (std::int64_t r = 0; r <= reach; ++r) {
      if (r > 0 && static_cast<double>(r - 1) * cell_ > best + margin_for(best)) break;
      // Perimeter of the Chebyshev ring r around (qx, qz).
      for (std::int64_t dx = -r; dx <= r; ++dx) {
        const bool edge = dx == -r || dx == r;
        for (std::int64_t dz = -r; dz <= r; dz += edge ? 1 : 2 * r) {
          if (++visited > kMaxCellsPerQuery) return Query::kBudget;
          const auto it = cells_.find(key(static_cast<std::int32_t>(qx + dx), static_cast<std::int32_t>(qz + dz)));
          if (it != cells_.end()) {
            for (std::uint32_t i = it->second.first, e = i + it->second.second; i < e; ++i) {
              const Entry& w = entries_[i];
              const double d = std::fabs(double{w.x} - p[0]) + std::fabs(double{w.y} - p[1]) +
                               std::fabs(double{w.z} - p[2]);
              seen_.push_back({d, &w});
              best = std::min(best, d);
            }
          }
          if (r == 0) break;
        }
      }
    }
    if (!(best < INFINITY)) return Query::kEmpty;
    const double limit = best + margin_for(best);
    for (const auto& s : seen_)
      if (s.first <= limit) out.push_back(s.second);
    std::sort(out.begin(), out.end(), [](const Entry* a, const Entry* b) { return a->index < b->index; });
    return Query::kOk;
  }

 private:
  std::int32_t cell_of(float v) const noexcept {
    return static_cast<std::int32_t>(std::floor(static_cast<double>(v) / cell_));
  }
  static std::uint64_t key(std::int32_t cx, std::int32_t cz) noexcept {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(cx)) << 32) | static_cast<std::uint32_t>(cz);
  }

  bool valid_ = false;
  double cell_ = 2000.0;
  std::uint32_t count_ = 0;
  std::int32_t min_x_ = INT32_MAX, max_x_ = INT32_MIN, min_z_ = INT32_MAX, max_z_ = INT32_MIN;
  std::vector<Entry> entries_;
  std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>> cells_;
  mutable std::vector<std::pair<double, const Entry*>> seen_;
};

// Runs the original code on a temporary list holding only the candidates, in
// list order. The original reads nothing but [net+0x30] and the nodes.
std::vector<WpNode> pick_nodes;  // scratch, game thread

void* pick_with_original(NearestFn original, const std::vector<const Entry*>& candidates, const float* pos) {
  std::vector<WpNode>& nodes = pick_nodes;
  alignas(4) static std::uint8_t fake_net[kNetFirstNode + 4];
  nodes.resize(candidates.size());
  for (std::size_t i = 0; i < candidates.size(); ++i)
    nodes[i] = {nullptr, candidates[i]->wp, i + 1 < candidates.size() ? &nodes[i + 1] : nullptr};
  WpNode* first = nodes.empty() ? nullptr : &nodes[0];
  std::memcpy(fake_net + kNetFirstNode, &first, 4);
  return original(fake_net, pos);
}

// ---- plugin state (game thread unless noted) ----
HMODULE self_module = nullptr;
wchar_t log_path[MAX_PATH] = L"";
enum class Mode { kOff, kVerify, kFast } mode = Mode::kVerify;
double cell_size = 2000.0;
std::uint32_t spot_check_every = 512, max_mismatch_lines = 200;
UINT toggle_key = 0;                   // 0 = no key
bool fast_on = true;                   // fast mode: false = original (switched by toggle_key)
HHOOK key_hook = nullptr;
DWORD main_thread = 0;
bool installed = false;

NearestFn original_nearest = nullptr;  // trampoline
Grid grid;
const void* grid_net = nullptr;        // waynet the grid was built for
const void* grid_first = nullptr;      // its first node at build time (extra guard)
bool grid_dirty = true;
bool grid_unusable = false;            // build failed for grid_net; retried after the next invalidation
bool tracking_lost = false;            // an exit hook was skipped: fast path off for the session
std::vector<const Entry*> query_candidates;  // scratch, game thread
bool out_of_memory = false;            // a grid allocation failed: grid off for the session, original used
long mutating = 0;                     // hooked mutators running on the game thread

struct Stats {
  std::uint64_t calls = 0, verify_compared = 0, mismatches = 0, spot_checks = 0, spot_mismatches = 0;
  std::uint64_t fallback_thread = 0, fallback_mutating = 0, fallback_lost = 0, fallback_unusable = 0;
  std::uint64_t query[static_cast<int>(Query::kCount)] = {};
  std::uint64_t candidates = 0, cells = 0, grid_ticks = 0, orig_ticks = 0, timed = 0;
  std::uint64_t builds = 0, build_failures = 0, net_switches = 0;
  std::uint32_t mismatch_lines = 0;
  ULONGLONG since = 0;
} stats;

struct Caller {
  std::uintptr_t at;
  std::uint64_t calls;
};
Caller callers[64];

void count_caller(std::uintptr_t at) noexcept {
  std::uint32_t h = static_cast<std::uint32_t>(at * 2654435761u) >> 26;
  for (std::uint32_t i = 0; i < 64; ++i, h = (h + 1) & 63) {
    if (callers[h].at == at) { ++callers[h].calls; return; }
    if (!callers[h].at) { callers[h] = {at, 1}; return; }
  }
}

void note(const char* format, ...) noexcept {
  if (!log_path[0]) return;
  HANDLE file = CreateFileW(log_path, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  char line[600];
  SYSTEMTIME t{};
  GetLocalTime(&t);
  int length = std::snprintf(line, sizeof(line), "%04u-%02u-%02u %02u:%02u:%02u ", t.wYear, t.wMonth, t.wDay,
                             t.wHour, t.wMinute, t.wSecond);
  va_list args;
  va_start(args, format);
  const int body = std::vsnprintf(line + length, sizeof(line) - length - 2, format, args);
  va_end(args);
  if (body > 0) length += std::min(body, static_cast<int>(sizeof(line)) - length - 3);
  line[length++] = '\r';
  line[length++] = '\n';
  DWORD written = 0;
  WriteFile(file, line, static_cast<DWORD>(length), &written, nullptr);
  CloseHandle(file);
}

// System folder: the DLL sits in System\Autorun.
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
  if (!system_folder(dir)) return;
  if (std::wcslen(dir) + 32 < MAX_PATH) {
    wcscpy_s(log_path, dir);
    wcscat_s(log_path, L"\\UnionWaynetFix.log");
  }
  wchar_t ini[MAX_PATH];
  if (std::wcslen(dir) + 32 >= MAX_PATH) return;
  wcscpy_s(ini, dir);
  wcscat_s(ini, L"\\UnionWaynetFix.ini");
  if (GetPrivateProfileIntW(L"Settings", L"Log", 0, ini) == 0) log_path[0] = L'\0';  // Log=1: System\UnionWaynetFix.log
  wchar_t text[32] = L"";
  GetPrivateProfileStringW(L"Settings", L"Mode", L"fast", text, 32, ini);
  mode = _wcsicmp(text, L"off") == 0 ? Mode::kOff : _wcsicmp(text, L"fast") == 0 ? Mode::kFast : Mode::kVerify;
  const UINT cell = GetPrivateProfileIntW(L"Settings", L"CellSize", 2000, ini);
  cell_size = std::clamp<double>(cell, 100.0, 1000000.0);
  spot_check_every = GetPrivateProfileIntW(L"Settings", L"SpotCheckEvery", 0, ini);
  max_mismatch_lines = GetPrivateProfileIntW(L"Settings", L"MaxMismatchLines", 200, ini);
  toggle_key = GetPrivateProfileIntW(L"Settings", L"ToggleKey", 0, ini);
  fast_on = GetPrivateProfileIntW(L"Settings", L"StartOn", 1, ini) != 0;
}

void invalidate() noexcept { grid_dirty = true; }

// ---- entry/exit hooks on mutators ----
enum class Filter : std::uint8_t { kAll, kWpList };
struct Site {
  std::uintptr_t at;
  std::uint8_t len;
  std::uint8_t bytes[8];
  const char* name;
  Filter filter;
};
// zCWayNet::SortWpList (0x7AF620) is not hooked: a comparator that only syncs the
// waypoint name (no list or position writes), and patched in memory by another
// component in Kroniki (first verify run, 2026-11-06).
// Prologues verified with capstone (PLAN.md, 2026-11-06); no relative branches,
// no jumps into the overwritten bytes (whole-exe scan).
const Site kSites[] = {
    {0x7ACFF0, 6, {0x83, 0xEC, 0x0C, 0x57, 0x8B, 0xF9}, "zCWayNet::InsertWaypoint(xyz)", Filter::kAll},
    {0x7AD100, 5, {0x8B, 0x41, 0x30, 0x85, 0xC0}, "zCWayNet::InsertWaypoint(wp)", Filter::kAll},
    {0x7AD130, 5, {0x53, 0x8B, 0x5C, 0x24, 0x08}, "zCWayNet::InsertWaypoint(wp,wp,wp)", Filter::kAll},
    {0x7AD2B0, 5, {0x51, 0x8B, 0x41, 0x30, 0x53}, "zCWayNet::DeleteWaypoint", Filter::kAll},
    {0x7AD420, 5, {0x53, 0x8B, 0x5C, 0x24, 0x0C}, "zCWayNet::CreateWay", Filter::kAll},
    {0x7AD4F0, 5, {0x51, 0x8B, 0x54, 0x24, 0x08}, "zCWayNet::DeleteWay", Filter::kAll},
    {0x7AE730, 5, {0x8B, 0x44, 0x24, 0x08, 0x55}, "zCWayNet::AddWays", Filter::kAll},
    {0x7ADF70, 7, {0x6A, 0xFF, 0x68, 0x4F, 0xC6, 0x82, 0x00}, "zCWayNet::MergeWaypoints", Filter::kAll},
    {0x7AD7B0, 7, {0x83, 0xEC, 0x1C, 0x55, 0x8B, 0x69, 0x30}, "zCWayNet::CorrectHeight", Filter::kAll},
    {0x7AD8A0, 7, {0x6A, 0xFF, 0x68, 0x7E, 0xC5, 0x82, 0x00}, "zCWayNet::UpdateVobDependencies", Filter::kAll},
    {0x7ADCF0, 7, {0x6A, 0xFF, 0x68, 0x11, 0xC6, 0x82, 0x00}, "zCWayNet::CreateVobDependencies", Filter::kAll},
    {0x7ADAF0, 7, {0x6A, 0xFF, 0x68, 0xBE, 0xC5, 0x82, 0x00}, "zCWayNet::ClearVobDependencies", Filter::kAll},
    {0x7AE230, 7, {0x6A, 0xFF, 0x68, 0xF3, 0xC6, 0x82, 0x00}, "zCWayNet::CheckConsistency", Filter::kAll},
    {0x7B2200, 7, {0x6A, 0xFF, 0x68, 0xE4, 0xCA, 0x82, 0x00}, "zCWayNet::Unarchive", Filter::kAll},
    {0x7B16F0, 7, {0x6A, 0xFF, 0x68, 0x00, 0xCA, 0x82, 0x00}, "zCWayNet::UnarchiveOldFormat", Filter::kAll},
    {0x7ACDB0, 7, {0x6A, 0xFF, 0x68, 0x39, 0xC5, 0x82, 0x00}, "zCWayNet::~zCWayNet", Filter::kAll},
    {0x7AF8A0, 7, {0x83, 0xEC, 0x0C, 0x8B, 0x54, 0x24, 0x10}, "zCWaypoint::Init(a)", Filter::kAll},
    {0x7AF900, 7, {0x83, 0xEC, 0x0C, 0x8B, 0x44, 0x24, 0x10}, "zCWaypoint::Init(b)", Filter::kAll},
    {0x7AF970, 5, {0x83, 0xEC, 0x0C, 0x53, 0x56}, "zCWaypoint::Init(c)", Filter::kAll},
    {0x7AFA10, 6, {0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x78}, "zCWaypoint::Free", Filter::kAll},
    {0x7AFA80, 7, {0x6A, 0xFF, 0x68, 0x73, 0xC7, 0x82, 0x00}, "zCWaypoint::~zCWaypoint", Filter::kAll},
    {0x7AFB40, 6, {0x8B, 0x41, 0x70, 0x83, 0xEC, 0x0C}, "zCWaypoint::UpdatePositionWorld", Filter::kAll},
    {0x7B00A0, 5, {0x83, 0xEC, 0x18, 0x53, 0x56}, "zCWaypoint::CorrectHeight", Filter::kAll},
    {0x7B02C0, 5, {0x56, 0x8B, 0x74, 0x24, 0x08}, "zCWaypoint::Unarchive", Filter::kAll},
    {0x7B0210, 6, {0x56, 0x8B, 0xF1, 0x8B, 0x4E, 0x70}, "zCWaypoint::SetWaypointVob", Filter::kAll},
    {0x7B4080, 5, {0x53, 0x55, 0x56, 0x8B, 0xE9}, "zCListSort<zCWaypoint>::InsertSort", Filter::kWpList},
    {0x7B4010, 6, {0x57, 0x8B, 0xF9, 0x8B, 0x4F, 0x04}, "zCListSort<zCWaypoint>::DeleteListDatas", Filter::kWpList},
};
constexpr std::uint32_t kSiteCount = static_cast<std::uint32_t>(std::size(kSites));
constexpr std::uintptr_t kNearestAt = 0x7AD660;
const std::uint8_t kNearestPrologue[7] = {0x83, 0xEC, 0x10, 0x56, 0x8B, 0x71, 0x30};
const std::uint8_t kNearestBody[0x8D] = {
    0x83, 0xec, 0x10, 0x56, 0x8b, 0x71, 0x30, 0x57, 0x33, 0xff, 0x85, 0xf6, 0xc7, 0x44, 0x24, 0x08, 0xff, 0xff,
    0x7f, 0x7f, 0x74, 0x6f, 0x8b, 0x4e, 0x04, 0xd9, 0x41, 0x44, 0x8b, 0x76, 0x08, 0xd8, 0x22, 0xd9, 0x5c, 0x24,
    0x0c, 0xd9, 0x41, 0x48, 0x8b, 0x44, 0x24, 0x0c, 0xd8, 0x62, 0x04, 0x25, 0xff, 0xff, 0xff, 0x7f, 0x89, 0x44,
    0x24, 0x14, 0xd9, 0x5c, 0x24, 0x0c, 0xd9, 0x41, 0x4c, 0x8b, 0x44, 0x24, 0x0c, 0x25, 0xff, 0xff, 0xff, 0x7f,
    0xd8, 0x62, 0x08, 0x89, 0x44, 0x24, 0x10, 0xd9, 0x5c, 0x24, 0x0c, 0x8b, 0x44, 0x24, 0x0c, 0x25, 0xff, 0xff,
    0xff, 0x7f, 0x89, 0x44, 0x24, 0x0c, 0xd9, 0x44, 0x24, 0x0c, 0xd8, 0x44, 0x24, 0x10, 0xd8, 0x44, 0x24, 0x14,
    0xd8, 0x54, 0x24, 0x08, 0xdf, 0xe0, 0xf6, 0xc4, 0x05, 0x7a, 0x08, 0xd9, 0x5c, 0x24, 0x08, 0x8b, 0xf9, 0xeb,
    0x02, 0xdd, 0xd8, 0x85, 0xf6, 0x75, 0x91, 0x8b, 0xc7, 0x5f, 0x5e, 0x83, 0xc4, 0x10, 0xc3};

// ---- hook engine (also exercised by test\selftest.cpp on test functions) ----
// Entry: the first `len` bytes of a site become `jmp thunk_k`; thunk_k = push k; jmp
// waynet_entry_common, which calls waynet_on_enter and continues in the trampoline
// (copied prologue + jmp back). For a tracked call waynet_on_enter replaces the
// caller's return address with the exit thunk of the frame's depth (push depth; jmp
// waynet_exit_common), so the return is identified by the thunk, whatever `ret N`
// the function uses. Tail calls between hooked functions nest naturally (the inner
// frame saves the outer frame's exit thunk as its return address).
constexpr std::uint32_t kMaxSites = 64, kMaxFrames = 256;
constexpr std::size_t kCodeAreaSize = 3 * 4096;
const Site* engine_sites = nullptr;
std::uint32_t engine_site_count = 0;
std::uint8_t* code_area = nullptr;  // RW while being filled, then RX
std::uint8_t* code_next = nullptr;
const std::uint8_t* trampolines[kMaxSites];
const std::uint8_t* entry_thunks[kMaxSites];
std::uint64_t site_hits[kMaxSites];
const std::uint8_t* exit_thunks[kMaxFrames];

// A site whose first 5 bytes are already a foreign `jmp rel32` (e.g. KmLib.dll on
// zCWayNet::Unarchive) is chained: only those 5 bytes are replaced, the trampoline
// jumps to the foreign detour. KmLib's detours unhook (copy the original bytes
// back), call the original and re-hook with their own jmp, which overwrites ours;
// after every tracked return from a chained site the jump is checked and restored.
struct SiteState {
  bool chained;
  std::uint8_t write_len;   // bytes our jump occupies
  std::uint8_t foreign[5];  // the foreign jmp found at install
  std::uint64_t repatched;  // our jump restored after the foreign detour re-hooked
};
SiteState site_state[kMaxSites];
bool write_jump(std::uintptr_t at, const void* to, std::size_t len) noexcept;

struct Frame {
  std::uintptr_t ret;  // original return address
  std::uint32_t site;
};
Frame frames[kMaxFrames];
std::uint32_t frame_count = 0;
bool logged_unwind = false;

// Called by waynet_entry_common (cdecl). Returns where to continue (the trampoline).
extern "C" const std::uint8_t* __cdecl waynet_on_enter(std::uint32_t site, std::uintptr_t* slot,
                                                       const void* self) {
  const Site& s = engine_sites[site];
  if (s.filter == Filter::kWpList &&
      (!grid_net || self != reinterpret_cast<const std::uint8_t*>(grid_net) + kNetListHead))
    return trampolines[site];  // another list (e.g. the A* open list): not tracked
  ++site_hits[site];
  invalidate();
  if (GetCurrentThreadId() != main_thread || frame_count >= kMaxFrames) {
    if (!tracking_lost)
      note("tracking lost at %s (thread %lu, depth %u): fast path off", s.name, GetCurrentThreadId(), frame_count);
    tracking_lost = true;
    return trampolines[site];
  }
  frames[frame_count] = {*slot, site};
  *slot = reinterpret_cast<std::uintptr_t>(exit_thunks[frame_count]);
  ++frame_count;
  ++mutating;
  return trampolines[site];
}

// Called by waynet_exit_common (cdecl) with the depth encoded in the exit thunk.
// Returns the original return address.
extern "C" std::uintptr_t __cdecl waynet_on_leave(std::uint32_t depth) {
  if (depth >= frame_count) {
    // Cannot happen: a thunk of depth d is only returned to while frame d exists.
    note("FATAL: exit thunk %u without a frame (%u frames)", depth, frame_count);
    TerminateProcess(GetCurrentProcess(), 0xDEAD);
  }
  if (depth + 1 < frame_count) {
    // Deeper frames never returned normally (SEH unwind): drop them.
    mutating -= static_cast<long>(frame_count - depth - 1);
    tracking_lost = true;
    if (!logged_unwind) note("%u hooked call(s) left by unwinding: fast path off", frame_count - depth - 1);
    logged_unwind = true;
  }
  frame_count = depth;
  --mutating;
  invalidate();
  const std::uint32_t site = frames[depth].site;
  if (site_state[site].chained) {
    const std::uintptr_t at = engine_sites[site].at;
    std::uint8_t ours[5] = {0xE9};
    const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(entry_thunks[site]) - (at + 5));
    std::memcpy(ours + 1, &rel, 4);
    if (std::memcmp(reinterpret_cast<const void*>(at), ours, 5) != 0) {
      if (std::memcmp(reinterpret_cast<const void*>(at), site_state[site].foreign, 5) == 0 &&
          write_jump(at, entry_thunks[site], 5)) {
        ++site_state[site].repatched;
      } else if (!tracking_lost) {
        tracking_lost = true;
        note("%s: unexpected bytes after return, hook lost: fast path off", engine_sites[site].name);
      }
    }
  }
  return frames[depth].ret;
}

// Stack on arrival: [k][caller return][args...]
extern "C" __declspec(naked) void waynet_entry_common() {
  __asm {
    push ecx
    push edx
    push eax
    lea eax, [esp + 16]       // return-address slot
    push ecx                  // self (thiscall)
    push eax                  // slot
    push dword ptr [esp + 20] // k
    call waynet_on_enter
    add esp, 12
    mov [esp + 12], eax       // k slot := trampoline
    pop eax
    pop edx
    pop ecx
    ret                       // continue in the trampoline with the caller's stack
  }
}

// Reached through an exit thunk after the hooked function's own `ret N`.
// Stack on arrival: [depth]. eax/edx (return value) and the x87 stack are kept.
extern "C" __declspec(naked) void waynet_exit_common() {
  __asm {
    push eax
    push edx
    push dword ptr [esp + 8]  // depth
    call waynet_on_leave
    add esp, 4
    mov [esp + 8], eax        // depth slot := original return address
    pop edx
    pop eax
    ret
  }
}

bool write_jump(std::uintptr_t at, const void* to, std::size_t len) noexcept {
  DWORD old = 0;
  if (!VirtualProtect(reinterpret_cast<void*>(at), len, PAGE_EXECUTE_READWRITE, &old)) return false;
  auto* p = reinterpret_cast<std::uint8_t*>(at);
  const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(to) - (at + 5));
  p[0] = 0xE9;
  std::memcpy(p + 1, &rel, 4);
  for (std::size_t i = 5; i < len; ++i) p[i] = 0x90;
  DWORD ignored = 0;
  VirtualProtect(reinterpret_cast<void*>(at), len, old, &ignored);
  FlushInstructionCache(GetCurrentProcess(), p, len);
  return true;
}

void restore_bytes(std::uintptr_t at, const std::uint8_t* bytes, std::size_t len) noexcept {
  DWORD old = 0;
  if (!VirtualProtect(reinterpret_cast<void*>(at), len, PAGE_EXECUTE_READWRITE, &old)) return;
  std::memcpy(reinterpret_cast<void*>(at), bytes, len);
  VirtualProtect(reinterpret_cast<void*>(at), len, old, &old);
  FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(at), len);
}

bool code_area_begin() noexcept {
  code_area = static_cast<std::uint8_t*>(VirtualAlloc(nullptr, kCodeAreaSize, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE));
  code_next = code_area;
  return code_area != nullptr;
}

// 16-byte slot: up to 11 bytes of code + jmp/push.
std::uint8_t* code_slot() noexcept {
  std::uint8_t* p = code_next;
  code_next += 16;
  return p;
}

void emit_jmp(std::uint8_t* p, const void* to) noexcept {
  p[0] = 0xE9;
  const auto rel = static_cast<std::int32_t>(reinterpret_cast<std::uintptr_t>(to) -
                                             (reinterpret_cast<std::uintptr_t>(p) + 5));
  std::memcpy(p + 1, &rel, 4);
}

// Copied prologue + jmp back to the rest of the function.
const std::uint8_t* emit_trampoline(std::uintptr_t at, std::size_t len) noexcept {
  std::uint8_t* p = code_slot();
  std::memcpy(p, reinterpret_cast<const void*>(at), len);
  emit_jmp(p + len, reinterpret_cast<const void*>(at + len));
  return p;
}

// push imm32; jmp target
const std::uint8_t* emit_push_jmp(std::uint32_t value, const void* target) noexcept {
  std::uint8_t* p = code_slot();
  p[0] = 0x68;
  std::memcpy(p + 1, &value, 4);
  emit_jmp(p + 5, target);
  return p;
}

bool code_area_end() noexcept {
  DWORD old = 0;
  if (!VirtualProtect(code_area, kCodeAreaSize, PAGE_EXECUTE_READ, &old)) return false;
  FlushInstructionCache(GetCurrentProcess(), code_area, kCodeAreaSize);
  return true;
}

// Checks every site, builds trampolines and thunks (code area must be open).
// Returns nullptr or an error text.
const char* engine_prepare(const Site* list, std::uint32_t count) noexcept {
  if (count > kMaxSites) return "too many sites";
  if (static_cast<std::size_t>(code_next - code_area) + (2 * count + kMaxFrames) * 16 > kCodeAreaSize)
    return "code area too small";
  for (std::uint32_t k = 0; k < count; ++k) {
    const auto* found = reinterpret_cast<const std::uint8_t*>(list[k].at);
    if (list[k].len < 5 || list[k].len > 11) return list[k].name;
    site_state[k] = {};
    if (std::memcmp(found, list[k].bytes, list[k].len) == 0) {
      site_state[k].write_len = list[k].len;
    } else if (found[0] == 0xE9 && std::memcmp(found + 5, list[k].bytes + 5, list[k].len - 5) == 0) {
      site_state[k].chained = true;
      site_state[k].write_len = 5;
      std::memcpy(site_state[k].foreign, found, 5);
    } else {
      return list[k].name;
    }
  }
  engine_sites = list;
  engine_site_count = count;
  for (std::uint32_t k = 0; k < count; ++k) {
    if (site_state[k].chained) {
      std::int32_t rel = 0;
      std::memcpy(&rel, site_state[k].foreign + 1, 4);
      std::uint8_t* p = code_slot();
      emit_jmp(p, reinterpret_cast<const void*>(list[k].at + 5 + static_cast<std::uintptr_t>(rel)));
      trampolines[k] = p;
    } else {
      trampolines[k] = emit_trampoline(list[k].at, list[k].len);
    }
    entry_thunks[k] = emit_push_jmp(k, reinterpret_cast<const void*>(&waynet_entry_common));
  }
  for (std::uint32_t d = 0; d < kMaxFrames; ++d)
    exit_thunks[d] = emit_push_jmp(d, reinterpret_cast<const void*>(&waynet_exit_common));
  return nullptr;
}

void engine_restore(std::uint32_t k) noexcept {
  if (site_state[k].chained)
    restore_bytes(engine_sites[k].at, site_state[k].foreign, 5);
  else
    restore_bytes(engine_sites[k].at, engine_sites[k].bytes, engine_sites[k].len);
}

// Writes all site jumps (after code_area_end). On failure undoes them.
bool engine_activate() noexcept {
  std::uint32_t done = 0;
  for (; done < engine_site_count; ++done)
    if (!write_jump(engine_sites[done].at, entry_thunks[done], site_state[done].write_len)) break;
  if (done == engine_site_count) return true;
  for (std::uint32_t k = 0; k < done; ++k) engine_restore(k);
  return false;
}

void* __fastcall nearest_hook(void* net, const float* pos);

#ifndef WAYNETFIX_SELFTEST
bool compatible_image() noexcept {
  const auto base = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
  if (base != 0x00400000) return false;
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return false;
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(base + dos->e_lfanew);
  return nt->Signature == IMAGE_NT_SIGNATURE && nt->FileHeader.TimeDateStamp == 0x3F966D87 &&
         nt->OptionalHeader.SizeOfImage == 0x752000;
}

// Logs one site whose bytes in memory differ from the exe: the bytes found and, for a
// JMP/CALL rel32 at the start, the target and the module that owns it (who patched it).
void describe_mismatch(const char* name, std::uintptr_t at, const std::uint8_t* expected, std::size_t len) noexcept {
  const auto* found = reinterpret_cast<const std::uint8_t*>(at);
  char want[3 * 16 + 1] = "", have[3 * 16 + 1] = "";
  const std::size_t shown = std::min<std::size_t>(len, 16);
  for (std::size_t i = 0; i < shown; ++i) {
    std::snprintf(want + 3 * i, 4, "%02X ", expected[i]);
    std::snprintf(have + 3 * i, 4, "%02X ", found[i]);
  }
  char owner[MAX_PATH] = "-";
  std::uintptr_t target = 0;
  if (found[0] == 0xE9 || found[0] == 0xE8) {
    std::int32_t rel = 0;
    std::memcpy(&rel, found + 1, 4);
    target = at + 5 + static_cast<std::uintptr_t>(rel);
    HMODULE module = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCSTR>(target), &module) &&
        GetModuleFileNameA(module, owner, MAX_PATH)) {
    } else {
      std::snprintf(owner, sizeof(owner), "no module (allocated code)");
    }
  }
  note("  differs: %s at 0x%08X: expected %s| found %s| target 0x%08X in %s", name, static_cast<unsigned>(at), want,
       have, static_cast<unsigned>(target), owner);
}

// Checks GetNearestWaypoint and every site; logs all differences. true = all match.
bool check_all_sites() noexcept {
  bool ok = true;
  if (std::memcmp(reinterpret_cast<const void*>(kNearestAt), kNearestBody, sizeof(kNearestBody)) != 0) {
    ok = false;
    describe_mismatch("zCWayNet::GetNearestWaypoint", kNearestAt, kNearestBody, sizeof(kNearestBody));
  }
  for (const Site& s : kSites) {
    const auto* found = reinterpret_cast<const std::uint8_t*>(s.at);
    if (std::memcmp(found, s.bytes, s.len) == 0) continue;
    describe_mismatch(s.name, s.at, s.bytes, s.len);
    if (found[0] == 0xE9 && std::memcmp(found + 5, s.bytes + 5, s.len - 5) == 0)
      note("    -> foreign 5-byte jmp: chained");
    else
      ok = false;
  }
  return ok;
}

void install() noexcept {
  if (!compatible_image()) { note("inactive: unsupported Gothic2.exe"); return; }
  if (!check_all_sites()) {
    note("inactive: code above differs from Gothic2.exe in memory (patched by another plugin?)");
    return;
  }
  HMODULE pinned = nullptr;  // hooks stay until process exit
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                          reinterpret_cast<LPCWSTR>(&install), &pinned)) {
    note("inactive: pin failed");
    return;
  }
  if (!code_area_begin()) { note("inactive: no memory for trampolines"); return; }
  original_nearest = reinterpret_cast<NearestFn>(const_cast<std::uint8_t*>(
      emit_trampoline(kNearestAt, sizeof(kNearestPrologue))));
  if (const char* bad = engine_prepare(kSites, kSiteCount)) {
    note("inactive: %s differs in memory", bad);
    return;
  }
  if (!code_area_end()) { note("inactive: protect failed"); return; }
  // Mutator hooks first, the query hook last: the grid is never used untracked.
  if (!engine_activate()) { note("inactive: writing mutator hooks failed, undone"); return; }
  if (!write_jump(kNearestAt, reinterpret_cast<const void*>(&nearest_hook), sizeof(kNearestPrologue))) {
    for (std::uint32_t k = 0; k < kSiteCount; ++k) engine_restore(k);
    note("inactive: writing the query hook failed, mutator hooks undone");
    return;
  }
  installed = true;
}
#endif


// ---- query ----
bool ensure_grid(const void* net) noexcept {
  if (net != grid_net) {
    if (grid_net) ++stats.net_switches;
    grid_net = net;
    grid_dirty = true;
    grid_unusable = false;
  }
  const void* first = *reinterpret_cast<const void* const*>(reinterpret_cast<const std::uint8_t*>(net) +
                                                            kNetFirstNode);
  if (!grid_dirty && first != grid_first) grid_dirty = true;  // guard beyond the hooks
  if (!grid_dirty) return grid.valid();
  grid_dirty = false;
  grid_first = first;
  char why[96] = "";
  LARGE_INTEGER t0, t1;
  QueryPerformanceCounter(&t0);
  bool ok = false;
  try {
    ok = grid.build(static_cast<const WpNode*>(first), cell_size, why, sizeof(why));
  } catch (const std::bad_alloc&) {
    grid.clear();
    out_of_memory = true;
    std::snprintf(why, sizeof(why), "out of memory: grid off for the session");
  }
  QueryPerformanceCounter(&t1);
  if (ok) {
    if (++stats.builds <= 20)
      note("grid built: %u waypoints, %u cells, cell %.0f, %lld ticks", grid.count(),
           static_cast<unsigned>(grid.cells()), cell_size, t1.QuadPart - t0.QuadPart);
  } else {
    ++stats.build_failures;
    note("grid not built: %s", why);
  }
  grid_unusable = !ok;
  return ok;
}

// Returns the grid answer, or nullptr with `usable == false` when the original must decide.
void* grid_answer(void* net, const float* pos, bool& usable) noexcept {
  usable = false;
  if (GetCurrentThreadId() != main_thread) { ++stats.fallback_thread; return nullptr; }
  if (tracking_lost) { ++stats.fallback_lost; return nullptr; }
  if (out_of_memory) { ++stats.fallback_unusable; return nullptr; }
  if (mutating) { ++stats.fallback_mutating; return nullptr; }
  if (!ensure_grid(net)) { ++stats.fallback_unusable; return nullptr; }
  std::vector<const Entry*>& candidates = query_candidates;
  std::uint32_t cells = 0;
  LARGE_INTEGER t0, t1;
  QueryPerformanceCounter(&t0);
  Query q = Query::kEmpty;
  void* result = nullptr;
  try {
    q = grid.candidates(pos, candidates, cells);
    if (q == Query::kOk) result = pick_with_original(original_nearest, candidates, pos);
  } catch (const std::bad_alloc&) {
    grid.clear();
    out_of_memory = true;
    note("out of memory in a query: grid off for the session");
    return nullptr;
  }
  QueryPerformanceCounter(&t1);
  ++stats.query[static_cast<int>(q)];
  if (q != Query::kOk) return nullptr;
  stats.candidates += candidates.size();
  stats.cells += cells;
  stats.grid_ticks += static_cast<std::uint64_t>(t1.QuadPart - t0.QuadPart);
  ++stats.timed;
  usable = true;
  return result;
}

void log_mismatch(const char* kind, void* net, const float* pos, void* orig, void* fast) noexcept {
  if (stats.mismatch_lines >= max_mismatch_lines) return;
  ++stats.mismatch_lines;
  const float* a = orig ? wp_pos(orig) : nullptr;
  const float* b = fast ? wp_pos(fast) : nullptr;
  note("%s MISMATCH net %p pos (%.3f %.3f %.3f): original %p (%.3f %.3f %.3f), grid %p (%.3f %.3f %.3f)",
       kind, net, pos[0], pos[1], pos[2], orig, a ? a[0] : 0.f, a ? a[1] : 0.f, a ? a[2] : 0.f, fast,
       b ? b[0] : 0.f, b ? b[1] : 0.f, b ? b[2] : 0.f);
}

void* __fastcall nearest_hook(void* net, const float* pos) {
  ++stats.calls;
  count_caller(reinterpret_cast<std::uintptr_t>(_ReturnAddress()));
  bool usable = false;
  if (mode == Mode::kVerify) {
    LARGE_INTEGER t0, t1;
    QueryPerformanceCounter(&t0);
    void* orig = original_nearest(net, pos);
    QueryPerformanceCounter(&t1);
    stats.orig_ticks += static_cast<std::uint64_t>(t1.QuadPart - t0.QuadPart);
    void* fast = grid_answer(net, pos, usable);
    if (usable) {
      ++stats.verify_compared;
      if (fast != orig) {
        ++stats.mismatches;
        log_mismatch("verify", net, pos, orig, fast);
      }
    }
    return orig;
  }
  if (!fast_on) return original_nearest(net, pos);
  void* fast = grid_answer(net, pos, usable);
  if (!usable) return original_nearest(net, pos);
  static std::uint32_t countdown = 0;
  if (spot_check_every && ++countdown >= spot_check_every) {
    countdown = 0;
    ++stats.spot_checks;
    void* orig = original_nearest(net, pos);
    if (orig != fast) {
      ++stats.spot_mismatches;
      log_mismatch("spot-check", net, pos, orig, fast);
      invalidate();
      return orig;
    }
  }
  return fast;
}

void report(const char* event) noexcept {
  if (!installed) return;
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  const double seconds = (GetTickCount64() - stats.since) / 1000.0;
  const double us_per_tick = 1e6 / static_cast<double>(f.QuadPart);
  note("%s: %.0f s, calls %llu (%.0f/s), mode %s; open hooked calls %u (a call left by an exception stays "
       "open: queries then use the original)", event, seconds, stats.calls,
       seconds > 0 ? stats.calls / seconds : 0.0, mode == Mode::kFast ? (fast_on ? "fast" : "fast switched off by key") : "verify", frame_count);
  note("  grid: compared %llu, MISMATCHES %llu; spot checks %llu, spot mismatches %llu; builds %llu, failed %llu, "
       "net switches %llu",
       stats.verify_compared, stats.mismatches, stats.spot_checks, stats.spot_mismatches, stats.builds,
       stats.build_failures, stats.net_switches);
  note("  queries ok %llu domain %llu budget %llu empty %llu; fallbacks thread %llu mutating %llu lost %llu "
       "unusable %llu",
       stats.query[0], stats.query[1], stats.query[2], stats.query[3], stats.fallback_thread,
       stats.fallback_mutating, stats.fallback_lost, stats.fallback_unusable);
  if (stats.timed)
    note("  per query: %.1f candidates, %.1f cells, grid %.2f us; original %.2f us (verify only)",
         static_cast<double>(stats.candidates) / stats.timed, static_cast<double>(stats.cells) / stats.timed,
         stats.grid_ticks * us_per_tick / stats.timed,
         stats.calls ? stats.orig_ticks * us_per_tick / stats.calls : 0.0);
  for (std::uint32_t k = 0; k < kSiteCount; ++k)
    if (site_hits[k] || site_state[k].chained)
      note("  invalidated by %s: %llu%s (our jump restored %llu times)", kSites[k].name, site_hits[k],
           site_state[k].chained ? ", chained" : "", site_state[k].repatched);
  Caller sorted[64];
  std::memcpy(sorted, callers, sizeof(sorted));
  std::sort(std::begin(sorted), std::end(sorted), [](const Caller& a, const Caller& b) { return a.calls > b.calls; });
  for (const Caller& c : sorted)
    if (c.calls) note("  caller 0x%08X: %llu (%.1f/s)", static_cast<unsigned>(c.at), c.calls,
                      seconds > 0 ? c.calls / seconds : 0.0);
}

#ifndef WAYNETFIX_SELFTEST
// Messages the game thread removes from its queue; only a fresh key press (no auto-repeat) toggles.
LRESULT CALLBACK key_proc(int code, WPARAM removed, LPARAM lparam) {
  if (code == HC_ACTION && removed == PM_REMOVE) {
    const MSG* m = reinterpret_cast<const MSG*>(lparam);
    if (m->message == WM_KEYDOWN && m->wParam == toggle_key && !(m->lParam & (1 << 30))) {
      fast_on = !fast_on;
      MessageBeep(fast_on ? MB_OK : MB_ICONHAND);
      report(fast_on ? "key: fast ON" : "key: fast OFF (original)");
    }
  }
  return CallNextHookEx(key_hook, code, removed, lparam);
}

void on_game_init() noexcept {
  static bool once = false;
  if (once) return;
  once = true;
  read_settings();
  main_thread = GetCurrentThreadId();
  stats.since = GetTickCount64();
  if (mode == Mode::kOff) { note("mode off: no hooks"); return; }
  install();
  if (installed)
    note("active: mode %s, cell %.0f, spot check every %u, %u mutator hooks", mode == Mode::kFast ? "fast" : "verify",
         cell_size, spot_check_every, kSiteCount);
  if (installed && mode == Mode::kFast && toggle_key) {
    key_hook = SetWindowsHookExW(WH_GETMESSAGE, key_proc, nullptr, main_thread);
    note("toggle key 0x%02X %s, start %s", toggle_key, key_hook ? "active" : "NOT available",
         fast_on ? "fast" : "original");
  }
}
#endif
}  // namespace

#ifndef WAYNETFIX_SELFTEST
BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
  if (reason == DLL_PROCESS_ATTACH) self_module = module;
  return TRUE;
}

extern "C" __declspec(dllexport) void Game_Init() { on_game_init(); }
extern "C" __declspec(dllexport) void Game_LoadBegin_NewGame() { report("load begin (new game)"); }
extern "C" __declspec(dllexport) void Game_LoadBegin_SaveGame() { report("load begin (save)"); }
extern "C" __declspec(dllexport) void Game_LoadBegin_ChangeLevel() { report("load begin (change level)"); }
extern "C" __declspec(dllexport) void Game_Exit() { report("exit"); }
#endif
