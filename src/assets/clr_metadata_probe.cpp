#include "proscenia/assets/clr_metadata_probe.hpp"

#include "proscenia/assets/binary_reader.hpp"

#include <array>
#include <cstring>

namespace proscenia {

namespace {

struct PeSection {
    uint32_t virtual_size = 0;
    uint32_t virtual_address = 0;
    uint32_t raw_size = 0;
    uint32_t raw_pointer = 0;
};

uint16_t u16_le(std::span<const uint8_t> b, size_t off) noexcept {
    return static_cast<uint16_t>(b[off] | (static_cast<uint16_t>(b[off + 1]) << 8u));
}

uint32_t u32_le(std::span<const uint8_t> b, size_t off) noexcept {
    return static_cast<uint32_t>(b[off]) | (static_cast<uint32_t>(b[off + 1]) << 8u) |
           (static_cast<uint32_t>(b[off + 2]) << 16u) | (static_cast<uint32_t>(b[off + 3]) << 24u);
}

uint64_t u64_le(std::span<const uint8_t> b, size_t off) noexcept {
    return static_cast<uint64_t>(u32_le(b, off)) |
           (static_cast<uint64_t>(u32_le(b, off + 4)) << 32u);
}

size_t rva_to_offset(const std::vector<PeSection>& secs, uint32_t rva, size_t file_size) noexcept {
    for (const auto& s : secs) {
        const uint32_t span = s.virtual_size > s.raw_size ? s.virtual_size : s.raw_size;
        if (rva >= s.virtual_address && rva < s.virtual_address + span) {
            const uint32_t delta = rva - s.virtual_address;
            const size_t off = static_cast<size_t>(s.raw_pointer) + delta;
            return off < file_size ? off : SIZE_MAX;
        }
    }
    return SIZE_MAX;
}

std::string read_heap_string(std::span<const uint8_t> heap, uint32_t idx) {
    if (idx >= heap.size()) {
        return {};
    }
    size_t end = idx;
    while (end < heap.size() && heap[end] != 0) {
        ++end;
    }
    return std::string(reinterpret_cast<const char*>(heap.data() + idx), end - idx);
}

uint32_t read_idx(std::span<const uint8_t> b, size_t& pos, bool wide) noexcept {
    if (wide) {
        if (pos + 4 > b.size()) return 0;
        const uint32_t v = u32_le(b, pos);
        pos += 4;
        return v;
    }
    if (pos + 2 > b.size()) return 0;
    const uint32_t v = u16_le(b, pos);
    pos += 2;
    return v;
}

bool coded_wide(const std::array<uint32_t, 64>& rows, std::initializer_list<int> tables,
                uint32_t tag_bits) noexcept {
    uint32_t max_rows = 0;
    for (int t : tables) {
        if (t >= 0 && t < 64 && rows[static_cast<size_t>(t)] > max_rows) {
            max_rows = rows[static_cast<size_t>(t)];
        }
    }
    return max_rows >= (1u << (16u - tag_bits));
}

} // namespace

Result<ClrMetadataReport> probe_clr_assembly(std::span<const uint8_t> bytes) {
    if (bytes.size() < 0x40 || bytes[0] != 'M' || bytes[1] != 'Z') {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError, "Not a PE/MZ image");
    }
    const uint32_t pe_off = u32_le(bytes, 0x3C);
    if (static_cast<size_t>(pe_off) + 24u > bytes.size() || bytes[pe_off] != 'P' ||
        bytes[pe_off + 1] != 'E' || bytes[pe_off + 2] != 0 || bytes[pe_off + 3] != 0) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError, "Invalid PE signature");
    }

    const uint16_t num_secs = u16_le(bytes, pe_off + 6u);
    const uint16_t opt_size = u16_le(bytes, pe_off + 20u);
    const size_t opt_off = static_cast<size_t>(pe_off) + 24u;
    if (opt_off + opt_size > bytes.size() || opt_size < 2u) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                               "Truncated PE optional header");
    }

    const uint16_t opt_magic = u16_le(bytes, opt_off);
    const bool is_pe64 = (opt_magic == 0x20Bu);
    if (opt_magic != 0x10Bu && opt_magic != 0x20Bu) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError, "Unknown PE magic");
    }

    const size_t dd_off = opt_off + (is_pe64 ? 112u : 96u);
    const size_t dd_count_off = opt_off + (is_pe64 ? 108u : 92u);
    if (dd_count_off + 4u > opt_off + opt_size) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                               "Missing PE data directories");
    }
    const uint32_t num_dd = u32_le(bytes, dd_count_off);
    if (num_dd <= 14u || dd_off + 15u * 8u > opt_off + opt_size) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                               "Image has no CLR COM descriptor directory");
    }
    const uint32_t cli_rva = u32_le(bytes, dd_off + 14u * 8u);
    if (cli_rva == 0) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                               "Native PE image (not a CLI assembly)");
    }

    std::vector<PeSection> secs;
    secs.reserve(num_secs);
    const size_t sec_table_off = opt_off + opt_size;
    if (sec_table_off + static_cast<size_t>(num_secs) * 40u > bytes.size()) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError, "Truncated PE sections");
    }
    for (uint16_t i = 0; i < num_secs; ++i) {
        const size_t s = sec_table_off + static_cast<size_t>(i) * 40u;
        secs.push_back(PeSection{
            u32_le(bytes, s + 8u),
            u32_le(bytes, s + 12u),
            u32_le(bytes, s + 16u),
            u32_le(bytes, s + 20u),
        });
    }

    const size_t cli_off = rva_to_offset(secs, cli_rva, bytes.size());
    if (cli_off == SIZE_MAX || cli_off + 16u > bytes.size()) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError, "Invalid CLI header RVA");
    }
    const uint32_t md_rva = u32_le(bytes, cli_off + 8u);
    const uint32_t md_size = u32_le(bytes, cli_off + 12u);
    const size_t md_off = rva_to_offset(secs, md_rva, bytes.size());
    if (md_off == SIZE_MAX || md_off + md_size > bytes.size() || md_size < 16u) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                               "Invalid CLI metadata root");
    }

    auto md = bytes.subspan(md_off, md_size);
    if (u32_le(md, 0) != 0x424A5342u) { // "BSJB"
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError, "Missing BSJB signature");
    }

    const uint32_t ver_len = u32_le(md, 12u);
    if (16u + ver_len + 4u > md.size()) {
        return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                               "Truncated BSJB version string");
    }
    ClrMetadataReport report{};
    report.is_pe64 = is_pe64;
    size_t actual_ver_len = 0;
    while (actual_ver_len < ver_len && md[16u + actual_ver_len] != 0) {
        ++actual_ver_len;
    }
    report.runtime_version.assign(reinterpret_cast<const char*>(md.data() + 16u), actual_ver_len);

    size_t cur = 16u + ver_len + 2u; // skip flags
    const uint16_t stream_count = u16_le(md, cur);
    cur += 2u;

    std::span<const uint8_t> tables_stream;
    std::span<const uint8_t> strings_heap;
    for (uint16_t i = 0; i < stream_count; ++i) {
        if (cur + 8u > md.size()) {
            return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                                   "Truncated BSJB stream header");
        }
        const uint32_t s_off = u32_le(md, cur);
        const uint32_t s_sz = u32_le(md, cur + 4u);
        cur += 8u;
        size_t name_start = cur;
        while (cur < md.size() && md[cur] != 0) ++cur;
        if (cur >= md.size()) {
            return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                                   "Unterminated BSJB stream name");
        }
        std::string sname(reinterpret_cast<const char*>(md.data() + name_start), cur - name_start);
        ++cur;
        while ((cur % 4u) != 0u && cur < md.size()) ++cur;

        if (s_off + s_sz > md.size()) {
            return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                                   "BSJB stream out of bounds");
        }
        if (sname == "#~" || sname == "#-") {
            tables_stream = md.subspan(s_off, s_sz);
        } else if (sname == "#Strings") {
            strings_heap = md.subspan(s_off, s_sz);
        }
    }

    if (tables_stream.size() < 24u) {
        return Result<ClrMetadataReport>::ok(std::move(report));
    }

    const uint8_t heap_sizes = tables_stream[6];
    const bool str_wide = (heap_sizes & 0x01u) != 0;
    const bool guid_wide = (heap_sizes & 0x02u) != 0;
    const bool blob_wide = (heap_sizes & 0x04u) != 0;
    const uint64_t valid = u64_le(tables_stream, 8u);

    std::array<uint32_t, 64> rows{};
    size_t tpos = 24u;
    for (int t = 0; t < 64; ++t) {
        if ((valid >> static_cast<unsigned>(t)) & 1ULL) {
            if (tpos + 4u > tables_stream.size()) {
                return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                                       "Truncated #~ row counts");
            }
            rows[static_cast<size_t>(t)] = u32_le(tables_stream, tpos);
            tpos += 4u;
        }
    }

    report.type_def_count = rows[0x02];
    report.method_def_count = rows[0x06];

    const size_t str_sz = str_wide ? 4u : 2u;
    const size_t guid_sz = guid_wide ? 4u : 2u;
    const size_t blob_sz = blob_wide ? 4u : 2u;
    const bool res_scope_wide = coded_wide(rows, {0x00, 0x1A, 0x23, 0x01}, 2u);
    const bool type_def_or_ref_wide = coded_wide(rows, {0x02, 0x01, 0x1B}, 2u);
    const bool has_const_wide = coded_wide(rows, {0x04, 0x08, 0x17}, 2u);
    const bool has_custom_wide =
        coded_wide(rows, {0x06, 0x04, 0x01, 0x02, 0x08, 0x09, 0x0A, 0x00, 0x0E, 0x17, 0x14, 0x11,
                          0x1A, 0x1B, 0x20, 0x23, 0x26, 0x27, 0x28, 0x2A, 0x2C, 0x2B},
                   5u);
    const bool custom_type_wide = coded_wide(rows, {0x06, 0x0A}, 3u);
    const bool has_field_marshal_wide = coded_wide(rows, {0x04, 0x08}, 1u);
    const bool has_decl_sec_wide = coded_wide(rows, {0x02, 0x06, 0x20}, 2u);
    const bool member_ref_parent_wide = coded_wide(rows, {0x02, 0x01, 0x1A, 0x06, 0x1B}, 3u);
    const bool has_semantics_wide = coded_wide(rows, {0x14, 0x17}, 1u);
    const bool method_def_or_ref_wide = coded_wide(rows, {0x06, 0x0A}, 1u);
    const bool member_forwarded_wide = coded_wide(rows, {0x04, 0x06}, 1u);
    const bool impl_wide = coded_wide(rows, {0x26, 0x23, 0x27}, 2u);
    const bool type_or_method_wide = coded_wide(rows, {0x02, 0x06}, 1u);

    auto table_row_size = [&](int t) -> size_t {
        switch (t) {
            case 0x00: return 2u + str_sz + guid_sz * 3u;                                // Module
            case 0x01: return (res_scope_wide ? 4u : 2u) + str_sz * 2u;                  // TypeRef
            case 0x02: return 4u + str_sz * 2u + (type_def_or_ref_wide ? 4u : 2u) +
                              (rows[0x04] >= 65536u ? 4u : 2u) +
                              (rows[0x06] >= 65536u ? 4u : 2u);                          // TypeDef
            case 0x03: return rows[0x04] >= 65536u ? 4u : 2u;                            // FieldPtr
            case 0x04: return 2u + str_sz + blob_sz;                                     // Field
            case 0x05: return rows[0x06] >= 65536u ? 4u : 2u;                            // MethodPtr
            case 0x06: return 8u + str_sz + blob_sz + (rows[0x08] >= 65536u ? 4u : 2u);  // MethodDef
            case 0x07: return rows[0x08] >= 65536u ? 4u : 2u;                            // ParamPtr
            case 0x08: return 4u + str_sz;                                               // Param
            case 0x09: return (rows[0x02] >= 65536u ? 4u : 2u) +
                              (type_def_or_ref_wide ? 4u : 2u);                          // InterfaceImpl
            case 0x0A: return (member_ref_parent_wide ? 4u : 2u) + str_sz + blob_sz;     // MemberRef
            case 0x0B: return 2u + (has_const_wide ? 4u : 2u) + blob_sz;                 // Constant
            case 0x0C: return (has_custom_wide ? 4u : 2u) +
                              (custom_type_wide ? 4u : 2u) + blob_sz;                    // CustomAttribute
            case 0x0D: return (has_field_marshal_wide ? 4u : 2u) + blob_sz;              // FieldMarshal
            case 0x0E: return 2u + (has_decl_sec_wide ? 4u : 2u) + blob_sz;              // DeclSecurity
            case 0x0F: return 6u + (rows[0x02] >= 65536u ? 4u : 2u);                     // ClassLayout
            case 0x10: return 4u + (rows[0x04] >= 65536u ? 4u : 2u);                     // FieldLayout
            case 0x11: return blob_sz;                                                   // StandAloneSig
            case 0x12: return (rows[0x02] >= 65536u ? 4u : 2u) +
                              (rows[0x14] >= 65536u ? 4u : 2u);                          // EventMap
            case 0x13: return rows[0x14] >= 65536u ? 4u : 2u;                            // EventPtr
            case 0x14: return 2u + str_sz + (type_def_or_ref_wide ? 4u : 2u);            // Event
            case 0x15: return (rows[0x02] >= 65536u ? 4u : 2u) +
                              (rows[0x17] >= 65536u ? 4u : 2u);                          // PropertyMap
            case 0x16: return rows[0x17] >= 65536u ? 4u : 2u;                            // PropertyPtr
            case 0x17: return 2u + str_sz + blob_sz;                                     // Property
            case 0x18: return 2u + (rows[0x06] >= 65536u ? 4u : 2u) +
                              (has_semantics_wide ? 4u : 2u);                            // MethodSemantics
            case 0x19: return (rows[0x02] >= 65536u ? 4u : 2u) +
                              (method_def_or_ref_wide ? 4u : 2u) * 2u;                   // MethodImpl
            case 0x1A: return str_sz;                                                    // ModuleRef
            case 0x1B: return blob_sz;                                                   // TypeSpec
            case 0x1C: return 2u + (member_forwarded_wide ? 4u : 2u) + str_sz +
                              (rows[0x1A] >= 65536u ? 4u : 2u);                          // ImplMap
            case 0x1D: return 4u + (rows[0x04] >= 65536u ? 4u : 2u);                     // FieldRVA
            case 0x20: return 16u + blob_sz + str_sz * 2u;                               // Assembly
            case 0x23: return 12u + blob_sz * 2u + str_sz * 2u;                          // AssemblyRef
            case 0x26: return 4u + str_sz + blob_sz;                                     // File
            case 0x27: return 8u + str_sz * 2u + (impl_wide ? 4u : 2u);                  // ExportedType
            case 0x28: return 8u + str_sz + (impl_wide ? 4u : 2u);                       // ManifestResource
            case 0x29: return (rows[0x02] >= 65536u ? 4u : 2u) * 2u;                     // NestedClass
            case 0x2A: return 4u + (type_or_method_wide ? 4u : 2u) + str_sz;             // GenericParam
            case 0x2B: return (method_def_or_ref_wide ? 4u : 2u) + blob_sz;              // MethodSpec
            case 0x2C: return (rows[0x2A] >= 65536u ? 4u : 2u) +
                              (type_def_or_ref_wide ? 4u : 2u);                          // GenericParamConstraint
            default: return 0u;
        }
    };

    std::array<size_t, 64> table_off{};
    for (int t = 0; t < 64; ++t) {
        if (rows[static_cast<size_t>(t)] == 0) continue;
        const size_t rs = table_row_size(t);
        if (rs == 0) break; // Stop safely if an unexpected/unused table is present.
        table_off[static_cast<size_t>(t)] = tpos;
        const size_t total = static_cast<size_t>(rows[static_cast<size_t>(t)]) * rs;
        if (tpos + total > tables_stream.size()) {
            return Result<ClrMetadataReport>::fail(ErrorCode::FormatError,
                                                   "Truncated #~ table payload");
        }
        tpos += total;
    }

    // MethodDef: count InternalCall methods (MethodImplAttributes::InternalCall = 0x1000).
    if (rows[0x06] > 0 && table_off[0x06] != 0) {
        const size_t rs = table_row_size(0x06);
        for (uint32_t i = 0; i < rows[0x06]; ++i) {
            const uint16_t impl_flags = u16_le(tables_stream, table_off[0x06] + i * rs + 4u);
            if ((impl_flags & 0x1000u) != 0) {
                ++report.internal_call_method_count;
            }
        }
    }

    // ModuleRef
    if (rows[0x1A] > 0 && table_off[0x1A] != 0) {
        size_t pos = table_off[0x1A];
        report.module_refs.reserve(rows[0x1A]);
        for (uint32_t i = 0; i < rows[0x1A]; ++i) {
            const uint32_t sidx = read_idx(tables_stream, pos, str_wide);
            report.module_refs.push_back(read_heap_string(strings_heap, sidx));
        }
    }

    // ImplMap (P/Invoke imports)
    if (rows[0x1C] > 0 && table_off[0x1C] != 0) {
        const size_t rs = table_row_size(0x1C);
        const bool mod_wide = rows[0x1A] >= 65536u;
        report.pinvokes.reserve(rows[0x1C]);
        for (uint32_t i = 0; i < rows[0x1C]; ++i) {
            size_t pos = table_off[0x1C] + i * rs;
            const uint16_t flags = u16_le(tables_stream, pos);
            pos += 2u + (member_forwarded_wide ? 4u : 2u);
            const uint32_t name_idx = read_idx(tables_stream, pos, str_wide);
            const uint32_t mod_row = read_idx(tables_stream, pos, mod_wide);
            std::string mod_name;
            if (mod_row > 0 && mod_row <= report.module_refs.size()) {
                mod_name = report.module_refs[mod_row - 1u];
            }
            report.pinvokes.push_back(
                ClrPInvokeImport{std::move(mod_name), read_heap_string(strings_heap, name_idx), flags});
        }
    }

    // Assembly name
    if (rows[0x20] > 0 && table_off[0x20] != 0) {
        size_t pos = table_off[0x20] + 16u + blob_sz;
        const uint32_t name_idx = read_idx(tables_stream, pos, str_wide);
        report.assembly_name = read_heap_string(strings_heap, name_idx);
    }

    // AssemblyRef
    if (rows[0x23] > 0 && table_off[0x23] != 0) {
        const size_t rs = table_row_size(0x23);
        report.assembly_refs.reserve(rows[0x23]);
        for (uint32_t i = 0; i < rows[0x23]; ++i) {
            size_t pos = table_off[0x23] + i * rs;
            const uint16_t maj = u16_le(tables_stream, pos);
            const uint16_t min = u16_le(tables_stream, pos + 2u);
            const uint16_t bld = u16_le(tables_stream, pos + 4u);
            const uint16_t rev = u16_le(tables_stream, pos + 6u);
            pos += 12u + blob_sz;
            const uint32_t name_idx = read_idx(tables_stream, pos, str_wide);
            report.assembly_refs.push_back(
                ClrAssemblyRef{read_heap_string(strings_heap, name_idx), maj, min, bld, rev});
        }
    }

    return Result<ClrMetadataReport>::ok(std::move(report));
}

Result<ClrMetadataReport> probe_clr_assembly_file(const std::string& path_utf8) {
    auto bytes_r = read_file_bytes(path_utf8);
    if (!bytes_r) {
        return Result<ClrMetadataReport>::fail(bytes_r.error().code, bytes_r.error().message);
    }
    return probe_clr_assembly(bytes_r.value());
}

} // namespace proscenia
