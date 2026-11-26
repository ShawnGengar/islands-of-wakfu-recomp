#include "gpu/shader_cache.h"

#include "runtime/log.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <unordered_set>

namespace wakfu {

namespace {

constexpr uint64_t kPrime64_1 = 0x9E3779B185EBCA87ULL;
constexpr uint64_t kPrime64_2 = 0xC2B2AE3D27D4EB4FULL;
constexpr uint64_t kPrime64_3 = 0x165667B19E3779F9ULL;
constexpr uint64_t kPrime64_4 = 0x85EBCA77C2B2AE63ULL;
constexpr uint64_t kPrime64_5 = 0x27D4EB2F165667C5ULL;

inline uint64_t rotl64(uint64_t x, int r) noexcept {
    return (x << r) | (x >> (64 - r));
}

inline uint64_t read_u64_le(const uint8_t* p) noexcept {
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t read_u32_le(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

inline uint32_t read_u32_be_raw(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return __builtin_bswap32(v);
}

void write_u32_be_raw(uint8_t* p, uint32_t v) noexcept {
    const uint32_t be = __builtin_bswap32(v);
    std::memcpy(p, &be, sizeof(be));
}

bool is_cf_exec_opcode(uint32_t op) noexcept {
    return (op >= 1U && op <= 6U) || op == 13U || op == 14U;
}

uint64_t xxh64_round(uint64_t acc, uint64_t lane) noexcept {
    acc += lane * kPrime64_2;
    acc = rotl64(acc, 31);
    return acc * kPrime64_1;
}

inline uint64_t xxh64_merge_round(uint64_t acc, uint64_t val) noexcept {
    acc ^= xxh64_round(0, val);
    return acc * kPrime64_1 + kPrime64_4;
}

class BinaryReader {
public:
    BinaryReader(const uint8_t* data, size_t size) : data_(data), size_(size) {}

    bool read_bytes(void* dst, size_t len) noexcept {
        if (pos_ + len > size_) {
            return false;
        }
        if (len > 0) {
            std::memcpy(dst, data_ + pos_, len);
            pos_ += len;
        }
        return true;
    }

    template <typename T>
    bool read_pod(T& out) noexcept {
        return read_bytes(&out, sizeof(T));
    }

    bool read_string(std::string& out) {
        uint16_t len = 0;
        if (!read_pod(len) || pos_ + len > size_) {
            return false;
        }
        out.assign(reinterpret_cast<const char*>(data_ + pos_), len);
        pos_ += len;
        return true;
    }

    size_t remaining() const noexcept { return size_ - pos_; }

private:
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
    size_t pos_ = 0;
};

uint64_t hash_normalized_vs_impl(const void* ucode_be, size_t size_bytes, bool strip_exports) noexcept {
    if (!ucode_be || size_bytes < 12) {
        return 0;
    }
    const auto* src = static_cast<const uint8_t*>(ucode_be);
    std::vector<uint8_t> buf(src, src + size_bytes);

    size_t cf_limit = size_bytes - (size_bytes % 12);
    for (size_t off = 0; off + 12 <= cf_limit; off += 12) {
        const uint32_t w0 = read_u32_be_raw(buf.data() + off + 0);
        const uint32_t w1 = read_u32_be_raw(buf.data() + off + 4);
        const uint32_t w2 = read_u32_be_raw(buf.data() + off + 8);
        const uint32_t cf_lo[2] = {w0, (w1 >> 16) | ((w2 & 0xFFFFU) << 16)};
        const uint32_t cf_hi[2] = {w1 & 0xFFFFU, w2 >> 16};
        for (int s = 0; s < 2; ++s) {
            const uint32_t op = (cf_hi[s] >> 12) & 0xFU;
            if (is_cf_exec_opcode(op)) {
                const uint32_t addr = cf_lo[s] & 0xFFFU;
                if (addr != 0) {
                    cf_limit = std::min<size_t>(cf_limit, static_cast<size_t>(addr) * 12U);
                }
            }
        }
    }

    for (size_t off = 0; off + 12 <= cf_limit; off += 12) {
        const uint32_t w0 = read_u32_be_raw(buf.data() + off + 0);
        const uint32_t w1 = read_u32_be_raw(buf.data() + off + 4);
        const uint32_t w2 = read_u32_be_raw(buf.data() + off + 8);
        const uint32_t cf_lo[2] = {w0, (w1 >> 16) | ((w2 & 0xFFFFU) << 16)};
        const uint32_t cf_hi[2] = {w1 & 0xFFFFU, w2 >> 16};
        for (int s = 0; s < 2; ++s) {
            const uint32_t op = (cf_hi[s] >> 12) & 0xFU;
            if (!is_cf_exec_opcode(op)) {
                continue;
            }
            const uint32_t addr = cf_lo[s] & 0xFFFU;
            const uint32_t cnt = (cf_lo[s] >> 12) & 0x7U;
            const uint32_t seq = (cf_lo[s] >> 16) & 0xFFFU;
            for (uint32_t i = 0; i < cnt; ++i) {
                const size_t f_off = static_cast<size_t>(addr + i) * 12U;
                if (f_off + 12U > size_bytes) {
                    continue;
                }
                const bool is_fetch = ((seq >> (2U * i)) & 0x1U) != 0U;
                uint32_t fw0 = read_u32_be_raw(buf.data() + f_off + 0);
                uint32_t fw1 = read_u32_be_raw(buf.data() + f_off + 4);
                uint32_t fw2 = read_u32_be_raw(buf.data() + f_off + 8);
                if (is_fetch) {
                    if ((fw0 & 0x1FU) == 0U) {  // FetchOpcode::VertexFetch
                        fw0 &= 0x0003F01FU;
                        fw1 &= 0x80000000U;
                        fw2 &= 0x80000000U;
                        write_u32_be_raw(buf.data() + f_off + 0, fw0);
                        write_u32_be_raw(buf.data() + f_off + 4, fw1);
                        write_u32_be_raw(buf.data() + f_off + 8, fw2);
                    }
                } else if (strip_exports) {
                    const uint32_t export_data = (fw0 >> 15U) & 0x1U;
                    const uint32_t vdest = fw0 & 0x3FU;
                    const bool is_alu_nop =
                        (fw0 == 0xC8000000U && fw1 == 0U && fw2 == 0x02000000U);
                    if (is_alu_nop || (export_data == 1U && vdest < 16U)) {
                        write_u32_be_raw(buf.data() + f_off + 0, 0xC8000000U);
                        write_u32_be_raw(buf.data() + f_off + 4, 0U);
                        write_u32_be_raw(buf.data() + f_off + 8, 0x02000000U);
                    }
                }
            }
        }
    }

    return ShaderCache::hash_microcode(buf.data(), buf.size());
}

}  // namespace

uint64_t ShaderCache::hash_microcode(const void* raw_data, size_t size_bytes, uint64_t seed) noexcept {
    const auto* data = static_cast<const uint8_t*>(raw_data);
    size_t pos = 0;
    uint64_t h = 0;

    if (size_bytes >= 32 && data != nullptr) {
        uint64_t v1 = seed + kPrime64_1 + kPrime64_2;
        uint64_t v2 = seed + kPrime64_2;
        uint64_t v3 = seed;
        uint64_t v4 = seed - kPrime64_1;
        const size_t limit = size_bytes - 32;
        while (pos <= limit) {
            v1 = xxh64_round(v1, read_u64_le(data + pos + 0));
            v2 = xxh64_round(v2, read_u64_le(data + pos + 8));
            v3 = xxh64_round(v3, read_u64_le(data + pos + 16));
            v4 = xxh64_round(v4, read_u64_le(data + pos + 24));
            pos += 32;
        }
        h = rotl64(v1, 1) + rotl64(v2, 7) + rotl64(v3, 12) + rotl64(v4, 18);
        h = xxh64_merge_round(h, v1);
        h = xxh64_merge_round(h, v2);
        h = xxh64_merge_round(h, v3);
        h = xxh64_merge_round(h, v4);
    } else {
        h = seed + kPrime64_5;
    }

    h += static_cast<uint64_t>(size_bytes);

    while (pos + 8 <= size_bytes) {
        h ^= xxh64_round(0, read_u64_le(data + pos));
        h = rotl64(h, 27) * kPrime64_1 + kPrime64_4;
        pos += 8;
    }
    while (pos + 4 <= size_bytes) {
        h ^= static_cast<uint64_t>(read_u32_le(data + pos)) * kPrime64_1;
        h = rotl64(h, 23) * kPrime64_2 + kPrime64_3;
        pos += 4;
    }
    while (pos < size_bytes) {
        h ^= static_cast<uint64_t>(data[pos]) * kPrime64_5;
        h = rotl64(h, 11) * kPrime64_1;
        ++pos;
    }

    h ^= h >> 33;
    h *= kPrime64_2;
    h ^= h >> 29;
    h *= kPrime64_3;
    h ^= h >> 32;
    return h;
}

uint64_t ShaderCache::hash_normalized_vs_microcode(const void* ucode_be, size_t size_bytes) noexcept {
    return hash_normalized_vs_impl(ucode_be, size_bytes, true);
}

uint64_t ShaderCache::hash_vfetch_normalized_vs_microcode(const void* ucode_be, size_t size_bytes) noexcept {
    return hash_normalized_vs_impl(ucode_be, size_bytes, false);
}

void ShaderCache::clear() noexcept {
    entries_.clear();
    primary_count_ = 0;
    aux_count_ = 0;
    ucode_vs_index_.clear();
    vfetch_norm_vs_index_.clear();
    norm_ucode_vs_index_.clear();
    ucode_ps_index_.clear();
    container_index_.clear();
    guest_va_index_.clear();
    id_index_.clear();
}

bool ShaderCache::load(const std::filesystem::path& path) {
    clear();

    std::filesystem::path bin_path = path;
    if (std::filesystem::is_directory(bin_path)) {
        bin_path /= "shader_cache.bin";
    }

    std::ifstream ifs(bin_path, std::ios::binary | std::ios::ate);
    if (!ifs) {
        log::error("ShaderCache: failed to open %s", bin_path.string().c_str());
        return false;
    }
    const std::streamsize file_sz = ifs.tellg();
    if (file_sz < 20) {
        log::error("ShaderCache: truncated header in %s", bin_path.string().c_str());
        return false;
    }
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> raw(static_cast<size_t>(file_sz));
    if (!ifs.read(reinterpret_cast<char*>(raw.data()), file_sz)) {
        log::error("ShaderCache: failed to read %s", bin_path.string().c_str());
        return false;
    }

    BinaryReader rd(raw.data(), raw.size());
    char magic[4]{};
    uint32_t version = 0;
    uint32_t primary_count = 0;
    uint32_t aux_count = 0;
    uint32_t total_count = 0;
    if (!rd.read_bytes(magic, 4) || std::memcmp(magic, "WKSC", 4) != 0 ||
        !rd.read_pod(version) || version != 2 ||
        !rd.read_pod(primary_count) || !rd.read_pod(aux_count) || !rd.read_pod(total_count)) {
        log::error("ShaderCache: invalid magic/version in %s", bin_path.string().c_str());
        return false;
    }

    primary_count_ = primary_count;
    aux_count_ = aux_count;
    entries_.reserve(total_count);

    for (uint32_t i = 0; i < total_count; ++i) {
        ShaderEntry ent{};
        uint8_t is_aux = 0;
        uint8_t stage = 0;
        uint8_t src_kind = 0;
        uint8_t memexport = 0;
        if (!rd.read_pod(is_aux) || !rd.read_pod(stage) ||
            !rd.read_pod(src_kind) || !rd.read_pod(memexport) ||
            !rd.read_pod(ent.guest_va) || !rd.read_pod(ent.ucode_size) ||
            !rd.read_pod(ent.ps_output_mask) || !rd.read_pod(ent.spec_constants_mask) ||
            !rd.read_pod(ent.ucode_hash) || !rd.read_pod(ent.container_hash) ||
            !rd.read_pod(ent.norm_ucode_hash) || !rd.read_pod(ent.vfetch_norm_ucode_hash) ||
            !rd.read_string(ent.id) || !rd.read_string(ent.name) || !rd.read_string(ent.spv_rel_path)) {
            log::error("ShaderCache: corrupt entry header at index %u", i);
            clear();
            return false;
        }
        ent.is_aux = (is_aux != 0);
        ent.stage = (stage != 0) ? ShaderStage::Pixel : ShaderStage::Vertex;
        ent.source_kind = static_cast<ShaderSourceKind>(src_kind);
        ent.uses_memexport = (memexport & 1U) != 0U;
        ent.uses_vfetch_raw = (memexport & 2U) != 0U;

        uint32_t num_consts = 0;
        if (!rd.read_pod(num_consts)) {
            clear();
            return false;
        }
        ent.constants.resize(num_consts);
        for (uint32_t c = 0; c < num_consts; ++c) {
            uint16_t rset = 0;
            if (!rd.read_pod(rset) || !rd.read_pod(ent.constants[c].register_index) ||
                !rd.read_pod(ent.constants[c].register_count) || !rd.read_string(ent.constants[c].name)) {
                clear();
                return false;
            }
            ent.constants[c].register_set = static_cast<ShaderRegisterSet>(rset);
        }

        uint32_t num_samps = 0;
        if (!rd.read_pod(num_samps)) {
            clear();
            return false;
        }
        ent.samplers.resize(num_samps);
        for (uint32_t s = 0; s < num_samps; ++s) {
            if (!rd.read_pod(ent.samplers[s].register_index) ||
                !rd.read_pod(ent.samplers[s].register_count) || !rd.read_string(ent.samplers[s].name)) {
                clear();
                return false;
            }
        }

        uint32_t num_lits = 0;
        if (!rd.read_pod(num_lits)) {
            clear();
            return false;
        }
        ent.literals.resize(num_lits);
        for (uint32_t l = 0; l < num_lits; ++l) {
            if (!rd.read_pod(ent.literals[l].register_index) ||
                !rd.read_bytes(ent.literals[l].words.data(), sizeof(uint32_t) * 4)) {
                clear();
                return false;
            }
        }

        uint32_t num_vattrs = 0;
        if (!rd.read_pod(num_vattrs)) {
            clear();
            return false;
        }
        ent.vertex_attrs.resize(num_vattrs);
        for (uint32_t v = 0; v < num_vattrs; ++v) {
            uint8_t usage = 0;
            if (!rd.read_pod(ent.vertex_attrs[v].address) || !rd.read_pod(usage) ||
                !rd.read_pod(ent.vertex_attrs[v].usage_index) ||
                !rd.read_pod(ent.vertex_attrs[v].container_dst_swizzle) ||
                !rd.read_pod(ent.vertex_attrs[v].vk_location)) {
                clear();
                return false;
            }
            ent.vertex_attrs[v].usage = static_cast<ShaderDeclUsage>(usage);
        }

        uint32_t num_interps = 0;
        if (!rd.read_pod(num_interps)) {
            clear();
            return false;
        }
        ent.interpolators.resize(num_interps);
        for (uint32_t k = 0; k < num_interps; ++k) {
            uint8_t usage = 0;
            uint8_t pad = 0;
            if (!rd.read_pod(ent.interpolators[k].reg) || !rd.read_pod(usage) ||
                !rd.read_pod(ent.interpolators[k].usage_index) || !rd.read_pod(pad)) {
                clear();
                return false;
            }
            ent.interpolators[k].usage = static_cast<ShaderDeclUsage>(usage);
        }

        uint32_t word_cnt = 0;
        if (!rd.read_pod(word_cnt)) {
            clear();
            return false;
        }
        ent.spirv.resize(word_cnt);
        if (!rd.read_bytes(ent.spirv.data(), static_cast<size_t>(word_cnt) * sizeof(uint32_t))) {
            clear();
            return false;
        }

        const size_t entry_idx = entries_.size();
        auto& umap = (ent.stage == ShaderStage::Pixel) ? ucode_ps_index_ : ucode_vs_index_;
        umap.try_emplace(ent.ucode_hash, entry_idx);
        if (ent.stage == ShaderStage::Vertex) {
            if (ent.vfetch_norm_ucode_hash != 0) {
                vfetch_norm_vs_index_.try_emplace(ent.vfetch_norm_ucode_hash, entry_idx);
            }
            if (ent.norm_ucode_hash != 0) {
                norm_ucode_vs_index_.try_emplace(ent.norm_ucode_hash, entry_idx);
            }
        }
        container_index_.try_emplace(ent.container_hash, entry_idx);
        if (ent.guest_va != 0) {
            guest_va_index_.try_emplace(ent.guest_va, entry_idx);
        }
        id_index_.try_emplace(ent.id, entry_idx);
        entries_.push_back(std::move(ent));
    }

    if (rd.remaining() != 0) {
        log::warn("ShaderCache: %zu trailing bytes in %s", rd.remaining(), bin_path.string().c_str());
    }
    return true;
}

const ShaderEntry* ShaderCache::find_by_ucode_hash(uint64_t ucode_hash, ShaderStage stage) const noexcept {
    const auto& umap = (stage == ShaderStage::Pixel) ? ucode_ps_index_ : ucode_vs_index_;
    auto it = umap.find(ucode_hash);
    return (it != umap.end()) ? &entries_[it->second] : nullptr;
}

const ShaderEntry* ShaderCache::find_by_microcode(const void* ucode_be,
                                                  size_t size_bytes,
                                                  ShaderStage stage) const noexcept {
    if (!ucode_be || size_bytes == 0) {
        return nullptr;
    }
    if (const auto* exact = find_by_ucode_hash(hash_microcode(ucode_be, size_bytes), stage)) {
        return exact;
    }
    if (stage == ShaderStage::Vertex) {
        const uint64_t vfetch_norm = hash_vfetch_normalized_vs_microcode(ucode_be, size_bytes);
        if (vfetch_norm != 0) {
            auto it = vfetch_norm_vs_index_.find(vfetch_norm);
            if (it != vfetch_norm_vs_index_.end()) {
                return &entries_[it->second];
            }
        }
        const uint64_t norm = hash_normalized_vs_microcode(ucode_be, size_bytes);
        if (norm != 0) {
            auto it = norm_ucode_vs_index_.find(norm);
            if (it != norm_ucode_vs_index_.end()) {
                return &entries_[it->second];
            }
        }
    }
    return nullptr;
}

const ShaderEntry* ShaderCache::find_by_container_hash(uint64_t container_hash) const noexcept {
    auto it = container_index_.find(container_hash);
    return (it != container_index_.end()) ? &entries_[it->second] : nullptr;
}

const ShaderEntry* ShaderCache::find_by_guest_va(uint32_t guest_va) const noexcept {
    auto it = guest_va_index_.find(guest_va);
    return (it != guest_va_index_.end()) ? &entries_[it->second] : nullptr;
}

const ShaderEntry* ShaderCache::find_by_id(std::string_view id) const noexcept {
    auto it = id_index_.find(std::string(id));
    return (it != id_index_.end()) ? &entries_[it->second] : nullptr;
}

size_t ShaderCache::unique_ucode_count() const noexcept {
    std::unordered_set<uint64_t> uniq;
    uniq.reserve(primary_count_);
    for (const auto& ent : entries_) {
        if (!ent.is_aux) {
            uniq.insert(ent.ucode_hash);
        }
    }
    return uniq.size();
}

}  // namespace wakfu
