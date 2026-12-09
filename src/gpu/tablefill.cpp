#include "larp/gpu/tablefill.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format>
#include <memory>
#include <mutex>

#include "larp/core/log.h"

namespace larp::gpu::tablefill {

namespace {

template <class T>
T read_at(u64 at) noexcept {
  T v;
  std::memcpy(&v, reinterpret_cast<const void*>(static_cast<uptr>(at)), sizeof v);
  return v;
}

// The thread's last fill no bind has taken: the table's address and its
// layout (0: none).
thread_local u64 t_note_table = 0, t_note_layout = 0;

// The front end's place of the title's array of persistent table objects:
// the array's address, its count, the address of the byte that says they are
// made, and in an object the offsets of the layout pointer and of the
// table's address.
std::atomic<usize> g_objects[5]{};

struct Table {
  u64 start, end;
  u32 index;
};

// The persistent tables, by address, and by its index in the title's array
// each one's layout (0: no table there) and count of writes.
struct Tables {
  std::vector<Table> tables;
  std::vector<u64> layouts;
  std::unique_ptr<std::atomic<u64>[]> writes;
  usize count = 0;
  // The first table's start and the last one's end.
  u64 low = 0, high = 0;

  // The index of the table that begins at `table`.
  std::optional<u32> at(u64 table) const noexcept {
    const auto it = std::partition_point(tables.begin(), tables.end(), [&](const Table& t) { return t.start < table; });
    if (it == tables.end() || it->start != table) return std::nullopt;
    return it->index;
  }
};

// Set once, as the Rust's OnceLock; never freed but by detail::reset.
std::atomic<Tables*> g_persistent{nullptr};

Tables* persistent_get() noexcept { return g_persistent.load(std::memory_order_acquire); }

// The persistent tables, read from the title's array once the title has made
// its objects; none before (or without the front end's place of it).
const Tables* persistent() {
  if (Tables* p = persistent_get()) return p;
  usize o[5];
  for (usize i = 0; i < 5; ++i) o[i] = g_objects[i].load(std::memory_order_relaxed);
  const auto [array, count, made, layout_at, table_at] = o;
  if (array == 0 || count == 0 || made == 0 || *reinterpret_cast<const volatile u8*>(made) == 0) return nullptr;
  auto fresh = std::make_unique<Tables>();
  fresh->count = count;
  fresh->tables.reserve(count);
  fresh->layouts.assign(count, 0);
  for (usize i = 0; i < count; ++i) {
    const usize object = reinterpret_cast<const volatile usize*>(array)[i];
    if (object == 0) continue;
    const u64 layout = read_at<u64>(object + layout_at) & ~u64{3};
    const u64 start = read_at<u64>(object + table_at);
    if (layout == 0 || start == 0) continue;
    const u64 slots = read_at<u16>(layout + 8);
    fresh->layouts[i] = layout;
    fresh->tables.push_back(Table{start, start + 32 * slots, static_cast<u32>(i)});
  }
  std::ranges::sort(fresh->tables, {}, &Table::start);
  fresh->low = fresh->tables.empty() ? 0 : fresh->tables.front().start;
  for (const Table& t : fresh->tables) fresh->high = std::max(fresh->high, t.end);
  fresh->writes = std::make_unique<std::atomic<u64>[]>(count);
  Tables* expected = nullptr;
  Tables* const mine = fresh.get();
  if (!g_persistent.compare_exchange_strong(expected, mine, std::memory_order_acq_rel)) return expected;
  fresh.release();
  LARP_LOG(Debug, "gpu", "descriptor tables: the persistent ones read from the title's table objects",
           log_arg("tables", static_cast<u64>(mine->tables.size())), log_arg("low", std::format("{:#x}", mine->low)),
           log_arg("high", std::format("{:#x}", mine->high)));
  return mine;
}

std::mutex g_hooks_mu;
TablefillHooks g_hooks;

std::atomic<u64> g_total[kCounts]{};

// A thread's counts not yet in g_total, and how many were added since they
// last went there.
struct Local {
  u64 counts[kCounts]{};
  u32 adds = 0;
};
thread_local Local t_local;

// A thread's counts go to the total after this many additions.
constexpr u32 kTogether = 256;

std::mutex g_seen_mu;
std::array<u64, kCounts> g_seen{};

}  // namespace

void filled(u64 table, u64 layout) {
  add(N::Fills, 1);
  if (layout != 0) {
    // The layout the title's fill has just read, title data.
    const u8 a = read_at<u8>(layout + 10), b = read_at<u8>(layout + 12);
    if ((a | b) != 0) {
      add(N::OddLayouts, 1);
      LARP_LOG_ONCE(Warn, "gpu",
                    "descriptor tables: a transient table's layout has bytes +10 or +12 set, which its fill does not "
                    "read (said once; counted)",
                    log_arg("layout", std::format("{:#x}", layout)));
    }
  }
  t_note_table = table;
  t_note_layout = layout;
}

std::optional<u64> noted(u64 table) noexcept {
  if (t_note_table != table || t_note_layout == 0) return std::nullopt;
  const u64 layout = t_note_layout;
  t_note_table = t_note_layout = 0;
  return layout;
}

Described unfilled(u64 table) {
  const Tables* p = persistent();
  if (p == nullptr) return std::monostate{};
  if (const auto i = p->at(table)) return Persistent{*i};
  return std::monostate{};
}

std::optional<u32> entries(const Described& described, std::vector<u32>& out) {
  u64 layout = 0;
  bool is_persistent = false;
  if (const auto* t = std::get_if<Transient>(&described)) {
    layout = t->layout;
  } else if (const auto* q = std::get_if<Persistent>(&described)) {
    const Tables* p = persistent();
    if (p == nullptr || q->index >= p->layouts.size()) return std::nullopt;
    layout = p->layouts[q->index];
    is_persistent = true;
  } else {
    return std::nullopt;
  }
  if (layout == 0) return std::nullopt;
  const auto byte = [&](u64 at) -> u32 { return read_at<u8>(layout + at); };
  const u32 count = read_at<u16>(layout + 8);
  // The runs as the title's code that fills such a table reads them.
  const std::array<std::array<u32, 2>, 3> runs =
      is_persistent ? std::array<std::array<u32, 2>, 3>{{{kSrv, byte(10) + byte(11)}, {kUav, byte(12) + byte(13)}, {kCbv, byte(15)}}}
                    : std::array<std::array<u32, 2>, 3>{{{kSrv, byte(11)}, {kUav, byte(13)}, {kCbv, byte(15)}}};
  u64 at = layout + 24;
  out.reserve(out.size() + runs[0][1] + runs[1][1] + runs[2][1]);
  for (const auto& [cls, n] : runs) {
    for (u32 j = 0; j < n; ++j) {
      const u32 word = read_at<u32>(at);
      at += 4;
      const u32 k = word >> 16 & 0x3FF;
      if (k >= count) {
        LARP_LOG_ONCE(Warn, "gpu", "descriptor tables: a layout names an entry past the table's size; left out (said once)",
                      log_arg("layout", std::format("{:#x}", layout)), log_arg("k", k), log_arg("count", count));
        continue;
      }
      out.push_back(k | cls << kClassShift);
    }
  }
  return count;
}

void persistent_tables(uptr array, usize count, uptr made, usize layout_at, usize table_at) noexcept {
  const usize values[5] = {array, count, made, layout_at, table_at};
  for (usize i = 0; i < 5; ++i) g_objects[i].store(values[i], std::memory_order_relaxed);
}

u64 writes(u32 i) noexcept {
  const Tables* p = persistent_get();
  if (p == nullptr || i >= p->count) return 0;
  return p->writes[i].load(std::memory_order_relaxed);
}

void written(u64 dst, u64 len) noexcept {
  Tables* p = persistent_get();
  if (p == nullptr) return;
  const u64 end = dst + len;
  if (end <= p->low || dst >= p->high) return;
  // Tables are disjoint: from the last that begins at or before `dst`.
  const auto first = std::partition_point(p->tables.begin(), p->tables.end(), [&](const Table& t) { return t.start <= dst; });
  for (auto it = first == p->tables.begin() ? first : first - 1; it != p->tables.end() && it->start < end; ++it) {
    if (it->end > dst) p->writes[it->index].fetch_add(1, std::memory_order_relaxed);
  }
}

void add(N n, u64 by) {
  const auto i = static_cast<usize>(n);
  if (n == N::Dropped || n == N::OddLayouts) {
    g_total[i].fetch_add(by, std::memory_order_relaxed);
    return;
  }
  bool (*times)() = nullptr;
  {
    const std::lock_guard lock(g_hooks_mu);
    times = g_hooks.cardzones_times;
  }
  if (times == nullptr || !times()) return;
  Local& l = t_local;
  l.counts[i] += by;
  if (++l.adds == kTogether) {
    l.adds = 0;
    for (usize k = 0; k < kCounts; ++k) {
      if (const u64 v = std::exchange(l.counts[k], 0); v != 0) g_total[k].fetch_add(v, std::memory_order_relaxed);
    }
  }
}

void report(double frames) {
  std::array<double, kCounts> v{};
  {
    const std::lock_guard lock(g_seen_mu);
    for (usize i = 0; i < kCounts; ++i) {
      const u64 now = g_total[i].load(std::memory_order_relaxed);
      v[i] = static_cast<double>(now - g_seen[i]) / frames;
      g_seen[i] = now;
    }
  }
  log_text(Level::Info, "gpu",
           std::format("descriptor tables from the title's fills (LARP_CARD_TIMES), per frame over {:.0f} frames: {}",
                       frames, detail::text(v)));
}

void set_tablefill_hooks(const TablefillHooks& h) noexcept {
  const std::lock_guard lock(g_hooks_mu);
  g_hooks = h;
}

namespace detail {

u64 total(N n) noexcept { return g_total[static_cast<usize>(n)].load(std::memory_order_relaxed); }

std::string text(const std::array<double, kCounts>& v) {
  const auto at = [&](N n) { return v[static_cast<usize>(n)]; };
  return std::format(
      "{:.0f} fills noted; lists built {:.0f} of transient tables, {:.0f} of persistent ones ({:.0f} entries, {:.0f} of "
      "them views named by their bytes' place in the heap view; {:.1f} views made of such bytes for a stage whose "
      "program takes the entry as a slot alone, {:.1f} of them for a program that takes every entry of the table so); "
      "binds of a standing list: {:.0f} with nothing owed by the entries their stage reads ({:.0f} of them with no "
      "entry of the list owed: none read), {:.0f} that made {:.0f} entries readable; {:.0f} standing lists taken again "
      "(a staged slot may have moved), {:.0f} with their entries' work owed again (bits emptied), {:.0f} with their "
      "buffer objects' entries' work owed again (a write lock on an object opened); {:.1f} lists copied forward into "
      "a bind's scratch chunk; {:.1f} draws or dispatches dropped for a table nothing described; {:.1f} fills whose "
      "layout has +10 or +12 set; {:.0f} transient lists built from the list of the fill before at their root slot, "
      "{:.0f} entries carried from it, {:.0f} of those lists in its place (no word changed); root arguments at a bind, "
      "sent and not sent as the host list had them: tables {:.0f} and {:.0f}, views {:.0f} and {:.0f}, blocks of "
      "constants {:.0f} and {:.0f}",
      at(N::Fills), at(N::BuiltTransient), at(N::BuiltPersistent), at(N::Entries), at(N::Bytes), at(N::ByteViews),
      at(N::ByteViewsEvery), at(N::Found), at(N::Skipped), at(N::Worked), at(N::WorkedEntries), at(N::Retaken),
      at(N::Emptied), at(N::Opened), at(N::Copied), at(N::Dropped), at(N::OddLayouts), at(N::Carries), at(N::Carried),
      at(N::CarriesInPlace), at(N::RootTables), at(N::RootTablesSame), at(N::RootViews), at(N::RootViewsSame),
      at(N::RootConstants), at(N::RootConstantsSame));
}

void reset() noexcept {
  delete g_persistent.exchange(nullptr, std::memory_order_acq_rel);
  for (auto& o : g_objects) o.store(0, std::memory_order_relaxed);
  for (auto& t : g_total) t.store(0, std::memory_order_relaxed);
  t_local = Local{};
  t_note_table = t_note_layout = 0;
  const std::lock_guard lock(g_seen_mu);
  g_seen = {};
}

}  // namespace detail

}  // namespace larp::gpu::tablefill
