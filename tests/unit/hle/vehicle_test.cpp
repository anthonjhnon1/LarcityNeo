#include "larp/hle/vehicle.h"

#ifdef _WIN32

#include <cstring>
#include <vector>

#include "check.h"

namespace {

using namespace larp;
using namespace larp::hle::vehicle;
using namespace larp::hle::vehicle::detail;

void write_u64(std::vector<u8>& buf, usize off, u64 val) {
  std::memcpy(buf.data() + off, &val, sizeof(val));
}

void write_u32(std::vector<u8>& buf, usize off, u32 val) {
  std::memcpy(buf.data() + off, &val, sizeof(val));
}

}  // namespace

TEST(vehicle_auto_center_mode_delays_for_1_5s_and_cycles) {
  CHECK(!should_bypass_auto_center_at(AutoCenterMode::On, 100, 200));
  CHECK(should_bypass_auto_center_at(AutoCenterMode::Off, 0, 10'000'000));
  // Auto mode: no mouse motion yet -> allow centering.
  CHECK(!should_bypass_auto_center_at(AutoCenterMode::Auto, 0, 500'000));
  // Within 1.5 s of mouse motion -> hold camera free.
  CHECK(should_bypass_auto_center_at(AutoCenterMode::Auto, 1'000'000, 2'499'999));
  // At/after 1.5 s idle -> smoothly auto-center.
  CHECK(!should_bypass_auto_center_at(AutoCenterMode::Auto, 1'000'000, 2'500'000));

  set_auto_center_mode(AutoCenterMode::On);
  CHECK(cycle_auto_center() == AutoCenterMode::Auto);
  CHECK(cycle_auto_center() == AutoCenterMode::Off);
  CHECK(cycle_auto_center() == AutoCenterMode::On);
}

TEST(vehicle_cinematic_camera_active_matches_dominant_director) {
  std::vector<u8> arena(CAM_GAMEPLAY_DIRECTOR + 16, 0);
  const uptr base = reinterpret_cast<uptr>(arena.data());
  std::vector<u64> cin_a(0x60, 0);
  std::vector<u64> cin_b(0x60, 0);
  std::vector<u64> gameplay(0x60, 0);
  std::vector<u64> other(0x60, 0);

  auto set_rs = [](std::vector<u64>& dir, u32 val) {
    std::memcpy(reinterpret_cast<u8*>(dir.data()) + CAM_DIR_RENDER_STATE_OFF, &val, sizeof(val));
  };
  set_rs(cin_a, 3);
  set_rs(cin_b, 3);

  const u64 cin_a_ptr = reinterpret_cast<u64>(cin_a.data());
  const u64 cin_b_ptr = reinterpret_cast<u64>(cin_b.data());
  const u64 game_ptr = reinterpret_cast<u64>(gameplay.data());
  const u64 other_ptr = reinterpret_cast<u64>(other.data());

  CHECK(!cinematic_camera_active_in(base).first);

  write_u64(arena, CAM_GAMEPLAY_DIRECTOR, game_ptr);
  write_u64(arena, CAM_CINEMATIC_DIRECTOR, cin_a_ptr);
  write_u64(arena, CAM_CINEMATIC_ALT_DIRECTOR, cin_b_ptr);
  write_u64(arena, CAM_DOMINANT_DIRECTOR, game_ptr);
  CHECK(!cinematic_camera_active_in(base).first);

  using CamState = std::pair<bool, std::string_view>;
  write_u64(arena, CAM_DOMINANT_DIRECTOR, cin_a_ptr);
  CHECK(cinematic_camera_active_in(base) == (CamState{true, "cinematic_1470"}));

  write_u64(arena, CAM_DOMINANT_DIRECTOR, cin_b_ptr);
  CHECK(cinematic_camera_active_in(base) == (CamState{true, "cinematic_1478"}));

  write_u64(arena, CAM_DOMINANT_DIRECTOR, game_ptr);
  set_rs(cin_b, 1);
  CHECK(cinematic_camera_active_in(base) == (CamState{true, "cinematic_1478"}));

  set_rs(cin_b, 3);
  write_u64(arena, CAM_DOMINANT_DIRECTOR, other_ptr);
  CHECK(cinematic_camera_active_in(base) == (CamState{true, "non_gameplay"}));

  write_u64(arena, CAM_GAMEPLAY_DIRECTOR, 0);
  write_u64(arena, CAM_CINEMATIC_DIRECTOR, 0x100);
  write_u64(arena, CAM_CINEMATIC_ALT_DIRECTOR, 0x100);
  write_u64(arena, CAM_DOMINANT_DIRECTOR, 0x100);
  CHECK(!cinematic_camera_active_in(base).first);
}

TEST(vehicle_equipped_weapon_hash_detects_unarmed_and_pistol) {
  std::vector<u8> arena(PED_COMP_POOLS + 16, 0);
  std::vector<u8> player(0x100, 0);
  player[0x30] = ENTITY_TYPE_PED;
  constexpr usize ped_idx = 1;
  constexpr u32 ped_handle = 0x0046'0000u | static_cast<u32>(ped_idx);
  write_u32(player, 0x9c, ped_handle);

  constexpr usize stride = PED_COMP_WEAPON + 2;
  std::vector<u16> comp_map((ped_idx + 1) * stride, 0xffffu);
  comp_map[ped_idx * stride + PED_COMP_WEAPON] = 0;

  constexpr usize elem_size = 0x1930;
  std::vector<u8> comp_pool(elem_size, 0);
  write_u32(comp_pool, static_cast<usize>(PED_WEAPON_HASH_OFF), WEAPON_UNARMED_HASH);

  std::vector<u64> pools(stride * 2, 0);
  pools[PED_COMP_WEAPON * 2] = reinterpret_cast<u64>(comp_pool.data());
  pools[PED_COMP_WEAPON * 2 + 1] = elem_size;

  write_u64(arena, LOCAL_PLAYER, reinterpret_cast<u64>(player.data()));
  write_u32(arena, PED_COMP_STRIDE, static_cast<u32>(stride));
  write_u64(arena, PED_COMP_MAP, reinterpret_cast<u64>(comp_map.data()));
  write_u64(arena, PED_COMP_POOLS, reinterpret_cast<u64>(pools.data()));

  const uptr base = reinterpret_cast<uptr>(arena.data());
  CHECK(equipped_weapon_hash_in(base) == std::optional<u32>{WEAPON_UNARMED_HASH});
  write_u32(comp_pool, static_cast<usize>(PED_WEAPON_HASH_OFF), 0xd5dc'4865u);
  CHECK(equipped_weapon_hash_in(base) == std::optional<u32>{0xd5dc'4865u});
}

#endif
