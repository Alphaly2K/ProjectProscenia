#include "proscenia/assets/binary_reader.hpp"

#include <cstring>
#include <fstream>
#include <limits>

namespace proscenia {

BinaryReader::BinaryReader(std::span<const uint8_t> data, ByteOrder order) noexcept
    : data_(data), pos_(0), order_(order) {}

Result<void> BinaryReader::seek(size_t offset) noexcept {
    if (offset > data_.size()) {
        return Result<void>::fail(ErrorCode::FormatError, "BinaryReader seek out of bounds");
    }
    pos_ = offset;
    return Result<void>::ok();
}

Result<void> BinaryReader::skip(size_t count) noexcept {
    if (count > remaining()) {
        return Result<void>::fail(ErrorCode::FormatError, "BinaryReader skip out of bounds");
    }
    pos_ += count;
    return Result<void>::ok();
}

Result<void> BinaryReader::align(size_t alignment) noexcept {
    if (alignment == 0) {
        return Result<void>::ok();
    }
    const size_t rem = pos_ % alignment;
    if (rem == 0) {
        return Result<void>::ok();
    }
    return skip(alignment - rem);
}

Result<float> BinaryReader::read_f32() noexcept {
    auto r = read_u32();
    if (!r) {
        return Result<float>::fail(r.error().code, r.error().message);
    }
    float out = 0.0f;
    const uint32_t raw = r.value();
    std::memcpy(&out, &raw, sizeof(out));
    return Result<float>::ok(out);
}

Result<double> BinaryReader::read_f64() noexcept {
    auto r = read_u64();
    if (!r) {
        return Result<double>::fail(r.error().code, r.error().message);
    }
    double out = 0.0;
    const uint64_t raw = r.value();
    std::memcpy(&out, &raw, sizeof(out));
    return Result<double>::ok(out);
}

Result<uint8_t> BinaryReader::read_u8() noexcept {
    if (remaining() < 1) {
        return Result<uint8_t>::fail(ErrorCode::FormatError, "Unexpected EOF reading u8");
    }
    return Result<uint8_t>::ok(data_[pos_++]);
}

Result<uint32_t> BinaryReader::read_u32() noexcept {
    if (remaining() < 4) {
        return Result<uint32_t>::fail(ErrorCode::FormatError, "Unexpected EOF reading u32");
    }
    const uint32_t b0 = data_[pos_];
    const uint32_t b1 = data_[pos_ + 1];
    const uint32_t b2 = data_[pos_ + 2];
    const uint32_t b3 = data_[pos_ + 3];
    pos_ += 4;
    if (order_ == ByteOrder::Little) {
        return Result<uint32_t>::ok(b0 | (b1 << 8) | (b2 << 16) | (b3 << 24));
    }
    return Result<uint32_t>::ok((b0 << 24) | (b1 << 16) | (b2 << 8) | b3);
}

Result<int32_t> BinaryReader::read_i32() noexcept {
    auto r = read_u32();
    if (!r) {
        return Result<int32_t>::fail(r.error().code, r.error().message);
    }
    return Result<int32_t>::ok(static_cast<int32_t>(r.value()));
}

Result<uint64_t> BinaryReader::read_u64() noexcept {
    if (remaining() < 8) {
        return Result<uint64_t>::fail(ErrorCode::FormatError, "Unexpected EOF reading u64");
    }
    uint64_t val = 0;
    if (order_ == ByteOrder::Little) {
        for (size_t i = 0; i < 8; ++i) {
            val |= static_cast<uint64_t>(data_[pos_ + i]) << (i * 8u);
        }
    } else {
        for (size_t i = 0; i < 8; ++i) {
            val = (val << 8u) | static_cast<uint64_t>(data_[pos_ + i]);
        }
    }
    pos_ += 8;
    return Result<uint64_t>::ok(val);
}

Result<int64_t> BinaryReader::read_i64() noexcept {
    auto r = read_u64();
    if (!r) {
        return Result<int64_t>::fail(r.error().code, r.error().message);
    }
    return Result<int64_t>::ok(static_cast<int64_t>(r.value()));
}

Result<std::span<const uint8_t>> BinaryReader::read_bytes(size_t count) noexcept {
    if (count > remaining()) {
        return Result<std::span<const uint8_t>>::fail(ErrorCode::FormatError,
                                                      "Unexpected EOF reading byte span");
    }
    auto out = data_.subspan(pos_, count);
    pos_ += count;
    return Result<std::span<const uint8_t>>::ok(out);
}

Result<std::string> BinaryReader::read_cstring(size_t max_bytes) {
    const size_t limit = remaining() < max_bytes ? remaining() : max_bytes;
    for (size_t i = 0; i < limit; ++i) {
        if (data_[pos_ + i] == 0) {
            std::string out(reinterpret_cast<const char*>(data_.data() + pos_), i);
            pos_ += i + 1;
            return Result<std::string>::ok(std::move(out));
        }
    }
    return Result<std::string>::fail(ErrorCode::FormatError, "Unterminated C string");
}

Result<std::string> BinaryReader::read_aligned_string(size_t max_bytes) {
    auto len_r = read_u32();
    if (!len_r) {
        return Result<std::string>::fail(len_r.error().code, len_r.error().message);
    }
    const uint32_t len = len_r.value();
    if (len > max_bytes) {
        return Result<std::string>::fail(ErrorCode::FormatError,
                                         "Aligned string exceeds max_bytes limit");
    }
    auto bytes_r = read_bytes(len);
    if (!bytes_r) {
        return Result<std::string>::fail(bytes_r.error().code, bytes_r.error().message);
    }
    if (auto a = align(4); !a) {
        return Result<std::string>::fail(a.error().code, a.error().message);
    }
    return Result<std::string>::ok(
        std::string(reinterpret_cast<const char*>(bytes_r.value().data()), len));
}

Result<std::vector<uint8_t>> read_file_bytes(const std::string& path_utf8, size_t max_bytes) {
    std::ifstream ifs(path_utf8, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "Failed to open file: " + path_utf8);
    }
    const auto end_pos = ifs.tellg();
    if (end_pos < 0) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "Failed to stat file size: " + path_utf8);
    }
    const uint64_t file_size = static_cast<uint64_t>(end_pos);
    if (file_size > static_cast<uint64_t>(max_bytes)) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "File exceeds read limit: " + path_utf8);
    }
    std::vector<uint8_t> buffer(static_cast<size_t>(file_size));
    ifs.seekg(0, std::ios::beg);
    if (!buffer.empty()) {
        ifs.read(reinterpret_cast<char*>(buffer.data()),
                 static_cast<std::streamsize>(buffer.size()));
        if (!ifs) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                      "Failed to read file bytes: " + path_utf8);
        }
    }
    return Result<std::vector<uint8_t>>::ok(std::move(buffer));
}

Result<std::vector<uint8_t>> read_file_prefix(const std::string& path_utf8, size_t prefix_bytes) {
    std::ifstream ifs(path_utf8, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "Failed to open file: " + path_utf8);
    }
    const auto end_pos = ifs.tellg();
    if (end_pos < 0) {
        return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                  "Failed to stat file size: " + path_utf8);
    }
    const uint64_t file_size = static_cast<uint64_t>(end_pos);
    const size_t to_read = file_size < static_cast<uint64_t>(prefix_bytes)
                               ? static_cast<size_t>(file_size)
                               : prefix_bytes;
    std::vector<uint8_t> buffer(to_read);
    ifs.seekg(0, std::ios::beg);
    if (!buffer.empty()) {
        ifs.read(reinterpret_cast<char*>(buffer.data()),
                 static_cast<std::streamsize>(buffer.size()));
        if (!ifs) {
            return Result<std::vector<uint8_t>>::fail(ErrorCode::IoError,
                                                      "Failed to read file prefix: " + path_utf8);
        }
    }
    return Result<std::vector<uint8_t>>::ok(std::move(buffer));
}

} // namespace proscenia
