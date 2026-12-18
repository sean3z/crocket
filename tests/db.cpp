// crocket::db against a real Postgres. Set CROCKET_TEST_DATABASE_URL
// (postgresql://user:pass@localhost/crocket_test); without it the test is skipped.
// Startup covers a parallel open, bad credentials, an unreachable host, and
// cleanup when only some of the connections open.

#include <crocket/crocket.hpp>
#include <crocket/db.hpp>

#include <arpa/inet.h>
#include <dirent.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace crocket;

static int g_failures = 0, g_checks = 0;
#define CHECK(cond)                                                          \
  do {                                                                       \
    ++g_checks;                                                              \
    if (!(cond)) {                                                           \
      ++g_failures;                                                          \
      std::fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
    }                                                                        \
  } while (0)
static void section(const char* name) { std::fprintf(stderr, "[%s]\n", name); }
static bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != hay.npos; }

struct Hero {
  std::int64_t id;
  std::string name;
  std::string alias;
  std::optional<std::string> mentor;
};
struct HeroTeam {
  std::int64_t id;
  std::string name;
};
struct Sidekick {  // stored in a table of another name
  std::int64_t id;
  std::string name;
  int power;
};
template <>
constexpr auto crocket::db::table_name<Sidekick> = "justice_league";

// ---- names, while compiling ----------------------------------------------------
static_assert(std::string_view(db::table_name<Hero>) == "heroes");
static_assert(std::string_view(db::table_name<HeroTeam>) == "hero_teams");
static_assert(std::string_view(db::table_name<Sidekick>) == "justice_league");
static_assert(db::detail::table_from_type_name("Category") == "categories");
static_assert(db::detail::table_from_type_name("Day") == "days");
static_assert(db::detail::table_from_type_name("Box") == "boxes");
static_assert(db::detail::table_from_type_name("Match") == "matches");
static_assert(db::detail::table_from_type_name("Photo") == "photos");
static_assert(db::detail::table_from_type_name("HTTPRoute") == "http_routes");
static_assert(db::detail::table_from_type_name("Status") == "statuses");
static_assert(std::string_view(db::detail::Statements<Hero>::find) ==
              R"(select "id", "name", "alias", "mentor" from "heroes" where "id" = $1)");
static_assert(std::string_view(db::detail::Statements<Hero>::insert) ==
              R"(insert into "heroes" ("name", "alias", "mentor") values ($1, $2, $3) returning "id")");
static_assert(std::string_view(db::detail::Statements<Hero>::update) ==
              R"(update "heroes" set "name" = $1, "alias" = $2, "mentor" = $3 where "id" = $4)");
static_assert(db::Model<Hero>);
static_assert(json::omittable<Hero>::member("id") && !json::omittable<Hero>::member("name"));
struct NoKey { int x; };
static_assert(!db::Model<NoKey>);

namespace api {
[[= http::get("/heroes/{id}")]]
auto get(Db& db, std::int64_t id) -> std::optional<Hero> { return db.find<Hero>(id); }
[[= http::post("/heroes")]]
auto create(Db& db, Json<Hero> body) -> Created<Hero> { return {db.insert(*body)}; }
[[= http::get("/robins")]]
auto robins(Db& db) -> std::vector<Hero> { return db.where(&Hero::mentor, "Bruce Wayne").order_by(&Hero::id); }
}  // namespace api

struct DbUrl {
  std::string scheme, user, password, host, port, db, query;
};

static DbUrl parse_db_url(std::string_view in) {
  DbUrl u;
  auto scheme = in.find("://");
  if (scheme == std::string_view::npos) return u;
  u.scheme = std::string(in.substr(0, scheme));
  in.remove_prefix(scheme + 3);
  auto at = in.rfind('@');
  if (at != std::string_view::npos) {
    auto userinfo = in.substr(0, at);
    in.remove_prefix(at + 1);
    auto colon = userinfo.find(':');
    if (colon == std::string_view::npos) u.user = std::string(userinfo);
    else {
      u.user = std::string(userinfo.substr(0, colon));
      u.password = std::string(userinfo.substr(colon + 1));
    }
  }
  auto slash = in.find('/');
  auto hostport = slash == std::string_view::npos ? in : in.substr(0, slash);
  if (slash != std::string_view::npos) {
    auto rest = in.substr(slash + 1);
    auto q = rest.find('?');
    if (q == std::string_view::npos) u.db = std::string(rest);
    else {
      u.db = std::string(rest.substr(0, q));
      u.query = std::string(rest.substr(q));
    }
  }
  if (!hostport.empty() && hostport.front() == '[') {
    auto end = hostport.find(']');
    if (end != std::string_view::npos) {
      u.host = std::string(hostport.substr(1, end - 1));
      if (end + 2 < hostport.size() && hostport[end + 1] == ':') u.port = std::string(hostport.substr(end + 2));
    }
  } else {
    auto colon = hostport.rfind(':');
    if (colon == std::string_view::npos) u.host = std::string(hostport);
    else {
      u.host = std::string(hostport.substr(0, colon));
      u.port = std::string(hostport.substr(colon + 1));
    }
  }
  return u;
}

static std::string format_db_url(const DbUrl& u) {
  std::string o = u.scheme.empty() ? std::string("postgresql") : u.scheme;
  o += "://";
  if (!u.user.empty()) {
    o += u.user;
    if (!u.password.empty()) o += ":" + u.password;
    o += "@";
  }
  if (u.host.find(':') != std::string::npos) o += "[" + u.host + "]";
  else o += u.host;
  if (!u.port.empty()) o += ":" + u.port;
  o += "/" + u.db + u.query;
  return o;
}

static int count_threads() {
  std::FILE* f = std::fopen("/proc/self/status", "r");
  if (!f) return -1;
  int n = -1;
  char line[128];
  while (std::fgets(line, sizeof line, f))
    if (std::sscanf(line, "Threads: %d", &n) == 1) break;
  std::fclose(f);
  return n;
}

static int count_fds() {
  int n = 0;
  if (DIR* dir = ::opendir("/proc/self/fd")) {
    while (::readdir(dir)) ++n;
    ::closedir(dir);
  }
  return n;
}

static std::int64_t own_backends(Db& db) {
  auto r = db.exec(
      "select count(*) from pg_stat_activity "
      "where datname = current_database() and usename = current_user and pid <> pg_backend_pid()");
  return r[0][0].as<std::int64_t>();
}

static bool wait_until(auto pred) {
  for (int i = 0; i < 100; ++i) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return pred();
}

// Joined threads can still be visible in /proc for a moment, especially under
// a sanitizer. A thread that is still there after the wait has leaked.
static void check_threads(int before) {
  bool ok = count_threads() == before || wait_until([&] { return count_threads() == before; });
  if (!ok) {
    std::fprintf(stderr, "    threads %d -> %d\n", before, count_threads());
    if (DIR* dir = ::opendir("/proc/self/task")) {
      while (dirent* ent = ::readdir(dir)) {
        if (ent->d_name[0] == '.') continue;
        std::string path = std::string("/proc/self/task/") + ent->d_name + "/comm";
        if (std::FILE* f = std::fopen(path.c_str(), "r")) {
          char comm[64] = {};
          if (std::fgets(comm, sizeof comm, f)) std::fprintf(stderr, "    task %s %s", ent->d_name, comm);
          std::fclose(f);
        }
      }
      ::closedir(dir);
    }
  }
  CHECK(ok);
}

// Constructor failure, with the libpqxx error text. False when it does not throw
// broken_connection (including when it does not throw at all).
static bool startup_fails(const std::string& url, unsigned n, std::string& message) {
  try {
    db::Pool pool({.url = url, .pool_size = n});
    message = "constructor returned";
    return false;
  } catch (const pqxx::broken_connection& e) {
    message = e.what();
    return true;
  } catch (const std::exception& e) {
    message = e.what();
    return false;
  }
}

// Listens on 127.0.0.1 and forwards to Postgres. `delay` is slept after accept
// and before the upstream connect, so a serial open spaces the accepts out by
// about that long and a parallel open piles them up inside the sleep.
// `reject_after` resets that many connections and forwards the rest. -1 forwards
// every connection.
struct StartupProxy {
  std::string upstream_host;
  std::string upstream_port;
  std::chrono::milliseconds delay;
  int reject_after = -1;
  int listen_fd = -1;
  std::uint16_t port = 0;
  std::atomic<bool> stop{false};
  std::atomic<int> in_delay{0};
  std::atomic<int> max_in_delay{0};
  std::atomic<int> upstreams{0};
  std::atomic<int> opened_upstreams{0};  // how many reached Postgres, including ones already closed
  std::atomic<int> slot{0};
  std::mutex mu;
  std::vector<std::chrono::steady_clock::time_point> accepted;
  std::thread accept_thread;
  std::vector<std::thread> workers;

  StartupProxy(std::string host, std::string up_port, std::chrono::milliseconds delay, int reject_after = -1)
      : upstream_host(std::move(host)), upstream_port(std::move(up_port)), delay(delay), reject_after(reject_after) {
    listen_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    int on = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (listen_fd < 0 || ::bind(listen_fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 ||
        ::listen(listen_fd, 64) != 0) {
      std::perror("startup proxy");
      return;
    }
    socklen_t len = sizeof addr;
    ::getsockname(listen_fd, reinterpret_cast<sockaddr*>(&addr), &len);
    this->port = ntohs(addr.sin_port);
    // The accept thread keeps its own copy. The destructor closes `listen_fd`
    // while that thread may still be in select, and must not race on the member.
    int fd = listen_fd;
    accept_thread = std::thread([this, fd] { accept_loop(fd); });
  }

  ~StartupProxy() {
    stop.store(true);
    if (listen_fd >= 0) {
      ::shutdown(listen_fd, SHUT_RDWR);
      ::close(listen_fd);
      listen_fd = -1;
    }
    if (accept_thread.joinable()) accept_thread.join();
    for (auto& t : workers)
      if (t.joinable()) t.join();
  }

  StartupProxy(const StartupProxy&) = delete;
  StartupProxy& operator=(const StartupProxy&) = delete;

  void accept_loop(int fd) {
    while (!stop.load()) {
      fd_set fds;
      FD_ZERO(&fds);
      FD_SET(fd, &fds);
      timeval tv{0, 50'000};
      if (::select(fd + 1, &fds, nullptr, nullptr, &tv) <= 0) continue;
      if (stop.load()) break;
      int conn = ::accept(fd, nullptr, nullptr);
      if (conn < 0) continue;
      std::lock_guard lk(mu);
      workers.emplace_back([this, conn] { handle(conn); });
    }
  }

  void handle(int conn) {
    {
      std::lock_guard lk(mu);
      accepted.push_back(std::chrono::steady_clock::now());
    }
    int n = in_delay.fetch_add(1) + 1;
    int prev = max_in_delay.load();
    while (n > prev && !max_in_delay.compare_exchange_weak(prev, n)) {}
    std::this_thread::sleep_for(delay);
    in_delay.fetch_sub(1);

    // The first `reject_after` connections are forwarded. The rest are reset
    // so the pool sees a failure after some connections have opened.
    if (reject_after >= 0 && slot.fetch_add(1) >= reject_after) {
      linger lin{1, 0};
      ::setsockopt(conn, SOL_SOCKET, SO_LINGER, &lin, sizeof lin);
      ::close(conn);
      return;
    }
    int up = connect_upstream();
    if (up < 0) {
      ::close(conn);
      return;
    }
    opened_upstreams.fetch_add(1);
    upstreams.fetch_add(1);
    tunnel(conn, up);
    upstreams.fetch_sub(1);
  }

  int connect_upstream() {
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    addrinfo* res = nullptr;
    const char* port = upstream_port.empty() ? "5432" : upstream_port.c_str();
    if (::getaddrinfo(upstream_host.c_str(), port, &hints, &res) != 0) return -1;
    int fd = -1;
    for (auto* p = res; p; p = p->ai_next) {
      fd = ::socket(p->ai_family, p->ai_socktype | SOCK_CLOEXEC, p->ai_protocol);
      if (fd < 0) continue;
      if (::connect(fd, p->ai_addr, p->ai_addrlen) == 0) break;
      ::close(fd);
      fd = -1;
    }
    ::freeaddrinfo(res);
    return fd;
  }

  static void tunnel(int a, int b) {
    char buf[8192];
    while (true) {
      pollfd fds[2] = {{a, POLLIN, 0}, {b, POLLIN, 0}};
      int rc = ::poll(fds, 2, 200);
      if (rc < 0) {
        if (errno == EINTR) continue;
        break;
      }
      if (rc == 0) continue;
      auto pump = [&](int from, int to, short revents) -> bool {
        if (!(revents & (POLLIN | POLLHUP | POLLERR))) return true;
        ssize_t n = ::recv(from, buf, sizeof buf, 0);
        if (n <= 0) return false;
        for (ssize_t off = 0; off < n;) {
          ssize_t w = ::send(to, buf + off, static_cast<std::size_t>(n - off), MSG_NOSIGNAL);
          if (w <= 0) return false;
          off += w;
        }
        return true;
      };
      if (!pump(a, b, fds[0].revents) || !pump(b, a, fds[1].revents)) break;
    }
    ::shutdown(a, SHUT_RDWR);
    ::shutdown(b, SHUT_RDWR);
    ::close(a);
    ::close(b);
  }
};

// A bound port with nobody listening: connect() is refused, and the port cannot
// be taken by something else for the life of this object.
struct RefusedPort {
  int fd = -1;
  std::uint16_t port = 0;
  RefusedPort() {
    fd = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (fd < 0 || ::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
      if (fd >= 0) ::close(fd);
      fd = -1;
      return;
    }
    socklen_t len = sizeof addr;
    ::getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    port = ntohs(addr.sin_port);
  }
  ~RefusedPort() {
    if (fd >= 0) ::close(fd);
  }
  RefusedPort(const RefusedPort&) = delete;
  RefusedPort& operator=(const RefusedPort&) = delete;
};

static int run();
int main() {
  try {
    return run();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "uncaught: %s\n", e.what());
    return 1;
  }
}

static int run() {
  const char* url = std::getenv("CROCKET_TEST_DATABASE_URL");
  if (!url || !*url) {
    std::fprintf(stderr, "CROCKET_TEST_DATABASE_URL is not set: skipping\n");
    return 77;
  }
  db::Pool pool({.url = url, .pool_size = 2});
  auto d = pool.handle();
  d.exec("drop table if exists heroes, hero_teams, justice_league");
  d.exec("create table heroes (id bigserial primary key, name text not null unique, alias text not null, mentor text)");
  d.exec("create table justice_league (id bigserial primary key, name text not null, power int not null)");

  section("insert, find, update, erase");
  Hero flash{.name = "Barry Allen", .alias = "The Flash"};
  auto stored = d.insert(flash);
  CHECK(flash.id > 0);
  CHECK(stored.id == flash.id);
  Hero chosen{.id = 777'777, .name = "Jesse Quick", .alias = "Quick"};
  auto placed = d.insert(chosen);  // id is never sent: the database chooses
  CHECK(placed.id != 777'777 && chosen.id == placed.id);
  auto got = d.find<Hero>(flash.id);
  CHECK(got && got->name == "Barry Allen" && got->alias == "The Flash" && !got->mentor);
  CHECK(!d.find<Hero>(999'999));
  flash.alias = "Flash";
  CHECK(d.update(flash));
  CHECK(d.find<Hero>(flash.id)->alias == "Flash");
  Hero ghost{.id = 999'999, .name = "x", .alias = "y"};
  CHECK(!d.update(ghost));

  for (auto [n, a] : {std::pair{"Dick Grayson", "Robin"}, {"Jason Todd", "Robin II"}, {"Tim Drake", "Robin III"},
                      {"Damian Wayne", "Robin IV"}})
    d.insert(Hero{.name = n, .alias = a, .mentor = "Bruce Wayne"});
  auto wally = d.insert(Hero{.name = "Wally West", .alias = "Kid Flash", .mentor = "Barry Allen"});

  section("where");
  std::vector<Hero> robins = d.where(&Hero::mentor, "Bruce Wayne");
  CHECK(robins.size() == 4);
  auto first = d.where(&Hero::alias, db::like("Robin%")).order_by(&Hero::id).limit(1).first();
  CHECK(first && first->name == "Dick Grayson");
  auto last = d.where(&Hero::alias, db::like("Robin%")).order_by(&Hero::id, db::desc).first();
  CHECK(last && last->name == "Damian Wayne");
  CHECK(d.where(&Hero::mentor, std::nullopt).count() == 2);  // Barry and Jesse
  CHECK(d.where(&Hero::name, db::in({"Tim Drake", "Jason Todd"})).count() == 2);
  // Quotes, backslashes, commas and braces survive the array literal; ids work as numbers.
  auto odd = d.insert(Hero{.name = R"(Jean-Paul "Az" Valley, {\})", .alias = "Azrael", .mentor = "Bruce Wayne"});
  CHECK(d.where(&Hero::name, db::in({std::string(R"(Jean-Paul "Az" Valley, {\})"), std::string("Nobody")})).count() == 1);
  CHECK(d.where(&Hero::id, db::in({odd.id, wally.id})).count() == 2);
  CHECK(d.erase<Hero>(odd.id));
  CHECK(d.where(&Hero::id, db::gt(wally.id)).count() == 0);
  CHECK(d.where(&Hero::id, db::ge(wally.id)).count() == 1);
  CHECK(d.where(&Hero::mentor, "Bruce Wayne").where(&Hero::alias, db::ne("Robin")).count() == 3);
  int n = 0;
  for (auto& h : d.all<Hero>().order_by(&Hero::name).limit(2).offset(1)) n += h.id > 0;
  CHECK(n == 2);
  std::string mentor = "Barry Allen";  // a temporary's text is copied into the query
  auto q = d.where(&Hero::mentor, std::string(mentor));
  CHECK(q.all().size() == 1);

  section("erase, raw SQL, conflicts");
  CHECK(d.erase<Hero>(wally.id));
  CHECK(!d.erase<Hero>(wally.id));
  auto rows = d.sql<Hero>("select id, name, alias, mentor from heroes where name like $1 order by id", "%Wayne");
  CHECK(rows.size() == 1 && rows[0].name == "Damian Wayne" && rows[0].mentor == "Bruce Wayne");
  CHECK(d.exec("update heroes set alias = $1 where id = $2", "The Flash", flash.id).affected_rows() == 1);
  try {
    d.insert(Hero{.name = "Barry Allen", .alias = "dup"});
    CHECK(false);
  } catch (const ApiError& e) {
    CHECK(e.status == 409 && e.code == "db.conflict");
  }
  CHECK(d.find<Hero>(flash.id)->alias == "The Flash");  // the connection is fine after an error

  section("table_name override");
  auto sk = d.insert(Sidekick{.name = "Krypto", .power = 9000});
  CHECK(d.find<Sidekick>(sk.id)->power == 9000);

  section("Db& in handlers: log line, metrics, readyz");
  std::mutex mu;
  std::vector<std::string> lines;
  Config cfg;
  cfg.log.sink = [&](std::string_view l) {
    std::lock_guard lk(mu);
    lines.emplace_back(l);
  };
  Metrics metrics;
  auto app = build(cfg);
  app.manage(std::move(pool)).attach(Logger{}).attach(metrics).mount("/", reflect_routes<^^api>());
  LocalClient client(app);
  auto r = client.get(std::format("/heroes/{}", flash.id)).dispatch();
  CHECK(r.status == 200 && contains(r.body, "Barry Allen"));
  CHECK(client.get("/heroes/424242").dispatch().status == 404);
  auto c = client.post("/heroes").json(R"({"id":0,"name":"Bart Allen","alias":"Impulse","mentor":"Barry Allen"})").dispatch();
  CHECK(c.status == 201 && contains(c.body, "Impulse"));
  // No id in the body: it reads as 0, and the database assigns one.
  auto noid = client.post("/heroes").json(R"({"name":"Jay Garrick","alias":"The Flash"})").dispatch();
  CHECK(noid.status == 201 && contains(noid.body, "Jay Garrick") && !contains(noid.body, R"("id":0)"));
  // A client-supplied id is ignored on insert.
  auto forced = client.post("/heroes").json(R"({"id":4242,"name":"Max Mercury","alias":"Max"})").dispatch();
  CHECK(forced.status == 201 && !contains(forced.body, R"("id":4242)"));
  CHECK(client.get("/heroes/4242").dispatch().status == 404);
  auto dup = client.post("/heroes").json(R"({"id":0,"name":"Bart Allen","alias":"Impulse","mentor":null})").dispatch();
  CHECK(dup.status == 409);
  auto rb = client.get("/robins").dispatch();
  CHECK(rb.status == 200 && contains(rb.body, "Dick Grayson") && contains(rb.body, "Damian Wayne"));
  CHECK(client.get("/readyz").dispatch().status == 200);
  bool logged = false;
  {
    std::lock_guard lk(mu);
    for (auto& l : lines)
      if (contains(l, R"("route":"/heroes/{id}")") && contains(l, R"("db_ms":)") && contains(l, R"("db_wait_ms":)") &&
          contains(l, R"("db_queries":1)"))
        logged = true;
    if (!logged)
      for (auto& l : lines) std::fprintf(stderr, "    %s\n", l.c_str());
  }
  CHECK(logged);
  auto m = client.get("/metrics").dispatch().body;
  CHECK(contains(m, R"(crocket_db_seconds_count{table="heroes",op="find"})"));
  CHECK(contains(m, R"(crocket_db_seconds_bucket{table="heroes",op="where",le="+Inf"})"));
  // The handle `d` from before still holds one of the two connections.
  CHECK(contains(m, R"(crocket_db_pool_connections{state="idle"} 1)"));
  CHECK(contains(m, R"(crocket_db_pool_connections{state="in_use"} 1)"));
  CHECK(contains(m, "crocket_db_pool_size 2\n"));
  CHECK(contains(m, "# TYPE crocket_db_pool_wait_seconds histogram\n"));
  CHECK(!contains(m, "crocket_db_pool_wait_seconds_count 0\n"));  // every query above checked one out
  // One of two connections in use and the pod is idle: dependency pressure is the
  // pool's share, and crocket_saturation stays 0 so an autoscaler does not add pods.
  CHECK(contains(m, "crocket_dependency_saturation 0.5000\n"));
  CHECK(contains(m, "crocket_pod_saturation 0.0000\n"));
  CHECK(contains(m, "crocket_saturation 0.0000\n"));

  section("full pool: dependency saturation, no pod scale-up");
  {
    auto* managed = app.core().state.get<db::Pool>();
    CHECK(managed != nullptr);
    if (managed) {
      auto held = managed->handle();  // checked out at the first query; `d` still holds the other
      CHECK(held.exec("select 1").size() == 1);
      auto full = client.get("/metrics").dispatch().body;
      CHECK(contains(full, R"(crocket_db_pool_connections{state="in_use"} 2)"));
      CHECK(contains(full, "crocket_dependency_saturation 1.0000\n"));
      CHECK(contains(full, "crocket_pod_saturation 0.0000\n"));
      CHECK(contains(full, "crocket_saturation 0.0000\n"));
    }
  }

  section("statement deadline saturates the dependency while the pool has room");
  d.exec("set statement_timeout = '50ms'");
  bool canceled = false;
  try {
    d.exec("select pg_sleep(2)");
    CHECK(false);
  } catch (const pqxx::sql_error& e) {
    canceled = std::string_view(e.sqlstate()) == "57014";
  }
  CHECK(canceled);
  d.exec("set statement_timeout = 0");
  auto after = client.get("/metrics").dispatch().body;
  // Still one of two connections (`d`). The deadline, not the pool, is what hits 1.
  CHECK(contains(after, R"(crocket_db_pool_connections{state="in_use"} 1)"));
  CHECK(contains(after, "crocket_dependency_saturation 1.0000\n"));
  CHECK(contains(after, "crocket_pod_saturation 0.0000\n"));
  CHECK(contains(after, "crocket_saturation 0.0000\n"));

  DbUrl base = parse_db_url(url);
  CHECK(!base.host.empty());
  auto backends_now = [&] { return own_backends(d); };
  auto backends_before = backends_now();

  section("startup: connections open in parallel");
  {
    constexpr int kPool = 8;
    constexpr auto kDelay = std::chrono::milliseconds(400);
    StartupProxy proxy(base.host, base.port, kDelay);
    CHECK(proxy.port != 0);
    DbUrl via = base;
    via.host = "127.0.0.1";
    via.port = std::to_string(proxy.port);
    auto t0 = Clock::now();
    db::Pool pool({.url = format_db_url(via), .pool_size = static_cast<unsigned>(kPool)});
    auto elapsed = Clock::now() - t0;
    CHECK(pool.size() == static_cast<std::size_t>(kPool));
    CHECK(pool.available() == static_cast<std::size_t>(kPool));
    CHECK(pool.ready());
    auto h = pool.handle();
    CHECK(h.exec("select 1").size() == 1);
    CHECK(pool.available() == static_cast<std::size_t>(kPool - 1));
    std::vector<std::chrono::steady_clock::time_point> times;
    {
      std::lock_guard lk(proxy.mu);
      times = proxy.accepted;
    }
    CHECK(static_cast<int>(times.size()) == kPool);
    if (times.size() >= 2) {
      auto [lo, hi] = std::minmax_element(times.begin(), times.end());
      auto span = std::chrono::duration_cast<std::chrono::milliseconds>(*hi - *lo);
      // A serial open would space the accepts about kDelay apart (span >= 7*kDelay).
      std::fprintf(stderr, "    parallel open: %lld ms, accept span %lld ms, overlapped %d\n",
                   static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()),
                   static_cast<long long>(span.count()), proxy.max_in_delay.load());
      CHECK(span < kDelay);
      CHECK(proxy.max_in_delay.load() >= 4);
    }
    // Eight serial delays would be about 3.2s. One delay, plus the handshakes, stays under 2s.
    CHECK(elapsed >= kDelay / 2);
    CHECK(elapsed < std::chrono::milliseconds(2000));
  }
  CHECK(wait_until([&] { return backends_now() == backends_before; }));

  section("startup: bad credentials fail fast");
  {
    int threads = count_threads();
    int fds = count_fds();
    DbUrl bad = base;
    bad.password = "not-the-password";
    auto t0 = Clock::now();
    std::string msg;
    CHECK(startup_fails(format_db_url(bad), 8, msg));
    auto elapsed = Clock::now() - t0;
    std::fprintf(stderr, "    %s\n", msg.c_str());
    CHECK(contains(msg, "password authentication failed"));
    CHECK(elapsed < std::chrono::seconds(5));
    check_threads(threads);
    CHECK(count_fds() == fds);
    CHECK(wait_until([&] { return backends_now() == backends_before; }));
  }

  section("startup: unreachable database fails fast");
  {
    int threads = count_threads();
    int fds = count_fds();
    {
      RefusedPort closed;
      CHECK(closed.port != 0);
      DbUrl down = base;
      down.host = "127.0.0.1";
      down.port = std::to_string(closed.port);
      if (down.query.empty()) down.query = "?connect_timeout=3";
      else down.query += "&connect_timeout=3";
      auto t0 = Clock::now();
      std::string msg;
      CHECK(startup_fails(format_db_url(down), 8, msg));
      auto elapsed = Clock::now() - t0;
      std::fprintf(stderr, "    %s\n", msg.c_str());
      CHECK(contains(msg, "Connection refused"));
      CHECK(elapsed < std::chrono::seconds(5));
    }
    check_threads(threads);
    CHECK(count_fds() == fds);
  }

  section("startup: partial failure closes what opened");
  {
    int threads = count_threads();
    int fds = count_fds();
    {
      StartupProxy proxy(base.host, base.port, std::chrono::milliseconds(0), 2);
      CHECK(proxy.port != 0);
      DbUrl via = base;
      via.host = "127.0.0.1";
      via.port = std::to_string(proxy.port);
      auto t0 = Clock::now();
      std::string msg;
      CHECK(startup_fails(format_db_url(via), 8, msg));
      auto elapsed = Clock::now() - t0;
      std::fprintf(stderr, "    %s\n", msg.c_str());
      CHECK(contains(msg, "server closed the connection unexpectedly"));
      CHECK(elapsed < std::chrono::seconds(5));
      // Two connections reached Postgres. The throw must have closed them.
      CHECK(proxy.opened_upstreams.load() == 2);
      CHECK(wait_until([&] { return proxy.upstreams.load() == 0; }));
      CHECK(wait_until([&] { return backends_now() == backends_before; }));
    }
    check_threads(threads);
    CHECK(count_fds() == fds);
  }

  section("startup: pool wait is unchanged");
  {
    db::Pool slow({.url = url, .pool_size = 1, .pool_wait = std::chrono::milliseconds(300)});
    auto hold = slow.handle();
    CHECK(hold.exec("select 1").size() == 1);
    auto t0 = Clock::now();
    bool busy = false;
    try {
      auto other = slow.handle();
      other.exec("select 1");
    } catch (const ApiError& e) {
      busy = e.status == 503 && e.code == "db.busy";
    }
    auto elapsed = Clock::now() - t0;
    CHECK(busy);
    CHECK(elapsed >= std::chrono::milliseconds(200));
    CHECK(elapsed < std::chrono::seconds(2));
  }

  std::fprintf(stderr, "%d/%d checks passed\n", g_checks - g_failures, g_checks);
  return g_failures ? 1 : 0;
}
