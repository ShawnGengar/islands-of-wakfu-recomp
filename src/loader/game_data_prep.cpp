#include "loader/game_data_prep.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wakfu {

namespace {

constexpr uint8_t kXex2RetailKey[16] = {
    0x20, 0xB1, 0x85, 0xA5, 0x9D, 0x28, 0xFD, 0xC3,
    0x40, 0x58, 0x3F, 0xBB, 0x08, 0x96, 0xBF, 0x91,
};

constexpr size_t kStfsBlockSize = 0x1000U;
constexpr uint32_t kStfsL0Group = 0xAAU;
constexpr uint32_t kStfsL1Group = 0x70E4U;
constexpr uint32_t kStfsL2Group = 0x4AF768U;

uint16_t rd_le16(const uint8_t* p) noexcept {
    uint16_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint32_t rd_le32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

uint16_t rd_be16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8U) |
                                 static_cast<uint16_t>(p[1]));
}

uint32_t rd_be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 24U) |
           (static_cast<uint32_t>(p[1]) << 16U) |
           (static_cast<uint32_t>(p[2]) << 8U) |
           static_cast<uint32_t>(p[3]);
}

bool set_err(std::string* out_error, const std::string& msg) {
    if (out_error) {
        *out_error = msg;
    }
    return false;
}

bool aes128_ecb_decrypt_block(const uint8_t key[16],
                              const uint8_t in_block[16],
                              uint8_t out_block[16],
                              std::string* out_error) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0);
    if (st < 0 || !alg) {
        return set_err(out_error, "BCryptOpenAlgorithmProvider(AES) failed");
    }

    auto cleanup_alg = [&]() {
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    };

    st = BCryptSetProperty(
        alg,
        BCRYPT_CHAINING_MODE,
        reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_ECB)),
        static_cast<ULONG>((wcslen(BCRYPT_CHAIN_MODE_ECB) + 1) * sizeof(wchar_t)),
        0);
    if (st < 0) {
        cleanup_alg();
        return set_err(out_error, "BCryptSetProperty(ECB) failed");
    }

    BCRYPT_KEY_HANDLE kh = nullptr;
    st = BCryptGenerateSymmetricKey(
        alg, &kh, nullptr, 0, const_cast<PUCHAR>(key), 16, 0);
    if (st < 0 || !kh) {
        cleanup_alg();
        return set_err(out_error, "BCryptGenerateSymmetricKey(ECB) failed");
    }

    uint8_t tmp[16]{};
    std::memcpy(tmp, in_block, 16);
    ULONG out_len = 0;
    st = BCryptDecrypt(kh, tmp, 16, nullptr, nullptr, 0, out_block, 16, &out_len, 0);
    BCryptDestroyKey(kh);
    cleanup_alg();
    if (st < 0 || out_len != 16) {
        return set_err(out_error, "BCryptDecrypt(ECB) failed");
    }
    return true;
}

bool aes128_cbc_zero_iv_decrypt(const uint8_t key[16],
                                const uint8_t* src,
                                size_t len,
                                std::vector<uint8_t>& dst,
                                std::string* out_error) {
    if (len == 0 || (len % 16U) != 0U) {
        return set_err(out_error, "XEX2 encrypted payload length is not a non-zero multiple of 16 bytes");
    }
    if (len > static_cast<size_t>(std::numeric_limits<ULONG>::max())) {
        return set_err(out_error, "XEX2 encrypted payload too large");
    }

    BCRYPT_ALG_HANDLE alg = nullptr;
    NTSTATUS st = BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0);
    if (st < 0 || !alg) {
        return set_err(out_error, "BCryptOpenAlgorithmProvider(AES) failed");
    }

    auto cleanup_alg = [&]() {
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    };

    st = BCryptSetProperty(
        alg,
        BCRYPT_CHAINING_MODE,
        reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_CBC)),
        static_cast<ULONG>((wcslen(BCRYPT_CHAIN_MODE_CBC) + 1) * sizeof(wchar_t)),
        0);
    if (st < 0) {
        cleanup_alg();
        return set_err(out_error, "BCryptSetProperty(CBC) failed");
    }

    BCRYPT_KEY_HANDLE kh = nullptr;
    st = BCryptGenerateSymmetricKey(
        alg, &kh, nullptr, 0, const_cast<PUCHAR>(key), 16, 0);
    if (st < 0 || !kh) {
        cleanup_alg();
        return set_err(out_error, "BCryptGenerateSymmetricKey(CBC) failed");
    }

    dst.resize(len);
    uint8_t iv[16]{};
    ULONG out_len = 0;
    st = BCryptDecrypt(
        kh,
        const_cast<PUCHAR>(src),
        static_cast<ULONG>(len),
        nullptr,
        iv,
        sizeof(iv),
        dst.data(),
        static_cast<ULONG>(dst.size()),
        &out_len,
        0);
    BCryptDestroyKey(kh);
    cleanup_alg();
    if (st < 0 || out_len != len) {
        return set_err(out_error, "BCryptDecrypt(CBC) failed");
    }
    return true;
}

bool is_stfs_magic(const uint8_t* b4) noexcept {
    return std::memcmp(b4, "LIVE", 4) == 0 ||
           std::memcmp(b4, "PIRS", 4) == 0 ||
           std::memcmp(b4, "CON ", 4) == 0;
}

std::filesystem::path find_stfs_container(const std::filesystem::path& root_dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(root_dir, ec)) {
        return {};
    }
    std::vector<std::filesystem::path> found;
    auto it = std::filesystem::recursive_directory_iterator(
        root_dir, std::filesystem::directory_options::skip_permission_denied, ec);
    const auto end = std::filesystem::recursive_directory_iterator();
    for (; it != end && !ec; it.increment(ec)) {
        if (it.depth() > 4) {
            it.disable_recursion_pending();
            continue;
        }
        const auto& entry = *it;
        if (entry.is_directory(ec)) {
            if (entry.path().filename() == "Media") {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!entry.is_regular_file(ec)) {
            continue;
        }
        const auto sz = entry.file_size(ec);
        if (ec || sz < 0xB000ULL) {
            continue;
        }
        std::ifstream ifs(entry.path(), std::ios::binary);
        if (!ifs.is_open()) {
            continue;
        }
        uint8_t magic[4]{};
        if (ifs.read(reinterpret_cast<char*>(magic), 4) && is_stfs_magic(magic)) {
            found.push_back(entry.path());
        }
    }
    if (found.empty()) {
        return {};
    }
    std::sort(found.begin(), found.end());
    return found.front();
}

bool read_all_bytes(const std::filesystem::path& path,
                    std::vector<uint8_t>& out,
                    std::string* out_error) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return set_err(out_error, "Impossibile aprire il file: " + path.string());
    }
    const std::streamoff sz = ifs.tellg();
    if (sz <= 0) {
        return set_err(out_error, "File vuoto o illeggibile: " + path.string());
    }
    out.resize(static_cast<size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(out.data()), sz)) {
        return set_err(out_error, "Errore durante la lettura del file: " + path.string());
    }
    return true;
}

bool write_all_bytes_atomic(const std::filesystem::path& path,
                            const std::vector<uint8_t>& data,
                            std::string* out_error) {
    std::error_code ec;
    if (path.has_parent_path()) {
        std::filesystem::create_directories(path.parent_path(), ec);
    }
    std::filesystem::path tmp = path;
    tmp += L".tmp";
    {
        std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return set_err(out_error, "Impossibile creare il file temporaneo: " + tmp.string());
        }
        if (!data.empty()) {
            ofs.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
        ofs.flush();
        if (!ofs.good()) {
            return set_err(out_error, "Errore durante la scrittura su disco: " + tmp.string());
        }
    }
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(path, ec);
        ec.clear();
        std::filesystem::rename(tmp, path, ec);
        if (ec) {
            std::filesystem::remove(tmp, ec);
            return set_err(out_error, "Impossibile salvare il file finale: " + path.string());
        }
    }
    return true;
}

bool is_safe_entry_name(const std::string& name) noexcept {
    if (name.empty() || name == "." || name == "..") {
        return false;
    }
    for (unsigned char c : name) {
        if (c < 0x20 || c >= 0x7F || c == '/' || c == '\\' || c == ':') {
            return false;
        }
    }
    return true;
}

}  // namespace

bool has_usable_game_input(const std::filesystem::path& game_dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(game_dir, ec)) {
        return false;
    }
    if (std::filesystem::is_regular_file(game_dir / "default.pe", ec) &&
        std::filesystem::is_directory(game_dir / "Media", ec)) {
        return true;
    }
    if (std::filesystem::is_regular_file(game_dir / "default.xex", ec) &&
        std::filesystem::is_directory(game_dir / "Media", ec)) {
        return true;
    }
    return !find_stfs_container(game_dir).empty();
}

bool decrypt_xex2_to_pe_bytes(const std::vector<uint8_t>& xex,
                              std::vector<uint8_t>& out_pe,
                              std::string* out_error) {
    out_pe.clear();
    if (xex.size() < 24 || std::memcmp(xex.data(), "XEX2", 4) != 0) {
        return set_err(out_error, "Intestazione XEX2 non valida");
    }

    const uint32_t pe_off = rd_be32(xex.data() + 8);
    const uint32_t sec_off = rd_be32(xex.data() + 16);
    const uint32_t opt_cnt = rd_be32(xex.data() + 20);
    if (pe_off > xex.size() ||
        static_cast<uint64_t>(sec_off) + 0x184ULL > xex.size() ||
        24ULL + static_cast<uint64_t>(opt_cnt) * 8ULL > xex.size()) {
        return set_err(out_error, "Intestazioni XEX2 troncate");
    }

    bool has_fmt = false;
    uint32_t fmt_off = 0;
    for (uint32_t i = 0; i < opt_cnt; ++i) {
        const uint32_t oid = rd_be32(xex.data() + 24U + i * 8U);
        const uint32_t oval = rd_be32(xex.data() + 28U + i * 8U);
        if (oid == 0x000003FFU) {
            fmt_off = oval;
            has_fmt = true;
            break;
        }
    }
    if (!has_fmt || static_cast<uint64_t>(fmt_off) + 8ULL > xex.size()) {
        return set_err(out_error, "File Format Info (0x000003FF) mancante o troncato nel XEX2");
    }

    const uint32_t sec_img_sz = rd_be32(xex.data() + sec_off + 4U);
    const uint8_t* enc_file_key = xex.data() + sec_off + 0x150U;

    const uint32_t info_sz = rd_be32(xex.data() + fmt_off);
    const uint16_t enc_type = rd_be16(xex.data() + fmt_off + 4U);
    const uint16_t comp_type = rd_be16(xex.data() + fmt_off + 6U);

    const uint8_t* raw_payload = xex.data() + pe_off;
    const size_t raw_payload_sz = xex.size() - pe_off;

    std::vector<uint8_t> decrypted_payload;
    const uint8_t* payload_ptr = raw_payload;
    size_t payload_sz = raw_payload_sz;

    if (enc_type == 1U) {
        uint8_t aes_key[16]{};
        if (!aes128_ecb_decrypt_block(kXex2RetailKey, enc_file_key, aes_key, out_error)) {
            return false;
        }
        if (!aes128_cbc_zero_iv_decrypt(aes_key, raw_payload, raw_payload_sz, decrypted_payload, out_error)) {
            return false;
        }
        payload_ptr = decrypted_payload.data();
        payload_sz = decrypted_payload.size();
    } else if (enc_type != 0U) {
        return set_err(out_error, "Tipo di cifratura XEX2 non supportato");
    }

    constexpr size_t kMaxPeBytes = 64U * 1024U * 1024U;
    if (comp_type == 1U) {
        if (info_sz < 8U || static_cast<uint64_t>(fmt_off) + info_sz > xex.size()) {
            return set_err(out_error, "Tabella blocchi compressi XEX2 non valida");
        }
        const uint32_t n_blocks = (info_sz - 8U) / 8U;
        size_t src_pos = 0;
        for (uint32_t b = 0; b < n_blocks; ++b) {
            const size_t entry_off = static_cast<size_t>(fmt_off) + 8U + static_cast<size_t>(b) * 8U;
            const uint32_t data_sz = rd_be32(xex.data() + entry_off);
            const uint32_t zero_sz = rd_be32(xex.data() + entry_off + 4U);
            if (static_cast<uint64_t>(src_pos) + data_sz > payload_sz) {
                return set_err(out_error, "Payload compresso XEX2 troncato");
            }
            if (out_pe.size() + static_cast<size_t>(data_sz) + static_cast<size_t>(zero_sz) > kMaxPeBytes) {
                return set_err(out_error, "Dimensione immagine PE decompressa oltre il limite");
            }
            out_pe.insert(out_pe.end(), payload_ptr + src_pos, payload_ptr + src_pos + data_sz);
            src_pos += data_sz;
            out_pe.insert(out_pe.end(), zero_sz, 0);
        }
    } else if (comp_type == 0U) {
        if (sec_img_sz == 0U || sec_img_sz > payload_sz || sec_img_sz > kMaxPeBytes) {
            return set_err(out_error, "Payload non compresso XEX2 non valido");
        }
        out_pe.assign(payload_ptr, payload_ptr + sec_img_sz);
    } else {
        return set_err(out_error, "Compressione XEX2 non supportata (atteso basic-block o raw)");
    }

    if (out_pe.size() < 0x400U || out_pe[0] != 'M' || out_pe[1] != 'Z') {
        return set_err(out_error, "Il file PE decriptato non inizia con intestazione MZ valida");
    }
    const uint32_t e_lfanew = rd_le32(out_pe.data() + 0x3CU);
    if (static_cast<uint64_t>(e_lfanew) + 4ULL > out_pe.size() ||
        std::memcmp(out_pe.data() + e_lfanew, "PE\0\0", 4) != 0) {
        return set_err(out_error, "Firma PE\\0\\0 non valida nell'immagine decriptata");
    }

    if (out_error) out_error->clear();
    return true;
}

bool extract_stfs_container(const std::filesystem::path& container_path,
                            const std::filesystem::path& output_dir,
                            std::string* out_error) {
    std::ifstream ifs(container_path, std::ios::binary);
    if (!ifs.is_open()) {
        return set_err(out_error, "Contenitore STFS non trovato: " + container_path.string());
    }

    std::vector<uint8_t> hdr(0xB000U, 0);
    if (!ifs.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()))) {
        return set_err(out_error, "Intestazione contenitore STFS troncata: " + container_path.string());
    }
    if (!is_stfs_magic(hdr.data())) {
        return set_err(out_error, "Formato contenitore non supportato (atteso LIVE, PIRS o CON )");
    }

    const uint32_t hdr_size = rd_be32(hdr.data() + 0x340U);
    const uint64_t base_offset = ((static_cast<uint64_t>(hdr_size) + 0xFFFULL) / kStfsBlockSize) * kStfsBlockSize;
    const uint8_t* vol = hdr.data() + 0x379U;
    const uint8_t flags = vol[2];
    const uint16_t ft_cnt = rd_le16(vol + 3);
    const uint32_t ft_start = static_cast<uint32_t>(vol[5]) |
                              (static_cast<uint32_t>(vol[6]) << 8U) |
                              (static_cast<uint32_t>(vol[7]) << 16U);
    const uint32_t alloc = rd_be32(vol + 0x1CU);
    const uint32_t per_t = (flags & 1U) ? 1U : 2U;
    const bool has_l1 = alloc > kStfsL0Group;
    const bool has_l2 = alloc > kStfsL1Group;

    auto data_raw_block = [&](uint32_t b) -> uint64_t {
        const uint64_t l0 = (b / kStfsL0Group) + 1ULL;
        const uint64_t l1 = (b / kStfsL1Group) + ((b >= kStfsL0Group && has_l1) ? 1ULL : 0ULL);
        const uint64_t l2 = (b / kStfsL2Group) + ((b >= kStfsL1Group && has_l2) ? 1ULL : 0ULL);
        return static_cast<uint64_t>(b) + (l0 + l1 + l2) * per_t;
    };

    auto data_block_offset = [&](uint32_t b) -> uint64_t {
        return base_offset + data_raw_block(b) * kStfsBlockSize;
    };

    auto next_block_in_chain = [&](uint32_t b) -> uint32_t {
        const uint32_t first_b = (b / kStfsL0Group) * kStfsL0Group;
        const uint64_t ht_off = base_offset + (data_raw_block(first_b) - per_t) * kStfsBlockSize;
        ifs.seekg(static_cast<std::streamoff>(ht_off + static_cast<uint64_t>(b % kStfsL0Group) * 0x18ULL + 0x15ULL),
                  std::ios::beg);
        uint8_t nb[3]{};
        if (!ifs.read(reinterpret_cast<char*>(nb), 3)) {
            return 0xFFFFFFU;
        }
        return (static_cast<uint32_t>(nb[0]) << 16U) |
               (static_cast<uint32_t>(nb[1]) << 8U) |
               static_cast<uint32_t>(nb[2]);
    };

    std::vector<uint8_t> ft_raw;
    {
        uint32_t b = ft_start;
        std::unordered_set<uint32_t> seen;
        while (b != 0xFFFFFFU && b < alloc && seen.insert(b).second && seen.size() <= ft_cnt) {
            ifs.seekg(static_cast<std::streamoff>(data_block_offset(b)), std::ios::beg);
            const size_t prev = ft_raw.size();
            ft_raw.resize(prev + kStfsBlockSize);
            if (!ifs.read(reinterpret_cast<char*>(ft_raw.data() + prev), static_cast<std::streamsize>(kStfsBlockSize))) {
                return set_err(out_error, "Errore lettura tabella file STFS");
            }
            b = next_block_in_chain(b);
        }
    }

    struct StfsEntry {
        uint32_t idx = 0;
        std::string name;
        bool is_dir = false;
        bool is_consec = false;
        uint32_t start_blk = 0;
        uint16_t path_ind = 0xFFFFU;
        uint32_t fsize = 0;
    };

    std::vector<StfsEntry> entries;
    std::unordered_map<uint32_t, size_t> idx_to_pos;
    const size_t raw_entries = ft_raw.size() / 0x40U;
    for (size_t i = 0; i < raw_entries; ++i) {
        const uint8_t* e = ft_raw.data() + i * 0x40U;
        if (e[0] == 0) {
            break;
        }
        const uint8_t name_flag = e[0x28];
        const size_t name_len = name_flag & 0x3FU;
        if (name_len == 0 || name_len > 0x28U) {
            return set_err(out_error, "Nome voce STFS non valido");
        }
        StfsEntry ent{};
        ent.idx = static_cast<uint32_t>(i);
        ent.name.assign(reinterpret_cast<const char*>(e), name_len);
        if (!is_safe_entry_name(ent.name)) {
            return set_err(out_error, "Percorso STFS non sicuro: " + ent.name);
        }
        ent.is_consec = (name_flag & 0x40U) != 0U;
        ent.is_dir = (name_flag & 0x80U) != 0U;
        ent.start_blk = static_cast<uint32_t>(e[0x2F]) |
                        (static_cast<uint32_t>(e[0x30]) << 8U) |
                        (static_cast<uint32_t>(e[0x31]) << 16U);
        ent.path_ind = rd_be16(e + 0x32U);
        ent.fsize = rd_be32(e + 0x34U);
        idx_to_pos[ent.idx] = entries.size();
        entries.push_back(std::move(ent));
    }

    auto build_rel_path = [&](const StfsEntry& ent, std::filesystem::path& out_rel) -> bool {
        std::vector<std::string> parts;
        parts.push_back(ent.name);
        uint16_t p = ent.path_ind;
        int guard = 0;
        while (p != 0xFFFFU) {
            auto it = idx_to_pos.find(p);
            if (it == idx_to_pos.end() || ++guard > 64) {
                return false;
            }
            const StfsEntry& parent = entries[it->second];
            parts.push_back(parent.name);
            p = parent.path_ind;
        }
        out_rel.clear();
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
            out_rel /= *it;
        }
        return true;
    };

    std::error_code ec;
    std::filesystem::create_directories(output_dir, ec);
    if (ec) {
        return set_err(out_error, "Impossibile creare la cartella di output: " + output_dir.string());
    }

    std::vector<uint8_t> buf(64U * kStfsBlockSize);
    for (const auto& ent : entries) {
        std::filesystem::path rel;
        if (!build_rel_path(ent, rel)) {
            return set_err(out_error, "Gerarchia directory STFS corrotta");
        }
        const std::filesystem::path target = output_dir / rel;
        if (ent.is_dir) {
            std::filesystem::create_directories(target, ec);
            if (ec) {
                return set_err(out_error, "Impossibile creare la sottocartella: " + target.string());
            }
            continue;
        }

        if (target.has_parent_path()) {
            std::filesystem::create_directories(target.parent_path(), ec);
        }
        std::ofstream ofs(target, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return set_err(out_error, "Impossibile scrivere il file estratto: " + target.string());
        }
        if (ent.fsize == 0U) {
            continue;
        }

        uint64_t remaining = ent.fsize;
        uint32_t b = ent.start_blk;
        if (ent.is_consec) {
            uint64_t rem_blocks = (remaining + kStfsBlockSize - 1ULL) / kStfsBlockSize;
            while (rem_blocks > 0) {
                if (b >= alloc) {
                    return set_err(out_error, "Blocco STFS fuori intervallo in: " + rel.string());
                }
                const uint64_t l0_rem = kStfsL0Group - (b % kStfsL0Group);
                const uint64_t chunk_blocks = std::min<uint64_t>({rem_blocks, l0_rem, 64ULL});
                const size_t to_read = static_cast<size_t>(std::min<uint64_t>(chunk_blocks * kStfsBlockSize, remaining));
                ifs.seekg(static_cast<std::streamoff>(data_block_offset(b)), std::ios::beg);
                if (!ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(to_read))) {
                    return set_err(out_error, "Errore lettura blocco STFS in: " + rel.string());
                }
                ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(to_read));
                if (!ofs.good()) {
                    return set_err(out_error, "Errore scrittura file estratto: " + target.string());
                }
                remaining -= to_read;
                rem_blocks -= chunk_blocks;
                b += static_cast<uint32_t>(chunk_blocks);
            }
        } else {
            std::unordered_set<uint32_t> seen;
            while (remaining > 0 && b != 0xFFFFFFU && b < alloc) {
                if (!seen.insert(b).second) {
                    return set_err(out_error, "Ciclo nella catena STFS per: " + rel.string());
                }
                const size_t to_read = static_cast<size_t>(std::min<uint64_t>(kStfsBlockSize, remaining));
                ifs.seekg(static_cast<std::streamoff>(data_block_offset(b)), std::ios::beg);
                if (!ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(to_read))) {
                    return set_err(out_error, "Errore lettura blocco concatenato STFS in: " + rel.string());
                }
                ofs.write(reinterpret_cast<const char*>(buf.data()), static_cast<std::streamsize>(to_read));
                if (!ofs.good()) {
                    return set_err(out_error, "Errore scrittura file estratto: " + target.string());
                }
                remaining -= to_read;
                if (remaining > 0) {
                    b = next_block_in_chain(b);
                }
            }
        }

        if (remaining != 0ULL) {
            return set_err(out_error, "Estrazione incompleta per: " + rel.string());
        }
    }

    if (out_error) out_error->clear();
    return true;
}

bool prepare_game_data_directory(const std::filesystem::path& game_dir,
                                 std::string* out_error) {
    std::error_code ec;
    const std::filesystem::path pe_path = game_dir / "default.pe";
    const std::filesystem::path xex_path = game_dir / "default.xex";
    const std::filesystem::path media_dir = game_dir / "Media";

    if (std::filesystem::is_regular_file(pe_path, ec) &&
        std::filesystem::is_directory(media_dir, ec)) {
        if (out_error) out_error->clear();
        return true;
    }

    if (!std::filesystem::is_regular_file(xex_path, ec) ||
        !std::filesystem::is_directory(media_dir, ec)) {
        const std::filesystem::path stfs_path = find_stfs_container(game_dir);
        if (!stfs_path.empty()) {
            if (!extract_stfs_container(stfs_path, game_dir, out_error)) {
                return false;
            }
        }
    }

    if (!std::filesystem::is_regular_file(pe_path, ec) &&
        std::filesystem::is_regular_file(xex_path, ec)) {
        std::vector<uint8_t> xex_bytes;
        std::vector<uint8_t> pe_bytes;
        if (!read_all_bytes(xex_path, xex_bytes, out_error)) {
            return false;
        }
        if (!decrypt_xex2_to_pe_bytes(xex_bytes, pe_bytes, out_error)) {
            return false;
        }
        if (!write_all_bytes_atomic(pe_path, pe_bytes, out_error)) {
            return false;
        }
    }

    if (!std::filesystem::is_regular_file(pe_path, ec) ||
        !std::filesystem::is_directory(media_dir, ec)) {
        return set_err(
            out_error,
            "File di gioco non trovati o incompleti nella cartella '" + game_dir.string() +
                "'. Copia in questa cartella il pacchetto XBLA originale (es. cartella 584109AA / file LIVE) "
                "oppure i file gia' estratti (default.xex e cartella Media).");
    }

    if (out_error) out_error->clear();
    return true;
}

}  // namespace wakfu
