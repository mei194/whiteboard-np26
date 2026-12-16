#include "net_util.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace net {

bool setNonBlocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

namespace {
[[maybe_unused]] void setCloexec(int fd) {  // unused on Linux
    int flags = fcntl(fd, F_GETFD, 0);
    if (flags >= 0) fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
}
}  // namespace

int socketCloexec(int domain, int type) {
#ifdef SOCK_CLOEXEC
    return socket(domain, type | SOCK_CLOEXEC, 0);
#else
    int fd = socket(domain, type, 0);
    if (fd >= 0) setCloexec(fd);
    return fd;
#endif
}

int acceptCloexec(int listenFd) {
#if defined(__linux__) && defined(SOCK_CLOEXEC)
    return accept4(listenFd, nullptr, nullptr, SOCK_CLOEXEC);
#else
    int fd = accept(listenFd, nullptr, nullptr);
    if (fd >= 0) setCloexec(fd);
    return fd;
#endif
}

void setNoDelay(int fd) {
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
}

int tcpListen(uint16_t port, std::string& err) {
    int fd = socketCloexec(AF_INET, SOCK_STREAM);
    if (fd < 0) {
        err = std::string("socket: ") + strerror(errno);
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
        err = "bind TCP port " + std::to_string(port) + ": " + strerror(errno);
        close(fd);
        return -1;
    }
    if (listen(fd, 16) < 0) {
        err = std::string("listen: ") + strerror(errno);
        close(fd);
        return -1;
    }
    setNonBlocking(fd);
    return fd;
}

int tcpConnect(const std::string& host, uint16_t port, int timeoutMs,
               std::string& err) {
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    int rc = getaddrinfo(host.c_str(), nullptr, &hints, &res);
    if (rc != 0 || !res) {
        err = "cannot resolve " + host + ": " + gai_strerror(rc);
        return -1;
    }
    sockaddr_in a = *reinterpret_cast<sockaddr_in*>(res->ai_addr);
    freeaddrinfo(res);
    a.sin_port = htons(port);

    int fd = socketCloexec(AF_INET, SOCK_STREAM);
    if (fd < 0) {
        err = std::string("socket: ") + strerror(errno);
        return -1;
    }
    setNonBlocking(fd);
    if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
        if (errno != EINPROGRESS) {
            err = "connect " + toString(a) + ": " + strerror(errno);
            close(fd);
            return -1;
        }
        pollfd p{fd, POLLOUT, 0};
        int n;
        do {
            n = poll(&p, 1, timeoutMs);
        } while (n < 0 && errno == EINTR);
        if (n == 0) {
            err = "connect " + toString(a) + ": timed out";
            close(fd);
            return -1;
        }
        int soerr = 0;
        socklen_t len = sizeof soerr;
        getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &len);
        if (n < 0 || soerr != 0) {
            err = "connect " + toString(a) + ": " +
                  strerror(n < 0 ? errno : soerr);
            close(fd);
            return -1;
        }
    }
    return fd;
}

uint16_t localPort(int fd) {
    sockaddr_in a{};
    socklen_t len = sizeof a;
    if (getsockname(fd, reinterpret_cast<sockaddr*>(&a), &len) < 0) return 0;
    return ntohs(a.sin_port);
}

std::string ipToString(in_addr a) {
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &a, buf, sizeof buf);
    return buf;
}

std::string toString(const sockaddr_in& a) {
    return ipToString(a.sin_addr) + ":" + std::to_string(ntohs(a.sin_port));
}

bool parseHostPort(const std::string& s, std::string& host, uint16_t& port) {
    size_t colon = s.rfind(':');
    if (colon == std::string::npos || colon == 0 || colon + 1 >= s.size())
        return false;
    host = s.substr(0, colon);
    unsigned long p = 0;
    for (size_t i = colon + 1; i < s.size(); ++i) {
        if (s[i] < '0' || s[i] > '9') return false;
        p = p * 10 + unsigned(s[i] - '0');
        if (p > 65535) return false;
    }
    if (p == 0) return false;
    port = static_cast<uint16_t>(p);
    return true;
}

std::vector<std::string> localIPv4s() {
    std::vector<std::string> out;
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) < 0) return out;
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
        if (i->ifa_flags & IFF_LOOPBACK) continue;
        if (!(i->ifa_flags & IFF_UP)) continue;
        out.push_back(
            ipToString(reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr));
    }
    freeifaddrs(list);
    return out;
}

std::vector<sockaddr_in> broadcastTargets(uint16_t port) {
    std::vector<sockaddr_in> out;
    auto add = [&](in_addr_t addrNetOrder) {
        for (auto& a : out)
            if (a.sin_addr.s_addr == addrNetOrder) return;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        a.sin_addr.s_addr = addrNetOrder;
        out.push_back(a);
    };
    add(htonl(INADDR_BROADCAST));
    add(htonl(0x7FFFFFFF));  // 127.255.255.255
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) == 0) {
        for (ifaddrs* i = list; i; i = i->ifa_next) {
            if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
            if (!(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_BROADCAST)) continue;
            if (!i->ifa_broadaddr) continue;
            add(reinterpret_cast<sockaddr_in*>(i->ifa_broadaddr)->sin_addr.s_addr);
        }
        freeifaddrs(list);
    }
    return out;
}

}  // namespace net
