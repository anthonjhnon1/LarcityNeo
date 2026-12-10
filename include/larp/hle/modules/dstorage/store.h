// The decoded-result store (port of larp-hle modules/dstorage/store.rs): the
// bytes a BCPack request with a file source decoded to, kept across runs so
// that the same request again is a read of the store and a copy, with no
// inflate and no BCPack decode. With LARP_DSTORAGE_STORE_ZLIB=1 (off by
// default, larp/hle/perf_switch.h; after larp #3629) a request that only
// inflates is kept the same way.
//
// An entry is keyed by what decides its bytes: the file as the title opened
// it (path, size, modification time), the source offset and size, the size
// between the zlib and BCPack stages (with zlib), the options' decoding bits
// and the destination size. A memory-source request is never served, and a
// failed decode is never stored.
//
// Two files in the given folder: `data-cpp.bin` (records appended: magic,
// path length, key, path, decoded bytes) and `index-cpp.bin` (one fixed
// record per entry: key, data offset, lengths, the decoded bytes' CRC-32, the
// record's own CRC-32), written after the data record. Both start with the
// store's identity: a magic and the BLAKE3 of the store's format, the C++
// BCPack decoder's version and its tables; another identity empties both.
// (The Rust build's identity hashes its own decoder's sources, which this
// build cannot reproduce, so the C++ build keeps its own files: with the
// Rust's names the two builds would empty each other's store in turn.)
// At the start the index is read whole: a record whose CRC fails or that
// points past the data is ignored, a torn record at the end and data no
// record names are cut off. A hit checks magic, key, path and CRC before it
// is served; one that fails is dropped from the index and decoded again.
//
// One writer thread takes entries from a queue of at most 256 MiB of decoded
// bytes; a result that does not fit is not stored (counted). The store stops
// taking entries at `LARP_DSTORAGE_CACHE_GB` of data (256 by default), or at
// detail::kMaxEntries entries, whichever comes first: the data cap does not
// bound the index, which is in memory, and zlib-only results are many and
// small.
//
// zlib-only results and the store's identity: the key already holds the
// decoding bits, so a zlib-only entry has a key of its own and is never
// served to a BCPack request of the same place. Nothing an existing key means
// changes, so the format number and the identity stay: turning the switch on
// or off empties no store. With it off, zlib-only entries a run with it on
// left are simply never asked for.
#pragma once

#include <array>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "larp/core/base.h"
#include "larp/core/platform.h"

namespace larp::hle::dstorage {

struct Request;

namespace store {

inline constexpr usize kKey = 48;

// `LARP_DSTORAGE_CACHE_CHECK=1` in diagnostics builds: a hit is decoded as
// well and the two compared. Always false otherwise.
[[nodiscard]] bool check() noexcept;

// Keeps decoded results in `dir` across runs; read on a thread of its own,
// and until it is, nothing is served.
void open(const Path& dir);

// A file the title opened, as the store tells it apart: its path as the
// title gave it (lower case), size and modification time.
struct FileId {
  std::string path;
  u64 path_hash = 0;
  u64 size = 0;
  u64 time = 0;
  // From the title's path and the open handle; nullopt if its size and time
  // cannot be read (then nothing of it is stored).
  [[nodiscard]] static std::optional<FileId> of(std::string_view path, void* handle);
};

// Decoded bytes held for the writer; their room in its queue is given back
// when they go.
class Kept {
 public:
  explicit Kept(std::vector<u8> bytes) noexcept : bytes_(std::move(bytes)) {}
  Kept(Kept&& o) noexcept : bytes_(std::move(o.bytes_)) { o.bytes_.clear(); }
  Kept& operator=(Kept&&) = delete;
  Kept(const Kept&) = delete;
  ~Kept();
  [[nodiscard]] std::span<const u8> bytes() const noexcept { return bytes_; }

 private:
  std::vector<u8> bytes_;
};

// A stored result read back: the reading thread's scratch buffer (given back
// when this goes, unless it is larger than 8 MiB) and the decoded bytes in it.
struct Stored {
  std::vector<u8> record;
  usize start = 0;
  usize end = 0;
  Stored() = default;
  Stored(Stored&&) noexcept = default;
  Stored& operator=(Stored&&) noexcept = default;
  ~Stored();
  [[nodiscard]] std::span<const u8> bytes() const noexcept {
    return std::span<const u8>(record).subspan(start, end - start);
  }
};

// A request the store could serve or keep.
class Wanted {
 public:
  // The store's interest in a request: BCPack (with or without zlib) from a
  // file the store can tell apart, while the store is open. zlib alone is
  // not stored by default: a hit reads more bytes than the source it saves
  // (upstream, one route on a 16-core PC: the store 22 GB against 0.9 GB, the
  // process's reads 2.2 times the bytes, no frame-time change). With
  // LARP_DSTORAGE_STORE_ZLIB=1 it is: on a 6-core laptop the title asked for
  // about 74,000 zlib requests a minute, most of them again, and their
  // inflate fell from 76 to 26 ms of worker time a frame at 94-98% hits
  // (larp #3629). detail::wanted_in is the rule.
  [[nodiscard]] static std::optional<Wanted> of(const Request& request, const FileId* file);

  // The stored result, checked, if there is one.
  [[nodiscard]] std::optional<Stored> get() const;
  // A copy of `bytes` for the writer, if its queue has room.
  [[nodiscard]] std::optional<Kept> keep(std::span<const u8> bytes) const;
  // Hands a request's decoded bytes (decode and destination done) to the writer.
  void put(Kept bytes) const;
  // The check's result: stored bytes against a decode of the same request
  // (nullopt: the decode failed). The first mismatches are said.
  void checked(const Request& request, std::span<const u8> stored, std::optional<std::span<const u8>> decoded) const;

  [[nodiscard]] const std::array<u8, kKey>& key() const noexcept { return key_; }

 private:
  Wanted(const std::array<u8, kKey>& key, const FileId* file) : key_(key), file_(file) {}
  std::array<u8, kKey> key_;
  const FileId* file_;
};

// The store's line of the diagnostics report.
void report();

namespace detail {
// The most entries the index holds in memory, whatever the data cap: an
// entry is a 48-byte key and a 24-byte place plus the map's node, so the
// index stays near 100 MiB however small the stored results are (upstream's
// figure for its own map: under 73 MiB; at its measured 72 KiB a result this
// many entries are about 63 GiB of data).
inline constexpr usize kMaxEntries = (usize{1} << 20) / 8 * 7;
// What the store makes of a request: wanted (served and kept), or why not.
enum class Interest : u8 { None, MemorySource, UnknownFile, Wanted };
// The rule of Wanted::of, with the store's state and the switch given: a
// request that decodes (BCPack; zlib alone only with `zlib_too`), while the
// store is `open` (being read or serving), from a file the store can tell
// apart. A plain copy is never wanted.
[[nodiscard]] Interest wanted_in(bool open, u64 options, bool known_file, bool zlib_too) noexcept;
[[nodiscard]] u64 fnv(std::span<const u8> bytes) noexcept;
[[nodiscard]] std::array<u8, kKey> key_of(const FileId& file, const Request& request) noexcept;
[[nodiscard]] std::array<u8, 32> identity() noexcept;
// Waits (tests) until the store has been read and the writer's queue is empty.
bool wait_idle(u32 timeout_ms);
// The store's size limit from `LARP_DSTORAGE_CACHE_GB` (256 without a
// number), in bytes, saturating.
[[nodiscard]] u64 parse_cap_bytes(std::optional<std::string_view> raw) noexcept;

// A store of its own in `dir` (tests): the process's store and its writer
// thread are not involved; entries are appended and read on the caller's thread.
class Private {
 public:
  enum class Outcome : u8 { Stored, Duplicate, OverCap, Oversized, Failed };
  Private(const Path& dir, u64 cap, usize max_entries = kMaxEntries);
  ~Private();
  Private(const Private&) = delete;
  Private& operator=(const Private&) = delete;
  // Opens the two files and reads the index (again: the files are closed first).
  [[nodiscard]] bool load();
  void close_files();
  Outcome append(const FileId& file, const Request& request, std::span<const u8> payload);
  [[nodiscard]] std::optional<Stored> get(const FileId& file, const Request& request);
  // Whether a read finds this thread without a handle on the data file.
  [[nodiscard]] bool no_reader(const FileId& file, const Request& request);
  [[nodiscard]] bool holds(const FileId& file, const Request& request);
  [[nodiscard]] usize entries();
  [[nodiscard]] u64 data_end() const;
  [[nodiscard]] u64 index_end() const;
  bool write_data(u64 at, std::span<const u8> bytes);
  bool write_index(u64 at, std::span<const u8> bytes);
  // Where the entry's decoded bytes start in the data file.
  [[nodiscard]] std::optional<u64> payload_offset(const FileId& file, const Request& request);

 private:
  struct Impl;
  Impl* impl_;
};
// This thread's reader: its handle closed, its scratch buffer dropped, the
// scratch buffer's capacity.
void forget_reader_for_tests();
void drop_reader_scratch_for_tests();
[[nodiscard]] usize reader_scratch_capacity_for_tests();

// What the store leaves free on its drive: the rest of the cache, the logs
// and a page file on the same drive need room too, and a full drive fails
// far from the store (upstream #5223, #5356).
inline constexpr u64 kKeepFree = u64{10} << 30;
// Bytes stored between two looks at the drive's free space.
inline constexpr u64 kLookEvery = u64{256} << 20;
// How far the data may grow and still leave kKeepFree on the drive, as of
// the last look at its free space; looked at again once kLookEvery more is
// stored. A drive whose free space cannot be asked takes nothing more.
struct Room {
  u64 limit = 0;    // where the data may end
  u64 look_at = 0;  // where the data ends when the free space is asked again
  // Whether `len` more bytes after `end` leave the drive kKeepFree, with
  // `free` (none: unknown) asked when it is time to look.
  template <class Free>
  [[nodiscard]] bool allows(u64 end, u64 len, Free&& free) {
    const u64 after = end + len < end ? ~u64{0} : end + len;
    if (after > look_at) {
      const std::optional<u64> now = free();
      const u64 spare = now && *now > kKeepFree ? *now - kKeepFree : 0;
      limit = !now ? end : end + spare < end ? ~u64{0} : end + spare;
      look_at = end + kLookEvery < end ? ~u64{0} : end + kLookEvery;
    }
    return after <= limit;
  }
};
}  // namespace detail

}  // namespace store
}  // namespace larp::hle::dstorage
