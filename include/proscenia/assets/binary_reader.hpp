#pragma once

#include "proscenia/core/result.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace proscenia {

enum class ByteOrder {
    Little,
    Big,
};

// Bounds-checked cursor reader for binary asset containers.
class BinaryReader {
public:
    explicit BinaryReader(std::span<const uint8_t> data, ByteOrder order = ByteOrder::Little) noexcept;

    [[nodiscard]] size_t position() const noexcept { return pos_; }
    [[nodiscard]] size_t size() const noexcept { return data_.size(); }
    [[nodiscard]] size_t remaining() const noexcept { return data_.size() - pos_; }
    [[nodiscard]] ByteOrder byte_order() const noexcept { return order_; }

    void set_byte_order(ByteOrder order) noexcept { order_ = order; }
    [[nodiscard]] Result<void> seek(size_t offset) noexcept;
    [[nodiscard]] Result<void> skip(size_t count) noexcept;
    [[nodiscard]] Result<void> align(size_t alignment) noexcept;

    [[nodiscard]] Result<float> read_f32() noexcept;
    [[nodiscard]] Result<double> read_f64() noexcept;
    [[nodiscard]] Result<uint8_t> read_u8() noexcept;
    [[nodiscard]] Result<int32_t> read_i32() noexcept;
    [[nodiscard]] Result<uint32_t> read_u32() noexcept;
    [[nodiscard]] Result<int64_t> read_i64() noexcept;
    [[nodiscard]] Result<uint64_t> read_u64() noexcept;
    [[nodiscard]] Result<std::span<const uint8_t>> read_bytes(size_t count) noexcept;
    [[nodiscard]] Result<std::string> read_cstring(size_t max_bytes = 65536);
    [[nodiscard]] Result<std::string> read_aligned_string(size_t max_bytes = 16u * 1024u * 1024u);

private:
    std::span<const uint8_t> data_;
    size_t pos_ = 0;
    ByteOrder order_ = ByteOrder::Little;
};

[[nodiscard]] Result<std::vector<uint8_t>> read_file_bytes(const std::string& path_utf8,
                                                           size_t max_bytes = 256u * 1024u * 1024u);
// Reads up to prefix_bytes from the start of a file without rejecting larger files.
[[nodiscard]] Result<std::vector<uint8_t>> read_file_prefix(const std::string& path_utf8,
                                                            size_t prefix_bytes);

} // namespace proscenia
