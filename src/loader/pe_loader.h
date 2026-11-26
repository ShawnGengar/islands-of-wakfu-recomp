#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace wakfu {

class GuestMemory;

struct SectionInfo {
    std::string name;
    uint32_t va = 0;
    uint32_t rva = 0;
    uint32_t virtual_size = 0;
    uint32_t raw_size = 0;
    uint32_t raw_ptr = 0;
    uint32_t characteristics = 0;
    bool replaced_by_xdbf = false;
};

struct PdataEntry {
    uint32_t begin_va = 0;
    uint32_t end_va = 0;
    uint32_t raw_data = 0;
};

struct XdbfResourceInfo {
    std::string name;
    uint32_t va = 0;
    uint32_t size = 0;
    uint32_t magic = 0;
    bool valid = false;
};

struct IatImportSlot {
    std::string module_name;
    uint32_t iat_va = 0;
    uint32_t ordinal = 0;
    uint32_t raw_descriptor = 0;
};

struct LoadedModuleInfo {
    uint32_t image_base = 0;
    uint32_t image_size = 0;
    uint32_t entry_point = 0;
    uint32_t default_stack_size = 0;
    uint32_t title_id = 0;
    uint32_t media_id = 0;
    std::vector<SectionInfo> sections;
    std::vector<PdataEntry> pdata;
    XdbfResourceInfo xdbf;
    std::vector<IatImportSlot> iat_slots;
    std::vector<uint8_t> raw_xex_header;

    const SectionInfo* find_section(const std::string& name) const;
    size_t xam_import_count() const;
    size_t xboxkrnl_import_count() const;
};

class PeLoader {
public:
    static bool load(GuestMemory& mem,
                     const std::filesystem::path& pe_path,
                     const std::filesystem::path& xex_path,
                     LoadedModuleInfo& out_info);
};

}  // namespace wakfu
