#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// Replaces ZIP entries without touching the file: the original bytes up to the central directory, then the
// replacements, a rewritten central directory and the original end record. The titles' minizip-style reader
// checks each local header against its central record (method 0 or 8, CRC, sizes).
namespace mua::zip {

inline constexpr uint32_t kLocalHeaderSignature = 0x04034b50;
inline constexpr uint32_t kCentralHeaderSignature = 0x02014b50;
inline constexpr uint32_t kEndOfCentralDirectorySignature = 0x06054b50;
inline constexpr size_t kLocalHeaderSize = 30;
inline constexpr size_t kCentralHeaderSize = 46;
inline constexpr size_t kEndOfCentralDirectorySize = 22;
// The end record sits at most a 64 KiB comment before the end of the file; the games' archives add 4 bytes after it.
inline constexpr size_t kEndSearchSpan = kEndOfCentralDirectorySize + 0xFFFF + 64;

struct CentralEntry {
  std::string name;
  uint16_t flags = 0;
  uint16_t method = 0;
  uint32_t crc = 0;
  uint32_t compressed_size = 0;
  uint32_t size = 0;
  uint32_t local_offset = 0;
  size_t record_offset = 0;
  size_t record_size = 0;
};

struct Directory {
  uint64_t file_size = 0;
  uint32_t central_offset = 0;
  uint32_t central_size = 0;
  uint64_t end_offset = 0;
  std::vector<uint8_t> central;  // the central directory, byte for byte
  std::vector<uint8_t> end;      // the end record and everything after it up to the end of the file
  std::vector<CentralEntry> entries;
};

using ReadAt = std::function<bool(uint64_t offset, std::span<uint8_t> out)>;

std::optional<Directory> ReadDirectory(const ReadAt& read, uint64_t file_size);

// Entry names compare without case and with either slash, as the title's own lookups do.
bool SameName(std::string_view a, std::string_view b);
const CentralEntry* Find(const Directory& directory, std::string_view name);

std::optional<std::vector<uint8_t>> ReadEntry(const ReadAt& read, const CentralEntry& entry);

// An entry's data as it goes into the archive: stored (method 0) or deflated (method 8).
struct PackedData {
  uint16_t method = 0;
  uint32_t crc = 0;
  uint32_t size = 0;
  std::vector<uint8_t> data;
};

// `deflate` compresses quickly and falls back to stored when that isn't smaller.
PackedData Pack(std::vector<uint8_t> data, bool deflate);

// Writes the part of an overlay that follows the original bytes, in order, to `sink`. Every size and offset must stay
// within the format's 32 bits, so Put and Finish fail rather than write an archive that cannot be read.
class OverlayWriter {
 public:
  using Sink = std::function<bool(std::span<const uint8_t>)>;

  OverlayWriter(const Directory& directory, Sink sink);

  // Replaces the entry with this name, or adds one when the archive has none. Each name once.
  bool Put(std::string_view name, const PackedData& packed);
  bool Finish();

  uint64_t tail_size() const { return tail_size_; }

 private:
  bool Write(std::span<const uint8_t> bytes);

  const Directory& directory_;
  Sink sink_;
  std::vector<uint8_t> central_;
  std::unordered_map<std::string, const CentralEntry*> entries_;  // by folded name
  std::unordered_set<std::string> placed_;
  size_t added_ = 0;
  uint64_t tail_size_ = 0;
};

// The form names compare in: lower case with forward slashes.
std::string FoldedName(std::string_view name);

struct Replacement {
  std::string name;
  std::vector<uint8_t> data;
};

struct Overlay {
  // Bytes [0, prefix_size) are the original file's; the tail follows them.
  uint64_t prefix_size = 0;
  std::vector<uint8_t> tail;
  size_t replaced = 0;

  uint64_t size() const { return prefix_size + tail.size(); }
};

std::optional<Overlay> BuildOverlay(const Directory& directory, const std::vector<Replacement>& replacements);

bool ReadOverlay(const Overlay& overlay, const ReadAt& original, uint64_t offset, std::span<uint8_t> out);

}  // namespace mua::zip
