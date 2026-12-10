// The title hooks' parts that need no title (apps/larp hooks.cpp): the UI
// pool's size, the settings cave's code, the upscaler pick's map, the
// first-person hold, the release's table entries, a resource map's physical chunks, the stream band, the
// alias table's instruction, the buffer and lock readers, and the installs'
// answers for a build with no table.
#include <array>
#include <cstring>

#include "../../../apps/larp/hooks.h"
#include "check.h"
#include "larp/hle/modules/lifecycle.h"

using namespace larp;
namespace hooks = larp::app::title_hooks;

// Upstream 948acdd9 (#4447): the output's changes are said, but not at the end.
TEST(hooks_audio_output_changes_not_said_while_ending) {
  using hooks::detail::audio_change_reported;
  CHECK(audio_change_reported(false, true, false));
  CHECK(audio_change_reported(true, false, false));
  CHECK(!audio_change_reported(true, true, false));
  CHECK(!audio_change_reported(false, true, true));
  CHECK(!audio_change_reported(true, false, true));
  CHECK(!hle::lifecycle::title_ending());
}

TEST(hooks_ui_pool) {
  // hooks.rs `ui_pool_matches_known_console_and_1440p_sizes`.
  CHECK(hooks::ui_pool_bytes_for(1920, 1080) == 0x0520'0000);  // 82 MiB (the smaller console's stock)
  CHECK(hooks::ui_pool_bytes_for(2560, 1440) == 0x05E0'0000);  // 94 MiB
  CHECK(hooks::ui_pool_bytes_for(3840, 2160) == 0x0800'0000);  // 128 MiB
  CHECK(hooks::ui_pool_bytes_for(1664, 936) == 0x04E0'0000);   // 78 MiB
  CHECK(hooks::ui_pool_bytes_for(1280, 720) == 0x0480'0000);   // 72 MiB
  CHECK(hooks::ui_pool_bytes_for_layout({5160, 2160}, {3440, 1440}) == u32{128} << 20);
  CHECK(hooks::ui_pool_bytes_for_layout({3840, 2160}, {3440, 1440}) == u32{106} << 20);
  CHECK(hooks::ui_pool_bytes_for_layout({7680, 2160}, {5120, 1440}) == u32{188} << 20);
  CHECK(hooks::ui_pool_bytes_for_layout({3840, 2160}, {5120, 1440}) == u32{124} << 20);
}

TEST(hooks_settings_cave) {
  // hooks.rs `settings_copy_reads_the_shared_hud_size`.
  const uptr base = 0x1'4000'0000;
  const uptr stage = base + 0x0800'0000;
  const auto staged = hooks::settings_cave_bytes(base, {3440, 1440}, {5160, 2160}, stage);
  REQUIRE(staged.has_value());
  usize load = staged->size();
  for (usize i = 0; i + 3 <= staged->size(); ++i)
    if ((*staged)[i] == 0x48 && (*staged)[i + 1] == 0x8b && (*staged)[i + 2] == 0x05) {
      load = i;
      break;
    }
  REQUIRE(load + 7 <= staged->size());
  i32 displacement = 0;
  std::memcpy(&displacement, staged->data() + load + 3, 4);
  CHECK(base + hooks::kSettingsCave + load + 7 + static_cast<uptr>(static_cast<i64>(displacement)) == stage);

  // With no staged size the legacy size is an immediate; the code ends in
  // the jump back to the instruction after the copy's 11 bytes.
  const auto plain = hooks::settings_cave_bytes(base, {3440, 1440}, {3840, 2160}, std::nullopt);
  REQUIRE(plain.has_value());
  REQUIRE(plain->size() == 57);
  const u8 head[] = {0xc5, 0xfe, 0x7f, 0x86, 0x38, 0x06, 0, 0, 0xc6, 0x86, 0x38, 0x06, 0, 0, 0x01, 0x48, 0xb8};
  CHECK(std::memcmp(plain->data(), head, sizeof head) == 0);
  u64 legacy = 0, output = 0;
  std::memcpy(&legacy, plain->data() + 17, 8);
  std::memcpy(&output, plain->data() + 34, 8);
  CHECK(legacy == ((u64{2160} << 32) | 3840));
  CHECK(output == ((u64{1440} << 32) | 3440));
  CHECK((*plain)[52] == 0xe9);
  i32 back = 0;
  std::memcpy(&back, plain->data() + 53, 4);
  CHECK(i64{hooks::kSettingsCave} + 57 + back == i64{0x01d7'0b98} + 11);
  // A staged size out of a displacement's reach.
  CHECK(!hooks::settings_cave_bytes(base, {3440, 1440}, {3840, 2160}, base + 0x1'0000'0000));
}

TEST(hooks_map_upscaler_mode) {
  // hooks.rs `map_upscaler_mode_handles_series_s_fallback_and_pc_upscaler`.
  CHECK(hooks::map_upscaler_mode(7, 0x40, false) == 6);
  CHECK(hooks::map_upscaler_mode(7, 0x00, false) == 6);
  CHECK(hooks::map_upscaler_mode(6, 0x40, false) == 6);
  CHECK(hooks::map_upscaler_mode(6, 0x40, true) == 7);
  CHECK(hooks::map_upscaler_mode(6, 0x00, true) == 6);
  CHECK(hooks::map_upscaler_mode(7, 0x40, true) == 7);
  for (const u32 mode : {0u, 1u, 5u, 8u}) {
    CHECK(hooks::map_upscaler_mode(mode, 0x40, false) == mode);
    CHECK(hooks::map_upscaler_mode(mode, 0x40, true) == mode);
  }
}

TEST(hooks_first_person) {
  // firstperson.rs `holds_first_person_and_gives_the_titles_mode_back`.
  u32 mode = 1;
  const auto select = [&mode] {
    hooks::first_person_selecting(&mode);
    return mode;
  };
  CHECK(select() == 1);
  hooks::first_person_set(true);
  CHECK(hooks::first_person_on());
  CHECK(select() == 2);
  // Held: a second look does not take 2 for the title's mode.
  CHECK(select() == 2);
  hooks::first_person_set(false);
  CHECK(select() == 1);
  CHECK(select() == 1);
}

TEST(hooks_release_tables) {
  constexpr std::string_view kBuild = "b99f876b74d4a77f03af5f878223b27bd647b5c35a79d5decd9f716504239e93";
  const game::hooks::Hooks* const h = game::hooks::hooks(kBuild);
  REQUIRE(h != nullptr);
  // larp-game hooks.rs `the_audio_mix_early_return_goes_to_the_unlocking_exit`.
  REQUIRE(h->audio_mix_unlock.has_value());
  const game::hooks::AudioMixUnlock& p = *h->audio_mix_unlock;
  const i64 next = static_cast<i64>(p.rva) + 6;
  i32 old_rel = 0;
  std::memcpy(&old_rel, p.bytes.data() + 2, 4);
  CHECK(p.bytes[0] == 0x0F && p.bytes[1] == 0x84);
  CHECK(next + old_rel > static_cast<i64>(p.tail));
  const auto patched = p.patched();
  REQUIRE(patched.has_value());
  i32 rel = 0;
  std::memcpy(&rel, patched->data() + 2, 4);
  CHECK(next + rel == static_cast<i64>(p.tail));
  CHECK((*patched == std::array<u8, 6>{0x0F, 0x84, 0x32, 0x05, 0x00, 0x00}));
  game::hooks::AudioMixUnlock far = p;
  far.tail = p.rva + 0x1'0000'0000;
  CHECK(!far.patched());
  // `spatial_audio_init_prologue_meets_detour_invariants`.
  REQUIRE(h->spatial_audio_init.has_value());
  CHECK(h->spatial_audio_init->init.rva == 0x1E7'F580);
  CHECK(h->spatial_audio_init->init.entry.size() == 12);
  CHECK(h->spatial_audio_init->init.rip_relative.empty());
  CHECK(h->spatial_audio_init->force_stereo_rva == 0x9AE'A534);
  // apps/larp hooks.rs range_allocator_tests.
  REQUIRE(h->range_allocator.has_value());
  const game::hooks::RangeAllocator& r = *h->range_allocator;
  const game::hooks::Load& l = r.is_free_node_head;
  REQUIRE(l.old.size() == 9 && l.new_.size() == 9);
  CHECK(l.old[7] == 0x74 && l.new_[7] == 0x76);
  usize differ = 0;
  for (usize i = 0; i < 9; ++i) differ += l.old[i] != l.new_[i];
  CHECK(differ == 1);
  CHECK(r.slot_ensure.entry.size() == 15 && r.slot_ensure.rip_relative.empty());
  CHECK(r.watermark == r.capacity + 0x12);
  CHECK(r.head_a == r.capacity + 0x14);
  CHECK(r.head_b == r.capacity + 0x16);
  // lod_scale_tests.
  REQUIRE(h->lod_scale.has_value());
  CHECK(h->lod_scale->scale == 0x0a15'e200 && h->lod_scale->metres == 0x06b5'20b0);
  REQUIRE(h->first_person.has_value());
  CHECK(h->first_person->select.rva == 0x83'17A0 && h->first_person->view_mode_at == 0x98);
}

TEST(hooks_physical_chunks) {
  // Two virtual chunks, then three physical ones: {source, destination, size}.
  alignas(8) u8 map[16 + 24 * 5] = {};
  map[0] = 2;
  map[1] = 3;
  const auto chunk = [&](usize i, u64 source, u64 destination, u64 size) {
    const u64 c[3] = {source, destination, size};
    std::memcpy(map + 16 + 24 * i, c, sizeof c);
  };
  chunk(0, 1, 0x1000, 0x10);
  chunk(1, 2, 0x2000, 0x20);
  chunk(2, 3, 0x7000'0000'0000, 0x800);
  chunk(3, 4, 0, 0x801);
  chunk(4, 5, 0x7000'0001'0000, 0x20000);
  const auto chunks = hooks::physical_chunks(map);
  REQUIRE(chunks.size() == 3);
  CHECK((chunks[0] == std::pair<uptr, usize>(0x7000'0000'0000, 0x800)));
  CHECK((chunks[1] == std::pair<uptr, usize>(0, 0x801)));
  CHECK((chunks[2] == std::pair<uptr, usize>(0x7000'0001'0000, 0x20000)));
  map[1] = 0;
  CHECK(hooks::physical_chunks(map).empty());
}

TEST(hooks_stream_band) {
  const float t[3] = {4.0F, 16.0F, 64.0F};
  // The first threshold past d2 * scale names the band, 3 the finest.
  CHECK(hooks::stream_band_of(1.0F, t, 3, 1.0F, 0) == 3);
  CHECK(hooks::stream_band_of(4.0F, t, 3, 1.0F, 0) == 2);  // not past it: the next
  CHECK(hooks::stream_band_of(10.0F, t, 3, 1.0F, 0) == 2);
  CHECK(hooks::stream_band_of(10.0F, t, 3, 2.0F, 0) == 1);
  CHECK(hooks::stream_band_of(100.0F, t, 3, 1.0F, 0) == 0);
  // With no thresholds nothing is read.
  CHECK(hooks::stream_band_of(100.0F, nullptr, 0, 1.0F, 0) == 3);
  // The texture detail's levels come off, down to 0.
  CHECK(hooks::stream_band_of(1.0F, t, 3, 1.0F, 1) == 2);
  CHECK(hooks::stream_band_of(1.0F, t, 3, 1.0F, 3) == 0);
  CHECK(hooks::stream_band_of(1.0F, t, 3, 1.0F, 9) == 0);
  CHECK(hooks::stream_band_of(10.0F, t, 3, 1.0F, 1) == 1);
  // More thresholds than bands.
  const float many[5] = {1, 2, 3, 4, 5};
  CHECK(hooks::stream_band_of(4.5F, many, 5, 1.0F, 0) == 0);
}

TEST(hooks_lea_to) {
  const std::array<u8, 3> head{0x48, 0x8D, 0x0D};
  const auto near = hooks::lea_to(0x1'4000'1000, head, 0x1'4000'2000);
  REQUIRE(near.has_value());
  // rel32 from the instruction's end (7 bytes on).
  const std::array<u8, 7> want{0x48, 0x8D, 0x0D, 0xF9, 0x0F, 0x00, 0x00};
  CHECK(*near == want);
  const auto back = hooks::lea_to(0x1'4000'1000, head, 0x1'4000'0000);
  REQUIRE(back.has_value());
  i32 disp = 0;
  std::memcpy(&disp, back->data() + 3, 4);
  CHECK(disp == -0x1007);
  CHECK(!hooks::lea_to(0x1'4000'1000, head, 0x3'4000'1000));
  CHECK(!hooks::lea_to(0x3'4000'1000, head, 0x1'4000'1000));
}

TEST(hooks_resource_and_lock) {
  // rage_gpu_buffer: count +8, stride +0xC (low 12 bits), bind +0xE,
  // mem_flags +0x10, memory +0x18.
  alignas(8) u8 buffer[0x40] = {};
  const u32 count = 100;
  const u16 stride = 0xF000 | 24;
  const u16 bind = 0x88;
  const u16 mem_flags = 0x985;
  const u64 memory = 0x1234'5678'9000;
  std::memcpy(buffer + 8, &count, 4);
  std::memcpy(buffer + 0xC, &stride, 2);
  std::memcpy(buffer + 0xE, &bind, 2);
  std::memcpy(buffer + 0x10, &mem_flags, 2);
  std::memcpy(buffer + 0x18, &memory, 8);
  const app::layer::Resource r = hooks::resource_at(buffer);
  CHECK(r.len == 2400);
  CHECK(r.bind == 0x88);
  CHECK(r.mem_flags == 0x985);
  CHECK(r.memory == memory);
  // rage_tex_lock: ptr +0, size +0x18, resource +0x30, mode +0x3C.
  alignas(8) u8 lock[0x40] = {};
  const u64 ptr = 0x7000'0000;
  const u32 size = 0x400;
  std::memcpy(lock, &ptr, 8);
  std::memcpy(lock + 0x18, &size, 4);
  lock[0x3C] = 4;
  app::layer::Lock l = hooks::lock_at(lock);
  CHECK(l.ptr == ptr);
  CHECK(l.size == 0x400);
  CHECK(l.mode == 4);
  CHECK(!l.resource);
  const u64 at = reinterpret_cast<u64>(&buffer[0]);
  std::memcpy(lock + 0x30, &at, 8);
  l = hooks::lock_at(lock);
  REQUIRE(l.resource.has_value());
  CHECK(l.resource->len == 2400);
}

TEST(hooks_unknown_build) {
  // No table for a build: the three that the layer cannot run without say
  // so and write nothing; the others only warn.
  const std::string_view none = "0000000000000000000000000000000000000000000000000000000000000000";
  const auto pager = hooks::stream_pager(none, 0, std::nullopt);
  REQUIRE(pager.has_value());
  CHECK(pager->find("stream pager") != std::string::npos);
  const auto pieces = hooks::pieces::install(none, 0);
  REQUIRE(pieces.has_value());
  CHECK(pieces->find("pieces") != std::string::npos);
  const auto copies = hooks::copyback::install(none, 0);
  REQUIRE(copies.has_value());
  CHECK(copies->find("copies back") != std::string::npos);
  hooks::constant_uploads(none, 0);
  hooks::audio_mix_unlock(none, 0);
  hooks::spatial_audio_init(none, 0);
  hooks::capacities(none, 0);
  hooks::range_allocator(none, 0);
  hooks::ui_pool_for_resolution(none, 0, false, {2560, 1440});
  CHECK(hooks::ultrawide_output(none, 0, false, {3440, 1440}, {3840, 2160}).has_value());
  hooks::streamed_final(none, 0);
  hooks::render_phases_create(none, 0);
  hooks::reflex(none, 0);
  hooks::global_tables(none, 0);
  hooks::descriptor_tables(none, 0);
  hooks::wcheap_final(none, 0);
  hooks::view_pool_free(none, 0);
  hooks::stream_band_choice(none, 0);
  hooks::settings(none, 0);
  hooks::lod_scale(none, 0);
  hooks::first_person(none, 0);
  hooks::rain_height_range(none, 0);
  hooks::video_planes(none, 0);
  CHECK(!hooks::camera_source(none, 0));
  CHECK(!hooks::bvh_memory(none, 0));
}
