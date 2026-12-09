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
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <sstream>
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

std::string path_to_utf8(const std::filesystem::path& p) {
    const std::wstring& w = p.native();
    if (w.empty()) {
        return {};
    }
    const int needed = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) {
        return p.string();
    }
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::string format_title_id_hex(uint32_t tid) {
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%08X", tid);
    return std::string(buf);
}

bool ascii_iequals(const std::string& a, const char* b) noexcept {
    if (!b) return false;
    const size_t n = std::strlen(b);
    if (a.size() != n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

std::filesystem::path find_child_ci(const std::filesystem::path& dir,
                                    const char* target_name,
                                    bool want_dir) {
    std::error_code ec;
    for (const auto& ent : std::filesystem::directory_iterator(
             dir, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (want_dir ? !ent.is_directory(ec) : !ent.is_regular_file(ec)) {
            continue;
        }
        if (ascii_iequals(path_to_utf8(ent.path().filename()), target_name)) {
            return ent.path();
        }
    }
    return {};
}

void cleanup_stale_tmp_files(const std::filesystem::path& dir) {
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec)) {
        return;
    }
    for (auto it = std::filesystem::recursive_directory_iterator(
             dir, std::filesystem::directory_options::skip_permission_denied, ec);
         it != std::filesystem::recursive_directory_iterator() && !ec;
         it.increment(ec)) {
        if (it.depth() > 6) {
            it.disable_recursion_pending();
            continue;
        }
        if (it->is_regular_file(ec) && it->path().extension() == L".tmp") {
            std::filesystem::remove(it->path(), ec);
            ec.clear();
        }
    }
}

std::string file_stat_token(const std::filesystem::path& p) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(p, ec);
    const auto mtime = std::filesystem::last_write_time(p, ec);
    if (ec) {
        return "0|0";
    }
    return std::to_string(static_cast<unsigned long long>(sz)) + "|" +
           std::to_string(static_cast<long long>(mtime.time_since_epoch().count()));
}

std::string compute_input_fingerprint(const std::filesystem::path& input_path) {
    std::error_code ec;
    std::filesystem::path canon = std::filesystem::weakly_canonical(input_path, ec);
    if (ec || canon.empty()) {
        canon = input_path.lexically_normal();
    }
    if (std::filesystem::is_regular_file(input_path, ec)) {
        return path_to_utf8(canon) + "|file|" + file_stat_token(input_path);
    }
    if (std::filesystem::is_directory(input_path, ec)) {
        const auto xex = find_child_ci(input_path, "default.xex", false);
        if (!xex.empty()) {
            return path_to_utf8(canon) + "|dir|xex|" + file_stat_token(xex);
        }
        const auto stfs = find_stfs_container(input_path);
        if (!stfs.empty()) {
            return path_to_utf8(canon) + "|dir|stfs|" + path_to_utf8(stfs) + "|" + file_stat_token(stfs);
        }
        return path_to_utf8(canon) + "|dir|empty";
    }
    return path_to_utf8(canon) + "|missing";
}

bool read_prep_marker(const std::filesystem::path& marker_path,
                      std::string& out_version,
                      std::string& out_source) {
    out_version.clear();
    out_source.clear();
    std::ifstream ifs(marker_path, std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }
    std::string line;
    while (std::getline(ifs, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) {
            line.pop_back();
        }
        if (line.rfind("version=", 0) == 0) {
            out_version = line.substr(8);
        } else if (line.rfind("source=", 0) == 0) {
            out_source = line.substr(7);
        }
    }
    return !out_version.empty();
}

bool write_prep_marker(const std::filesystem::path& marker_path,
                       const std::string& source_fingerprint,
                       std::string* out_error) {
    const std::string content = "version=1\nsource=" + source_fingerprint + "\n";
    const std::vector<uint8_t> bytes(content.begin(), content.end());
    return write_all_bytes_atomic(marker_path, bytes, out_error);
}

bool copy_directory_contents(const std::filesystem::path& src_dir,
                             const std::filesystem::path& dst_dir,
                             const PrepProgressCallback& progress,
                             float p_start,
                             float p_end,
                             std::string* out_error) {
    std::error_code ec;
    std::vector<std::filesystem::path> files;
    for (auto it = std::filesystem::recursive_directory_iterator(
             src_dir, std::filesystem::directory_options::skip_permission_denied, ec);
         it != std::filesystem::recursive_directory_iterator() && !ec;
         it.increment(ec)) {
        if (it->is_regular_file(ec)) {
            files.push_back(it->path());
        }
    }
    if (ec) {
        return set_err(out_error, "Failed scanning source directory: " + path_to_utf8(src_dir));
    }

    std::filesystem::create_directories(dst_dir, ec);
    if (ec) {
        return set_err(out_error, "Failed creating destination folder: " + path_to_utf8(dst_dir));
    }

    const size_t total = std::max<size_t>(files.size(), 1U);
    auto last_report = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    for (size_t i = 0; i < files.size(); ++i) {
        const auto rel = std::filesystem::relative(files[i], src_dir, ec);
        if (ec || rel.empty()) {
            return set_err(out_error, "Failed resolving relative path for: " + path_to_utf8(files[i]));
        }
        const auto target = dst_dir / rel;
        if (target.has_parent_path()) {
            std::filesystem::create_directories(target.parent_path(), ec);
        }
        std::filesystem::copy_file(files[i], target, std::filesystem::copy_options::overwrite_existing, ec);
        if (ec) {
            return set_err(out_error, "Failed copying game asset: " + path_to_utf8(rel));
        }
        if (progress) {
            const auto now = std::chrono::steady_clock::now();
            if (i + 1U == files.size() || now - last_report >= std::chrono::milliseconds(150)) {
                last_report = now;
                const float frac = static_cast<float>(i + 1U) / static_cast<float>(total);
                progress(p_start + (p_end - p_start) * frac, "Copying game assets");
            }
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

bool read_stfs_title_id(const std::filesystem::path& stfs_path,
                        uint32_t& out_title_id,
                        std::string* out_error) {
    out_title_id = 0U;
    std::ifstream ifs(stfs_path, std::ios::binary);
    if (!ifs.is_open()) {
        return set_err(out_error, "Could not open package file: " + path_to_utf8(stfs_path));
    }
    std::vector<uint8_t> hdr(0x400U, 0);
    if (!ifs.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(hdr.size()))) {
        return set_err(out_error, "File is too small to be an Xbox 360 STFS package.");
    }
    if (!is_stfs_magic(hdr.data())) {
        return set_err(out_error, "Unsupported file format (expected an Xbox 360 LIVE, PIRS, or CON package).");
    }
    out_title_id = rd_be32(hdr.data() + 0x360U);
    if (out_error) out_error->clear();
    return true;
}

bool read_xex2_title_id(const std::filesystem::path& xex_path,
                        uint32_t& out_title_id,
                        std::string* out_error) {
    out_title_id = 0U;
    std::ifstream ifs(xex_path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return set_err(out_error, "Could not open default.xex: " + path_to_utf8(xex_path));
    }
    const std::streamoff total_sz = ifs.tellg();
    if (total_sz < 24) {
        return set_err(out_error, "default.xex is too small or corrupted.");
    }
    const size_t read_sz = static_cast<size_t>(std::min<std::streamoff>(total_sz, 0x100000LL));
    std::vector<uint8_t> hdr(read_sz);
    ifs.seekg(0, std::ios::beg);
    if (!ifs.read(reinterpret_cast<char*>(hdr.data()), static_cast<std::streamsize>(read_sz))) {
        return set_err(out_error, "Failed reading default.xex header.");
    }
    if (std::memcmp(hdr.data(), "XEX2", 4) != 0) {
        return set_err(out_error, "default.xex does not have a valid XEX2 header.");
    }
    const uint32_t opt_cnt = rd_be32(hdr.data() + 20U);
    if (24ULL + static_cast<uint64_t>(opt_cnt) * 8ULL > hdr.size()) {
        return set_err(out_error, "Truncated XEX2 optional headers in default.xex.");
    }
    for (uint32_t i = 0; i < opt_cnt; ++i) {
        const uint32_t oid = rd_be32(hdr.data() + 24U + i * 8U);
        const uint32_t oval = rd_be32(hdr.data() + 28U + i * 8U);
        if (oid == 0x00040006U) {  // ExecutionInfo
            if (static_cast<uint64_t>(oval) + 24ULL > hdr.size()) {
                return set_err(out_error, "Truncated ExecutionInfo header in default.xex.");
            }
            out_title_id = rd_be32(hdr.data() + oval + 12U);
            if (out_error) out_error->clear();
            return true;
        }
    }
    return set_err(out_error, "ExecutionInfo (Title ID) missing in default.xex.");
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
                            std::string* out_error,
                            const PrepProgressCallback& progress) {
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
    const size_t total_entries = std::max<size_t>(entries.size(), 1U);
    auto last_progress_tick = std::chrono::steady_clock::now() - std::chrono::seconds(1);
    for (size_t ent_i = 0; ent_i < entries.size(); ++ent_i) {
        const auto& ent = entries[ent_i];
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
        if (progress) {
            const auto now = std::chrono::steady_clock::now();
            if (ent_i + 1U == entries.size() || now - last_progress_tick >= std::chrono::milliseconds(150)) {
                last_progress_tick = now;
                const float frac = static_cast<float>(ent_i + 1U) / static_cast<float>(total_entries);
                progress(0.15f + 0.70f * frac, "Extracting Xbox 360 package");
            }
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

PrepareResult prepare_game_from_input(const std::filesystem::path& input_path,
                                      const std::filesystem::path& out_game_dir,
                                      const PrepProgressCallback& progress) {
    PrepareResult res{};
    if (out_game_dir.empty()) {
        res.message = "Destination game directory is empty.";
        return res;
    }

    std::error_code ec;
    cleanup_stale_tmp_files(out_game_dir);

    const std::filesystem::path out_pe = out_game_dir / "default.pe";
    const std::filesystem::path out_xex = out_game_dir / "default.xex";
    const std::filesystem::path out_media = out_game_dir / "Media";
    const std::filesystem::path marker_path = out_game_dir / ".wakfu_prepared_v1";

    const bool has_ready =
        std::filesystem::is_regular_file(out_pe, ec) &&
        std::filesystem::is_regular_file(out_xex, ec) &&
        std::filesystem::is_directory(out_media, ec);

    std::string marker_ver;
    std::string marker_src;
    const bool has_marker = read_prep_marker(marker_path, marker_ver, marker_src);

    if (input_path.empty()) {
        if (has_ready && has_marker && marker_ver == "1") {
            res.ok = true;
            res.already_built = true;
            res.message = "Already built";
            return res;
        }
        if (std::filesystem::is_regular_file(out_xex, ec) &&
            std::filesystem::is_directory(out_media, ec)) {
            uint32_t tid = 0U;
            std::string err;
            if (!read_xex2_title_id(out_xex, tid, &err)) {
                res.message = err;
                return res;
            }
            if (tid != kWakfuTitleId) {
                res.message = "Found Xbox 360 Title ID " + format_title_id_hex(tid) +
                              ", expected 584109AA (Islands of Wakfu).";
                return res;
            }
            if (!std::filesystem::is_regular_file(out_pe, ec)) {
                if (progress) progress(0.50f, "Decrypting default.xex");
                std::vector<uint8_t> xex_bytes;
                std::vector<uint8_t> pe_bytes;
                if (!read_all_bytes(out_xex, xex_bytes, &err) ||
                    !decrypt_xex2_to_pe_bytes(xex_bytes, pe_bytes, &err) ||
                    !write_all_bytes_atomic(out_pe, pe_bytes, &err)) {
                    res.message = err;
                    return res;
                }
            }
            if (!write_prep_marker(marker_path, "kept", &err)) {
                res.message = err;
                return res;
            }
            res.ok = true;
            res.already_built = false;
            res.message = "Ready";
            return res;
        }
        res.message = "Prepared game data is missing and no source copy was provided.";
        return res;
    }

    const std::string fingerprint = compute_input_fingerprint(input_path);
    if (has_ready && has_marker && marker_ver == "1" && marker_src == fingerprint) {
        res.ok = true;
        res.already_built = true;
        res.message = "Already built";
        return res;
    }

    // Remove previous completion marker so a cancelled run is never treated as ready.
    std::filesystem::remove(marker_path, ec);
    ec.clear();

    if (!std::filesystem::exists(input_path, ec)) {
        res.wrong_input = true;
        res.message = "The selected game file or folder does not exist.";
        return res;
    }

    if (progress) {
        progress(0.05f, "Checking Islands of Wakfu game files");
    }

    std::string err;
    if (std::filesystem::is_regular_file(input_path, ec)) {
        uint32_t tid = 0U;
        if (!read_stfs_title_id(input_path, tid, &err)) {
            res.wrong_input = true;
            res.message = err;
            return res;
        }
        if (tid != kWakfuTitleId) {
            res.wrong_input = true;
            res.message = "That Xbox 360 package is Title ID " + format_title_id_hex(tid) +
                          ", not Islands of Wakfu (584109AA).";
            return res;
        }
        if (!extract_stfs_container(input_path, out_game_dir, &err, progress)) {
            res.message = err;
            return res;
        }
    } else if (std::filesystem::is_directory(input_path, ec)) {
        const auto src_xex = find_child_ci(input_path, "default.xex", false);
        const auto src_media = find_child_ci(input_path, "Media", true);
        if (!src_xex.empty() && !src_media.empty()) {
            uint32_t tid = 0U;
            if (!read_xex2_title_id(src_xex, tid, &err)) {
                res.wrong_input = true;
                res.message = err;
                return res;
            }
            if (tid != kWakfuTitleId) {
                res.wrong_input = true;
                res.message = "That extracted folder is Title ID " + format_title_id_hex(tid) +
                              ", not Islands of Wakfu (584109AA).";
                return res;
            }

            std::filesystem::create_directories(out_game_dir, ec);
            std::filesystem::path src_canon = std::filesystem::weakly_canonical(input_path, ec);
            std::filesystem::path dst_canon = std::filesystem::weakly_canonical(out_game_dir, ec);
            if (src_canon.empty() || dst_canon.empty() || src_canon != dst_canon) {
                if (progress) progress(0.10f, "Copying default.xex");
                std::filesystem::copy_file(
                    src_xex, out_xex, std::filesystem::copy_options::overwrite_existing, ec);
                if (ec) {
                    res.message = "Failed copying default.xex to " + path_to_utf8(out_xex);
                    return res;
                }
                if (!copy_directory_contents(src_media, out_media, progress, 0.15f, 0.85f, &err)) {
                    res.message = err;
                    return res;
                }
            }
        } else {
            const auto stfs_path = find_stfs_container(input_path);
            if (stfs_path.empty()) {
                res.wrong_input = true;
                res.message = "Folder does not contain default.xex and Media, or an Islands of Wakfu Xbox 360 package (LIVE/PIRS/CON).";
                return res;
            }
            uint32_t tid = 0U;
            if (!read_stfs_title_id(stfs_path, tid, &err)) {
                res.wrong_input = true;
                res.message = err;
                return res;
            }
            if (tid != kWakfuTitleId) {
                res.wrong_input = true;
                res.message = "That Xbox 360 package is Title ID " + format_title_id_hex(tid) +
                              ", not Islands of Wakfu (584109AA).";
                return res;
            }
            if (!extract_stfs_container(stfs_path, out_game_dir, &err, progress)) {
                res.message = err;
                return res;
            }
        }
    } else {
        res.wrong_input = true;
        res.message = "Unsupported input path type. Choose the XBLA package file or extracted folder.";
        return res;
    }

    if (!std::filesystem::is_regular_file(out_xex, ec) ||
        !std::filesystem::is_directory(out_media, ec)) {
        res.wrong_input = true;
        res.message = "Extracted files are incomplete: default.xex or Media folder is missing.";
        return res;
    }

    {
        uint32_t tid = 0U;
        if (!read_xex2_title_id(out_xex, tid, &err)) {
            res.wrong_input = true;
            res.message = err;
            return res;
        }
        if (tid != kWakfuTitleId) {
            res.wrong_input = true;
            res.message = "default.xex is Title ID " + format_title_id_hex(tid) +
                          ", not Islands of Wakfu (584109AA).";
            return res;
        }
    }

    if (progress) {
        progress(0.90f, "Decrypting default.xex");
    }
    {
        std::vector<uint8_t> xex_bytes;
        std::vector<uint8_t> pe_bytes;
        if (!read_all_bytes(out_xex, xex_bytes, &err) ||
            !decrypt_xex2_to_pe_bytes(xex_bytes, pe_bytes, &err) ||
            !write_all_bytes_atomic(out_pe, pe_bytes, &err)) {
            res.message = err;
            return res;
        }
    }

    if (progress) {
        progress(0.98f, "Verifying prepared game files");
    }
    if (!std::filesystem::is_regular_file(out_pe, ec) ||
        !std::filesystem::is_regular_file(out_xex, ec) ||
        !std::filesystem::is_directory(out_media, ec)) {
        res.message = "Verification failed: prepared game files are incomplete.";
        return res;
    }

    if (!write_prep_marker(marker_path, fingerprint, &err)) {
        res.message = err;
        return res;
    }

    res.ok = true;
    res.already_built = false;
    res.message = "Ready";
    return res;
}

}  // namespace wakfu
