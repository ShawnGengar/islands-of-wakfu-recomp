#include "loader/pe_loader.h"

#include "memory/guest_memory.h"
#include "runtime/log.h"

#include <algorithm>
#include <cstring>
#include <fstream>

namespace wakfu {

namespace {

uint16_t read_le16(const uint8_t* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint32_t read_le32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint32_t read_be32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return __builtin_bswap32(v);
}

bool read_file_bytes(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return false;
    }
    const std::streamsize sz = ifs.tellg();
    if (sz <= 0) {
        return false;
    }
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    return static_cast<bool>(ifs.read(reinterpret_cast<char*>(out.data()), sz));
}

bool parse_xex_metadata(const std::vector<uint8_t>& xex, LoadedModuleInfo& info) {
    if (xex.size() < 24 || std::memcmp(xex.data(), "XEX2", 4) != 0) {
        log::error("Invalid XEX2 header");
        return false;
    }
    const uint32_t pe_offset = read_be32(xex.data() + 8);
    const uint32_t sec_offset = read_be32(xex.data() + 16);
    const uint32_t opt_cnt = read_be32(xex.data() + 20);
    if (pe_offset > xex.size() || sec_offset + 8 > xex.size() ||
        24ULL + static_cast<uint64_t>(opt_cnt) * 8ULL > xex.size()) {
        log::error("Truncated XEX2 headers");
        return false;
    }
    const uint32_t xex_image_size = read_be32(xex.data() + sec_offset + 4);
    if (xex_image_size != 0) {
        info.image_size = xex_image_size;
    }

    for (uint32_t i = 0; i < opt_cnt; ++i) {
        const uint32_t oid = read_be32(xex.data() + 24 + i * 8);
        const uint32_t oval = read_be32(xex.data() + 28 + i * 8);
        switch (oid) {
            case 0x00010100:  // EntryPoint
                info.entry_point = oval;
                break;
            case 0x00010201:  // BaseAddress
                info.image_base = oval;
                break;
            case 0x00020200:  // DefaultStackSize
                info.default_stack_size = oval;
                break;
            case 0x00040006:  // ExecutionInfo
                if (oval + 24 <= xex.size()) {
                    info.media_id = read_be32(xex.data() + oval);
                    info.title_id = read_be32(xex.data() + oval + 12);
                }
                break;
            case 0x000002FF:  // ResourceInfo
                if (oval + 4 <= xex.size()) {
                    const uint32_t rlen = read_be32(xex.data() + oval);
                    if (oval + rlen <= xex.size() && rlen >= 20) {
                        const uint32_t rcnt = (rlen - 4) / 16;
                        for (uint32_t k = 0; k < rcnt; ++k) {
                            const uint8_t* rb = xex.data() + oval + 4 + k * 16;
                            char name_buf[9]{};
                            std::memcpy(name_buf, rb, 8);
                            info.xdbf.name = name_buf;
                            info.xdbf.va = read_be32(rb + 8);
                            info.xdbf.size = read_be32(rb + 12);
                        }
                    }
                }
                break;
            default:
                break;
        }
    }

    info.raw_xex_header.assign(xex.begin(), xex.begin() + pe_offset);
    return true;
}

void scan_iat_range(const GuestMemory& mem,
                    const char* module_name,
                    uint32_t expected_mod_index,
                    uint32_t start_va,
                    uint32_t end_limit_va,
                    std::vector<IatImportSlot>& out_slots) {
    for (uint32_t va = start_va; va < end_limit_va; va += 4) {
        const uint32_t val = mem.read_u32_be(va);
        if (val == 0) {
            break;
        }
        const uint32_t mod_idx = (val >> 16) & 0xFFFF;
        const uint32_t ord = val & 0xFFFF;
        if (mod_idx != expected_mod_index) {
            break;
        }
        out_slots.push_back(IatImportSlot{module_name, va, ord, val});
    }
}

}  // namespace

const SectionInfo* LoadedModuleInfo::find_section(const std::string& name) const {
    for (const auto& s : sections) {
        if (s.name == name) {
            return &s;
        }
    }
    return nullptr;
}

size_t LoadedModuleInfo::xam_import_count() const {
    return static_cast<size_t>(std::count_if(iat_slots.begin(), iat_slots.end(), [](const IatImportSlot& s) {
        return s.module_name == "xam.xex";
    }));
}

size_t LoadedModuleInfo::xboxkrnl_import_count() const {
    return static_cast<size_t>(std::count_if(iat_slots.begin(), iat_slots.end(), [](const IatImportSlot& s) {
        return s.module_name == "xboxkrnl.exe";
    }));
}

bool PeLoader::load(GuestMemory& mem,
                    const std::filesystem::path& pe_path,
                    const std::filesystem::path& xex_path,
                    LoadedModuleInfo& out_info) {
    out_info = LoadedModuleInfo{};

    std::vector<uint8_t> pe_bytes;
    if (!read_file_bytes(pe_path, pe_bytes)) {
        log::error("Failed to read PE image: %s", pe_path.string().c_str());
        return false;
    }

    if (pe_bytes.size() < 0x400 || pe_bytes[0] != 'M' || pe_bytes[1] != 'Z') {
        log::error("Invalid MZ header in %s", pe_path.string().c_str());
        return false;
    }

    const uint32_t e_lfanew = read_le32(pe_bytes.data() + 0x3C);
    if (static_cast<uint64_t>(e_lfanew) + 24 + 0xE0 > pe_bytes.size() ||
        std::memcmp(pe_bytes.data() + e_lfanew, "PE\0\0", 4) != 0) {
        log::error("Invalid PE signature in %s", pe_path.string().c_str());
        return false;
    }

    const uint8_t* coff = pe_bytes.data() + e_lfanew + 4;
    const uint16_t machine = read_le16(coff + 0);
    const uint16_t num_sections = read_le16(coff + 2);
    const uint16_t opt_hdr_size = read_le16(coff + 16);
    if (machine != 0x01F2) {
        log::error("Unexpected PE machine 0x%04X (expected 0x01F2 Xbox 360 PPC)", machine);
        return false;
    }

    const uint8_t* opt = coff + 20;
    const uint32_t pe_entry_rva = read_le32(opt + 16);
    const uint32_t pe_image_base = read_le32(opt + 28);
    const uint32_t coff_image_size = read_le32(opt + 56);
    if (pe_bytes.size() > coff_image_size) {
        log::error("PE file size (0x%zx) exceeds COFF SizeOfImage (0x%X)",
                   pe_bytes.size(), coff_image_size);
        return false;
    }

    out_info.image_base = pe_image_base;
    out_info.image_size = static_cast<uint32_t>(pe_bytes.size());
    out_info.entry_point = pe_image_base + pe_entry_rva;
    out_info.default_stack_size = 0x40000;

    if (!xex_path.empty() && std::filesystem::exists(xex_path)) {
        std::vector<uint8_t> xex_bytes;
        if (!read_file_bytes(xex_path, xex_bytes) || !parse_xex_metadata(xex_bytes, out_info)) {
            log::error("Failed to parse XEX metadata from %s", xex_path.string().c_str());
            return false;
        }
        if (out_info.image_size != pe_bytes.size()) {
            log::error("XEX2 SecurityInfo image_size (0x%X) differs from PE size (0x%zx)",
                       out_info.image_size, pe_bytes.size());
            return false;
        }
    }
    if (out_info.xdbf.va == 0) {
        out_info.xdbf.name = "584109AA";
        out_info.xdbf.va = 0x82690000;
        out_info.xdbf.size = 187645;
    }

    if (!mem.commit(out_info.image_base, pe_bytes.size(), PAGE_READWRITE)) {
        log::error("Failed to commit guest PE range [0x%08X..0x%08X)",
                   out_info.image_base, out_info.image_base + out_info.image_size);
        return false;
    }
    if (!mem.write_bytes(out_info.image_base, pe_bytes.data(), pe_bytes.size())) {
        return false;
    }

    const size_t sec_tbl_off = static_cast<size_t>(e_lfanew) + 24 + opt_hdr_size;
    if (sec_tbl_off + static_cast<size_t>(num_sections) * 40 > pe_bytes.size()) {
        log::error("Section table truncated");
        return false;
    }
    out_info.sections.reserve(num_sections);
    for (uint16_t i = 0; i < num_sections; ++i) {
        const uint8_t* sh = pe_bytes.data() + sec_tbl_off + i * 40;
        char sname[9]{};
        std::memcpy(sname, sh, 8);
        SectionInfo sec;
        sec.name = sname;
        sec.virtual_size = read_le32(sh + 8);
        sec.rva = read_le32(sh + 12);
        sec.va = out_info.image_base + sec.rva;
        sec.raw_size = read_le32(sh + 16);
        sec.raw_ptr = read_le32(sh + 20);
        sec.characteristics = read_le32(sh + 36);
        sec.replaced_by_xdbf = (sec.rva >= 0x690000);
        out_info.sections.push_back(std::move(sec));
    }

    if (const SectionInfo* pdata = out_info.find_section(".pdata")) {
        const uint32_t count = pdata->virtual_size / 8;
        out_info.pdata.reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            const uint32_t addr = pdata->va + i * 8;
            const uint32_t begin_va = mem.read_u32_be(addr);
            const uint32_t raw_data = mem.read_u32_be(addr + 4);
            const uint32_t func_len_bytes = ((raw_data >> 8) & 0x3FFFFFU) * 4U;
            out_info.pdata.push_back(PdataEntry{begin_va, begin_va + func_len_bytes, raw_data});
        }
    }

    // Validate XDBF 584109AA mapped at 0x82690000
    if (out_info.xdbf.va >= out_info.image_base &&
        out_info.xdbf.va + out_info.xdbf.size <= out_info.image_base + out_info.image_size) {
        out_info.xdbf.magic = mem.read_u32_be(out_info.xdbf.va);
        out_info.xdbf.valid = (out_info.xdbf.magic == 0x58444246U);  // 'XDBF'
    }
    if (!out_info.xdbf.valid) {
        log::error("Invalid XDBF resource at 0x%08X (magic=0x%08X)",
                   out_info.xdbf.va, out_info.xdbf.magic);
        return false;
    }

    // Read IAT slots in .rdata prior to kernel variable patching
    scan_iat_range(mem, "xam.xex", 0, 0x82000400U, 0x820004B0U, out_info.iat_slots);
    scan_iat_range(mem, "xboxkrnl.exe", 1, 0x820004B0U, 0x82000720U, out_info.iat_slots);

    return true;
}

}  // namespace wakfu
