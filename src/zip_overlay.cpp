#include "zip_overlay.h"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

#include "updater/third_party/miniz/miniz.h"

namespace mua::zip {
namespace {

constexpr uint64_t kMaxArchiveSize = std::numeric_limits<uint32_t>::max();

uint16_t Get16(const uint8_t* p) {
  return uint16_t(p[0] | (p[1] << 8));
}

uint32_t Get32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

void Put16(uint8_t* p, uint16_t v) {
  p[0] = uint8_t(v);
  p[1] = uint8_t(v >> 8);
}

void Put32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v);
  p[1] = uint8_t(v >> 8);
  p[2] = uint8_t(v >> 16);
  p[3] = uint8_t(v >> 24);
}

void Append16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(uint8_t(v));
  out.push_back(uint8_t(v >> 8));
}

void Append32(std::vector<uint8_t>& out, uint32_t v) {
  Append16(out, uint16_t(v));
  Append16(out, uint16_t(v >> 16));
}

char FoldName(char c) {
  if (c == '\\') {
    return '/';
  }
  return (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
}

uint32_t Crc32(std::span<const uint8_t> data) {
  return uint32_t(mz_crc32(MZ_CRC32_INIT, data.data(), data.size()));
}

std::optional<std::vector<CentralEntry>> ParseCentral(const std::vector<uint8_t>& central, uint16_t expected) {
  std::vector<CentralEntry> entries;
  size_t p = 0;
  while (p + kCentralHeaderSize <= central.size()) {
    const uint8_t* r = central.data() + p;
    if (Get32(r) != kCentralHeaderSignature) {
      return std::nullopt;
    }
    const size_t name_size = Get16(r + 28);
    const size_t record_size = kCentralHeaderSize + name_size + Get16(r + 30) + Get16(r + 32);
    if (p + record_size > central.size()) {
      return std::nullopt;
    }
    CentralEntry entry;
    entry.name.assign(reinterpret_cast<const char*>(r + kCentralHeaderSize), name_size);
    entry.flags = Get16(r + 8);
    entry.method = Get16(r + 10);
    entry.crc = Get32(r + 16);
    entry.compressed_size = Get32(r + 20);
    entry.size = Get32(r + 24);
    entry.local_offset = Get32(r + 42);
    entry.record_offset = p;
    entry.record_size = record_size;
    entries.push_back(std::move(entry));
    p += record_size;
  }
  if (p != central.size() || entries.size() != expected) {
    return std::nullopt;
  }
  return entries;
}

}  // namespace

std::optional<Directory> ReadDirectory(const ReadAt& read, uint64_t file_size) {
  if (file_size < kEndOfCentralDirectorySize) {
    return std::nullopt;
  }
  const uint64_t searched = std::min<uint64_t>(file_size, kEndSearchSpan);
  std::vector<uint8_t> back(static_cast<size_t>(searched));
  const uint64_t back_offset = file_size - searched;
  if (!read(back_offset, back)) {
    return std::nullopt;
  }
  // The last signature whose record fits the file and whose central directory ends right at it; a bare signature
  // after the record (the games' archives end with one) fails that test.
  for (size_t i = back.size() - kEndOfCentralDirectorySize + 1; i-- > 0;) {
    const uint8_t* e = back.data() + i;
    if (Get32(e) != kEndOfCentralDirectorySignature) {
      continue;
    }
    const uint64_t end_offset = back_offset + i;
    const uint16_t disk = Get16(e + 4);
    const uint16_t central_disk = Get16(e + 6);
    const uint16_t disk_entries = Get16(e + 8);
    const uint16_t total_entries = Get16(e + 10);
    const uint32_t central_size = Get32(e + 12);
    const uint32_t central_offset = Get32(e + 16);
    const uint16_t comment = Get16(e + 20);
    if (disk != 0 || central_disk != 0 || disk_entries != total_entries ||
        end_offset + kEndOfCentralDirectorySize + comment > file_size ||
        uint64_t(central_offset) + central_size != end_offset) {
      continue;
    }
    Directory directory;
    directory.file_size = file_size;
    directory.central_offset = central_offset;
    directory.central_size = central_size;
    directory.end_offset = end_offset;
    directory.end.assign(back.begin() + i, back.end());
    directory.central.resize(central_size);
    if (!read(central_offset, directory.central)) {
      return std::nullopt;
    }
    auto entries = ParseCentral(directory.central, total_entries);
    if (!entries) {
      return std::nullopt;
    }
    directory.entries = std::move(*entries);
    return directory;
  }
  return std::nullopt;
}

bool SameName(std::string_view a, std::string_view b) {
  return a.size() == b.size() &&
         std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return FoldName(x) == FoldName(y); });
}

const CentralEntry* Find(const Directory& directory, std::string_view name) {
  for (const CentralEntry& entry : directory.entries) {
    if (SameName(entry.name, name)) {
      return &entry;
    }
  }
  return nullptr;
}

std::optional<std::vector<uint8_t>> ReadEntry(const ReadAt& read, const CentralEntry& entry) {
  if ((entry.flags & 1) != 0 || (entry.method != 0 && entry.method != 8)) {
    return std::nullopt;
  }
  uint8_t header[kLocalHeaderSize];
  if (!read(entry.local_offset, header) || Get32(header) != kLocalHeaderSignature) {
    return std::nullopt;
  }
  const uint64_t data_offset = uint64_t(entry.local_offset) + kLocalHeaderSize + Get16(header + 26) + Get16(header + 28);
  std::vector<uint8_t> packed(entry.compressed_size);
  if (!read(data_offset, packed)) {
    return std::nullopt;
  }
  std::vector<uint8_t> data;
  if (entry.method == 0) {
    if (entry.compressed_size != entry.size) {
      return std::nullopt;
    }
    data = std::move(packed);
  } else {
    data.resize(entry.size);
    const size_t written = tinfl_decompress_mem_to_mem(data.data(), data.size(), packed.data(), packed.size(),
                                                       TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    if (written != entry.size) {
      return std::nullopt;
    }
  }
  if (Crc32(data) != entry.crc) {
    return std::nullopt;
  }
  return data;
}

std::string FoldedName(std::string_view name) {
  std::string folded(name);
  std::transform(folded.begin(), folded.end(), folded.begin(), FoldName);
  return folded;
}

PackedData Pack(std::vector<uint8_t> data, bool deflate) {
  PackedData packed;
  packed.crc = Crc32(data);
  packed.size = uint32_t(data.size());
  if (deflate && !data.empty()) {
    // Level 1, raw deflate: this runs while the player waits for the game.
    const int flags = int(tdefl_create_comp_flags_from_zip_params(1, -MZ_DEFAULT_WINDOW_BITS, MZ_DEFAULT_STRATEGY));
    size_t size = 0;
    if (void* compressed = tdefl_compress_mem_to_heap(data.data(), data.size(), &size, flags)) {
      if (size < data.size()) {
        const auto* bytes = static_cast<const uint8_t*>(compressed);
        packed.method = 8;
        packed.data.assign(bytes, bytes + size);
      }
      mz_free(compressed);
    }
  }
  if (packed.method == 0) {
    packed.data = std::move(data);
  }
  return packed;
}

OverlayWriter::OverlayWriter(const Directory& directory, Sink sink)
    : directory_(directory), sink_(std::move(sink)), central_(directory.central) {
  for (const CentralEntry& entry : directory.entries) {
    entries_.emplace(FoldedName(entry.name), &entry);
  }
}

bool OverlayWriter::Write(std::span<const uint8_t> bytes) {
  if (!sink_(bytes)) {
    return false;
  }
  tail_size_ += bytes.size();
  return true;
}

bool OverlayWriter::Put(std::string_view name, const PackedData& packed) {
  const uint64_t local_offset = directory_.central_offset + tail_size_;
  if (name.empty() || name.size() > 0xFFFF || local_offset + packed.data.size() > kMaxArchiveSize ||
      !placed_.insert(FoldedName(name)).second) {
    return false;
  }
  const auto found = entries_.find(FoldedName(name));
  size_t record_offset = 0;
  std::string stored_name(name);
  if (found != entries_.end()) {
    record_offset = found->second->record_offset;
    stored_name = found->second->name;
  } else {
    if (directory_.entries.size() + added_ >= 0xFFFF) {
      return false;
    }
    record_offset = central_.size();
    std::vector<uint8_t> record(kCentralHeaderSize);
    Put32(record.data(), kCentralHeaderSignature);
    Put16(record.data() + 4, 20);
    Put16(record.data() + 6, 20);
    Put16(record.data() + 14, 0x21);  // 1 January 1980, the format's first day
    Put16(record.data() + 28, uint16_t(stored_name.size()));
    central_.insert(central_.end(), record.begin(), record.end());
    central_.insert(central_.end(), stored_name.begin(), stored_name.end());
    ++added_;
  }
  uint8_t* record = central_.data() + record_offset;
  Put16(record + 8, 0);
  Put16(record + 10, packed.method);
  Put32(record + 16, packed.crc);
  Put32(record + 20, uint32_t(packed.data.size()));
  Put32(record + 24, packed.size);
  Put32(record + 42, uint32_t(local_offset));

  // Local header: the central record's version and timestamps, no data descriptor and no extra field.
  std::vector<uint8_t> header;
  Append32(header, kLocalHeaderSignature);
  Append16(header, Get16(record + 6));
  Append16(header, 0);
  Append16(header, packed.method);
  Append16(header, Get16(record + 12));
  Append16(header, Get16(record + 14));
  Append32(header, packed.crc);
  Append32(header, uint32_t(packed.data.size()));
  Append32(header, packed.size);
  Append16(header, uint16_t(stored_name.size()));
  Append16(header, 0);
  header.insert(header.end(), stored_name.begin(), stored_name.end());
  return Write(header) && Write(packed.data);
}

bool OverlayWriter::Finish() {
  const uint64_t central_offset = directory_.central_offset + tail_size_;
  if (directory_.end.size() < kEndOfCentralDirectorySize ||
      central_offset + central_.size() + directory_.end.size() > kMaxArchiveSize) {
    return false;
  }
  std::vector<uint8_t> end = directory_.end;
  const uint16_t count = uint16_t(directory_.entries.size() + added_);
  Put16(end.data() + 8, count);
  Put16(end.data() + 10, count);
  Put32(end.data() + 12, uint32_t(central_.size()));
  Put32(end.data() + 16, uint32_t(central_offset));
  return Write(central_) && Write(end);
}

std::optional<Overlay> BuildOverlay(const Directory& directory, const std::vector<Replacement>& replacements) {
  Overlay overlay;
  overlay.prefix_size = directory.central_offset;
  OverlayWriter writer(directory, [&](std::span<const uint8_t> bytes) {
    overlay.tail.insert(overlay.tail.end(), bytes.begin(), bytes.end());
    return true;
  });
  for (const Replacement& replacement : replacements) {
    if (replacement.data.size() > kMaxArchiveSize || !Find(directory, replacement.name) ||
        !writer.Put(replacement.name, Pack(replacement.data, false))) {
      return std::nullopt;
    }
  }
  if (!writer.Finish()) {
    return std::nullopt;
  }
  overlay.replaced = replacements.size();
  return overlay;
}

bool ReadOverlay(const Overlay& overlay, const ReadAt& original, uint64_t offset, std::span<uint8_t> out) {
  if (offset > overlay.size() || out.size() > overlay.size() - offset) {
    return false;
  }
  if (offset < overlay.prefix_size) {
    const size_t head = size_t(std::min<uint64_t>(out.size(), overlay.prefix_size - offset));
    if (!original(offset, out.first(head))) {
      return false;
    }
    out = out.subspan(head);
    offset += head;
  }
  if (!out.empty()) {
    std::memcpy(out.data(), overlay.tail.data() + (offset - overlay.prefix_size), out.size());
  }
  return true;
}

}  // namespace mua::zip
