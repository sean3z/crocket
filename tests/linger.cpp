// An HTTP/1 close that still has unread request bytes must not be a TCP reset.
// The client reads the error, then a clean EOF.

#include <crocket/crocket.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cerrno>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>

using namespace crocket;
using namespace std::chrono_literals;

static int g_failures = 0, g_checks = 0;

#define CHECK(cond)                                                                                 \
  do {                                                                                              \
    ++g_checks;                                                                                     \
    if (!(cond)) {                                                                                  \
      ++g_failures;                                                                                 \
      std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                       \
    }                                                                                               \
  } while (0)

namespace {

namespace api {

[[= http::post("/upload")]]
auto upload() -> std::string { return "ok"; }

[[= http::get("/ping")]]
auto ping() -> std::string { return "ok"; }

}  // namespace api

int serve(std::uint16_t port, std::string_view mode) {
  Config cfg;
  cfg.limits.max_body_bytes = 4 * 1024;
  cfg.timeouts.request = 30s;
  cfg.timeouts.drain = 800ms;
  cfg.timeouts.linger = 400ms;
  cfg.server.http2 = false;
  if (mode == "deadline") {
    cfg.limits.max_body_bytes = 1 << 20;
    cfg.timeouts.request = 400ms;
  }
  return build(cfg)
      .mount("/", reflect_routes<^^api>())
      .launch({.host = "127.0.0.1", .port = port, .workers = 1, .event_loops = 1});
}

std::uint16_t free_port() {
  int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    if (fd >= 0) ::close(fd);
    return 0;
  }
  socklen_t len = sizeof addr;
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  auto port = ntohs(addr.sin_port);
  ::close(fd);
  return port;
}

bool wait_up(std::uint16_t port) {
  for (int i = 0; i < 100; ++i) {
    int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr);
    ::close(fd);
    if (rc == 0) return true;
    std::this_thread::sleep_for(20ms);
  }
  return false;
}

std::string exe_path() {
  char buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", buf, sizeof buf - 1);
  if (n < 0) return {};
  buf[n] = 0;
  return buf;
}

struct Child {
  pid_t pid = -1;
};

Child spawn(std::uint16_t port, std::string_view mode) {
  auto self = exe_path();
  Child c;
  pid_t pid = ::fork();
  if (pid < 0) return c;
  if (pid == 0) {
    if (!std::freopen("/dev/null", "w", stderr)) _exit(127);
    std::string p = std::to_string(port);
    std::string m(mode);
    execl(self.c_str(), self.c_str(), "--serve", p.c_str(), m.c_str(), nullptr);
    _exit(127);
  }
  c.pid = pid;
  return c;
}

void finish(Child& c, int signal) {
  if (c.pid <= 0) return;
  if (signal) ::kill(c.pid, signal);
  auto deadline = std::chrono::steady_clock::now() + 5s;
  int status = 0;
  for (;;) {
    pid_t r = ::waitpid(c.pid, &status, WNOHANG);
    if (r == c.pid) return;
    if (std::chrono::steady_clock::now() >= deadline) {
      ::kill(c.pid, SIGKILL);
      ::waitpid(c.pid, &status, 0);
      return;
    }
    std::this_thread::sleep_for(20ms);
  }
}

int connect_port(std::uint16_t port) {
  int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return -1;
  int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  timeval tv{};
  tv.tv_sec = 2;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(port);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

bool send_all(int fd, std::string_view bytes) {
  while (!bytes.empty()) {
    ssize_t n = ::send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    bytes.remove_prefix(std::size_t(n));
  }
  return true;
}

struct Reply {
  std::string bytes;
  int err = 0;   // errno of the read that stopped the transfer, or 0
  bool eof = false;
};

Reply read_some(int fd) {
  Reply out;
  char buf[4096];
  for (;;) {
    ssize_t n = ::recv(fd, buf, sizeof buf, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      out.err = errno;
      break;
    }
    if (n == 0) {
      out.eof = true;
      break;
    }
    out.bytes.append(buf, std::size_t(n));
    if (out.bytes.size() > 8192) break;
  }
  return out;
}

// The status line names `code`, and Content-Length bytes are all present.
bool complete(std::string_view raw, std::string_view code) {
  auto head_end = raw.find("\r\n\r\n");
  if (head_end == std::string_view::npos) return false;
  auto line_end = raw.find("\r\n");
  if (raw.substr(0, line_end).find(code) == std::string_view::npos) return false;
  auto headers = raw.substr(0, head_end);
  auto at = headers.find("content-length:");
  if (at == std::string_view::npos) at = headers.find("Content-Length:");
  if (at == std::string_view::npos) return false;
  at = headers.find(':', at);
  if (at == std::string_view::npos) return false;
  ++at;
  while (at < headers.size() && headers[at] == ' ') ++at;
  std::size_t n = 0;
  while (at < headers.size() && headers[at] >= '0' && headers[at] <= '9') n = n * 10 + std::size_t(headers[at++] - '0');
  return raw.size() >= head_end + 4 + n;
}

// One more read after a complete response: 0 is a clean close. ECONNRESET is
// the failure this test exists for.
void expect_eof(int fd) {
  char buf[256];
  ssize_t n = ::recv(fd, buf, sizeof buf, 0);
  if (n < 0 && errno == EINTR) n = ::recv(fd, buf, sizeof buf, 0);
  CHECK(n == 0);
  if (n < 0) std::fprintf(stderr, "  close read errno %d (%s)\n", errno, std::strerror(errno));
}

}  // namespace

int main(int argc, char** argv) {
  if (argc >= 4 && std::string_view(argv[1]) == "--serve")
    return serve(std::uint16_t(std::stoi(argv[2])), argv[3]);

  auto port = free_port();
  CHECK(port != 0);
  auto child = spawn(port, "body");
  CHECK(child.pid > 0);
  CHECK(wait_up(port));

  // (b) h2o rejects a broken chunked body and closes. The client has already
  // queued more bytes, so an immediate close is a reset unless the server lingers.
  {
    int fd = connect_port(port);
    CHECK(fd >= 0);
    std::string req =
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\nConnection: close\r\n\r\n";
    req.append(64 * 1024, 'x');
    CHECK(send_all(fd, req));
    auto got = read_some(fd);
    CHECK(complete(got.bytes, "400"));
    CHECK(got.err != ECONNRESET);
    if (complete(got.bytes, "400") && !got.eof) expect_eof(fd);
    ::close(fd);
  }

  // (c) Connection: close, oversized body, keep sending after the 413, then read.
  {
    int fd = connect_port(port);
    CHECK(fd >= 0);
    std::string head =
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 1048576\r\nConnection: close\r\n\r\n";
    CHECK(send_all(fd, head));
    std::string chunk(16 * 1024, 'a');
    for (int i = 0; i < 8; ++i) {
      CHECK(send_all(fd, chunk));
      std::this_thread::sleep_for(15ms);
    }
    auto got = read_some(fd);
    CHECK(complete(got.bytes, "413"));
    CHECK(got.bytes.find("body.too_large") != std::string::npos);
    CHECK(got.err != ECONNRESET);
    ::close(fd);
  }

  // (b) a crocket 504 while the body is still arriving, Connection: close.
  finish(child, SIGTERM);
  auto dport = free_port();
  CHECK(dport != 0);
  auto deadline = spawn(dport, "deadline");
  CHECK(deadline.pid > 0);
  CHECK(wait_up(dport));
  {
    int fd = connect_port(dport);
    CHECK(fd >= 0);
    std::string head =
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 200000\r\nConnection: close\r\n\r\n";
    CHECK(send_all(fd, head));
    std::string chunk(1024, 'd');
    for (int i = 0; i < 30; ++i) {
      if (!send_all(fd, chunk)) break;
      std::this_thread::sleep_for(30ms);
    }
    auto got = read_some(fd);
    CHECK(complete(got.bytes, "504"));
    CHECK(got.err != ECONNRESET);
    ::close(fd);
  }
  finish(deadline, SIGTERM);

  // (a) SIGTERM while an oversized body is still arriving. The 413 is readable,
  // and the close after drain is not a reset.
  auto bport = free_port();
  CHECK(bport != 0);
  auto draining = spawn(bport, "body");
  CHECK(draining.pid > 0);
  CHECK(wait_up(bport));
  {
    int fd = connect_port(bport);
    CHECK(fd >= 0);
    std::string head =
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nContent-Length: 8388608\r\n\r\n";
    CHECK(send_all(fd, head));
    std::string chunk(32 * 1024, 'b');
    CHECK(send_all(fd, chunk));
    std::this_thread::sleep_for(100ms);  // the 413 is on the wire before the signal
    ::kill(draining.pid, SIGTERM);
    auto got = read_some(fd);
    CHECK(complete(got.bytes, "413"));
    CHECK(got.err != ECONNRESET);
    if (complete(got.bytes, "413") && !got.eof) expect_eof(fd);
    ::close(fd);
  }
  finish(draining, 0);

  if (g_failures) {
    std::fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::printf("%d checks passed\n", g_checks);
  return 0;
}
