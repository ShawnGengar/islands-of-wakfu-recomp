#include "gpu/shader_cache.h"
#include "loader/pe_loader.h"
#include "memory/guest_memory.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <vector>

#define WAKFU_CHECK(cond)                                                     \
    do {                                                                      \
        if (!(cond)) {                                                        \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__,    \
                         #cond);                                              \
            std::exit(1);                                                     \
        }                                                                     \
    } while (0)

namespace {

uint32_t read_be32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
           (uint32_t(p[2]) << 8) | uint32_t(p[3]);
}

std::vector<uint8_t> read_file_bytes(const std::filesystem::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    WAKFU_CHECK(bool(ifs));
    const auto sz = ifs.tellg();
    ifs.seekg(0, std::ios::beg);
    std::vector<uint8_t> out(static_cast<size_t>(sz));
    WAKFU_CHECK(bool(ifs.read(reinterpret_cast<char*>(out.data()), sz)));
    return out;
}

struct UcodeSlice {
    const uint8_t* ptr = nullptr;
    uint32_t size = 0;
};

UcodeSlice slice_container_ucode(const uint8_t* container, size_t container_size) {
    WAKFU_CHECK(container_size >= 36);
    const uint32_t vsize = read_be32(container + 4);
    const uint32_t psize = read_be32(container + 8);
    const uint32_t sh_off = read_be32(container + 24);
    WAKFU_CHECK(size_t(vsize) + psize <= container_size);
    WAKFU_CHECK(sh_off + 8 <= vsize);
    const uint32_t ucode_off = read_be32(container + sh_off + 0);
    const uint32_t ucode_sz = read_be32(container + sh_off + 4);
    WAKFU_CHECK(ucode_off + ucode_sz <= psize);
    return {container + vsize + ucode_off, ucode_sz};
}

}  // namespace

int main() {
    // 1. Verify XXH64 implementation against canonical reference vectors
    WAKFU_CHECK(wakfu::ShaderCache::hash_microcode("", 0) == 0xEF46DB3751D8E999ULL);
    WAKFU_CHECK(wakfu::ShaderCache::hash_microcode("abc", 3) == 0x44BC2CF5AD770999ULL);

    // 2. Load compiled SPIR-V runtime cache
    wakfu::ShaderCache cache;
    WAKFU_CHECK(cache.load("build/shaders"));
    WAKFU_CHECK(cache.catalog_size() == 152);
    WAKFU_CHECK(cache.aux_size() == 13);
    WAKFU_CHECK(cache.total_size() == 165);
    WAKFU_CHECK(cache.unique_ucode_count() == 148);

    size_t disk_ps = 0, disk_vs = 0, emb_ps = 0, emb_vs = 0;
    for (const auto& ent : cache.entries()) {
        WAKFU_CHECK(!ent.spirv.empty());
        WAKFU_CHECK(ent.spirv[0] == 0x07230203U);  // SPIR-V magic
        WAKFU_CHECK(ent.spirv[1] >= 0x00010000U);  // SPIR-V version
        WAKFU_CHECK(ent.ucode_size > 0);
        if (!ent.is_aux) {
            if (ent.source_kind == wakfu::ShaderSourceKind::Disk) {
                (ent.stage == wakfu::ShaderStage::Pixel ? disk_ps : disk_vs)++;
            } else if (ent.source_kind == wakfu::ShaderSourceKind::EmbeddedPrimary) {
                (ent.stage == wakfu::ShaderStage::Pixel ? emb_ps : emb_vs)++;
            }
        }
    }
    WAKFU_CHECK(disk_ps == 57);
    WAKFU_CHECK(disk_vs == 17);
    WAKFU_CHECK(emb_ps == 11);
    WAKFU_CHECK(emb_vs == 67);

    // 3. Verify microcode hash & binding metadata resolution for disk shaders
    {
        const auto raw = read_file_bytes("extracted/Media/Shaders/BasicEffect.xvu");
        const auto uc = slice_container_ucode(raw.data(), raw.size());
        const auto* vs = cache.find_by_microcode(uc.ptr, uc.size, wakfu::ShaderStage::Vertex);
        WAKFU_CHECK(vs != nullptr);
        WAKFU_CHECK(vs->id == "disk/BasicEffect.xvu");
        WAKFU_CHECK(vs->stage == wakfu::ShaderStage::Vertex);
        WAKFU_CHECK(vs->constants.size() == 1);
        WAKFU_CHECK(vs->constants[0].name == "matWVP");
        WAKFU_CHECK(vs->constants[0].register_set == wakfu::ShaderRegisterSet::Float4);
        WAKFU_CHECK(vs->constants[0].register_index == 0);
        WAKFU_CHECK(vs->constants[0].register_count == 4);
        WAKFU_CHECK(vs->vertex_attrs.size() == 1);
        WAKFU_CHECK(vs->vertex_attrs[0].usage == wakfu::ShaderDeclUsage::Position);
        WAKFU_CHECK(vs->vertex_attrs[0].usage_index == 0);
        WAKFU_CHECK(vs->vertex_attrs[0].vk_location == 0);
    }

    {
        const auto raw = read_file_bytes("extracted/Media/Shaders/CombineLayersStandard.xpu");
        const auto uc = slice_container_ucode(raw.data(), raw.size());
        const auto* ps = cache.find_by_microcode(uc.ptr, uc.size, wakfu::ShaderStage::Pixel);
        WAKFU_CHECK(ps != nullptr);
        WAKFU_CHECK(ps->id == "disk/CombineLayersStandard.xpu");
        WAKFU_CHECK(!ps->samplers.empty());
        WAKFU_CHECK(!ps->constants.empty());
    }

    {
        const auto raw = read_file_bytes("extracted/Media/Shaders/HudRadialBlur.xpu");
        const auto uc = slice_container_ucode(raw.data(), raw.size());
        const auto* ps = cache.find_by_microcode(uc.ptr, uc.size, wakfu::ShaderStage::Pixel);
        WAKFU_CHECK(ps != nullptr);
        WAKFU_CHECK(ps->id == "disk/HudRadialBlur.xpu");
        WAKFU_CHECK(!ps->literals.empty());
    }

    // 4. Verify shared-microcode container hashes resolve cleanly
    for (const char* name : {"HudGauge.xvu", "MeshBasic.xvu", "Sprite.xvu"}) {
        const auto raw = read_file_bytes(std::filesystem::path("extracted/Media/Shaders") / name);
        const uint64_t ch = wakfu::ShaderCache::hash_microcode(raw.data(), raw.size());
        const auto* ent = cache.find_by_container_hash(ch);
        WAKFU_CHECK(ent != nullptr);
        WAKFU_CHECK(ent->name == std::filesystem::path(name).stem().string());
    }

    // 5. Verify embedded .rdata lookup straight from GuestMemory
    wakfu::GuestMemory mem;
    WAKFU_CHECK(mem.initialize());
    wakfu::LoadedModuleInfo mod;
    WAKFU_CHECK(wakfu::PeLoader::load(mem, "extracted/default.pe", "extracted/default.xex", mod));

    const uint32_t emb_va = 0x8204CD08U;
    const uint8_t* emb_ptr = mem.translate(emb_va);
    const uint32_t emb_total = read_be32(emb_ptr + 4) + read_be32(emb_ptr + 8);
    const auto emb_uc = slice_container_ucode(emb_ptr, emb_total);
    const auto* emb_by_uc = cache.find_by_microcode(emb_uc.ptr, emb_uc.size, wakfu::ShaderStage::Vertex);
    const auto* emb_by_va = cache.find_by_guest_va(emb_va);
    WAKFU_CHECK(emb_by_uc != nullptr && emb_by_uc == emb_by_va);
    WAKFU_CHECK(emb_by_va->guest_va == emb_va);

    // Distinct container hashes distinguish shared XUIVIDE BT.601 / BT.709 shaders
    const auto* bt_a = cache.find_by_guest_va(0x82051C68U);
    const auto* bt_b = cache.find_by_guest_va(0x82051E78U);
    WAKFU_CHECK(bt_a != nullptr && bt_b != nullptr);
    WAKFU_CHECK(bt_a->ucode_hash == bt_b->ucode_hash);
    WAKFU_CHECK(bt_a->container_hash != bt_b->container_hash);

    // 6. Verify normalized VS lookup still resolves after D3D9 runtime vfetch patching
    {
        const auto raw = read_file_bytes("extracted/Media/Shaders/BasicPosUv.xvu");
        const auto uc = slice_container_ucode(raw.data(), raw.size());
        std::vector<uint8_t> patched(uc.ptr, uc.ptr + uc.size);
        // BasicPosUv.xvu has 5 CF triplets (60 bytes) -> first vfetch slot starts at +60
        WAKFU_CHECK(patched.size() >= 72U);
        // Mutate constIndex/format/stride in first vfetch while keeping opcode & CF instructions intact
        patched[60] ^= 0x03U;
        patched[61] ^= 0xF0U;
        patched[67] ^= 0x3FU;
        patched[71] = 0x18U;  // stride = 6 dwords
        const auto* resolved =
            cache.find_by_microcode(patched.data(), patched.size(), wakfu::ShaderStage::Vertex);
        WAKFU_CHECK(resolved != nullptr);
        WAKFU_CHECK(resolved->id == "disk/BasicPosUv.xvu");
    }

    // 7. Verify all 6 runtime-compiled D3DX shaders resolve cleanly and Ap3dVS vs apbVS do not collide
    {
        for (const char* rt_id : {"runtime/ApmVS", "runtime/ApmPS",
                                  "runtime/Ap3dVS", "runtime/Ap3dPS",
                                  "runtime/apbVS", "runtime/apbPS"}) {
            const auto* ent = cache.find_by_id(rt_id);
            WAKFU_CHECK(ent != nullptr);
            WAKFU_CHECK(ent->is_aux);
            WAKFU_CHECK(!ent->spirv.empty());
        }
        const auto* apm_vs = cache.find_by_id("runtime/ApmVS");
        WAKFU_CHECK(apm_vs->norm_ucode_hash == 0x7E42737558DC154FULL);
        WAKFU_CHECK(!apm_vs->literals.empty());
        WAKFU_CHECK(apm_vs->vertex_attrs.size() == 2U);
        WAKFU_CHECK(apm_vs->vertex_attrs[0].container_dst_swizzle == 0xE88U);
        WAKFU_CHECK(apm_vs->vertex_attrs[1].container_dst_swizzle == 0x688U);

        const auto* ap3d_vs = cache.find_by_id("runtime/Ap3dVS");
        const auto* apb_vs = cache.find_by_id("runtime/apbVS");
        WAKFU_CHECK(ap3d_vs->vfetch_norm_ucode_hash != apb_vs->vfetch_norm_ucode_hash);

        // Mutate vfetch slots/formats on Ap3dVS and apbVS runtime binaries and confirm distinct lookup
        const auto ap3d_raw = read_file_bytes("build/shaders/runtime/Ap3dVS.bin");
        const auto ap3d_uc = slice_container_ucode(ap3d_raw.data(), ap3d_raw.size());
        std::vector<uint8_t> ap3d_patched(ap3d_uc.ptr, ap3d_uc.ptr + ap3d_uc.size);
        ap3d_patched[5 * 12 + 0] ^= 0x04U;
        ap3d_patched[5 * 12 + 7] = 0x1AU;
        const auto* ap3d_hit =
            cache.find_by_microcode(ap3d_patched.data(), ap3d_patched.size(), wakfu::ShaderStage::Vertex);
        WAKFU_CHECK(ap3d_hit == ap3d_vs);

        const auto apb_raw = read_file_bytes("build/shaders/runtime/apbVS.bin");
        const auto apb_uc = slice_container_ucode(apb_raw.data(), apb_raw.size());
        std::vector<uint8_t> apb_patched(apb_uc.ptr, apb_uc.ptr + apb_uc.size);
        apb_patched[5 * 12 + 0] ^= 0x04U;
        apb_patched[5 * 12 + 7] = 0x1AU;
        const auto* apb_hit =
            cache.find_by_microcode(apb_patched.data(), apb_patched.size(), wakfu::ShaderStage::Vertex);
        WAKFU_CHECK(apb_hit == apb_vs);
    }

    std::printf("[PASS] test_shader_cache (%zu primary, %zu aux, %zu unique ucodes)\n",
                cache.catalog_size(), cache.aux_size(), cache.unique_ucode_count());
    return 0;
}
