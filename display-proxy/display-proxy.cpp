// deskbox-display-proxy: Zero-dependency C++17 Wayland & X11 title-tagging proxy.
//
// Sits between container GUI clients and the host Wayland/X11 sockets, appending
// a configurable suffix (e.g. " [dev]") to window titles while passing all other
// messages and SCM_RIGHTS file descriptors (dmabuf/memfd/DRI3) through untouched.
//
// Strictly fail-open: any unexpected framing or parse error switches that client
// connection to raw byte + FD passthrough without dropping the window.
//
// Build:
//   g++ -std=c++17 -O2 -Wall -Wextra -pthread display-proxy.cpp -o deskbox-display-proxy

#include <arpa/inet.h>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <deque>
#include <errno.h>
#include <fcntl.h>
#include <fstream>
#include <iostream>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <vector>

namespace {

volatile std::sig_atomic_t g_stop = 0;
int g_listen_fd = -1;

void on_signal(int) {
    g_stop = 1;
    if (g_listen_fd >= 0) {
        shutdown(g_listen_fd, SHUT_RDWR);
    }
}

constexpr size_t MAX_FDS_PER_MSG = 64;
constexpr size_t MAX_BUF_BYTES   = 16 * 1024 * 1024; // 16 MiB safety cap

inline size_t pad4(size_t n) { return (n + 3u) & ~size_t(3u); }

bool ends_with(const std::string& s, const std::string& suffix) {
    return !suffix.empty() && s.size() >= suffix.size() &&
           s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string read_hostname() {
    std::ifstream f("/etc/hostname");
    std::string h;
    if (std::getline(f, h)) {
        while (!h.empty() && (h.back() == '\r' || h.back() == '\n' || h.back() == ' '))
            h.pop_back();
    }
    if (h.empty()) {
        char buf[256] = {};
        if (gethostname(buf, sizeof(buf) - 1) == 0) h = buf;
    }
    return h.empty() ? "deskbox" : h;
}

void close_fds(std::deque<int>& fds) {
    while (!fds.empty()) {
        close(fds.front());
        fds.pop_front();
    }
}

// Receive bytes + any SCM_RIGHTS FDs (non-blocking / poll-driven)
// Returns >0 bytes read, 0 on EOF, -1 on error (EAGAIN/EINTR handled by caller via errno).
ssize_t recv_chunk(int fd, std::vector<uint8_t>& buf, std::deque<int>& fds) {
    uint8_t tmp[65536];
    alignas(struct cmsghdr) uint8_t cbuf[CMSG_SPACE(sizeof(int) * MAX_FDS_PER_MSG)];

    struct iovec iov{};
    iov.iov_base = tmp;
    iov.iov_len  = sizeof(tmp);

    struct msghdr msg{};
    msg.msg_iov        = &iov;
    msg.msg_iovlen     = 1;
    msg.msg_control    = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t n;
    do {
        n = recvmsg(fd, &msg, MSG_CMSG_CLOEXEC);
    } while (n < 0 && errno == EINTR);

    if (n <= 0) return n;

    buf.insert(buf.end(), tmp, tmp + n);

    for (struct cmsghdr* c = CMSG_FIRSTHDR(&msg); c != nullptr; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
            size_t count = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            const int* r_fds = reinterpret_cast<const int*>(CMSG_DATA(c));
            for (size_t i = 0; i < count; ++i) {
                fds.push_back(r_fds[i]);
            }
        }
    }
    return n;
}

// Send all bytes in [data, data + len) along with any queued SCM_RIGHTS FDs.
// Closes sent FDs in the proxy once handed to the kernel.
bool send_all(int fd, const uint8_t* data, size_t len, std::deque<int>& fds) {
    size_t off = 0;
    while (off < len) {
        size_t fd_batch = std::min(fds.size(), MAX_FDS_PER_MSG);
        // If we have more FDs than fit in one batch, leave at least 1 byte for subsequent batches
        size_t chunk = len - off;
        if (fds.size() > fd_batch && chunk > 1) {
            size_t batches_left = (fds.size() - 1) / MAX_FDS_PER_MSG;
            if (chunk > batches_left) chunk -= batches_left;
            else chunk = 1;
        }

        struct iovec iov{};
        iov.iov_base = const_cast<uint8_t*>(data + off);
        iov.iov_len  = chunk;

        alignas(struct cmsghdr) uint8_t cbuf[CMSG_SPACE(sizeof(int) * MAX_FDS_PER_MSG)];
        struct msghdr msg{};
        msg.msg_iov    = &iov;
        msg.msg_iovlen = 1;

        if (fd_batch > 0) {
            msg.msg_control    = cbuf;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * fd_batch);
            std::memset(cbuf, 0, msg.msg_controllen);
            struct cmsghdr* c = CMSG_FIRSTHDR(&msg);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type  = SCM_RIGHTS;
            c->cmsg_len   = CMSG_LEN(sizeof(int) * fd_batch);
            int* dst = reinterpret_cast<int*>(CMSG_DATA(c));
            for (size_t i = 0; i < fd_batch; ++i) dst[i] = fds[i];
        }

        ssize_t n;
        do {
            n = sendmsg(fd, &msg, MSG_NOSIGNAL);
        } while (n < 0 && errno == EINTR);

        if (n <= 0) {
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                struct pollfd pfd{fd, POLLOUT, 0};
                if (poll(&pfd, 1, 5000) <= 0) return false;
                continue;
            }
            return false;
        }

        for (size_t i = 0; i < fd_batch; ++i) {
            close(fds.front());
            fds.pop_front();
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

int connect_unix(const std::string& path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    return fd;
}

int listen_unix(const std::string& path, bool unlink_first, mode_t mode) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    if (path.size() >= sizeof(addr.sun_path)) {
        close(fd);
        errno = ENAMETOOLONG;
        return -1;
    }
    if (unlink_first) unlink(path.c_str());
    std::strncpy(addr.sun_path, path.c_str(), sizeof(addr.sun_path) - 1);
    if (bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        int saved = errno;
        close(fd);
        errno = saved;
        return -1;
    }
    chmod(path.c_str(), mode);
    if (listen(fd, 64) < 0) {
        int saved = errno;
        close(fd);
        unlink(path.c_str());
        errno = saved;
        return -1;
    }
    return fd;
}

// ============================================================================
// Wayland wire protocol title rewriter (xdg_toplevel.set_title)
// ============================================================================
class WaylandFilter {
public:
    explicit WaylandFilter(std::string suffix) : suffix_(std::move(suffix)) {}

    bool passthrough = false;

    bool process_c2s(std::vector<uint8_t>& buf, std::deque<int>& fds, int dst_fd) {
        if (passthrough) return flush_raw(buf, fds, dst_fd);

        size_t off = 0;
        while (off + 8 <= buf.size()) {
            uint32_t obj_id = rd_u32(buf.data() + off);
            uint32_t sz_op  = rd_u32(buf.data() + off + 4);
            uint32_t msize  = sz_op >> 16;
            uint32_t opcode = sz_op & 0xFFFFu;

            if (msize < 8 || (msize & 3u) != 0) {
                passthrough = true;
                return flush_from(buf, off, fds, dst_fd);
            }
            if (off + msize > buf.size()) break; // wait for complete message

            const uint8_t* payload = buf.data() + off + 8;
            size_t plen = msize - 8;

            bool rewritten = false;
            std::vector<uint8_t> out_msg;

            if (obj_id == 1 && opcode == 1 && plen >= 4) {
                // wl_display.get_registry(new_id)
                registries_.insert(rd_u32(payload));
            } else if (registries_.count(obj_id) && opcode == 0 && plen >= 12) {
                // wl_registry.bind(uint name, string interface, uint version, new_id id)
                std::string iface;
                size_t next_off = 0;
                if (parse_wl_string(payload, plen, 4, iface, next_off) && next_off + 8 <= plen) {
                    if (iface == "xdg_wm_base") {
                        xdg_wm_bases_.insert(rd_u32(payload + next_off + 4));
                    }
                }
            } else if (xdg_wm_bases_.count(obj_id)) {
                if (opcode == 0) {
                    xdg_wm_bases_.erase(obj_id);
                } else if (opcode == 2 && plen >= 4) {
                    // xdg_wm_base.get_xdg_surface(new_id id, object surface)
                    xdg_surfaces_.insert(rd_u32(payload));
                }
            } else if (xdg_surfaces_.count(obj_id)) {
                if (opcode == 0) {
                    xdg_surfaces_.erase(obj_id);
                } else if (opcode == 1 && plen >= 4) {
                    // xdg_surface.get_toplevel(new_id id)
                    xdg_toplevels_.insert(rd_u32(payload));
                }
            } else if (xdg_toplevels_.count(obj_id)) {
                if (opcode == 0) {
                    xdg_toplevels_.erase(obj_id);
                } else if (opcode == 2) {
                    // xdg_toplevel.set_title(string title)
                    std::string title;
                    size_t next_off = 0;
                    if (parse_wl_string(payload, plen, 0, title, next_off) &&
                        !title.empty() && !ends_with(title, suffix_)) {
                        std::string new_title = title + suffix_;
                        size_t slen = new_title.size() + 1;
                        size_t spadded = pad4(slen);
                        size_t new_size = 8 + 4 + spadded;
                        if (new_size <= 65535) {
                            out_msg.assign(new_size, 0);
                            wr_u32(out_msg.data(), obj_id);
                            wr_u32(out_msg.data() + 4, (static_cast<uint32_t>(new_size) << 16) | 2u);
                            wr_u32(out_msg.data() + 8, static_cast<uint32_t>(slen));
                            std::memcpy(out_msg.data() + 12, new_title.data(), new_title.size());
                            rewritten = true;
                        }
                    }
                }
            }

            if (rewritten) {
                if (!send_all(dst_fd, out_msg.data(), out_msg.size(), fds)) return false;
            } else {
                if (!send_all(dst_fd, buf.data() + off, msize, fds)) return false;
            }
            off += msize;
        }

        if (off > 0) buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(off));
        if (buf.size() > MAX_BUF_BYTES) {
            passthrough = true;
            return flush_raw(buf, fds, dst_fd);
        }
        return true;
    }

    bool process_s2c(std::vector<uint8_t>& buf, std::deque<int>& fds, int dst_fd) {
        if (passthrough) return flush_raw(buf, fds, dst_fd);

        size_t off = 0;
        while (off + 8 <= buf.size()) {
            uint32_t obj_id = rd_u32(buf.data() + off);
            uint32_t sz_op  = rd_u32(buf.data() + off + 4);
            uint32_t msize  = sz_op >> 16;
            uint32_t opcode = sz_op & 0xFFFFu;

            if (msize < 8 || (msize & 3u) != 0) {
                passthrough = true;
                return flush_from(buf, off, fds, dst_fd);
            }
            if (off + msize > buf.size()) break;

            if (obj_id == 1 && opcode == 1 && msize >= 12) {
                // wl_display.delete_id(uint id) -> evict recycled object ID
                uint32_t dead_id = rd_u32(buf.data() + off + 8);
                registries_.erase(dead_id);
                xdg_wm_bases_.erase(dead_id);
                xdg_surfaces_.erase(dead_id);
                xdg_toplevels_.erase(dead_id);
            }

            if (!send_all(dst_fd, buf.data() + off, msize, fds)) return false;
            off += msize;
        }

        if (off > 0) buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(off));
        if (buf.size() > MAX_BUF_BYTES) {
            passthrough = true;
            return flush_raw(buf, fds, dst_fd);
        }
        return true;
    }

private:
    static uint32_t rd_u32(const uint8_t* p) {
        uint32_t v;
        std::memcpy(&v, p, 4);
        return v;
    }
    static void wr_u32(uint8_t* p, uint32_t v) {
        std::memcpy(p, &v, 4);
    }
    static bool parse_wl_string(const uint8_t* p, size_t plen, size_t off,
                                std::string& out, size_t& next_off) {
        if (off + 4 > plen) return false;
        uint32_t slen = rd_u32(p + off);
        size_t spadded = pad4(slen);
        if (off + 4 + spadded > plen) return false;
        if (slen > 0) {
            if (p[off + 4 + slen - 1] != '\0') return false;
            out.assign(reinterpret_cast<const char*>(p + off + 4), slen - 1);
        } else {
            out.clear();
        }
        next_off = off + 4 + spadded;
        return true;
    }
    static bool flush_raw(std::vector<uint8_t>& buf, std::deque<int>& fds, int dst_fd) {
        if (buf.empty()) return true;
        bool ok = send_all(dst_fd, buf.data(), buf.size(), fds);
        buf.clear();
        return ok;
    }
    static bool flush_from(std::vector<uint8_t>& buf, size_t off, std::deque<int>& fds, int dst_fd) {
        if (off >= buf.size()) {
            buf.clear();
            return true;
        }
        bool ok = send_all(dst_fd, buf.data() + off, buf.size() - off, fds);
        buf.clear();
        return ok;
    }

    std::string suffix_;
    std::unordered_set<uint32_t> registries_;
    std::unordered_set<uint32_t> xdg_wm_bases_;
    std::unordered_set<uint32_t> xdg_surfaces_;
    std::unordered_set<uint32_t> xdg_toplevels_;
};

// ============================================================================
// X11 wire protocol title rewriter (WM_NAME / _NET_WM_NAME via ChangeProperty)
// ============================================================================
class X11Filter {
public:
    explicit X11Filter(std::string suffix) : suffix_(std::move(suffix)) {}

    bool passthrough = false;

    bool process_c2s(std::vector<uint8_t>& buf, std::deque<int>& fds, int dst_fd) {
        if (passthrough) return flush_raw(buf, fds, dst_fd);

        size_t off = 0;
        if (!c2s_setup_done_) {
            if (buf.size() < 12) return true;
            if (buf[0] == 'l') little_endian_ = true;
            else if (buf[0] == 'B') little_endian_ = false;
            else {
                passthrough = true;
                return flush_raw(buf, fds, dst_fd);
            }
            uint16_t auth_proto_len = rd16(buf.data() + 6);
            uint16_t auth_data_len  = rd16(buf.data() + 8);
            size_t setup_len = 12 + pad4(auth_proto_len) + pad4(auth_data_len);
            if (buf.size() < setup_len) return true;
            if (!send_all(dst_fd, buf.data(), setup_len, fds)) return false;
            off = setup_len;
            c2s_setup_done_ = true;
        }

        while (off + 4 <= buf.size()) {
            const uint8_t* req = buf.data() + off;
            uint8_t opcode = req[0];
            uint16_t len4  = rd16(req + 2);
            size_t req_len = 0;
            bool is_big = false;

            if (len4 == 0) {
                if (off + 8 > buf.size()) break;
                uint32_t big4 = rd32(req + 4);
                if (big4 < 2 || big4 > (MAX_BUF_BYTES / 4)) {
                    passthrough = true;
                    return flush_from(buf, off, fds, dst_fd);
                }
                req_len = static_cast<size_t>(big4) * 4;
                is_big = true;
            } else {
                req_len = static_cast<size_t>(len4) * 4;
            }

            if (off + req_len > buf.size()) break;

            uint16_t seq = ++client_seq_;
            bool rewritten = false;
            std::vector<uint8_t> out_req;

            if (!is_big && opcode == 16 && req_len >= 8) {
                // InternAtom(only_if_exists, name_len, name)
                uint16_t nlen = rd16(req + 4);
                if (8u + nlen <= req_len) {
                    std::string name(reinterpret_cast<const char*>(req + 8), nlen);
                    if (name == "_NET_WM_NAME") {
                        pending_net_wm_name_seqs_.insert(seq);
                    }
                }
            } else if (!is_big && opcode == 18 && req_len >= 24) {
                // ChangeProperty(mode, window, property, type, format, data_len, data)
                uint8_t mode    = req[1];
                uint32_t prop   = rd32(req + 8);
                uint8_t format  = req[16];
                uint32_t dlen   = rd32(req + 20);
                if (mode == 0 && format == 8 && dlen > 0 && 24u + dlen <= req_len &&
                    (prop == 39u || (net_wm_name_atom_ != 0 && prop == net_wm_name_atom_))) {
                    std::string title(reinterpret_cast<const char*>(req + 24), dlen);
                    while (!title.empty() && title.back() == '\0') title.pop_back();
                    if (!title.empty() && !ends_with(title, suffix_)) {
                        std::string new_title = title + suffix_;
                        size_t new_req_len = 24 + pad4(new_title.size());
                        if (new_req_len / 4 <= 65535) {
                            out_req.assign(new_req_len, 0);
                            std::memcpy(out_req.data(), req, 24);
                            wr16(out_req.data() + 2, static_cast<uint16_t>(new_req_len / 4));
                            wr32(out_req.data() + 20, static_cast<uint32_t>(new_title.size()));
                            std::memcpy(out_req.data() + 24, new_title.data(), new_title.size());
                            rewritten = true;
                        }
                    }
                }
            }

            if (rewritten) {
                if (!send_all(dst_fd, out_req.data(), out_req.size(), fds)) return false;
            } else {
                if (!send_all(dst_fd, req, req_len, fds)) return false;
            }
            off += req_len;
        }

        if (off > 0) buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(off));
        if (buf.size() > MAX_BUF_BYTES) {
            passthrough = true;
            return flush_raw(buf, fds, dst_fd);
        }
        return true;
    }

    bool process_s2c(std::vector<uint8_t>& buf, std::deque<int>& fds, int dst_fd) {
        if (passthrough) return flush_raw(buf, fds, dst_fd);

        size_t off = 0;
        if (!s2c_setup_done_) {
            if (buf.size() < 8) return true;
            uint8_t status   = buf[0];
            uint16_t add_len = rd16(buf.data() + 6);
            size_t reply_len = 8 + static_cast<size_t>(add_len) * 4;
            if (buf.size() < reply_len) return true;
            if (!send_all(dst_fd, buf.data(), reply_len, fds)) return false;
            off = reply_len;
            s2c_setup_done_ = true;
            if (status != 1) {
                passthrough = true;
                return flush_from(buf, off, fds, dst_fd);
            }
        }

        while (off + 32 <= buf.size()) {
            const uint8_t* msg = buf.data() + off;
            uint8_t type = msg[0];
            size_t msg_len = 32;

            if (type == 1 || (type & 0x7Fu) == 35) {
                uint32_t extra = rd32(msg + 4);
                if (extra > (MAX_BUF_BYTES / 4)) {
                    passthrough = true;
                    return flush_from(buf, off, fds, dst_fd);
                }
                msg_len = 32 + static_cast<size_t>(extra) * 4;
            }

            if (off + msg_len > buf.size()) break;

            if (type == 1) {
                uint16_t seq = rd16(msg + 2);
                if (pending_net_wm_name_seqs_.erase(seq) > 0) {
                    uint32_t atom = rd32(msg + 8);
                    if (atom != 0) net_wm_name_atom_ = atom;
                }
            }

            if (!send_all(dst_fd, msg, msg_len, fds)) return false;
            off += msg_len;
        }

        if (off > 0) buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(off));
        if (buf.size() > MAX_BUF_BYTES) {
            passthrough = true;
            return flush_raw(buf, fds, dst_fd);
        }
        return true;
    }

private:
    uint16_t rd16(const uint8_t* p) const {
        if (little_endian_) return static_cast<uint16_t>(p[0] | (p[1] << 8));
        return static_cast<uint16_t>((p[0] << 8) | p[1]);
    }
    uint32_t rd32(const uint8_t* p) const {
        if (little_endian_) {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }
        return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
               (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
    }
    void wr16(uint8_t* p, uint16_t v) const {
        if (little_endian_) {
            p[0] = static_cast<uint8_t>(v & 0xFF);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        } else {
            p[0] = static_cast<uint8_t>((v >> 8) & 0xFF);
            p[1] = static_cast<uint8_t>(v & 0xFF);
        }
    }
    void wr32(uint8_t* p, uint32_t v) const {
        if (little_endian_) {
            p[0] = static_cast<uint8_t>(v & 0xFF);
            p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
            p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
            p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
        } else {
            p[0] = static_cast<uint8_t>((v >> 24) & 0xFF);
            p[1] = static_cast<uint8_t>((v >> 16) & 0xFF);
            p[2] = static_cast<uint8_t>((v >> 8) & 0xFF);
            p[3] = static_cast<uint8_t>(v & 0xFF);
        }
    }
    static bool flush_raw(std::vector<uint8_t>& buf, std::deque<int>& fds, int dst_fd) {
        if (buf.empty()) return true;
        bool ok = send_all(dst_fd, buf.data(), buf.size(), fds);
        buf.clear();
        return ok;
    }
    static bool flush_from(std::vector<uint8_t>& buf, size_t off, std::deque<int>& fds, int dst_fd) {
        if (off >= buf.size()) {
            buf.clear();
            return true;
        }
        bool ok = send_all(dst_fd, buf.data() + off, buf.size() - off, fds);
        buf.clear();
        return ok;
    }

    std::string suffix_;
    bool little_endian_  = true;
    bool c2s_setup_done_ = false;
    bool s2c_setup_done_ = false;
    uint16_t client_seq_ = 0;
    uint32_t net_wm_name_atom_ = 0;
    std::unordered_set<uint16_t> pending_net_wm_name_seqs_;
};

template <typename Filter>
void run_client_session(int client_fd, const std::string& upstream_path,
                        const std::string& suffix, bool verbose) {
    int upstream_fd = connect_unix(upstream_path);
    if (upstream_fd < 0) {
        if (verbose) {
            std::cerr << "deskbox-display-proxy: connect(" << upstream_path << ") failed: "
                      << std::strerror(errno) << "\n";
        }
        close(client_fd);
        return;
    }

    Filter filter(suffix);
    std::vector<uint8_t> c2s_buf, s2c_buf;
    std::deque<int> c2s_fds, s2c_fds;

    struct pollfd pfds[2];
    pfds[0] = {client_fd,   POLLIN, 0};
    pfds[1] = {upstream_fd, POLLIN, 0};

    while (!g_stop) {
        int rc = poll(pfds, 2, 1000);
        if (rc < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (rc == 0) continue;

        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = recv_chunk(client_fd, c2s_buf, c2s_fds);
            if (n <= 0) break;
            if (!filter.process_c2s(c2s_buf, c2s_fds, upstream_fd)) break;
        }
        if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            ssize_t n = recv_chunk(upstream_fd, s2c_buf, s2c_fds);
            if (n <= 0) break;
            if (!filter.process_s2c(s2c_buf, s2c_fds, client_fd)) break;
        }
    }

    close_fds(c2s_fds);
    close_fds(s2c_fds);
    close(upstream_fd);
    close(client_fd);
}

std::string x11_socket_from_display(const std::string& disp) {
    if (disp.empty()) return "";
    size_t colon = disp.find(':');
    if (colon == std::string::npos) return "";
    std::string num = disp.substr(colon + 1);
    size_t dot = num.find('.');
    if (dot != std::string::npos) num = num.substr(0, dot);
    if (num.empty()) return "";
    return "/tmp/.X11-unix/X" + num;
}

void print_usage(const char* argv0) {
    std::cerr
        << "Usage: " << argv0 << " --mode wayland|x11 [options]\n"
        << "Options:\n"
        << "  --mode <wayland|x11>       Protocol mode (required)\n"
        << "  --listen <path>            Unix socket path to listen on\n"
        << "  --listen-x11-dir <dir>     Pick free X<100..299> socket in dir (x11 mode)\n"
        << "  --state-file <path>        Write chosen :<N> display to file (x11 mode)\n"
        << "  --upstream <path>          Upstream host Unix socket path\n"
        << "  --upstream-display <disp>  Upstream DISPLAY (e.g. :0 -> /tmp/.X11-unix/X0)\n"
        << "  --suffix <text>            Title suffix (default: ' [<hostname>]')\n"
        << "  --verbose                  Log connection errors to stderr\n";
}

} // namespace

int main(int argc, char* argv[]) {
    std::signal(SIGPIPE, SIG_IGN);
    std::signal(SIGINT,  on_signal);
    std::signal(SIGTERM, on_signal);

    std::string mode;
    std::string listen_path;
    std::string listen_x11_dir;
    std::string state_file;
    std::string upstream_path;
    std::string upstream_display;
    std::string suffix = " [" + read_hostname() + "]";
    bool verbose = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        auto next = [&](const char* flag) -> std::string {
            if (i + 1 >= argc) {
                std::cerr << "Missing value for " << flag << "\n";
                std::exit(2);
            }
            return argv[++i];
        };
        if (arg == "--mode")                  mode = next("--mode");
        else if (arg == "--listen")           listen_path = next("--listen");
        else if (arg == "--listen-x11-dir")   listen_x11_dir = next("--listen-x11-dir");
        else if (arg == "--state-file")       state_file = next("--state-file");
        else if (arg == "--upstream")         upstream_path = next("--upstream");
        else if (arg == "--upstream-display") upstream_display = next("--upstream-display");
        else if (arg == "--suffix")           suffix = next("--suffix");
        else if (arg == "--verbose")          verbose = true;
        else if (arg == "-h" || arg == "--help") { print_usage(argv[0]); return 0; }
        else {
            std::cerr << "Unknown option: " << arg << "\n";
            print_usage(argv[0]);
            return 2;
        }
    }

    if (mode != "wayland" && mode != "x11") {
        std::cerr << "Error: --mode must be 'wayland' or 'x11'.\n";
        return 2;
    }

    if (upstream_path.empty() && !upstream_display.empty()) {
        upstream_path = x11_socket_from_display(upstream_display);
    }
    if (upstream_path.empty()) {
        std::cerr << "Error: --upstream (or --upstream-display) is required.\n";
        return 2;
    }

    int listen_fd = -1;
    std::string chosen_display;

    if (!listen_x11_dir.empty()) {
        for (int n = 100; n <= 299; ++n) {
            std::string cand = listen_x11_dir + "/X" + std::to_string(n);
            listen_fd = listen_unix(cand, false, 0600);
            if (listen_fd < 0 && errno == EADDRINUSE) {
                int probe = connect_unix(cand);
                if (probe >= 0) {
                    close(probe);
                } else if (errno == ECONNREFUSED) {
                    listen_fd = listen_unix(cand, true, 0600);
                }
            }
            if (listen_fd >= 0) {
                listen_path = cand;
                chosen_display = ":" + std::to_string(n);
                break;
            }
        }
        if (listen_fd < 0) {
            std::cerr << "Error: could not bind any free X11 socket in " << listen_x11_dir << "\n";
            return 1;
        }
        if (!state_file.empty()) {
            std::ofstream sf(state_file, std::ios::trunc);
            sf << chosen_display << "\n";
        }
    } else {
        if (listen_path.empty()) {
            std::cerr << "Error: --listen or --listen-x11-dir is required.\n";
            return 2;
        }
        listen_fd = listen_unix(listen_path, true, 0600);
        if (listen_fd < 0) {
            std::cerr << "Error: listen(" << listen_path << ") failed: "
                      << std::strerror(errno) << "\n";
            return 1;
        }
    }

    g_listen_fd = listen_fd;

    while (!g_stop) {
        int cfd = accept4(listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (g_stop) break;
            continue;
        }
        if (mode == "wayland") {
            std::thread(run_client_session<WaylandFilter>, cfd, upstream_path, suffix, verbose).detach();
        } else {
            std::thread(run_client_session<X11Filter>, cfd, upstream_path, suffix, verbose).detach();
        }
    }

    close(listen_fd);
    if (!listen_path.empty()) unlink(listen_path.c_str());
    if (!state_file.empty()) unlink(state_file.c_str());
    return 0;
}
