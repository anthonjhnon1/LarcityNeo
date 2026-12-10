// See larp/hle/modules/net.h.
#include "larp/hle/modules/net.h"

#include <cstring>
#include <format>
#include <mutex>
#include <utility>

#include <windows.h>

#include "larp/core/log.h"
#include "larp/hle/host.h"

namespace larp::hle::net {

namespace {

constexpr i32 kNiNumericHost = 0x02;
constexpr i32 kNiNameReqd = 0x04;
constexpr u32 kSioGetExtensionFunctionPointer = 0xC8000006u;
constexpr u32 kSioGetMultipleExtensionFunctionPointer = 0xC8000024u;
constexpr u32 kWinHttpAccessTypeNoProxy = 1;
constexpr u32 kWinHttpOptionProxy = 38;

struct Guid {
  u32 a;
  u16 b;
  u16 c;
  u8 d[8];

  friend constexpr bool operator==(const Guid&, const Guid&) = default;
};
static_assert(sizeof(Guid) == 16);

constexpr Guid kWsaIdConnectEx{0x25a207b9, 0xddf3, 0x4660, {0x8e, 0xe9, 0x76, 0xe5, 0x8c, 0x74, 0x06, 0x3e}};
constexpr Guid kWsaIdWsaSendMsg{0xa441e712, 0x754f, 0x43ca, {0x84, 0xa7, 0x0d, 0xee, 0x44, 0xcf, 0x60, 0x6d}};

bool ascii_iequals(std::string_view a, std::string_view b) noexcept {
  if (a.size() != b.size()) return false;
  for (usize i = 0; i < a.size(); ++i) {
    char x = a[i];
    char y = b[i];
    if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
    if (x != y) return false;
  }
  return true;
}

// The literal parser, after Rust's core::net::parser: every reader either
// succeeds or leaves the cursor where it was.
struct Cursor {
  std::string_view s;
  usize at = 0;

  bool given(char c) noexcept {
    if (at < s.size() && s[at] == c) {
      ++at;
      return true;
    }
    return false;
  }
};

int digit(char c, u32 radix) noexcept {
  int v = -1;
  if (c >= '0' && c <= '9') {
    v = c - '0';
  } else if (c >= 'a' && c <= 'f') {
    v = c - 'a' + 10;
  } else if (c >= 'A' && c <= 'F') {
    v = c - 'A' + 10;
  }
  return v >= 0 && v < static_cast<int>(radix) ? v : -1;
}

std::optional<u32> read_number(Cursor& p, u32 radix, usize max_digits, bool allow_zero_prefix,
                               u32 max_value) noexcept {
  const usize start = p.at;
  const bool leading_zero = p.at < p.s.size() && p.s[p.at] == '0';
  u32 value = 0;
  usize digits = 0;
  while (p.at < p.s.size()) {
    const int d = digit(p.s[p.at], radix);
    if (d < 0) break;
    value = value * radix + static_cast<u32>(d);
    ++digits;
    ++p.at;
    if (value > max_value || digits > max_digits) {
      p.at = start;
      return std::nullopt;
    }
  }
  if (digits == 0 || (!allow_zero_prefix && leading_zero && digits > 1)) {
    p.at = start;
    return std::nullopt;
  }
  return value;
}

std::optional<std::array<u8, 4>> read_v4(Cursor& p) noexcept {
  const usize start = p.at;
  std::array<u8, 4> octets{};
  for (usize i = 0; i < 4; ++i) {
    if (i > 0 && !p.given('.')) {
      p.at = start;
      return std::nullopt;
    }
    const auto n = read_number(p, 10, 3, false, 255);
    if (!n) {
      p.at = start;
      return std::nullopt;
    }
    octets[i] = static_cast<u8>(*n);
  }
  return octets;
}

struct Groups {
  usize count;
  bool v4;
};

Groups read_groups(Cursor& p, u16* groups, usize limit) noexcept {
  for (usize i = 0; i < limit; ++i) {
    // A trailing embedded IPv4 address needs two groups.
    if (i + 1 < limit) {
      const usize save = p.at;
      if (i == 0 || p.given(':')) {
        if (const auto o = read_v4(p)) {
          groups[i] = static_cast<u16>(((*o)[0] << 8) | (*o)[1]);
          groups[i + 1] = static_cast<u16>(((*o)[2] << 8) | (*o)[3]);
          return {i + 2, true};
        }
      }
      p.at = save;
    }
    const usize save = p.at;
    std::optional<u32> group;
    if (i == 0 || p.given(':')) group = read_number(p, 16, 4, true, 0xFFFF);
    if (!group) {
      p.at = save;
      return {i, false};
    }
    groups[i] = static_cast<u16>(*group);
  }
  return {limit, false};
}

std::optional<std::array<u16, 8>> read_v6(Cursor& p) noexcept {
  const usize start = p.at;
  std::array<u16, 8> head{};
  const Groups h = read_groups(p, head.data(), 8);
  if (h.count == 8) return head;
  // An IPv4 part is not allowed before `::`.
  if (h.v4 || !p.given(':') || !p.given(':')) {
    p.at = start;
    return std::nullopt;
  }
  // The `::` stands for at least one group of zeros.
  std::array<u16, 7> tail{};
  const usize limit = 8 - (h.count + 1);
  const Groups t = read_groups(p, tail.data(), limit);
  for (usize i = 0; i < t.count; ++i) head[8 - t.count + i] = tail[i];
  return head;
}

std::array<u16, 8> segments(const detail::IpAddr& ip) noexcept {
  std::array<u16, 8> out{};
  for (usize i = 0; i < 8; ++i) out[i] = static_cast<u16>((ip.bytes[2 * i] << 8) | ip.bytes[2 * i + 1]);
  return out;
}

std::optional<detail::IpAddr> to_ipv4_mapped(const detail::IpAddr& ip) noexcept {
  if (!ip.v6) return std::nullopt;
  for (usize i = 0; i < 10; ++i) {
    if (ip.bytes[i] != 0) return std::nullopt;
  }
  if (ip.bytes[10] != 0xff || ip.bytes[11] != 0xff) return std::nullopt;
  return detail::ipv4(ip.bytes[12], ip.bytes[13], ip.bytes[14], ip.bytes[15]);
}

// What gets logged, once per destination.
enum class What : u8 {
  ConnectBlocked,
  DatagramBlocked,
  BindNarrowed,
  BindBlocked,
  NameLookupBlocked,
  ReverseLookupBlocked,
  NameSpaceQueryBlocked,
  HttpConnectionBlocked,
  HttpProxyIgnored,
  HttpAutoProxyBlocked,
};

// Deduplicated here, so the site itself is not rate limited.
#define LARP_NET_SAY(text) \
  LARP_LOG_RATE(Debug, 20, 0, "net", "network: " text, ::larp::log_arg("destination", destination))

// Logs `what` for `destination` the first time (no payload, ever).
void once(What what, const std::string& destination) {
  struct Seen {
    std::mutex lock;
    std::vector<std::pair<What, std::string>> list;
  };
  // Never destroyed: title threads may still call in while the process ends.
  static Seen* const seen = new Seen;
  {
    const std::lock_guard guard(seen->lock);
    for (const auto& [w, d] : seen->list) {
      if (w == what && d == destination) return;
    }
    seen->list.emplace_back(what, destination);
  }
  switch (what) {
    case What::ConnectBlocked: LARP_NET_SAY("connect blocked"); break;
    case What::DatagramBlocked: LARP_NET_SAY("datagram blocked"); break;
    case What::BindNarrowed: LARP_NET_SAY("bind narrowed to loopback"); break;
    case What::BindBlocked: LARP_NET_SAY("bind blocked"); break;
    case What::NameLookupBlocked: LARP_NET_SAY("name lookup blocked"); break;
    case What::ReverseLookupBlocked: LARP_NET_SAY("reverse lookup blocked"); break;
    case What::NameSpaceQueryBlocked: LARP_NET_SAY("name-space query blocked"); break;
    case What::HttpConnectionBlocked: LARP_NET_SAY("HTTP connection blocked"); break;
    case What::HttpProxyIgnored: LARP_NET_SAY("HTTP proxy ignored"); break;
    case What::HttpAutoProxyBlocked: LARP_NET_SAY("HTTP proxy auto-detection blocked"); break;
  }
}

#undef LARP_NET_SAY

void wsa_error(i32 code) { LARP_HLE_HOST("ws2_32.dll", "WSASetLastError", void(i32))(code); }

// The title's NUL-terminated string. Bytes that are not UTF-8 are kept as
// they are (the Rust replaces them); only the log's text can differ, since
// no such name is `localhost` or an IP literal.
std::optional<std::string> narrow(const char* text) {
  if (text == nullptr) return std::nullopt;
  return std::string(text);
}

std::optional<std::string> wide(const wchar_t* text) {
  if (text == nullptr) return std::nullopt;
  return detail::utf8_lossy(std::wstring_view(text));
}

template <class T>
std::string shown(const std::optional<T>& addr) {
  return addr ? detail::to_string(*addr) : std::string("not an IP address");
}

// True for a loopback `sockaddr`; otherwise logs it and sets
// `WSAENETUNREACH`. Other address families count as off the machine.
bool reachable(What what, const u8* addr, i32 len) {
  const auto a = detail::socket_addr(addr, len);
  if (a && detail::loopback(a->ip)) return true;
  once(what, shown(a));
  wsa_error(kNetUnreach);
  return false;
}

// Connecting by name: only to loopback.
bool reachable_name(const std::optional<std::string>& name) {
  // No name: the host rejects the call itself.
  if (!name) return true;
  const i32 error = detail::connect_name_error(*name);
  if (error == 0) return true;
  once(What::ConnectBlocked, *name);
  wsa_error(error);
  return false;
}

// Names answered without asking the network (connecting to a literal is
// vetted separately).
bool resolvable(const std::optional<std::string>& name) {
  if (!name || detail::lookup_allowed(*name)) return true;
  once(What::NameLookupBlocked, *name);
  wsa_error(kHostNotFound);
  return false;
}

// A forward lookup the policy blocked: no result, as the host's own lookups
// leave it on failure, for a caller that frees or walks it on any return
// (upstream #5128).
i32 blocked_lookup(void** result) {
  if (result != nullptr) *result = nullptr;
  return kHostNotFound;
}

// Reverse lookups ask DNS unless the address is loopback.
bool reverse_resolvable(const std::optional<detail::IpAddr>& ip) {
  if (ip && detail::loopback(*ip)) return true;
  once(What::ReverseLookupBlocked, shown(ip));
  return false;
}

// `getnameinfo` flags that keep a host name lookup on the machine: the
// numeric form, as without a network, or none if a name is required.
std::optional<i32> name_info_flags(const u8* sa, i32 len, bool host_wanted, i32 flags) {
  if (!host_wanted || (flags & kNiNumericHost) != 0) return flags;
  const auto a = detail::socket_addr(sa, len);
  if (reverse_resolvable(a ? std::optional<detail::IpAddr>(a->ip) : std::nullopt)) return flags;
  if ((flags & kNiNameReqd) != 0) {
    wsa_error(kHostNotFound);
    return std::nullopt;
  }
  return flags | kNiNumericHost;
}

// `SOCKET_ADDRESS`; a `SOCKET_ADDRESS_LIST` is an `i32` count, then these
// (pointer aligned).
struct SocketAddress {
  const u8* addr;
  i32 len;
};
static_assert(sizeof(SocketAddress) == 16);

// The start of a `WSAMSG`: the destination.
struct MessageName {
  const u8* name;
  i32 len;
};

using IoctlFn = i32(Socket, u32, const void*, u32, void*, u32, u32*, void*, const void*);
using ConnectExFn = i32(Socket, const u8*, i32, const void*, u32, u32*, void*);

// `ConnectEx` as `WSAIoctl` hands it out: vetted, then the socket's own.
i32 connect_ex(Socket s, const u8* name, i32 len, const void* send, u32 send_len, u32* sent, void* overlapped) {
  if (!reachable(What::ConnectBlocked, name, len)) return 0;
  uptr real = 0;
  u32 size = 0;
  const auto ioctl = LARP_HLE_HOST("ws2_32.dll", "WSAIoctl", IoctlFn);
  const Guid guid = kWsaIdConnectEx;
  const i32 found = ioctl(s, kSioGetExtensionFunctionPointer, &guid, 16, &real, 8, &size, nullptr, nullptr);
  if (found != 0 || real == 0) return 0;
  // The provider's `ConnectEx` for this socket.
  return reinterpret_cast<ConnectExFn*>(real)(s, name, len, send, send_len, sent, overlapped);
}

// A connection-oriented socket, whose sends go to the peer `connect` vetted.
bool stream(Socket s) {
  constexpr i32 kSolSocket = 0xffff;
  constexpr i32 kSoType = 0x1008;
  constexpr i32 kSockStream = 1;
  i32 kind = 0;
  i32 len = 4;
  const auto getsockopt = LARP_HLE_HOST("ws2_32.dll", "getsockopt", i32(Socket, i32, i32, i32*, i32*));
  return getsockopt(s, kSolSocket, kSoType, &kind, &len) == 0 && kind == kSockStream;
}

// Proxy auto-detection asks the network (DHCP, DNS, a PAC download).
u32 no_auto_proxy() {
  once(What::HttpAutoProxyBlocked, "WPAD/PAC");
  return kWinHttpAutodetectionFailed;
}

constexpr std::string_view kDlls[] = {"ws2_32.dll", "winhttp.dll"};

// Winsock imports by ordinal; the Winsock 1.1 numbers are fixed.
#define LARP_NET_ORDINAL(name, f) (HleExport{name, reinterpret_cast<uptr>(&f)})

}  // namespace

namespace detail {

IpAddr ipv4(u8 a, u8 b, u8 c, u8 d) noexcept {
  IpAddr ip;
  ip.bytes[0] = a;
  ip.bytes[1] = b;
  ip.bytes[2] = c;
  ip.bytes[3] = d;
  return ip;
}

IpAddr ipv6(const std::array<u8, 16>& bytes) noexcept {
  IpAddr ip;
  ip.v6 = true;
  ip.bytes = bytes;
  return ip;
}

std::optional<IpAddr> parse_ip(std::string_view text) noexcept {
  Cursor p{text};
  std::optional<IpAddr> out;
  if (const auto o = read_v4(p)) {
    out = ipv4((*o)[0], (*o)[1], (*o)[2], (*o)[3]);
  } else if (const auto g = read_v6(p)) {
    std::array<u8, 16> bytes{};
    for (usize i = 0; i < 8; ++i) {
      bytes[2 * i] = static_cast<u8>((*g)[i] >> 8);
      bytes[2 * i + 1] = static_cast<u8>((*g)[i] & 0xff);
    }
    out = ipv6(bytes);
  }
  // The whole text must be the address.
  if (p.at != text.size()) return std::nullopt;
  return out;
}

std::string to_string(const IpAddr& ip) {
  if (!ip.v6) {
    return std::format("{}.{}.{}.{}", static_cast<u32>(ip.bytes[0]), static_cast<u32>(ip.bytes[1]),
                       static_cast<u32>(ip.bytes[2]), static_cast<u32>(ip.bytes[3]));
  }
  if (const auto mapped = to_ipv4_mapped(ip)) return "::ffff:" + to_string(*mapped);
  const auto segs = segments(ip);
  // The first longest run of zero groups, if longer than one, is `::`.
  usize best_start = 0;
  usize best_len = 0;
  usize cur_start = 0;
  usize cur_len = 0;
  for (usize i = 0; i < 8; ++i) {
    if (segs[i] == 0) {
      if (cur_len == 0) cur_start = i;
      ++cur_len;
      if (cur_len > best_len) {
        best_len = cur_len;
        best_start = cur_start;
      }
    } else {
      cur_len = 0;
    }
  }
  const auto part = [&segs](usize from, usize to) {
    std::string out;
    for (usize i = from; i < to; ++i) {
      if (i > from) out += ':';
      out += std::format("{:x}", static_cast<u32>(segs[i]));
    }
    return out;
  };
  if (best_len > 1) return part(0, best_start) + "::" + part(best_start + best_len, 8);
  return part(0, 8);
}

std::string to_string(const SocketAddr& addr) {
  if (addr.ip.v6) return std::format("[{}]:{}", to_string(addr.ip), static_cast<u32>(addr.port));
  return std::format("{}:{}", to_string(addr.ip), static_cast<u32>(addr.port));
}

std::optional<SocketAddr> socket_addr(const u8* addr, i32 len) noexcept {
  if (len < 0) return std::nullopt;
  const usize n = static_cast<usize>(len);
  if (addr == nullptr || n < 4) return std::nullopt;
  const u16 family = static_cast<u16>(addr[0] | (addr[1] << 8));
  const u16 port = static_cast<u16>((addr[2] << 8) | addr[3]);
  if (family == kAfInet && n >= 16) return SocketAddr{ipv4(addr[4], addr[5], addr[6], addr[7]), port};
  if (family == kAfInet6 && n >= 28) {
    std::array<u8, 16> bytes{};
    std::memcpy(bytes.data(), addr + 8, 16);
    return SocketAddr{ipv6(bytes), port};
  }
  return std::nullopt;
}

std::optional<IpAddr> raw_ip(const char* addr, i32 len, i32 kind) noexcept {
  if (len < 0 || addr == nullptr) return std::nullopt;
  if (kind < 0 || kind > 0xFFFF) return std::nullopt;
  const usize n = static_cast<usize>(len);
  const u8* b = reinterpret_cast<const u8*>(addr);
  if (kind == kAfInet && n >= 4) return ipv4(b[0], b[1], b[2], b[3]);
  if (kind == kAfInet6 && n >= 16) {
    std::array<u8, 16> bytes{};
    std::memcpy(bytes.data(), b, 16);
    return ipv6(bytes);
  }
  return std::nullopt;
}

bool loopback(const IpAddr& ip) noexcept {
  if (!ip.v6) return ip.bytes[0] == 127;
  if (const auto mapped = to_ipv4_mapped(ip)) return mapped->bytes[0] == 127;
  for (usize i = 0; i < 15; ++i) {
    if (ip.bytes[i] != 0) return false;
  }
  return ip.bytes[15] == 1;
}

bool unspecified(const IpAddr& ip) noexcept {
  const usize n = ip.v6 ? 16 : 4;
  for (usize i = 0; i < n; ++i) {
    if (ip.bytes[i] != 0) return false;
  }
  return true;
}

bool loopback_name(std::string_view name) noexcept {
  while (!name.empty() && name.front() == '[') name.remove_prefix(1);
  while (!name.empty() && name.back() == ']') name.remove_suffix(1);
  if (ascii_iequals(name, "localhost")) return true;
  const auto ip = parse_ip(name);
  return ip && loopback(*ip);
}

bool lookup_allowed(std::string_view name) noexcept {
  return name.empty() || ascii_iequals(name, "localhost") || parse_ip(name).has_value();
}

i32 connect_name_error(std::string_view name) noexcept {
  if (loopback_name(name)) return 0;
  return parse_ip(name).has_value() ? kNetUnreach : kHostNotFound;
}

Bind bind_target(const u8* name, i32 len, std::vector<u8>& local) {
  const auto a = socket_addr(name, len);
  if (a && loopback(a->ip)) return Bind::Pass;
  if (a && unspecified(a->ip)) {
    // `socket_addr` checked `len` readable bytes.
    local.assign(name, name + static_cast<usize>(len));
    if (a->ip.v6) {
      local[23] = 1;
    } else {
      local[4] = 127;
      local[5] = 0;
      local[6] = 0;
      local[7] = 1;
    }
    return Bind::Narrow;
  }
  return Bind::Block;
}

std::string utf8_lossy(std::wstring_view text) {
  std::string out;
  out.reserve(text.size());
  for (usize i = 0; i < text.size(); ++i) {
    u32 c = static_cast<u16>(text[i]);
    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < text.size()) {
      const u32 low = static_cast<u16>(text[i + 1]);
      if (low >= 0xDC00 && low <= 0xDFFF) {
        c = 0x10000 + ((c - 0xD800) << 10) + (low - 0xDC00);
        ++i;
      } else {
        c = 0xFFFD;
      }
    } else if (c >= 0xD800 && c <= 0xDFFF) {
      c = 0xFFFD;
    }
    if (c < 0x80) {
      out += static_cast<char>(c);
    } else if (c < 0x800) {
      out += static_cast<char>(0xC0 | (c >> 6));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else if (c < 0x10000) {
      out += static_cast<char>(0xE0 | (c >> 12));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    } else {
      out += static_cast<char>(0xF0 | (c >> 18));
      out += static_cast<char>(0x80 | ((c >> 12) & 0x3F));
      out += static_cast<char>(0x80 | ((c >> 6) & 0x3F));
      out += static_cast<char>(0x80 | (c & 0x3F));
    }
  }
  return out;
}

}  // namespace detail

// Connects.

i32 connect(Socket s, const u8* name, i32 len) {
  if (!reachable(What::ConnectBlocked, name, len)) return kSocketError;
  return LARP_HLE_HOST("ws2_32.dll", "connect", i32(Socket, const u8*, i32))(s, name, len);
}

i32 WSAConnect(Socket s, const u8* name, i32 len, const void* caller_data, void* callee_data, const void* sqos,
               const void* gqos) {
  if (!reachable(What::ConnectBlocked, name, len)) return kSocketError;
  return LARP_HLE_HOST("ws2_32.dll", "WSAConnect",
                       i32(Socket, const u8*, i32, const void*, void*, const void*, const void*))(
      s, name, len, caller_data, callee_data, sqos, gqos);
}

i32 WSAConnectByNameA(Socket s, const char* node, const char* service, u32* local_len, void* local, u32* remote_len,
                      void* remote, const void* timeout, void* reserved) {
  if (!reachable_name(narrow(node))) return 0;
  return LARP_HLE_HOST("ws2_32.dll", "WSAConnectByNameA",
                       i32(Socket, const char*, const char*, u32*, void*, u32*, void*, const void*, void*))(
      s, node, service, local_len, local, remote_len, remote, timeout, reserved);
}

i32 WSAConnectByNameW(Socket s, const wchar_t* node, const wchar_t* service, u32* local_len, void* local,
                      u32* remote_len, void* remote, const void* timeout, void* reserved) {
  if (!reachable_name(wide(node))) return 0;
  return LARP_HLE_HOST("ws2_32.dll", "WSAConnectByNameW",
                       i32(Socket, const wchar_t*, const wchar_t*, u32*, void*, u32*, void*, const void*, void*))(
      s, node, service, local_len, local, remote_len, remote, timeout, reserved);
}

i32 WSAConnectByList(Socket s, const u8* list, u32* local_len, void* local, u32* remote_len, void* remote,
                     const void* timeout, void* reserved) {
  if (list != nullptr) {
    // The title passes a `SOCKET_ADDRESS_LIST`.
    i32 raw_count = 0;
    std::memcpy(&raw_count, list, sizeof raw_count);
    const usize count = raw_count < 0 ? 0 : static_cast<usize>(raw_count);
    for (usize i = 0; i < count; ++i) {
      SocketAddress entry;
      std::memcpy(&entry, list + 8 + i * sizeof(SocketAddress), sizeof entry);
      if (!reachable(What::ConnectBlocked, entry.addr, entry.len)) return 0;
    }
  }
  return LARP_HLE_HOST("ws2_32.dll", "WSAConnectByList",
                       i32(Socket, const u8*, u32*, void*, u32*, void*, const void*, void*))(
      s, list, local_len, local, remote_len, remote, timeout, reserved);
}

Socket WSAJoinLeaf(Socket s, const u8* name, i32 len, const void* caller_data, void* callee_data, const void* sqos,
                   const void* gqos, u32 flags) {
  if (!reachable(What::ConnectBlocked, name, len)) return kInvalidSocket;
  return LARP_HLE_HOST("ws2_32.dll", "WSAJoinLeaf",
                       Socket(Socket, const u8*, i32, const void*, void*, const void*, const void*, u32))(
      s, name, len, caller_data, callee_data, sqos, gqos, flags);
}

i32 WSAIoctl(Socket s, u32 code, const void* input, u32 input_len, void* output, u32 output_len, u32* returned,
             void* overlapped, const void* completion) {
  if (code == kSioGetMultipleExtensionFunctionPointer) {
    wsa_error(kInval);
    return kSocketError;
  }
  const i32 result = LARP_HLE_HOST("ws2_32.dll", "WSAIoctl", IoctlFn)(s, code, input, input_len, output, output_len,
                                                                     returned, overlapped, completion);
  if (result == 0 && code == kSioGetExtensionFunctionPointer && input_len >= 16) {
    // The host just read a GUID from `input` and wrote a pointer to `output`.
    Guid guid;
    std::memcpy(&guid, input, sizeof guid);
    uptr ours = 0;
    if (guid == kWsaIdConnectEx) {
      ours = reinterpret_cast<uptr>(&connect_ex);
    } else if (guid == kWsaIdWsaSendMsg) {
      ours = reinterpret_cast<uptr>(&WSASendMsg);
    } else {
      return result;
    }
    std::memcpy(output, &ours, sizeof ours);
  }
  return result;
}

// Datagram sends.

i32 sendto(Socket s, const u8* buf, i32 len, i32 flags, const u8* to, i32 to_len) {
  if (to != nullptr && !stream(s) && !reachable(What::DatagramBlocked, to, to_len)) return kSocketError;
  return LARP_HLE_HOST("ws2_32.dll", "sendto", i32(Socket, const u8*, i32, i32, const u8*, i32))(s, buf, len, flags,
                                                                                                 to, to_len);
}

i32 WSASendTo(Socket s, const void* buffers, u32 count, u32* sent, u32 flags, const u8* to, i32 to_len,
              void* overlapped, const void* completion) {
  if (to != nullptr && !stream(s) && !reachable(What::DatagramBlocked, to, to_len)) return kSocketError;
  return LARP_HLE_HOST("ws2_32.dll", "WSASendTo",
                       i32(Socket, const void*, u32, u32*, u32, const u8*, i32, void*, const void*))(
      s, buffers, count, sent, flags, to, to_len, overlapped, completion);
}

i32 WSASendMsg(Socket s, const void* message, u32 flags, u32* sent, void* overlapped, const void* completion) {
  // The title passes a `WSAMSG` or null.
  if (message != nullptr) {
    MessageName m;
    std::memcpy(&m, message, sizeof m);
    if (m.name != nullptr && !reachable(What::DatagramBlocked, m.name, m.len)) return kSocketError;
  }
  return LARP_HLE_HOST("ws2_32.dll", "WSASendMsg", i32(Socket, const void*, u32, u32*, void*, const void*))(
      s, message, flags, sent, overlapped, completion);
}

// shortcut: `[::]` becomes `[::1]`, so a dual-stack listener no longer hears
// 127.0.0.1; bind both families if a title relies on that.
i32 bind(Socket s, const u8* name, i32 len) {
  const auto host_bind = LARP_HLE_HOST("ws2_32.dll", "bind", i32(Socket, const u8*, i32));
  std::vector<u8> local;
  switch (detail::bind_target(name, len, local)) {
    case detail::Bind::Pass:
      return host_bind(s, name, len);
    case detail::Bind::Narrow:
      once(What::BindNarrowed, shown(detail::socket_addr(name, len)));
      return host_bind(s, local.data(), len);
    case detail::Bind::Block:
      break;
  }
  once(What::BindBlocked, shown(detail::socket_addr(name, len)));
  wsa_error(kAddrNotAvail);
  return kSocketError;
}

// Forward lookups.

i32 getaddrinfo(const char* node, const char* service, const void* hints, void** result) {
  if (!resolvable(narrow(node))) return blocked_lookup(result);
  return LARP_HLE_HOST("ws2_32.dll", "getaddrinfo", i32(const char*, const char*, const void*, void**))(
      node, service, hints, result);
}

i32 GetAddrInfoW(const wchar_t* node, const wchar_t* service, const void* hints, void** result) {
  if (!resolvable(wide(node))) return blocked_lookup(result);
  return LARP_HLE_HOST("ws2_32.dll", "GetAddrInfoW", i32(const wchar_t*, const wchar_t*, const void*, void**))(
      node, service, hints, result);
}

i32 GetAddrInfoExA(const char* name, const char* service, u32 name_space, const void* provider, const void* hints,
                   void** result, const void* timeout, void* overlapped, const void* completion, Handle* handle) {
  if (!resolvable(narrow(name))) return blocked_lookup(result);
  return LARP_HLE_HOST("ws2_32.dll", "GetAddrInfoExA",
                       i32(const char*, const char*, u32, const void*, const void*, void**, const void*, void*,
                           const void*, Handle*))(name, service, name_space, provider, hints, result, timeout,
                                                  overlapped, completion, handle);
}

i32 GetAddrInfoExW(const wchar_t* name, const wchar_t* service, u32 name_space, const void* provider,
                   const void* hints, void** result, const void* timeout, void* overlapped, const void* completion,
                   Handle* handle) {
  if (!resolvable(wide(name))) return blocked_lookup(result);
  return LARP_HLE_HOST("ws2_32.dll", "GetAddrInfoExW",
                       i32(const wchar_t*, const wchar_t*, u32, const void*, const void*, void**, const void*, void*,
                           const void*, Handle*))(name, service, name_space, provider, hints, result, timeout,
                                                  overlapped, completion, handle);
}

void* gethostbyname(const char* name) {
  if (!resolvable(narrow(name))) return nullptr;
  return LARP_HLE_HOST("ws2_32.dll", "gethostbyname", void*(const char*))(name);
}

Handle WSAAsyncGetHostByName(Handle window, u32 message, const char* name, char* buf, i32 buf_len) {
  if (!resolvable(narrow(name))) return nullptr;
  return LARP_HLE_HOST("ws2_32.dll", "WSAAsyncGetHostByName", Handle(Handle, u32, const char*, char*, i32))(
      window, message, name, buf, buf_len);
}

// shortcut: local name spaces are refused too; pass those through if a title
// needs one.
i32 WSALookupServiceBeginA(const void* /*restrictions*/, u32 /*flags*/, Handle* lookup) {
  if (lookup != nullptr) *lookup = nullptr;
  once(What::NameSpaceQueryBlocked, "any");
  wsa_error(kServiceNotFound);
  return kSocketError;
}

i32 WSALookupServiceBeginW(const void* restrictions, u32 flags, Handle* lookup) {
  return WSALookupServiceBeginA(restrictions, flags, lookup);
}

// Reverse lookups.

void* gethostbyaddr(const char* addr, i32 len, i32 kind) {
  if (!reverse_resolvable(detail::raw_ip(addr, len, kind))) {
    wsa_error(kHostNotFound);
    return nullptr;
  }
  return LARP_HLE_HOST("ws2_32.dll", "gethostbyaddr", void*(const char*, i32, i32))(addr, len, kind);
}

Handle WSAAsyncGetHostByAddr(Handle window, u32 message, const char* addr, i32 len, i32 kind, char* buf,
                             i32 buf_len) {
  if (!reverse_resolvable(detail::raw_ip(addr, len, kind))) {
    wsa_error(kHostNotFound);
    return nullptr;
  }
  return LARP_HLE_HOST("ws2_32.dll", "WSAAsyncGetHostByAddr",
                       Handle(Handle, u32, const char*, i32, i32, char*, i32))(window, message, addr, len, kind, buf,
                                                                              buf_len);
}

i32 getnameinfo(const u8* sa, i32 sa_len, char* host_out, u32 host_len, char* serv, u32 serv_len, i32 flags) {
  const auto vetted = name_info_flags(sa, sa_len, host_out != nullptr, flags);
  if (!vetted) return kHostNotFound;
  return LARP_HLE_HOST("ws2_32.dll", "getnameinfo", i32(const u8*, i32, char*, u32, char*, u32, i32))(
      sa, sa_len, host_out, host_len, serv, serv_len, *vetted);
}

i32 GetNameInfoW(const u8* sa, i32 sa_len, wchar_t* host_out, u32 host_len, wchar_t* serv, u32 serv_len, i32 flags) {
  const auto vetted = name_info_flags(sa, sa_len, host_out != nullptr, flags);
  if (!vetted) return kHostNotFound;
  return LARP_HLE_HOST("ws2_32.dll", "GetNameInfoW", i32(const u8*, i32, wchar_t*, u32, wchar_t*, u32, i32))(
      sa, sa_len, host_out, host_len, serv, serv_len, *vetted);
}

// WinHTTP.

Handle WinHttpConnect(Handle session, const wchar_t* server, u16 port, u32 reserved) {
  if (const auto name = wide(server); name && !detail::loopback_name(*name)) {
    once(What::HttpConnectionBlocked, std::format("{}:{}", *name, static_cast<u32>(port)));
    ::SetLastError(kWinHttpCannotConnect);
    return nullptr;
  }
  return LARP_HLE_HOST("winhttp.dll", "WinHttpConnect", Handle(Handle, const wchar_t*, u16, u32))(session, server,
                                                                                                port, reserved);
}

Handle WinHttpOpen(const wchar_t* agent, u32 access, const wchar_t* /*proxy*/, const wchar_t* /*bypass*/, u32 flags) {
  if (access != kWinHttpAccessTypeNoProxy) once(What::HttpProxyIgnored, std::format("access type {}", access));
  return LARP_HLE_HOST("winhttp.dll", "WinHttpOpen",
                       Handle(const wchar_t*, u32, const wchar_t*, const wchar_t*, u32))(
      agent, kWinHttpAccessTypeNoProxy, nullptr, nullptr, flags);
}

i32 WinHttpSetOption(Handle handle, u32 option, const void* buffer, u32 len) {
  if (option == kWinHttpOptionProxy) {
    once(What::HttpProxyIgnored, "WINHTTP_OPTION_PROXY");
    return 1;
  }
  return LARP_HLE_HOST("winhttp.dll", "WinHttpSetOption", i32(Handle, u32, const void*, u32))(handle, option, buffer,
                                                                                           len);
}

i32 WinHttpDetectAutoProxyConfigUrl(u32 /*flags*/, wchar_t** /*url*/) {
  ::SetLastError(no_auto_proxy());
  return 0;
}

i32 WinHttpGetProxyForUrl(Handle /*session*/, const wchar_t* /*url*/, const void* /*options*/, void* /*info*/) {
  ::SetLastError(no_auto_proxy());
  return 0;
}

u32 WinHttpGetProxyForUrlEx(Handle /*resolver*/, const wchar_t* /*url*/, const void* /*options*/, usize /*context*/) {
  return no_auto_proxy();
}

u32 WinHttpGetProxyForUrlEx2(Handle /*resolver*/, const wchar_t* /*url*/, const void* /*options*/,
                             u32 /*selection_len*/, const u8* /*selection*/, usize /*context*/) {
  return no_auto_proxy();
}

u32 WinHttpGetProxySettingsEx(Handle /*resolver*/, i32 /*kind*/, const void* /*params*/, usize /*context*/) {
  return no_auto_proxy();
}

HleModule module() {
  HleModule m;
  m.name = "net";
  m.dlls = kDlls;
  m.exports = {
      LARP_HLE_EXPORT(connect),
      LARP_HLE_EXPORT(WSAConnect),
      LARP_HLE_EXPORT(WSAConnectByNameA),
      LARP_HLE_EXPORT(WSAConnectByNameW),
      LARP_HLE_EXPORT(WSAConnectByList),
      LARP_HLE_EXPORT(WSAJoinLeaf),
      LARP_HLE_EXPORT(WSAIoctl),
      LARP_HLE_EXPORT(sendto),
      LARP_HLE_EXPORT(WSASendTo),
      LARP_HLE_EXPORT(WSASendMsg),
      LARP_HLE_EXPORT(bind),
      LARP_HLE_EXPORT(getaddrinfo),
      LARP_HLE_EXPORT(GetAddrInfoW),
      LARP_HLE_EXPORT(GetAddrInfoExA),
      LARP_HLE_EXPORT(GetAddrInfoExW),
      LARP_HLE_EXPORT(gethostbyname),
      LARP_HLE_EXPORT(WSAAsyncGetHostByName),
      LARP_HLE_EXPORT(WSALookupServiceBeginA),
      LARP_HLE_EXPORT(WSALookupServiceBeginW),
      LARP_HLE_EXPORT(gethostbyaddr),
      LARP_HLE_EXPORT(WSAAsyncGetHostByAddr),
      LARP_HLE_EXPORT(getnameinfo),
      LARP_HLE_EXPORT(GetNameInfoW),
      LARP_HLE_EXPORT(WinHttpConnect),
      LARP_HLE_EXPORT(WinHttpOpen),
      LARP_HLE_EXPORT(WinHttpSetOption),
      LARP_HLE_EXPORT(WinHttpDetectAutoProxyConfigUrl),
      LARP_HLE_EXPORT(WinHttpGetProxyForUrl),
      LARP_HLE_EXPORT(WinHttpGetProxyForUrlEx),
      LARP_HLE_EXPORT(WinHttpGetProxyForUrlEx2),
      LARP_HLE_EXPORT(WinHttpGetProxySettingsEx),
      LARP_NET_ORDINAL("#2", bind),
      LARP_NET_ORDINAL("#4", connect),
      LARP_NET_ORDINAL("#20", sendto),
      LARP_NET_ORDINAL("#51", gethostbyaddr),
      LARP_NET_ORDINAL("#52", gethostbyname),
      LARP_NET_ORDINAL("#102", WSAAsyncGetHostByAddr),
      LARP_NET_ORDINAL("#103", WSAAsyncGetHostByName),
  };
  return m;
}

}  // namespace larp::hle::net
