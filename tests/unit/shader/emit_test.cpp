// The emit leaf modules on small inputs: a module's bitcode and the calls
// that fail where the Rust panics, a sampler's words, an empty container. The
// modules as a whole are checked against the Rust by `refdiff emit`.
#include <array>
#include <limits>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "check.h"
#include "larp/core/hash.h"
#include "larp/shader/emit/bitcode.h"
#include "larp/shader/emit/container.h"
#include "larp/shader/emit/emit.h"
#include "larp/shader/emit/sampler.h"
#include "larp/shader/emit/shader.h"

using namespace larp;
namespace bc = larp::shader::emit::bitcode;
namespace ct = larp::shader::emit::container;

namespace {
std::string_view hash_of(std::span<const u8> b, std::array<char, 32>& hex) {
  hex = to_hex(blake3_128(b));
  return {hex.data(), hex.size()};
}
}  // namespace

TEST(emit_bitcode_module) {
  bc::Module m;
  const bc::Ty i32t = m.int_ty(32);
  CHECK(m.int_ty(32) == i32t && m.int_ty(1) != i32t);
  const bc::Ty fn = m.func_ty(m.void_ty(), {});
  const bc::V main = m.function("main", fn, std::nullopt, true);
  CHECK(m.function("main", i32t, bc::Attr::ReadNone, false) == main);
  const bc::V one = m.i32_const(1);
  CHECK(m.i32_const(1) == one && m.int_value(one) == std::optional<i64>(1));
  CHECK(m.int_value(m.i32_const(0xffff'ffffu)) == std::optional<i64>(-1));
  CHECK(m.int_value(m.bool_const(true)) == std::optional<i64>(-1) && !m.int_value(m.f32_const(0)));
  const usize entry = m.new_block();
  const usize exit = m.new_block();
  const bc::V sum = m.bin(entry, bc::Bin::Add, one, one);
  CHECK(sum == bc::V::inst(0) && m.type_of(sum) == i32t);
  const bc::V phi = m.phi(exit, i32t);
  m.set_phi(phi, {{sum, entry}});
  m.bin(exit, bc::Bin::Xor, phi, sum);
  CHECK(!m.term(entry));
  // Unterminated: nothing is written.
  CHECK(!m.write() && !m.failed());
  m.terminate(entry, bc::Term::br(exit));
  m.terminate(exit, bc::Term::ret());
  CHECK(m.term(entry) == std::optional(bc::Term::br(exit)));
  const auto bytes = m.write();
  REQUIRE(bytes.has_value());
  CHECK(bytes->size() % 4 == 0 && bytes->size() > 4);
  CHECK((*bytes)[0] == 'B' && (*bytes)[1] == 'C' && (*bytes)[2] == 0xC0 && (*bytes)[3] == 0xDE);
  m.single_latches();
  CHECK(m.write() == bytes);

  CHECK(bc::signed_vbr(0) == 0 && bc::signed_vbr(3) == 6 && bc::signed_vbr(-3) == 7);
  CHECK(bc::signed_vbr(std::numeric_limits<i64>::min()) == 1);
}

// The AMD line's empty_edge_blocks_are_left_out (bitcode.rs, ca64b8f7): b0 branches to j through the
// empty e1 and to b2, which goes on to j through the empty e2; j branches to k through the empty e3 and to
// k itself. e1 and e2 are left out (b0 and b2 go straight to j, whose phi then names them); e3 stays, as j
// reaches k already. Written, it is the module made in that shape to begin with.
TEST(emit_bitcode_skip_empty_edges) {
  const auto made = [](bool skipped_already) {
    bc::Module m;
    const bc::Ty i32t = m.int_ty(32);
    const bc::Ty fty = m.func_ty(i32t, {i32t, i32t});
    const bc::V f = m.function("dx.op.synthetic", fty, bc::Attr::ReadNone, false);
    m.function("main", m.func_ty(m.void_ty(), {}), std::nullopt, true);
    const usize b0 = m.new_block(), e1 = m.new_block(), b2 = m.new_block(), e2 = m.new_block();
    const usize j = m.new_block(), e3 = m.new_block(), k = m.new_block();
    const bc::V zero = m.i32_const(0), one = m.i32_const(1);
    const bc::V c = m.cmp(b0, bc::pred::kEq, zero, one);
    m.terminate(b0, bc::Term::cond_br(c, skipped_already ? j : e1, b2));
    m.terminate(e1, skipped_already ? bc::Term::ret() : bc::Term::br(j));
    const bc::V x = m.call(b2, f, {zero, one});
    m.terminate(b2, bc::Term::br(skipped_already ? j : e2));
    m.terminate(e2, skipped_already ? bc::Term::ret() : bc::Term::br(j));
    const bc::V p = m.phi(j, i32t);
    m.set_phi(p, {{zero, skipped_already ? b0 : e1}, {x, skipped_already ? b2 : e2}});
    m.terminate(j, bc::Term::cond_br(c, e3, k));
    m.terminate(e3, bc::Term::br(k));
    const bc::V q = m.phi(k, i32t);
    m.set_phi(q, {{p, e3}, {one, j}});
    m.call(k, f, {q, p});
    m.terminate(k, bc::Term::ret());
    if (!skipped_already) m.skip_empty_edges();
    CHECK(m.term(b0) == std::optional(bc::Term::cond_br(c, j, b2)));
    CHECK(m.term(b2) == std::optional(bc::Term::br(j)));
    CHECK(m.term(j) == std::optional(bc::Term::cond_br(c, e3, k)));
    CHECK(m.term(e3) == std::optional(bc::Term::br(k)));
    return m.write();
  };
  const auto skipped = made(false);
  REQUIRE(skipped.has_value());
  CHECK(skipped == made(true));
}

// The AMD line's heap_first_lane_decision_table (shader.rs, e63f5f13): on by default on an AMD host under
// Windows only; `1` / `0` (trimmed) say otherwise anywhere.
TEST(emit_heap_first_lane_decision) {
  using larp::shader::emit::detail::heap_first_lane_for;
  struct Case {
    bool amd, wine;
    std::optional<std::string_view> value;
    bool on;
  };
  const Case cases[] = {
      {true, false, std::nullopt, true},  {true, true, std::nullopt, false}, {false, false, std::nullopt, false},
      {false, true, std::nullopt, false}, {true, false, "", true},           {true, false, "  ", true},
      {true, false, "0", false},          {true, false, " 0 ", false},       {true, true, "1", true},
      {false, false, "1", true},          {false, true, " 1 ", true},        {false, false, "0", false},
  };
  for (const Case& c : cases) CHECK(heap_first_lane_for(c.amd, c.wine, c.value) == c.on);
}

// The AMD line's heap_handle_first_lane_pixel_only: the first lane is read (WAVE_OPS) only when asked, in a
// pixel shader, for an index that is uniform, not constant, and outside the lane pairing.
TEST(emit_heap_handle_first_lane) {
  namespace es = larp::shader::emit;
  const auto waves = [](bool pixel, bool constant, bool nonuniform, bool first_lane, bool paired) {
    es::shader::Shader s(pixel);
    const bc::V zero = s.m.i32_const(0);
    const bc::V index =
        constant ? s.m.i32_const(42) : s.op(s.entry, "threadId.i32", bc::Attr::ReadNone, s.t.i32, 93, {zero});
    const auto call = [&] { s.heap_handle_with_first_lane(s.entry, index, false, nonuniform, {11, 0}, first_lane); };
    if (paired) {
      es::with_lane_pairs([&] { call(); });
    } else {
      call();
    }
    return (s.flags & es::shader::flags::kWaveOps) != 0;
  };
  CHECK(waves(true, false, false, true, false));
  CHECK(!waves(true, false, false, false, false));
  CHECK(!waves(true, false, true, true, false));
  CHECK(!waves(true, true, false, true, false));
  CHECK(!waves(false, false, false, true, false));
  CHECK(!waves(true, false, false, true, true));
}

TEST(emit_bitcode_failures) {
  // A value read before it is made, outside a phi.
  bc::Module m;
  const bc::Ty i32t = m.int_ty(32);
  m.function("main", m.func_ty(m.void_ty(), {}), std::nullopt, true);
  const usize a = m.new_block();
  const usize b = m.new_block();
  const bc::V later = m.bin(b, bc::Bin::Add, m.i32_const(1), m.i32_const(2));
  m.bin(a, bc::Bin::Add, later, later);
  m.terminate(a, bc::Term::br(b));
  m.terminate(b, bc::Term::ret());
  CHECK(!m.failed() && !m.write());

  // Calls the Rust panics on.
  bc::Module n;
  const usize block = n.new_block();
  CHECK(!n.failed());
  n.load(block, n.i32_const(0));
  CHECK(n.failed() && !n.write());
  bc::Module o;
  o.aggregate(i32t, std::array{bc::V::inst(0)});
  CHECK(o.failed());
  bc::Module p;
  p.terminate(3, bc::Term::ret());
  CHECK(p.failed());
  // No blocks at all.
  CHECK(!bc::Module().write());
}

TEST(emit_sampler_words) {
  using shader::emit::StaticSampler;
  const StaticSampler s = StaticSampler::from_words({0, 0, 0, 0});
  CHECK(s.filter == 0 && s.address == (std::array<u32, 3>{1, 1, 1}) && s.max_anisotropy == 1 && s.comparison == 1);
  CHECK(s.border == 0 && s.mip_lod_bias == 0.0f && s.min_lod == 0.0f && s.max_lod == 0.0f);
  // Linear everywhere with a linear mip filter, clamp, LODs 1 to 2.5, bias -0.5, opaque white.
  const StaticSampler t = StaticSampler::from_words(
      {2u | 2u << 3 | 2u << 6 | 7u << 9, 0x100u | 0x280u << 12, 0x3f80u | 1u << 20 | 1u << 22 | 2u << 26, 2u << 30});
  CHECK(t.filter == 0x15 && t.address == (std::array<u32, 3>{3, 3, 3}) && t.max_anisotropy == 16);
  CHECK(t.min_lod == 1.0f && t.max_lod == 2.5f && t.mip_lod_bias == -0.5f && t.border == 2);
  CHECK(s != t && t == t);
  // Anisotropic, maximum reduction.
  CHECK(StaticSampler::from_words({2u << 29, 0, 2u << 20, 3u << 30}).filter == (0x55u | 3u << 7));
}

TEST(emit_pairs) {
  bc::Module m;
  const bc::Ty i32t = m.int_ty(32);
  const bc::Ty void_t = m.void_ty();
  m.function("main", m.func_ty(void_t, {}), std::nullopt, true);
  const bc::Ty lane_ty = m.func_ty(i32t, {i32t});
  m.ptr(lane_ty);
  const bc::V lane_fn = m.function("dx.op.waveGetLaneIndex", lane_ty, bc::Attr::ReadOnly, false);
  const bc::Ty store_ty = m.func_ty(void_t, {i32t, i32t});
  m.ptr(store_ty);
  const bc::V store_fn = m.function("dx.op.bufferStore.i32", store_ty, std::nullopt, false);
  const usize entry = m.new_block();
  const bc::V lane = m.call(entry, lane_fn, {m.i32_const(111)});
  const bc::V twice = m.bin(entry, bc::Bin::Add, lane, lane);
  m.call(entry, store_fn, {m.i32_const(69), twice});
  m.terminate(entry, bc::Term::ret());
  CHECK(m.dx_code(lane.index) == std::optional<i64>(111) && !m.dx_code(twice.index));
  const auto before = m.write();
  REQUIRE(before.has_value());
  // Every lane stores for itself: the sum and the store are made twice.
  bc::Module paired = m;
  CHECK(paired.pair_lanes(std::nullopt) == nullptr && !paired.failed());
  const auto after = paired.write();
  REQUIRE(after.has_value());
  CHECK(after->size() > before->size());

  // Group memory other than the counter's is refused, the module untouched.
  bc::Module shared = m;
  const bc::V lds = shared.global("lds", shared.array(4, i32t), 3);
  const auto with_lds = shared.write();
  const char* why = shared.pair_lanes(std::nullopt);
  REQUIRE(why != nullptr);
  CHECK(std::string_view(why) == "lane pairs: thread-group memory" && !shared.failed());
  CHECK(shared.write() == with_lds);
  CHECK(shared.pair_lanes(bc::Module::Counter{lds, 1, 2}) == nullptr && !shared.failed());
  CHECK(shared.write().has_value());

  // Where the Rust panics: a counter that is no value of the module.
  bc::Module bad = m;
  CHECK(std::string_view(bad.pair_lanes(bc::Module::Counter{bc::V::global(9), 0, 0})) == bc::kPairsPanicked);
  CHECK(bad.failed() && !bad.write());

  bc::Func f{"dx.op.waveActiveBallot", {}, bc::Attr::NoUnwind, false};
  CHECK(bc::effect(f) == bc::Effect::Lanes);
  f.name = "dx.op.cbufferLoadLegacy.f32";
  f.attr = bc::Attr::ReadOnly;
  CHECK(bc::effect(f) == bc::Effect::Pure);
  f.name = "dx.op.bufferLoad.i32";
  CHECK(bc::effect(f) == bc::Effect::Reads);
  f.attr = std::nullopt;
  CHECK(bc::effect(f) == bc::Effect::Writes);
}

TEST(emit_container_empty) {
  std::array<char, 32> hex{};
  // The Rust's bytes (refdiff-rs `emit container`).
  const auto dxbc = ct::build({});
  CHECK(dxbc.size() == 32 && hash_of(dxbc, hex) == "4986a51e679d513dec55b1a35245c0e0");
  const auto sig = ct::signature({}, true);
  CHECK(sig.size() == 8 && hash_of(sig, hex) == "359b3a33700aa9a3ceefc8e09343d242");
  ct::SigElement e;
  e.cols = 3;
  CHECK(ct::mesh_output_bytes(std::array{e}, {}, 33, 0) == 4 * 3 * 64);
}

// Module::existing_dx_op (bitcode.rs at 06c7b857): a `dx.op.` function already
// declared with exactly that signature, and nothing made when there is none.
TEST(emit_bitcode_existing_dx_op) {
  bc::Module m;
  const bc::Ty i32t = m.int_ty(32);
  const bc::Ty f32t = m.float_ty();
  const bc::V one = m.i32_const(1);
  const bc::V half = m.f32_const(0x3f00'0000);
  const bc::V args[] = {one, half};
  CHECK(!m.existing_dx_op("thing", f32t, i32t, args));
  const bc::V made = m.function("dx.op.thing", m.func_ty(f32t, {i32t, i32t, f32t}), bc::Attr::ReadNone, false);
  CHECK(m.existing_dx_op("thing", f32t, i32t, args) == std::optional<bc::V>(made));
  // Another return type, opcode type, argument count or argument type: none.
  CHECK(!m.existing_dx_op("thing", i32t, i32t, args));
  CHECK(!m.existing_dx_op("thing", f32t, f32t, args));
  CHECK(!m.existing_dx_op("thing", f32t, i32t, std::span<const bc::V>(args, 1)));
  const bc::V swapped[] = {half, one};
  CHECK(!m.existing_dx_op("thing", f32t, i32t, swapped));
  CHECK(!m.existing_dx_op("other", f32t, i32t, args));
  // A name past the Rust's 64-byte buffer goes the same way.
  const std::string name(80, 'n');
  CHECK(!m.existing_dx_op(name, f32t, i32t, args));
  const bc::V far = m.function("dx.op." + name, m.func_ty(f32t, {i32t, i32t, f32t}), std::nullopt, false);
  CHECK(m.existing_dx_op(name, f32t, i32t, args) == std::optional<bc::V>(far));
}
