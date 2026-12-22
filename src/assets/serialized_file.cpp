#include "proscenia/assets/serialized_file.hpp"

#include "proscenia/assets/binary_reader.hpp"

#include <limits>

namespace proscenia {

namespace {

constexpr uint32_t kMaxTypes = 200000u;
constexpr uint32_t kMaxObjects = 2000000u;
constexpr uint32_t kMaxExternals = 100000u;
constexpr uint32_t kMaxTreeNodes = 100000u;

Result<void> skip_type_tree_blob(BinaryReader& r, uint32_t format_version,
                                 uint32_t& out_node_count) {
    auto count_r = r.read_u32();
    if (!count_r) {
        return Result<void>::fail(count_r.error().code, count_r.error().message);
    }
    auto string_buf_r = r.read_u32();
    if (!string_buf_r) {
        return Result<void>::fail(string_buf_r.error().code, string_buf_r.error().message);
    }
    const uint32_t node_count = count_r.value();
    const uint32_t string_buf_size = string_buf_r.value();
    if (node_count > kMaxTreeNodes) {
        return Result<void>::fail(ErrorCode::FormatError, "TypeTree node count exceeds limit");
    }

    // Node layout: 24 bytes in format < 19, 32 bytes in format >= 19 (refTypeHash/meta fields).
    const size_t node_stride = format_version >= 19u ? 32u : 24u;
    const size_t total_nodes_bytes = static_cast<size_t>(node_count) * node_stride;
    if (auto s = r.skip(total_nodes_bytes); !s) {
        return s;
    }
    if (auto s = r.skip(string_buf_size); !s) {
        return s;
    }
    out_node_count = node_count;
    return Result<void>::ok();
}

Result<void> skip_type_dependencies(BinaryReader& r, uint32_t format_version, bool is_ref_type) {
    if (format_version < 21u) {
        return Result<void>::ok();
    }
    if (!is_ref_type) {
        auto dep_count_r = r.read_u32();
        if (!dep_count_r) {
            return Result<void>::fail(dep_count_r.error().code, dep_count_r.error().message);
        }
        const uint32_t dep_count = dep_count_r.value();
        if (dep_count > kMaxTypes) {
            return Result<void>::fail(ErrorCode::FormatError,
                                      "Type dependency count exceeds limit");
        }
        return r.skip(static_cast<size_t>(dep_count) * 4u);
    }
    // Reference type metadata: className, namespace, asmName C-strings.
    for (int i = 0; i < 3; ++i) {
        auto str_r = r.read_cstring();
        if (!str_r) {
            return Result<void>::fail(str_r.error().code, str_r.error().message);
        }
    }
    return Result<void>::ok();
}

Result<SerializedTypeEntry> read_type_entry(BinaryReader& r, uint32_t format_version,
                                            bool type_tree_enabled, bool is_ref_type) {
    SerializedTypeEntry entry{};

    auto class_id_r = r.read_i32();
    if (!class_id_r) {
        return Result<SerializedTypeEntry>::fail(class_id_r.error().code,
                                                 class_id_r.error().message);
    }
    entry.class_id = class_id_r.value();

    auto stripped_r = r.read_u8();
    if (!stripped_r) {
        return Result<SerializedTypeEntry>::fail(stripped_r.error().code,
                                                 stripped_r.error().message);
    }
    entry.is_stripped = stripped_r.value() != 0;

    auto script_idx_bytes = r.read_bytes(2);
    if (!script_idx_bytes) {
        return Result<SerializedTypeEntry>::fail(script_idx_bytes.error().code,
                                                 script_idx_bytes.error().message);
    }
    const auto sb = script_idx_bytes.value();
    const uint16_t raw_idx = r.byte_order() == ByteOrder::Little
                                 ? static_cast<uint16_t>(sb[0] | (sb[1] << 8u))
                                 : static_cast<uint16_t>((sb[0] << 8u) | sb[1]);
    entry.script_type_index = static_cast<int16_t>(raw_idx);

    // MonoBehaviour (class ID 114) or non-negative script_type_index carries a 16-byte script ID.
    if (entry.class_id == 114 || (is_ref_type && entry.script_type_index >= 0)) {
        if (auto s = r.skip(16); !s) {
            return Result<SerializedTypeEntry>::fail(s.error().code, s.error().message);
        }
    }
    // 16-byte old type hash.
    if (auto s = r.skip(16); !s) {
        return Result<SerializedTypeEntry>::fail(s.error().code, s.error().message);
    }

    if (type_tree_enabled) {
        entry.has_type_tree = true;
        if (auto s = skip_type_tree_blob(r, format_version, entry.type_tree_node_count); !s) {
            return Result<SerializedTypeEntry>::fail(s.error().code, s.error().message);
        }
        if (auto s = skip_type_dependencies(r, format_version, is_ref_type); !s) {
            return Result<SerializedTypeEntry>::fail(s.error().code, s.error().message);
        }
    }

    return Result<SerializedTypeEntry>::ok(entry);
}

} // namespace

Result<SerializedFile> SerializedFile::parse(std::span<const uint8_t> bytes) {
    // Public SerializedFile header starts big-endian.
    BinaryReader r(bytes, ByteOrder::Big);

    auto meta_size_r = r.read_u32();
    auto file_size_32_r = r.read_u32();
    auto version_r = r.read_u32();
    auto data_offset_32_r = r.read_u32();
    if (!meta_size_r || !file_size_32_r || !version_r || !data_offset_32_r) {
        return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                            "Truncated SerializedFile header");
    }

    SerializedFile file{};
    file.header.metadata_size = meta_size_r.value();
    file.header.format_version = version_r.value();

    if (file.header.format_version < 17u) {
        return Result<SerializedFile>::fail(
            ErrorCode::Unsupported,
            "SerializedFile format version < 17 is not supported yet: " +
                std::to_string(file.header.format_version));
    }

    if (file.header.format_version >= 22u) {
        auto endian_r = r.read_u8();
        if (!endian_r) {
            return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                                "Truncated SerializedFile v22 header");
        }
        file.header.big_endian = endian_r.value() != 0;
        if (auto s = r.skip(3); !s) {
            return Result<SerializedFile>::fail(s.error().code, s.error().message);
        }
        auto meta_size_22 = r.read_u32();
        auto file_size_64 = r.read_u64();
        auto data_offset_64 = r.read_u64();
        auto reserved_64 = r.read_u64();
        (void)reserved_64;
        if (!meta_size_22 || !file_size_64 || !data_offset_64) {
            return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                                "Truncated SerializedFile v22 extended header");
        }
        file.header.metadata_size = meta_size_22.value();
        file.header.file_size = file_size_64.value();
        file.header.data_offset = data_offset_64.value();
    } else {
        auto endian_r = r.read_u8();
        if (!endian_r) {
            return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                                "Truncated SerializedFile endianness field");
        }
        file.header.big_endian = endian_r.value() != 0;
        if (auto s = r.skip(3); !s) {
            return Result<SerializedFile>::fail(s.error().code, s.error().message);
        }
        file.header.file_size = file_size_32_r.value();
        file.header.data_offset = data_offset_32_r.value();
    }

    if (file.header.file_size > bytes.size()) {
        return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                            "SerializedFile header file_size exceeds buffer");
    }
    if (file.header.data_offset > file.header.file_size) {
        return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                            "SerializedFile data_offset exceeds file_size");
    }

    r.set_byte_order(file.header.big_endian ? ByteOrder::Big : ByteOrder::Little);

    auto ver_str_r = r.read_cstring();
    if (!ver_str_r) {
        return Result<SerializedFile>::fail(ver_str_r.error().code, ver_str_r.error().message);
    }
    auto parsed_ver = UnityVersion::parse(ver_str_r.value());
    if (!parsed_ver) {
        return Result<SerializedFile>::fail(parsed_ver.error().code, parsed_ver.error().message);
    }
    file.unity_version = parsed_ver.value();

    auto platform_r = r.read_i32();
    auto tt_enabled_r = r.read_u8();
    if (!platform_r || !tt_enabled_r) {
        return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                            "Truncated SerializedFile metadata header");
    }
    file.target_platform = platform_r.value();
    file.type_tree_enabled = tt_enabled_r.value() != 0;

    auto type_count_r = r.read_u32();
    if (!type_count_r || type_count_r.value() > kMaxTypes) {
        return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                            "Invalid SerializedFile type count");
    }
    file.types.reserve(type_count_r.value());
    for (uint32_t i = 0; i < type_count_r.value(); ++i) {
        auto type_r =
            read_type_entry(r, file.header.format_version, file.type_tree_enabled, false);
        if (!type_r) {
            return Result<SerializedFile>::fail(type_r.error().code, type_r.error().message);
        }
        file.types.push_back(type_r.value());
    }

    auto obj_count_r = r.read_u32();
    if (!obj_count_r || obj_count_r.value() > kMaxObjects) {
        return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                            "Invalid SerializedFile object count");
    }
    file.objects.reserve(obj_count_r.value());
    for (uint32_t i = 0; i < obj_count_r.value(); ++i) {
        if (auto a = r.align(4); !a) {
            return Result<SerializedFile>::fail(a.error().code, a.error().message);
        }
        auto path_id_r = r.read_i64();
        uint64_t byte_start = 0;
        if (file.header.format_version >= 22u) {
            auto bs_r = r.read_u64();
            if (!bs_r) {
                return Result<SerializedFile>::fail(bs_r.error().code, bs_r.error().message);
            }
            byte_start = bs_r.value();
        } else {
            auto bs_r = r.read_u32();
            if (!bs_r) {
                return Result<SerializedFile>::fail(bs_r.error().code, bs_r.error().message);
            }
            byte_start = bs_r.value();
        }
        auto byte_size_r = r.read_u32();
        auto type_idx_r = r.read_i32();
        if (!path_id_r || !byte_size_r || !type_idx_r) {
            return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                                "Truncated SerializedFile object entry");
        }
        SerializedObjectInfo obj{};
        obj.path_id = path_id_r.value();
        obj.byte_start = byte_start;
        obj.byte_size = byte_size_r.value();
        obj.type_index = type_idx_r.value();
        if (obj.type_index >= 0 && static_cast<size_t>(obj.type_index) < file.types.size()) {
            obj.class_id = file.types[static_cast<size_t>(obj.type_index)].class_id;
        }
        const uint64_t abs_end =
            file.header.data_offset + obj.byte_start + static_cast<uint64_t>(obj.byte_size);
        if (abs_end < file.header.data_offset || abs_end > file.header.file_size) {
            return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                                "SerializedFile object payload out of bounds");
        }
        file.objects.push_back(obj);
    }

    // Script type table (LocalSerializedObjectIdentifier: fileID i32 + aligned pathID i64).
    if (r.remaining() >= 4) {
        auto script_count_r = r.read_u32();
        if (script_count_r && script_count_r.value() <= kMaxTypes) {
            for (uint32_t i = 0; i < script_count_r.value(); ++i) {
                if (auto s = r.skip(4); !s) {
                    return Result<SerializedFile>::fail(s.error().code, s.error().message);
                }
                if (auto a = r.align(4); !a) {
                    return Result<SerializedFile>::fail(a.error().code, a.error().message);
                }
                if (auto s = r.skip(8); !s) {
                    return Result<SerializedFile>::fail(s.error().code, s.error().message);
                }
            }
        }
    }

    // External file references table.
    if (r.remaining() >= 4) {
        auto ext_count_r = r.read_u32();
        if (!ext_count_r || ext_count_r.value() > kMaxExternals) {
            return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                                "Invalid SerializedFile externals count");
        }
        file.externals.reserve(ext_count_r.value());
        for (uint32_t i = 0; i < ext_count_r.value(); ++i) {
            auto asset_name_r = r.read_cstring();
            if (!asset_name_r) {
                return Result<SerializedFile>::fail(asset_name_r.error().code,
                                                    asset_name_r.error().message);
            }
            if (auto s = r.skip(16); !s) { // GUID
                return Result<SerializedFile>::fail(s.error().code, s.error().message);
            }
            auto type_r = r.read_i32();
            auto path_name_r = r.read_cstring();
            if (!type_r || !path_name_r) {
                return Result<SerializedFile>::fail(ErrorCode::FormatError,
                                                    "Truncated SerializedFile external entry");
            }
            file.externals.push_back(
                SerializedExternalRef{asset_name_r.value(), path_name_r.value(), type_r.value()});
        }
    }

    return Result<SerializedFile>::ok(std::move(file));
}

Result<SerializedFile> SerializedFile::parse_file(const std::string& path_utf8) {
    auto bytes_r = read_file_bytes(path_utf8);
    if (!bytes_r) {
        return Result<SerializedFile>::fail(bytes_r.error().code, bytes_r.error().message);
    }
    return parse(bytes_r.value());
}

Result<std::span<const uint8_t>> SerializedFile::object_payload(
    std::span<const uint8_t> file_bytes, const SerializedObjectInfo& obj) const noexcept {
    const uint64_t start = header.data_offset + obj.byte_start;
    const uint64_t end = start + static_cast<uint64_t>(obj.byte_size);
    if (start < header.data_offset || end < start || end > file_bytes.size()) {
        return Result<std::span<const uint8_t>>::fail(
            ErrorCode::FormatError, "SerializedFile object payload range out of bounds");
    }
    return Result<std::span<const uint8_t>>::ok(
        file_bytes.subspan(static_cast<size_t>(start), obj.byte_size));
}

} // namespace proscenia
