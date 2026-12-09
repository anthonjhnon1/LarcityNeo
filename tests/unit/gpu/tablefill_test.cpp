// tablefill.rs: fills noted for the bind, layouts read into entries, the
// persistent tables read from the title's objects and their writes counted,
// and the counts.
#include <array>
#include <cstring>
#include <thread>
#include <vector>

#include "check.h"
#include "larp/gpu/descriptor.h"
#include "larp/gpu/tablefill.h"

using namespace larp;
namespace tf = larp::gpu::tablefill;

#define CK(...) CHECK((__VA_ARGS__))

namespace {

// A layout as the title has it: the slot count at +8, the runs' counts at
// +10 to +15, a word per entry from +24 with its index at bits 16 to 25.
struct Layout {
  alignas(8) std::array<u8, 128> bytes{};
  Layout(u16 count, std::array<u8, 6> runs, std::vector<u32> indices) {
    std::memcpy(&bytes[8], &count, 2);
    std::memcpy(&bytes[10], runs.data(), 6);
    for (usize i = 0; i < indices.size(); ++i) {
      const u32 word = indices[i] << 16 | 0x55;
      std::memcpy(&bytes[24 + 4 * i], &word, 4);
    }
  }
  u64 at() const { return reinterpret_cast<u64>(bytes.data()); }
};

// A title table object: its layout pointer (root index in the low bits) at
// +16, its table's address at +40.
struct Object {
  u64 pad0[2]{};
  u64 layout = 0;
  u64 pad1[2]{};
  u64 table = 0;
};
constexpr usize kLayoutAt = 16, kTableAt = 40;

}  // namespace

TEST(gpu_tablefill_a_fill_noted_for_its_bind) {
  tf::detail::reset();
  Layout l(4, {0, 2, 0, 1, 0, 1}, {0, 3, 1, 2});
  tf::filled(0x9000, l.at());
  CK(!tf::noted(0x9020));
  CK(tf::noted(0x9000) == std::optional<u64>(l.at()));
  CK(!tf::noted(0x9000));  // taken
  // A later fill replaces it; another thread's is its own; layout 0 none.
  tf::filled(0x9000, l.at());
  tf::filled(0xA000, l.at());
  CK(!tf::noted(0x9000) && tf::noted(0xA000));
  std::thread([&] { tf::filled(0xB000, l.at()); }).join();
  CK(!tf::noted(0xB000));
  tf::filled(0xC000, 0);
  CK(!tf::noted(0xC000));
  CK(tf::detail::total(tf::N::OddLayouts) == 0);
  // +10 or +12 set: counted, always.
  Layout odd(2, {1, 0, 0, 0, 0, 0}, {});
  tf::filled(0xD000, odd.at());
  CK(tf::detail::total(tf::N::OddLayouts) == 1);
  tf::detail::reset();
}

TEST(gpu_tablefill_entries_read_from_a_layout) {
  tf::detail::reset();
  // Transient: 2 views (+11), 1 unordered (+13), 1 constant (+15); +10 and
  // +12 not read; one index past the count left out.
  Layout l(4, {9, 2, 9, 1, 0, 1}, {3, 0, 7, 2});
  std::vector<u32> out{0xDEAD};
  CK(tf::entries(tf::Transient{l.at()}, out) == std::optional<u32>(4));
  CK(out == std::vector<u32>{0xDEAD, 3, 0, 2 | tf::kCbv << tf::kClassShift});
  out.clear();
  Layout l2(8, {0, 1, 0, 2, 0, 0}, {5, 6, 7});
  CK(tf::entries(tf::Transient{l2.at()}, out) == std::optional<u32>(8));
  CK(out == std::vector<u32>{5, 6 | tf::kUav << tf::kClassShift, 7 | tf::kUav << tf::kClassShift});
  out.clear();
  CK(!tf::entries(std::monostate{}, out) && !tf::entries(tf::Transient{0}, out) && out.empty());
  // A persistent index with no tables read: none.
  CK(!tf::entries(tf::Persistent{0}, out));
  tf::detail::reset();
}

TEST(gpu_tablefill_persistent_tables_and_their_writes) {
  tf::detail::reset();
  // Three objects, one null and one with no layout; the tables out of order.
  Layout a(4, {1, 1, 1, 0, 0, 0}, {0, 1, 2});  // persistent: +10 and +11 views, +12 and +13 unordered
  Layout b(2, {0, 1, 0, 0, 0, 0}, {1});
  Object oa{.layout = a.at() | 2, .table = 0x2'0000'1000};  // 4 slots: to 0x1080
  Object ob{.layout = b.at(), .table = 0x2'0000'0000};      // 2 slots: to 0x0040
  Object oc{.layout = 0, .table = 0x2'0000'8000};
  std::array<u64, 4> array{reinterpret_cast<u64>(&oa), 0, reinterpret_cast<u64>(&ob), reinterpret_cast<u64>(&oc)};
  u8 made = 0;
  tf::persistent_tables(reinterpret_cast<uptr>(array.data()), array.size(), reinterpret_cast<uptr>(&made), kLayoutAt,
                        kTableAt);
  // Not made yet: nothing.
  CK(std::holds_alternative<std::monostate>(tf::unfilled(0x2'0000'1000)));
  made = 1;
  CK(tf::unfilled(0x2'0000'1000) == tf::Described(tf::Persistent{0}));
  CK(tf::unfilled(0x2'0000'0000) == tf::Described(tf::Persistent{2}));
  CK(std::holds_alternative<std::monostate>(tf::unfilled(0x2'0000'1020)) &&
     std::holds_alternative<std::monostate>(tf::unfilled(0x2'0000'8000)));
  std::vector<u32> out;
  CK(tf::entries(tf::Persistent{0}, out) == std::optional<u32>(4));
  CK(out == std::vector<u32>{0, 1, 2 | tf::kUav << tf::kClassShift});
  out.clear();
  CK(!tf::entries(tf::Persistent{1}, out) && !tf::entries(tf::Persistent{9}, out));
  // Writes: each table met counts once a write.
  tf::written(0x2'0000'0020, 0x20);  // b's second slot
  CK(tf::writes(2) == 1 && tf::writes(0) == 0);
  tf::written(0x2'0000'0000, 0x1001);  // b, then one byte of a
  CK(tf::writes(2) == 2 && tf::writes(0) == 1);
  tf::written(0x2'0000'0040, 0xFC0);  // between them
  tf::written(0x2'0000'1080, 0x100);  // past a
  tf::written(0x1'0000'0000, 0x100);  // below all
  CK(tf::writes(2) == 2 && tf::writes(0) == 1);
  tf::written(0x2'0000'1070, 0x10);  // a's last slot
  CK(tf::writes(0) == 2 && tf::writes(1) == 0 && tf::writes(99) == 0);
  // Read once: a table object changed later is not seen.
  oa.table = 0x2'0000'4000;
  CK(tf::unfilled(0x2'0000'1000) == tf::Described(tf::Persistent{0}));
  tf::detail::reset();
}

TEST(gpu_tablefill_counts_and_the_install) {
  tf::detail::reset();
  // Without the card's time only Dropped and OddLayouts count.
  tf::add(tf::N::Found, 5);
  tf::add(tf::N::Dropped, 2);
  CK(tf::detail::total(tf::N::Found) == 0 && tf::detail::total(tf::N::Dropped) == 2);
  static bool times = true;
  tf::set_tablefill_hooks(tf::TablefillHooks{.cardzones_times = [] { return times; }});
  // A thread's counts reach the total every 256 additions.
  for (int i = 0; i < 255; ++i) tf::add(tf::N::Found, 1);
  CK(tf::detail::total(tf::N::Found) == 0);
  tf::add(tf::N::Entries, 10);
  CK(tf::detail::total(tf::N::Found) == 255 && tf::detail::total(tf::N::Entries) == 10);
  std::array<double, tf::kCounts> v{};
  v[static_cast<usize>(tf::N::Fills)] = 12.4;
  v[static_cast<usize>(tf::N::ByteViews)] = 0.25;
  v[static_cast<usize>(tf::N::RootConstantsSame)] = 3;
  // Rust's {:.0} and {:.1}: fixed, never exponent notation.
  const std::string t = tf::detail::text(v);
  CK(t.starts_with("12 fills noted; lists built 0 of transient tables") && t.find("0.2 views made of such bytes") != std::string::npos &&
     t.ends_with("blocks of constants 0 and 3"));
  tf::report(2.0);
  tf::set_tablefill_hooks({});
  // install(): descriptor's hook counts the writes.
  const auto before = gpu::descriptor::descriptor_hooks();
  tf::install();
  CK(gpu::descriptor::descriptor_hooks().tablefill_written != nullptr);
  gpu::descriptor::set_descriptor_hooks(before);
  tf::detail::reset();
}
