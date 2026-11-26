#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace wakfu {

enum class ShaderStage : uint8_t {
    Vertex = 0,
    Pixel = 1,
};

enum class ShaderSourceKind : uint8_t {
    Disk = 0,
    EmbeddedPrimary = 1,
    EmbeddedAux = 2,
};

enum class ShaderRegisterSet : uint16_t {
    Bool = 0,
    Int4 = 1,
    Float4 = 2,
    Sampler = 3,
};

enum class ShaderDeclUsage : uint8_t {
    Position = 0,
    BlendWeight = 1,
    BlendIndices = 2,
    Normal = 3,
    PointSize = 4,
    TexCoord = 5,
    Tangent = 6,
    Binormal = 7,
    TessFactor = 8,
    PositionT = 9,
    Color = 10,
    Fog = 11,
    Depth = 12,
    Sample = 13,
};

struct ShaderConstantBinding {
    std::string name;
    ShaderRegisterSet register_set = ShaderRegisterSet::Float4;
    uint16_t register_index = 0;
    uint16_t register_count = 0;
};

struct ShaderSamplerBinding {
    std::string name;
    uint16_t register_index = 0;
    uint16_t register_count = 0;
};

struct ShaderLiteralFloat4 {
    uint32_t register_index = 0;
    std::array<uint32_t, 4> words{};
};

struct ShaderVertexAttribute {
    uint16_t address = 0;
    ShaderDeclUsage usage = ShaderDeclUsage::Position;
    uint8_t usage_index = 0;
    uint16_t container_dst_swizzle = 0x688U;
    uint32_t vk_location = 0;
};

struct ShaderInterpolator {
    uint8_t reg = 0;
    ShaderDeclUsage usage = ShaderDeclUsage::TexCoord;
    uint8_t usage_index = 0;
};

struct ShaderEntry {
    std::string id;
    std::string name;
    std::string spv_rel_path;
    ShaderStage stage = ShaderStage::Vertex;
    ShaderSourceKind source_kind = ShaderSourceKind::Disk;
    bool is_aux = false;
    bool uses_memexport = false;
    bool uses_vfetch_raw = false;
    uint32_t guest_va = 0;
    uint32_t ucode_size = 0;
    uint32_t ps_output_mask = 0;
    uint32_t spec_constants_mask = 0;
    uint64_t ucode_hash = 0;
    uint64_t container_hash = 0;
    uint64_t norm_ucode_hash = 0;
    uint64_t vfetch_norm_ucode_hash = 0;

    std::vector<ShaderConstantBinding> constants;
    std::vector<ShaderSamplerBinding> samplers;
    std::vector<ShaderLiteralFloat4> literals;
    std::vector<ShaderVertexAttribute> vertex_attrs;
    std::vector<ShaderInterpolator> interpolators;
    std::vector<uint32_t> spirv;
};

class ShaderCache {
public:
    static uint64_t hash_microcode(const void* data, size_t size_bytes, uint64_t seed = 0) noexcept;
    static uint64_t hash_normalized_vs_microcode(const void* ucode_be, size_t size_bytes) noexcept;
    static uint64_t hash_vfetch_normalized_vs_microcode(const void* ucode_be, size_t size_bytes) noexcept;

    // Accepts either the shader output directory (e.g. build/shaders) containing shader_cache.bin
    // or the direct path to shader_cache.bin.
    bool load(const std::filesystem::path& path);
    void clear() noexcept;

    const ShaderEntry* find_by_ucode_hash(uint64_t ucode_hash, ShaderStage stage) const noexcept;
    const ShaderEntry* find_by_microcode(const void* ucode_be, size_t size_bytes, ShaderStage stage) const noexcept;
    const ShaderEntry* find_by_container_hash(uint64_t container_hash) const noexcept;
    const ShaderEntry* find_by_guest_va(uint32_t guest_va) const noexcept;
    const ShaderEntry* find_by_id(std::string_view id) const noexcept;

    const std::vector<ShaderEntry>& entries() const noexcept { return entries_; }
    size_t catalog_size() const noexcept { return primary_count_; }
    size_t aux_size() const noexcept { return aux_count_; }
    size_t total_size() const noexcept { return entries_.size(); }
    size_t unique_ucode_count() const noexcept;

private:
    std::vector<ShaderEntry> entries_;
    size_t primary_count_ = 0;
    size_t aux_count_ = 0;

    std::unordered_map<uint64_t, size_t> ucode_vs_index_;
    std::unordered_map<uint64_t, size_t> vfetch_norm_vs_index_;
    std::unordered_map<uint64_t, size_t> norm_ucode_vs_index_;
    std::unordered_map<uint64_t, size_t> ucode_ps_index_;
    std::unordered_map<uint64_t, size_t> container_index_;
    std::unordered_map<uint32_t, size_t> guest_va_index_;
    std::unordered_map<std::string, size_t> id_index_;
};

}  // namespace wakfu
