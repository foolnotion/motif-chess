#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <system_error>
#include <type_traits>
#include <utility>
#include <vector>

#include "motif/db/position_postings.hpp"

#include <spdlog/spdlog.h>
#include <tl/expected.hpp>

#include "motif/chess/chess.hpp"
#include "motif/db/game_store.hpp"

namespace motif::db
{

namespace
{

constexpr auto magic = std::array<char, 8> {'M', 'O', 'T', 'I', 'F', 'P', 'O', '2'};
constexpr auto format_version = position_postings_format_version;
constexpr auto byte_bits = std::size_t {8};
constexpr auto byte_mask = std::uint64_t {0xff};

// header: magic(8) + version(4) + header_size(4) + indexed_game_count(8) +
// occurrence_count(8) + distinct_hash_count(8) + metadata_offset(8) +
// metadata_count(8) + directory_offset(8) + directory_byte_length(8) +
// sparse_offset(8) + sparse_count(8)
constexpr auto fixed_header_size = std::uint64_t {88};
constexpr auto metadata_record_size = std::uint64_t {10};  // game_id(4) + result(1) + flags(1) + white_elo(2) + black_elo(2)
constexpr auto sparse_record_size = std::uint64_t {22};  // first_hash(8) + block_offset(8) + block_byte_length(4) + entry_count(2)
constexpr auto max_directory_block_entries = std::size_t {256};
constexpr auto directory_block_header_size = std::uint64_t {18};
constexpr auto directory_bitmap_max_size = std::uint64_t {32};
constexpr auto hash_delta_low_bytes = std::size_t {5};
constexpr auto hash_delta_low_bits = std::uint32_t {40};
constexpr auto bitmap_bits_per_byte = std::size_t {8};
constexpr auto directory_entry_max_size = std::uint64_t {60};
constexpr auto max_directory_block_size = directory_block_header_size + (2U * directory_bitmap_max_size)
    + ((max_directory_block_entries - 1U) * hash_delta_low_bytes) + (max_directory_block_entries * directory_entry_max_size);

constexpr auto spill_record_size = std::size_t {14};
constexpr auto spill_read_buffer_size = spill_record_size * std::size_t {4096};
constexpr auto spill_write_buffer_size = spill_record_size * std::size_t {4096};
constexpr auto stream_write_buffer_size = std::size_t {1U << 16U};
constexpr auto hash_delta_40_bit_limit = std::uint64_t {1} << 40U;
constexpr auto hash_delta_48_bit_limit = std::uint64_t {1} << 48U;

auto bitmap_padding_is_zero(std::span<char const> const bitmap, std::size_t const used_bits) -> bool
{
    if (bitmap.empty() || used_bits % bitmap_bits_per_byte == 0U) {
        return true;
    }
    auto const used_in_last = used_bits % bitmap_bits_per_byte;
    auto const padding_mask = static_cast<std::uint8_t>(0xffU << used_in_last);
    return (static_cast<std::uint8_t>(bitmap.back()) & padding_mask) == 0U;
}

// LEB128: 7 payload bits per byte, high bit is the continuation flag. A
// 64-bit value needs at most 10 such bytes (70 bits of capacity); the 10th
// byte's shift lands at bit 63, so only its low payload bit may be set.
constexpr auto uleb128_max_bytes = std::size_t {10};
constexpr auto uleb128_bits_per_byte = std::uint32_t {7};
constexpr auto uleb128_payload_mask = std::uint8_t {0x7f};
constexpr auto uleb128_continuation_bit = std::uint8_t {0x80};
constexpr auto uleb128_value_bit_width = std::uint32_t {64};
constexpr auto uleb128_final_byte_shift = std::uint32_t {63};

constexpr auto result_black_win = std::uint8_t {0};
constexpr auto result_draw_or_other = std::uint8_t {1};
constexpr auto result_white_win = std::uint8_t {2};
constexpr auto metadata_flag_white_elo = std::uint8_t {0x01};
constexpr auto metadata_flag_black_elo = std::uint8_t {0x02};
constexpr auto metadata_flag_mask = std::uint8_t {0x03};

auto result_code(std::string const& value) noexcept -> std::int8_t
{
    if (value == "1-0") {
        return 1;
    }
    if (value == "0-1") {
        return -1;
    }
    return 0;
}

auto encode_result(std::int8_t const result) noexcept -> std::uint8_t
{
    if (result > 0) {
        return result_white_win;
    }
    if (result < 0) {
        return result_black_win;
    }
    return result_draw_or_other;
}

auto decode_result(std::uint8_t const encoded) noexcept -> std::int8_t
{
    if (encoded == result_white_win) {
        return 1;
    }
    if (encoded == result_black_win) {
        return -1;
    }
    return 0;
}

auto checked_add(std::uint64_t const left, std::uint64_t const right, std::uint64_t& result) noexcept -> bool
{
    if (left > std::numeric_limits<std::uint64_t>::max() - right) {
        return false;
    }
    result = left + right;
    return true;
}

auto checked_multiply(std::uint64_t const left, std::uint64_t const right, std::uint64_t& result) noexcept -> bool
{
    if (left != 0U && right > std::numeric_limits<std::uint64_t>::max() / left) {
        return false;
    }
    result = left * right;
    return true;
}

auto representable_stream_offset(std::uint64_t const value) noexcept -> bool
{
    return value <= static_cast<std::uint64_t>(std::numeric_limits<std::streamoff>::max());
}

auto narrow_elo(std::optional<std::int32_t> const& elo) -> result<std::optional<std::int16_t>>
{
    if (!elo) {
        return std::optional<std::int16_t> {};
    }
    if (*elo < std::numeric_limits<std::int16_t>::min() || *elo > std::numeric_limits<std::int16_t>::max()) {
        return tl::unexpected {error_code::io_failure};
    }
    return static_cast<std::int16_t>(*elo);
}

template<typename Integer>
auto write_little_endian(std::ofstream& output, Integer value) -> bool
{
    static_assert(std::is_unsigned_v<Integer>);
    auto raw_value = std::uint64_t {value};
    for (std::size_t index = 0; index < sizeof(Integer); ++index) {
        output.put(static_cast<char>(raw_value & byte_mask));
        raw_value >>= byte_bits;
    }
    return static_cast<bool>(output);
}

template<typename Integer>
auto write_little_endian(std::fstream& output, Integer value) -> bool
{
    static_assert(std::is_unsigned_v<Integer>);
    auto raw_value = std::uint64_t {value};
    for (std::size_t index = 0; index < sizeof(Integer); ++index) {
        output.put(static_cast<char>(raw_value & byte_mask));
        raw_value >>= byte_bits;
    }
    return static_cast<bool>(output);
}

template<typename Integer>
auto read_little_endian(std::ifstream& input, Integer& value) -> bool
{
    static_assert(std::is_unsigned_v<Integer>);
    auto raw_value = std::uint64_t {0};
    for (std::size_t index = 0; index < sizeof(Integer); ++index) {
        auto const byte = input.get();
        if (byte == std::char_traits<char>::eof()) {
            return false;
        }
        raw_value |= static_cast<std::uint64_t>(static_cast<unsigned char>(byte)) << (index * byte_bits);
    }
    value = static_cast<Integer>(raw_value);
    return true;
}

template<typename Integer, std::size_t Size>
void write_little_endian(std::array<char, Size>& output, std::size_t& offset, Integer value)
{
    static_assert(std::is_unsigned_v<Integer>);
    auto raw_value = std::uint64_t {value};
    for (std::size_t index = 0; index < sizeof(Integer); ++index) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index) -- fixed record layouts below always fit their fields.
        output[offset++] = static_cast<char>(raw_value & byte_mask);
        raw_value >>= byte_bits;
    }
}

template<typename Integer>
auto read_little_endian(std::span<char const> const input, std::size_t& offset, Integer& value) -> bool
{
    static_assert(std::is_unsigned_v<Integer>);
    if (offset + sizeof(Integer) > input.size()) {
        return false;
    }
    auto raw_value = std::uint64_t {0};
    for (std::size_t index = 0; index < sizeof(Integer); ++index) {
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index) -- bounds are checked immediately above.
        raw_value |= static_cast<std::uint64_t>(static_cast<unsigned char>(input[offset++])) << (index * byte_bits);
    }
    value = static_cast<Integer>(raw_value);
    return true;
}

// Number of bytes the canonical (minimal) uleb128 encoding of value occupies.
auto uleb128_length(std::uint64_t value) noexcept -> std::size_t
{
    auto length = std::size_t {1};
    value >>= uleb128_bits_per_byte;
    while (value != 0U) {
        ++length;
        value >>= uleb128_bits_per_byte;
    }
    return length;
}

// Rejects truncated input, encodings longer than the 10-byte maximum for a
// 64-bit value, values that overflow 64 bits, and non-canonical (overlong)
// encodings.
auto read_uleb128(std::span<char const> const data, std::size_t& offset, std::uint64_t& value) -> bool
{
    auto const start = offset;
    value = 0U;
    auto shift = 0U;
    for (std::size_t index = 0; index < uleb128_max_bytes; ++index) {
        if (offset >= data.size()) {
            return false;
        }
        auto const byte = static_cast<unsigned char>(data[offset]);
        ++offset;
        auto const payload = static_cast<std::uint64_t>(byte & uleb128_payload_mask);
        if (shift >= uleb128_value_bit_width || (shift == uleb128_final_byte_shift && payload > 1U)) {
            return false;
        }
        value |= payload << shift;
        if ((byte & uleb128_continuation_bit) == 0U) {
            return uleb128_length(value) == offset - start;
        }
        shift += uleb128_bits_per_byte;
    }
    return false;
}

// Buffers fixed-width and uleb128-encoded writes to an ofstream and tracks
// the logical byte offset written so far, so callers never need tellp().
class buffered_file_writer
{
  public:
    explicit buffered_file_writer(std::ofstream& stream) noexcept
        : stream_ {&stream}
    {
    }

    auto put_byte(char const value) -> bool
    {
        if (buffer_size_ == buffer_.size() && !flush()) {
            return false;
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-constant-array-index) -- buffer_size_ is checked against buffer_.size() above.
        buffer_[buffer_size_++] = value;
        ++offset_;
        return true;
    }

    template<typename Integer>
    auto write_fixed(Integer value) -> bool
    {
        static_assert(std::is_unsigned_v<Integer>);
        auto raw_value = std::uint64_t {value};
        for (std::size_t index = 0; index < sizeof(Integer); ++index) {
            if (!put_byte(static_cast<char>(raw_value & byte_mask))) {
                return false;
            }
            raw_value >>= byte_bits;
        }
        return true;
    }

    auto write_uleb128(std::uint64_t value) -> bool
    {
        while (true) {
            auto byte = static_cast<std::uint8_t>(value & uleb128_payload_mask);
            value >>= uleb128_bits_per_byte;
            if (value != 0U) {
                byte |= uleb128_continuation_bit;
            }
            if (!put_byte(static_cast<char>(byte))) {
                return false;
            }
            if (value == 0U) {
                return true;
            }
        }
    }

    auto flush() -> bool
    {
        if (buffer_size_ > 0U) {
            stream_->write(buffer_.data(), static_cast<std::streamsize>(buffer_size_));
            buffer_size_ = 0U;
        }
        return static_cast<bool>(*stream_);
    }

    // Advances the tracked logical offset for bytes written directly to the
    // wrapped stream outside this writer (e.g. a bulk rdbuf() copy). The
    // buffer must be empty (flush() called) before calling this.
    void skip_offset(std::uint64_t const bytes) noexcept { offset_ += bytes; }

    [[nodiscard]] auto offset() const noexcept -> std::uint64_t { return offset_; }

  private:
    std::ofstream* stream_;
    std::array<char, stream_write_buffer_size> buffer_ {};
    std::size_t buffer_size_ {0};
    std::uint64_t offset_ {0};
};

// One decoded compressed-directory-block entry. Reader-transient: never
// retained beyond the query or open() validation that produced it.
struct directory_block_entry
{
    zobrist_hash hash {};
    std::uint64_t posting_offset {};
    std::uint64_t posting_byte_length {};
    std::uint32_t occurrence_count {};
    std::uint32_t distinct_game_count {};
    std::uint16_t min_ply {};
    std::uint16_t max_ply {};
};

// Decodes one complete compressed directory block already read into memory,
// validating internal ordering and bounds. Does not validate cross-block
// invariants (those require the caller's running state).
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- validates each dependent field of one compact binary block in decode order.
auto decode_directory_block(std::span<char const> const bytes) -> result<std::vector<directory_block_entry>>
{
    auto offset = std::size_t {0};
    auto first_hash = std::uint64_t {};
    auto first_posting_offset = std::uint64_t {};
    auto entry_count = std::uint16_t {};
    if (!read_little_endian(bytes, offset, first_hash) || !read_little_endian(bytes, offset, first_posting_offset)
        || !read_little_endian(bytes, offset, entry_count) || entry_count == 0U
        || entry_count > static_cast<std::uint16_t>(max_directory_block_entries))
    {
        return tl::unexpected {error_code::schema_mismatch};
    }
    std::vector<directory_block_entry> entries;
    entries.reserve(entry_count);
    auto const hash_delta_count = static_cast<std::size_t>(entry_count - 1U);
    auto const hash_exception_bitmap_size = (hash_delta_count + bitmap_bits_per_byte - 1U) / bitmap_bits_per_byte;
    auto const occurrence_exception_bitmap_size =
        (static_cast<std::size_t>(entry_count) + bitmap_bits_per_byte - 1U) / bitmap_bits_per_byte;
    if (offset + hash_exception_bitmap_size + occurrence_exception_bitmap_size > bytes.size()) {
        return tl::unexpected {error_code::schema_mismatch};
    }
    auto const hash_exception_bitmap = bytes.subspan(offset, hash_exception_bitmap_size);
    offset += hash_exception_bitmap_size;
    auto const occurrence_exception_bitmap = bytes.subspan(offset, occurrence_exception_bitmap_size);
    offset += occurrence_exception_bitmap_size;
    if (!bitmap_padding_is_zero(hash_exception_bitmap, hash_delta_count)
        || !bitmap_padding_is_zero(occurrence_exception_bitmap, entry_count))
    {
        return tl::unexpected {error_code::schema_mismatch};
    }

    std::vector<std::uint64_t> hash_deltas;
    hash_deltas.reserve(hash_delta_count);
    for (std::size_t index = 0; index < hash_delta_count; ++index) {
        if (offset + hash_delta_low_bytes > bytes.size()) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto low = std::uint64_t {0};
        for (std::size_t byte_index = 0; byte_index < hash_delta_low_bytes; ++byte_index) {
            low |= static_cast<std::uint64_t>(static_cast<unsigned char>(bytes[offset++])) << (byte_index * byte_bits);
        }
        hash_deltas.push_back(low);
    }
    for (std::size_t index = 0; index < hash_delta_count; ++index) {
        auto const mask = static_cast<std::uint8_t>(1U << (index % bitmap_bits_per_byte));
        if ((static_cast<std::uint8_t>(hash_exception_bitmap[index / bitmap_bits_per_byte]) & mask) == 0U) {
            continue;
        }
        auto high = std::uint64_t {0};
        if (!read_uleb128(bytes, offset, high) || high == 0U || high > (std::numeric_limits<std::uint64_t>::max() >> hash_delta_low_bits)) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        hash_deltas[index] |= high << hash_delta_low_bits;
    }

    auto current_hash = first_hash;
    auto current_offset = first_posting_offset;
    auto previous_posting_byte_length = std::uint64_t {0};
    for (std::uint16_t index = 0; index < entry_count; ++index) {
        if (index > 0U) {
            auto const hash_delta = hash_deltas[static_cast<std::size_t>(index - 1U)];
            if (hash_delta == 0U || current_hash > std::numeric_limits<std::uint64_t>::max() - hash_delta
                || current_offset > std::numeric_limits<std::uint64_t>::max() - previous_posting_byte_length)
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            current_hash += hash_delta;
            current_offset += previous_posting_byte_length;
        }
        auto posting_byte_length = std::uint64_t {};
        auto distinct_game_count = std::uint64_t {};
        auto occurrence_count = std::uint64_t {};
        auto min_ply = std::uint64_t {};
        auto max_ply = std::uint64_t {};
        if (!read_uleb128(bytes, offset, posting_byte_length) || posting_byte_length == 0U
            || !read_uleb128(bytes, offset, distinct_game_count) || distinct_game_count == 0U)
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto const occurrence_mask = static_cast<std::uint8_t>(1U << (index % bitmap_bits_per_byte));
        auto const occurrence_differs =
            (static_cast<std::uint8_t>(occurrence_exception_bitmap[static_cast<std::size_t>(index) / bitmap_bits_per_byte])
             & occurrence_mask)
            != 0U;
        occurrence_count = distinct_game_count;
        if (occurrence_differs && (!read_uleb128(bytes, offset, occurrence_count) || occurrence_count <= distinct_game_count)) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        if (occurrence_count > posting_byte_length || occurrence_count > std::numeric_limits<std::uint32_t>::max()
            || distinct_game_count > std::numeric_limits<std::uint32_t>::max() || !read_uleb128(bytes, offset, min_ply)
            || !read_uleb128(bytes, offset, max_ply) || min_ply > max_ply || max_ply > std::numeric_limits<std::uint16_t>::max())
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        entries.push_back(directory_block_entry {.hash = zobrist_hash {current_hash},
                                                 .posting_offset = current_offset,
                                                 .posting_byte_length = posting_byte_length,
                                                 .occurrence_count = static_cast<std::uint32_t>(occurrence_count),
                                                 .distinct_game_count = static_cast<std::uint32_t>(distinct_game_count),
                                                 .min_ply = static_cast<std::uint16_t>(min_ply),
                                                 .max_ply = static_cast<std::uint16_t>(max_ply)});
        previous_posting_byte_length = posting_byte_length;
    }
    if (offset != bytes.size()) {
        return tl::unexpected {error_code::schema_mismatch};
    }
    return entries;
}

// One (game_id, ply) occurrence decoded from a posting block, in the
// canonical ascending (game_id, ply) order.
struct decoded_occurrence
{
    game_id id {};
    std::uint16_t ply {};
};

// Decodes and validates one posting block while retaining only the requested
// window of LIVE occurrences: `is_retired` is asked once per distinct game, in
// ascending id order, and a retired game's occurrences neither count towards
// `skip` nor are returned. The complete byte stream is still checked so
// pagination cannot hide corruption after the returned rows (nor can a retired
// document hide corruption inside it). At most min(limit, occurrences) rows are
// ever held, whatever the block's size.
template<typename RetiredProbe>
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- validates each dependent field of one compact binary block in decode order.
auto decode_posting_block_window(std::span<char const> const bytes,
                                 directory_block_entry const& entry,
                                 std::size_t const limit,
                                 std::size_t const skip,
                                 RetiredProbe is_retired) -> result<std::vector<decoded_occurrence>>
{
    // The raw block bounds the live window from above, so it also bounds the allocation.
    auto const begin = std::min(skip, static_cast<std::size_t>(entry.occurrence_count));
    auto const remaining = static_cast<std::size_t>(entry.occurrence_count) - begin;
    auto const count = limit == 0U ? remaining : std::min(limit, remaining);
    std::vector<decoded_occurrence> occurrences;
    occurrences.reserve(count);
    auto raw_index = std::uint64_t {0};
    auto live_index = std::size_t {0};
    auto offset = std::size_t {0};
    auto previous_game_id = std::uint64_t {0};
    auto min_ply = std::numeric_limits<std::uint16_t>::max();
    auto max_ply = std::uint16_t {0};
    for (std::uint32_t group = 0; group < entry.distinct_game_count; ++group) {
        auto game_id_delta = std::uint64_t {};
        if (!read_uleb128(bytes, offset, game_id_delta) || (group > 0U && game_id_delta == 0U)
            || previous_game_id > std::numeric_limits<std::uint64_t>::max() - game_id_delta)
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto const current_game_id = previous_game_id + game_id_delta;
        if (current_game_id == 0U || current_game_id > std::numeric_limits<std::uint32_t>::max()) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        previous_game_id = current_game_id;
        auto const retired = is_retired(game_id {static_cast<std::uint32_t>(current_game_id)});
        auto ply_count = std::uint64_t {};
        auto first_ply = std::uint64_t {};
        if (!read_uleb128(bytes, offset, ply_count) || ply_count == 0U || !read_uleb128(bytes, offset, first_ply)
            || first_ply > std::numeric_limits<std::uint16_t>::max())
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto ply = static_cast<std::uint16_t>(first_ply);
        auto append_if_requested = [&]() -> void
        {
            if (!retired) {
                if (live_index >= begin && occurrences.size() < count) {
                    occurrences.push_back(decoded_occurrence {.id = game_id {static_cast<std::uint32_t>(current_game_id)}, .ply = ply});
                }
                ++live_index;
            }
            ++raw_index;
            min_ply = std::min(min_ply, ply);
            max_ply = std::max(max_ply, ply);
        };
        append_if_requested();
        for (std::uint64_t index = 1; index < ply_count; ++index) {
            auto ply_delta = std::uint64_t {};
            if (!read_uleb128(bytes, offset, ply_delta) || ply_delta == 0U
                || static_cast<std::uint64_t>(ply) + ply_delta > std::numeric_limits<std::uint16_t>::max())
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            ply = static_cast<std::uint16_t>(ply + ply_delta);
            append_if_requested();
        }
    }
    if (offset != bytes.size() || raw_index != entry.occurrence_count || min_ply != entry.min_ply || max_ply != entry.max_ply) {
        return tl::unexpected {error_code::schema_mismatch};
    }
    return occurrences;
}

// What the metadata table says of one document named by a posting block.
enum class document_standing : std::uint8_t
{
    live,
    retired,
    unknown,  // the block names a document the artifact holds no metadata for: the artifact is inconsistent
};

// Decodes and validates one posting block (skipping, but still validating the
// framing of, every ply value) while retaining only the requested window of
// LIVE distinct game ids: `standing` is asked once per distinct game in ascending
// id order, a retired game neither counts towards `skip` nor is returned, and a
// game that is `unknown` makes the whole block an error wherever it sits. The
// complete byte stream is checked whatever the window, so a page cannot hide
// corruption after its rows. At most min(limit, distinct games) ids are ever held.
// limit == 0 means no limit.
template<typename StandingProbe>
// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- validates each dependent field of one compact binary block in decode order.
auto decode_posting_block_game_window(std::span<char const> const bytes,
                                      directory_block_entry const& entry,
                                      std::size_t const limit,
                                      std::size_t const skip,
                                      StandingProbe standing) -> result<std::vector<game_id>>
{
    // The block's distinct games bound the live window from above, so they also bound the allocation.
    auto const begin = std::min(skip, static_cast<std::size_t>(entry.distinct_game_count));
    auto const remaining = static_cast<std::size_t>(entry.distinct_game_count) - begin;
    auto const count = limit == 0U ? remaining : std::min(limit, remaining);
    std::vector<game_id> game_ids;
    game_ids.reserve(count);
    auto live_index = std::size_t {0};
    auto offset = std::size_t {0};
    auto previous_game_id = std::uint64_t {0};
    auto total_occurrences = std::uint64_t {0};
    auto min_ply = std::numeric_limits<std::uint16_t>::max();
    auto max_ply = std::uint16_t {0};
    for (std::uint32_t group = 0; group < entry.distinct_game_count; ++group) {
        auto game_id_delta = std::uint64_t {};
        if (!read_uleb128(bytes, offset, game_id_delta) || (group > 0U && game_id_delta == 0U)
            || previous_game_id > std::numeric_limits<std::uint64_t>::max() - game_id_delta)
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto const current_game_id = previous_game_id + game_id_delta;
        if (current_game_id == 0U || current_game_id > std::numeric_limits<std::uint32_t>::max()) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        previous_game_id = current_game_id;
        auto const current = game_id {static_cast<std::uint32_t>(current_game_id)};
        auto const document = standing(current);
        if (document == document_standing::unknown) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto ply_count = std::uint64_t {};
        auto first_ply = std::uint64_t {};
        if (!read_uleb128(bytes, offset, ply_count) || ply_count == 0U || !read_uleb128(bytes, offset, first_ply)
            || first_ply > std::numeric_limits<std::uint16_t>::max())
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto ply = static_cast<std::uint16_t>(first_ply);
        min_ply = std::min(min_ply, ply);
        max_ply = std::max(max_ply, ply);
        for (std::uint64_t index = 1; index < ply_count; ++index) {
            auto ply_delta = std::uint64_t {};
            if (!read_uleb128(bytes, offset, ply_delta) || ply_delta == 0U
                || static_cast<std::uint64_t>(ply) + ply_delta > std::numeric_limits<std::uint16_t>::max())
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            ply = static_cast<std::uint16_t>(ply + ply_delta);
            min_ply = std::min(min_ply, ply);
            max_ply = std::max(max_ply, ply);
        }
        if (!checked_add(total_occurrences, ply_count, total_occurrences)) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        if (document == document_standing::live) {
            if (live_index >= begin && game_ids.size() < count) {
                game_ids.push_back(current);
            }
            ++live_index;
        }
    }
    if (offset != bytes.size() || total_occurrences != entry.occurrence_count || min_ply != entry.min_ply || max_ply != entry.max_ply) {
        return tl::unexpected {error_code::schema_mismatch};
    }
    return game_ids;
}

// Decodes and validates one posting block while retaining only the first
// (therefore lowest-ply) occurrence for requested game IDs. The full block is
// still decoded so a bounded lookup cannot hide trailing corruption.
auto decode_posting_block_first_occurrences(std::span<char const> const bytes,
                                            directory_block_entry const& entry,
                                            std::span<game_id const> const requested_game_ids) -> result<std::vector<decoded_occurrence>>
{
    auto requested = std::vector<game_id> {requested_game_ids.begin(), requested_game_ids.end()};
    std::ranges::sort(requested);
    auto occurrences = std::vector<decoded_occurrence> {};
    occurrences.reserve(requested.size());
    auto offset = std::size_t {0};
    auto previous_game_id = std::uint64_t {0};
    auto total_occurrences = std::uint64_t {0};
    auto min_ply = std::numeric_limits<std::uint16_t>::max();
    auto max_ply = std::uint16_t {0};
    for (std::uint32_t group = 0; group < entry.distinct_game_count; ++group) {
        auto game_id_delta = std::uint64_t {};
        if (!read_uleb128(bytes, offset, game_id_delta) || (group > 0U && game_id_delta == 0U)
            || previous_game_id > std::numeric_limits<std::uint64_t>::max() - game_id_delta)
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto const current_game_id = previous_game_id + game_id_delta;
        if (current_game_id == 0U || current_game_id > std::numeric_limits<std::uint32_t>::max()) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        previous_game_id = current_game_id;
        auto ply_count = std::uint64_t {};
        auto first_ply = std::uint64_t {};
        if (!read_uleb128(bytes, offset, ply_count) || ply_count == 0U || !read_uleb128(bytes, offset, first_ply)
            || first_ply > std::numeric_limits<std::uint16_t>::max())
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto ply = static_cast<std::uint16_t>(first_ply);
        auto const game_key = game_id {static_cast<std::uint32_t>(current_game_id)};
        if (std::ranges::binary_search(requested, game_key)) {
            occurrences.push_back(decoded_occurrence {.id = game_key, .ply = ply});
        }
        min_ply = std::min(min_ply, ply);
        max_ply = std::max(max_ply, ply);
        for (std::uint64_t index = 1; index < ply_count; ++index) {
            auto ply_delta = std::uint64_t {};
            if (!read_uleb128(bytes, offset, ply_delta) || ply_delta == 0U
                || static_cast<std::uint64_t>(ply) + ply_delta > std::numeric_limits<std::uint16_t>::max())
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            ply = static_cast<std::uint16_t>(ply + ply_delta);
            min_ply = std::min(min_ply, ply);
            max_ply = std::max(max_ply, ply);
        }
        if (!checked_add(total_occurrences, ply_count, total_occurrences)) {
            return tl::unexpected {error_code::schema_mismatch};
        }
    }
    if (offset != bytes.size() || total_occurrences != entry.occurrence_count || min_ply != entry.min_ply || max_ply != entry.max_ply) {
        return tl::unexpected {error_code::schema_mismatch};
    }
    return occurrences;
}

// Decodes and validates one posting block exactly like the decoders above (the
// whole block is checked against its directory entry, so retired documents can
// never hide corruption) and summarizes only the games `is_retired` does not
// reject. `is_retired` is called once per distinct game in ascending id order.
// A block whose games are all retired yields distinct_game_count == 0.
template<typename RetiredProbe>
auto decode_posting_block_live_summary(std::span<char const> const bytes, directory_block_entry const& entry, RetiredProbe is_retired)
    -> result<position_postings_summary>
{
    auto offset = std::size_t {0};
    auto previous_game_id = std::uint64_t {0};
    auto total_occurrences = std::uint64_t {0};
    auto block_min_ply = std::numeric_limits<std::uint16_t>::max();
    auto block_max_ply = std::uint16_t {0};
    auto live_occurrences = std::uint64_t {0};
    auto live_games = std::uint32_t {0};
    auto live_min_ply = std::numeric_limits<std::uint16_t>::max();
    auto live_max_ply = std::uint16_t {0};
    for (std::uint32_t group = 0; group < entry.distinct_game_count; ++group) {
        auto game_id_delta = std::uint64_t {};
        if (!read_uleb128(bytes, offset, game_id_delta) || (group > 0U && game_id_delta == 0U)
            || previous_game_id > std::numeric_limits<std::uint64_t>::max() - game_id_delta)
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto const current_game_id = previous_game_id + game_id_delta;
        if (current_game_id == 0U || current_game_id > std::numeric_limits<std::uint32_t>::max()) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        previous_game_id = current_game_id;
        auto ply_count = std::uint64_t {};
        auto first_ply = std::uint64_t {};
        if (!read_uleb128(bytes, offset, ply_count) || ply_count == 0U || !read_uleb128(bytes, offset, first_ply)
            || first_ply > std::numeric_limits<std::uint16_t>::max())
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto ply = static_cast<std::uint16_t>(first_ply);
        auto game_min_ply = ply;
        auto game_max_ply = ply;
        for (std::uint64_t index = 1; index < ply_count; ++index) {
            auto ply_delta = std::uint64_t {};
            if (!read_uleb128(bytes, offset, ply_delta) || ply_delta == 0U
                || static_cast<std::uint64_t>(ply) + ply_delta > std::numeric_limits<std::uint16_t>::max())
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            ply = static_cast<std::uint16_t>(ply + ply_delta);
            game_max_ply = ply;
        }
        if (!checked_add(total_occurrences, ply_count, total_occurrences)) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        block_min_ply = std::min(block_min_ply, game_min_ply);
        block_max_ply = std::max(block_max_ply, game_max_ply);
        if (!is_retired(game_id {static_cast<std::uint32_t>(current_game_id)})) {
            live_occurrences += ply_count;
            ++live_games;
            live_min_ply = std::min(live_min_ply, game_min_ply);
            live_max_ply = std::max(live_max_ply, game_max_ply);
        }
    }
    if (offset != bytes.size() || total_occurrences != entry.occurrence_count || block_min_ply != entry.min_ply
        || block_max_ply != entry.max_ply)
    {
        return tl::unexpected {error_code::schema_mismatch};
    }
    if (live_games == 0U) {
        return position_postings_summary {.occurrence_count = 0, .distinct_game_count = 0, .min_ply = 0, .max_ply = 0};
    }
    return position_postings_summary {
        .occurrence_count = live_occurrences, .distinct_game_count = live_games, .min_ply = live_min_ply, .max_ply = live_max_ply};
}

// Serves the posting blocks of a front-to-back directory walk out of large reads: a block already
// inside the last chunk costs no I/O at all, so a pass over every block pays per megabyte, not per hash.
// A block larger than a chunk gets a buffer of its own size, as a single-block read always did.
class posting_chunk_reader
{
  public:
    static constexpr auto chunk_bytes = std::size_t {1U << 20U};

    explicit posting_chunk_reader(std::ifstream& input)
        : input_ {&input}
    {
    }

    // The bytes of [offset, offset + length), valid until the next call.
    [[nodiscard]] auto block(std::uint64_t const offset, std::uint64_t const length) -> result<std::span<char const>>
    {
        if (offset < start_ || offset - start_ + length > size_) {
            buffer_.resize(std::max<std::size_t>(chunk_bytes, static_cast<std::size_t>(length)));
            input_->clear();
            input_->seekg(static_cast<std::streamoff>(offset));
            input_->read(buffer_.data(), static_cast<std::streamsize>(buffer_.size()));
            start_ = offset;
            size_ = static_cast<std::size_t>(input_->gcount());
            if (size_ < length) {
                start_ = 0;
                size_ = 0;
                return tl::unexpected {error_code::io_failure};
            }
        }
        return std::span<char const> {buffer_}.subspan(static_cast<std::size_t>(offset - start_), static_cast<std::size_t>(length));
    }

  private:
    std::ifstream* input_;
    std::vector<char> buffer_;
    std::uint64_t start_ {0};
    std::size_t size_ {0};
};

// Reads the whole posting block `entry` describes.
auto read_posting_block(std::ifstream& input, directory_block_entry const& entry) -> result<std::vector<char>>
{
    auto bytes = std::vector<char>(entry.posting_byte_length);
    input.clear();
    input.seekg(static_cast<std::streamoff>(entry.posting_offset));
    if (!input || !input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        return tl::unexpected {error_code::io_failure};
    }
    return bytes;
}

// Walks the (game, plies) groups of one posting block in ascending game order,
// checking the framing of every group it decodes. The plies buffer is reused, so
// a walk allocates once whatever the block's size. A walk that stops early calls
// finish() to validate what it did not read, so that it accepts exactly the blocks
// the whole-block decoders accept.
class posting_group_cursor
{
  public:
    posting_group_cursor(std::span<char const> const bytes, directory_block_entry const& entry) noexcept
        : bytes_ {bytes}
        , entry_ {entry}
        , remaining_ {entry.distinct_game_count}
    {
    }

    // True when a group was decoded, false at the end of the block.
    [[nodiscard]] auto advance() -> result<bool> { return decode_group(/*keep_plies=*/true); }

    // Validates the groups not yet walked (without materializing their plies) and then
    // the whole block against its directory entry: every byte consumed, and the
    // occurrence count and ply envelope the entry records.
    [[nodiscard]] auto finish() -> result<void>
    {
        for (;;) {
            auto const more = decode_group(/*keep_plies=*/false);
            if (!more) {
                return tl::unexpected {more.error()};
            }
            if (!*more) {
                break;
            }
        }
        if (offset_ != bytes_.size() || occurrences_ != entry_.occurrence_count || min_ply_ != entry_.min_ply || max_ply_ != entry_.max_ply)
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        return {};
    }

    [[nodiscard]] auto id() const noexcept -> game_id { return game_id {static_cast<std::uint32_t>(previous_id_)}; }

    [[nodiscard]] auto plies() const noexcept -> std::span<std::uint16_t const> { return plies_; }

  private:
    [[nodiscard]] auto decode_group(bool const keep_plies) -> result<bool>
    {
        if (remaining_ == 0U) {
            return false;
        }
        --remaining_;
        auto delta = std::uint64_t {};
        if (!read_uleb128(bytes_, offset_, delta) || (started_ && delta == 0U)
            || previous_id_ > std::numeric_limits<std::uint64_t>::max() - delta)
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        started_ = true;
        previous_id_ += delta;
        if (previous_id_ == 0U || previous_id_ > std::numeric_limits<std::uint32_t>::max()) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto ply_count = std::uint64_t {};
        auto ply = std::uint64_t {};
        if (!read_uleb128(bytes_, offset_, ply_count) || ply_count == 0U || ply_count > bytes_.size() || !read_uleb128(bytes_, offset_, ply)
            || ply > std::numeric_limits<std::uint16_t>::max())
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        // Plies ascend strictly within a group, so its first and last are its extremes.
        min_ply_ = std::min(min_ply_, static_cast<std::uint16_t>(ply));
        if (keep_plies) {
            plies_.clear();
            plies_.push_back(static_cast<std::uint16_t>(ply));
        }
        for (std::uint64_t index = 1; index < ply_count; ++index) {
            auto ply_delta = std::uint64_t {};
            if (!read_uleb128(bytes_, offset_, ply_delta) || ply_delta == 0U || ply + ply_delta > std::numeric_limits<std::uint16_t>::max())
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            ply += ply_delta;
            if (keep_plies) {
                plies_.push_back(static_cast<std::uint16_t>(ply));
            }
        }
        max_ply_ = std::max(max_ply_, static_cast<std::uint16_t>(ply));
        if (!checked_add(occurrences_, ply_count, occurrences_)) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        return true;
    }

    std::span<char const> bytes_;
    directory_block_entry entry_;
    std::size_t offset_ {0};
    std::uint32_t remaining_ {};
    std::uint64_t previous_id_ {0};
    std::uint64_t occurrences_ {0};
    std::uint16_t min_ply_ {std::numeric_limits<std::uint16_t>::max()};
    std::uint16_t max_ply_ {0};
    bool started_ {false};
    std::vector<std::uint16_t> plies_;
};

// The smallest ply p of `root_plies` (ascending, p <= horizon unless `unbounded`)
// whose successor p + 1 is in `child_plies` (ascending); nullopt when none is.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- the two ply lists are the root and child of one edge; the names state the roles.
auto first_edge_ply(std::span<std::uint16_t const> const root_plies,
                    std::span<std::uint16_t const> const child_plies,
                    std::uint16_t const horizon,
                    bool const unbounded) -> std::optional<std::uint16_t>
{
    auto next_child = std::size_t {0};
    for (auto const ply : root_plies) {
        if (!unbounded && ply > horizon) {
            break;
        }
        auto const successor = static_cast<std::uint32_t>(ply) + 1U;
        while (next_child < child_plies.size() && child_plies[next_child] < successor) {
            ++next_child;
        }
        if (next_child < child_plies.size() && child_plies[next_child] == successor) {
            return ply;
        }
    }
    return std::nullopt;
}

// Removes the owned spill runs on destruction, always -- success or failure --
// so a merge that fails partway through never leaks .spill* files. Never
// touches the final artifact path itself, which is only ever reached via an
// explicit rename on success.
class temp_artifact_guard
{
  public:
    explicit temp_artifact_guard(std::vector<std::filesystem::path>& spill_paths) noexcept
        : spill_paths_ {&spill_paths}
    {
    }

    temp_artifact_guard(temp_artifact_guard const&) = delete;
    auto operator=(temp_artifact_guard const&) -> temp_artifact_guard& = delete;
    temp_artifact_guard(temp_artifact_guard&&) = delete;
    auto operator=(temp_artifact_guard&&) -> temp_artifact_guard& = delete;

    ~temp_artifact_guard()
    {
        std::error_code ignored;
        for (auto const& path : *spill_paths_) {
            std::filesystem::remove(path, ignored);
            ignored.clear();
        }
        spill_paths_->clear();
    }

  private:
    std::vector<std::filesystem::path>* spill_paths_;
};

// Streams one postings artifact into a staging file: grouped posting blocks go straight to disk, their directory
// entries are compressed into blocks in a spool, and finish() assembles metadata, directory and sparse directory,
// patches the header, validates the staged file by opening it and renames it over the final path. The spill-run
// build and the segment merge both write through it, so equal occurrences always give equal bytes. The staging
// and spool files are removed on destruction whatever happened; the final path is only ever reached by the rename.
class artifact_writer
{
  public:
    artifact_writer(std::filesystem::path final_path, position_postings_build_metrics& metrics)
        : final_path_ {std::move(final_path)}
        , temp_path_ {final_path_.string() + ".tmp"}
        , dirspool_path_ {final_path_.string() + ".dirspool"}
        , metrics_ {metrics}
        , writer_ {output_}
        , dirspool_writer_ {dirspool_}
    {
        pending_.reserve(max_directory_block_entries);
    }

    artifact_writer(artifact_writer const&) = delete;
    auto operator=(artifact_writer const&) -> artifact_writer& = delete;
    artifact_writer(artifact_writer&&) = delete;
    auto operator=(artifact_writer&&) -> artifact_writer& = delete;

    ~artifact_writer()
    {
        output_.close();
        dirspool_.close();
        std::error_code ignored;
        std::filesystem::remove(temp_path_, ignored);
        ignored.clear();
        std::filesystem::remove(dirspool_path_, ignored);
    }

    // Creates the staging files and the placeholder header.
    [[nodiscard]] auto open() -> bool
    {
        output_.open(temp_path_, std::ios::binary | std::ios::trunc);
        if (!output_) {
            return false;
        }
        for (std::size_t index = 0; index < fixed_header_size; ++index) {
            if (!writer_.put_byte('\0')) {
                return false;
            }
        }
        dirspool_.open(dirspool_path_, std::ios::binary | std::ios::trunc);
        return static_cast<bool>(dirspool_);
    }

    // Appends one game's group to the posting block of `hash`. Hashes must arrive in strictly ascending order and,
    // within one hash, game ids in strictly ascending order; `plies` is non-empty and strictly ascending. A hash
    // is complete as soon as a different one arrives or close_postings() runs.
    [[nodiscard]] auto add_group(zobrist_hash const hash, game_id const game, std::span<std::uint16_t const> const plies) -> bool
    {
        if (!have_active_hash_ || hash != active_hash_) {
            if (!end_hash()) {
                return false;
            }
            have_active_hash_ = true;
            active_hash_ = hash;
            active_hash_offset_ = writer_.offset();
            active_occurrence_count_ = 0U;
            active_distinct_game_count_ = 0U;
            active_min_ply_ = std::numeric_limits<std::uint16_t>::max();
            active_max_ply_ = 0U;
            have_flushed_game_ = false;
        }
        auto const delta = have_flushed_game_ ? game.value - previous_game_.value : game.value;
        if (!writer_.write_uleb128(delta) || !writer_.write_uleb128(plies.size()) || !writer_.write_uleb128(plies.front())) {
            return false;
        }
        for (std::size_t index = 1; index < plies.size(); ++index) {
            if (!writer_.write_uleb128(plies[index] - plies[index - 1U])) {
                return false;
            }
        }
        have_flushed_game_ = true;
        previous_game_ = game;
        ++active_distinct_game_count_;
        active_occurrence_count_ += plies.size();
        total_occurrences_ += plies.size();
        active_min_ply_ = std::min(active_min_ply_, plies.front());
        active_max_ply_ = std::max(active_max_ply_, plies.back());
        return true;
    }

    // Completes the posting section: the last hash and the last partial directory block.
    [[nodiscard]] auto close_postings() -> bool
    {
        if (!end_hash() || !flush_directory_block()) {
            return false;
        }
        metadata_offset_ = writer_.offset();
        return true;
    }

    // Starts the metadata section (after close_postings()); rows follow in ascending id order.
    void begin_metadata() noexcept { metadata_write_started_ = std::chrono::steady_clock::now(); }

    [[nodiscard]] auto write_metadata_row(game_id const game,
                                          std::int8_t const result,
                                          std::optional<std::int16_t> const white_elo,
                                          std::optional<std::int16_t> const black_elo) -> bool
    {
        auto flags = std::uint8_t {0};
        if (white_elo) {
            flags |= metadata_flag_white_elo;
        }
        if (black_elo) {
            flags |= metadata_flag_black_elo;
        }
        return writer_.write_fixed(game.value) && writer_.write_fixed(encode_result(result)) && writer_.write_fixed(flags)
            && writer_.write_fixed(static_cast<std::uint16_t>(white_elo.value_or(0)))
            && writer_.write_fixed(static_cast<std::uint16_t>(black_elo.value_or(0)));
    }

    // Writes directory and sparse directory, patches the header, checks the staged artifact by opening it and
    // renames it into place. `metadata_count` rows must have been written; `indexed_game_count` is the header's
    // document count. Fills the directory/section metrics of the build metrics it was given.
    [[nodiscard]] auto finish(std::uint64_t const indexed_game_count, std::uint64_t const metadata_count) -> result<void>
    {
        metrics_.metadata_write_elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - metadata_write_started_);

        directory_write_started_ = std::chrono::steady_clock::now();
        auto const directory_offset = writer_.offset();
        if (!writer_.flush() || !dirspool_writer_.flush()) {
            return tl::unexpected {error_code::io_failure};
        }
        dirspool_.close();
        if (!dirspool_) {
            return tl::unexpected {error_code::io_failure};
        }
        auto const directory_byte_length = dirspool_writer_.offset();
        if (directory_byte_length > 0U) {
            // std::ostream::operator<<(streambuf*) sets failbit if it transfers
            // zero characters, so an empty spool (no distinct hashes) must skip
            // this copy entirely rather than being treated as a write failure.
            std::ifstream const dirspool_input {dirspool_path_, std::ios::binary};
            if (!dirspool_input) {
                return tl::unexpected {error_code::io_failure};
            }
            output_ << dirspool_input.rdbuf();
            if (!output_) {
                return tl::unexpected {error_code::io_failure};
            }
        }
        writer_.skip_offset(directory_byte_length);
        auto const sparse_offset = writer_.offset();
        for (auto const& entry : sparse_entries_) {
            auto const absolute_block_offset = directory_offset + entry.spool_offset;
            if (!writer_.write_fixed(entry.first_hash.value) || !writer_.write_fixed(absolute_block_offset)
                || !writer_.write_fixed(entry.byte_length) || !writer_.write_fixed(entry.entry_count))
            {
                return tl::unexpected {error_code::io_failure};
            }
        }
        metrics_.directory_write_elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - directory_write_started_);

        auto const final_write_started = std::chrono::steady_clock::now();
        if (!writer_.flush()) {
            return tl::unexpected {error_code::io_failure};
        }
        output_.close();
        if (!output_) {
            return tl::unexpected {error_code::io_failure};
        }

        {
            std::fstream header_patch {temp_path_, std::ios::binary | std::ios::in | std::ios::out};
            if (!header_patch) {
                return tl::unexpected {error_code::io_failure};
            }
            header_patch.seekp(0, std::ios::beg);
            header_patch.write(magic.data(), static_cast<std::streamsize>(magic.size()));
            if (!header_patch || !write_little_endian(header_patch, format_version)
                || !write_little_endian(header_patch, static_cast<std::uint32_t>(fixed_header_size))
                || !write_little_endian(header_patch, indexed_game_count) || !write_little_endian(header_patch, total_occurrences_)
                || !write_little_endian(header_patch, distinct_hash_count_) || !write_little_endian(header_patch, metadata_offset_)
                || !write_little_endian(header_patch, metadata_count) || !write_little_endian(header_patch, directory_offset)
                || !write_little_endian(header_patch, directory_byte_length) || !write_little_endian(header_patch, sparse_offset)
                || !write_little_endian(header_patch, static_cast<std::uint64_t>(sparse_entries_.size())))
            {
                return tl::unexpected {error_code::io_failure};
            }
            header_patch.close();
            if (!header_patch) {
                return tl::unexpected {error_code::io_failure};
            }
        }

        {
            auto staged = position_postings {temp_path_};
            if (auto const validation = staged.open(); !validation) {
                return tl::unexpected {validation.error()};
            }
        }

        std::error_code rename_error;
        std::filesystem::rename(temp_path_, final_path_, rename_error);
        if (rename_error) {
            return tl::unexpected {error_code::io_failure};
        }

        std::error_code size_error;
        auto const final_size = std::filesystem::file_size(final_path_, size_error);
        if (size_error) {
            return tl::unexpected {error_code::io_failure};
        }
        metrics_.final_write_elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - final_write_started);
        metrics_.occurrence_count = total_occurrences_;
        metrics_.distinct_hash_count = distinct_hash_count_;
        metrics_.posting_bytes = metadata_offset_ - fixed_header_size;
        metrics_.metadata_bytes = directory_offset - metadata_offset_;
        metrics_.directory_bytes = directory_byte_length;
        metrics_.sparse_directory_bytes = sparse_entries_.size() * sparse_record_size;
        metrics_.final_artifact_bytes = final_size;
        return {};
    }

    // The moment the directory phase began (valid after finish()).
    [[nodiscard]] auto directory_write_started() const noexcept -> std::chrono::steady_clock::time_point
    {
        return directory_write_started_;
    }

  private:
    struct directory_entry
    {
        zobrist_hash hash {};
        std::uint64_t offset {};
        std::uint64_t byte_length {};
        std::uint64_t occurrence_count {};
        std::uint32_t distinct_game_count {};
        std::uint16_t min_ply {};
        std::uint16_t max_ply {};
    };

    struct sparse_entry
    {
        zobrist_hash first_hash {};
        std::uint64_t spool_offset {};
        std::uint32_t byte_length {};
        std::uint16_t entry_count {};
    };

    [[nodiscard]] auto end_hash() -> bool
    {
        if (!have_active_hash_) {
            return true;
        }
        pending_.push_back(directory_entry {.hash = active_hash_,
                                            .offset = active_hash_offset_,
                                            .byte_length = writer_.offset() - active_hash_offset_,
                                            .occurrence_count = active_occurrence_count_,
                                            .distinct_game_count = active_distinct_game_count_,
                                            .min_ply = active_min_ply_,
                                            .max_ply = active_max_ply_});
        ++distinct_hash_count_;
        have_active_hash_ = false;
        have_flushed_game_ = false;
        if (pending_.size() == max_directory_block_entries) {
            return flush_directory_block();
        }
        return true;
    }

    // NOLINTNEXTLINE(readability-function-cognitive-complexity) -- emits one self-contained block in persisted field order.
    [[nodiscard]] auto flush_directory_block() -> bool
    {
        if (pending_.empty()) {
            return true;
        }
        auto const block_start = dirspool_writer_.offset();
        auto const& first = pending_.front();
        if (!dirspool_writer_.write_fixed(first.hash.value) || !dirspool_writer_.write_fixed(first.offset)
            || !dirspool_writer_.write_fixed(static_cast<std::uint16_t>(pending_.size())))
        {
            return false;
        }
        auto const hash_delta_count = pending_.size() - 1U;
        auto const hash_exception_bitmap_size = (hash_delta_count + bitmap_bits_per_byte - 1U) / bitmap_bits_per_byte;
        auto const occurrence_exception_bitmap_size = (pending_.size() + bitmap_bits_per_byte - 1U) / bitmap_bits_per_byte;
        metrics_.directory_block_header_bytes += directory_block_header_size;
        metrics_.directory_bitmap_bytes += hash_exception_bitmap_size + occurrence_exception_bitmap_size;
        auto hash_exception_bitmap = std::vector<std::uint8_t>(hash_exception_bitmap_size, 0U);
        auto occurrence_exception_bitmap = std::vector<std::uint8_t>(occurrence_exception_bitmap_size, 0U);
        auto hash_deltas = std::vector<std::uint64_t> {};
        hash_deltas.reserve(hash_delta_count);
        for (std::size_t index = 1; index < pending_.size(); ++index) {
            auto const hash_delta = pending_[index].hash.value - pending_[index - 1U].hash.value;
            hash_deltas.push_back(hash_delta);
            if ((hash_delta >> hash_delta_low_bits) != 0U) {
                hash_exception_bitmap[(index - 1U) / bitmap_bits_per_byte] |=
                    static_cast<std::uint8_t>(1U << ((index - 1U) % bitmap_bits_per_byte));
            }
        }
        for (std::size_t index = 0; index < pending_.size(); ++index) {
            if (pending_[index].occurrence_count != pending_[index].distinct_game_count) {
                occurrence_exception_bitmap[index / bitmap_bits_per_byte] |=
                    static_cast<std::uint8_t>(1U << (index % bitmap_bits_per_byte));
            }
        }
        for (auto const byte : hash_exception_bitmap) {
            if (!dirspool_writer_.put_byte(static_cast<char>(byte))) {
                return false;
            }
        }
        for (auto const byte : occurrence_exception_bitmap) {
            if (!dirspool_writer_.put_byte(static_cast<char>(byte))) {
                return false;
            }
        }
        for (auto const hash_delta : hash_deltas) {
            auto low = hash_delta;
            for (std::size_t byte_index = 0; byte_index < hash_delta_low_bytes; ++byte_index) {
                if (!dirspool_writer_.put_byte(static_cast<char>(low & byte_mask))) {
                    return false;
                }
                low >>= byte_bits;
            }
        }
        for (std::size_t index = 0; index < hash_deltas.size(); ++index) {
            if ((hash_exception_bitmap[index / bitmap_bits_per_byte] & static_cast<std::uint8_t>(1U << (index % bitmap_bits_per_byte)))
                    != 0U
                && !dirspool_writer_.write_uleb128(hash_deltas[index] >> hash_delta_low_bits))
            {
                return false;
            }
        }
        for (std::size_t index = 0; index < pending_.size(); ++index) {
            auto const& entry = pending_[index];
            if (index > 0U) {
                auto const& previous = pending_[index - 1U];
                auto const hash_delta = entry.hash.value - previous.hash.value;
                metrics_.directory_hash_encoding_bytes += hash_delta_low_bytes;
                if ((hash_delta >> hash_delta_low_bits) != 0U) {
                    metrics_.directory_hash_encoding_bytes += uleb128_length(hash_delta >> hash_delta_low_bits);
                }
                metrics_.directory_hash_delta_over_32_bits += hash_delta > std::numeric_limits<std::uint32_t>::max() ? 1U : 0U;
                metrics_.directory_hash_delta_over_40_bits += hash_delta >= hash_delta_40_bit_limit ? 1U : 0U;
                metrics_.directory_hash_delta_over_48_bits += hash_delta >= hash_delta_48_bit_limit ? 1U : 0U;
            }
            metrics_.directory_posting_length_bytes += uleb128_length(entry.byte_length);
            if (entry.occurrence_count != entry.distinct_game_count) {
                metrics_.directory_occurrence_count_bytes += uleb128_length(entry.occurrence_count);
            }
            metrics_.directory_distinct_game_count_bytes += uleb128_length(entry.distinct_game_count);
            metrics_.directory_equal_occurrence_game_count += entry.occurrence_count == entry.distinct_game_count ? 1U : 0U;
            metrics_.directory_min_ply_bytes += uleb128_length(entry.min_ply);
            metrics_.directory_max_ply_bytes += uleb128_length(entry.max_ply);
            if (!dirspool_writer_.write_uleb128(entry.byte_length) || !dirspool_writer_.write_uleb128(entry.distinct_game_count)
                || (entry.occurrence_count != entry.distinct_game_count && !dirspool_writer_.write_uleb128(entry.occurrence_count))
                || !dirspool_writer_.write_uleb128(entry.min_ply) || !dirspool_writer_.write_uleb128(entry.max_ply))
            {
                return false;
            }
        }
        sparse_entries_.push_back(sparse_entry {.first_hash = first.hash,
                                                .spool_offset = block_start,
                                                .byte_length = static_cast<std::uint32_t>(dirspool_writer_.offset() - block_start),
                                                .entry_count = static_cast<std::uint16_t>(pending_.size())});
        pending_.clear();
        return true;
    }

    std::filesystem::path final_path_;
    std::filesystem::path temp_path_;
    std::filesystem::path dirspool_path_;
    position_postings_build_metrics& metrics_;
    std::ofstream output_;
    std::ofstream dirspool_;
    buffered_file_writer writer_;
    buffered_file_writer dirspool_writer_;
    std::vector<directory_entry> pending_;
    std::vector<sparse_entry> sparse_entries_;

    // The posting block being streamed: reset whenever a new distinct hash starts.
    bool have_active_hash_ {false};
    zobrist_hash active_hash_ {};
    std::uint64_t active_hash_offset_ {0};
    std::uint64_t active_occurrence_count_ {0};
    std::uint32_t active_distinct_game_count_ {0};
    std::uint16_t active_min_ply_ {0};
    std::uint16_t active_max_ply_ {0};
    bool have_flushed_game_ {false};
    game_id previous_game_ {};

    std::uint64_t distinct_hash_count_ {0};
    std::uint64_t total_occurrences_ {0};
    std::uint64_t metadata_offset_ {0};
    std::chrono::steady_clock::time_point metadata_write_started_;
    std::chrono::steady_clock::time_point directory_write_started_;
};

// What one source artifact of a merge needs: its file, its directory and header totals, and the ids of its live
// and retired documents (both ascending), as the merge plan captured them.
struct merge_source_layout
{
    std::filesystem::path const* path {};
    std::span<position_postings::sparse_entry const> sparse_directory;
    std::uint64_t posting_end {};
    std::uint64_t occurrence_count {};
    std::uint64_t distinct_hash_count {};
    std::span<game_id const> live_ids;
    std::span<game_id const> retired_ids;
};

// Streams the posting blocks of one source artifact in ascending hash order, a group at a time, without
// materializing a block: the directory is read one compressed block at a time and the posting section is read
// front to back through a fixed buffer. Every byte of every block is decoded and checked against its directory
// entry (framing, ordering, occurrence count, ply envelope), whether or not any live game remains in it, and
// every game a block names must be a document of the source. Retired games' groups are decoded and dropped.
// Memory: the buffer, one directory block and one game's plies.
class merge_source
{
  public:
    static constexpr auto buffer_bytes = std::size_t {1U << 17U};
    // Plies ascend strictly within a group and fit 16 bits, so a group holds at most 65536 of them.
    static constexpr auto max_group_plies = std::uint64_t {std::uint64_t {std::numeric_limits<std::uint16_t>::max()} + 1U};

    explicit merge_source(merge_source_layout const layout)
        : layout_ {layout}
        , buffer_(buffer_bytes)
    {
    }

    [[nodiscard]] auto open() -> result<void>
    {
        directory_input_.open(*layout_.path, std::ios::binary);
        posting_input_.open(*layout_.path, std::ios::binary);
        if (!directory_input_ || !posting_input_) {
            return tl::unexpected {error_code::io_failure};
        }
        posting_input_.seekg(static_cast<std::streamoff>(fixed_header_size));
        if (!posting_input_) {
            return tl::unexpected {error_code::io_failure};
        }
        abs_pos_ = fixed_header_size;
        expected_posting_offset_ = fixed_header_size;
        return load_directory_block();
    }

    // True while a directory entry (a hash with a posting block) is current.
    [[nodiscard]] auto has_hash() const noexcept -> bool { return !exhausted_; }

    [[nodiscard]] auto hash() const noexcept -> zobrist_hash { return entries_[entry_index_].hash; }

    // Starts streaming the current entry's block.
    [[nodiscard]] auto begin_block() -> result<void>
    {
        auto const& entry = entries_[entry_index_];
        if (entry.posting_offset != abs_pos_ || !checked_add(entry.posting_offset, entry.posting_byte_length, block_end_)) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        remaining_groups_ = entry.distinct_game_count;
        previous_id_ = 0U;
        started_ = false;
        occurrences_ = 0U;
        min_ply_ = std::numeric_limits<std::uint16_t>::max();
        max_ply_ = 0U;
        block_done_ = false;
        live_rest_ = layout_.live_ids;
        retired_rest_ = layout_.retired_ids;
        return {};
    }

    // Decodes up to the next group of a LIVE game: true when one is available (id() and plies() describe it),
    // false when the block ended -- and then the whole block has been validated.
    // NOLINTNEXTLINE(readability-function-cognitive-complexity) -- validates each dependent field of one binary block in decode order.
    [[nodiscard]] auto next_live_group() -> result<bool>
    {
        auto const& entry = entries_[entry_index_];
        for (;;) {
            if (block_done_) {
                return false;
            }
            if (remaining_groups_ == 0U) {
                block_done_ = true;
                if (abs_pos_ != block_end_ || occurrences_ != entry.occurrence_count || min_ply_ != entry.min_ply
                    || max_ply_ != entry.max_ply)
                {
                    return tl::unexpected {error_code::schema_mismatch};
                }
                input_occurrences_ += occurrences_;
                return false;
            }
            --remaining_groups_;
            auto delta = std::uint64_t {};
            if (auto const read = read_value(delta); !read) {
                return tl::unexpected {read.error()};
            }
            if ((started_ && delta == 0U) || previous_id_ > std::numeric_limits<std::uint64_t>::max() - delta) {
                return tl::unexpected {error_code::schema_mismatch};
            }
            started_ = true;
            previous_id_ += delta;
            if (previous_id_ == 0U || previous_id_ > std::numeric_limits<std::uint32_t>::max()) {
                return tl::unexpected {error_code::schema_mismatch};
            }
            auto ply_count = std::uint64_t {};
            auto ply = std::uint64_t {};
            if (auto const read = read_value(ply_count); !read) {
                return tl::unexpected {read.error()};
            }
            if (ply_count == 0U || ply_count > max_group_plies) {
                return tl::unexpected {error_code::schema_mismatch};
            }
            if (auto const read = read_value(ply); !read) {
                return tl::unexpected {read.error()};
            }
            if (ply > std::numeric_limits<std::uint16_t>::max()) {
                return tl::unexpected {error_code::schema_mismatch};
            }
            plies_.clear();
            plies_.push_back(static_cast<std::uint16_t>(ply));
            for (std::uint64_t index = 1; index < ply_count; ++index) {
                auto ply_delta = std::uint64_t {};
                if (auto const read = read_value(ply_delta); !read) {
                    return tl::unexpected {read.error()};
                }
                if (ply_delta == 0U || ply + ply_delta > std::numeric_limits<std::uint16_t>::max()) {
                    return tl::unexpected {error_code::schema_mismatch};
                }
                ply += ply_delta;
                plies_.push_back(static_cast<std::uint16_t>(ply));
            }
            if (!checked_add(occurrences_, ply_count, occurrences_)) {
                return tl::unexpected {error_code::schema_mismatch};
            }
            min_ply_ = std::min(min_ply_, plies_.front());
            max_ply_ = std::max(max_ply_, plies_.back());
            auto const current = game_id {static_cast<std::uint32_t>(previous_id_)};
            auto const standing = probe(current);
            if (standing == document_standing::unknown) {
                return tl::unexpected {error_code::schema_mismatch};
            }
            if (standing == document_standing::live) {
                return true;
            }
        }
    }

    [[nodiscard]] auto id() const noexcept -> game_id { return game_id {static_cast<std::uint32_t>(previous_id_)}; }

    [[nodiscard]] auto plies() const noexcept -> std::span<std::uint16_t const> { return plies_; }

    // Moves to the next directory entry once the current block has been read to its end.
    [[nodiscard]] auto finish_hash() -> result<void>
    {
        if (!block_done_) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        ++entry_index_;
        if (entry_index_ == entries_.size()) {
            return load_directory_block();
        }
        return {};
    }

    // Occurrences decoded so far, live or retired (complete blocks only).
    [[nodiscard]] auto input_occurrences() const noexcept -> std::uint64_t { return input_occurrences_; }

  private:
    [[nodiscard]] auto probe(game_id const game) -> document_standing
    {
        // Both id lists ascend and so do the games a block names, so each list only ever advances.
        auto const advance_to = [game](std::span<game_id const>& rest) -> bool
        {
            rest = rest.subspan(static_cast<std::size_t>(std::ranges::lower_bound(rest, game) - rest.begin()));
            return !rest.empty() && rest.front() == game;
        };
        if (advance_to(live_rest_)) {
            return document_standing::live;
        }
        if (advance_to(retired_rest_)) {
            return document_standing::retired;
        }
        return document_standing::unknown;
    }

    // Loads the next compressed directory block and applies the cross-block invariants open() checks; at the end
    // of the directory it checks the artifact's totals and marks the source exhausted.
    [[nodiscard]] auto load_directory_block() -> result<void>
    {
        entries_.clear();
        entry_index_ = 0U;
        if (sparse_index_ == layout_.sparse_directory.size()) {
            if (expected_posting_offset_ != layout_.posting_end || total_occurrences_ != layout_.occurrence_count
                || hashes_seen_ != layout_.distinct_hash_count)
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            exhausted_ = true;
            return {};
        }
        auto const& sparse = layout_.sparse_directory[sparse_index_++];
        directory_bytes_.resize(sparse.block_byte_length);
        directory_input_.clear();
        directory_input_.seekg(static_cast<std::streamoff>(sparse.block_offset));
        if (!directory_input_ || !directory_input_.read(directory_bytes_.data(), static_cast<std::streamsize>(directory_bytes_.size()))) {
            return tl::unexpected {error_code::io_failure};
        }
        auto decoded = decode_directory_block(directory_bytes_);
        if (!decoded) {
            return tl::unexpected {decoded.error()};
        }
        if (decoded->size() != sparse.entry_count || decoded->front().hash != sparse.first_hash) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        for (auto const& entry : *decoded) {
            if ((have_previous_hash_ && previous_hash_ >= entry.hash) || entry.posting_offset != expected_posting_offset_
                || !representable_stream_offset(entry.posting_offset)
                || !checked_add(expected_posting_offset_, entry.posting_byte_length, expected_posting_offset_)
                || !checked_add(total_occurrences_, entry.occurrence_count, total_occurrences_))
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            previous_hash_ = entry.hash;
            have_previous_hash_ = true;
        }
        hashes_seen_ += decoded->size();
        entries_ = std::move(*decoded);
        return {};
    }

    // Makes the next min(10, bytes left in the block) bytes of the block available in the buffer.
    [[nodiscard]] auto ensure_bytes() -> result<void>
    {
        auto const need = static_cast<std::size_t>(std::min<std::uint64_t>(uleb128_max_bytes, block_end_ - abs_pos_));
        if (buffer_end_ - buffer_begin_ >= need) {
            return {};
        }
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) -- both offsets are within buffer_.
        std::copy(buffer_.begin() + static_cast<std::ptrdiff_t>(buffer_begin_),
                  // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) -- both offsets are within buffer_.
                  buffer_.begin() + static_cast<std::ptrdiff_t>(buffer_end_),
                  buffer_.begin());
        buffer_end_ -= buffer_begin_;
        buffer_begin_ = 0U;
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) -- buffer_end_ <= buffer_.size().
        posting_input_.read(buffer_.data() + buffer_end_, static_cast<std::streamsize>(buffer_.size() - buffer_end_));
        buffer_end_ += static_cast<std::size_t>(posting_input_.gcount());
        if (posting_input_.bad()) {
            return tl::unexpected {error_code::io_failure};
        }
        // A short read at the end of the file sets eof/fail; what matters is whether enough bytes arrived.
        posting_input_.clear();
        if (buffer_end_ - buffer_begin_ < need) {
            return tl::unexpected {error_code::io_failure};
        }
        return {};
    }

    [[nodiscard]] auto read_value(std::uint64_t& value) -> result<void>
    {
        if (auto const ready = ensure_bytes(); !ready) {
            return ready;
        }
        auto const available = static_cast<std::uint64_t>(buffer_end_ - buffer_begin_);
        auto const usable = static_cast<std::size_t>(std::min(available, block_end_ - abs_pos_));
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) -- buffer_begin_ + usable <= buffer_end_.
        auto const window = std::span<char const> {buffer_.data() + buffer_begin_, usable};
        auto offset = std::size_t {0};
        if (!read_uleb128(window, offset, value)) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        buffer_begin_ += offset;
        abs_pos_ += offset;
        return {};
    }

    merge_source_layout layout_;
    std::ifstream directory_input_;
    std::ifstream posting_input_;
    std::vector<char> directory_bytes_;
    std::vector<directory_block_entry> entries_;
    std::size_t entry_index_ {0};
    std::size_t sparse_index_ {0};
    bool exhausted_ {false};
    bool have_previous_hash_ {false};
    zobrist_hash previous_hash_ {};
    std::uint64_t expected_posting_offset_ {0};
    std::uint64_t total_occurrences_ {0};
    std::uint64_t hashes_seen_ {0};
    std::uint64_t input_occurrences_ {0};

    // Posting stream: buffer_[buffer_begin_, buffer_end_) holds the file bytes from abs_pos_ on.
    std::vector<char> buffer_;
    std::size_t buffer_begin_ {0};
    std::size_t buffer_end_ {0};
    std::uint64_t abs_pos_ {0};
    std::uint64_t block_end_ {0};

    // Current block.
    std::uint32_t remaining_groups_ {0};
    std::uint64_t previous_id_ {0};
    std::uint64_t occurrences_ {0};
    std::uint16_t min_ply_ {0};
    std::uint16_t max_ply_ {0};
    bool started_ {false};
    bool block_done_ {true};
    std::span<game_id const> live_rest_;
    std::span<game_id const> retired_rest_;
    std::vector<std::uint16_t> plies_;
};

// The rows of one game, exactly as every postings build records them: ply 0 is the start position, ply i the
// position after the i-th move, each row carrying the game's result and ratings. `validate_moves` selects the
// legality-checked move application for games that did not come from the database (invalid_argument on the
// first illegal move); stored games were validated on the way in and take the unchecked fast path.
template<bool ValidateMoves>
auto replay_rows_impl(game_id const document,
                      std::string const& result_text,
                      std::optional<std::int32_t> const& white_rating,
                      std::optional<std::int32_t> const& black_rating,
                      std::span<std::uint16_t const> const moves) -> result<std::vector<position_row>>
{
    auto const white_elo = narrow_elo(white_rating);
    auto const black_elo = narrow_elo(black_rating);
    if (!white_elo || !black_elo) {
        return tl::unexpected {error_code::io_failure};
    }
    auto board = motif::chess::board {};
    auto rows = std::vector<position_row> {};
    rows.reserve(moves.size() + 1U);
    rows.push_back(position_row {.zobrist_hash = zobrist_hash {board.hash()},
                                 .game_id = document,
                                 .ply = 0U,
                                 .encoded_move = 0U,
                                 .result = result_code(result_text),
                                 .white_elo = *white_elo,
                                 .black_elo = *black_elo});
    for (std::size_t index = 0; index < moves.size(); ++index) {
        if (index >= std::numeric_limits<std::uint16_t>::max()) {
            return tl::unexpected {error_code::io_failure};
        }
        auto const encoded_move = moves[index];
        if constexpr (ValidateMoves) {
            if (!motif::chess::apply_legal_encoded_move(board, encoded_move)) {
                return tl::unexpected {error_code::invalid_argument};
            }
        } else {
            motif::chess::apply_encoded_move(board, encoded_move);
        }
        rows.push_back(position_row {.zobrist_hash = zobrist_hash {board.hash()},
                                     .game_id = document,
                                     .ply = static_cast<std::uint16_t>(index + 1U),
                                     .encoded_move = encoded_move,
                                     .result = result_code(result_text),
                                     .white_elo = *white_elo,
                                     .black_elo = *black_elo});
    }
    return rows;
}

}  // namespace

// Live summaries of recently asked hashes, valid for one retired set. The
// capacity bounds the memory (about a megabyte); a full cache is emptied
// rather than evicting entry by entry, since a navigation session re-asks the same
// handful of positions.
struct position_postings::live_summary_cache
{
    static constexpr std::size_t capacity = 16384;

    std::mutex mutex;
    std::uint64_t epoch {};
    gtl::flat_hash_map<std::uint64_t, std::optional<position_postings_summary>> entries;
};

position_postings::position_postings(std::filesystem::path path, std::size_t spill_threshold)
    : path_ {std::move(path)}
    , spill_threshold_ {spill_threshold}
{
}

position_postings::~position_postings()
{
    std::error_code ignored;
    for (auto const& spill_path : spill_paths_) {
        std::filesystem::remove(spill_path, ignored);
        ignored.clear();
    }
}

position_postings::position_postings(position_postings&& other) noexcept = default;

auto position_postings::operator=(position_postings&& other) noexcept -> position_postings&
{
    if (this != &other) {
        std::error_code ignored;
        for (auto const& spill_path : spill_paths_) {
            std::filesystem::remove(spill_path, ignored);
            ignored.clear();
        }
        path_ = std::move(other.path_);
        spill_threshold_ = other.spill_threshold_;
        records_ = std::move(other.records_);
        game_metadata_ = std::move(other.game_metadata_);
        spill_paths_ = std::move(other.spill_paths_);
        indexed_game_count_ = other.indexed_game_count_;
        retired_count_ = other.retired_count_;
        retired_epoch_ = other.retired_epoch_;
        live_summaries_ = std::move(other.live_summaries_);
        metrics_ = other.metrics_;
        is_open_ = other.is_open_;
        metadata_ = std::move(other.metadata_);
        sparse_directory_ = std::move(other.sparse_directory_);
        metadata_offset_ = other.metadata_offset_;
        directory_offset_ = other.directory_offset_;
        directory_byte_length_ = other.directory_byte_length_;
        sparse_offset_ = other.sparse_offset_;
        distinct_hash_count_ = other.distinct_hash_count_;
        occurrence_count_ = other.occurrence_count_;
    }
    return *this;
}

auto position_postings::build(game_store const& store,
                              std::filesystem::path path,
                              std::size_t const spill_threshold,
                              position_postings_build_metrics* const metrics) -> result<void>
{
    auto postings = position_postings {std::move(path), spill_threshold};
    auto const game_count = store.count_games();
    if (!game_count || *game_count < 0) {
        return tl::unexpected {error_code::io_failure};
    }
    postings.indexed_game_count_ = static_cast<std::uint64_t>(*game_count);
    postings.metrics_.game_count = postings.indexed_game_count_;
    auto replayed_game_count = std::uint64_t {0};
    auto const replay_started = std::chrono::steady_clock::now();
    auto const replay_result = store.for_each_replay_game(
        [&postings, &replayed_game_count](replay_game_record const& game) -> result<void>
        {
            ++replayed_game_count;
            auto const rows = replay_rows(game);
            if (!rows) {
                return tl::unexpected {rows.error()};
            }
            return postings.append(*rows);
        });
    if (!replay_result) {
        return tl::unexpected {replay_result.error()};
    }
    if (replayed_game_count != postings.indexed_game_count_) {
        return tl::unexpected {error_code::io_failure};
    }
    auto const replay_with_spills =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - replay_started);
    postings.metrics_.replay_elapsed = replay_with_spills - postings.metrics_.spill_elapsed;
    auto finalized = postings.finalize();
    if (!finalized) {
        return finalized;
    }
    if (auto const log = spdlog::get("motif.db"); log != nullptr) {
        log->info("position_postings build games {} occurrences {} hashes {} spills {} replay_ms {} spill_ms {} merge_ms {} "
                  "metadata_ms {} directory_ms {} write_ms {} posting_bytes {} metadata_bytes {} directory_bytes {} "
                  "sparse_bytes {} artifact_bytes {}",
                  postings.metrics_.game_count,
                  postings.metrics_.occurrence_count,
                  postings.metrics_.distinct_hash_count,
                  postings.metrics_.spill_run_count,
                  postings.metrics_.replay_elapsed.count(),
                  postings.metrics_.spill_elapsed.count(),
                  postings.metrics_.merge_elapsed.count(),
                  postings.metrics_.metadata_write_elapsed.count(),
                  postings.metrics_.directory_write_elapsed.count(),
                  postings.metrics_.final_write_elapsed.count(),
                  postings.metrics_.posting_bytes,
                  postings.metrics_.metadata_bytes,
                  postings.metrics_.directory_bytes,
                  postings.metrics_.sparse_directory_bytes,
                  postings.metrics_.final_artifact_bytes);
    }
    if (metrics != nullptr) {
        *metrics = postings.metrics_;
    }
    return {};
}

auto position_postings::append(std::span<position_row const> rows) -> result<void>
{
    if (spill_threshold_ == 0U) {
        return tl::unexpected {error_code::invalid_argument};
    }
    // Geometric growth up to the spill threshold. An exact-size reserve here would
    // reallocate and copy the whole buffer on every game (quadratic), and each fresh
    // multi-megabyte block is a new mmap whose pages fault in one by one until glibc's
    // dynamic mmap threshold adapts -- a ~13 s kernel-time penalty on the first build
    // in a process.
    if (auto const needed = records_.size() + rows.size(); needed > records_.capacity()) {
        records_.reserve(std::min(std::max(needed, records_.capacity() * 2U), spill_threshold_));
    }
    for (auto const& row : rows) {
        if (row.game_id.value == 0U) {
            return tl::unexpected {error_code::invalid_argument};
        }
        if (row.result < -1 || row.result > 1) {
            return tl::unexpected {error_code::invalid_argument};
        }
        auto& metadata = game_metadata_[row.game_id.value];
        if (metadata.is_set
            && (metadata.result != row.result || metadata.white_elo != row.white_elo || metadata.black_elo != row.black_elo))
        {
            return tl::unexpected {error_code::invalid_argument};
        }
        metadata = {.result = row.result, .white_elo = row.white_elo, .black_elo = row.black_elo, .is_set = true};
        records_.push_back(record {.hash = row.zobrist_hash, .game_key = row.game_id, .ply = row.ply});
        ++metrics_.input_occurrence_count;
        if (records_.size() >= spill_threshold_) {
            if (auto const spill = spill_current_buffer(); !spill) {
                return spill;
            }
        }
    }
    indexed_game_count_ = game_metadata_.size();
    metrics_.game_count = indexed_game_count_;
    return {};
}

auto position_postings::spill_current_buffer() -> result<void>
{
    if (records_.empty()) {
        return {};
    }
    auto const started = std::chrono::steady_clock::now();
    std::ranges::sort(records_);
    auto const spill_path = std::filesystem::path {path_.string() + ".spill" + std::to_string(spill_paths_.size())};
    auto remove_partial_spill = [&spill_path]() -> void
    {
        std::error_code ignored;
        std::filesystem::remove(spill_path, ignored);
    };
    std::ofstream output {spill_path, std::ios::binary | std::ios::trunc};
    if (!output || !write_little_endian(output, static_cast<std::uint64_t>(records_.size()))) {
        remove_partial_spill();
        return tl::unexpected {error_code::io_failure};
    }
    auto buffer = std::array<char, spill_write_buffer_size> {};
    auto buffer_size = std::size_t {0};
    for (auto const& item : records_) {
        if (buffer_size + spill_record_size > buffer.size()) {
            output.write(buffer.data(), static_cast<std::streamsize>(buffer_size));
            if (!output) {
                remove_partial_spill();
                return tl::unexpected {error_code::io_failure};
            }
            buffer_size = 0U;
        }
        auto encoded = std::array<char, spill_record_size> {};
        auto offset = std::size_t {0};
        write_little_endian(encoded, offset, item.hash.value);
        write_little_endian(encoded, offset, item.game_key.value);
        write_little_endian(encoded, offset, item.ply);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-bounds-pointer-arithmetic) -- buffer_size advances by fixed encoded record sizes.
        std::ranges::copy(encoded, buffer.begin() + static_cast<std::ptrdiff_t>(buffer_size));
        buffer_size += encoded.size();
    }
    if (buffer_size > 0U) {
        output.write(buffer.data(), static_cast<std::streamsize>(buffer_size));
        if (!output) {
            remove_partial_spill();
            return tl::unexpected {error_code::io_failure};
        }
    }
    output.close();
    if (!output) {
        remove_partial_spill();
        return tl::unexpected {error_code::io_failure};
    }
    metrics_.spill_bytes += sizeof(std::uint64_t) + (records_.size() * spill_record_size);
    spill_paths_.push_back(spill_path);
    ++metrics_.spill_run_count;
    records_.clear();
    metrics_.spill_elapsed += std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started);
    return {};
}

auto position_postings::finalize() -> result<void>
{
    if (spill_threshold_ == 0U) {
        return tl::unexpected {error_code::invalid_argument};
    }
    if (auto const spill = spill_current_buffer(); !spill) {
        return spill;
    }
    return merge_runs();
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- streaming merge validates every input and output boundary.
auto position_postings::merge_runs() -> result<void>
{
    auto const merge_started = std::chrono::steady_clock::now();

    // Declared before the writer, so the spill runs outlive every handle that reads them. The guard removes the
    // owned spill runs on every exit; the writer removes its own staging files and never touches path_ itself:
    // the final artifact only replaces path_ via the rename in finish(), after every write has succeeded.
    auto cleanup_guard = temp_artifact_guard {spill_paths_};

    struct cursor
    {
        std::ifstream input;
        std::uint64_t remaining {};
        record current {};
        std::array<char, spill_read_buffer_size> buffer {};
        std::size_t buffer_offset {};
        std::size_t buffer_size {};
    };

    auto const& game_metadata_table = game_metadata_;
    // A run holds exactly the record count its header promised, so a read that falls short of it (EOF included)
    // or a record naming an unknown game is a damaged run, never a clean end: false only when the run is drained.
    auto advance = [&game_metadata_table](cursor& item) -> result<bool>
    {
        if (item.remaining == 0U) {
            return false;
        }
        if (item.buffer_offset == item.buffer_size) {
            auto const records_to_read = std::min(item.remaining, static_cast<std::uint64_t>(spill_read_buffer_size / spill_record_size));
            auto const bytes_to_read = static_cast<std::streamsize>(records_to_read * spill_record_size);
            item.input.read(item.buffer.data(), bytes_to_read);
            if (!item.input) {
                item.remaining = 0U;
                return tl::unexpected {error_code::io_failure};
            }
            item.buffer_offset = 0U;
            item.buffer_size = static_cast<std::size_t>(bytes_to_read);
        }
        auto const encoded = std::span {item.buffer}.subspan(item.buffer_offset, spill_record_size);
        item.buffer_offset += spill_record_size;
        auto offset = std::size_t {0};
        read_little_endian(encoded, offset, item.current.hash.value);
        read_little_endian(encoded, offset, item.current.game_key.value);
        read_little_endian(encoded, offset, item.current.ply);
        auto const metadata = game_metadata_table.find(item.current.game_key.value);
        if (item.current.game_key.value == 0U || metadata == game_metadata_table.end() || !metadata->second.is_set) {
            item.remaining = 0U;
            return tl::unexpected {error_code::io_failure};
        }
        --item.remaining;
        return true;
    };

    std::vector<cursor> cursors;
    cursors.reserve(spill_paths_.size());
    for (auto const& spill_path : spill_paths_) {
        cursor item {.input = std::ifstream {spill_path, std::ios::binary}};
        if (!item.input || !read_little_endian(item.input, item.remaining)) {
            return tl::unexpected {error_code::io_failure};
        }
        cursors.push_back(std::move(item));
    }

    auto compare = [&cursors](std::size_t left, std::size_t right) -> bool { return cursors[right].current < cursors[left].current; };
    std::vector<std::size_t> heap;
    for (std::size_t index = 0; index < cursors.size(); ++index) {
        auto const more = advance(cursors[index]);
        if (!more) {
            return tl::unexpected {more.error()};
        }
        if (*more) {
            heap.push_back(index);
        }
    }
    std::ranges::make_heap(heap, compare);

    auto out = artifact_writer {path_, metrics_};
    if (!out.open()) {
        return tl::unexpected {error_code::io_failure};
    }

    // The group being accumulated: all plies of one game at one hash.
    auto have_group = false;
    auto group_hash = zobrist_hash {};
    auto group_game = game_id {};
    std::vector<std::uint16_t> group_plies;
    auto flush_group = [&]() -> bool
    {
        if (!have_group) {
            return true;
        }
        auto const written = out.add_group(group_hash, group_game, group_plies);
        have_group = false;
        group_plies.clear();
        return written;
    };

    auto previous = record {};
    auto have_previous = false;
    while (!heap.empty()) {
        std::ranges::pop_heap(heap, compare);
        auto const index = heap.back();
        heap.pop_back();
        auto const current = cursors[index].current;
        if (!have_previous || current != previous) {
            if (have_group && (current.hash != group_hash || current.game_key != group_game) && !flush_group()) {
                return tl::unexpected {error_code::io_failure};
            }
            if (!have_group) {
                have_group = true;
                group_hash = current.hash;
                group_game = current.game_key;
            }
            group_plies.push_back(current.ply);
            previous = current;
            have_previous = true;
        }
        auto const more = advance(cursors[index]);
        if (!more) {
            return tl::unexpected {more.error()};
        }
        if (*more) {
            heap.push_back(index);
            std::ranges::push_heap(heap, compare);
        }
    }
    if (!flush_group() || !out.close_postings()) {
        return tl::unexpected {error_code::io_failure};
    }

    // Every merged occurrence and posting block is now written. Close all run
    // readers and remove consumed spill files before assembling the rest of
    // the artifact so peak temporary storage is spills+dirspool, not
    // spills+dirspool+final.
    cursors.clear();
    std::error_code remove_error;
    for (auto const& spill_path : spill_paths_) {
        std::filesystem::remove(spill_path, remove_error);
        if (remove_error) {
            return tl::unexpected {error_code::io_failure};
        }
    }
    spill_paths_.clear();

    out.begin_metadata();
    std::vector<std::pair<std::uint32_t, game_metadata>> sorted_metadata {game_metadata_.begin(), game_metadata_.end()};
    std::ranges::sort(sorted_metadata, {}, [](auto const& item) -> std::uint32_t { return item.first; });
    for (auto const& [game_id_key, metadata] : sorted_metadata) {
        if (!out.write_metadata_row(game_id {game_id_key}, metadata.result, metadata.white_elo, metadata.black_elo)) {
            return tl::unexpected {error_code::io_failure};
        }
    }
    if (auto const finished = out.finish(indexed_game_count_, sorted_metadata.size()); !finished) {
        return finished;
    }
    metrics_.merge_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(out.directory_write_started() - merge_started);
    // All spill runs, the completed posting section, and the directory spool
    // coexisted immediately before consumed spills were removed.
    metrics_.peak_temp_bytes = metrics_.spill_bytes + fixed_header_size + metrics_.posting_bytes + metrics_.directory_bytes;
    return {};
    // cleanup_guard removes the now-consumed spill runs here (the writer already removed its staging files).
}

auto position_postings::replay_rows(replay_game_record const& record) -> result<std::vector<position_row>>
{
    return replay_rows_impl<false>(record.id, record.result, record.white_elo, record.black_elo, record.moves);
}

auto position_postings::replay_rows(game_id const document, game const& source) -> result<std::vector<position_row>>
{
    return replay_rows_impl<true>(document, source.result, source.white.elo, source.black.elo, source.moves);
}

auto position_postings::document_id_bounds() const noexcept -> std::optional<document_bounds>
{
    if (!is_open_ || metadata_.empty()) {
        return std::nullopt;
    }
    return document_bounds {.first = metadata_.front().id, .last = metadata_.back().id};
}

auto position_postings::has_document(game_id const game) const noexcept -> bool
{
    return std::ranges::binary_search(metadata_, game, {}, [](auto const& record) -> game_id { return record.id; });
}

auto position_postings::prepare_merge(std::span<position_postings const* const> const sources) -> result<position_postings_merge_plan>
{
    if (sources.empty()) {
        return tl::unexpected {error {error_code::invalid_argument, "a merge needs at least one source"}};
    }
    auto total_documents = std::size_t {0};
    for (auto const* const reader : sources) {
        if (reader == nullptr || !reader->is_open_) {
            return tl::unexpected {error {error_code::invalid_argument, "a merge source is missing or not open"}};
        }
        total_documents += reader->metadata_.size();
    }
    auto plan = position_postings_merge_plan {};
    plan.sources_.reserve(sources.size());
    plan.live_.reserve(total_documents);
    for (auto const* const reader : sources) {
        auto source = position_postings_merge_plan::source {.path = reader->path_,
                                                            .sparse_directory = reader->sparse_directory_,
                                                            .posting_end = reader->metadata_offset_,
                                                            .occurrence_count = reader->occurrence_count_,
                                                            .distinct_hash_count = reader->distinct_hash_count_,
                                                            .live_ids = {},
                                                            .retired_ids = {}};
        auto const already_merged = plan.live_.size();
        for (auto const& record : reader->metadata_) {
            if (record.retired) {
                source.retired_ids.push_back(record.id);
                continue;
            }
            source.live_ids.push_back(record.id);
            plan.live_.push_back(position_metadata_after_image {.id = record.id,
                                                                .content_revision = 1,
                                                                .result = record.result,
                                                                .white_elo = record.white_elo,
                                                                .black_elo = record.black_elo,
                                                                .retired = false});
        }
        std::ranges::inplace_merge(plan.live_.begin(),
                                   plan.live_.begin() + static_cast<std::ptrdiff_t>(already_merged),
                                   plan.live_.end(),
                                   {},
                                   &position_metadata_after_image::id);
        plan.sources_.push_back(std::move(source));
    }
    for (std::size_t index = 1; index < plan.live_.size(); ++index) {
        if (plan.live_[index - 1U].id == plan.live_[index].id) {
            return tl::unexpected {error {error_code::duplicate, "a game is live in more than one merge source"}};
        }
    }
    for (auto const& source : plan.sources_) {
        for (auto const retired : source.retired_ids) {
            if (std::ranges::binary_search(plan.live_, retired, {}, &position_metadata_after_image::id)) {
                return tl::unexpected {error {error_code::duplicate, "a live game names a retired document of another merge source"}};
            }
        }
    }
    return plan;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- k-way merge of validated posting streams, one hash at a time.
auto position_postings::merge(position_postings_merge_plan const& plan,
                              std::filesystem::path path,
                              position_postings_build_metrics* const metrics) -> result<void>
{
    auto const started = std::chrono::steady_clock::now();
    if (plan.sources_.empty()) {
        return tl::unexpected {error {error_code::invalid_argument, "a merge needs at least one source"}};
    }
    for (auto const& source : plan.sources_) {
        std::error_code same_error;
        if (path.lexically_normal() == source.path.lexically_normal() || std::filesystem::equivalent(path, source.path, same_error)) {
            return tl::unexpected {error {error_code::invalid_argument, "a merge cannot overwrite one of its sources"}};
        }
    }

    auto local_metrics = position_postings_build_metrics {};
    local_metrics.game_count = plan.live_.size();
    auto out = artifact_writer {std::move(path), local_metrics};

    std::vector<merge_source> sources;
    sources.reserve(plan.sources_.size());
    for (auto const& source : plan.sources_) {
        sources.emplace_back(merge_source_layout {.path = &source.path,
                                                  .sparse_directory = source.sparse_directory,
                                                  .posting_end = source.posting_end,
                                                  .occurrence_count = source.occurrence_count,
                                                  .distinct_hash_count = source.distinct_hash_count,
                                                  .live_ids = source.live_ids,
                                                  .retired_ids = source.retired_ids});
    }
    for (auto& source : sources) {
        if (auto const opened = source.open(); !opened) {
            return tl::unexpected {opened.error()};
        }
    }
    if (!out.open()) {
        return tl::unexpected {error_code::io_failure};
    }

    struct active_source
    {
        std::size_t index {};
        bool has_group {false};
    };

    std::vector<active_source> active;
    active.reserve(sources.size());
    for (;;) {
        auto next_hash = std::optional<zobrist_hash> {};
        for (auto const& source : sources) {
            if (source.has_hash() && (!next_hash || source.hash() < *next_hash)) {
                next_hash = source.hash();
            }
        }
        if (!next_hash) {
            break;
        }
        active.clear();
        for (std::size_t index = 0; index < sources.size(); ++index) {
            if (sources[index].has_hash() && sources[index].hash() == *next_hash) {
                auto& source = sources[index];
                if (auto const begun = source.begin_block(); !begun) {
                    return tl::unexpected {begun.error()};
                }
                auto const first = source.next_live_group();
                if (!first) {
                    return tl::unexpected {first.error()};
                }
                active.push_back(active_source {.index = index, .has_group = *first});
            }
        }
        // Live ids are disjoint across sources, so the smallest current id is unique and the groups come out
        // in ascending game order whichever source order the plan has.
        for (;;) {
            active_source* lowest = nullptr;
            for (auto& item : active) {
                if (item.has_group && (lowest == nullptr || sources[item.index].id() < sources[lowest->index].id())) {
                    lowest = &item;
                }
            }
            if (lowest == nullptr) {
                break;
            }
            auto& source = sources[lowest->index];
            if (!out.add_group(*next_hash, source.id(), source.plies())) {
                return tl::unexpected {error_code::io_failure};
            }
            auto const more = source.next_live_group();
            if (!more) {
                return tl::unexpected {more.error()};
            }
            lowest->has_group = *more;
        }
        for (auto const& item : active) {
            if (auto const finished = sources[item.index].finish_hash(); !finished) {
                return tl::unexpected {finished.error()};
            }
        }
    }
    if (!out.close_postings()) {
        return tl::unexpected {error_code::io_failure};
    }
    out.begin_metadata();
    for (auto const& image : plan.live_) {
        if (!out.write_metadata_row(image.id, image.result, image.white_elo, image.black_elo)) {
            return tl::unexpected {error_code::io_failure};
        }
    }
    if (auto const finished = out.finish(plan.live_.size(), plan.live_.size()); !finished) {
        return finished;
    }
    for (auto const& source : sources) {
        local_metrics.input_occurrence_count += source.input_occurrences();
    }
    local_metrics.merge_elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(out.directory_write_started() - started);
    if (auto const log = spdlog::get("motif.db"); log != nullptr) {
        log->info("position_postings merge sources {} games {} input_occurrences {} occurrences {} hashes {} merge_ms {} metadata_ms {} "
                  "directory_ms {} write_ms {} posting_bytes {} metadata_bytes {} directory_bytes {} sparse_bytes {} artifact_bytes {}",
                  plan.sources_.size(),
                  local_metrics.game_count,
                  local_metrics.input_occurrence_count,
                  local_metrics.occurrence_count,
                  local_metrics.distinct_hash_count,
                  local_metrics.merge_elapsed.count(),
                  local_metrics.metadata_write_elapsed.count(),
                  local_metrics.directory_write_elapsed.count(),
                  local_metrics.final_write_elapsed.count(),
                  local_metrics.posting_bytes,
                  local_metrics.metadata_bytes,
                  local_metrics.directory_bytes,
                  local_metrics.sparse_directory_bytes,
                  local_metrics.final_artifact_bytes);
    }
    if (metrics != nullptr) {
        *metrics = local_metrics;
    }
    return {};
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity) -- open() validates every section boundary before trusting any count.
auto position_postings::open() -> result<void>
{
    is_open_ = false;
    metadata_.clear();
    retired_count_ = 0;
    ++retired_epoch_;
    live_summaries_ = std::make_unique<live_summary_cache>();
    sparse_directory_.clear();

    std::ifstream input {path_, std::ios::binary};
    auto file_magic = std::array<char, magic.size()> {};
    std::uint32_t version {};
    std::uint32_t header_size {};
    std::uint64_t metadata_count {};
    std::uint64_t sparse_count {};
    std::error_code size_error;
    auto const raw_file_size = std::filesystem::file_size(path_, size_error);
    if (size_error || !input) {
        return tl::unexpected {error_code::io_failure};
    }
    if (raw_file_size > std::numeric_limits<std::uint64_t>::max()) {
        return tl::unexpected {error_code::schema_mismatch};
    }
    auto const file_size = static_cast<std::uint64_t>(raw_file_size);
    if (file_size < fixed_header_size || !input.read(file_magic.data(), static_cast<std::streamsize>(file_magic.size()))
        || file_magic != magic || !read_little_endian(input, version) || !read_little_endian(input, header_size)
        || version != format_version || header_size != fixed_header_size || !read_little_endian(input, indexed_game_count_)
        || !read_little_endian(input, occurrence_count_) || !read_little_endian(input, distinct_hash_count_)
        || !read_little_endian(input, metadata_offset_) || !read_little_endian(input, metadata_count)
        || !read_little_endian(input, directory_offset_) || !read_little_endian(input, directory_byte_length_)
        || !read_little_endian(input, sparse_offset_) || !read_little_endian(input, sparse_count))
    {
        return tl::unexpected {error_code::schema_mismatch};
    }

    // Section contiguity: posting blocks in [fixed_header_size, metadata_offset_),
    // metadata in [metadata_offset_, directory_offset_), directory blocks in
    // [directory_offset_, sparse_offset_), sparse directory in [sparse_offset_, file_size).
    auto metadata_bytes = std::uint64_t {};
    auto metadata_end = std::uint64_t {};
    auto directory_end = std::uint64_t {};
    auto sparse_bytes = std::uint64_t {};
    auto sparse_end = std::uint64_t {};
    if (metadata_count != indexed_game_count_ || metadata_count > std::numeric_limits<std::size_t>::max()
        || sparse_count > std::numeric_limits<std::size_t>::max() || metadata_offset_ < fixed_header_size
        || !checked_multiply(metadata_count, metadata_record_size, metadata_bytes)
        || !checked_add(metadata_offset_, metadata_bytes, metadata_end) || metadata_end != directory_offset_
        || !checked_add(directory_offset_, directory_byte_length_, directory_end) || directory_end != sparse_offset_
        || !checked_multiply(sparse_count, sparse_record_size, sparse_bytes) || !checked_add(sparse_offset_, sparse_bytes, sparse_end)
        || sparse_end != file_size || !representable_stream_offset(metadata_offset_) || !representable_stream_offset(sparse_offset_))
    {
        return tl::unexpected {error_code::schema_mismatch};
    }

    metadata_.reserve(metadata_count);
    auto have_previous_game_id = false;
    auto previous_game_id = game_id {};
    input.seekg(static_cast<std::streamoff>(metadata_offset_));
    if (!input) {
        return tl::unexpected {error_code::io_failure};
    }
    for (std::uint64_t index = 0; index < metadata_count; ++index) {
        std::uint32_t raw_game_id {};
        std::uint8_t encoded_result {};
        std::uint8_t flags {};
        std::uint16_t white_elo_bits {};
        std::uint16_t black_elo_bits {};
        if (!read_little_endian(input, raw_game_id) || !read_little_endian(input, encoded_result) || !read_little_endian(input, flags)
            || !read_little_endian(input, white_elo_bits) || !read_little_endian(input, black_elo_bits) || raw_game_id == 0U
            || encoded_result > result_white_win || (flags & static_cast<std::uint8_t>(~metadata_flag_mask)) != 0U)
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto const current_id = game_id {raw_game_id};
        if (have_previous_game_id && previous_game_id >= current_id) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        metadata_.push_back(metadata_record {
            .id = current_id,
            .result = decode_result(encoded_result),
            .white_elo = (flags & metadata_flag_white_elo) != 0U ? std::optional<std::int16_t> {static_cast<std::int16_t>(white_elo_bits)}
                                                                 : std::optional<std::int16_t> {},
            .black_elo = (flags & metadata_flag_black_elo) != 0U ? std::optional<std::int16_t> {static_cast<std::int16_t>(black_elo_bits)}
                                                                 : std::optional<std::int16_t> {}});
        previous_game_id = current_id;
        have_previous_game_id = true;
    }

    sparse_directory_.reserve(sparse_count);
    auto have_previous_hash = false;
    auto previous_hash = zobrist_hash {};
    auto expected_block_offset = directory_offset_;
    auto total_sparse_entries = std::uint64_t {0};
    input.seekg(static_cast<std::streamoff>(sparse_offset_));
    if (!input) {
        return tl::unexpected {error_code::io_failure};
    }
    for (std::uint64_t index = 0; index < sparse_count; ++index) {
        std::uint64_t first_hash {};
        std::uint64_t block_offset {};
        std::uint32_t block_byte_length {};
        std::uint16_t entry_count {};
        if (!read_little_endian(input, first_hash) || !read_little_endian(input, block_offset)
            || !read_little_endian(input, block_byte_length) || !read_little_endian(input, entry_count) || block_byte_length == 0U
            || block_byte_length > max_directory_block_size || entry_count == 0U
            || entry_count > static_cast<std::uint16_t>(max_directory_block_entries) || block_offset != expected_block_offset
            || !representable_stream_offset(block_offset))
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        auto const hash = zobrist_hash {first_hash};
        if (have_previous_hash && previous_hash >= hash) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        sparse_directory_.push_back(sparse_entry {
            .first_hash = hash, .block_offset = block_offset, .block_byte_length = block_byte_length, .entry_count = entry_count});
        if (!checked_add(expected_block_offset, block_byte_length, expected_block_offset)
            || !checked_add(total_sparse_entries, entry_count, total_sparse_entries))
        {
            return tl::unexpected {error_code::schema_mismatch};
        }
        previous_hash = hash;
        have_previous_hash = true;
    }
    if (expected_block_offset != sparse_offset_ || total_sparse_entries != distinct_hash_count_) {
        return tl::unexpected {error_code::schema_mismatch};
    }

    auto expected_posting_offset = fixed_header_size;
    auto have_previous_directory_hash = false;
    auto previous_directory_hash = zobrist_hash {};
    auto total_occurrences = std::uint64_t {0};
    for (auto const& sparse : sparse_directory_) {
        std::vector<char> block(sparse.block_byte_length);
        input.clear();
        input.seekg(static_cast<std::streamoff>(sparse.block_offset));
        if (!input || !input.read(block.data(), static_cast<std::streamsize>(block.size()))) {
            return tl::unexpected {error_code::io_failure};
        }
        auto entries = decode_directory_block(block);
        if (!entries) {
            return tl::unexpected {entries.error()};
        }
        if (entries->size() != sparse.entry_count || entries->front().hash != sparse.first_hash) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        for (auto const& entry : *entries) {
            if ((have_previous_directory_hash && previous_directory_hash >= entry.hash) || entry.posting_offset != expected_posting_offset)
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            if (!representable_stream_offset(entry.posting_offset)
                || !checked_add(expected_posting_offset, entry.posting_byte_length, expected_posting_offset)
                || !checked_add(total_occurrences, entry.occurrence_count, total_occurrences))
            {
                return tl::unexpected {error_code::schema_mismatch};
            }
            previous_directory_hash = entry.hash;
            have_previous_directory_hash = true;
        }
    }
    if (expected_posting_offset != metadata_offset_ || total_occurrences != occurrence_count_) {
        return tl::unexpected {error_code::schema_mismatch};
    }

    is_open_ = true;
    return {};
}

auto position_postings::indexed_game_count() const noexcept -> std::uint64_t
{
    // retired_count_ only ever counts distinct documents of metadata_, so it
    // never exceeds the artifact's document count.
    return indexed_game_count_ - retired_count_;
}

auto position_postings::probe_retired(std::vector<metadata_record> const& table,
                                      std::vector<metadata_record>::const_iterator& cursor,
                                      game_id const game_key) noexcept -> bool
{
    auto const end = table.cend();
    if (cursor != end && cursor->id < game_key) {
        // Ids arrive ascending and usually close together, so gallop from the last position instead of searching
        // the whole remainder: the cost follows the distance travelled, and the table is read front to back.
        auto low = cursor;
        auto high = end;
        for (auto step = std::ptrdiff_t {1}; end - low > step; step *= 2) {
            if (!(low[step].id < game_key)) {
                high = low + step;
                break;
            }
            low += step;
        }
        cursor = std::ranges::lower_bound(low + 1, high, game_key, {}, [](auto const& record) -> game_id { return record.id; });
    }
    return cursor != end && cursor->id == game_key && cursor->retired;
}

namespace
{

// Finds the sparse block whose range could contain hash: the last block with
// first_hash <= hash.
auto find_sparse_block(std::span<position_postings::sparse_entry const> const sparse_directory, zobrist_hash const hash)
    -> std::optional<position_postings::sparse_entry>
{
    auto const iterator =
        std::ranges::upper_bound(sparse_directory, hash, {}, [](auto const& entry) -> zobrist_hash { return entry.first_hash; });
    if (iterator == sparse_directory.begin()) {
        return std::nullopt;
    }
    return *std::ranges::prev(iterator);
}

}  // namespace

// A sequential directory, retired-id and postings walk propagates errors at each step.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto position_postings::for_each_summary(std::function<result<void>(zobrist_hash, position_postings_summary const&)> const& visitor) const
    -> result<void>
{
    if (!is_open_) {
        return tl::unexpected {error_code::invalid_argument};
    }
    std::ifstream input {path_, std::ios::binary};
    if (!input) {
        return tl::unexpected {error_code::io_failure};
    }
    // Retired documents need each hash's posting block: a second stream reads them front to back in
    // large chunks, and the retired ids (few, sorted) are probed in a small array instead of the table.
    std::ifstream postings;
    auto retired_ids = std::vector<game_id> {};
    if (retired_count_ != 0U) {
        postings.open(path_, std::ios::binary);
        if (!postings) {
            return tl::unexpected {error_code::io_failure};
        }
        retired_ids.reserve(static_cast<std::size_t>(retired_count_));
        for (auto const& record : metadata_) {
            if (record.retired) {
                retired_ids.push_back(record.id);
            }
        }
    }
    auto chunks = posting_chunk_reader {postings};
    for (auto const& sparse : sparse_directory_) {
        std::vector<char> block(sparse.block_byte_length);
        input.clear();
        input.seekg(static_cast<std::streamoff>(sparse.block_offset));
        if (!input || !input.read(block.data(), static_cast<std::streamsize>(block.size()))) {
            return tl::unexpected {error_code::io_failure};
        }
        auto entries = decode_directory_block(block);
        if (!entries) {
            return tl::unexpected {entries.error()};
        }
        for (auto const& entry : *entries) {
            auto summary = position_postings_summary {.occurrence_count = entry.occurrence_count,
                                                      .distinct_game_count = entry.distinct_game_count,
                                                      .min_ply = entry.min_ply,
                                                      .max_ply = entry.max_ply};
            if (retired_count_ != 0U) {
                // The directory describes the raw block; the live part needs the block itself.
                auto const bytes = chunks.block(entry.posting_offset, entry.posting_byte_length);
                if (!bytes) {
                    return tl::unexpected {bytes.error()};
                }
                auto live = decode_posting_block_live_summary(*bytes,
                                                              entry,
                                                              [&retired_ids](game_id const game_key) -> bool
                                                              { return std::ranges::binary_search(retired_ids, game_key); });
                if (!live) {
                    return tl::unexpected {live.error()};
                }
                if (live->distinct_game_count == 0U) {
                    continue;
                }
                summary = *live;
            }
            auto const visited = visitor(entry.hash, summary);
            if (!visited) {
                return tl::unexpected {visited.error()};
            }
        }
    }
    return {};
}

namespace
{

// Reads and decodes the single compressed directory block that could contain
// hash, returning the matching entry (if any).
auto find_directory_block_entry(std::filesystem::path const& path,
                                std::span<position_postings::sparse_entry const> const sparse_directory,
                                zobrist_hash const hash) -> result<std::optional<directory_block_entry>>
{
    auto const block = find_sparse_block(sparse_directory, hash);
    if (!block) {
        return std::optional<directory_block_entry> {};
    }
    std::ifstream input {path, std::ios::binary};
    if (!input) {
        return tl::unexpected {error_code::io_failure};
    }
    input.seekg(static_cast<std::streamoff>(block->block_offset));
    std::vector<char> bytes(block->block_byte_length);
    if (!input || !input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        return tl::unexpected {error_code::io_failure};
    }
    auto entries = decode_directory_block(bytes);
    if (!entries) {
        return tl::unexpected {entries.error()};
    }
    auto const iterator = std::ranges::lower_bound(*entries, hash, {}, [](auto const& entry) -> zobrist_hash { return entry.hash; });
    if (iterator == entries->end() || iterator->hash != hash) {
        return std::optional<directory_block_entry> {};
    }
    return std::optional<directory_block_entry> {*iterator};
}

}  // namespace

auto position_postings::summary(zobrist_hash const hash) const -> result<std::optional<position_postings_summary>>
{
    if (!is_open_) {
        return tl::unexpected {error_code::invalid_argument};
    }
    // With retired documents the answer needs the posting block; a remembered one skips
    // even the directory lookup.
    auto const retired = retired_count_ != 0U;
    auto* const cache = retired ? live_summaries_.get() : nullptr;
    if (cache != nullptr) {
        auto const lock = std::scoped_lock {cache->mutex};
        if (cache->epoch != retired_epoch_) {
            cache->entries.clear();
            cache->epoch = retired_epoch_;
        }
        if (auto const hit = cache->entries.find(hash.value); hit != cache->entries.end()) {
            return hit->second;
        }
    }
    auto entry_result = find_directory_block_entry(path_, sparse_directory_, hash);
    if (!entry_result) {
        return tl::unexpected {entry_result.error()};
    }
    auto entry_option = *entry_result;
    if (!entry_option.has_value()) {
        return std::optional<position_postings_summary> {};
    }
    auto const entry = *entry_option;
    if (!retired) {
        return position_postings_summary {.occurrence_count = entry.occurrence_count,
                                          .distinct_game_count = entry.distinct_game_count,
                                          .min_ply = entry.min_ply,
                                          .max_ply = entry.max_ply};
    }
    std::ifstream input {path_, std::ios::binary};
    if (!input) {
        return tl::unexpected {error_code::io_failure};
    }
    auto const bytes = read_posting_block(input, entry);
    if (!bytes) {
        return tl::unexpected {bytes.error()};
    }
    auto cursor = metadata_.cbegin();
    auto const live = decode_posting_block_live_summary(
        *bytes, entry, [this, &cursor](game_id const game_key) -> bool { return probe_retired(metadata_, cursor, game_key); });
    if (!live) {
        return tl::unexpected {live.error()};
    }
    auto const answer =
        live->distinct_game_count == 0U ? std::optional<position_postings_summary> {} : std::optional<position_postings_summary> {*live};
    if (cache != nullptr) {
        auto const lock = std::scoped_lock {cache->mutex};
        if (cache->epoch == retired_epoch_) {
            if (cache->entries.size() >= live_summary_cache::capacity) {
                cache->entries.clear();
            }
            cache->entries.insert_or_assign(hash.value, answer);
        }
    }
    return answer;
}

// Every cursor step of the ascending merge join must propagate its decode error.
// NOLINTNEXTLINE(readability-function-cognitive-complexity)
auto position_postings::edge_extrema(position_edge_scan const& scan) const -> result<std::optional<position_edge_extrema>>
{
    if (!is_open_) {
        return tl::unexpected {error_code::invalid_argument};
    }
    auto const root_entry = find_directory_block_entry(path_, sparse_directory_, scan.root);
    auto const child_entry = find_directory_block_entry(path_, sparse_directory_, scan.child);
    if (!root_entry || !child_entry) {
        return tl::unexpected {root_entry ? child_entry.error() : root_entry.error()};
    }
    auto const& root_block = *root_entry;
    auto const& child_block = *child_entry;
    if (!root_block || !child_block) {
        return std::optional<position_edge_extrema> {};
    }
    std::ifstream input {path_, std::ios::binary};
    if (!input) {
        return tl::unexpected {error_code::io_failure};
    }
    auto const root_bytes = read_posting_block(input, *root_block);
    auto const child_bytes = read_posting_block(input, *child_block);
    if (!root_bytes || !child_bytes) {
        return tl::unexpected {root_bytes ? child_bytes.error() : root_bytes.error()};
    }
    auto root_cursor = posting_group_cursor {*root_bytes, *root_block};
    auto child_cursor = posting_group_cursor {*child_bytes, *child_block};
    auto have_root = root_cursor.advance();
    auto have_child = child_cursor.advance();

    auto retired_cursor = metadata_.cbegin();
    auto found = std::optional<position_edge_extrema> {};
    auto const settled = [&scan, &found]() -> bool
    {
        // The first match settles the smallest id; a minimum ply is settled once it reaches the floor.
        return found && !scan.want_sample_max && (!scan.want_min_ply || found->min_root_ply <= scan.min_ply_floor);
    };
    // Ascending merge join on game id. Ids above the ceiling cannot reach the edge, so the
    // walk ends there; at the ceiling itself it ends after that game.
    while (have_root && *have_root && have_child && *have_child) {
        auto const root_id = root_cursor.id();
        auto const child_id = child_cursor.id();
        if (scan.sample_ceiling && (root_id > *scan.sample_ceiling || child_id > *scan.sample_ceiling)) {
            break;
        }
        if (root_id < child_id) {
            have_root = root_cursor.advance();
            continue;
        }
        if (child_id < root_id) {
            have_child = child_cursor.advance();
            continue;
        }
        if (root_id != scan.excluded && !probe_retired(metadata_, retired_cursor, root_id)) {
            auto const ply = first_edge_ply(root_cursor.plies(), child_cursor.plies(), scan.max_root_ply, scan.any_root_ply);
            if (ply) {
                if (!found) {
                    found = position_edge_extrema {.min_root_ply = *ply, .sample_min = root_id, .sample_max = root_id};
                } else {
                    found->min_root_ply = std::min(found->min_root_ply, *ply);
                    found->sample_max = root_id;
                }
                if (settled()) {
                    break;
                }
            }
        }
        if (scan.sample_ceiling && root_id >= *scan.sample_ceiling) {
            break;
        }
        have_root = root_cursor.advance();
        have_child = child_cursor.advance();
    }
    if (!have_root || !have_child) {
        return tl::unexpected {have_root ? have_child.error() : have_root.error()};
    }
    // An early exit decides what the join found, never whether the blocks are sound: the rest of
    // each block is checked like every other reader checks the whole of what it decodes.
    if (auto const root_sound = root_cursor.finish(); !root_sound) {
        return tl::unexpected {root_sound.error()};
    }
    if (auto const child_sound = child_cursor.finish(); !child_sound) {
        return tl::unexpected {child_sound.error()};
    }
    return found;
}

auto position_postings::distinct_game_ids(zobrist_hash const hash) const -> result<std::vector<game_id>>
{
    return distinct_game_ids(hash, 0U, 0U);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters) -- public pagination order matches query_position_matches(limit, offset).
auto position_postings::distinct_game_ids(zobrist_hash const hash, std::size_t const limit, std::size_t const offset) const
    -> result<std::vector<game_id>>
{
    if (!is_open_) {
        return tl::unexpected {error_code::invalid_argument};
    }
    auto entry_result = find_directory_block_entry(path_, sparse_directory_, hash);
    if (!entry_result) {
        return tl::unexpected {entry_result.error()};
    }
    auto const entry_option = *entry_result;
    if (!entry_option) {
        return std::vector<game_id> {};
    }
    auto const entry = *entry_option;
    std::ifstream input {path_, std::ios::binary};
    input.seekg(static_cast<std::streamoff>(entry.posting_offset));
    auto bytes = std::vector<char>(entry.posting_byte_length);
    if (!input || !input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        return tl::unexpected {error_code::io_failure};
    }
    // The window is taken over the LIVE distinct games while the block is decoded, so a page
    // holds at most `limit` ids however many games the block names, retired ones included.
    auto cursor = metadata_.cbegin();
    return decode_posting_block_game_window(bytes,
                                            entry,
                                            limit,
                                            offset,
                                            [this, &cursor](game_id const game_key) -> document_standing
                                            {
                                                auto const retired = probe_retired(metadata_, cursor, game_key);
                                                if (cursor == metadata_.cend() || cursor->id != game_key) {
                                                    return document_standing::unknown;
                                                }
                                                return retired ? document_standing::retired : document_standing::live;
                                            });
}

auto position_postings::first_occurrences(zobrist_hash const hash, std::span<game_id const> const requested_game_ids) const
    -> result<std::vector<position_match>>
{
    if (!is_open_) {
        return tl::unexpected {error_code::invalid_argument};
    }
    if (requested_game_ids.empty()) {
        return std::vector<position_match> {};
    }
    auto entry_result = find_directory_block_entry(path_, sparse_directory_, hash);
    if (!entry_result) {
        return tl::unexpected {entry_result.error()};
    }
    auto const& optional_entry = *entry_result;
    if (!optional_entry) {
        return std::vector<position_match> {};
    }
    auto const entry = *optional_entry;
    std::ifstream input {path_, std::ios::binary};
    input.seekg(static_cast<std::streamoff>(entry.posting_offset));
    std::vector<char> bytes(entry.posting_byte_length);
    if (!input || !input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        return tl::unexpected {error_code::io_failure};
    }
    auto decoded = decode_posting_block_first_occurrences(bytes, entry, requested_game_ids);
    if (!decoded) {
        return tl::unexpected {decoded.error()};
    }
    auto matches = std::vector<position_match> {};
    matches.reserve(decoded->size());
    for (auto const& occurrence : *decoded) {
        auto const metadata_iterator =
            std::ranges::lower_bound(metadata_, occurrence.id, {}, [](auto const& record) -> game_id { return record.id; });
        if (metadata_iterator == metadata_.end() || metadata_iterator->id != occurrence.id) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        if (metadata_iterator->retired) {
            continue;
        }
        matches.push_back(position_match {.game_id = occurrence.id,
                                          .ply = occurrence.ply,
                                          .result = metadata_iterator->result,
                                          .white_elo = metadata_iterator->white_elo,
                                          .black_elo = metadata_iterator->black_elo});
    }
    return matches;
}

auto position_postings::occurrences(zobrist_hash const hash, std::size_t const limit, std::size_t const offset) const
    -> result<std::vector<position_match>>
{
    if (!is_open_) {
        return tl::unexpected {error_code::invalid_argument};
    }
    auto entry_result = find_directory_block_entry(path_, sparse_directory_, hash);
    if (!entry_result) {
        return tl::unexpected {entry_result.error()};
    }
    auto entry_option = *entry_result;
    if (!entry_option.has_value()) {
        return std::vector<position_match> {};
    }
    auto const entry = *entry_option;
    std::ifstream input {path_, std::ios::binary};
    input.seekg(static_cast<std::streamoff>(entry.posting_offset));
    std::vector<char> bytes(entry.posting_byte_length);
    if (!input || !input.read(bytes.data(), static_cast<std::streamsize>(bytes.size()))) {
        return tl::unexpected {error_code::io_failure};
    }
    // The window is taken over the LIVE occurrences while the block is decoded, so a
    // page costs the block's bytes and at most `limit` rows, retired documents or not.
    auto cursor = metadata_.cbegin();
    auto decoded = decode_posting_block_window(bytes,
                                               entry,
                                               limit,
                                               offset,
                                               [this, &cursor](game_id const game_key) -> bool
                                               { return retired_count_ != 0U && probe_retired(metadata_, cursor, game_key); });
    if (!decoded) {
        return tl::unexpected {decoded.error()};
    }

    std::vector<position_match> matches;
    matches.reserve(decoded->size());
    for (auto const& occurrence : *decoded) {
        auto const metadata_iterator =
            std::ranges::lower_bound(metadata_, occurrence.id, {}, [](auto const& record) -> game_id { return record.id; });
        if (metadata_iterator == metadata_.end() || metadata_iterator->id != occurrence.id) {
            return tl::unexpected {error_code::schema_mismatch};
        }
        matches.push_back(position_match {.game_id = occurrence.id,
                                          .ply = occurrence.ply,
                                          .result = metadata_iterator->result,
                                          .white_elo = metadata_iterator->white_elo,
                                          .black_elo = metadata_iterator->black_elo});
    }
    return matches;
}

// ── Metadata overlay ─────────────────────────────────────────────────────────

namespace
{

auto valid_after_image(position_metadata_after_image const& image) noexcept -> bool
{
    // One content revision per game in this version; result is the 3-valued code.
    return image.id.value != 0U && image.content_revision == 1U && image.result >= -1 && image.result <= 1
        && (!image.retired || (image.result == 0 && !image.white_elo && !image.black_elo));
}

}  // namespace

auto position_postings::apply_metadata_overlay(std::span<position_metadata_after_image const> const sorted_records) -> result<void>
{
    // Validate everything first: an invalid chain must leave the baseline
    // untouched.
    auto slots = std::vector<std::size_t> {};
    slots.reserve(sorted_records.size());
    auto cursor = metadata_.begin();
    auto previous = std::optional<game_id> {};
    for (auto const& image : sorted_records) {
        if (!valid_after_image(image) || (previous && !(*previous < image.id))) {
            return tl::unexpected {error {error_code::io_failure, "metadata after-image is invalid or out of order"}};
        }
        previous = image.id;
        cursor = std::ranges::lower_bound(cursor, metadata_.end(), image.id, {}, [](auto const& record) -> game_id { return record.id; });
        if (cursor == metadata_.end() || cursor->id != image.id) {
            return tl::unexpected {error {error_code::io_failure, "metadata after-image names an unknown document"}};
        }
        if (cursor->retired && !image.retired) {
            return tl::unexpected {error {error_code::io_failure, "metadata after-image resurrects a retired document"}};
        }
        slots.push_back(static_cast<std::size_t>(cursor - metadata_.begin()));
    }
    for (std::size_t index = 0; index < sorted_records.size(); ++index) {
        auto& slot = metadata_[slots[index]];
        auto const& image = sorted_records[index];
        if (!slot.retired && image.retired) {
            ++retired_count_;
        }
        slot.result = image.result;
        slot.white_elo = image.white_elo;
        slot.black_elo = image.black_elo;
        slot.retired = image.retired;
    }
    ++retired_epoch_;
    return {};
}

auto position_postings::prepare_metadata_update(position_metadata_after_image const& image) const -> result<position_metadata_slot>
{
    if (!valid_after_image(image)) {
        return tl::unexpected {error {error_code::io_failure, "metadata after-image is invalid"}};
    }
    auto const found = std::ranges::lower_bound(metadata_, image.id, {}, [](auto const& record) -> game_id { return record.id; });
    if (found == metadata_.end() || found->id != image.id) {
        return tl::unexpected {error {error_code::not_found, "metadata after-image names an unknown document"}};
    }
    if (found->retired) {
        // A retired document is gone: it can be neither edited nor retired again.
        return tl::unexpected {image.retired ? error {error_code::io_failure, "document is already retired"}
                                             : error {error_code::not_found, "metadata after-image names a retired document"}};
    }
    return position_metadata_slot {.index = static_cast<std::size_t>(found - metadata_.begin()), .image = image};
}

void position_postings::install_metadata_update(position_metadata_slot const& slot) noexcept
{
    // prepare_metadata_update() verified the slot against this very table, which
    // nothing resizes after open(); these are scalar assignments only.
    auto& entry = metadata_[slot.index];
    entry.result = slot.image.result;
    entry.white_elo = slot.image.white_elo;
    entry.black_elo = slot.image.black_elo;
    if (slot.image.retired && !entry.retired) {
        entry.retired = true;
        ++retired_count_;
        ++retired_epoch_;
    }
}

auto position_postings::metadata_for(game_id const game) const -> std::optional<position_metadata_after_image>
{
    auto const found = std::ranges::lower_bound(metadata_, game, {}, [](auto const& record) -> game_id { return record.id; });
    if (found == metadata_.end() || found->id != game || found->retired) {
        return std::nullopt;
    }
    return position_metadata_after_image {
        .id = found->id, .content_revision = 1, .result = found->result, .white_elo = found->white_elo, .black_elo = found->black_elo};
}

void position_postings::for_each_metadata(std::function<void(position_metadata_after_image const&)> const& visitor) const
{
    for (auto const& record : metadata_) {
        if (record.retired) {
            continue;
        }
        visitor(position_metadata_after_image {
            .id = record.id, .content_revision = 1, .result = record.result, .white_elo = record.white_elo, .black_elo = record.black_elo});
    }
}

}  // namespace motif::db
