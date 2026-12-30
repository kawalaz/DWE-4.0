#pragma once
#include "dwe/world/RegionHandoffJournal.h"
#include <cstdint>
#include <optional>
#include <span>
#include <vector>
namespace dwe::world {
// Selects one checkpoint base and the log suffix that begins immediately after it.
// Digests use the journal's FNV-1a checksum; they detect accidental corruption,
// not malicious modification or authenticity.
struct RegionHandoffJournalManifest {
 std::uint64_t generation{0};
 std::uint64_t checkpoint_generation{0};
 std::uint64_t log_generation{0};
 std::uint64_t base_sequence{0};
 std::uint64_t checkpoint_digest{0};
 std::uint64_t log_segment_digest{0};
};
class RegionHandoffJournalManifestCodec final {
 static constexpr std::uint32_t magic=0x4457484D; // DWHM
 static constexpr std::uint32_t version=1;
 static constexpr std::size_t encoded_size=64;
public:
 static bool validate(const RegionHandoffJournalManifest& manifest) noexcept {
  return manifest.generation!=0&&manifest.checkpoint_generation!=0&&manifest.log_generation!=0;
 }
 static std::optional<std::vector<std::uint8_t>> encode(
     const RegionHandoffJournalManifest& manifest) {
  if(!validate(manifest)) return std::nullopt;
  std::vector<std::uint8_t> bytes;
  bytes.reserve(encoded_size);
  region_handoff_journal_detail::put32(bytes,magic);
  region_handoff_journal_detail::put32(bytes,version);
  region_handoff_journal_detail::put64(bytes,manifest.generation);
  region_handoff_journal_detail::put64(bytes,manifest.checkpoint_generation);
  region_handoff_journal_detail::put64(bytes,manifest.log_generation);
  region_handoff_journal_detail::put64(bytes,manifest.base_sequence);
  region_handoff_journal_detail::put64(bytes,manifest.checkpoint_digest);
  region_handoff_journal_detail::put64(bytes,manifest.log_segment_digest);
  region_handoff_journal_detail::put64(bytes,region_handoff_journal_detail::checksum(bytes));
  return bytes;
 }
 static bool decode(std::span<const std::uint8_t> bytes,
                    RegionHandoffJournalManifest& out) {
  if(bytes.size()!=encoded_size) return false;
  std::size_t checksum_position=bytes.size()-8, cursor=checksum_position;
  std::uint64_t stored{};
  if(!region_handoff_journal_detail::get64(bytes,cursor,stored)||
     stored!=region_handoff_journal_detail::checksum(bytes.first(checksum_position))) return false;
  std::size_t position=0;
  std::uint32_t found_magic{},found_version{};
  RegionHandoffJournalManifest decoded;
  if(!region_handoff_journal_detail::get32(bytes,position,found_magic)||found_magic!=magic||
     !region_handoff_journal_detail::get32(bytes,position,found_version)||found_version!=version||
     !region_handoff_journal_detail::get64(bytes,position,decoded.generation)||
     !region_handoff_journal_detail::get64(bytes,position,decoded.checkpoint_generation)||
     !region_handoff_journal_detail::get64(bytes,position,decoded.log_generation)||
     !region_handoff_journal_detail::get64(bytes,position,decoded.base_sequence)||
     !region_handoff_journal_detail::get64(bytes,position,decoded.checkpoint_digest)||
     !region_handoff_journal_detail::get64(bytes,position,decoded.log_segment_digest)||
     position!=checksum_position||!validate(decoded)) return false;
  out=decoded;
  return true;
 }
};
} // namespace dwe::world
