// Thin helpers over POSIX sockets (IPv4 only).
#pragma once

#include <netinet/in.h>

#include <cstdint>
#include <string>
#include <vector>

namespace net {

bool setNonBlocking(int fd);

// socket() and accept() whose descriptor is not inherited by programs we
// start (close-on-exec). Linux sets that in the same call (SOCK_CLOEXEC,
// accept4); macOS and other systems without them get a separate fcntl().
int socketCloexec(int domain, int type);
int acceptCloexec(int listenFd);
void setNoDelay(int fd);  // disable Nagle: our messages are small and urgent

// Listening TCP socket on 0.0.0.0:port (port 0 = let the kernel choose).
int tcpListen(uint16_t port, std::string& err);

// Connects with a timeout; returns a non-blocking connected socket or -1.
int tcpConnect(const std::string& host, uint16_t port, int timeoutMs,
               std::string& err);

uint16_t localPort(int fd);
std::string toString(const sockaddr_in& a);  // "a.b.c.d:port"
std::string ipToString(in_addr a);

// Parses "host:port" (port required).
bool parseHostPort(const std::string& s, std::string& host, uint16_t& port);

// Non-loopback IPv4 addresses of this machine, for display.
std::vector<std::string> localIPv4s();

// Where to send a LAN broadcast: 255.255.255.255, every interface's directed
// broadcast address, and 127.255.255.255 (rooms hosted on this machine).
std::vector<sockaddr_in> broadcastTargets(uint16_t port);

}  // namespace net
