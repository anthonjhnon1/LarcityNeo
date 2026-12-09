// Descriptor tables as the title describes them: what a table bound by
// address holds, told where the title makes it (port of larp-gpu
// tablefill.rs at 06c7b857).
//
// The title's unit is the fill. A flush that needs a table allocates it in
// the context's transient page, fills it whole in one call (the table's
// address and its layout) and binds it in the same call, on the same thread.
// Nothing writes the table after the fill, and a table bound again with no
// fill is the same table. The front end detours both fill functions; after
// the title's own fill each leaves a note for its thread (`filled`), which
// the bind call of that very address takes (`noted`).
//
// The persistent tables of the title's global blocks are bound by address
// with no fill. Each is a table object made once at the title's init with
// its address and its layout, and the objects stand in one array of the
// title's, read here once the title has made them (`persistent_tables`).
// Their entries are written only through the device's
// CopyDescriptorsSimple, which tells each write here (`written`): a table's
// count of writes is what a list built from it stands under.
//
// draw.rs (the lists made from a description) is still the Rust's, and the
// front end's calls (apps/larp/layer.h) still reach the Rust's.
// cardzones::times goes through TablefillHooks. Not ported: the three
// diagnostics-only counts of the carry check and the diagnostics line.
#pragma once

#include <array>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "larp/core/base.h"

namespace larp::gpu::tablefill {

// What describes a table bound by address: nothing (not the table of the
// thread's last fill, not a persistent table), the table of a fill with the
// layout the fill was given, or persistent table `index` of the title's
// array.
struct Transient {
  u64 layout;
  friend bool operator==(const Transient&, const Transient&) = default;
};
struct Persistent {
  u32 index;
  friend bool operator==(const Persistent&, const Persistent&) = default;
};
using Described = std::variant<std::monostate, Transient, Persistent>;

// An entry's class in a layout, in the order the title lays the runs out.
// An entry of `entries` is its index in the table with the class at
// kClassShift.
inline constexpr u32 kSrv = 0;
inline constexpr u32 kUav = 1;
inline constexpr u32 kCbv = 2;
inline constexpr u32 kClassShift = 16;
// The entry's index in the table.
inline constexpr u32 kIndex = 0xFFFF;

// The title has filled the table at `table` (the address its bind passes)
// whole, as `layout` lays it out; called after the fill, on the thread that
// filled. A layout with byte +10 or +12 set is counted and the first said.
void filled(u64 table, u64 layout);
// The layout of the calling thread's last fill, if it filled the table at
// `table`, which the thread binds now: the note is taken.
[[nodiscard]] std::optional<u64> noted(u64 table) noexcept;
// What describes `table`, bound with no fill of the calling thread's before
// it: the persistent table at that address, else nothing.
[[nodiscard]] Described unfilled(u64 table);
// The size in slots of the table `described` describes, with its entries
// appended to `out`, read from its layout now. None for no description or no
// layout. An entry at or past the table's size is left out (said once).
[[nodiscard]] std::optional<u32> entries(const Described& described, std::vector<u32>& out);

// Where the title keeps its persistent tables: `count` pointers from `array`
// to table objects, each with its layout pointer at `layout_at` (the low two
// bits the table's root index) and its table's address at `table_at`; an
// object is null for a block that has no layout. The array is read once the
// byte at `made` is set. Called by the front end before the title runs.
void persistent_tables(uptr array, usize count, uptr made, usize layout_at, usize table_at) noexcept;
// The count of writes into persistent table `i` so far.
[[nodiscard]] u64 writes(u32 i) noexcept;
// The device wrote the view descriptors [dst, dst + len) (bytes): each
// persistent table it meets has its count of writes moved.
void written(u64 dst, u64 len) noexcept;

// What is counted of tables' lists, since the start (the release build's
// counts: the carry check's three are diagnostics-only).
enum class N : u8 {
  Fills,
  BuiltTransient,
  BuiltPersistent,
  Entries,
  Bytes,
  ByteViews,
  ByteViewsEvery,
  Found,
  Skipped,
  Worked,
  WorkedEntries,
  Retaken,
  Emptied,
  Opened,
  Copied,
  Carries,
  Carried,
  CarriesInPlace,
  RootTables,
  RootTablesSame,
  RootViews,
  RootViewsSame,
  RootConstants,
  RootConstantsSame,
  Dropped,
  OddLayouts,
};
inline constexpr usize kCounts = static_cast<usize>(N::OddLayouts) + 1;
// Counts `by` of `n`: Dropped and OddLayouts at once, always; the rest only
// with the card's time (cardzones::times), each thread adding to the total
// 256 additions at a time.
void add(N n, u64 by);
// Behind the report of the card's time (LARP_CARD_TIMES): the counts since
// the last report, `frames` being the frames of that time.
void report(double frames);

// What tablefill takes from cardzones.rs.
struct TablefillHooks {
  bool (*cardzones_times)() = nullptr;  // cardzones::times
};
void set_tablefill_hooks(const TablefillHooks& hooks) noexcept;

// Fills the hooks of the modules that call into this one: DescriptorHooks'
// tablefill_written.
void install();

namespace detail {
// The counts' totals now.
[[nodiscard]] u64 total(N n) noexcept;
// The report's text of counts per frame.
[[nodiscard]] std::string text(const std::array<double, kCounts>& v);
// Tests: the persistent tables forgotten and their place, the counts zeroed
// (this thread's too).
void reset() noexcept;
}  // namespace detail

}  // namespace larp::gpu::tablefill
