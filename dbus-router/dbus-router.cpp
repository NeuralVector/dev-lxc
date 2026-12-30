// dbus-router.cpp — Dual-bus D-Bus session router (C++17, POSIX/Linux, zero external deps)
//
// Modeled after lxg's container/dbus router (https://github.com/mateussouzaweb/lxg).
// Routes container D-Bus traffic between the container's private session bus and the
// host's xdg-dbus-proxy socket using talk/own rules, with full SASL EXTERNAL +
// SCM_RIGHTS Unix FD passing support.
//
// Build:
//   g++ -std=c++17 -O2 -Wall -Wextra -pthread dbus-router.cpp -o dbus-router
//
// Run (defaults match raw LXC layout with host / mounted at /run/host):
//   ./dbus-router
//   ./deskbox-dbus-router --listen /run/user/1000/deskbox-router --container /run/user/1000/bus --host /run/host/run/user/1000/deskbox-bus

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Constants & Protocol Definitions
// ---------------------------------------------------------------------------

constexpr uint8_t kTypeMethodCall   = 1;
constexpr uint8_t kTypeMethodReturn = 2;
constexpr uint8_t kTypeError        = 3;
constexpr uint8_t kTypeSignal       = 4;

constexpr uint8_t kHeaderPath        = 1;
constexpr uint8_t kHeaderInterface   = 2;
constexpr uint8_t kHeaderMember      = 3;
constexpr uint8_t kHeaderErrorName   = 4;
constexpr uint8_t kHeaderReplySerial = 5;
constexpr uint8_t kHeaderDestination = 6;
constexpr uint8_t kHeaderSender      = 7;
constexpr uint8_t kHeaderSignature   = 8;
constexpr uint8_t kHeaderUnixFDs     = 9;

constexpr uint32_t kMaxMessageSize = 134217728; // 128 MiB (D-Bus spec limit)
constexpr size_t   kMaxFDsPerMsg   = 256;

constexpr const char* kSaslRejected      = "REJECTED EXTERNAL\r\n";
constexpr const char* kSaslOK            = "OK 10000000000000000000000000000000\r\n";
constexpr const char* kSaslDataChallenge = "DATA\r\n";
constexpr const char* kSaslAgreeUnixFD   = "AGREE_UNIX_FD\r\n";

enum class Target { Container, Host };
enum class HostPendingKind : uint8_t { Swallow, Forward };

// Global shutdown pipe for clean SIGINT/SIGTERM wake-up
int g_sig_pipe[2] = {-1, -1};

void handle_signal(int) {
    if (g_sig_pipe[1] >= 0) {
        char b = 1;
        ssize_t ignored = write(g_sig_pipe[1], &b, 1);
        (void)ignored;
    }
}

// ---------------------------------------------------------------------------
// Routing Rules (matches lxg container/dbus/rules.go)
// ---------------------------------------------------------------------------

struct RoutingRules {
    std::vector<std::string> host_talk = {
        "org.freedesktop.portal.*",
        "org.freedesktop.Notifications",
        "org.freedesktop.secrets",
        "org.freedesktop.ScreenSaver",
        "org.kde.StatusNotifierWatcher",
        "org.freedesktop.StatusNotifierWatcher",
        "org.freedesktop.Flatpak.*",
    };

    std::vector<std::string> host_own = {
        "org.mpris.MediaPlayer2.*",
        "org.freedesktop.StatusNotifierItem-*",
        "org.kde.StatusNotifierItem-*",
    };

    static bool match_rule(const std::string& pattern, const std::string& name) {
        if (pattern == name) return true;
        if (pattern.size() >= 2 && pattern.compare(pattern.size() - 2, 2, ".*") == 0) {
            std::string prefix = pattern.substr(0, pattern.size() - 2);
            if (name == prefix) return true;
            if (name.size() > prefix.size() &&
                name.compare(0, prefix.size(), prefix) == 0 &&
                name[prefix.size()] == '.') {
                return true;
            }
            return false;
        }
        if (!pattern.empty() && pattern.back() == '*') {
            std::string prefix = pattern.substr(0, pattern.size() - 1);
            return name.size() >= prefix.size() &&
                   name.compare(0, prefix.size(), prefix) == 0;
        }
        return false;
    }

    Target route_destination(const std::string& destination) const {
        if (destination.empty()) return Target::Container;
        for (const auto& rule : host_talk) {
            if (match_rule(rule, destination)) return Target::Host;
        }
        return Target::Container;
    }

    Target route_ownership(const std::string& name) const {
        if (name.empty()) return Target::Container;
        for (const auto& rule : host_own) {
            if (match_rule(rule, name)) return Target::Host;
        }
        return Target::Container;
    }

    bool match_signal_rule_host(const std::string& rule) const {
        size_t start = 0;
        while (start < rule.size()) {
            size_t comma = rule.find(',', start);
            std::string part = (comma == std::string::npos)
                                   ? rule.substr(start)
                                   : rule.substr(start, comma - start);
            start = (comma == std::string::npos) ? rule.size() : comma + 1;

            auto trim = [](std::string& s, const char* chars) {
                size_t a = s.find_first_not_of(chars);
                if (a == std::string::npos) { s.clear(); return; }
                size_t b = s.find_last_not_of(chars);
                s = s.substr(a, b - a + 1);
            };

            trim(part, " \t\r\n");
            if (part.empty()) continue;

            size_t sep = part.find('=');
            if (sep == std::string::npos || sep == 0) continue;

            std::string val = part.substr(sep + 1);
            trim(val, " \t\r\n");
            trim(val, "\"'");
            if (val.empty()) continue;

            if (val.compare(0, 24, "/org/freedesktop/portal/") == 0) return true;
            for (const auto& talk : host_talk) {
                if (match_rule(talk, val)) return true;
            }
        }
        return false;
    }
};

// ---------------------------------------------------------------------------
// Low-level Socket & Endian Helpers
// ---------------------------------------------------------------------------

inline size_t align_up(size_t offset, size_t n) {
    size_t rem = offset % n;
    return rem == 0 ? offset : offset + (n - rem);
}

inline uint32_t read_u32(const uint8_t* p, uint8_t endian) {
    if (endian == 'B') {
        return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) |
               (uint32_t(p[2]) << 8)  |  uint32_t(p[3]);
    }
    return  uint32_t(p[0])        | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline void write_u32(uint8_t* p, uint32_t v, uint8_t endian) {
    if (endian == 'B') {
        p[0] = uint8_t((v >> 24) & 0xff);
        p[1] = uint8_t((v >> 16) & 0xff);
        p[2] = uint8_t((v >> 8)  & 0xff);
        p[3] = uint8_t(v & 0xff);
    } else {
        p[0] = uint8_t(v & 0xff);
        p[1] = uint8_t((v >> 8)  & 0xff);
        p[2] = uint8_t((v >> 16) & 0xff);
        p[3] = uint8_t((v >> 24) & 0xff);
    }
}

bool send_all(int fd, const void* data, size_t len) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool recv_byte(int fd, uint8_t& out) {
    while (true) {
        ssize_t n = recv(fd, &out, 1, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        return n == 1;
    }
}

bool recv_line(int fd, std::string& out, size_t max_len = 4096) {
    out.clear();
    while (out.size() < max_len) {
        uint8_t ch = 0;
        if (!recv_byte(fd, ch)) return false;
        out.push_back(static_cast<char>(ch));
        if (ch == '\n') return true;
    }
    return false;
}

int dial_unix(const std::string& path) {
    if (path.size() >= sizeof(sockaddr_un::sun_path)) return -1;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

    if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// ---------------------------------------------------------------------------
// SASL Handshake (matches lxg container/dbus/sasl.go)
// ---------------------------------------------------------------------------

// Reading 1 byte at a time during SASL (only ~3-4 short lines) guarantees we
// never over-read into the binary D-Bus stream or lose attached SCM_RIGHTS FDs.
bool authenticate_client(int fd) {
    uint8_t first = 0;
    if (!recv_byte(fd, first) || first != 0) return false;

    std::string line;
    while (true) {
        if (!recv_line(fd, line)) return false;
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) {
            line.pop_back();
        }

        std::istringstream iss(line);
        std::vector<std::string> parts;
        for (std::string tok; iss >> tok;) parts.push_back(std::move(tok));

        if (parts.empty()) {
            if (!send_all(fd, kSaslRejected, std::strlen(kSaslRejected))) return false;
            continue;
        }

        const std::string& cmd = parts[0];
        if (cmd == "AUTH") {
            if (parts.size() == 1 || parts[1] != "EXTERNAL") {
                if (!send_all(fd, kSaslRejected, std::strlen(kSaslRejected))) return false;
            } else if (parts.size() >= 3) {
                if (!send_all(fd, kSaslOK, std::strlen(kSaslOK))) return false;
            } else {
                if (!send_all(fd, kSaslDataChallenge, std::strlen(kSaslDataChallenge))) return false;
            }
        } else if (cmd == "DATA") {
            if (!send_all(fd, kSaslOK, std::strlen(kSaslOK))) return false;
        } else if (cmd == "NEGOTIATE_UNIX_FD") {
            if (!send_all(fd, kSaslAgreeUnixFD, std::strlen(kSaslAgreeUnixFD))) return false;
        } else if (cmd == "BEGIN") {
            return true;
        } else {
            if (!send_all(fd, kSaslRejected, std::strlen(kSaslRejected))) return false;
        }
    }
}

bool authenticate_upstream(int fd) {
    std::string uid_str = std::to_string(geteuid());
    static const char kHex[] = "0123456789abcdef";
    std::string uid_hex;
    uid_hex.reserve(uid_str.size() * 2);
    for (unsigned char c : uid_str) {
        uid_hex.push_back(kHex[c >> 4]);
        uid_hex.push_back(kHex[c & 0x0f]);
    }

    std::string auth_cmd;
    auth_cmd.push_back('\0');
    auth_cmd += "AUTH EXTERNAL " + uid_hex + "\r\n";
    if (!send_all(fd, auth_cmd.data(), auth_cmd.size())) return false;

    std::string resp;
    if (!recv_line(fd, resp)) return false;
    if (resp.compare(0, 2, "OK") != 0) return false;

    const char* neg = "NEGOTIATE_UNIX_FD\r\n";
    if (!send_all(fd, neg, std::strlen(neg))) return false;
    if (!recv_line(fd, resp)) return false; // non-fatal if rejected

    const char* begin = "BEGIN\r\n";
    return send_all(fd, begin, std::strlen(begin));
}

// ---------------------------------------------------------------------------
// D-Bus Wire Message & Reader/Writer (matches lxg container/dbus/wire.go)
// ---------------------------------------------------------------------------

struct Message {
    uint8_t  endianness    = 'l';
    uint8_t  type          = 0;
    uint8_t  flags         = 0;
    uint8_t  version       = 1;
    uint32_t body_length   = 0;
    uint32_t serial        = 0;
    uint32_t header_length = 0;
    uint32_t total_length  = 0;

    std::string path;
    std::string interface;
    std::string member;
    std::string error_name;
    uint32_t    reply_serial = 0;
    std::string destination;
    std::string sender;
    std::string signature;
    uint32_t    unix_fds = 0;

    std::vector<uint8_t> raw;
    std::vector<int>     fds;

    Message() = default;
    ~Message() { close_fds(); }

    Message(const Message&) = delete;
    Message& operator=(const Message&) = delete;
    Message(Message&& other) noexcept = default;
    Message& operator=(Message&& other) noexcept = default;

    void close_fds() {
        for (int fd : fds) {
            if (fd >= 0) close(fd);
        }
        fds.clear();
    }
};

std::vector<int> dup_fds(const std::vector<int>& src) {
    std::vector<int> out;
    out.reserve(src.size());
    for (int fd : src) {
        int d = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (d < 0) {
            for (int c : out) close(c);
            out.clear();
            return out;
        }
        out.push_back(d);
    }
    return out;
}

std::unique_ptr<Message> parse_header(std::vector<uint8_t> raw) {
    if (raw.size() < 16) return nullptr;

    uint8_t endian = raw[0];
    if (endian != 'l' && endian != 'B') return nullptr;

    uint32_t body_len    = read_u32(raw.data() + 4, endian);
    uint32_t serial      = read_u32(raw.data() + 8, endian);
    uint32_t fields_len  = read_u32(raw.data() + 12, endian);
    uint32_t padded_hdr  = static_cast<uint32_t>(align_up(16 + size_t(fields_len), 8));

    auto msg = std::make_unique<Message>();
    msg->endianness    = endian;
    msg->type          = raw[1];
    msg->flags         = raw[2];
    msg->version       = raw[3];
    msg->body_length   = body_len;
    msg->serial        = serial;
    msg->header_length = padded_hdr;
    msg->total_length  = padded_hdr + body_len;

    size_t pos = 16;
    size_t end = 16 + size_t(fields_len);
    if (end > raw.size()) return nullptr;

    while (pos < end) {
        pos = align_up(pos, 8);
        if (pos >= end) break;

        uint8_t code = raw[pos++];
        if (pos >= end) break;

        uint8_t sig_len = raw[pos++];
        if (pos + sig_len >= end) break;

        std::string sig(reinterpret_cast<const char*>(raw.data() + pos), sig_len);
        pos += sig_len + 1; // skip signature + NUL

        if (sig == "s" || sig == "o") {
            pos = align_up(pos, 4);
            if (pos + 4 > end) break;
            uint32_t str_len = read_u32(raw.data() + pos, endian);
            pos += 4;
            if (pos + str_len + 1 > raw.size()) break;
            std::string val(reinterpret_cast<const char*>(raw.data() + pos), str_len);
            pos += str_len + 1;

            switch (code) {
                case kHeaderPath:        msg->path        = std::move(val); break;
                case kHeaderInterface:   msg->interface   = std::move(val); break;
                case kHeaderMember:      msg->member      = std::move(val); break;
                case kHeaderErrorName:   msg->error_name  = std::move(val); break;
                case kHeaderDestination: msg->destination = std::move(val); break;
                case kHeaderSender:      msg->sender      = std::move(val); break;
                default: break;
            }
        } else if (sig == "u") {
            pos = align_up(pos, 4);
            if (pos + 4 > raw.size()) break;
            uint32_t uval = read_u32(raw.data() + pos, endian);
            pos += 4;
            if (code == kHeaderReplySerial) msg->reply_serial = uval;
            else if (code == kHeaderUnixFDs) msg->unix_fds = uval;
        } else if (sig == "g") {
            if (pos >= end) break;
            uint8_t slen = raw[pos++];
            if (pos + slen + 1 > raw.size()) break;
            if (code == kHeaderSignature) {
                msg->signature.assign(reinterpret_cast<const char*>(raw.data() + pos), slen);
            }
            pos += size_t(slen) + 1;
        } else {
            break;
        }
    }

    msg->raw = std::move(raw);
    return msg;
}

class MessageReader {
public:
    explicit MessageReader(int fd) : fd_(fd) {
        buf_.reserve(4096);
    }

    ~MessageReader() {
        for (int fd : pending_fds_) {
            if (fd >= 0) close(fd);
        }
        pending_fds_.clear();
    }

    std::unique_ptr<Message> read_message() {
        while (buf_.size() < 16) {
            if (!read_more()) return nullptr;
        }

        uint8_t endian = buf_[0];
        if (endian != 'l' && endian != 'B') return nullptr;

        uint32_t body_len   = read_u32(buf_.data() + 4, endian);
        uint32_t fields_len = read_u32(buf_.data() + 12, endian);
        size_t padded_hdr   = align_up(16 + size_t(fields_len), 8);
        size_t total_len    = padded_hdr + size_t(body_len);
        if (total_len > kMaxMessageSize) return nullptr;

        while (buf_.size() < total_len) {
            if (!read_more()) return nullptr;
        }

        std::vector<uint8_t> raw(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(total_len));
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(total_len));

        auto msg = parse_header(std::move(raw));
        if (!msg) return nullptr;

        if (msg->unix_fds > 0) {
            while (pending_fds_.size() < msg->unix_fds) {
                if (!read_more()) return nullptr;
            }
            msg->fds.assign(pending_fds_.begin(),
                            pending_fds_.begin() + static_cast<ptrdiff_t>(msg->unix_fds));
            pending_fds_.erase(pending_fds_.begin(),
                               pending_fds_.begin() + static_cast<ptrdiff_t>(msg->unix_fds));
        }

        return msg;
    }

private:
    bool read_more() {
        uint8_t tmp[65536];
        alignas(cmsghdr) uint8_t cbuf[CMSG_SPACE(sizeof(int) * kMaxFDsPerMsg)];

        iovec iov{};
        iov.iov_base = tmp;
        iov.iov_len  = sizeof(tmp);

        msghdr hdr{};
        hdr.msg_iov        = &iov;
        hdr.msg_iovlen     = 1;
        hdr.msg_control    = cbuf;
        hdr.msg_controllen = sizeof(cbuf);

        ssize_t n = -1;
        do {
            n = recvmsg(fd_, &hdr, MSG_CMSG_CLOEXEC);
        } while (n < 0 && errno == EINTR);

        if (n < 0) return false;

        bool got_fds = false;
        for (cmsghdr* cmsg = CMSG_FIRSTHDR(&hdr); cmsg != nullptr; cmsg = CMSG_NXTHDR(&hdr, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS) {
                size_t data_len = cmsg->cmsg_len - CMSG_LEN(0);
                size_t count    = data_len / sizeof(int);
                const int* fds  = reinterpret_cast<const int*>(CMSG_DATA(cmsg));
                for (size_t i = 0; i < count; ++i) {
                    pending_fds_.push_back(fds[i]);
                    got_fds = true;
                }
            }
        }

        if (n > 0) {
            buf_.insert(buf_.end(), tmp, tmp + n);
            return true;
        }
        return got_fds; // n == 0 with no FDs means EOF
    }

    int                  fd_;
    std::vector<uint8_t> buf_;
    std::vector<int>     pending_fds_;
};

bool write_message(int fd, const Message& msg) {
    if (msg.raw.empty()) return true;

    if (msg.fds.empty()) {
        return send_all(fd, msg.raw.data(), msg.raw.size());
    }

    size_t fd_bytes = msg.fds.size() * sizeof(int);
    std::vector<uint8_t> cbuf(CMSG_SPACE(fd_bytes), 0);

    iovec iov{};
    iov.iov_base = const_cast<uint8_t*>(msg.raw.data());
    iov.iov_len  = msg.raw.size();

    msghdr hdr{};
    hdr.msg_iov        = &iov;
    hdr.msg_iovlen     = 1;
    hdr.msg_control    = cbuf.data();
    hdr.msg_controllen = cbuf.size();

    cmsghdr* cmsg = CMSG_FIRSTHDR(&hdr);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type  = SCM_RIGHTS;
    cmsg->cmsg_len   = CMSG_LEN(fd_bytes);
    std::memcpy(CMSG_DATA(cmsg), msg.fds.data(), fd_bytes);

    ssize_t n = -1;
    do {
        n = sendmsg(fd, &hdr, MSG_NOSIGNAL);
    } while (n < 0 && errno == EINTR);

    if (n <= 0) return false;
    if (static_cast<size_t>(n) < msg.raw.size()) {
        return send_all(fd, msg.raw.data() + n, msg.raw.size() - static_cast<size_t>(n));
    }
    return true;
}

// ---------------------------------------------------------------------------
// Body Helpers (string arrays, body strings, synthetic Error replies)
// ---------------------------------------------------------------------------

std::vector<std::string> extract_body_strings(const Message& msg) {
    std::vector<std::string> out;
    if (msg.header_length + 4 > msg.raw.size()) return out;

    const uint8_t* body = msg.raw.data() + msg.header_length;
    size_t body_size    = msg.raw.size() - msg.header_length;
    size_t pos          = 0;

    while (pos + 4 <= body_size) {
        pos = align_up(pos, 4);
        if (pos + 4 > body_size) break;
        uint32_t slen = read_u32(body + pos, msg.endianness);
        pos += 4;
        if (pos + slen + 1 > body_size) break;
        out.emplace_back(reinterpret_cast<const char*>(body + pos), slen);
        pos += slen + 1;
    }
    return out;
}

std::string extract_first_string_arg(const Message& msg) {
    auto strs = extract_body_strings(msg);
    return strs.empty() ? std::string{} : strs[0];
}

std::optional<std::vector<std::string>> parse_string_array(const Message& msg) {
    if (msg.header_length + 4 > msg.raw.size()) return std::nullopt;
    const uint8_t* body = msg.raw.data() + msg.header_length;
    size_t body_size    = msg.raw.size() - msg.header_length;

    uint32_t arr_len = read_u32(body, msg.endianness);
    size_t end       = 4 + size_t(arr_len);
    if (end > body_size) return std::nullopt;

    std::vector<std::string> out;
    size_t pos = 4;
    while (pos < end) {
        pos = align_up(pos, 4);
        if (pos + 4 > end) break;
        uint32_t slen = read_u32(body + pos, msg.endianness);
        pos += 4;
        if (pos + slen + 1 > body_size) return std::nullopt;
        out.emplace_back(reinterpret_cast<const char*>(body + pos), slen);
        pos += slen + 1;
    }
    return out;
}

std::vector<uint8_t> encode_string_array(uint8_t endian, const std::vector<std::string>& names) {
    std::vector<uint8_t> inner;
    for (const auto& name : names) {
        while (inner.size() % 4 != 0) inner.push_back(0);
        uint8_t lenbuf[4];
        write_u32(lenbuf, static_cast<uint32_t>(name.size()), endian);
        inner.insert(inner.end(), lenbuf, lenbuf + 4);
        inner.insert(inner.end(), name.begin(), name.end());
        inner.push_back(0);
    }
    std::vector<uint8_t> out(4 + inner.size());
    write_u32(out.data(), static_cast<uint32_t>(inner.size()), endian);
    std::memcpy(out.data() + 4, inner.data(), inner.size());
    return out;
}

std::unique_ptr<Message> replace_body(const Message& base, const std::vector<uint8_t>& body) {
    size_t hdr_len = std::min<size_t>(base.header_length, base.raw.size());
    std::vector<uint8_t> raw(hdr_len + body.size());
    std::memcpy(raw.data(), base.raw.data(), hdr_len);
    if (!body.empty()) {
        std::memcpy(raw.data() + hdr_len, body.data(), body.size());
    }
    write_u32(raw.data() + 4, static_cast<uint32_t>(body.size()), base.endianness);
    return parse_header(std::move(raw));
}

std::unique_ptr<Message> merge_name_list_replies(const Message& cont_msg, const Message& host_msg) {
    const Message* base = &cont_msg;
    if (cont_msg.type != kTypeMethodReturn) {
        if (host_msg.type == kTypeMethodReturn) base = &host_msg;
        else return parse_header(cont_msg.raw);
    }

    std::vector<std::string> merged;
    std::unordered_set<std::string> seen;
    auto collect = [&](const Message& m) {
        if (m.type != kTypeMethodReturn) return;
        auto parsed = parse_string_array(m);
        if (!parsed) return;
        for (auto& s : *parsed) {
            if (seen.insert(s).second) merged.push_back(std::move(s));
        }
    };
    collect(cont_msg);
    collect(host_msg);

    auto body = encode_string_array(base->endianness, merged);
    return replace_body(*base, body);
}

void append_field_string(std::vector<uint8_t>& buf, uint8_t code, const std::string& val) {
    while ((16 + buf.size()) % 8 != 0) buf.push_back(0);
    buf.push_back(code);
    buf.push_back(1);
    buf.push_back('s');
    buf.push_back(0);
    while ((16 + buf.size()) % 4 != 0) buf.push_back(0);
    uint8_t lenbuf[4];
    write_u32(lenbuf, static_cast<uint32_t>(val.size()), 'l');
    buf.insert(buf.end(), lenbuf, lenbuf + 4);
    buf.insert(buf.end(), val.begin(), val.end());
    buf.push_back(0);
}

void append_field_u32(std::vector<uint8_t>& buf, uint8_t code, uint32_t val) {
    while ((16 + buf.size()) % 8 != 0) buf.push_back(0);
    buf.push_back(code);
    buf.push_back(1);
    buf.push_back('u');
    buf.push_back(0);
    while ((16 + buf.size()) % 4 != 0) buf.push_back(0);
    uint8_t vbuf[4];
    write_u32(vbuf, val, 'l');
    buf.insert(buf.end(), vbuf, vbuf + 4);
}

void append_field_signature(std::vector<uint8_t>& buf, const std::string& sig) {
    while ((16 + buf.size()) % 8 != 0) buf.push_back(0);
    buf.push_back(kHeaderSignature);
    buf.push_back(1);
    buf.push_back('g');
    buf.push_back(0);
    buf.push_back(static_cast<uint8_t>(sig.size()));
    buf.insert(buf.end(), sig.begin(), sig.end());
    buf.push_back(0);
}

std::unique_ptr<Message> new_error_message(const Message& reply_to,
                                           const std::string& error_name,
                                           const std::string& error_text,
                                           uint32_t serial) {
    std::vector<uint8_t> body(4 + error_text.size() + 1, 0);
    write_u32(body.data(), static_cast<uint32_t>(error_text.size()), 'l');
    std::memcpy(body.data() + 4, error_text.data(), error_text.size());

    std::vector<uint8_t> fields;
    append_field_string(fields, kHeaderErrorName, error_name);
    append_field_u32(fields, kHeaderReplySerial, reply_to.serial);
    if (!reply_to.sender.empty()) {
        append_field_string(fields, kHeaderDestination, reply_to.sender);
    }
    append_field_signature(fields, "s");

    size_t padded_hdr = align_up(16 + fields.size(), 8);
    std::vector<uint8_t> raw(padded_hdr + body.size(), 0);
    raw[0] = 'l';
    raw[1] = kTypeError;
    raw[2] = 0x01; // NO_REPLY_EXPECTED
    raw[3] = 1;
    write_u32(raw.data() + 4, static_cast<uint32_t>(body.size()), 'l');
    write_u32(raw.data() + 8, serial, 'l');
    write_u32(raw.data() + 12, static_cast<uint32_t>(fields.size()), 'l');
    std::memcpy(raw.data() + 16, fields.data(), fields.size());
    std::memcpy(raw.data() + padded_hdr, body.data(), body.size());

    return parse_header(std::move(raw));
}

// ---------------------------------------------------------------------------
// Portal Object Path Translation (Container Unique Name <-> Host Unique Name)
// ---------------------------------------------------------------------------

std::string unique_name_to_portal_token(const std::string& uname) {
    std::string out;
    out.reserve(uname.size());
    size_t start = (!uname.empty() && uname[0] == ':') ? 1 : 0;
    for (size_t i = start; i < uname.size(); ++i) {
        out.push_back(uname[i] == '.' ? '_' : uname[i]);
    }
    return out;
}

std::string rewrite_portal_string(const std::string& s,
                                  const std::string& from_token,
                                  const std::string& to_token,
                                  bool& changed) {
    static const char* kPrefixes[] = {
        "/org/freedesktop/portal/desktop/request/",
        "/org/freedesktop/portal/desktop/session/",
    };
    std::string out = s;
    for (const char* prefix : kPrefixes) {
        std::string needle = std::string(prefix) + from_token + "/";
        std::string repl   = std::string(prefix) + to_token + "/";
        size_t pos = 0;
        while ((pos = out.find(needle, pos)) != std::string::npos) {
            out.replace(pos, needle.size(), repl);
            pos += repl.size();
            changed = true;
        }
    }
    return out;
}

size_t dbus_type_alignment(char c) {
    switch (c) {
        case 'y': case 'g': case 'v': return 1;
        case 'n': case 'q':           return 2;
        case 'b': case 'i': case 'u': case 'h':
        case 's': case 'o': case 'a': return 4;
        case 'x': case 't': case 'd':
        case '(': case '{':           return 8;
        default:                      return 1;
    }
}

size_t dbus_next_complete_type(const std::string& sig, size_t pos) {
    if (pos >= sig.size()) return pos;
    char c = sig[pos];
    if (c == 'a') {
        return dbus_next_complete_type(sig, pos + 1);
    }
    if (c == '(' || c == '{') {
        char close = (c == '(') ? ')' : '}';
        int depth = 1;
        ++pos;
        while (pos < sig.size() && depth > 0) {
            if (sig[pos] == c) ++depth;
            else if (sig[pos] == close) --depth;
            ++pos;
        }
        return pos;
    }
    return pos + 1;
}

struct DbusBodyRewriter {
    const uint8_t*     in;
    size_t             in_size;
    uint8_t            endian;
    const std::string& from_token;
    const std::string& to_token;
    size_t             rpos = 0;
    std::vector<uint8_t> out;
    bool               changed = false;

    bool align_read(size_t a) {
        rpos = align_up(rpos, a);
        return rpos <= in_size;
    }

    void align_write(size_t a) {
        while (out.size() % a != 0) out.push_back(0);
    }

    bool copy_fixed(size_t a, size_t sz) {
        if (!align_read(a) || rpos + sz > in_size) return false;
        align_write(a);
        out.insert(out.end(), in + rpos, in + rpos + sz);
        rpos += sz;
        return true;
    }

    bool rewrite_signature(const std::string& sig) {
        size_t spos = 0;
        while (spos < sig.size()) {
            if (!rewrite_type(sig, spos)) return false;
        }
        return true;
    }

    bool rewrite_type(const std::string& sig, size_t& spos) {
        if (spos >= sig.size()) return false;
        char c = sig[spos++];
        switch (c) {
            case 'y': return copy_fixed(1, 1);
            case 'n': case 'q': return copy_fixed(2, 2);
            case 'b': case 'i': case 'u': case 'h': return copy_fixed(4, 4);
            case 'x': case 't': case 'd': return copy_fixed(8, 8);
            case 'g': {
                if (rpos >= in_size) return false;
                uint8_t len = in[rpos++];
                if (rpos + len + 1 > in_size) return false;
                out.push_back(len);
                out.insert(out.end(), in + rpos, in + rpos + len + 1);
                rpos += len + 1;
                return true;
            }
            case 's': case 'o': {
                if (!align_read(4) || rpos + 4 > in_size) return false;
                uint32_t len = read_u32(in + rpos, endian);
                rpos += 4;
                if (rpos + len + 1 > in_size) return false;
                std::string val(reinterpret_cast<const char*>(in + rpos), len);
                rpos += len + 1;
                std::string nval = rewrite_portal_string(val, from_token, to_token, changed);
                align_write(4);
                uint8_t lenbuf[4];
                write_u32(lenbuf, static_cast<uint32_t>(nval.size()), endian);
                out.insert(out.end(), lenbuf, lenbuf + 4);
                out.insert(out.end(), nval.begin(), nval.end());
                out.push_back(0);
                return true;
            }
            case 'v': {
                if (rpos >= in_size) return false;
                uint8_t len = in[rpos++];
                if (rpos + len + 1 > in_size) return false;
                std::string vsig(reinterpret_cast<const char*>(in + rpos), len);
                out.push_back(len);
                out.insert(out.end(), in + rpos, in + rpos + len + 1);
                rpos += len + 1;
                size_t vspos = 0;
                return rewrite_type(vsig, vspos);
            }
            case 'a': {
                size_t elem_end = dbus_next_complete_type(sig, spos);
                std::string elem_sig = sig.substr(spos, elem_end - spos);
                spos = elem_end;
                if (elem_sig.empty()) return false;

                if (!align_read(4) || rpos + 4 > in_size) return false;
                uint32_t arr_len = read_u32(in + rpos, endian);
                rpos += 4;

                size_t elem_align = dbus_type_alignment(elem_sig[0]);
                if (!align_read(elem_align) || rpos + arr_len > in_size) return false;
                size_t arr_end = rpos + arr_len;

                align_write(4);
                size_t wlen_pos = out.size();
                out.resize(out.size() + 4, 0);
                align_write(elem_align);
                size_t wstart = out.size();

                if (elem_sig == "y") {
                    out.insert(out.end(), in + rpos, in + arr_end);
                    rpos = arr_end;
                } else {
                    while (rpos < arr_end) {
                        size_t es = 0;
                        if (!rewrite_type(elem_sig, es)) return false;
                    }
                }
                uint32_t new_arr_len = static_cast<uint32_t>(out.size() - wstart);
                write_u32(out.data() + wlen_pos, new_arr_len, endian);
                return true;
            }
            case '(': case '{': {
                char close = (c == '(') ? ')' : '}';
                if (!align_read(8)) return false;
                align_write(8);
                while (spos < sig.size() && sig[spos] != close) {
                    if (!rewrite_type(sig, spos)) return false;
                }
                if (spos >= sig.size() || sig[spos] != close) return false;
                ++spos;
                return true;
            }
            default:
                return false;
        }
    }
};

std::unique_ptr<Message> rewrite_message_portal_paths(const Message& msg,
                                                      const std::string& from_token,
                                                      const std::string& to_token) {
    if (from_token.empty() || to_token.empty() || from_token == to_token) return nullptr;

    // Fast pre-check: skip messages that never mention portal desktop paths
    static constexpr char kMarker[] = "/org/freedesktop/portal/desktop/";
    const char* raw_chars = reinterpret_cast<const char*>(msg.raw.data());
    if (std::string_view(raw_chars, msg.raw.size()).find(kMarker) == std::string_view::npos) {
        return nullptr;
    }

    bool any_changed = false;

    // 1. Rewrite header fields if kHeaderPath contains the portal path
    std::vector<uint8_t> new_header(msg.raw.begin(), msg.raw.begin() + msg.header_length);
    if (msg.path.find(kMarker) != std::string::npos) {
        bool path_changed = false;
        std::string new_path = rewrite_portal_string(msg.path, from_token, to_token, path_changed);
        if (path_changed) {
            uint32_t fields_len = read_u32(msg.raw.data() + 12, msg.endianness);
            size_t end = 16 + size_t(fields_len);
            if (end > msg.raw.size()) return nullptr;

            std::vector<uint8_t> fields;
            fields.reserve(fields_len + 32);
            size_t pos = 16;
            while (pos < end) {
                pos = align_up(pos, 8);
                if (pos >= end) break;
                size_t fstart = pos;
                uint8_t code = msg.raw[pos++];
                if (pos >= end) break;
                uint8_t sig_len = msg.raw[pos++];
                if (pos + sig_len >= end) break;
                std::string fsig(reinterpret_cast<const char*>(msg.raw.data() + pos), sig_len);
                pos += sig_len + 1;
                if (fsig == "s" || fsig == "o") {
                    pos = align_up(pos, 4);
                    if (pos + 4 > end) break;
                    uint32_t slen = read_u32(msg.raw.data() + pos, msg.endianness);
                    pos += 4 + slen + 1;
                } else if (fsig == "u") {
                    pos = align_up(pos, 4);
                    pos += 4;
                } else if (fsig == "g") {
                    if (pos >= end) break;
                    uint8_t glen = msg.raw[pos++];
                    pos += size_t(glen) + 1;
                } else {
                    return nullptr;
                }
                if (pos > end) return nullptr;

                while ((16 + fields.size()) % 8 != 0) fields.push_back(0);
                if (code == kHeaderPath && fsig == "o") {
                    fields.push_back(kHeaderPath);
                    fields.push_back(1);
                    fields.push_back('o');
                    fields.push_back(0);
                    while ((16 + fields.size()) % 4 != 0) fields.push_back(0);
                    uint8_t lenbuf[4];
                    write_u32(lenbuf, static_cast<uint32_t>(new_path.size()), msg.endianness);
                    fields.insert(fields.end(), lenbuf, lenbuf + 4);
                    fields.insert(fields.end(), new_path.begin(), new_path.end());
                    fields.push_back(0);
                } else {
                    fields.insert(fields.end(), msg.raw.begin() + fstart, msg.raw.begin() + pos);
                }
            }

            size_t padded_hdr = align_up(16 + fields.size(), 8);
            new_header.assign(padded_hdr, 0);
            std::memcpy(new_header.data(), msg.raw.data(), 12);
            write_u32(new_header.data() + 12, static_cast<uint32_t>(fields.size()), msg.endianness);
            std::memcpy(new_header.data() + 16, fields.data(), fields.size());
            any_changed = true;
        }
    }

    // 2. Rewrite body if it has a signature and contains portal paths
    std::vector<uint8_t> new_body;
    bool body_rewritten = false;
    if (msg.body_length > 0 && !msg.signature.empty() && msg.header_length <= msg.raw.size()) {
        const uint8_t* body_ptr = msg.raw.data() + msg.header_length;
        size_t body_len = msg.raw.size() - msg.header_length;
        if (std::string_view(reinterpret_cast<const char*>(body_ptr), body_len).find(kMarker) != std::string_view::npos) {
            DbusBodyRewriter rw{body_ptr, body_len, msg.endianness, from_token, to_token, 0, {}, false};
            rw.out.reserve(body_len + 32);
            if (rw.rewrite_signature(msg.signature) && rw.rpos == body_len && rw.changed) {
                new_body = std::move(rw.out);
                body_rewritten = true;
                any_changed = true;
            }
        }
    }

    if (!any_changed) return nullptr;

    std::vector<uint8_t> raw;
    if (body_rewritten) {
        raw.reserve(new_header.size() + new_body.size());
        raw.insert(raw.end(), new_header.begin(), new_header.end());
        raw.insert(raw.end(), new_body.begin(), new_body.end());
        write_u32(raw.data() + 4, static_cast<uint32_t>(new_body.size()), msg.endianness);
    } else {
        size_t body_len = msg.raw.size() - msg.header_length;
        raw.reserve(new_header.size() + body_len);
        raw.insert(raw.end(), new_header.begin(), new_header.end());
        raw.insert(raw.end(), msg.raw.begin() + msg.header_length, msg.raw.end());
    }

    auto out = parse_header(std::move(raw));
    if (!out) return nullptr;
    if (!msg.fds.empty()) {
        out->fds = dup_fds(msg.fds);
        if (out->fds.empty()) return nullptr;
    }
    return out;
}

std::unique_ptr<Message> rewrite_header_string_field(const Message& msg,
                                                     uint8_t target_code,
                                                     const std::string& new_val) {
    if (msg.raw.size() < 16 || msg.header_length > msg.raw.size()) return nullptr;
    uint32_t fields_len = read_u32(msg.raw.data() + 12, msg.endianness);
    size_t pos = 16;
    size_t end = 16 + size_t(fields_len);
    if (end > msg.raw.size()) return nullptr;

    std::vector<uint8_t> fields;
    fields.reserve(fields_len + new_val.size() + 16);
    bool replaced = false;

    while (pos < end) {
        pos = align_up(pos, 8);
        if (pos >= end) break;
        size_t fstart = pos;
        uint8_t code = msg.raw[pos++];
        if (pos >= end) break;
        uint8_t sig_len = msg.raw[pos++];
        if (pos + sig_len >= end) break;
        std::string fsig(reinterpret_cast<const char*>(msg.raw.data() + pos), sig_len);
        pos += sig_len + 1;
        if (fsig == "s" || fsig == "o") {
            pos = align_up(pos, 4);
            if (pos + 4 > end) break;
            uint32_t slen = read_u32(msg.raw.data() + pos, msg.endianness);
            pos += 4 + slen + 1;
        } else if (fsig == "u") {
            pos = align_up(pos, 4);
            pos += 4;
        } else if (fsig == "g") {
            if (pos >= end) break;
            uint8_t glen = msg.raw[pos++];
            pos += size_t(glen) + 1;
        } else {
            return nullptr;
        }
        if (pos > end) return nullptr;

        while ((16 + fields.size()) % 8 != 0) fields.push_back(0);
        if (code == target_code && fsig == "s") {
            fields.push_back(target_code);
            fields.push_back(1);
            fields.push_back('s');
            fields.push_back(0);
            while ((16 + fields.size()) % 4 != 0) fields.push_back(0);
            uint8_t lenbuf[4];
            write_u32(lenbuf, static_cast<uint32_t>(new_val.size()), msg.endianness);
            fields.insert(fields.end(), lenbuf, lenbuf + 4);
            fields.insert(fields.end(), new_val.begin(), new_val.end());
            fields.push_back(0);
            replaced = true;
        } else {
            fields.insert(fields.end(), msg.raw.begin() + fstart, msg.raw.begin() + pos);
        }
    }
    if (!replaced) return nullptr;

    size_t padded_hdr = align_up(16 + fields.size(), 8);
    size_t body_len = msg.raw.size() - msg.header_length;
    std::vector<uint8_t> raw(padded_hdr + body_len, 0);
    std::memcpy(raw.data(), msg.raw.data(), 12);
    write_u32(raw.data() + 12, static_cast<uint32_t>(fields.size()), msg.endianness);
    std::memcpy(raw.data() + 16, fields.data(), fields.size());
    if (body_len > 0) {
        std::memcpy(raw.data() + padded_hdr, msg.raw.data() + msg.header_length, body_len);
    }
    auto out = parse_header(std::move(raw));
    if (!out) return nullptr;
    if (!msg.fds.empty()) {
        out->fds = dup_fds(msg.fds);
        if (out->fds.empty()) return nullptr;
    }
    return out;
}

std::unique_ptr<Message> rewrite_single_string_body(const Message& msg, const std::string& new_str) {
    if (msg.signature != "s" || msg.header_length > msg.raw.size()) return nullptr;
    size_t body_len = 4 + new_str.size() + 1;
    std::vector<uint8_t> raw(msg.header_length + body_len, 0);
    std::memcpy(raw.data(), msg.raw.data(), msg.header_length);
    write_u32(raw.data() + 4, static_cast<uint32_t>(body_len), msg.endianness);
    write_u32(raw.data() + msg.header_length, static_cast<uint32_t>(new_str.size()), msg.endianness);
    std::memcpy(raw.data() + msg.header_length + 4, new_str.data(), new_str.size());
    auto out = parse_header(std::move(raw));
    if (!out) return nullptr;
    if (!msg.fds.empty()) {
        out->fds = dup_fds(msg.fds);
        if (out->fds.empty()) return nullptr;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Router & Per-Client Session (matches lxg container/dbus/router.go)
// ---------------------------------------------------------------------------

struct Config {
    std::string listen_socket;
    std::string container_socket;
    std::string host_socket;
    RoutingRules rules;
    bool verbose = false;
};

class ClientSession {
public:
    ClientSession(const Config& cfg, std::atomic<uint32_t>& serial_counter, int client_fd)
        : cfg_(cfg), serial_counter_(serial_counter), client_fd_(client_fd) {}

    ~ClientSession() {
        shutdown_all();
        if (client_fd_ >= 0) close(client_fd_);
        if (container_fd_ >= 0) close(container_fd_);
        if (host_fd_ >= 0) close(host_fd_);
    }

    void run() {
        if (!authenticate_client(client_fd_)) return;

        container_fd_ = dial_unix(cfg_.container_socket);
        if (container_fd_ < 0 || !authenticate_upstream(container_fd_)) {
            if (cfg_.verbose) {
                std::cerr << "dbus-router: container upstream failed (" << cfg_.container_socket << ")\n";
            }
            return;
        }

        host_fd_ = dial_unix(cfg_.host_socket);
        if (host_fd_ >= 0 && !authenticate_upstream(host_fd_)) {
            if (cfg_.verbose) {
                std::cerr << "dbus-router: host upstream auth failed (" << cfg_.host_socket << ")\n";
            }
            close(host_fd_);
            host_fd_ = -1;
        }

        std::thread container_thread([this]() {
            MessageReader reader(container_fd_);
            while (auto msg = reader.read_message()) {
                if (!handle_upstream(Target::Container, std::move(msg))) break;
            }
            shutdown_all();
        });

        std::thread host_thread;
        if (host_fd_ >= 0) {
            host_thread = std::thread([this]() {
                MessageReader reader(host_fd_);
                while (auto msg = reader.read_message()) {
                    if (!handle_upstream(Target::Host, std::move(msg))) break;
                }
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    host_hello_done_ = true;
                }
                cv_.notify_all();
                shutdown_all();
            });
        } else {
            std::lock_guard<std::mutex> lk(mu_);
            host_hello_done_ = true;
        }

        {
            MessageReader client_reader(client_fd_);
            while (auto msg = client_reader.read_message()) {
                if (!dispatch_client_message(*msg)) break;
            }
            shutdown_all();
        }

        if (container_thread.joinable()) container_thread.join();
        if (host_thread.joinable()) host_thread.join();
    }

private:
    struct HostPending {
        HostPendingKind kind;
        std::string     member;
        std::string     arg;
    };

    struct MergeState {
        std::unique_ptr<Message> host_msg;
        std::unique_ptr<Message> cont_msg;
    };

    void shutdown_all() {
        if (!closed_.exchange(true)) {
            if (client_fd_ >= 0)    shutdown(client_fd_, SHUT_RDWR);
            if (container_fd_ >= 0) shutdown(container_fd_, SHUT_RDWR);
            if (host_fd_ >= 0)      shutdown(host_fd_, SHUT_RDWR);
        }
        cv_.notify_all();
    }

    std::unique_ptr<Message> translate_for_host(const Message& msg) {
        std::string ctok, htok;
        {
            std::lock_guard<std::mutex> lk(mu_);
            ctok = container_portal_token_;
            htok = host_portal_token_;
        }
        return rewrite_message_portal_paths(msg, ctok, htok);
    }

    std::unique_ptr<Message> translate_for_client(const Message& msg) {
        std::string ctok, htok;
        {
            std::lock_guard<std::mutex> lk(mu_);
            ctok = container_portal_token_;
            htok = host_portal_token_;
        }
        return rewrite_message_portal_paths(msg, htok, ctok);
    }

    bool send_to_client(const Message& msg) {
        std::lock_guard<std::mutex> lk(client_write_mu_);
        return write_message(client_fd_, msg);
    }

    void note_host_pending(uint32_t serial, HostPendingKind kind, const std::string& member,
                           const std::string& arg = {}) {
        std::lock_guard<std::mutex> lk(mu_);
        host_pending_[serial] = HostPending{kind, member, arg};
    }

    void erase_host_pending(uint32_t serial) {
        std::lock_guard<std::mutex> lk(mu_);
        host_pending_.erase(serial);
    }

    void remember_host_unique(const std::string& name) {
        if (name.empty() || name[0] != ':') return;
        std::lock_guard<std::mutex> lk(mu_);
        host_unique_names_.insert(name);
    }

    Target route_destination(const std::string& dest) {
        if (dest.empty()) return Target::Container;
        if (cfg_.rules.route_destination(dest) == Target::Host) return Target::Host;
        if (cfg_.rules.route_ownership(dest) == Target::Host) return Target::Host;
        std::lock_guard<std::mutex> lk(mu_);
        if (host_unique_names_.count(dest) > 0) return Target::Host;
        return Target::Container;
    }

    bool write_host_copy(const Message& msg) {
        Message copy;
        copy.raw = msg.raw;
        copy.fds = dup_fds(msg.fds);
        if (!msg.fds.empty() && copy.fds.empty()) return false;
        return write_message(host_fd_, copy);
    }

    bool send_to_host(const Message& msg, HostPendingKind kind, const std::string& arg = {}) {
        if (msg.type == kTypeMethodCall) {
            note_host_pending(msg.serial, kind, msg.member, arg);
        }
        bool ok = write_message(host_fd_, msg);
        if (!ok && msg.type == kTypeMethodCall) {
            erase_host_pending(msg.serial);
        }
        return ok;
    }

    bool is_container_portal_call(const Message& msg, bool& dest_is_host_owner) {
        dest_is_host_owner = false;
        if (msg.destination != "org.freedesktop.portal.Desktop") {
            std::lock_guard<std::mutex> lk(mu_);
            if (host_portal_owner_.empty() || msg.destination != host_portal_owner_) {
                return false;
            }
            dest_is_host_owner = true;
        }
        if (msg.interface == "org.freedesktop.portal.FileChooser") return true;
        if (msg.interface == "org.freedesktop.DBus.Properties" &&
            extract_first_string_arg(msg) == "org.freedesktop.portal.FileChooser") {
            return true;
        }
        if (msg.interface == "org.freedesktop.portal.Request") {
            std::lock_guard<std::mutex> lk(mu_);
            return container_portal_requests_.count(msg.path) > 0;
        }
        return false;
    }

    bool dispatch_client_message(const Message& msg) {
        if (msg.type == kTypeSignal) {
            return dispatch_signal(msg);
        }

        if (msg.destination == "org.freedesktop.DBus") {
            return handle_dbus_management(msg);
        }

        bool dest_is_host_owner = false;
        if (is_container_portal_call(msg, dest_is_host_owner)) {
            if (msg.type == kTypeMethodCall) {
                std::lock_guard<std::mutex> lk(mu_);
                container_portal_pending_.insert(msg.serial);
            }
            if (dest_is_host_owner) {
                auto rewritten = rewrite_header_string_field(msg, kHeaderDestination, "org.freedesktop.portal.Desktop");
                if (rewritten) return write_message(container_fd_, *rewritten);
            }
            return write_message(container_fd_, msg);
        }

        if (route_destination(msg.destination) == Target::Host) {
            if (host_fd_ >= 0) {
                auto translated = translate_for_host(msg);
                return send_to_host(translated ? *translated : msg, HostPendingKind::Forward);
            }
            auto err_msg = new_error_message(
                msg,
                "org.freedesktop.DBus.Error.ServiceUnknown",
                "The name " + msg.destination + " is a host service but host proxy is unavailable",
                serial_counter_.fetch_add(1) + 1);
            return err_msg ? send_to_client(*err_msg) : true;
        }

        return write_message(container_fd_, msg);
    }

    bool dispatch_signal(const Message& msg) {
        if (!msg.destination.empty()) {
            if (msg.destination == "org.freedesktop.DBus") {
                return write_message(container_fd_, msg);
            }
            if (route_destination(msg.destination) == Target::Host && host_fd_ >= 0) {
                return send_to_host(msg, HostPendingKind::Forward);
            }
            return write_message(container_fd_, msg);
        }

        // Broadcast: deliver on container bus, and mirror to host bus so
        // host-owned names (e.g. MPRIS) emit signals to host listeners.
        if (host_fd_ >= 0 && msg.interface != "org.freedesktop.DBus") {
            (void)write_host_copy(msg);
        }
        return write_message(container_fd_, msg);
    }

    bool handle_dbus_management(const Message& msg) {
        const std::string& m = msg.member;

        if (m == "Hello") {
            {
                std::lock_guard<std::mutex> lk(mu_);
                container_hello_serial_ = msg.serial;
            }
            if (host_fd_ >= 0) {
                note_host_pending(msg.serial, HostPendingKind::Swallow, m);
                if (!write_host_copy(msg)) erase_host_pending(msg.serial);
            }
            return write_message(container_fd_, msg);
        }

        if (m == "AddMatch" || m == "RemoveMatch") {
            std::string rule = extract_first_string_arg(msg);
            if (cfg_.rules.match_signal_rule_host(rule) && host_fd_ >= 0) {
                note_host_pending(msg.serial, HostPendingKind::Swallow, m);
                auto translated = translate_for_host(msg);
                if (!write_host_copy(translated ? *translated : msg)) erase_host_pending(msg.serial);
            }
            // If a client matches org.freedesktop.portal.Request using the host portal's
            // cached unique name (sender=':1.x'), rewrite sender to the well-known name
            // for the container bus so container FileChooser Request::Response signals match.
            std::string hpo;
            {
                std::lock_guard<std::mutex> lk(mu_);
                hpo = host_portal_owner_;
            }
            if (!hpo.empty() &&
                (rule.find("org.freedesktop.portal.Request") != std::string::npos ||
                 rule.find("/org/freedesktop/portal/desktop/request/") != std::string::npos)) {
                std::string needle = "sender='" + hpo + "'";
                size_t p = rule.find(needle);
                if (p != std::string::npos) {
                    std::string crule = rule;
                    crule.replace(p, needle.size(), "sender='org.freedesktop.portal.Desktop'");
                    auto rewritten = rewrite_single_string_body(msg, crule);
                    if (rewritten) return write_message(container_fd_, *rewritten);
                }
            }
            return write_message(container_fd_, msg);
        }

        if (m == "RequestName" || m == "ReleaseName") {
            std::string name = extract_first_string_arg(msg);
            if (cfg_.rules.route_ownership(name) == Target::Host && host_fd_ >= 0) {
                return send_to_host(msg, HostPendingKind::Forward);
            }
            return write_message(container_fd_, msg);
        }

        if (m == "GetNameOwner" || m == "NameHasOwner" || m == "StartServiceByName" ||
            m == "GetConnectionUnixProcessID" || m == "GetConnectionUnixUser" ||
            m == "GetConnectionCredentials" || m == "GetAdtAuditSessionData" ||
            m == "GetConnectionSELinuxSecurityContext") {
            std::string name = extract_first_string_arg(msg);
            if (route_destination(name) == Target::Host && host_fd_ >= 0) {
                return send_to_host(msg, HostPendingKind::Forward, name);
            }
            return write_message(container_fd_, msg);
        }

        if (m == "ListNames" || m == "ListActivatableNames") {
            if (host_fd_ >= 0) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    merges_[msg.serial] = std::make_unique<MergeState>();
                }
                if (!write_host_copy(msg)) {
                    std::lock_guard<std::mutex> lk(mu_);
                    merges_.erase(msg.serial);
                }
            }
            return write_message(container_fd_, msg);
        }

        return write_message(container_fd_, msg);
    }

    bool handle_upstream(Target from, std::unique_ptr<Message> msg) {
        if (msg->type == kTypeMethodReturn || msg->type == kTypeError) {
            if (take_merge(from, msg)) return true;

            if (from == Target::Container) {
                bool was_portal_reply = false;
                std::string hpo;
                if (msg->type == kTypeMethodReturn || msg->type == kTypeError) {
                    std::unique_lock<std::mutex> lk(mu_);
                    if (container_portal_pending_.erase(msg->reply_serial) > 0) {
                        was_portal_reply = true;
                        hpo = host_portal_owner_;
                        if (msg->type == kTypeMethodReturn) {
                            std::string req_path = extract_first_string_arg(*msg);
                            if (!req_path.empty() && req_path[0] == '/') {
                                container_portal_requests_.insert(std::move(req_path));
                            }
                        }
                    }
                    if (msg->type == kTypeMethodReturn &&
                        container_hello_serial_ != 0 && msg->reply_serial == container_hello_serial_) {
                        container_hello_serial_ = 0;
                        container_portal_token_ = unique_name_to_portal_token(extract_first_string_arg(*msg));
                        // Ensure host Hello has finished before client sees its unique name
                        // and sends portal AddMatch rules.
                        cv_.wait_for(lk, std::chrono::seconds(2), [this]() {
                            return host_hello_done_ || closed_.load();
                        });
                    }
                }
                if (was_portal_reply && !hpo.empty()) {
                    auto rewritten = rewrite_header_string_field(*msg, kHeaderSender, hpo);
                    if (rewritten) return send_to_client(*rewritten);
                }
                return send_to_client(*msg);
            }

            // Host replies: only deliver those we tracked.
            HostPending pending{};
            bool found = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                auto it = host_pending_.find(msg->reply_serial);
                if (it != host_pending_.end()) {
                    pending = std::move(it->second);
                    host_pending_.erase(it);
                    found = true;
                }
            }
            if (!found) return true;

            if (pending.kind == HostPendingKind::Swallow) {
                if (pending.member == "Hello") {
                    if (msg->type == kTypeMethodReturn) {
                        std::string uname = extract_first_string_arg(*msg);
                        remember_host_unique(uname);
                        std::lock_guard<std::mutex> lk(mu_);
                        host_portal_token_ = unique_name_to_portal_token(uname);
                        host_hello_done_ = true;
                    } else {
                        std::lock_guard<std::mutex> lk(mu_);
                        host_hello_done_ = true;
                    }
                    cv_.notify_all();
                }
                return true;
            }

            if (pending.member == "GetNameOwner" && msg->type == kTypeMethodReturn) {
                std::string owner = extract_first_string_arg(*msg);
                remember_host_unique(owner);
                if (pending.arg == "org.freedesktop.portal.Desktop" && !owner.empty() && owner[0] == ':') {
                    std::lock_guard<std::mutex> lk(mu_);
                    host_portal_owner_ = owner;
                }
            }
            auto translated = translate_for_client(*msg);
            return send_to_client(translated ? *translated : *msg);
        }

        if (from == Target::Host) {
            if (msg->type == kTypeMethodCall) {
                // Allow host services (e.g. MPRIS controllers) to invoke methods on
                // host-owned names held by this container client, and remember the
                // caller's unique name so replies route back to the host bus.
                remember_host_unique(msg->sender);
                return send_to_client(*msg);
            }
            if (!should_forward_host_signal(*msg)) return true;
            auto translated = translate_for_client(*msg);
            return send_to_client(translated ? *translated : *msg);
        }

        // Container signals: spoof sender of container FileChooser Request::Response
        // to match host org.freedesktop.portal.Desktop owner so clients (e.g. Chromium/Electron
        // dbus::ObjectProxy) don't drop the Response signal due to sender mismatch.
        if (msg->type == kTypeSignal && msg->interface == "org.freedesktop.portal.Request") {
            std::string hpo;
            bool is_tracked = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                hpo = host_portal_owner_;
                if (container_portal_requests_.count(msg->path) > 0) {
                    is_tracked = true;
                    if (msg->member == "Response") container_portal_requests_.erase(msg->path);
                } else if (msg->path.rfind("/org/freedesktop/portal/desktop/request/", 0) == 0) {
                    is_tracked = true;
                }
            }
            if (is_tracked && !hpo.empty()) {
                auto rewritten = rewrite_header_string_field(*msg, kHeaderSender, hpo);
                if (rewritten) return send_to_client(*rewritten);
            }
        }

        return send_to_client(*msg);
    }

    bool take_merge(Target from, std::unique_ptr<Message>& msg) {
        std::unique_ptr<MergeState> completed;
        {
            std::lock_guard<std::mutex> lk(mu_);
            auto it = merges_.find(msg->reply_serial);
            if (it == merges_.end()) return false;

            if (from == Target::Host) it->second->host_msg = std::move(msg);
            else                      it->second->cont_msg = std::move(msg);

            if (it->second->host_msg && it->second->cont_msg) {
                completed = std::move(it->second);
                merges_.erase(it);
            }
        }
        if (completed) {
            auto merged = merge_name_list_replies(*completed->cont_msg, *completed->host_msg);
            if (merged) (void)send_to_client(*merged);
        }
        return true;
    }

    bool should_forward_host_signal(const Message& msg) {
        if (msg.type != kTypeSignal) return false;

        if (msg.sender == "org.freedesktop.DBus" || msg.interface == "org.freedesktop.DBus") {
            if (msg.member != "NameOwnerChanged" &&
                msg.member != "NameAcquired" &&
                msg.member != "NameLost") {
                return false;
            }
            std::string name = extract_first_string_arg(msg);
            if (cfg_.rules.route_destination(name) != Target::Host &&
                cfg_.rules.route_ownership(name) != Target::Host) {
                return false;
            }
            if (msg.member == "NameOwnerChanged") {
                auto strs = extract_body_strings(msg);
                if (strs.size() >= 3) {
                    remember_host_unique(strs[2]);
                    if (strs[0] == "org.freedesktop.portal.Desktop" && !strs[2].empty() && strs[2][0] == ':') {
                        std::lock_guard<std::mutex> lk(mu_);
                        host_portal_owner_ = strs[2];
                    }
                }
            }
            return true;
        }
        return true;
    }

    const Config&          cfg_;
    std::atomic<uint32_t>& serial_counter_;
    int                    client_fd_    = -1;
    int                    container_fd_ = -1;
    int                    host_fd_      = -1;

    std::mutex client_write_mu_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::atomic<bool> closed_{false};

    uint32_t    container_hello_serial_ = 0;
    bool        host_hello_done_        = false;
    std::string container_portal_token_;
    std::string host_portal_token_;
    std::string host_portal_owner_;

    std::unordered_map<uint32_t, HostPending>                 host_pending_;
    std::unordered_map<uint32_t, std::unique_ptr<MergeState>> merges_;
    std::unordered_set<std::string>                           host_unique_names_;
    std::unordered_set<uint32_t>                              container_portal_pending_;
    std::unordered_set<std::string>                           container_portal_requests_;
};

// ---------------------------------------------------------------------------
// CLI & Main Loop
// ---------------------------------------------------------------------------

void print_usage(const char* argv0) {
    std::cerr
        << "Usage: " << argv0 << " [options]\n"
        << "Options:\n"
        << "  --listen <path>     Router Unix socket (default: /run/user/<UID>/deskbox-router)\n"
        << "  --container <path>  Container session bus (default: /run/user/<UID>/bus)\n"
        << "  --host <path>       Host xdg-dbus-proxy socket (default: /run/host/run/user/<UID>/deskbox-bus)\n"
        << "  --talk <pattern>    Add extra host talk rule (supports .* suffix; repeatable)\n"
        << "  --own <pattern>     Add extra host own rule (supports .* suffix; repeatable)\n"
        << "  --verbose           Log upstream connection errors to stderr\n"
        << "  --help              Show this help\n";
}

} // namespace

int main(int argc, char* argv[]) {
    std::string uid = std::to_string(geteuid());

    Config cfg;
    cfg.listen_socket    = "/run/user/" + uid + "/deskbox-router";
    cfg.container_socket = "/run/user/" + uid + "/bus";
    cfg.host_socket      = "/run/host/run/user/" + uid + "/deskbox-bus";

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next_val = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--listen")         cfg.listen_socket    = next_val("--listen");
        else if (arg == "--container") cfg.container_socket = next_val("--container");
        else if (arg == "--host")      cfg.host_socket      = next_val("--host");
        else if (arg == "--talk")      cfg.rules.host_talk.push_back(next_val("--talk"));
        else if (arg == "--own")       cfg.rules.host_own.push_back(next_val("--own"));
        else if (arg == "--verbose")   cfg.verbose = true;
        else if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else {
            std::cerr << "Unknown option: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    if (cfg.listen_socket.size() >= sizeof(sockaddr_un::sun_path)) {
        std::cerr << "Listen socket path too long: " << cfg.listen_socket << "\n";
        return 1;
    }

    std::signal(SIGPIPE, SIG_IGN);
    if (pipe2(g_sig_pipe, O_CLOEXEC | O_NONBLOCK) < 0) {
        std::perror("pipe2");
        return 1;
    }
    std::signal(SIGINT, handle_signal);
    std::signal(SIGTERM, handle_signal);

    unlink(cfg.listen_socket.c_str());

    int listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        std::perror("socket");
        return 1;
    }

    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, cfg.listen_socket.c_str(), cfg.listen_socket.size() + 1);

    if (bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        std::perror("bind");
        close(listen_fd);
        return 1;
    }

    if (chmod(cfg.listen_socket.c_str(), 0600) < 0) {
        std::perror("chmod");
        close(listen_fd);
        unlink(cfg.listen_socket.c_str());
        return 1;
    }

    if (listen(listen_fd, 64) < 0) {
        std::perror("listen");
        close(listen_fd);
        unlink(cfg.listen_socket.c_str());
        return 1;
    }

    std::cout << "dbus-router listening on " << cfg.listen_socket
              << " (container=" << cfg.container_socket
              << ", host=" << cfg.host_socket << ")" << std::endl;

    std::atomic<uint32_t> serial_counter{1};
    pollfd pfds[2]{};
    pfds[0].fd     = listen_fd;
    pfds[0].events = POLLIN;
    pfds[1].fd     = g_sig_pipe[0];
    pfds[1].events = POLLIN;

    while (true) {
        int rc = poll(pfds, 2, -1);
        if (rc < 0) {
            if (errno == EINTR) continue;
            std::perror("poll");
            break;
        }
        if (pfds[1].revents & POLLIN) {
            break; // SIGINT or SIGTERM received
        }
        if (pfds[0].revents & POLLIN) {
            int client_fd = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
            if (client_fd < 0) {
                if (errno == EINTR || errno == EAGAIN) continue;
                std::perror("accept4");
                continue;
            }
            std::thread([&cfg, &serial_counter, client_fd]() {
                ClientSession session(cfg, serial_counter, client_fd);
                session.run();
            }).detach();
        }
    }

    close(listen_fd);
    unlink(cfg.listen_socket.c_str());
    close(g_sig_pipe[0]);
    close(g_sig_pipe[1]);
    return 0;
}