/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "blame_kill.h"

#include <android-base/logging.h>

#if defined(__linux__)

#include <dirent.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <cstdlib>
#include <format>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <android-base/file.h>
#include <android-base/parseint.h>
#include <android-base/strings.h>
#include <procinfo/process.h>

// Given a PID, read /proc/<pid>/cmdline and return cmdline.
static std::string get_process_cmdline(pid_t pid) {
    std::string cmdline;
    std::string path = std::format("/proc/{}/cmdline", pid);
    if (!android::base::ReadFileToString(path, &cmdline)) {
        return "Unknown";
    }

    // Replace all null bytes ('\0') in the cmdline with spaces so printf will work
    // instead of stopping at the first null byte.
    std::replace(cmdline.begin(), cmdline.end(), '\0', ' ');

    cmdline = android::base::Trim(cmdline);
    if (cmdline.empty()) {
        return "Unknown";
    }
    return cmdline;
}

struct ProcessInfo {
    pid_t pid;
    std::string cmdline;
};

// Build a process ancestry chain from the given PID up to init.
static std::vector<ProcessInfo> get_process_chain(pid_t pid) {
    std::vector<ProcessInfo> chain;
    while (pid > 1 && chain.size() < 10) {
        chain.push_back({pid, get_process_cmdline(pid)});
        android::procinfo::ProcessInfo info;
        if (!android::procinfo::GetProcessInfo(pid, &info)) {
            break;
        }
        pid = info.ppid;
    }
    return chain;
}

struct IpPort {
    std::string ip;
    std::string port;
};

static std::optional<IpPort> parse_ipv4(const sockaddr_in* sin) {
    if (!sin) {
        return {};
    }
    return IpPort{std::format("{:08X}", sin->sin_addr.s_addr),
                  std::format("{:04X}", ntohs(sin->sin_port))};
}

static std::optional<IpPort> parse_ipv6(const sockaddr_in6* sin6) {
    if (!sin6) {
        return {};
    }
    uint32_t addr_words[4];
    memcpy(addr_words, &sin6->sin6_addr, 16);
    std::string ip;
    for (uint32_t word : addr_words) {
        ip += std::format("{:08X}", word);
    }
    return IpPort{ip, std::format("{:04X}", ntohs(sin6->sin6_port))};
}

struct DirDeleter {
    void operator()(DIR* d) const {
        if (d) {
            closedir(d);
        }
    }
};

// Return true is the process <PID> has a socket inode.
// target_link is of the form socket:[<inode>].
static bool pid_has_fd(pid_t pid, const std::string& target_link) {
    std::string fd_dir_path = std::format("/proc/{}/fd", pid);
    std::unique_ptr<DIR, DirDeleter> fd_dir(opendir(fd_dir_path.c_str()));
    if (!fd_dir) {
        return false;
    }

    // Iterate through all file descriptor symlinks under /proc/<pid>/fd/
    // to check if any of them points to our target socket inode link.
    while (dirent* fd_entry = readdir(fd_dir.get())) {
        std::string fd_file = std::format("{}/{}", fd_dir_path, fd_entry->d_name);
        std::string link_target;
        if (android::base::Readlink(fd_file, &link_target)) {
            if (link_target == target_link) {
                return true;
            }
        }
    }
    return false;
}

// There is no direct reverse-lookup where an inode can be matched with a pid.
// To convert the inode to pid, we are going to look at all fds opened by all pids
// and check if any of them are pointing to the target socket inode. The string
// we have to search for is socket:[<inode>].
static std::optional<pid_t> inode_to_pid(uint64_t target_inode) {
    std::string target_link = std::format("socket:[{}]", target_inode);

    std::unique_ptr<DIR, DirDeleter> proc_dir(opendir("/proc"));
    if (!proc_dir) {
        LOG(INFO) << "failed to open /proc: " << strerror(errno);
        return {};
    }

    while (dirent* proc_entry = readdir(proc_dir.get())) {
        pid_t pid = atoi(proc_entry->d_name);
        if (pid && pid_has_fd(pid, target_link)) {
            return pid;
        }
    }
    return {};
}

// Try to find the PID on the other end of a TCP loopback connection by matching
// the peer's address:port to an entry in /proc/net/tcp (or tcp6), then scanning
// /proc/*/fd/ for the matching socket inode.
static std::optional<pid_t> find_pid_for_tcp_peer(int fd) {
    // Get the socket associated with this fd.
    sockaddr_storage peer_addr;
    socklen_t peer_len = sizeof(peer_addr);
    if (getpeername(fd, reinterpret_cast<sockaddr*>(&peer_addr), &peer_len) != 0) {
        LOG(INFO) << "getpeername failed: " << strerror(errno);
        return {};
    }

    std::optional<IpPort> ip_port;
    const char* proc_net_file = "/proc/net/tcp";

    if (peer_addr.ss_family == AF_INET) {
        ip_port = parse_ipv4(reinterpret_cast<sockaddr_in*>(&peer_addr));
    } else if (peer_addr.ss_family == AF_INET6) {
        auto* sin6 = reinterpret_cast<sockaddr_in6*>(&peer_addr);
        // For IPv4-mapped IPv6 addresses (e.g. ::ffff:127.0.0.1), extract the mapped
        // IPv4 address and query it from /proc/net/tcp instead of /proc/net/tcp6.
        if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) {
            sockaddr_in sin;
            sin.sin_family = AF_INET;
            sin.sin_port = sin6->sin6_port;
            // An IPv6 address is 16 bytes. The last 4 bytes contain the mapped IPv4 address.
            constexpr size_t kIPv4MappedOffset = sizeof(in6_addr) - sizeof(in_addr);
            memcpy(&sin.sin_addr.s_addr, &sin6->sin6_addr.s6_addr[kIPv4MappedOffset], 4);
            ip_port = parse_ipv4(&sin);
        } else {
            ip_port = parse_ipv6(sin6);
            proc_net_file = "/proc/net/tcp6";
        }
    } else {
        LOG(INFO) << "unsupported address family: " << peer_addr.ss_family;
    }

    if (!ip_port) {
        LOG(INFO) << "failed to parse peer address";
        return {};
    }

    // Read and parse /proc/net/tcp (or tcp6).
    std::string proc_net;
    if (!android::base::ReadFileToString(proc_net_file, &proc_net)) {
        LOG(INFO) << "failed to read " << proc_net_file;
        return {};
    }

    // /proc/net/tcp columns (whitespace-separated fields, 0-indexed):
    //   0: sl
    //   1: local_address (formatted as hex_ip:hex_port, e.g., "0100007F:13AD")
    //   2: rem_address
    //   3: st
    //   4: tx_queue:rx_queue
    //   5: tr:tm->when
    //   6: retrnsmt
    //   7: uid
    //   8: timeout
    //   9: inode
    constexpr size_t kLocalAddrField = 1;
    constexpr size_t kInodeField = 9;
    constexpr size_t kMinFields = kInodeField + 1;

    enum AddrPart : size_t {
        kIp = 0,
        kPort = 1,
    };

    uint64_t target_inode = 0;
    for (const auto& line : android::base::Split(proc_net, "\n")) {
        auto fields = android::base::Tokenize(line, " ");

        // Skip the header line and malformed lines.
        if (fields.size() < kMinFields) {
            continue;
        }

        auto addr_parts = android::base::Split(fields[kLocalAddrField], ":");
        if (addr_parts.size() != 2) {
            continue;
        }

        // Compare IP and Port as hex strings.
        if (addr_parts[kIp] != ip_port->ip || addr_parts[kPort] != ip_port->port) {
            continue;
        }

        uint64_t inode;
        if (!android::base::ParseUint(fields[kInodeField], &inode)) {
            continue;
        }

        if (inode != 0) {
            target_inode = inode;
            break;
        }
    }

    if (target_inode == 0) {
        LOG(INFO) << "could not find socket inode for peer port " << ip_port->port;
        return {};
    }

    auto pid = inode_to_pid(target_inode);
    if (!pid) {
        LOG(INFO) << "could not find process owning socket inode " << target_inode;
        return {};
    }
    return pid;
}

void blame_kill(int fd) {
    auto pid = find_pid_for_tcp_peer(fd);

    if (!pid.has_value()) {
        LOG(INFO) << "failed to find PID for TCP peer";
        return;
    }

    auto chain = get_process_chain(*pid);
    if (chain.empty()) {
        LOG(INFO) << "failed to get kill-server process callchain";
        return;
    }

    LOG(INFO) << "kill-server process callchain";

    // To pretty print (pid aligned right), we check the max size of the pid string.
    size_t max_pid_width = 0;
    for (const auto& info : chain) {
        max_pid_width = std::max(max_pid_width, std::to_string(info.pid).length());
    }

    // Pretty print the chain
    for (const auto& info : chain) {
        std::string pid_str = std::to_string(info.pid);
        if (pid_str.length() < max_pid_width) {
            pid_str = std::string(max_pid_width - pid_str.length(), ' ') + pid_str;
        }
        LOG(INFO) << "pid:" << pid_str << " cmdline:" << info.cmdline;
    }
}

#else  // Macos and Windows implementation

void blame_kill(int fd) {}

#endif  // defined(__linux__)
