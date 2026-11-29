// SPDX-License-Identifier: GPL-3.0-or-later
//
// Moonlight 配对协议实现 + 服务端证书指纹固定（TOFU）。
// 协议依据见 pairing.h 顶部注释与各阶段旁的 nvhttp.cpp 行号。
#include "pairing.h"
#include "xml_util.h"

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rand.h>
#include <openssl/x509.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <utility>

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace tg {
namespace sunshine {
namespace {

using Bytes = std::vector<uint8_t>;
using Clock = std::chrono::steady_clock;
using X509Ptr = std::unique_ptr<X509, decltype(&X509_free)>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)>;

constexpr size_t kAesKeySize = 16;
constexpr size_t kGen7HashLength = 32;  // moonlight-qt nvpairingmanager.cpp:246-259

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error(message);
}

std::string openssl_error_text(const std::string& what) {
    std::string message = what;
    char buffer[256];
    unsigned long code = 0;
    while ((code = ERR_get_error()) != 0) {
        ERR_error_string_n(code, buffer, sizeof(buffer));
        message += ": ";
        message += buffer;
    }
    return message;
}

Bytes bytes_of(const std::string& text) {
    return Bytes(text.begin(), text.end());
}

std::string string_of(const Bytes& data) {
    return std::string(data.begin(), data.end());
}

Bytes random_bytes(size_t count) {
    Bytes out(count);
    if (count != 0 && RAND_bytes(out.data(), static_cast<int>(count)) != 1) {
        fail(openssl_error_text("生成随机数失败"));
    }
    return out;
}

std::string to_hex_lower(const uint8_t* data, size_t length) {
    static const char* kHex = "0123456789abcdef";
    std::string out;
    out.reserve(length * 2);
    for (size_t i = 0; i < length; ++i) {
        out.push_back(kHex[data[i] >> 4]);
        out.push_back(kHex[data[i] & 0x0F]);
    }
    return out;
}

std::string to_hex_lower(const Bytes& data) {
    return to_hex_lower(data.data(), data.size());
}

int hex_value(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

Bytes hex_to_bytes(const std::string& hex) {
    if (hex.size() % 2 != 0) {
        fail("十六进制字符串长度为奇数");
    }
    Bytes out;
    out.reserve(hex.size() / 2);
    for (size_t i = 0; i < hex.size(); i += 2) {
        int high = hex_value(hex[i]);
        int low = hex_value(hex[i + 1]);
        if (high < 0 || low < 0) {
            fail("十六进制字符串包含非法字符");
        }
        out.push_back(static_cast<uint8_t>((high << 4) | low));
    }
    return out;
}

// 只保留十六进制数字并转大写，便于忽略冒号/空白/大小写比较指纹。
std::string normalize_fingerprint(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (unsigned char c : text) {
        if (std::isxdigit(c)) {
            out.push_back(static_cast<char>(std::toupper(c)));
        }
    }
    return out;
}

std::string format_digest(const Bytes& digest) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(digest.size() * 3);
    for (size_t i = 0; i < digest.size(); ++i) {
        if (i != 0) {
            out.push_back(':');
        }
        out.push_back(kHex[digest[i] >> 4]);
        out.push_back(kHex[digest[i] & 0x0F]);
    }
    return out;
}

std::string trim(const std::string& value) {
    const char* spaces = " \t\r\n";
    size_t begin = value.find_first_not_of(spaces);
    if (begin == std::string::npos) {
        return {};
    }
    size_t end = value.find_last_not_of(spaces);
    return value.substr(begin, end - begin + 1);
}

std::string percent_encode(const std::string& value) {
    static const char* kHex = "0123456789ABCDEF";
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('%');
            out.push_back(kHex[c >> 4]);
            out.push_back(kHex[c & 0x0F]);
        }
    }
    return out;
}

Bytes digest_sha256(const Bytes& data) {
    Bytes digest(EVP_MAX_MD_SIZE);
    unsigned int length = 0;
    if (EVP_Digest(data.data(), data.size(), digest.data(), &length, EVP_sha256(), nullptr) != 1) {
        fail(openssl_error_text("计算 SHA-256 失败"));
    }
    digest.resize(length);
    return digest;
}

X509Ptr parse_cert_pem(const std::string& pem) {
    BIO* bio = BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size()));
    if (bio == nullptr) {
        fail(openssl_error_text("BIO_new 失败"));
    }
    X509* cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (cert == nullptr) {
        fail(openssl_error_text("解析 PEM 证书失败"));
    }
    return X509Ptr(cert, X509_free);
}

// crypto.cpp:388-395：X509 签名取 signature BIT STRING 的原始字节。
Bytes cert_signature(X509* cert) {
    const ASN1_BIT_STRING* signature = nullptr;
    X509_get0_signature(&signature, nullptr, cert);
    if (signature == nullptr || signature->data == nullptr || signature->length <= 0) {
        fail("证书缺少签名");
    }
    return Bytes(signature->data, signature->data + signature->length);
}

std::string cert_fingerprint(X509* cert) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int length = 0;
    if (X509_digest(cert, EVP_sha256(), digest, &length) != 1) {
        fail(openssl_error_text("计算证书 SHA-256 指纹失败"));
    }
    return format_digest(Bytes(digest, digest + length));
}

bool verify_signature_sha256(X509* cert, const Bytes& data, const Bytes& signature) {
    EVP_PKEY* public_key = X509_get0_pubkey(cert);
    if (public_key == nullptr) {
        ERR_clear_error();
        return false;
    }
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (context == nullptr) {
        ERR_clear_error();
        return false;
    }
    bool ok = EVP_DigestVerifyInit(context, nullptr, EVP_sha256(), nullptr, public_key) == 1 &&
              EVP_DigestVerifyUpdate(context, data.data(), data.size()) == 1 &&
              EVP_DigestVerifyFinal(context, signature.data(), signature.size()) == 1;
    EVP_MD_CTX_free(context);
    // 验签失败会往错误队列塞内容，清掉以免污染后续 TLS 错误信息。
    ERR_clear_error();
    return ok;
}

bool verify_self_signed(X509* cert) {
    EVP_PKEY* public_key = X509_get0_pubkey(cert);
    if (public_key == nullptr) {
        ERR_clear_error();
        return false;
    }
    int result = X509_verify(cert, public_key);
    ERR_clear_error();
    return result == 1;
}

PkeyPtr load_private_key(const std::string& path) {
    FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        fail("无法打开客户端私钥 " + path + ": " + std::strerror(errno));
    }
    EVP_PKEY* key = PEM_read_PrivateKey(file, nullptr, nullptr, nullptr);
    std::fclose(file);
    if (key == nullptr) {
        fail(openssl_error_text("解析客户端私钥失败: " + path));
    }
    return PkeyPtr(key, EVP_PKEY_free);
}

Bytes sign_sha256(EVP_PKEY* key, const Bytes& data) {
    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (context == nullptr) {
        fail(openssl_error_text("EVP_MD_CTX_new 失败"));
    }
    size_t length = 0;
    bool ok = EVP_DigestSignInit(context, nullptr, EVP_sha256(), nullptr, key) == 1 &&
              EVP_DigestSignUpdate(context, data.data(), data.size()) == 1 &&
              EVP_DigestSignFinal(context, nullptr, &length) == 1 && length > 0;
    Bytes signature(length);
    ok = ok && EVP_DigestSignFinal(context, signature.data(), &length) == 1;
    EVP_MD_CTX_free(context);
    if (!ok) {
        fail(openssl_error_text("RSA-SHA256 签名失败"));
    }
    signature.resize(length);
    return signature;
}

enum FileState {
    FileMissing = 0,
    FileExists = 1,
    FileError = 2
};

FileState file_state(const std::string& path) {
    struct stat info {};
    if (::stat(path.c_str(), &info) == 0) {
        return FileExists;
    }
    return errno == ENOENT ? FileMissing : FileError;
}

bool read_file_text(const std::string& path, std::string* out) {
    std::ifstream in(path.c_str(), std::ios::binary);
    if (!in) {
        return false;
    }
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        return false;
    }
    out->swap(data);
    return true;
}

// 记录文本规范化：剥掉文件开头的 UTF-8 BOM；行边界只认 LF 与 CRLF。
// 出现裸 CR（不在 CRLF 里）→ false，表示元数据行边界无法可靠确定，
// 调用方必须按“归属不可确认”处理（不使用、不覆盖、不删除）。
bool normalize_pin_record_text(std::string* text) {
    if (text->size() >= 3 && static_cast<unsigned char>((*text)[0]) == 0xEF &&
        static_cast<unsigned char>((*text)[1]) == 0xBB &&
        static_cast<unsigned char>((*text)[2]) == 0xBF) {
        text->erase(0, 3);
    }
    const size_t length = text->size();
    for (size_t i = 0; i < length; ++i) {
        if ((*text)[i] != '\r') {
            continue;
        }
        if (i + 1 >= length || (*text)[i + 1] != '\n') {
            return false;
        }
        ++i;  // 跳过 CRLF 的 LF
    }
    return true;
}

std::string sanitize_path_component(const std::string& value) {
    std::string out;
    out.reserve(value.size());
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_') {
            out.push_back(static_cast<char>(c));
        } else {
            // IPv6 冒号、路径分隔符等一律替换，避免越出状态目录。
            out.push_back('_');
        }
    }
    return out.empty() ? "_" : out;
}

std::string join_state_dir(const std::string& state_dir, const std::string& name) {
    // 本目标编译选项是 gnu++11，没有 <filesystem>，按目录 + 文件名拼接。
    if (state_dir.empty()) {
        return name;
    }
    if (state_dir.back() == '/') {
        return state_dir + name;
    }
    return state_dir + "/" + name;
}

bool valid_https_port(long value) {
    return value > 0 && value <= 65535;
}

bool all_digits(const std::string& text) {
    return !text.empty() &&
           std::all_of(text.begin(), text.end(),
                       [](unsigned char c) { return std::isdigit(c) != 0; });
}

bool ends_with(const std::string& text, const char* suffix) {
    const size_t length = std::strlen(suffix);
    return text.size() >= length && text.compare(text.size() - length, length, suffix) == 0;
}

std::string directory_prefix(const std::string& state_dir) {
    if (state_dir.empty()) {
        return {};
    }
    return state_dir.back() == '/' ? state_dir : state_dir + "/";
}

// 新记录独立命名空间：<state_dir>/pins/。文件名用「长度前缀 + 百分号编码」对 host
// 做无歧义编码（不会把 '/' 折叠成 '_'）；编码后过长时退回 SHA-256 形式。两种形式
// 都只作文件名，文件内的 host= 才是权威绑定，读取/遗忘都会逐字节核对。
std::string pins_directory(const std::string& state_dir) {
    return join_state_dir(state_dir, "pins");
}

std::string pin_primary_record_path(const std::string& state_dir, const std::string& host) {
    return join_state_dir(pins_directory(state_dir), "h-" + std::to_string(host.size()) + "-" +
                                                         percent_encode(host) + ".pin");
}

// host 的文件名编码（pin 记录与主机专属身份文件共用）：
// h-<字节长度>-<百分号编码>；编码后超过 max_encoded 时退回
// x-<字节长度>-<sha256(host)>（不会出现路径分隔符折叠）。
std::string host_filename_tag(const std::string& host, size_t max_encoded) {
    const std::string encoded = percent_encode(host);
    if (encoded.size() <= max_encoded) {
        return "h-" + std::to_string(host.size()) + "-" + encoded;
    }
    return "x-" + std::to_string(host.size()) + "-" +
           to_hex_lower(digest_sha256(bytes_of(host)));
}

std::string pin_record_path(const std::string& state_dir, const std::string& host) {
    // h-<长度>-<百分号编码>.pin；长度 ≤ 244 字节（NAME_MAX 255）。
    return join_state_dir(pins_directory(state_dir), host_filename_tag(host, 244) + ".pin");
}

// 专用身份文件名比 pin 多 "identity-" 前缀与 ".crt"/".key" 后缀，编码阈值相应收紧。
std::string host_identity_path(const std::string& state_dir, const std::string& host,
                               const char* suffix) {
    return join_state_dir(state_dir, "identity-" + host_filename_tag(host, 232) + suffix);
}


// 旧命名 server-<host>-<port>.pem/.sha256 的归属只有在这个 host 的字节全部落在
// 旧 sanitize 的“不变集合”（字母数字 . -）时才可解析：任何会被折叠成 '_' 的字符
// （IPv6 冒号、下划线等）都可能与另一个 host 撞名，此时一律不读、不迁、不删。
bool legacy_host_resolvable(const std::string& host) {
    if (host.empty() || host.find('_') != std::string::npos) {
        return false;
    }
    for (unsigned char c : host) {
        if (!(std::isalnum(c) || c == '.' || c == '-')) {
            return false;
        }
    }
    return sanitize_path_component(host) == host;
}

struct LegacyPinGroup {
    std::string base;
    std::string cert_path;    // 空 = 缺 .pem（残件）
    std::string sha256_path;  // 空 = 缺 .sha256（残件）
    uint16_t port = 0;
    bool complete() const { return !cert_path.empty() && !sha256_path.empty(); }
};

// 旧命名解析规则（写死）：
//   server-<host>-<port>.pem + 同名 .sha256 才是旧记录；
//   <port> 取文件名 stem 末尾的连续数字组（1..5 位、1..65535），其前的 '-' 之前
//   全部是 host。只把成对存在的两个文件当作旧记录；缺一半的是残件（不使用；
//   删除时可清理但计为“部分清理”）。
//   中间版本曾写过的 host-only 命名 server-<host>.pem 从未发布，不识别：按上面的
//   规则，server-a-47984.* 归 host "a" 端口 47984；server-a.* 因末尾不是数字组
//   而被忽略。
// 返回 false 只表示目录枚举本身失败（I/O 错误），不表示“没有旧记录”。
bool list_legacy_pin_groups(const std::string& state_dir, const std::string& host,
                            std::vector<LegacyPinGroup>* groups) {
    groups->clear();
    if (!legacy_host_resolvable(host)) {
        return true;
    }
    const std::string open_dir = state_dir.empty() ? std::string(".") : state_dir;
    DIR* directory = ::opendir(open_dir.c_str());
    if (directory == nullptr) {
        return errno == ENOENT;
    }
    const std::string dir_prefix = directory_prefix(state_dir);
    const std::string prefix = "server-";
    std::map<std::string, LegacyPinGroup> found;
    bool read_failed = false;
    for (;;) {
        errno = 0;
        struct dirent* entry = ::readdir(directory);
        if (entry == nullptr) {
            // 只有 errno 非零才是真正的读目录错误；EOF 是正常结束，继续做后处理。
            read_failed = errno != 0;
            break;
        }
        const std::string name = entry->d_name;
        std::string stem = name;
        if (ends_with(name, ".pem")) {
            stem = name.substr(0, name.size() - 4);
        } else if (ends_with(name, ".sha256")) {
            stem = name.substr(0, name.size() - 7);
        } else {
            continue;  // 包括 .tmp-* 残件：不参与旧记录识别，也不会被删除逻辑误删
        }
        if (stem.size() <= prefix.size() || stem.compare(0, prefix.size(), prefix) != 0) {
            continue;
        }
        const size_t dash = stem.rfind('-');
        // host 至少 1 字节，端口至少 1 位。
        if (dash == std::string::npos || dash <= prefix.size()) {
            continue;
        }
        const std::string port_text = stem.substr(dash + 1);
        if (port_text.size() < 1 || port_text.size() > 5 || !all_digits(port_text)) {
            continue;  // 末尾不是数字组：不是旧命名（例如未发布的 server-<host>.pem）
        }
        const long port = std::strtol(port_text.c_str(), nullptr, 10);
        if (!valid_https_port(port)) {
            continue;
        }
        const std::string file_host = stem.substr(prefix.size(), dash - prefix.size());
        if (file_host != host) {
            continue;
        }
        LegacyPinGroup& group = found[stem];
        group.base = stem;
        group.port = static_cast<uint16_t>(port);
        if (ends_with(name, ".pem")) {
            group.cert_path = dir_prefix + name;
        } else {
            group.sha256_path = dir_prefix + name;
        }
    }
    ::closedir(directory);
    if (read_failed) {
        return false;
    }
    for (const auto& entry : found) {
        groups->push_back(entry.second);
    }
    return true;
}

// ---- 原子写入 ----
// 新 pin 是单个记录文件：写临时文件并 fsync，随后一次 rename 发布，再 fsync
// pins 目录与状态目录。读者要么看到旧记录，要么看到完整的新记录。
struct TempFile {
    std::string path;
    int fd = -1;
};

void remove_temp_file(TempFile& file) {
    if (file.fd >= 0) {
        ::close(file.fd);
        file.fd = -1;
    }
    if (!file.path.empty()) {
        ::unlink(file.path.c_str());
        file.path.clear();
    }
}

// 目标文件所在目录（目标总是「目录/文件名」或裸文件名；裸名按当前目录处理）。
std::string directory_of(const std::string& path) {
    const size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) {
        return ".";
    }
    if (slash == 0) {
        return "/";
    }
    return path.substr(0, slash);
}

TempFile create_temp_file(const std::string& target, mode_t mode = 0644) {
    TempFile file;
    // 固定短临时名（与目标同目录，保证 rename 仍在同一文件系统内原子发布）：
    // 目标文件名本身可接近 NAME_MAX（pin 记录 ≤254 字节、主机身份 ≤251 字节），
    // 再追加 ".tmp.XXXXXX" 会超过 NAME_MAX，使提交/轮换必然失败。
    const std::string pattern = directory_of(target) + "/.tmp-XXXXXX";
    std::vector<char> buffer(pattern.begin(), pattern.end());
    buffer.push_back('\0');
    const int fd = ::mkstemp(buffer.data());
    if (fd < 0) {
        fail("无法创建 " + target + " 的临时文件: " + std::strerror(errno));
    }
    file.fd = fd;
    file.path.assign(buffer.data());
    if (::fchmod(fd, mode) != 0) {
        const int saved = errno;
        remove_temp_file(file);
        fail("设置 " + target + " 的临时文件权限失败: " + std::strerror(saved));
    }
    return file;
}

void write_temp_file(TempFile& file, const std::string& data) {
    size_t written = 0;
    while (written < data.size()) {
        const ssize_t count = ::write(file.fd, data.data() + written, data.size() - written);
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int saved = errno;
            remove_temp_file(file);
            fail("写入 " + file.path + " 失败: " + std::strerror(saved));
        }
        written += static_cast<size_t>(count);
    }
    if (::fsync(file.fd) != 0) {
        const int saved = errno;
        remove_temp_file(file);
        fail("同步 " + file.path + " 失败: " + std::strerror(saved));
    }
    ::close(file.fd);
    file.fd = -1;
}

void ensure_directory(const std::string& path) {
    if (::mkdir(path.c_str(), 0755) == 0) {
        return;
    }
    if (errno == EEXIST) {
        struct stat info {};
        if (::stat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
            return;
        }
        fail(path + " 已存在但不是目录");
    }
    fail("创建目录 " + path + " 失败: " + std::strerror(errno));
}

void fsync_directory(const std::string& path) {
    const std::string target = path.empty() ? std::string(".") : path;
    const int fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) {
        fail("无法打开目录 " + target + ": " + std::strerror(errno));
    }
    if (::fsync(fd) != 0) {
        const int saved = errno;
        ::close(fd);
        fail("同步目录 " + target + " 失败: " + std::strerror(saved));
    }
    ::close(fd);
}

// 单文件记录：前三行是元数据，随后是服务端证书 PEM。host= 是权威归属绑定。
std::string serialize_pin_record(const std::string& host, uint16_t port,
                                 const std::string& sha256, const std::string& cert_pem) {
    if (host.find('\n') != std::string::npos || host.find('\r') != std::string::npos) {
        fail("拒绝写入含换行的 host");
    }
    std::string text = "host=" + host + "\n";
    text += "port=" + std::to_string(port) + "\n";
    text += "sha256=" + sha256 + "\n";
    text += cert_pem;
    if (text.empty() || text.back() != '\n') {
        text += "\n";
    }
    return text;
}

// 只把“整行以 -----BEGIN CERTIFICATE----- 开头”的行视为 PEM 起点（行首锚定；
// 行尾允许 CR/LF）。元数据值中间出现该子串不算，避免把后面的真正 host= 行
// 当成 PEM 内容而漏扫。没有 PEM 时返回 text.size()。
const char kPinPemBegin[] = "-----BEGIN CERTIFICATE-----";

size_t find_pin_pem_offset(const std::string& text) {
    const size_t marker_length = std::strlen(kPinPemBegin);
    size_t line_begin = 0;
    for (;;) {
        size_t line_end = text.find('\n', line_begin);
        if (line_end == std::string::npos) {
            line_end = text.size();
        }
        size_t content_end = line_end;
        if (content_end > line_begin && text[content_end - 1] == '\r') {
            --content_end;
        }
        if (content_end - line_begin >= marker_length &&
            text.compare(line_begin, marker_length, kPinPemBegin) == 0) {
            return line_begin;
        }
        if (line_end == text.size()) {
            break;
        }
        line_begin = line_end + 1;
    }
    return text.size();
}

// 只扫描元数据里的 host=（行首锚定的 PEM 起点之前；没有 PEM 时看整个文本），
// 不要求 port/sha/PEM 合法。返回出现次数：0 / 1 / 多次。
// 出现多于一个 host= 行（无论值是否相同）一律视为归属冲突：不使用、不覆盖、
// 不删除。单条但值为空则视为“读不出 host=”。
enum PinHostScanResult {
    PinHostScanMissing = 0,
    PinHostScanSingle = 1,
    PinHostScanMultiple = 2
};

PinHostScanResult scan_pin_record_host(const std::string& text, std::string* host) {
    host->clear();
    const size_t pem_begin = find_pin_pem_offset(text);
    const std::string meta = text.substr(0, pem_begin);
    int count = 0;
    size_t begin = 0;
    while (begin < meta.size()) {
        size_t end = meta.find('\n', begin);
        if (end == std::string::npos) {
            end = meta.size();
        }
        std::string line = meta.substr(begin, end - begin);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.compare(0, 5, "host=") == 0) {
            ++count;
            if (count == 1) {
                *host = line.substr(5);
            }
        }
        begin = end + 1;
    }
    if (count == 0) {
        return PinHostScanMissing;
    }
    return count == 1 ? PinHostScanSingle : PinHostScanMultiple;
}

bool parse_pin_record(const std::string& text, std::string* host, uint16_t* port,
                      std::string* sha256, std::string* cert_pem) {
    const size_t pem_begin = find_pin_pem_offset(text);
    if (pem_begin == text.size()) {
        return false;
    }
    *cert_pem = text.substr(pem_begin);
    if (cert_pem->empty()) {
        return false;
    }
    // host= 的取法与 load/删除完全一致：必须恰好一条且非空；多条（无论是否
    // 相同）或空值都按损坏处理，由调用方在扫描阶段识别为归属冲突/损坏。
    std::string scanned_host;
    if (scan_pin_record_host(text, &scanned_host) != PinHostScanSingle ||
        scanned_host.empty()) {
        return false;
    }
    *host = scanned_host;
    const std::string meta = text.substr(0, pem_begin);
    bool have_port = false;
    bool have_sha = false;
    size_t begin = 0;
    while (begin < meta.size()) {
        size_t end = meta.find('\n', begin);
        if (end == std::string::npos) {
            end = meta.size();
        }
        std::string line = meta.substr(begin, end - begin);
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.compare(0, 5, "port=") == 0) {
            const long value = std::strtol(line.c_str() + 5, nullptr, 10);
            if (valid_https_port(value)) {
                *port = static_cast<uint16_t>(value);
                have_port = true;
            }
        } else if (line.compare(0, 7, "sha256=") == 0) {
            *sha256 = line.substr(7);
            have_sha = normalize_fingerprint(*sha256).size() == 64;
        }
        begin = end + 1;
    }
    return have_port && have_sha;
}

// 单文件发布：写临时文件并 fsync -> 一次 rename -> fsync pins 目录与状态目录。
void write_pin_record_atomic(const std::string& state_dir, const std::string& host,
                             uint16_t port, const std::string& sha256,
                             const std::string& cert_pem) {
    const std::string directory = pins_directory(state_dir);
    ensure_directory(directory);
    const std::string target = pin_record_path(state_dir, host);
    TempFile temp = create_temp_file(target);
    try {
        write_temp_file(temp, serialize_pin_record(host, port, sha256, cert_pem));
    } catch (...) {
        remove_temp_file(temp);
        throw;
    }
    if (::rename(temp.path.c_str(), target.c_str()) != 0) {
        const int saved = errno;
        remove_temp_file(temp);
        fail("重命名 pin 记录 " + target + " 失败: " + std::strerror(saved));
    }
    temp.path.clear();
    fsync_directory(directory);
    fsync_directory(state_dir);
}

// ---- 主机专属身份的生成 ----
// 与 identity.cxx 的 generate_credentials 同一组参数（RSA 2048、X.509 v3、serial=0、
// CN=NVIDIA GameStream Client、20 年、自签 SHA-256），保证轮换出的证书与全局身份
// 在主机侧看起来是同一形态的客户端证书。生成失败抛 std::runtime_error。
std::string pem_text_from_x509(X509* cert) {
    BIO* bio = BIO_new(BIO_s_mem());
    if (bio == nullptr) {
        fail(openssl_error_text("BIO_new 失败"));
    }
    if (PEM_write_bio_X509(bio, cert) != 1) {
        BIO_free(bio);
        fail(openssl_error_text("证书 PEM 序列化失败"));
    }
    char* data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);
    std::string pem(data, static_cast<size_t>(length));
    BIO_free(bio);
    return pem;
}

std::string pem_text_from_private_key(EVP_PKEY* key) {
    BIO* bio = BIO_new(BIO_s_mem());
    if (bio == nullptr) {
        fail(openssl_error_text("BIO_new 失败"));
    }
    if (PEM_write_bio_PrivateKey(bio, key, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        BIO_free(bio);
        fail(openssl_error_text("私钥 PEM 序列化失败"));
    }
    char* data = nullptr;
    const long length = BIO_get_mem_data(bio, &data);
    std::string pem(data, static_cast<size_t>(length));
    BIO_free(bio);
    return pem;
}

void generate_identity_credentials(std::string* cert_pem, std::string* key_pem) {
    const char* kCommonName = "NVIDIA GameStream Client";
    const long kValiditySeconds = 60L * 60L * 24L * 365L * 20L;  // 20 年

    ERR_clear_error();
    X509* cert = X509_new();
    EVP_PKEY* key = EVP_RSA_gen(2048);
    if (cert == nullptr || key == nullptr) {
        X509_free(cert);
        EVP_PKEY_free(key);
        fail(openssl_error_text("生成 RSA 2048 密钥失败"));
    }

    bool ok = true;
    ok = ok && X509_set_version(cert, 2) == 1;
    ok = ok && ASN1_INTEGER_set(X509_get_serialNumber(cert), 0) == 1;
    ok = ok && X509_gmtime_adj(X509_getm_notBefore(cert), 0) != nullptr;
    ok = ok && X509_gmtime_adj(X509_getm_notAfter(cert), kValiditySeconds) != nullptr;
    ok = ok && X509_set_pubkey(cert, key) == 1;

    X509_NAME* name = X509_NAME_new();
    if (name == nullptr) {
        ok = false;
    } else {
        ok = ok && X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                              reinterpret_cast<const unsigned char*>(kCommonName),
                                              -1, -1, 0) == 1;
        ok = ok && X509_set_subject_name(cert, name) == 1;
        ok = ok && X509_set_issuer_name(cert, name) == 1;
        X509_NAME_free(name);
    }
    ok = ok && X509_sign(cert, key, EVP_sha256()) > 0;

    if (!ok) {
        X509_free(cert);
        EVP_PKEY_free(key);
        fail(openssl_error_text("构造客户端证书失败"));
    }

    *cert_pem = pem_text_from_x509(cert);
    *key_pem = pem_text_from_private_key(key);

    X509_free(cert);
    EVP_PKEY_free(key);
}

// 解析 /pair 响应：status_code 必须为 200 且 paired 必须为 1（moonlight-qt
// nvpairingmanager.cpp 的 verifyResponseStatus + getXmlString("paired") 组合）。
XmlDocument require_ok(const PairResponse& response, const std::string& stage) {
    XmlDocument document = parse_xml(response.body);
    if (!document.ok) {
        throw PairError(stage, "响应不是合法 XML: " + document.error, response.http_status, -1, "",
                        response.body);
    }
    const std::string status_code_text = document.root.attribute("status_code");
    if (status_code_text.empty()) {
        throw PairError(stage, "响应缺少 status_code 属性", response.http_status, -1, "",
                        response.body);
    }
    const int status_code = static_cast<int>(std::strtol(status_code_text.c_str(), nullptr, 10));
    const std::string status_message = document.root.attribute("status_message");
    if (status_code != 200) {
        std::string message = "服务端返回 status_code=" + std::to_string(status_code);
        if (!status_message.empty()) {
            message += ": " + status_message;
        }
        throw PairError(stage, message, response.http_status, status_code, status_message,
                        response.body);
    }
    const std::string paired = document.root.child_text("paired");
    if (paired != "1") {
        std::string message =
            "服务端未确认配对（paired=" + (paired.empty() ? std::string("(缺失)") : paired) + "）";
        if (!status_message.empty()) {
            message += ": " + status_message;
        }
        throw PairError(stage, message, response.http_status, status_code, status_message,
                        response.body);
    }
    return document;
}

// 取响应里的十六进制字段并解码（plaincert / challengeresponse / pairingsecret）。
Bytes response_field_bytes(const PairResponse& response, const XmlDocument& document,
                           const std::string& stage, const std::string& field) {
    const std::string hex = trim(document.root.child_text(field));
    if (hex.empty()) {
        throw PairError(stage, "响应缺少 " + field + " 字段", response.http_status, 200, "",
                        response.body);
    }
    try {
        return hex_to_bytes(hex);
    } catch (const std::exception& error) {
        throw PairError(stage, field + " 不是合法十六进制: " + error.what(), response.http_status,
                        200, "", response.body);
    }
}

PairResponse run_stage(const std::string& stage, bool tls, const std::string& query, int timeout_ms,
                       const PairTransport& transport, const PairProgress& progress,
                       std::vector<PairStageRecord>& stages) {
    const auto begin = Clock::now();
    auto elapsed_ms = [&begin]() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin).count();
    };
    // gnu++11 里带默认成员初始化的 struct 不是聚合体，不能花括号整体初始化，
    // 因此逐字段赋值（行为与实验代码的聚合初始化一致）。
    PairRequest request;
    request.tls = tls;
    request.query = query;
    request.timeout_ms = timeout_ms;
    try {
        PairResponse response = transport(request);
        PairStageRecord record;
        record.name = stage;
        record.tls = tls;
        record.elapsed_ms = elapsed_ms();
        record.ok = true;
        stages.push_back(record);
        if (progress) {
            progress(record);
        }
        return response;
    } catch (const PinAuthError&) {
        // 认证类别必须原样上抛（外层据此进入配对/指纹恢复界面），这里只补阶段记录。
        PairStageRecord record;
        record.name = stage;
        record.tls = tls;
        record.elapsed_ms = elapsed_ms();
        record.ok = false;
        record.detail = "认证失败（缺 pin 或指纹不符）";
        stages.push_back(record);
        if (progress) {
            progress(record);
        }
        throw;
    } catch (const std::exception& error) {
        PairStageRecord record;
        record.name = stage;
        record.tls = tls;
        record.elapsed_ms = elapsed_ms();
        record.ok = false;
        record.detail = error.what();
        stages.push_back(record);
        if (progress) {
            progress(record);
        }
        throw PairError(stage, std::string("请求失败: ") + error.what(), 0, 0, "", "");
    }
}

}  // namespace

// ---------------------------------------------------------------------------
// 密码学原语
// ---------------------------------------------------------------------------

std::vector<uint8_t> pairing_key(const std::vector<uint8_t>& salt, const std::string& pin) {
    // crypto.cpp:324-338：SHA-256(salt16 || PIN) 取前 16 字节。
    if (salt.size() != kAesKeySize) {
        fail("配对 salt 长度必须为 16 字节");
    }
    Bytes salted = salt;
    salted.insert(salted.end(), pin.begin(), pin.end());
    Bytes hash = digest_sha256(salted);
    hash.resize(kAesKeySize);
    return hash;
}

std::vector<uint8_t> aes128_ecb(const std::vector<uint8_t>& key,
                                const std::vector<uint8_t>& data, bool encrypt) {
    // crypto.cpp:222-273：AES-128-ECB，EVP_CIPHER_CTX_set_padding(0)。
    if (key.size() != kAesKeySize) {
        fail("AES 密钥长度必须为 16 字节");
    }
    if (data.size() % 16 != 0) {
        fail("AES-ECB 数据长度必须是 16 的倍数");
    }
    EVP_CIPHER_CTX* context = EVP_CIPHER_CTX_new();
    if (context == nullptr) {
        fail(openssl_error_text("EVP_CIPHER_CTX_new 失败"));
    }
    Bytes out(data.size() + 16);
    int update_length = 0;
    int final_length = 0;
    int init = encrypt ? EVP_EncryptInit_ex(context, EVP_aes_128_ecb(), nullptr, key.data(), nullptr)
                       : EVP_DecryptInit_ex(context, EVP_aes_128_ecb(), nullptr, key.data(), nullptr);
    bool ok = init == 1 && EVP_CIPHER_CTX_set_padding(context, 0) == 1;
    if (ok) {
        int result = encrypt ? EVP_EncryptUpdate(context, out.data(), &update_length, data.data(),
                                                 static_cast<int>(data.size()))
                             : EVP_DecryptUpdate(context, out.data(), &update_length, data.data(),
                                                 static_cast<int>(data.size()));
        ok = result == 1;
    }
    if (ok) {
        int result = encrypt
                         ? EVP_EncryptFinal_ex(context, out.data() + update_length, &final_length)
                         : EVP_DecryptFinal_ex(context, out.data() + update_length, &final_length);
        ok = result == 1;
    }
    EVP_CIPHER_CTX_free(context);
    if (!ok) {
        fail(openssl_error_text("AES-128-ECB 加解密失败"));
    }
    out.resize(static_cast<size_t>(update_length + final_length));
    return out;
}

// ---------------------------------------------------------------------------
// 服务端证书指纹固定
// ---------------------------------------------------------------------------

namespace {

// 所有 pin 记录（读取/删除/提交/迁移）共用的一把进程级锁：同一 host 的两个会话
// 并发配对时，提交会在锁内复核「当前记录仍与开始时读到的那份一致」。
std::mutex g_pin_mutex;

// 主机专属身份文件的生成与读取共用的一把锁：一对证书/私钥是两次 rename 发布的，
// 读者与写者串行才不会看到瞬时错配（并发恢复/并发构造 client 时）。
std::mutex g_host_identity_mutex;

struct PinCommitStart {
    bool has_pin = false;
    std::string sha256;  // 规范化后的指纹（has_pin 时有效）
};

PinCommitStart begin_pin_commit(const std::string& state_dir, const std::string& host) {
    PinCommitStart start;
    std::lock_guard<std::mutex> lock(g_pin_mutex);
    // load_server_pin 在记录损坏/归属冲突/不可读时会抛异常；交给配对外层区分处理。
    const ServerPin pin = load_server_pin(state_dir, host, 0);
    start.has_pin = pin.exists();
    start.sha256 = pin.exists() ? normalize_fingerprint(pin.sha256) : std::string();
    return start;
}

bool commit_server_pin(const std::string& state_dir, const std::string& host,
                       const PinCommitStart& start, uint16_t port,
                       const std::string& cert_pem, const std::string& sha256,
                       std::string* conflict) {
    if (conflict != nullptr) {
        conflict->clear();
    }
    std::lock_guard<std::mutex> lock(g_pin_mutex);
    // 复核“当前无 pin（或仍是开始时看到的那份）”。同一指纹经迁移换成新记录也算
    // “同一份”，不会因为并发迁移而误判；另一个会话刚写入了不同的 pin 则放弃。
    ServerPin current;
    try {
        current = load_server_pin(state_dir, host, port);
    } catch (const std::exception& error) {
        // 记录损坏/归属冲突：不得覆盖，作为确定性记录错误报告。
        if (conflict != nullptr) {
            *conflict = error.what();
        }
        return false;
    }
    if (current.exists() != start.has_pin) {
        return false;
    }
    if (current.exists() && normalize_fingerprint(current.sha256) != start.sha256) {
        return false;
    }
    write_pin_record_atomic(state_dir, host, port, sha256, cert_pem);
    return true;
}

// 读一组旧命名记录并校验其证书指纹；不完整、不可读或不一致时返回 false
// （调用方据此按“归属有歧义/不可用”处理：不迁移、不使用，要求重新配对）。
bool read_legacy_group(const LegacyPinGroup& group, std::string* cert_pem,
                       std::string* fingerprint) {
    if (group.cert_path.empty() || group.sha256_path.empty()) {
        return false;
    }
    std::string pem;
    std::string stored;
    if (!read_file_text(group.cert_path, &pem) || pem.empty()) {
        return false;
    }
    if (!read_file_text(group.sha256_path, &stored)) {
        return false;
    }
    const size_t line_end = stored.find('\n');
    const std::string line =
        trim(stored.substr(0, line_end == std::string::npos ? stored.size() : line_end));
    if (normalize_fingerprint(line).size() != 64) {
        return false;
    }
    try {
        X509Ptr cert = parse_cert_pem(pem);
        const std::string actual = cert_fingerprint(cert.get());
        if (normalize_fingerprint(actual) != normalize_fingerprint(line)) {
            return false;
        }
        *cert_pem = pem;
        *fingerprint = actual;
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

}  // namespace

ServerPin load_server_pin(const std::string& state_dir, const std::string& host,
                          uint16_t https_port) {
    ServerPin pin;
    pin.host = host;
    pin.https_port = https_port;
    // 新记录：独立目录 + 单文件；文件内 host= 必须与请求的 host 完全一致。
    const std::string record = pin_record_path(state_dir, host);
    pin.cert_path = record;
    pin.sha256_path = record;
    const FileState record_state = file_state(record);
    if (record_state == FileError) {
        fail("无法检查 pin 记录 " + record + "（I/O 错误）");
    }
    if (record_state == FileExists) {
        std::string text;
        if (!read_file_text(record, &text) || text.empty()) {
            fail("无法读取 pin 记录 " + record);
        }
        // BOM / 裸 CR 会让行边界不可靠：按归属不可确认处理（不使用、不覆盖、
        // 不删除），错误交给外层进入人工处理界面。
        if (!normalize_pin_record_text(&text)) {
            fail("记录行格式异常（需人工处理）");
        }
        // 先独立识别 host=：出现多个 host= 行（无论是否相同）或读出的 host 与
        // 文件名编码的主机不同，都必须按归属冲突处理（不读、不覆盖、不删除）。
        std::string readable_host;
        const PinHostScanResult host_scan = scan_pin_record_host(text, &readable_host);
        if (host_scan == PinHostScanMultiple) {
            throw PinOwnershipConflict("pin 记录归属冲突（需人工处理）：记录含多个 host 字段");
        }
        if (host_scan == PinHostScanSingle && !readable_host.empty() && readable_host != host) {
            throw PinOwnershipConflict("pin 记录归属冲突（需人工处理）：文件 " + record +
                                       " 内的 host=\"" + readable_host +
                                       "\" 与请求的 host=\"" + host + "\" 不一致");
        }
        std::string record_host;
        std::string record_sha;
        std::string record_cert_pem;
        uint16_t record_port = 0;
        if (!parse_pin_record(text, &record_host, &record_port, &record_sha, &record_cert_pem)) {
            fail("pin 记录损坏（" + record + "）；重新连接会自动删除它并重新配对");
        }
        if (record_host != host) {
            // 扫描阶段已覆盖；保留一道防线。
            throw PinOwnershipConflict("pin 记录归属冲突（需人工处理）：文件 " + record +
                                       " 内的 host=\"" + record_host +
                                       "\" 与请求的 host=\"" + host + "\" 不一致");
        }
        X509Ptr cert = parse_cert_pem(record_cert_pem);
        const std::string actual = cert_fingerprint(cert.get());
        if (normalize_fingerprint(actual) != normalize_fingerprint(record_sha)) {
            fail("pin 记录损坏：证书指纹与 sha256= 不一致（" + record + "）");
        }
        pin.cert_pem = record_cert_pem;
        pin.sha256 = actual;
        pin.https_port = record_port;
        pin.legacy = false;
        return pin;
    }

    // 旧记录：只有归属可解析且 .pem/.sha256 成对的才算候选；多份不同指纹/不可读
    // 一律不用、不迁。缺一半的残件不使用（留给删除逻辑清理）。
    std::vector<LegacyPinGroup> groups;
    if (!list_legacy_pin_groups(state_dir, host, &groups)) {
        fail("无法枚举旧 pin 记录（I/O 错误）");
    }
    std::string unique_fingerprint;
    std::string chosen_cert_pem;
    const LegacyPinGroup* chosen = nullptr;
    for (const LegacyPinGroup& group : groups) {
        if (!group.complete()) {
            continue;  // 残件不是旧记录：不使用
        }
        std::string group_cert_pem;
        std::string group_fingerprint;
        if (!read_legacy_group(group, &group_cert_pem, &group_fingerprint)) {
            return pin;  // 成对但损坏/不可读：按“需要重新配对”处理
        }
        if (unique_fingerprint.empty()) {
            unique_fingerprint = group_fingerprint;
        } else if (normalize_fingerprint(unique_fingerprint) !=
                   normalize_fingerprint(group_fingerprint)) {
            return pin;  // 多个不同指纹：归属有歧义，不迁移、不使用
        }
        if (chosen == nullptr || group.port == https_port) {
            chosen = &group;
            chosen_cert_pem = group_cert_pem;
        }
    }
    if (chosen == nullptr) {
        return pin;
    }
    pin.cert_path = chosen->cert_path;
    pin.sha256_path = chosen->sha256_path;
    pin.cert_pem = chosen_cert_pem;
    pin.sha256 = unique_fingerprint;
    pin.https_port = chosen->port;
    pin.legacy = true;
    return pin;
}

bool has_server_pin(const std::string& state_dir, const std::string& host) {
    const FileState record_state = file_state(pin_record_path(state_dir, host));
    if (record_state != FileMissing) {
        return true;  // 存在或无法确认都按“有 pin”处理（fail-closed）
    }
    std::vector<LegacyPinGroup> groups;
    if (!list_legacy_pin_groups(state_dir, host, &groups)) {
        return true;
    }
    for (const LegacyPinGroup& group : groups) {
        if (group.complete()) {
            return true;  // 只有成对文件才算旧记录；残件不是可用的 pin
        }
    }
    return false;
}

std::string check_server_pin(const ServerPin& pin, const std::string& peer_sha256) {
    if (!pin.exists()) {
        return {};
    }
    const std::string expected = normalize_fingerprint(pin.sha256);
    const std::string actual = normalize_fingerprint(peer_sha256);
    if (actual.empty()) {
        return "TLS 握手未取得服务端证书，无法校验已固定的指纹";
    }
    if (expected != actual) {
        return "服务端证书指纹变化，疑似中间人或主机重装；请重新配对。已固定 " + pin.sha256 +
               "（" + pin.host + ":" + std::to_string(pin.https_port) + "），本次握手 " +
               peer_sha256;
    }
    return {};
}

std::string generate_pairing_code() {
    // 拒绝采样保证 0000-9999 等概率（60000 是 10000 的整数倍）。
    unsigned char bytes[2] = {0, 0};
    unsigned value = 0;
    do {
        if (RAND_bytes(bytes, sizeof(bytes)) != 1) {
            fail(openssl_error_text("生成配对码失败"));
        }
        value = (static_cast<unsigned>(bytes[0]) << 8) | static_cast<unsigned>(bytes[1]);
    } while (value >= 60000);
    char text[5];
    std::snprintf(text, sizeof(text), "%04u", value % 10000);
    return std::string(text);
}

bool promote_server_pin(const std::string& state_dir, const ServerPin& pin,
                        std::string* reason) {
    // 旧命名校验通过后按新记录迁移。提交必须与删除/其它写者串行，并复核：
    // 当前记录仍与开始时读到的那份一致。失败只影响迁移（本次连接已通过 pin
    // 校验），由调用方打日志。
    std::lock_guard<std::mutex> lock(g_pin_mutex);
    if (!pin.legacy) {
        return true;  // 已经是正式记录
    }
    ServerPin current;
    try {
        current = load_server_pin(state_dir, pin.host, pin.https_port);
    } catch (const std::exception& error) {
        if (reason != nullptr) {
            *reason = error.what();
        }
        return false;
    }
    if (!current.exists()) {
        if (reason != nullptr) {
            *reason = "record disappeared";
        }
        return false;
    }
    if (normalize_fingerprint(current.sha256) != normalize_fingerprint(pin.sha256)) {
        if (reason != nullptr) {
            *reason = "record changed";
        }
        return false;
    }
    if (!current.legacy) {
        return true;  // 另一个写者已经迁移过
    }
    write_pin_record_atomic(state_dir, pin.host, pin.https_port, pin.sha256, pin.cert_pem);
    return true;
}

bool forget_server_pin(const std::string& state_dir, const std::string& host,
                       size_t* removed, std::string* conflict) {
    if (removed != nullptr) {
        *removed = 0;
    }
    if (conflict != nullptr) {
        conflict->clear();
    }
    size_t count = 0;
    bool ok = true;
    // 删除与其它 pin 写者串行：删除完成后，并发提交会在锁内看到记录已变。
    std::lock_guard<std::mutex> lock(g_pin_mutex);

    // 新命名空间：先独立读 host= 再决定是否允许按“损坏记录”删除。
    //   * host= 可读且与文件名编码的 host 不同（即使 port/指纹/PEM 也损坏）：
    //     归属冲突，不删、不覆盖，报告冲突（需人工处理）。
    //   * host= 可读且与文件名一致：允许删除（即使其余字段损坏，属可恢复损坏）。
    //   * 根本读不出 host=：主形式 h-… 可按文件名确定归属并删除（唯一恢复入口）；
    //     哈希回退形式归属不可确认，不碰。
    const std::string record = pin_record_path(state_dir, host);
    const bool unambiguous_name = record == pin_primary_record_path(state_dir, host);
    const FileState record_state = file_state(record);
    if (record_state == FileError) {
        ok = false;
    } else if (record_state == FileExists) {
        std::string text;
        const bool read_ok = read_file_text(record, &text);
        bool format_ok = read_ok;
        if (read_ok && !normalize_pin_record_text(&text)) {
            format_ok = false;
        }
        if (read_ok && !format_ok) {
            // BOM / 裸 CR 导致行边界不可靠：不删、不覆盖，按记录格式异常报告。
            if (conflict != nullptr) {
                *conflict = "记录行格式异常（需人工处理）";
            }
            ok = false;
        } else {
            std::string readable_host;
            const PinHostScanResult host_scan =
                read_ok ? scan_pin_record_host(text, &readable_host) : PinHostScanMissing;
            if (host_scan == PinHostScanMultiple) {
                // 多个 host= 行（无论值是否相同）：归属冲突，不删、不覆盖。
                if (conflict != nullptr) {
                    *conflict = "pin 记录归属冲突（需人工处理）：记录含多个 host 字段";
                }
                ok = false;
            } else if (host_scan == PinHostScanSingle && !readable_host.empty() &&
                       readable_host != host) {
                // 归属冲突：不得删除，也不得覆盖（提交路径同样会拒绝）。
                if (conflict != nullptr) {
                    *conflict = "pin 记录归属冲突（需人工处理）：文件 " + record +
                                " 内的 host=\"" + readable_host + "\" 与请求的 host=\"" +
                                host + "\" 不一致";
                }
                ok = false;
            } else {
                const bool host_confirmed = host_scan == PinHostScanSingle &&
                                            !readable_host.empty() && readable_host == host;
                const bool no_readable_host =
                    host_scan == PinHostScanMissing ||
                    (host_scan == PinHostScanSingle && readable_host.empty());
                const bool recoverable_corrupt = no_readable_host && unambiguous_name;
                if (host_confirmed || recoverable_corrupt) {
                    if (::unlink(record.c_str()) == 0) {
                        ++count;
                    } else if (errno != ENOENT) {
                        ok = false;
                    }
                } else {
                    ok = false;  // 哈希回退且 host= 不可读：无法核对归属，不碰
                }
            }
        }
    }

    // 旧命名空间：只删能确定归属该 host 的候选；解析不出的文件（含 .tmp-*）不碰。
    // 缺一半的残件可以删，但整体按“部分清理”返回失败，让上层保留恢复入口。
    std::vector<LegacyPinGroup> groups;
    if (!list_legacy_pin_groups(state_dir, host, &groups)) {
        ok = false;
    } else {
        for (const LegacyPinGroup& group : groups) {
            if (!group.complete()) {
                ok = false;  // 残件：删除成功也计入部分清理
            }
            const std::string* paths[2] = {&group.cert_path, &group.sha256_path};
            for (const std::string* path : paths) {
                if (path->empty()) {
                    continue;
                }
                if (::unlink(path->c_str()) == 0) {
                    ++count;
                } else if (errno != ENOENT) {
                    ok = false;
                }
            }
        }
    }

    // 无论是否有删除失败，都把已完成的删除同步到目录（部分失败时返回值仍为 false）。
    const std::string pins = pins_directory(state_dir);
    const FileState pins_state = file_state(pins);
    if (pins_state == FileError) {
        ok = false;
    } else if (pins_state == FileExists) {
        try {
            fsync_directory(pins);
        } catch (const std::exception&) {
            ok = false;
        }
    }
    const std::string root = state_dir.empty() ? std::string(".") : state_dir;
    const FileState root_state = file_state(root);
    if (root_state == FileError) {
        ok = false;
    } else if (root_state == FileExists) {
        try {
            fsync_directory(root);
        } catch (const std::exception&) {
            ok = false;
        }
    }
    if (removed != nullptr) {
        *removed = count;
    }
    return ok;
}

// ---------------------------------------------------------------------------
// 按主机的客户端身份
// ---------------------------------------------------------------------------

std::string host_identity_cert_path(const std::string& state_dir, const std::string& host) {
    return host_identity_path(state_dir, host, ".crt");
}

std::string host_identity_key_path(const std::string& state_dir, const std::string& host) {
    return host_identity_path(state_dir, host, ".key");
}

bool load_host_identity(const std::string& state_dir, const std::string& host,
                        Identity* out, std::string* error) {
    // 与 rotate_host_identity 串行：两个文件分两次 rename，读者不能在两次 rename
    // 之间看到“新私钥 + 旧证书”的瞬时错配（两个会话同 host 并发恢复时会发生）。
    std::lock_guard<std::mutex> identity_lock(g_host_identity_mutex);
    if (error != nullptr) {
        error->clear();
    }
    const std::string cert_path = host_identity_cert_path(state_dir, host);
    const std::string key_path = host_identity_key_path(state_dir, host);
    const FileState cert_state = file_state(cert_path);
    const FileState key_state = file_state(key_path);
    if (cert_state == FileError || key_state == FileError) {
        if (error != nullptr) {
            *error = "无法检查 " + (cert_state == FileError ? cert_path : key_path) + "（I/O 错误）";
        }
        return false;
    }
    if (cert_state == FileMissing && key_state == FileMissing) {
        return false;  // 还没有专用身份：用全局身份（升级后已配对主机的正常路径）
    }
    if (cert_state != FileExists || key_state != FileExists) {
        // 只有一半（轮换中断）：不可用，交给调用方退回全局身份。
        if (error != nullptr) {
            *error = "专用身份文件不完整（" + cert_path + " / " + key_path + "）";
        }
        return false;
    }

    std::string cert_pem;
    if (!read_file_text(cert_path, &cert_pem) || cert_pem.empty()) {
        if (error != nullptr) {
            *error = "无法读取 " + cert_path;
        }
        return false;
    }
    try {
        X509Ptr cert = parse_cert_pem(cert_pem);
        PkeyPtr key = load_private_key(key_path);
        if (X509_check_private_key(cert.get(), key.get()) != 1) {
            ERR_clear_error();
            if (error != nullptr) {
                *error = "证书与私钥不匹配（" + cert_path + " / " + key_path + "）";
            }
            return false;
        }
    } catch (const std::exception& failure) {
        if (error != nullptr) {
            *error = failure.what();
        }
        return false;
    }

    if (out != nullptr) {
        out->state_dir = state_dir;
        out->cert_path = cert_path;
        out->key_path = key_path;
        // uniqueid 仍全局一份：专用身份只替换证书/私钥，由调用方补上 uniqueid。
        out->uniqueid_path.clear();
        out->cert_pem = cert_pem;
        out->uniqueid.clear();
        out->created_now = false;
    }
    return true;
}

bool rotate_host_identity(const std::string& state_dir, const std::string& host,
                          std::string* error) {
    // 同一进程内按全局串行（轮换很少发生；RSA 生成 <200ms）：两个会话同 host
    // 并发恢复时，不能让两次“私钥 rename + 证书 rename”交错成不匹配的一对。
    std::lock_guard<std::mutex> identity_lock(g_host_identity_mutex);
    if (error != nullptr) {
        error->clear();
    }
    if (state_dir.empty()) {
        if (error != nullptr) {
            *error = "状态目录为空";
        }
        return false;
    }
    try {
        ensure_directory(state_dir);
        std::string cert_pem;
        std::string key_pem;
        generate_identity_credentials(&cert_pem, &key_pem);

        const std::string cert_path = host_identity_cert_path(state_dir, host);
        const std::string key_path = host_identity_key_path(state_dir, host);
        // 先生成到临时文件并 fsync，再 rename 发布：读者要么看到旧的完整文件，
        // 要么看到新的完整文件，不会读到写了一半的内容。
        TempFile key_temp = create_temp_file(key_path, 0600);
        TempFile cert_temp = create_temp_file(cert_path, 0644);
        try {
            write_temp_file(key_temp, key_pem);
            write_temp_file(cert_temp, cert_pem);
        } catch (...) {
            remove_temp_file(key_temp);
            remove_temp_file(cert_temp);
            throw;
        }
        // 两个文件无法用一次 rename 原子替换：先私钥后证书。若在两次 rename 之间
        // 失败/掉电，留下的一对会因证书私钥不匹配而被 load_host_identity 判为不可用
        // （调用方退回全局身份并打 W），不会把错配的证书送进 TLS。
        if (::rename(key_temp.path.c_str(), key_path.c_str()) != 0) {
            const int saved = errno;
            remove_temp_file(key_temp);
            remove_temp_file(cert_temp);
            fail("重命名主机私钥 " + key_path + " 失败: " + std::strerror(saved));
        }
        key_temp.path.clear();
        if (::rename(cert_temp.path.c_str(), cert_path.c_str()) != 0) {
            const int saved = errno;
            remove_temp_file(cert_temp);
            fail("重命名主机证书 " + cert_path + " 失败: " + std::strerror(saved));
        }
        cert_temp.path.clear();
        fsync_directory(state_dir);
        return true;
    } catch (const std::exception& failure) {
        if (error != nullptr) {
            *error = failure.what();
        }
        return false;
    }
}

// ---------------------------------------------------------------------------
// 配对流程
// ---------------------------------------------------------------------------

PairError::PairError(const std::string& stage, const std::string& message, int http_status,
                     int nv_status_code, const std::string& status_message,
                     const std::string& response_body)
    : std::runtime_error(message),
      stage_(stage),
      http_status_(http_status),
      nv_status_code_(nv_status_code),
      status_message_(status_message),
      response_body_(response_body) {}

PairError::~PairError() = default;

PairRecordError::PairRecordError(const std::string& stage, const std::string& message)
    : PairError(stage, message, 200, 200, "", "") {}

PairRecordError::~PairRecordError() = default;

PairConflictError::PairConflictError(const std::string& stage, const std::string& message)
    : PairError(stage, message, 200, 200, "", "") {}

PairConflictError::~PairConflictError() = default;

PairResult run_pairing(const Identity& identity, const PairOptions& options,
                       const PairTransport& transport, const PairProgress& progress) {
    if (!transport) {
        throw std::runtime_error("配对传输回调为空");
    }
    if (options.server_generation < 7) {
        // moonlight-qt nvpairingmanager.cpp:243-259：Gen 7+ 才是 SHA-256；本实现不做 SHA-1。
        throw PairError("preflight",
                        "仅支持 Gen 7+ 配对（SHA-256）；服务端 appversion 主版本为 " +
                            std::to_string(options.server_generation),
                        0, 0, "", "");
    }

    PairResult result;
    // 配对开始时快照当前 pin 状态（无 pin 或同一指纹）；提交时在同一把锁内复核，
    // 防止另一个会话在配对期间写入不同记录后被覆盖。
    PinCommitStart commit_start;
    try {
        commit_start = begin_pin_commit(identity.state_dir, options.host);
    } catch (const PinOwnershipConflict& error) {
        throw PairRecordError("preflight", error.what());
    } catch (const std::exception& error) {
        throw PairRecordError("preflight",
                              std::string("无法读取 pin 记录状态: ") + error.what());
    }
    X509Ptr client_cert(nullptr, X509_free);
    Bytes client_cert_signature;
    PkeyPtr client_key(nullptr, EVP_PKEY_free);
    try {
        client_cert = parse_cert_pem(identity.cert_pem);
        client_cert_signature = cert_signature(client_cert.get());
        client_key = load_private_key(identity.key_path);
    } catch (const std::exception& error) {
        throw PairRecordError("preflight",
                              std::string("客户端身份不可用: ") + error.what());
    }

    // 阶段 1 之前生成的随机量：salt 与客户端 challenge 各 16 字节
    // （moonlight-qt nvpairingmanager.cpp:258-259、296）。
    const Bytes salt = random_bytes(16);
    const Bytes key = pairing_key(salt, options.pin);
    const Bytes client_challenge = random_bytes(16);

    const std::string device =
        percent_encode(options.device_name.empty() ? "roth" : options.device_name);
    const std::string common = "devicename=" + device + "&updateState=1";
    // 服务端会把 getservercert 请求挂起，直到网页端提交 PIN（nvhttp.cpp:588-601）；
    // 该阶段单独用 pin_wait_ms，其余阶段用传输层默认 IO 超时。
    const int pin_wait_ms = options.pin_wait_ms > 0 ? options.pin_wait_ms : 300000;
    const int pin_wait_seconds = (pin_wait_ms + 999) / 1000;

    // ---- 阶段 1：getservercert（明文 HTTP，nvhttp.cpp:354-376 / 578-601）----
    X509Ptr server_cert(nullptr, X509_free);
    {
        const std::string query = common + "&phrase=getservercert&salt=" + to_hex_lower(salt) +
                                  "&clientcert=" + to_hex_lower(bytes_of(identity.cert_pem));
        PairResponse response;
        const auto wait_begin = Clock::now();
        try {
            response = run_stage("getservercert", false, query, pin_wait_ms, transport, progress,
                                 result.stages);
        } catch (const PairError& error) {
            const auto waited = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    Clock::now() - wait_begin)
                                    .count();
            // 传输层用同一个时限做读超时：请求耗时达到 pin_wait_ms 即判定为“未提交 PIN”。
            if (error.http_status() == 0 && error.nv_status_code() == 0 &&
                waited + 500 >= pin_wait_ms) {
                throw PairError("getservercert",
                                "网页端未在 " + std::to_string(pin_wait_seconds) +
                                    " 秒内提交 PIN（服务端会把 getservercert 请求挂起，"
                                    "直到网页端 POST /api/pin 提交同一个 PIN）",
                                0, 0, "", "");
            }
            throw;
        }
        const XmlDocument document = require_ok(response, "getservercert");
        const Bytes plaincert = response_field_bytes(response, document, "getservercert", "plaincert");
        result.server_cert_pem = string_of(plaincert);
        try {
            server_cert = parse_cert_pem(result.server_cert_pem);
            result.server_cert_sha256 = cert_fingerprint(server_cert.get());
        } catch (const std::exception& error) {
            throw PairError("getservercert", std::string("plaincert 解析失败: ") + error.what(),
                            response.http_status, 200, "", response.body);
        }
        if (!verify_self_signed(server_cert.get())) {
            throw PairError("getservercert",
                            "plaincert 不是有效的自签证书（Sunshine 的服务端证书为自签）；"
                            "拒绝继续配对，避免配到假主机",
                            response.http_status, 200, "", response.body);
        }
        result.raw_xml = response.body;
    }

    // 阶段 3 的 hash 输入要用服务端证书的签名原文（moonlight-qt:322-328）。
    const Bytes server_cert_signature = cert_signature(server_cert.get());

    // ---- 阶段 2：clientchallenge（明文 HTTP，nvhttp.cpp:378-419 / 620-623）----
    Bytes server_response_hash;
    Bytes server_challenge;
    {
        const Bytes encrypted_challenge = aes128_ecb(key, client_challenge, true);
        const std::string query =
            common + "&clientchallenge=" + to_hex_lower(encrypted_challenge);
        PairResponse response =
            run_stage("clientchallenge", false, query, 0, transport, progress, result.stages);
        const XmlDocument document = require_ok(response, "clientchallenge");
        const Bytes encrypted_response =
            response_field_bytes(response, document, "clientchallenge", "challengeresponse");
        Bytes plaintext;
        try {
            plaintext = aes128_ecb(key, encrypted_response, false);
        } catch (const std::exception& error) {
            throw PairError("clientchallenge",
                            std::string("challengeresponse 解密失败: ") + error.what(),
                            response.http_status, 200, "", response.body);
        }
        // 服务端回的是 SHA-256(hash32 + serverchallenge16)，共 48 字节（nvhttp.cpp:396-411）。
        if (plaintext.size() < kGen7HashLength + 16) {
            throw PairError("clientchallenge",
                            "challengeresponse 解密后长度不足（" +
                                std::to_string(plaintext.size()) + " 字节，期望 >= 48）",
                            response.http_status, 200, "", response.body);
        }
        server_response_hash.assign(plaintext.begin(), plaintext.begin() + kGen7HashLength);
        server_challenge.assign(plaintext.begin() + kGen7HashLength,
                                plaintext.begin() + kGen7HashLength + 16);
    }

    // ---- 阶段 3：serverchallengeresp（明文 HTTP，nvhttp.cpp:421-448 / 624-625）----
    const Bytes client_secret = random_bytes(16);
    {
        // crypto.cpp:340-343 + moonlight:322-328：SHA-256(serverChallenge||客户端证书签名||clientSecret)，
        // Gen 7 恰好 32 字节，无需再补零。
        Bytes hash_input = server_challenge;
        hash_input.insert(hash_input.end(), client_cert_signature.begin(),
                          client_cert_signature.end());
        hash_input.insert(hash_input.end(), client_secret.begin(), client_secret.end());
        const Bytes padded_hash = digest_sha256(hash_input);
        const Bytes encrypted_hash = aes128_ecb(key, padded_hash, true);
        const std::string query =
            common + "&serverchallengeresp=" + to_hex_lower(encrypted_hash);
        PairResponse response =
            run_stage("serverchallengeresp", false, query, 0, transport, progress, result.stages);
        const XmlDocument document = require_ok(response, "serverchallengeresp");
        const Bytes pairing_secret =
            response_field_bytes(response, document, "serverchallengeresp", "pairingsecret");
        if (pairing_secret.size() <= 16) {
            throw PairError("serverchallengeresp",
                            "pairingsecret 过短（" + std::to_string(pairing_secret.size()) +
                                " 字节，期望 > 16）",
                            response.http_status, 200, "", response.body);
        }
        const Bytes server_secret(pairing_secret.begin(), pairing_secret.begin() + 16);
        const Bytes server_signature(pairing_secret.begin() + 16, pairing_secret.end());

        // crypto.cpp:497-499 / moonlight:352-357：pairingsecret 必须由 plaincert 的私钥签署，
        // 否则说明对方拿不到该证书对应的私钥（中间人）。
        if (!verify_signature_sha256(server_cert.get(), server_secret, server_signature)) {
            throw PairError("serverchallengeresp",
                            "服务端配对签名校验失败：plaincert 的私钥未签署 pairingsecret"
                            "（疑似中间人或证书不匹配）",
                            response.http_status, 200, "", response.body);
        }

        // moonlight:361-369：用同一把 PIN 派生的密钥重算 hash，验证服务端确实解出了 challenge。
        Bytes expected_input = client_challenge;
        expected_input.insert(expected_input.end(), server_cert_signature.begin(),
                              server_cert_signature.end());
        expected_input.insert(expected_input.end(), server_secret.begin(), server_secret.end());
        if (digest_sha256(expected_input) != server_response_hash) {
            throw PairError("serverchallengeresp",
                            "PIN 错误：服务端返回的 challenge hash 与本地计算不一致"
                            "（双方 PIN 不同，AES 密钥不同）",
                            response.http_status, 200, "", response.body);
        }
    }

    // ---- 阶段 4：clientpairingsecret（明文 HTTP，nvhttp.cpp:450-500 / 626-628）----
    {
        Bytes client_pairing_secret = client_secret;
        const Bytes client_signature = sign_sha256(client_key.get(), client_secret);
        client_pairing_secret.insert(client_pairing_secret.end(), client_signature.begin(),
                                     client_signature.end());
        const std::string query =
            common + "&clientpairingsecret=" + to_hex_lower(client_pairing_secret);
        PairResponse response =
            run_stage("clientpairingsecret", false, query, 0, transport, progress, result.stages);
        // 该阶段服务端总是返回 status_code=200；paired=0 表示 hash/签名校验失败。
        require_ok(response, "clientpairingsecret");
        result.raw_xml = response.body;
    }

    // ---- 阶段 5：pairchallenge（HTTPS + 客户端证书，nvhttp.cpp:605-608）----
    {
        PairResponse response =
            run_stage("pairchallenge", true, common + "&phrase=pairchallenge", 0, transport,
                      progress, result.stages);
        require_ok(response, "pairchallenge");
        // TOFU：明文阶段拿到的 plaincert 必须与 HTTPS 握手出示的证书一致，否则不落 pin。
        if (normalize_fingerprint(response.server_cert_sha256) !=
            normalize_fingerprint(result.server_cert_sha256)) {
            throw PairError("pairchallenge",
                            "TLS 握手证书与 plaincert 不一致（疑似中间人）：plaincert " +
                                result.server_cert_sha256 + "，本次握手 " +
                                (response.server_cert_sha256.empty()
                                     ? std::string("(未取得)")
                                     : response.server_cert_sha256),
                            response.http_status, 200, "", response.body);
        }
    }

    // 只有五阶段全部成功才提交 pin（配对失败不改 pin）。提交在同一把锁内复核
    // 当前 pin（无 pin 或仍是同一指纹）；另一个会话在配对期间写入了不同记录时
    // 放弃提交，由上层自动换码重试。
    try {
        ServerPin pin = load_server_pin(identity.state_dir, options.host, options.https_port);
        if (pin.exists()) {
            const std::string mismatch = check_server_pin(pin, result.server_cert_sha256);
            if (!mismatch.empty()) {
                // 记录与本次握手不一致：确定性记录错误，不按网络/传输失败重试。
                throw PairRecordError("pairchallenge", mismatch);
            }
        }
        std::string conflict;
        if (!commit_server_pin(identity.state_dir, options.host, commit_start,
                               options.https_port, result.server_cert_pem,
                               result.server_cert_sha256, &conflict)) {
            if (!conflict.empty()) {
                throw PairRecordError("pairchallenge", conflict);
            }
            if (options.log_warn) {
                options.log_warn("sunshine: pin commit abandoned for host " + options.host +
                                 " (record changed)");
            }
            // 记录冲突：确定性、可重试；自动换码重试会带着新状态再来。
            throw PairConflictError("pairchallenge",
                                    "配对提交与并发写入的 pin 记录冲突，请重新配对");
        }
        result.pin_cert_path = pin_record_path(identity.state_dir, options.host);
        result.pin_sha256_path = result.pin_cert_path;
    } catch (const PairError&) {
        throw;
    } catch (const PinOwnershipConflict& error) {
        throw PairRecordError("pairchallenge", error.what());
    } catch (const std::exception& error) {
        // 本地写入/读取失败：确定性记录错误，不是网络错误。
        throw PairRecordError("pairchallenge", std::string("写入 pin 失败: ") + error.what());
    }

    result.paired = true;
    return result;
}

}  // namespace sunshine
}  // namespace tg
