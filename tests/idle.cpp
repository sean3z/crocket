// Idle timeout follows the TCP peer. proxy.trusted gets timeouts.idle_trusted;
// everyone else gets timeouts.idle. HTTP/1.1 keep-alive and HTTP/2 prior
// knowledge both go through that choice. A request in progress is not cut off
// by the short idle timeout.
//
// The trusted idle is longer than h2o's 5 s HTTP/1 read gap. h2o arms that gap
// while a keep-alive connection waits, so a trusted connection that dies at 5 s
// means the long timeout was not applied.

#include <crocket/crocket.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

using namespace crocket;
using namespace std::chrono_literals;

static int g_failures = 0, g_checks = 0;

#define CHECK(cond)                                                                   \
  do {                                                                                \
    ++g_checks;                                                                       \
    if (!(cond)) {                                                                    \
      ++g_failures;                                                                   \
      std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
    }                                                                                 \
  } while (0)

namespace api {

[[= http::get("/ping")]]
auto ping() -> std::string { return "ok"; }

[[= http::get("/slow")]]
auto slow() -> std::string {
  // Longer than timeouts.idle, so a connection closed here would be the idle
  // timer running during the request.
  std::this_thread::sleep_for(3s);
  return "ok";
}

}  // namespace api

namespace {

// Shorter than h2o's 5 s read gap, so an untrusted HTTP/1 close is this timer
// and not that gap. The trusted value is longer than 5 s, so a trusted HTTP/1
// connection still open past 5 s did not keep the default gap.
constexpr auto kShort = 2s;
constexpr auto kTrusted = 30s;

struct Sock {
  int fd = -1;
  explicit Sock(int f = -1) : fd(f) {}
  Sock(Sock&& o) noexcept : fd(std::exchange(o.fd, -1)) {}
  Sock& operator=(Sock&&) = delete;
  ~Sock() {
    if (fd >= 0) ::close(fd);
  }
  explicit operator bool() const { return fd >= 0; }
};

auto free_port() -> std::uint16_t {
  int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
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

auto wait_port(std::uint16_t port) -> bool {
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

auto write_all(int fd, std::string_view bytes) -> bool {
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

auto recv_some(int fd, std::string& buf, std::chrono::milliseconds budget) -> bool {
  pollfd p{.fd = fd, .events = POLLIN, .revents = 0};
  if (::poll(&p, 1, int(budget.count())) <= 0) return false;
  char tmp[4096];
  ssize_t n = ::recv(fd, tmp, sizeof tmp, 0);
  if (n <= 0) return false;
  buf.append(tmp, std::size_t(n));
  return true;
}

// True once the peer has closed. Bytes already queued (a GOAWAY, a window
// update) are discarded; a still-open connection with nothing waiting returns
// false without consuming a later response.
auto peer_closed(int fd) -> bool {
  char tmp[2048];
  for (;;) {
    ssize_t n = ::recv(fd, tmp, sizeof tmp, MSG_DONTWAIT);
    if (n == 0) return true;
    if (n < 0) {
      if (errno == EINTR) continue;
      return !(errno == EAGAIN || errno == EWOULDBLOCK);
    }
  }
}

struct Reply {
  int status = 0;
  std::string body;
};

auto header_value(std::string_view head, std::string_view name) -> std::optional<std::string> {
  std::string low(head);
  for (auto& c : low)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  std::string key = std::string(name) + ":";
  auto at = low.find(key);
  if (at == std::string::npos) return std::nullopt;
  at += key.size();
  while (at < low.size() && low[at] == ' ') ++at;
  auto end = low.find("\r\n", at);
  if (end == std::string::npos) return std::nullopt;
  return low.substr(at, end - at);
}

auto read_http1(int fd, std::chrono::milliseconds budget) -> Reply {
  Reply out;
  std::string buf;
  auto deadline = std::chrono::steady_clock::now() + budget;
  while (buf.find("\r\n\r\n") == std::string::npos) {
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0 || !recv_some(fd, buf, left)) return out;
  }
  auto end = buf.find("\r\n\r\n");
  auto head = std::string_view(buf).substr(0, end);
  auto sp = head.find(' ');
  if (sp == std::string_view::npos) return out;
  int status = 0;
  auto parsed = std::from_chars(head.data() + sp + 1, head.data() + head.size(), status);
  if (parsed.ec != std::errc()) return out;
  out.status = status;
  auto cl = header_value(head, "content-length");
  if (!cl) return out;
  unsigned long long n = 0;
  auto got = std::from_chars(cl->data(), cl->data() + cl->size(), n);
  if (got.ec != std::errc()) return out;
  buf.erase(0, end + 4);
  while (buf.size() < n) {
    auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
    if (left.count() <= 0 || !recv_some(fd, buf, left)) return Reply{};
  }
  out.body.assign(buf, 0, std::size_t(n));
  return out;
}

auto http1(int fd, std::string_view target, std::chrono::milliseconds budget = 3s) -> Reply {
  std::string req = "GET " + std::string(target) + " HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
  if (!write_all(fd, req)) return {};
  return read_http1(fd, budget);
}

auto dial(std::uint16_t port, bool trusted) -> Sock {
  int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sock{};
  int on = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &on, sizeof on);
  if (trusted) {
    sockaddr_in src{};
    src.sin_family = AF_INET;
    ::inet_pton(AF_INET, "127.0.0.2", &src.sin_addr);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&src), sizeof src) != 0) {
      ::close(fd);
      return Sock{};
    }
  }
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &dst.sin_addr);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) != 0) {
    ::close(fd);
    return Sock{};
  }
  return Sock{fd};
}

auto frame(std::uint8_t type, std::uint8_t flags, std::uint32_t stream, std::string_view payload) -> std::string {
  std::string out(9 + payload.size(), '\0');
  auto n = std::uint32_t(payload.size());
  out[0] = char((n >> 16) & 0xff);
  out[1] = char((n >> 8) & 0xff);
  out[2] = char(n & 0xff);
  out[3] = char(type);
  out[4] = char(flags);
  out[5] = char((stream >> 24) & 0x7f);
  out[6] = char((stream >> 16) & 0xff);
  out[7] = char((stream >> 8) & 0xff);
  out[8] = char(stream & 0xff);
  out.replace(9, payload.size(), payload);
  return out;
}

// Indexed :method GET, :scheme http, and literal :path / :authority. No
// Huffman, no dynamic table, so the bytes do not depend on earlier headers.
auto h2_request(std::string_view path) -> std::string {
  std::string payload;
  payload.push_back(char(0x82));
  payload.push_back(char(0x86));
  payload.push_back(char(0x04));
  payload.push_back(char(path.size()));
  payload.append(path);
  constexpr std::string_view kAuth = "127.0.0.1";
  payload.push_back(char(0x01));
  payload.push_back(char(kAuth.size()));
  payload.append(kAuth);
  std::string out = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
  out += frame(0x4, 0, 0, {});
  out += frame(0x1, 0x5, 1, payload);  // HEADERS, END_STREAM | END_HEADERS
  return out;
}

auto read_frame(int fd, std::string& buf, std::chrono::steady_clock::time_point deadline)
    -> std::optional<std::pair<std::uint8_t, std::uint8_t>> {
  auto pull = [&](std::size_t need) -> bool {
    while (buf.size() < need) {
      auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
      if (left.count() <= 0 || !recv_some(fd, buf, left)) return false;
    }
    return true;
  };
  if (!pull(9)) return std::nullopt;
  auto len = (std::uint32_t(std::uint8_t(buf[0])) << 16) | (std::uint32_t(std::uint8_t(buf[1])) << 8) |
             std::uint32_t(std::uint8_t(buf[2]));
  if (len > (1u << 20) || !pull(9 + len)) return std::nullopt;
  std::uint8_t type = std::uint8_t(buf[3]);
  std::uint8_t flags = std::uint8_t(buf[4]);
  std::uint32_t stream = (std::uint32_t(std::uint8_t(buf[5])) << 24) | (std::uint32_t(std::uint8_t(buf[6])) << 16) |
                         (std::uint32_t(std::uint8_t(buf[7])) << 8) | std::uint32_t(std::uint8_t(buf[8]));
  stream &= 0x7fffffffu;
  if (type == 0x4 && (flags & 0x1) == 0) write_all(fd, frame(0x4, 0x1, 0, {}));  // SETTINGS ACK
  bool end = stream != 0 && (flags & 0x1) != 0;
  buf.erase(0, 9 + len);
  if (end) return std::pair<std::uint8_t, std::uint8_t>{0xff, flags};  // response finished
  return std::pair<std::uint8_t, std::uint8_t>{type, flags};
}

auto h2_exchange(int fd) -> bool {
  if (!write_all(fd, h2_request("/ping"))) return false;
  std::string buf;
  auto deadline = std::chrono::steady_clock::now() + 3s;
  while (std::chrono::steady_clock::now() < deadline) {
    auto got = read_frame(fd, buf, deadline);
    if (!got) return false;
    if (got->first == 0xff) return true;
  }
  return false;
}

auto h2_ping(int fd) -> bool {
  std::string payload(8, 'p');
  if (!write_all(fd, frame(0x6, 0, 0, payload))) return false;
  std::string buf;
  auto deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    auto got = read_frame(fd, buf, deadline);
    if (!got) return false;
    if (got->first == 0x6 && (got->second & 0x1) != 0) return true;
    if (got->first == 0xff) continue;
  }
  return false;
}

auto closed_by(int fd, std::chrono::steady_clock::time_point deadline) -> bool {
  while (std::chrono::steady_clock::now() < deadline) {
    if (peer_closed(fd)) return true;
    std::this_thread::sleep_for(20ms);
  }
  return peer_closed(fd);
}

}  // namespace

int main() {
  std::signal(SIGPIPE, SIG_IGN);

  auto port = free_port();
  CHECK(port != 0);
  if (port == 0) return 1;

  Config cfg;
  cfg.timeouts.idle = kShort;
  cfg.timeouts.idle_trusted = kTrusted;
  cfg.timeouts.drain = 1s;
  cfg.timeouts.request = 5s;
  cfg.proxy.trusted = {"127.0.0.2"};
  cfg.adaptive_placement = false;
  cfg.server.h2_prior_knowledge = true;

  Crocket app(cfg);
  app.mount("/", reflect_routes<^^api>());
  std::thread server([&] {
    app.launch({.host = "127.0.0.1", .port = port, .workers = 2, .event_loops = 1});
  });
  if (!wait_port(port)) {
    std::fprintf(stderr, "server did not listen\n");
    pthread_kill(server.native_handle(), SIGTERM);
    server.join();
    return 1;
  }

  Sock h1 = dial(port, false);
  Sock h1_trusted = dial(port, true);
  Sock h2 = dial(port, false);
  Sock h2_trusted = dial(port, true);
  CHECK(h1 && h1_trusted && h2 && h2_trusted);
  if (!(h1 && h1_trusted && h2 && h2_trusted)) {
    pthread_kill(server.native_handle(), SIGTERM);
    server.join();
    return 1;
  }

  auto plain = http1(h1.fd, "/ping");
  auto trusted = http1(h1_trusted.fd, "/ping");
  CHECK(plain.status == 200 && plain.body == "ok");
  CHECK(trusted.status == 200 && trusted.body == "ok");
  CHECK(h2_exchange(h2.fd));
  CHECK(h2_exchange(h2_trusted.fd));
  auto idle_from = std::chrono::steady_clock::now();

  std::this_thread::sleep_until(idle_from + 400ms);
  CHECK(!peer_closed(h1.fd));
  CHECK(!peer_closed(h1_trusted.fd));
  CHECK(!peer_closed(h2.fd));
  CHECK(!peer_closed(h2_trusted.fd));

  // The short idle must not win while a handler is still running.
  Sock slow = dial(port, false);
  auto began = std::chrono::steady_clock::now();
  auto slept = http1(slow.fd, "/slow", 8s);
  auto took = std::chrono::steady_clock::now() - began;
  CHECK(slept.status == 200 && slept.body == "ok");
  CHECK(took >= 2500ms);

  CHECK(closed_by(h1.fd, idle_from + 6s));
  CHECK(closed_by(h2.fd, idle_from + 6s));
  CHECK(!peer_closed(h2_trusted.fd));
  CHECK(h2_ping(h2_trusted.fd));

  // Past h2o's 5 s HTTP/1 read gap, and short of idle_trusted. A trusted
  // keep-alive that kept the default gap would already be closed.
  std::this_thread::sleep_until(idle_from + 9s);
  CHECK(!peer_closed(h1_trusted.fd));
  auto again = http1(h1_trusted.fd, "/ping");
  CHECK(again.status == 200 && again.body == "ok");

  pthread_kill(server.native_handle(), SIGTERM);
  server.join();

  if (g_failures) {
    std::fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::fprintf(stderr, "idle timeouts ok (%d checks)\n", g_checks);
  return 0;
}
