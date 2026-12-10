// The keys shown on the key caps (port of `bound_keys_of`, larp-hle
// modules/gameinput/mouse.rs, 06c7b857); see bound_keys.h.
#include "larp/hle/modules/gameinput/bound_keys.h"

#include <algorithm>
#include <span>

namespace larp::hle::gameinput::controls {

std::vector<std::pair<pad::PadControl, std::vector<u8>>> bound_keys_of(const Keys& cfg) {
  using C = pad::PadControl;
  // Virtual keys of the mouse buttons, as the prompts' key_label names them.
  constexpr u8 kLButton = 0x01;
  constexpr u8 kRButton = 0x02;
  constexpr u8 kMButton = 0x04;
  constexpr u8 kXButton1 = 0x05;
  constexpr u8 kXButton2 = 0x06;

  const auto has = [](const std::vector<u8>& list, u8 vk) { return std::ranges::find(list, vk) != list.end(); };
  const auto keys = [&](u32 bit) {
    std::vector<u8> found;
    for (const auto& [vk, bound] : cfg.buttons) {
      if (bound == bit && !has(found, vk)) found.push_back(vk);
    }
    return found;
  };
  const auto then = [&](std::vector<u8> first, std::span<const u8> more) {
    for (const u8 vk : more) {
      if (vk != 0 && !has(first, vk)) first.push_back(vk);
    }
    return first;
  };
  const auto mouse_claimed = [&](u8 vk) {
    return std::ranges::any_of(cfg.buttons, [vk](const std::pair<u8, u32>& b) { return b.first == vk; }) ||
           has(cfg.focus, vk) || has(cfg.walk, vk) || has(cfg.left_drag, vk) || has(cfg.right_drag, vk) ||
           cfg.is_move_key(vk);
  };
  const auto then_mouse = [&](std::vector<u8> first, u8 vk) {
    if (mouse_claimed(vk)) return first;
    return then(std::move(first), std::span<const u8>(&vk, 1));
  };
  return {
      {C::Menu, keys(MENU)},
      {C::View, keys(VIEW)},
      {C::A, keys(A)},
      {C::B, keys(B)},
      {C::X, keys(X)},
      {C::Y, keys(Y)},
      {C::Up, keys(UP)},
      {C::Down, keys(DOWN)},
      {C::Left, keys(LEFT)},
      {C::Right, keys(RIGHT)},
      {C::LeftShoulder, then_mouse(keys(LEFT_SHOULDER), kXButton1)},
      {C::RightShoulder, then_mouse(keys(RIGHT_SHOULDER), kXButton2)},
      {C::LeftStick, keys(LEFT_STICK)},
      {C::RightStick, then_mouse(keys(RIGHT_STICK), kMButton)},
      // The mouse buttons are the triggers first: aim and shoot.
      {C::LeftTrigger, then({kRButton}, std::span<const u8>(&cfg.left_trigger, 1))},
      {C::RightTrigger, then({kLButton}, std::span<const u8>(&cfg.right_trigger, 1))},
      {C::LeftStickUp, cfg.move_up},
      {C::LeftStickDown, cfg.move_down},
      {C::LeftStickLeft, cfg.move_left},
      {C::LeftStickRight, cfg.move_right},
  };
}

}  // namespace larp::hle::gameinput::controls
