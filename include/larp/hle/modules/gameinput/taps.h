// Keeps every sampled digital keyboard or mouse press for the title,
// however its reads fall (port of larp-hle modules/gameinput/taps.rs at
// upstream 7b047157, a5be5808 and 34a14b85). The poll
// samples every 8 ms, the title reads a pad's current reading once a frame,
// and a busy scene stalls it for hundreds of ms. A press and release between
// two reads still reaches one read with the button down; two presses reach
// three reads as down, up, down. A press waits kKeep for a read. Taps are
// never replayed on a later device, after a long stall, or when another
// device's hold of the button ends; analog stick motion follows its own rules.
#pragma once

#include <algorithm>
#include <array>
#include <bit>

#include "larp/core/base.h"
#include "larp/hle/modules/gameinput.h"

namespace larp::hle::gameinput::taps {

/// The pad's buttons (14 bits) and the two triggers past half way.
[[nodiscard]] constexpr u16 bits(const PadState& p) noexcept {
  return static_cast<u16>((p.buttons & 0x3fff) | (p.left_trigger > 0.5f ? 1u << 14 : 0u) |
                          (p.right_trigger > 0.5f ? 1u << 15 : 0u));
}

/// How long an unread press waits for the title: longer than the hitches of
/// a busy scene (a frame of 150-800 ms), not a load's.
inline constexpr u64 kKeep = 1'000'000;
/// The most unread presses kept per button (a quick wheel spin, mashing).
inline constexpr u8 kMost = 8;

struct Taps {
  /// Held at the last poll.
  u16 previous = 0;
  /// Down in the reading the title read last.
  u16 shown = 0;
  /// Lifted at the last poll, for an unread press.
  u16 lifted = 0;
  /// Presses per button the title has not read yet.
  std::array<u8, 16> unread{};
  /// When they go stale: kKeep after the newest.
  std::array<u64, 16> expires{};

  /// A poll's `keys` with the presses the title has not read yet: one shown
  /// down, or up first where the title last saw the button down. `active`:
  /// the mouse is captured on a pad that is there, else nothing is kept.
  constexpr PadState poll(PadState keys, bool active, u64 now) noexcept {
    if (!active) {
      *this = Taps{};
      return keys;
    }
    const u16 down = bits(keys);
    const u16 rising = static_cast<u16>(down & ~previous);
    previous = down;
    u16 press = 0;
    u16 lift = 0;
    for (usize i = 0; i < 16; ++i) {
      const u16 bit = static_cast<u16>(1u << i);
      if ((rising & bit) != 0) {
        unread[i] = static_cast<u8>(std::min<u32>(unread[i] + 1u, kMost));
        expires[i] = now > ~u64{0} - kKeep ? ~u64{0} : now + kKeep;
      } else if (unread[i] != 0 && now >= expires[i]) {
        unread[i] = 0;
      }
      if (unread[i] != 0) {
        // The title last saw it down: the next press needs an up first.
        if ((shown & bit) != 0) {
          lift = static_cast<u16>(lift | bit);
        } else {
          press = static_cast<u16>(press | bit);
        }
      }
    }
    lifted = lift;
    keys.buttons = (keys.buttons | static_cast<u32>(press & 0x3fff)) & ~static_cast<u32>(lift & 0x3fff);
    if ((press & (1u << 14)) != 0) keys.left_trigger = 1.0f;
    if ((press & (1u << 15)) != 0) keys.right_trigger = 1.0f;
    if ((lift & (1u << 14)) != 0) keys.left_trigger = 0.0f;
    if ((lift & (1u << 15)) != 0) keys.right_trigger = 0.0f;
    return keys;
  }

  /// The title read `pad`: a button it now sees down, and did not before,
  /// was a press read. One seen down while the keys lifted it for a press is
  /// held by another device (a physical pad): the press went into that hold,
  /// and kept it would come after the hold ends, as a press of its own.
  constexpr void read(const PadState& pad) noexcept {
    const u16 seen = bits(pad);
    u16 held = static_cast<u16>(seen & lifted);
    while (held != 0) {
      unread[static_cast<usize>(std::countr_zero(held))] = 0;
      held = static_cast<u16>(held & (held - 1));
    }
    u16 newly = static_cast<u16>(seen & ~shown);
    while (newly != 0) {
      const usize i = static_cast<usize>(std::countr_zero(newly));
      newly = static_cast<u16>(newly & (newly - 1));
      if (unread[i] != 0) --unread[i];
    }
    shown = seen;
  }
};

}  // namespace larp::hle::gameinput::taps
