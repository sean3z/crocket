// RFC 9110 §6.6.1 Date on the wire. LocalClient never reaches the engine, so
// this talks to a real server: ordinary responses, errors, 304, HEAD, static
// files, and a Date the handler set itself.

#include <crocket/crocket.hpp>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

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
#define CHECK_EQ(a, b)                                                                \
  do {                                                                                \
    ++g_checks;                                                                       \
    auto va_ = (a);                                                                   \
    auto vb_ = (b);                                                                   \
    if (!(va_ == vb_)) {                                                              \
      ++g_failures;                                                                   \
      std::fprintf(stderr, "  FAIL %s:%d: %s == %s  (got %s)\n", __FILE__, __LINE__,  \
                   #a, #b, std::format("{}", va_).c_str());                           \
    }                                                                                 \
  } while (0)

// The example in RFC 9110.
static constexpr std::string_view kFixed = "Sun, 06 Nov 1994 08:49:37 GMT";

namespace api {

[[= http::get("/ok")]]
auto ok() -> std::string { return "hello"; }

[[= http::get("/dated")]]
auto dated(Response& rs) -> std::string {
  rs.headers.set("Date", kFixed);
  return "kept";
}

}  // namespace api

namespace {

struct Tmp {
  std::filesystem::path dir;
  Tmp() {
    std::string pat = (std::filesystem::temp_directory_path() / "crocket-date-XXXXXX").string();
    if (!::mkdtemp(pat.data())) throw std::runtime_error("mkdtemp");
    dir = pat;
  }
  ~Tmp() {
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
  }
  void write(const std::string& name, std::string_view body) const {
    std::ofstream out(dir / name, std::ios::binary | std::ios::trunc);
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
  }
};

auto free_port() -> std::uint16_t {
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

struct Raw {
  int status = 0;
  std::string bytes;
};

auto status_of(std::string_view raw) -> int {
  auto sp = raw.find(' ');
  if (sp == std::string_view::npos) return 0;
  int st = 0;
  auto r = std::from_chars(raw.data() + sp + 1, raw.data() + raw.size(), st);
  return r.ec == std::errc() ? st : 0;
}

auto head_of(std::string_view raw) -> std::string_view {
  auto n = raw.find("\r\n\r\n");
  return n == std::string_view::npos ? raw : raw.substr(0, n);
}

auto body_of(std::string_view raw) -> std::string_view {
  auto n = raw.find("\r\n\r\n");
  return n == std::string_view::npos ? std::string_view{} : raw.substr(n + 4);
}

auto field_values(std::string_view raw, std::string_view name) -> std::vector<std::string> {
  auto head = head_of(raw);
  auto nl = head.find("\r\n");
  if (nl == std::string_view::npos) return {};
  head.remove_prefix(nl + 2);
  std::vector<std::string> out;
  while (!head.empty()) {
    auto end = head.find("\r\n");
    auto line = head.substr(0, end);
    auto colon = line.find(':');
    if (colon != std::string_view::npos && Headers::iequals(line.substr(0, colon), name)) {
      auto v = line.substr(colon + 1);
      while (!v.empty() && v.front() == ' ') v.remove_prefix(1);
      out.emplace_back(v);
    }
    if (end == std::string_view::npos) break;
    head.remove_prefix(end + 2);
  }
  return out;
}

/// True when `v` is the IMF-fixdate crocket itself would write for that instant.
auto imf_fixdate(std::string_view v) -> bool {
  auto parsed = http::parse_date(v);
  return parsed && http::date(*parsed) == v;
}

auto recent(std::string_view v) -> bool {
  auto parsed = http::parse_date(v);
  if (!parsed) return false;
  auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
  auto d = *parsed > now ? *parsed - now : now - *parsed;
  return d <= 5s;
}

auto exchange(std::uint16_t port, std::string request) -> Raw {
  Raw raw;
  int fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return raw;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons(port);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    ::close(fd);
    return raw;
  }
  std::size_t sent = 0;
  while (sent < request.size()) {
    ssize_t n = ::send(fd, request.data() + sent, request.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) {
      ::close(fd);
      return raw;
    }
    sent += std::size_t(n);
  }
  char buf[4096];
  for (;;) {
    ssize_t n = ::recv(fd, buf, sizeof buf, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    raw.bytes.append(buf, std::size_t(n));
  }
  ::close(fd);
  raw.status = status_of(raw.bytes);
  return raw;
}

auto request(std::string method, std::string target,
             std::vector<std::pair<std::string, std::string>> headers = {}) -> std::string {
  std::string req = method + " " + target + " HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n";
  for (auto& [k, v] : headers) req += k + ": " + v + "\r\n";
  req += "\r\n";
  return req;
}

auto expect_generated(const char* what, const Raw& raw, int status) -> void {
  CHECK_EQ(raw.status, status);
  auto dates = field_values(raw.bytes, "date");
  CHECK(dates.size() == 1);
  if (dates.size() != 1) {
    std::fprintf(stderr, "  %s response:\n%s\n", what, raw.bytes.c_str());
    return;
  }
  CHECK(imf_fixdate(dates[0]));
  CHECK(recent(dates[0]));
  auto head = head_of(raw.bytes);
  auto id = head.find("x-request-id:");
  auto at = head.find("date:");
  CHECK(id != std::string_view::npos && at != std::string_view::npos && id < at);
}

auto expect_fixed(const char* what, const Raw& raw, int status) -> void {
  CHECK_EQ(raw.status, status);
  auto dates = field_values(raw.bytes, "date");
  CHECK(dates.size() == 1);
  if (dates.size() != 1) {
    std::fprintf(stderr, "  %s response:\n%s\n", what, raw.bytes.c_str());
    return;
  }
  CHECK_EQ(dates[0], std::string(kFixed));
  CHECK(imf_fixdate(dates[0]));
}

}  // namespace

int main() {
  std::signal(SIGPIPE, SIG_IGN);

  using namespace std::chrono;
  auto fixed = http::parse_date(kFixed);
  CHECK(fixed == sys_days(1994y / November / 6) + 8h + 49min + 37s);
  CHECK(imf_fixdate(kFixed));

  Tmp tmp;
  tmp.write("hello.txt", "hello\n");
  tmp.write("fixed.txt", "pinned\n");

  auto port = free_port();
  CHECK(port != 0);
  if (port == 0) return 1;

  Config cfg;
  cfg.timeouts.drain = 1s;
  cfg.timeouts.request = 5s;
  files spec;
  spec.root = tmp.dir.string();
  spec.memory = false;
  spec.headers = {{"fixed.txt", {{"date", std::string(kFixed)}}}};

  Crocket app(cfg);
  app.mount("/files", std::move(spec)).mount("/", reflect_routes<^^api>());

  std::thread server([&] {
    app.launch({.host = "127.0.0.1", .port = port, .workers = 2, .event_loops = 1});
  });
  if (!wait_port(port)) {
    std::fprintf(stderr, "server did not listen\n");
    pthread_kill(server.native_handle(), SIGTERM);
    server.join();
    return 1;
  }

  auto ok = exchange(port, request("GET", "/ok"));
  expect_generated("GET /ok", ok, 200);
  CHECK_EQ(body_of(ok.bytes), std::string_view("hello"));
  CHECK(field_values(ok.bytes, "x-request-id").size() == 1);
  CHECK(field_values(ok.bytes, "content-type").size() == 1);

  auto missing = exchange(port, request("GET", "/missing"));
  expect_generated("GET /missing", missing, 404);
  CHECK(body_of(missing.bytes).find("not_found") != std::string_view::npos);

  auto huge = std::string(9000, 'b');
  auto too_big = exchange(port, request("GET", "/ok", {{"x-big", huge}}));
  expect_generated("431", too_big, 431);

  auto etag = field_values(ok.bytes, "etag");
  CHECK(etag.size() == 1);
  if (etag.size() == 1) {
    auto not_modified = exchange(port, request("GET", "/ok", {{"if-none-match", etag[0]}}));
    expect_generated("304", not_modified, 304);
    CHECK(body_of(not_modified.bytes).empty());
  }

  auto head = exchange(port, request("HEAD", "/ok"));
  expect_generated("HEAD /ok", head, 200);
  CHECK(body_of(head.bytes).empty());
  auto cl = field_values(head.bytes, "content-length");
  CHECK(cl.size() == 1 && cl[0] == "5");

  auto file = exchange(port, request("GET", "/files/hello.txt"));
  expect_generated("static file", file, 200);
  CHECK_EQ(body_of(file.bytes), std::string_view("hello\n"));

  auto file_head = exchange(port, request("HEAD", "/files/hello.txt"));
  expect_generated("static HEAD", file_head, 200);
  CHECK(body_of(file_head.bytes).empty());

  auto pinned = exchange(port, request("GET", "/files/fixed.txt"));
  expect_fixed("static Date rule", pinned, 200);
  CHECK_EQ(body_of(pinned.bytes), std::string_view("pinned\n"));

  auto kept = exchange(port, request("GET", "/dated"));
  expect_fixed("handler Date", kept, 200);
  CHECK_EQ(body_of(kept.bytes), std::string_view("kept"));

  pthread_kill(server.native_handle(), SIGTERM);
  server.join();

  if (g_failures) {
    std::fprintf(stderr, "%d of %d checks failed\n", g_failures, g_checks);
    return 1;
  }
  std::fprintf(stderr, "date header ok (%d checks)\n", g_checks);
  return 0;
}
