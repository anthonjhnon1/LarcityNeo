#include "larp/gpu/titleviews.h"

#include <map>
#include <mutex>
#include <set>
#include <tuple>
#include <utility>


namespace larp::gpu::titleviews {

namespace {

// A view: bytes, the section's handle, the offset in it.
struct View {
  usize len = 0;
  usize section = 0;
  u64 offset = 0;
};

struct Views {
  // By address.
  std::map<usize, View> views;
  // By section bytes, one 64 KiB block at a time (section, offset): the
  // addresses of the views' blocks that show them. The title maps the same
  // physical pages at more than one address (Bink's video planes: once for
  // the GPU, once 0x600000000 lower for its decoder), and the write guards
  // must guard every address a block shows at (aliases_of_block).
  std::map<std::pair<usize, u64>, std::set<usize>> by_bytes;

  // Adds (or, with `add` false, removes) the blocks of the view at `at` to
  // by_bytes. Views not aligned to blocks are left out.
  void index(usize at, const View& view, bool add) {
    if (at % kAliasBlock != 0 || view.offset % kAliasBlock != 0) return;
    for (usize i = 0; i < view.len / kAliasBlock; ++i) {
      const std::pair<usize, u64> key{view.section, view.offset + i * kAliasBlock};
      const usize address = at + i * kAliasBlock;
      if (add) {
        by_bytes[key].insert(address);
      } else if (const auto it = by_bytes.find(key); it != by_bytes.end()) {
        it->second.erase(address);
        if (it->second.empty()) by_bytes.erase(it);
      }
    }
  }

  // The view `block` lies in: its base and the view.
  [[nodiscard]] const std::pair<const usize, View>* holding(usize at) const {
    auto it = views.upper_bound(at);
    if (it == views.begin()) return nullptr;
    --it;
    return it->first + it->second.len > at ? &*it : nullptr;
  }
};

std::mutex g_mu;
Views g_views;
std::mutex g_hooks_mu;
TitleviewsHooks g_hooks;

void insert(Views& v, usize at, usize len, usize section, u64 offset) {
  const View view{len, section, offset};
  if (const auto it = v.views.find(at); it != v.views.end()) {
    const View old = it->second;
    it->second = view;
    v.index(at, old, false);
  } else {
    v.views.emplace(at, view);
  }
  v.index(at, view, true);
}

}  // namespace

void set_titleviews_hooks(const TitleviewsHooks& hooks) noexcept {
  const std::lock_guard lock(g_hooks_mu);
  g_hooks = hooks;
}

std::vector<usize> aliases_of_block(usize block) {
  const std::lock_guard lock(g_mu);
  const auto* const held = g_views.holding(block);
  if (held == nullptr) return {};
  const auto it = g_views.by_bytes.find({held->second.section, held->second.offset + (block - held->first)});
  std::vector<usize> out;
  if (it == g_views.by_bytes.end()) return out;
  for (const usize a : it->second)
    if (a != block) out.push_back(a);
  return out;
}

void aliases_of_range(usize at, usize len, usize fewer_than, const std::function<void(usize)>& each) {
  {
    // `each` is called under the lock, as the Rust's is.
    const std::lock_guard lock(g_mu);
    const usize first = at / kAliasBlock;
    const usize sum = at + len < at ? ~usize{0} : at + len;
    const usize end = sum / kAliasBlock + (sum % kAliasBlock != 0 ? 1 : 0);
    // The view the last block lay in.
    const std::pair<const usize, View>* view = nullptr;
    for (usize b = first; b < end; ++b) {
      const usize block = b * kAliasBlock;
      if (view == nullptr || !(view->first <= block && view->first + view->second.len > block)) {
        view = g_views.holding(block);
      }
      if (view == nullptr) continue;
      const auto it = g_views.by_bytes.find({view->second.section, view->second.offset + (block - view->first)});
      if (it == g_views.by_bytes.end()) continue;
      const usize others = it->second.size() - (it->second.contains(block) ? 1 : 0);
      if (others < fewer_than) {
        for (const usize a : it->second)
          if (a != block) each(a);
      }
    }
  }
}

void title_memory_view(usize at, usize len, usize section, u64 offset) {
  {
    const std::lock_guard lock(g_mu);
    insert(g_views, at, len, section, offset);
  }
  // Writable from now on: guarded blocks at other addresses of these bytes
  // are noted written (watch; not under our lock, which the guards take
  // after their own).
  TitleviewsHooks h;
  {
    const std::lock_guard lock(g_hooks_mu);
    h = g_hooks;
  }
  if (h.watch_views_mapped != nullptr) h.watch_views_mapped(at, len);
}

void views_gone(usize at, usize len) {
  const std::lock_guard lock(g_mu);
  auto& views = g_views.views;
  if (views.empty()) return;
  const usize end = at + len < at ? ~usize{0} : at + len;
  std::vector<usize> gone;
  if (const auto* held = g_views.holding(at)) gone.push_back(held->first);
  if (at != ~usize{0}) {
    for (auto it = views.lower_bound(at + 1); it != views.end() && it->first < end; ++it) gone.push_back(it->first);
  }
  for (const usize base : gone) {
    if (const auto it = views.find(base); it != views.end()) {
      const View view = it->second;
      views.erase(it);
      g_views.index(base, view, false);
    }
  }
}

bool shown(usize at, usize len) {
  const std::lock_guard lock(g_mu);
  const usize end = at + (len > 0 ? len : 1);
  const auto* const held = g_views.holding(at);
  if (held == nullptr) return false;
  usize reached = held->first + held->second.len;
  while (reached < end) {
    const auto it = g_views.views.find(reached);
    if (it == g_views.views.end()) return false;
    reached += it->second.len;
  }
  return true;
}

namespace detail {

void map(usize at, usize len, usize section, u64 offset) {
  const std::lock_guard lock(g_mu);
  insert(g_views, at, len, section, offset);
}

void reset() {
  const std::lock_guard lock(g_mu);
  g_views = Views{};
}

}  // namespace detail

}  // namespace larp::gpu::titleviews
