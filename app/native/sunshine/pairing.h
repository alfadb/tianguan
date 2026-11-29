// SPDX-License-Identifier: GPL-3.0-or-later
//
// Moonlight 配对协议（/pair 多阶段握手）与服务端证书指纹固定（TOFU：配对即信任）。
//
// 服务端依据（本机 Sunshine 2026.516.143833 / commit 14ffa6f，与 .work/ref/sunshine 同版本）：
//   nvhttp.cpp:553-640    /pair 路由、uniqueid 校验与 phrase/参数分派
//   nvhttp.cpp:354-376    getservercert：注册会话、由 salt+PIN 派生 AES 密钥、返回 plaincert
//   nvhttp.cpp:378-419    clientchallenge：解出 16 字节 challenge，回 SHA-256 与 serverchallenge
//   nvhttp.cpp:421-448    serverchallengeresp：解出 clienthash，回 serversecret + 服务端签名
//   nvhttp.cpp:450-500    clientpairingsecret：比对 hash 与客户端签名，登记客户端证书并 paired=1
//   nvhttp.cpp:605-608    phrase=pairchallenge（走 HTTPS）：直接 paired=1
//   crypto.cpp:324-338    gen_aes_key = SHA-256(salt16 || PIN) 取前 16 字节
//   crypto.cpp:222-273    AES-128-ECB，无填充（crypto::cipher::ecb_t(key, false)）
//   crypto.cpp:388-395    X509 签名取 signature BIT STRING 原始字节（RSA-2048 = 256 字节）
//   crypto.cpp:473-499    sign256/verify256 = RSA PKCS#1 v1.5 + SHA-256
// 客户端意图：
//   moonlight-qt app/backend/nvpairingmanager.cpp:238-402
//   （Gen 7+ 用 SHA-256，hashLength=32；Gen 6 及更早用 SHA-1——本实现只支持 Gen 7+）
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <stdexcept>
#include <string>
#include <vector>

#include "identity.h"

namespace tg {
namespace sunshine {

// 单个配对阶段的进度记录（供 CLI 逐阶段打印；不含密钥/PIN）。
struct PairStageRecord {
    std::string name;  // 服务端可识别的阶段名，如 "getservercert"
    bool tls = false;  // 本阶段走明文 HTTP 还是 HTTPS
    long long elapsed_ms = 0;
    bool ok = false;
    std::string detail;  // 失败原因；成功为空
};

// 一次 /pair 请求。query 不含公共参数 uniqueid/uuid（由传输层补）。
struct PairRequest {
    bool tls = false;
    std::string query;
    int timeout_ms = 0;  // 0 = 传输层默认；getservercert 阶段用 pin_wait_ms
};

struct PairResponse {
    int http_status = 0;
    std::string body;
    std::string server_cert_sha256;  // TLS 时握手得到的服务端证书指纹（"AA:BB:..."）
};

using PairTransport = std::function<PairResponse(const PairRequest&)>;
using PairProgress = std::function<void(const PairStageRecord&)>;

struct PairOptions {
    std::string pin;          // 4 位数字
    std::string device_name;  // devicename 参数（Sunshine 忽略其内容）
    std::string host;         // 用于 pin 记录归属与错误信息
    uint16_t https_port = 0;  // 最后阶段（pairchallenge）的 HTTPS 端口
    int server_generation = 7;  // appversion 主版本；Sunshine 报 7
    int pin_wait_ms = 300000;   // getservercert 等待网页端提交 PIN 的时限
    // 可选 W 级日志出口（由 NvHttpClient 注入）；pin 提交与并发写者冲突时使用。
    std::function<void(const std::string&)> log_warn;
};

struct PairResult {
    bool paired = false;
    std::string raw_xml;             // clientpairingsecret 阶段的原始响应
    std::string server_cert_pem;     // plaincert 解出的服务端证书
    std::string server_cert_sha256;  // 上述证书的 SHA-256 指纹
    std::string pin_cert_path;       // 成功后写入的证书文件路径
    std::string pin_sha256_path;     // 成功后写入的指纹文件路径
    std::vector<PairStageRecord> stages;
};

// 配对失败：带阶段名与服务端原始 status_code/status_message。
class PairError : public std::runtime_error {
public:
    PairError(const std::string& stage, const std::string& message, int http_status,
              int nv_status_code, const std::string& status_message,
              const std::string& response_body);
    ~PairError() override;

    const std::string& stage() const { return stage_; }
    int http_status() const { return http_status_; }
    int nv_status_code() const { return nv_status_code_; }
    const std::string& status_message() const { return status_message_; }
    const std::string& response_body() const { return response_body_; }

private:
    std::string stage_;
    int http_status_;
    int nv_status_code_;
    std::string status_message_;
    std::string response_body_;
};

// 认证链失败标记（缺 pin / 指纹不符）。持有该标记的异常必须保留具体类型、停止
// 本次业务重试，由外层统一进入配对或指纹恢复界面，不得被包装成 network /
// pair-failed 或当作可重试错误。
class PinAuthError {
public:
    virtual ~PinAuthError() {}
};

// 新 pin 记录的文件名编码 host 与文件内 host= 不一致（磁盘冲突/被篡改）。
// 该记录不得被读取、覆盖或删除；调用方应按“记录冲突”报告，而不是当成网络错误
// 或普通指纹不匹配。
class PinOwnershipConflict : public std::runtime_error {
public:
    explicit PinOwnershipConflict(const std::string& message) : std::runtime_error(message) {}
};

// 本地确定性失败（记录损坏/归属冲突/提交写入失败）：不是网络错误。外层应停止
// 本次业务重试并进入信任恢复界面，而不是按 status_code=0 当作传输失败重试。
class PairRecordError : public PairError {
public:
    PairRecordError(const std::string& stage, const std::string& message);
    ~PairRecordError() override;
};

// 配对提交与另一会话/写者的并发变更冲突（当前记录已变）：确定性、可通过自动
// 换码重试恢复，不得按网络错误退避。
class PairConflictError : public PairError {
public:
    PairConflictError(const std::string& stage, const std::string& message);
    ~PairConflictError() override;
};

// ---- 服务端证书指纹固定（TOFU）----
// 新记录（独立命名空间，单文件）：
//   <state_dir>/pins/h-<host 字节长度>-<host 的百分号编码>.pin，权限 0644；
//   编码后过长时用 x-<长度>-<sha256(host)>.pin（不会出现路径分隔符折叠）。
// 内容逐行：
//   host=<精确 host 字符串>
//   port=<1..65535>
//   sha256=<大写、冒号分隔的证书 SHA-256>
//   -----BEGIN CERTIFICATE----- ...（服务端证书 PEM）
// 文件名不含 host 原文（避免 `/`→`_` 之类的折叠撞名）；文件内 host= 是权威归属，
// 读取与删除都会逐字节核对。写入用「临时文件 fsync + 一次 rename + fsync 目录」。
// 旧命名（写死的解析规则）：<state_dir>/server-<host>-<port>.pem 与同名 .sha256。
//   <port> = 文件 stem 末尾的连续数字组（1..5 位、1..65535），其前 '-' 之前是 host；
//   只有 .pem/.sha256 成对存在才算旧记录，缺一半的是残件（不使用；删除时可清理但
//   整体按“部分清理”返回 false）。
//   中间版本曾写过的 host-only 命名 server-<host>.pem 从未发布，不予识别：按上面的
//   规则 server-a-47984.* 归 host "a" 端口 47984，server-a.* 因末尾不是数字组被忽略。
// 迁移条件：该 host 字节集为 [A-Za-z0-9.-] 且不含 '_'（此时旧 sanitize 是单射，归属
// 可解析）、候选全部可读、指纹唯一；否则不迁移、不使用，按需要重新配对处理。
// 同一 host 只要存在任何可用 pin，就必须与握手证书匹配，与端口无关。
struct ServerPin {
    std::string host;
    uint16_t https_port = 0;  // 记录中/旧文件名中的 HTTPS 端口（诊断与迁移用）
    std::string cert_path;    // 新记录时 cert_path/sha256_path 指向同一个文件
    std::string sha256_path;
    std::string cert_pem;  // 仅在 exists() 时有效
    std::string sha256;    // 仅 exists() 时有效；大写冒号分隔
    bool legacy = false;   // 来自旧命名，尚未迁移
    bool exists() const { return !sha256.empty(); }
};

// 读取该 host 的 pin（新记录优先；旧记录仅在归属可解析且指纹唯一时使用）。
// 不存在时返回 exists()==false；记录损坏或 I/O 错误抛 std::runtime_error；
// 新记录文件内 host= 与文件名编码不一致时抛 PinOwnershipConflict（归属冲突，
// 该记录不得读取、覆盖或删除）。
ServerPin load_server_pin(const std::string& state_dir, const std::string& host,
                          uint16_t https_port);

// 该 host 是否存在任何 pin 记录（新记录或可解析的旧候选，完整或残缺）。
bool has_server_pin(const std::string& state_dir, const std::string& host);

// 比对握手得到的服务端证书指纹。返回空串表示通过，否则为错误说明。
// 没有 pin 时返回空串；调用方必须先把「没有 pin」当成未配对（fail-closed），
// 不能把这里的空串当成已认证。
std::string check_server_pin(const ServerPin& pin, const std::string& peer_sha256);

// 生成 0000-9999 等概率的 4 位十进制配对码（snprintf %04u 保留前导零）。后端拿它
// 立即调用 pair()；配对码本身绝不写入日志。随机源不可用时抛 std::runtime_error。
std::string generate_pairing_code();

// 旧命名校验通过后迁移为新记录。提交与删除/其它写者串行，并在同一把锁内复核
// 当前记录仍与开始时读到的那份一致；记录消失、指纹已变或已被别的写者迁移时
// 放弃迁移并返回 false。只有真正写入失败才抛异常；reason 可空。
bool promote_server_pin(const std::string& state_dir, const ServerPin& pin,
                        std::string* reason);

// 删除该 host 的全部 pin 记录：新记录（主文件名即无歧义编码，可直接确定归属；
// 哈希回退形式核对 host=）与可解析归属的旧命名候选。解析不出归属的文件（含
// .tmp-* 残件）一律不碰。缺一半的旧命名残件可删，但整体计入“部分清理”。
// 新记录若解析出的 host= 与文件名不一致（PinOwnershipConflict）：不删除，
// conflict 返回冲突说明（可空），并返回 false。
// removed 返回实际删除的文件数（可空）。
// 返回 true 表示全部删除成功或本来就不存在；任一删除/目录 fsync 失败、存在不完整
// 残件或归属冲突时返回 false（保留恢复入口）。
bool forget_server_pin(const std::string& state_dir, const std::string& host,
                       size_t* removed, std::string* conflict);

// ---- 按主机的客户端身份 ----
// 自动配对恢复前为该 host 轮换客户端身份证书，避免 Sunshine 2026.906+ 在同一张
// 证书再次配对时追加重复记录并以 401 拒绝（上游 issue #5696）。文件名用与 pin
// 记录相同的 host 编码（h-<host 字节长度>-<百分号编码>，过长退回
// x-<长度>-<sha256(host)>）：
//   <state_dir>/identity-<host 编码>.crt   0644
//   <state_dir>/identity-<host 编码>.key   0600
// 全局 identity.crt/identity.key/uniqueid 保持不动：升级后已配对主机没有专用文件，
// 继续用全局身份（行为不变）；只有进入过自动配对恢复（本地记录被删/主机撤销/
// 主机证书变化）的 host 才会生成专用身份。
std::string host_identity_cert_path(const std::string& state_dir, const std::string& host);
std::string host_identity_key_path(const std::string& state_dir, const std::string& host);

// 读取该 host 的专用身份（只读，不生成不修复）。两份文件都不存在时返回 false 且
// error 为空（调用方用全局身份）；只存在其一、不可解析或证书与私钥不匹配时返回
// false 并填 error。成功时 out 的 cert_path/key_path/cert_pem 指向专用身份；
// uniqueid 不从专用身份取（调用方沿用全局 uniqueid）。
bool load_host_identity(const std::string& state_dir, const std::string& host,
                        Identity* out, std::string* error);

// 为该 host 生成并覆盖写入一对新身份：先生成到临时文件并 fsync，再依次 rename
// 私钥、证书，最后 fsync 状态目录。失败返回 false 并填 error，不抛异常（自动
// 恢复流程会继续用当前身份配对，不因此中止）。成功后该 host 之后构造的
// NvHttpClient 与配对流程都用新身份。
bool rotate_host_identity(const std::string& state_dir, const std::string& host,
                          std::string* error);

// ---- 密码学原语（配对流程与 --selftest 共用）----
// AES-128 密钥 = SHA-256(salt16 || pin) 的前 16 字节（crypto.cpp:324-338）。
std::vector<uint8_t> pairing_key(const std::vector<uint8_t>& salt, const std::string& pin);

// AES-128-ECB，无填充；data 长度必须是 16 的倍数（crypto.cpp:222-273）。
std::vector<uint8_t> aes128_ecb(const std::vector<uint8_t>& key,
                                const std::vector<uint8_t>& data, bool encrypt);

// ---- 配对流程 ----
// 依次执行 getservercert -> clientchallenge -> serverchallengeresp ->
// clientpairingsecret（明文）-> pairchallenge（TLS），失败抛 PairError。
PairResult run_pairing(const Identity& identity, const PairOptions& options,
                       const PairTransport& transport, const PairProgress& progress = {});

}  // namespace sunshine
}  // namespace tg
