// The acceptance criteria of docs/DESIGN.md, run in-process through LocalClient
// (same pipeline as the network engine, no sockets). Items 5 and 7 live in
// tests/compile_fail and tests/tls_h2.sh.

#include <future>
#include <crocket/crocket.hpp>

#include <atomic>
#include <cstdlib>
#include <cstdio>
#include <format>
#include <mutex>
#include <stdexcept>
#include <string>
#include <ranges>
#include <thread>
#include <algorithm>
#include <functional>

using namespace crocket;

// ---- tiny harness --------------------------------------------------------------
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
static void section(const char* name) { std::fprintf(stderr, "[%s]\n", name); }

// ---- application under test ------------------------------------------------------

struct NewUser {
  std::string email;
  std::optional<std::string> name;
};
struct User {
  std::uint64_t id;
  std::string email;
  std::string owner;
};

/// Stand-in for a database handle. Thread-safe by construction.
struct Db {
  std::atomic<std::uint64_t> next_id{1};
  bool healthy = true;
  Db() = default;
  Db(Db&& o) noexcept : next_id(o.next_id.load()), healthy(o.healthy) {}
  [[nodiscard]] bool ready() const { return healthy; }
};

std::atomic<int> g_hello_calls{0};
std::atomic<int> g_create_calls{0};

struct Target {
  std::string to;
};

namespace api {

[[= http::get("/hello/{name}/{age}")]]
auto hello(std::string_view name, std::uint8_t age) -> std::string {
  ++g_hello_calls;
  return std::format("Hello, {} year old named {}!", age, name);
}

[[= http::get("/scale/{f}")]]
auto scale(double f) -> std::string { return std::format("{}", f * 2); }

[[= http::post("/users")]]
auto create(Json<NewUser> body, Auth<> auth, State<Db> db) -> Result<Created<User>, ApiError> {
  ++g_create_calls;
  if (body->email.find('@') == std::string::npos)
    return std::unexpected(ApiError::unprocessable("user.email", "email must contain '@'"));
  User u{db->next_id++, body->email, auth.subject};
  return Created<User>{u, "/users/" + std::to_string(u.id)};
}

[[= http::get("/me")]]
auto me(Auth<> auth) -> Json<User> {
  return Json<User>{{0, auth.subject + "@example.com", auth.subject}};
}

auto helper(int x) -> int { return x + 1; }  // no annotation: not a route

// Ranked forwarding: numeric ids first, then slugs.
[[= http::get("/items/{id}", {.rank = 1})]]
auto item_by_id(std::uint32_t id) -> std::string { return "id:" + std::to_string(id); }

[[= http::get("/items/{slug}", {.rank = 2})]]
auto item_by_slug(std::string slug) -> std::string { return "slug:" + slug; }

// Literal segment beats capture regardless of declaration order.
[[= http::get("/items/special")]]
auto item_special() -> std::string { return "special"; }

[[= http::get("/maybe/{n}")]]
auto maybe(int n) -> std::optional<Json<int>> {
  if (n < 0) return std::nullopt;
  return Json<int>{n * 2};
}

[[= http::get("/redirect")]]  // a Location built from untrusted input
auto redirect(Query<Target> q, Response& rs) -> void {
  rs.status = 302;
  rs.headers.set("location", q->to);
}

[[= http::get("/boom")]]
auto boom() -> std::string { throw std::runtime_error("secret database password in what()"); }

struct Plan {
  std::string name;
  std::string api_token;
  int seats;
};

[[= http::get("/logs")]]
auto logs() -> std::string {
  log::debug("not at level info {x}", 1);
  log::info("created user {user_id} on plan {plan}", 42, std::string("pro"));
  log::warn("login for {user} with {password}", std::string_view("ada"), "hunter2");
  log::error("plan {details} and {{braces}}", Plan{"pro", "abc123", 5});
  return "ok";
}

[[= http::get("/logs/thread")]]
auto logs_thread() -> std::string {
  auto ctx = log::context();
  std::thread([ctx] {
    log::Scope scope{ctx};
    log::info("from a thread the handler started {n}", 1);
  }).join();
  return "ok";
}

[[= http::get("/logs/burst")]]
auto logs_burst() -> std::string {
  for (int i = 0; i < 50; ++i) log::info("line {i}", i);
  return "ok";
}

[[= http::get("/doc")]]
auto doc() -> Cacheable<std::string> {
  using namespace std::chrono;
  return {"0123456789", {.last_modified = sys_days(2026y / January / 2) + 3h, .ranges = true}};
}

[[= http::get("/doc.json")]]
auto doc_json() -> Cacheable<std::vector<int>> { return Cacheable{std::vector{1, 2, 3}, {.ranges = true}}; }

[[= http::get("/framed")]]
auto framed(Response& rs) -> std::string {
  rs.headers.set("x-frame-options", "SAMEORIGIN");
  return "embeddable";
}

[[= http::get("/whoami")]]
auto whoami(Client client) -> std::string { return client.addr + " " + std::string(client.scheme); }

[[= http::del("/users/{id}")]]
auto remove(std::uint64_t id, Auth<> auth) -> Result<void> {
  if (!auth.has_scope("admin")) return std::unexpected(ApiError::forbidden("auth.scope", "admin scope required"));
  (void)id;
  return {};
}

struct Page {
  int page = 1;
  std::optional<std::string> q;
};
[[= http::get("/search")]]
auto search(Query<Page> p) -> std::string { return std::format("page={} q={}", p->page, p->q.value_or("-")); }

[[= http::get("/headers")]]
auto headers(Header<"x-tenant"> tenant, Header<"X-Retry", std::optional<int>> retry) -> std::string {
  return std::format("tenant={} retry={}", *tenant, retry->value_or(-1));
}

[[= http::get("/async/{n}")]]
auto async_double(int n) -> Task<std::string> {
  auto inner = [](int x) -> Task<int> { co_return x * 2; };
  int v = co_await inner(n);
  co_return std::to_string(v);
}

[[= http::get("/raw")]]
auto raw(const Request& rq, Response& rs) -> void {
  rs.status = 299;
  rs.body = std::string(rq.handler);
}

[[= http::get("/deadline")]]
auto remaining(Deadline d, RequestId id) -> std::string {
  return std::format("{} {}", d.expired() ? "expired" : "ok", id.value.size());
}

}  // namespace api

namespace other {
[[= http::get("/needs-db")]]
auto needs_db(State<Db> db) -> std::string { return std::to_string(db->next_id.load()); }
}  // namespace other

// Controller: non-static members run on the managed instance.
class Greeter {
 public:
  explicit Greeter(std::string greeting) : greeting_(std::move(greeting)) {}

  [[= http::get("/greet/{who}")]]
  auto greet(std::string_view who) const -> std::string { return greeting_ + ", " + std::string(who); }

  [[= http::get("/version")]]
  static auto version() -> std::string { return "1"; }

 private:
  std::string greeting_;
};

namespace dup {
[[= http::get("/x/{a}")]]
auto a(int a) -> std::string { return std::to_string(a); }
[[= http::get("/x/{b}")]]
auto b(int b) -> std::string { return std::to_string(b); }
}  // namespace dup

// ---- helpers -------------------------------------------------------------------

Authenticator test_auth() {
  return Authenticator{[](std::string_view token) -> std::expected<Auth<>, ApiError> {
    if (token == "alice") return Auth<>{"alice", {}};
    if (token == "root") return Auth<>{"root", {"admin"}};
    if (token == "old") return std::unexpected(ApiError::unauthorized("auth.expired", "token expired"));
    return std::unexpected(ApiError::unauthorized("auth.invalid", "unknown token"));
  }};
}

struct LogCapture {
  std::shared_ptr<std::mutex> mu = std::make_shared<std::mutex>();
  std::shared_ptr<std::vector<std::string>> lines = std::make_shared<std::vector<std::string>>();
  std::function<void(std::string_view)> sink() {
    return [mu = mu, lines = lines](std::string_view l) {
      std::lock_guard lk(*mu);
      lines->emplace_back(l);
    };
  }
  std::vector<std::string> all() const {
    std::lock_guard lk(*mu);
    return *lines;
  }
  std::string last() const {
    std::lock_guard lk(*mu);
    return lines->empty() ? "" : lines->back();
  }
};

// ---- [[= json::from_path]]: one struct for create and update ---------------------
struct Widget {
  [[= json::from_path]] std::optional<std::uint64_t> id;
  std::string name;
  int size = 1;
};
struct Tag {
  [[= json::from_path]] std::optional<std::string> slug;
  std::string label;
};

namespace resources {
[[= http::post("/widgets")]]
auto create(Json<Widget> w) -> Created<Json<Widget>> {
  w->id = 100;  // server-assigned
  return {Json<Widget>{*w}, "/widgets/100"};
}
[[= http::put("/widgets/{id}")]]
auto replace(std::uint64_t id, Json<Widget> w) -> Json<Widget> {
  (void)id;
  return Json<Widget>{*w};
}
[[= http::patch("/widgets/{id}")]]
auto patch(std::uint64_t id, Json<Widget> w) -> Json<Widget> {
  (void)id;
  return Json<Widget>{*w};
}
[[= http::put("/by-name/{id}")]]  // capture typed as text; the body field needs a number
auto by_name(std::string_view id, Json<Widget> w) -> Json<Widget> {
  (void)id;
  return Json<Widget>{*w};
}
[[= http::put("/tags/{slug}")]]
auto put_tag(std::string_view slug, Json<Tag> t) -> Json<Tag> {
  (void)slug;
  return Json<Tag>{*t};
}
[[= http::post("/widgets/bulk")]]  // arrays: only a top-level struct is checked
auto bulk(Json<std::vector<Widget>> ws) -> std::string { return std::to_string(ws->size()); }
}  // namespace resources

bool contains(std::string_view hay, std::string_view needle) { return hay.find(needle) != std::string_view::npos; }

Crocket make_app(LogCapture& log, Metrics* metrics_out = nullptr, Config cfg = Config{.debug_routes = true}) {
  if (!cfg.log.sink) cfg.log.sink = log.sink();
  Crocket app{std::move(cfg)};
  app.manage(Db{}).manage(test_auth()).manage(Greeter{"Hi"}).attach(Logger{});
  if (metrics_out) app.attach(*metrics_out);
  app.attach(Cors::allow_origins({"https://ok.example"}))
      .mount("/", reflect_routes<^^api>())
      .mount("/c", reflect_routes<^^Greeter>());
  return app;
}

// ---- tests -----------------------------------------------------------------------

int main() {
  LogCapture log;
  Metrics metrics;
  Crocket app = make_app(log, &metrics);
  LocalClient client(app);

  section("1. hello(name, uint8_t age)");
  {
    auto r = client.get("/hello/Rocketeer/42").dispatch();
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.body, std::string("Hello, 42 year old named Rocketeer!"));
    CHECK(contains(*r.headers.get("content-type"), "text/plain"));
    int before = g_hello_calls;
    for (auto bad : {"/hello/Bob/old", "/hello/Bob/256", "/hello/Bob/-1", "/hello/Bob/4x"}) {
      auto e = client.get(bad).dispatch();
      CHECK_EQ(e.status, 404);
      CHECK_EQ(e.error_code, std::string_view("path.invalid"));
    }
    CHECK_EQ(g_hello_calls.load(), before);  // function did not run
    auto pct = client.get("/hello/Ada%20L/36").dispatch();
    CHECK_EQ(pct.body, std::string("Hello, 36 year old named Ada L!"));
  }

  section("2. create(Json<NewUser>, Auth<>, State<Db>)");
  {
    int before = g_create_calls;
    auto missing_body = client.post("/users").bearer("alice").dispatch();
    CHECK_EQ(missing_body.status, 422);
    CHECK_EQ(missing_body.error_code, std::string_view("json.invalid"));
    auto bad_json = client.post("/users").bearer("alice").json(R"({"email": )").dispatch();
    CHECK_EQ(bad_json.status, 422);
    CHECK(contains(bad_json.body, "malformed JSON"));
    auto wrong_shape = client.post("/users").bearer("alice").json(R"({"email": 7})").dispatch();
    CHECK_EQ(wrong_shape.status, 422);
    CHECK(contains(wrong_shape.body, "field '/email': expected string, got number"));
    CHECK(contains(wrong_shape.body, R"("errors":[{"pointer":"/email","detail":"expected string, got number"}])"));
    // RFC 9457 problem details.
    CHECK_EQ(*wrong_shape.headers.get("content-type"), std::string_view("application/problem+json"));
    CHECK(contains(wrong_shape.body, R"({"title":"Unprocessable Content","status":422,"detail":)"));
    CHECK(contains(wrong_shape.body, R"("code":"json.invalid")"));
    auto no_auth = client.post("/users").json(R"({"email":"a@b.c"})").dispatch();
    CHECK_EQ(no_auth.status, 401);
    CHECK_EQ(no_auth.error_code, std::string_view("auth.missing"));
    CHECK(no_auth.headers.contains("www-authenticate"));
    auto expired = client.post("/users").bearer("old").json(R"({"email":"a@b.c"})").dispatch();
    CHECK_EQ(expired.status, 401);
    CHECK_EQ(expired.error_code, std::string_view("auth.expired"));
    auto wrong_ct = client.post("/users").bearer("alice").header("content-type", "text/plain").body("x").dispatch();
    CHECK_EQ(wrong_ct.status, 415);
    CHECK_EQ(g_create_calls.load(), before);  // none of the above reached the handler

    auto ok = client.post("/users").bearer("alice").json(R"({"email":"a@b.c"})").dispatch();
    CHECK_EQ(ok.status, 201);
    CHECK_EQ(ok.body, std::string(R"({"id":1,"email":"a@b.c","owner":"alice"})"));
    CHECK_EQ(*ok.headers.get("location"), std::string_view("/users/1"));
    auto domain_err = client.post("/users").bearer("alice").json(R"({"email":"nope"})").dispatch();
    CHECK_EQ(domain_err.status, 422);
    CHECK_EQ(domain_err.error_code, std::string_view("user.email"));
  }

  section("3. me(Auth<>): no body extractor");
  {
    auto r = client.get("/me").bearer("alice").body("ignored body").dispatch();
    CHECK_EQ(r.status, 200);
    CHECK_EQ(r.body, std::string(R"({"id":0,"email":"alice@example.com","owner":"alice"})"));
    CHECK_EQ(*r.headers.get("content-type"), std::string_view("application/json"));
    CHECK_EQ(client.get("/me").dispatch().status, 401);
  }

  section("4. helper is not a route");
  {
    CHECK_EQ(api::helper(1), 2);
    CHECK_EQ(client.get("/helper").dispatch().status, 404);
    bool found = false;
    for (auto& r : app.routes()) found = found || contains(r.handler, "helper");
    CHECK(!found);
  }

  section("6. missing .manage(Db) fails ignite");
  {
    Crocket bare;
    bare.mount("/", reflect_routes<^^other>());
    auto ig = bare.ignite();
    CHECK(!ig.has_value());
    if (!ig) {
      CHECK(contains(ig.error().message(), "State<Db>"));
      CHECK(contains(ig.error().message(), "other::needs_db"));
    }
    Crocket fixed;
    fixed.manage(Db{}).mount("/", reflect_routes<^^other>());
    CHECK(fixed.ignite().has_value());
    // Auth<> needs a managed Authenticator, checked the same way.
    Crocket no_auth;
    no_auth.manage(Db{}).manage(Greeter{"x"}).mount("/", reflect_routes<^^api>());
    auto ig2 = no_auth.ignite();
    CHECK(!ig2 && contains(ig2.error().message(), "State<crocket::Authenticator>"));
  }

  section("ignite: conflicting verb+path");
  {
    Crocket conflict;
    conflict.mount("/", reflect_routes<^^dup>());
    auto ig = conflict.ignite();
    CHECK(!ig && contains(ig.error().message(), "route conflict"));
    Crocket twice;
    twice.mount("/", reflect_routes<^^other>()).mount("/", reflect_routes<^^other>()).manage(Db{});
    CHECK(!twice.ignite());
  }

  section("routing: rank, forwarding, specificity, 405, HEAD");
  {
    CHECK_EQ(client.get("/items/7").dispatch().body, std::string("id:7"));
    CHECK_EQ(client.get("/items/widget").dispatch().body, std::string("slug:widget"));
    CHECK_EQ(client.get("/items/special").dispatch().body, std::string("special"));
    auto m = client.put("/items/7").dispatch();
    CHECK_EQ(m.status, 405);
    CHECK(contains(*m.headers.get("allow"), "GET"));
    auto h = client.head("/hello/a/1").dispatch();
    CHECK_EQ(h.status, 200);
    CHECK_EQ(client.get("/hello/a/1/extra").dispatch().status, 404);
  }

  section("responders: optional, expected<void>, async, raw, controller");
  {
    CHECK_EQ(client.get("/maybe/21").dispatch().body, std::string("42"));
    auto none = client.get("/maybe/-1").dispatch();
    CHECK_EQ(none.status, 404);
    CHECK_EQ(none.error_code, std::string_view("not_found"));
    CHECK_EQ(client.del("/users/3").bearer("alice").dispatch().status, 403);
    CHECK_EQ(client.del("/users/3").bearer("root").dispatch().status, 204);
    CHECK_EQ(client.get("/async/21").dispatch().body, std::string("42"));
    auto raw = client.get("/raw").dispatch();
    CHECK_EQ(raw.status, 299);
    CHECK_EQ(raw.body, std::string("api::raw"));
    CHECK_EQ(client.get("/c/greet/Sean").dispatch().body, std::string("Hi, Sean"));
    CHECK_EQ(client.get("/c/version").dispatch().body, std::string("1"));
    CHECK(contains(client.get("/deadline").dispatch().body, "ok 32"));
  }

  section("query extractor");
  {
    CHECK_EQ(client.get("/search?q=red+shoes&page=3").dispatch().body, std::string("page=3 q=red shoes"));
    CHECK_EQ(client.get("/search").dispatch().body, std::string("page=1 q=-"));
    auto bad = client.get("/search?page=two").dispatch();
    CHECK_EQ(bad.status, 422);
    CHECK_EQ(bad.error_code, std::string_view("query.invalid"));
  }

  section("header extractor");
  {
    CHECK_EQ(client.get("/headers").header("X-Tenant", "acme").dispatch().body, std::string("tenant=acme retry=-1"));
    CHECK_EQ(client.get("/headers").header("x-tenant", "acme").header("x-retry", "3").dispatch().body,
             std::string("tenant=acme retry=3"));
    auto missing = client.get("/headers").dispatch();
    CHECK_EQ(missing.status, 400);
    CHECK_EQ(missing.error_code, std::string_view("header.missing"));
    CHECK(contains(missing.body, "x-tenant"));
    auto bad = client.get("/headers").header("x-tenant", "acme").header("x-retry", "soon").dispatch();
    CHECK_EQ(bad.status, 400);
    CHECK_EQ(bad.error_code, std::string_view("header.invalid"));
  }

  section("errors: uncaught exception never leaks what()");
  {
    auto r = client.get("/boom").dispatch();
    CHECK_EQ(r.status, 500);
    CHECK_EQ(r.error_code, std::string_view("internal"));
    CHECK(!contains(r.body, "secret"));
    CHECK(contains(r.body, R"("code":"internal")"));
    CHECK(contains(log.last(), "secret database password"));  // detail goes to logs only
    CHECK(contains(log.last(), R"("route":"/boom")"));
  }

  section("request ids");
  {
    auto given = client.get("/hello/a/1").header("X-Request-Id", "trace-abc.123").dispatch();
    CHECK_EQ(*given.headers.get("x-request-id"), std::string_view("trace-abc.123"));
    auto bogus = client.get("/nope").header("X-Request-Id", "has spaces!").dispatch();
    auto id = *bogus.headers.get("x-request-id");
    CHECK_EQ(id.size(), std::size_t(32));
    CHECK(contains(bogus.body, std::string(id)));  // error body carries the id
    CHECK(contains(log.last(), std::string(id)));  // and so does the log line
  }

  section("completion log line");
  {
    (void)client.get("/hello/Ada/36").dispatch();
    auto line = log.last();
    for (auto key : {R"("method":"GET")", R"("route":"/hello/{name}/{age}")", R"("status":200)",
                     R"("code":"")", R"("duration_ms":)", R"("bytes_in":0)", R"("bytes_out":29)",
                     R"("request_id":")", R"("msg":"request")"})
      CHECK(contains(line, key));
    CHECK(!contains(line, "Ada"));  // route template, not the raw path
  }

  section("health, readiness, __routes");
  {
    CHECK_EQ(client.get("/healthz").dispatch().status, 200);
    auto ready = client.get("/readyz").dispatch();
    CHECK_EQ(ready.status, 200);
    CHECK(contains(ready.body, R"("Db":"ok")"));
    app.core().state.get<Db>()->healthy = false;
    auto not_ready = client.get("/readyz").dispatch();
    CHECK_EQ(not_ready.status, 503);
    CHECK(contains(not_ready.body, R"("Db":"fail")"));
    app.core().state.get<Db>()->healthy = true;
    auto routes = client.get("/__routes").dispatch();
    CHECK(contains(routes.body, R"("handler":"api::create")"));
    CHECK(contains(routes.body, R"({"name":"body","source":"json")"));
    CHECK(contains(routes.body, R"("rank":2)"));
    Crocket prod;
    LocalClient pc(prod);
    CHECK_EQ(pc.get("/__routes").dispatch().status, 404);  // debug-only
  }

  section("CORS fairing");
  {
    auto pre = client.options("/users")
                   .header("origin", "https://ok.example")
                   .header("access-control-request-method", "POST")
                   .header("access-control-request-headers", "Content-Type, Authorization")
                   .dispatch();
    CHECK_EQ(pre.status, 204);
    CHECK_EQ(*pre.headers.get("access-control-allow-origin"), std::string_view("https://ok.example"));
    auto denied = client.options("/users")
                      .header("origin", "https://evil.example")
                      .header("access-control-request-method", "POST")
                      .dispatch();
    CHECK_EQ(denied.status, 403);
    CHECK_EQ(denied.error_code, std::string_view("cors.denied"));
    auto simple = client.get("/hello/a/1").header("origin", "https://ok.example").dispatch();
    CHECK(simple.headers.contains("access-control-allow-origin"));
    auto foreign = client.get("/hello/a/1").header("origin", "https://evil.example").dispatch();
    CHECK(!foreign.headers.contains("access-control-allow-origin"));

    Crocket deny_app;
    deny_app.attach(Cors::deny()).mount("/", reflect_routes<^^other>()).manage(Db{});
    LocalClient dc(deny_app);
    auto d = dc.options("/needs-db").header("origin", "https://ok.example").header("access-control-request-method", "GET").dispatch();
    CHECK_EQ(d.status, 403);
  }

  section("metrics labeled by route template");
  {
    auto m = client.get("/metrics").dispatch();
    CHECK_EQ(m.status, 200);
    CHECK(contains(m.body, R"(crocket_http_requests_total{method="GET",route="/hello/{name}/{age}",status="200"})"));
    CHECK(contains(m.body, R"(crocket_extractor_failures_total{route="/users",kind="json"})"));
    // A method crocket does not know is "_OTHER": made-up methods cannot add series.
    auto series = [&] {
      auto body = client.get("/metrics").dispatch().body;
      return std::ranges::count(body, '\n');
    };
    for (int i = 0; i < 1000; ++i) {
      Request odd;
      odd.method = http::Method::Unknown;
      odd.method_text = std::format("JUNK{}", i);
      odd.path = "/hello/Ada/36";
      (void)app.handle(std::move(odd));
    }
    auto after_junk = series();
    for (int i = 1000; i < 2000; ++i) {
      Request odd;
      odd.method = http::Method::Unknown;
      odd.method_text = std::format("JUNK{}", i);
      odd.path = "/hello/Ada/36";
      (void)app.handle(std::move(odd));
    }
    CHECK_EQ(series(), after_junk);  // the same few _OTHER series, counted higher
    auto mb = client.get("/metrics").dispatch().body;
    CHECK(contains(mb, R"(crocket_http_requests_total{method="_OTHER",route="<unmatched>",status=")"));
    CHECK(!contains(mb, "JUNK"));
    // A 504 the loop gives before the request is routed (the deadline passed in
    // the queue, or while the handler ran) counts under the route it was headed for.
    for (auto path : {"/deadline", "/hello/Ada/36"}) {
      Request late;
      late.method = http::Method::Get;
      late.path = path;
      (void)app.reject(late, {504, "deadline.exceeded", "request deadline exceeded", {}});
    }
    auto lb = client.get("/metrics").dispatch().body;
    CHECK(contains(lb, R"(crocket_http_requests_total{method="GET",route="/deadline",status="504"} 1)"));
    CHECK(contains(lb, R"(crocket_http_requests_total{method="GET",route="/hello/{name}/{age}",status="504"} 1)"));
    CHECK(!contains(lb, R"(route="<unmatched>",status="504")"));
    CHECK(contains(m.body, R"(crocket_extractor_failures_total{route="/users",kind="auth"})"));
    CHECK(contains(m.body, R"(crocket_extractor_failures_total{route="/hello/{name}/{age}",kind="path"})"));
    CHECK(contains(m.body, "crocket_http_requests_in_flight 1"));  // the scrape itself
    // Autoscaling signals: present, typed, and idle here (no workers in-process).
    CHECK(contains(m.body, "# TYPE crocket_worker_busy_seconds_total counter\ncrocket_worker_busy_seconds_total 0.0000\n"));
    CHECK(contains(m.body, "# TYPE crocket_worker_busy_ratio gauge\ncrocket_worker_busy_ratio 0.0000\n"));
    CHECK(contains(m.body, "# TYPE crocket_request_queue_wait_seconds histogram\n"));
    CHECK(contains(m.body, "crocket_request_queue_wait_seconds_bucket{le=\"0.025\"} 0\n"));
    CHECK(contains(m.body, "crocket_request_queue_wait_seconds_bucket{le=\"+Inf\"} 0\n"));
    CHECK(contains(m.body, "# TYPE crocket_event_loop_lag_seconds histogram\n"));
    CHECK(contains(m.body, "crocket_event_loop_lag_seconds_count 0\n"));
    CHECK(contains(m.body, "crocket_requests_shed_total{reason=\"max_in_flight\"} 0\n"));
    CHECK(contains(m.body, "crocket_requests_shed_total{reason=\"max_body_memory\"} 0\n"));
    CHECK(contains(m.body, "# TYPE crocket_pod_saturation gauge\ncrocket_pod_saturation 0.0000\n"));
    CHECK(contains(m.body, "# TYPE crocket_dependency_saturation gauge\ncrocket_dependency_saturation 0.0000\n"));
    CHECK(contains(m.body, "# TYPE crocket_saturation gauge\ncrocket_saturation 0.0000\n"));
    {  // bucket bounds are inclusive upper bounds, as Prometheus' le
      using H = detail::LatencyHistogram;
      CHECK_EQ(H::bucket(0), 0u);
      CHECK_EQ(H::bucket(10'000), 0u);
      CHECK_EQ(H::bucket(10'001), 1u);
      CHECK_EQ(H::bucket(1'000'000'000), H::kBoundsNs.size() - 1);
      CHECK_EQ(H::bucket(5'000'000'000), H::kBoundsNs.size());  // +Inf only
      H h;
      h.record(-5);  // a clock that went backwards counts as 0
      h.record(30'000);
      h.record_shared(2'000'000'000);
      CHECK_EQ(h.count.load(), 3u);
      CHECK_EQ(h.buckets[0].load(), 1u);
      CHECK_EQ(h.buckets[2].load(), 1u);
      CHECK_EQ(h.sum_ns.load(), 2'000'030'000);
    }
    CHECK(!contains(m.body, "Rocketeer"));
    // crocket_build_info: the configured version, commit and compiler, and this host.
    CHECK(contains(m.body, "# TYPE crocket_build_info gauge"));
    CHECK(contains(m.body, std::format(R"(crocket_build_info{{version="{}",commit="{}",compiler="{}",hostname=")",
                                       crocket::version::string, crocket::version::commit,
                                       crocket::version::compiler)));
    CHECK(contains(m.body, "\"} 1\n"));
    CHECK_EQ(crocket::version::string, std::string_view(CROCKET_VERSION_STRING));
    CHECK(!crocket::version::commit.empty());
  }

  section("metrics constant labels");
  {
    auto parsed = Metrics::parse_labels(" pod=web-1 , zone=us-east-1a,,");
    CHECK_EQ(parsed.size(), std::size_t(2));
    CHECK_EQ(parsed[0].first, std::string("pod"));
    CHECK_EQ(parsed[0].second, std::string("web-1"));
    CHECK_EQ(parsed[1].second, std::string("us-east-1a"));
    bool threw = false;
    try { (void)Metrics::parse_labels("pod"); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);
    threw = false;
    try { (void)Metrics::parse_labels("bad-name=x"); } catch (const std::invalid_argument&) { threw = true; }
    CHECK(threw);

    Metrics lm{"/metrics", {{"pod", "web-1"}, {"note", "a\"b"}}};
    Crocket lapp;
    lapp.attach(lm).mount("/", reflect_routes<^^other>()).manage(Db{});
    LocalClient lc(lapp);
    (void)lc.get("/needs-db").dispatch();
    auto body = lc.get("/metrics").dispatch().body;
    CHECK(contains(body, R"(crocket_http_requests_in_flight{pod="web-1",note="a\"b"} )"));
    CHECK(contains(body, R"(crocket_build_info{pod="web-1",note="a\"b",version=")"));
    CHECK(contains(body, R"(crocket_http_requests_total{pod="web-1",note="a\"b",method="GET",route=")"));
    CHECK(contains(body, R"(_bucket{pod="web-1",note="a\"b",method=")"));
    // Every sample line carries them; comments do not.
    std::size_t samples = 0, labeled = 0;
    for (auto line : std::views::split(body, '\n')) {
      std::string_view l(line.begin(), line.end());
      if (l.empty() || l[0] == '#') continue;
      ++samples;
      if (contains(std::string(l), R"({pod="web-1",note="a\"b")")) ++labeled;
    }
    CHECK(samples > 10);
    CHECK_EQ(labeled, samples);

    ::setenv("CROCKET_METRICS_LABELS", "pod=from-env", 1);
    Metrics em;
    ::unsetenv("CROCKET_METRICS_LABELS");
    Crocket eapp;
    eapp.attach(em).mount("/", reflect_routes<^^other>()).manage(Db{});
    LocalClient ec(eapp);
    CHECK(contains(ec.get("/metrics").dispatch().body, R"(crocket_build_info{pod="from-env",version=")"));
  }

  section("pool: 503 db.busy after the deadline");
  {
    Pool<int> pool(1, [] { return 7; }, {.max_wait = std::chrono::milliseconds(50)});
    auto first = pool.checkout(Deadline{Clock::now() + std::chrono::seconds(1), {}});
    CHECK(first.has_value());
    auto second = pool.checkout(Deadline{Clock::now() + std::chrono::seconds(1), {}});
    CHECK(!second.has_value());
    if (!second) {
      CHECK_EQ(second.error().status, 503);
      CHECK_EQ(second.error().code, std::string_view("db.busy"));
    }
    CHECK(!pool.ready());
    { auto drop = std::move(*first); }
    CHECK(pool.ready());
    std::stop_source cancel;
    auto hold = pool.checkout(Deadline{Clock::now() + std::chrono::seconds(1), {}});
    std::jthread canceler([&] {
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
      cancel.request_stop();
    });
    auto t0 = Clock::now();
    auto canceled = pool.checkout(Deadline{Clock::now() + std::chrono::seconds(10), cancel.get_token()});
    CHECK(!canceled.has_value());
    CHECK(Clock::now() - t0 < std::chrono::seconds(1));
  }

  section("pool: reassigning a lease returns its resource");
  {
    Pool<int> pool(2, [] { return 0; });
    Deadline d{Clock::now() + std::chrono::seconds(1), {}};
    {
      auto a = pool.checkout(d);
      auto b = pool.checkout(d);
      CHECK_EQ(pool.available(), std::size_t(0));
      *a = std::move(*b);  // a's resource goes back now; b's goes back when a ends
      CHECK_EQ(pool.available(), std::size_t(1));
      *a = std::move(*a);  // self-move keeps the resource
      CHECK_EQ(pool.available(), std::size_t(1));
    }
    CHECK_EQ(pool.available(), std::size_t(2));
  }

  section("response headers: no CR/LF/NUL on the wire");
  {
    static_assert(http::valid_header_name("x-request-id") && !http::valid_header_name("bad name") &&
                  !http::valid_header_name("") && !http::valid_header_name("a:b"));
    static_assert(http::valid_header_value("/items/1") && !http::valid_header_value("a\r\nb") &&
                  !http::valid_header_value("a\nb") && !http::valid_header_value(std::string_view("a\0b", 3)));
    auto ok = client.get("/redirect?to=/items/1").dispatch();
    CHECK_EQ(ok.status, 302);
    CHECK_EQ(*ok.headers.get("location"), std::string_view("/items/1"));
    auto evil = client.get("/redirect?to=/x%0D%0Aset-cookie:%20pwned=1").dispatch();
    CHECK_EQ(evil.status, 500);
    CHECK_EQ(evil.error_code, std::string_view("internal"));
    CHECK(!evil.headers.contains("location"));
    CHECK(!contains(evil.body, "pwned"));
    CHECK(contains(log.last(), "response header 'location' contains a character not allowed"));
  }

  section("json::from_path: one struct for POST and PUT");
  {
    Crocket rapp;
    rapp.mount("/v1", reflect_routes<^^resources>());
    LocalClient rc(rapp);
    // POST: no {id} capture, so the server owns id.
    auto created = rc.post("/v1/widgets").json(R"({"name":"gear"})").dispatch();
    CHECK_EQ(created.status, 201);
    CHECK_EQ(created.body, std::string(R"({"id":100,"name":"gear","size":1})"));
    auto null_id = rc.post("/v1/widgets").json(R"({"id":null,"name":"gear"})").dispatch();
    CHECK_EQ(null_id.status, 201);
    auto sent_id = rc.post("/v1/widgets").json(R"({"id":7,"name":"gear"})").dispatch();
    CHECK_EQ(sent_id.status, 422);
    CHECK_EQ(sent_id.error_code, std::string_view("json.read_only"));
    CHECK(contains(sent_id.body, "field 'id' is assigned by the server"));
    // PUT: id comes from the URL (under a mount prefix).
    auto put = rc.put("/v1/widgets/42").json(R"({"name":"cog","size":3})").dispatch();
    CHECK_EQ(put.status, 200);
    CHECK_EQ(put.body, std::string(R"({"id":42,"name":"cog","size":3})"));
    auto echo = rc.put("/v1/widgets/42").json(R"({"id":42,"name":"cog"})").dispatch();
    CHECK_EQ(echo.status, 200);
    auto mismatch = rc.put("/v1/widgets/42").json(R"({"id":41,"name":"cog"})").dispatch();
    CHECK_EQ(mismatch.status, 422);
    CHECK_EQ(mismatch.error_code, std::string_view("json.path_mismatch"));
    CHECK(contains(mismatch.body, "does not match {id} in the URL"));
    auto patched = rc.patch("/v1/widgets/9").json(R"({"name":"x"})").dispatch();
    CHECK(contains(patched.body, R"("id":9)"));
    // The capture parses for the handler (string_view) but not for the field (uint64).
    auto wrong_type = rc.put("/v1/by-name/abc").json(R"({"name":"x"})").dispatch();
    CHECK_EQ(wrong_type.status, 404);
    CHECK_EQ(wrong_type.error_code, std::string_view("path.invalid"));
    CHECK(!contains(wrong_type.body, "is not a valid value"));  // detail stays in the logs
    // Non-numeric keys work too.
    auto tag = rc.put("/v1/tags/cpp26").json(R"({"label":"C++26"})").dispatch();
    CHECK_EQ(tag.body, std::string(R"({"slug":"cpp26","label":"C++26"})"));
    auto tag_bad = rc.put("/v1/tags/cpp26").json(R"({"slug":"rust","label":"x"})").dispatch();
    CHECK_EQ(tag_bad.error_code, std::string_view("json.path_mismatch"));
    // Nested/array elements are not checked.
    auto bulk = rc.post("/v1/widgets/bulk").json(R"([{"id":1,"name":"a"},{"name":"b"}])").dispatch();
    CHECK_EQ(bulk.status, 200);
    CHECK_EQ(bulk.body, std::string("2"));
    // Request::capture looks captures up by name in the matched template.
    Request probe;
    probe.route_template = "/v1/users/{uid}/posts/{pid}";
    probe.captures = {"7", "99"};
    CHECK_EQ(probe.capture("pid").value_or("?"), std::string_view("99"));
    CHECK_EQ(probe.capture("uid").value_or("?"), std::string_view("7"));
    CHECK(!probe.capture("id").has_value());
  }

  section("trusted proxies: the client's address and scheme");
  {
    // Without trusted proxies, forwarding headers are ignored.
    auto plain = client.get("/whoami").remote("10.0.0.5").header("x-forwarded-for", "1.2.3.4").dispatch();
    CHECK_EQ(plain.body, std::string("10.0.0.5 http"));

    LogCapture plog;
    Crocket proxied = make_app(plog, nullptr, Config{.proxy = {.trusted = {"10.0.0.0/8", "fd00::/8"}}});
    LocalClient pc(proxied);
    auto who = [&](std::string_view peer, std::vector<std::pair<std::string, std::string>> headers) {
      auto call = pc.get("/whoami").remote(peer);
      for (auto& [k, v] : headers) call.header(k, v);
      return call.dispatch().body;
    };
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-for", "1.2.3.4"}}), std::string("1.2.3.4 http"));
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-for", "1.2.3.4"}, {"x-forwarded-proto", "https"}}),
             std::string("1.2.3.4 https"));
    CHECK_EQ(who("fd00::1", {{"x-forwarded-for", "2001:db8::7"}}), std::string("2001:db8::7 http"));
    CHECK_EQ(who("::ffff:10.0.0.5", {{"x-forwarded-for", "1.2.3.4"}}), std::string("1.2.3.4 http"));
    // Two proxies: each trusted hop vouches for the one before it.
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-for", "1.2.3.4, 10.0.0.7"}}), std::string("1.2.3.4 http"));
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-for", "1.2.3.4"}, {"x-forwarded-for", "10.0.0.7"}}),
             std::string("1.2.3.4 http"));
    // A client cannot choose its own address: what it sent sits left of the real one.
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-for", "6.6.6.6, 1.2.3.4"}}), std::string("1.2.3.4 http"));
    // A peer that is not a trusted proxy is the client, whatever it sends.
    CHECK_EQ(who("203.0.113.9", {{"x-forwarded-for", "1.2.3.4"}, {"x-forwarded-proto", "https"}}),
             std::string("203.0.113.9 http"));
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-for", "unknown"}}), std::string("10.0.0.5 http"));
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-for", "1.2.3.4:5678"}}), std::string("1.2.3.4 http"));
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-for", "[2001:db8::7]:443"}}), std::string("2001:db8::7 http"));
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-proto", "javascript"}}), std::string("10.0.0.5 http"));
    CHECK_EQ(who("10.0.0.5", {{"x-forwarded-proto", "https"}}), std::string("10.0.0.5 https"));  // scheme only
    CHECK_EQ(who("203.0.113.9", {{"x-forwarded-proto", "https"}}), std::string("203.0.113.9 http"));
    CHECK_EQ(who("10.0.0.5", {{"forwarded", "for=1.2.3.4"}}), std::string("10.0.0.5 http"));  // not the configured header

    Crocket rfc = make_app(plog, nullptr,
                           Config{.proxy = {.trusted = {"10.0.0.5"}, .header = ProxyHeader::Forwarded}});
    LocalClient rc(rfc);
    auto fwd = [&](std::string_view value) {
      return rc.get("/whoami").remote("10.0.0.5").header("forwarded", value).dispatch().body;
    };
    CHECK_EQ(fwd("for=192.0.2.60;proto=https"), std::string("192.0.2.60 https"));
    CHECK_EQ(fwd(R"(For="[2001:db8:cafe::17]:4711";Proto=HTTPS)"), std::string("2001:db8:cafe::17 https"));
    CHECK_EQ(fwd("for=6.6.6.6, for=192.0.2.60;proto=http;by=10.0.0.5"), std::string("192.0.2.60 http"));
    CHECK_EQ(fwd("for=_hidden"), std::string("10.0.0.5 http"));
    CHECK_EQ(fwd("proto=https"), std::string("10.0.0.5 https"));
    CHECK_EQ(fwd("for=unknown;proto=https"), std::string("10.0.0.5 https"));
    CHECK_EQ(rc.get("/whoami").remote("10.0.0.5").header("x-forwarded-for", "1.2.3.4").dispatch().body,
             std::string("10.0.0.5 http"));

    Crocket bad{Config{.proxy = {.trusted = {"10.0.0.0/33", "lb.internal"}}}};
    auto ig = bad.ignite();
    CHECK(!ig && contains(ig.error().message(), R"(trusted_proxies entry "10.0.0.0/33" is not)"));
    CHECK(!ig && contains(ig.error().message(), R"(trusted_proxies entry "lb.internal" is not)"));
  }

  section("allowed hosts");
  {
    LogCapture hlog;
    Crocket hosted = make_app(hlog, nullptr, Config{.proxy = {.allowed_hosts = {"api.example.com", "*.example.org", "[::1]"}}});
    LocalClient hc(hosted);
    auto status = [&](std::optional<std::string_view> host) {
      auto call = hc.get("/healthz");
      if (host) call.header("host", *host);
      return call.dispatch();
    };
    for (auto ok : {"api.example.com", "API.Example.com:8443", "api.example.com.", "a.example.org", "a.b.example.org",
                    "[::1]:8000"})
      CHECK_EQ(status(ok).status, 200);
    for (auto no : {"example.org", "evil.com", "api.example.com.evil.com", "xexample.org", "localhost", ""}) {
      auto r = status(no);
      CHECK_EQ(r.status, 400);
      CHECK_EQ(r.error_code, std::string_view("host.invalid"));
    }
    CHECK_EQ(status(std::nullopt).status, 400);
    CHECK(contains(hlog.last(), "host.invalid"));
    // Every host is allowed when the list is empty.
    CHECK_EQ(client.get("/healthz").header("host", "anything.test").dispatch().status, 200);
    // The dev profile also answers on localhost.
    Config dev = Config::dev();
    dev.proxy.allowed_hosts = {"api.example.com"};
    Crocket dev_hosted = make_app(hlog, nullptr, dev);
    LocalClient dc(dev_hosted);
    CHECK_EQ(dc.get("/healthz").header("host", "localhost:8000").dispatch().status, 200);
    CHECK_EQ(dc.get("/healthz").header("host", "evil.com").dispatch().status, 400);

    Crocket bad{Config{.proxy = {.allowed_hosts = {"https://api.example.com", "api.example.com:443", "*"}}}};
    auto ig = bad.ignite();
    CHECK(!ig && contains(ig.error().message(), R"(allowed_hosts entry "https://api.example.com" is not a host name)"));
    CHECK(!ig && contains(ig.error().message(), R"(allowed_hosts entry "api.example.com:443" has a port)"));
    CHECK(!ig && !contains(ig.error().message(), R"(entry "*")"));
  }

  section("Shield: security headers by default");
  {
    auto r = client.get("/hello/Ada/36").dispatch();
    CHECK_EQ(*r.headers.get("x-content-type-options"), std::string_view("nosniff"));
    CHECK_EQ(*r.headers.get("x-frame-options"), std::string_view("DENY"));
    CHECK_EQ(*r.headers.get("content-security-policy"), std::string_view("default-src 'none'; frame-ancestors 'none'"));
    CHECK_EQ(*r.headers.get("referrer-policy"), std::string_view("no-referrer"));
    CHECK(!r.headers.contains("strict-transport-security"));  // not https
    CHECK(client.get("/nope").dispatch().headers.contains("x-content-type-options"));  // errors too
    auto framed = client.get("/framed").dispatch();
    CHECK_EQ(*framed.headers.get("x-frame-options"), std::string_view("SAMEORIGIN"));

    LogCapture slog;
    Crocket tls_app = make_app(slog, nullptr, Config{.proxy = {.trusted = {"10.0.0.5"}}});
    LocalClient tc(tls_app);
    auto https = [&](std::string_view host) {
      return tc.get("/healthz").remote("10.0.0.5").header("x-forwarded-proto", "https").header("host", host).dispatch();
    };
    auto secure = https("api.example.com");
    CHECK_EQ(*secure.headers.get("strict-transport-security"), std::string_view("max-age=31536000"));
    CHECK(!https("localhost:8443").headers.contains("strict-transport-security"));
    CHECK(!https("127.0.0.1:8443").headers.contains("strict-transport-security"));

    Crocket bare = make_app(slog);
    bare.attach(Shield::none());
    LocalClient bc(bare);
    auto none = bc.get("/healthz").dispatch();
    CHECK(!none.headers.contains("x-content-type-options") && !none.headers.contains("content-security-policy"));

    Crocket custom = make_app(slog);
    custom.attach(Shield{}.set("Content-Security-Policy", "default-src 'self'").remove("X-Frame-Options"));
    LocalClient cc(custom);
    auto c = cc.get("/healthz").dispatch();
    CHECK_EQ(*c.headers.get("content-security-policy"), std::string_view("default-src 'self'"));
    CHECK(!c.headers.contains("x-frame-options"));
    CHECK(c.headers.contains("x-content-type-options"));

    Crocket broken = make_app(slog);
    broken.attach(Shield{}.set("x-bad", "a\r\nset-cookie: x"));
    auto ig = broken.ignite();
    CHECK(!ig && contains(ig.error().message(), "Shield: header 'x-bad'"));
  }

  section("paths: segments, dot segments, %2F and NUL, as the engine routes them");
  {
    auto name = [&](std::string_view target) {
      auto r = client.get(target).dispatch();
      return r.status == 200 ? r.body : std::to_string(r.status);
    };
    // %2F inside a capture is data: two segments, not three.
    CHECK_EQ(name("/hello/a%2Fb/36"), std::string("Hello, 36 year old named a/b!"));
    CHECK_EQ(name("/hello/..%2Fsecret/36"), std::string("Hello, 36 year old named ../secret!"));
    CHECK_EQ(name("/hello/100%25/36"), std::string("Hello, 36 year old named 100%!"));
    CHECK_EQ(name("/hello/a%2Fb%2Fc/36"), std::string("Hello, 36 year old named a/b/c!"));
    // Dot segments are removed, encoded or not, and never climb above the root.
    CHECK_EQ(name("/hello/Ada/../Bob/36"), std::string("Hello, 36 year old named Bob!"));
    CHECK_EQ(name("/x/%2e%2E/hello/Ada/36"), std::string("Hello, 36 year old named Ada!"));
    CHECK_EQ(name("/../../hello/./Ada/36"), std::string("Hello, 36 year old named Ada!"));
    CHECK_EQ(name("/hello/a%00b/36"), std::string("400"));
    CHECK_EQ(name("/hello/a%2Fb/../36"), std::string("404"));  // ".." takes off the "a%2Fb" segment
    // The pieces themselves.
    CHECK_EQ(*detail::normalize_path("/a/b%2Fc/%25"), std::string("/a/b%2Fc/%25"));
    CHECK_EQ(*detail::normalize_path("/a/./b/.."), std::string("/a/"));
    CHECK_EQ(*detail::normalize_path(""), std::string("/"));
    CHECK_EQ(*detail::normalize_path("/plain/path"), std::string("/plain/path"));
    CHECK(!detail::normalize_path("/a%00"));
    std::vector<http::Segment> segs;
    CHECK(contains(http::parse_template("/files/a%2Fb", segs), "'%'"));
    CHECK(contains(http::parse_template("/files/../x", segs), "dot segment"));
  }

  section("path values: floats are finite");
  {
    CHECK_EQ(client.get("/scale/1.5").dispatch().body, std::string("3"));
    for (auto bad : {"/scale/nan", "/scale/inf", "/scale/-infinity", "/scale/NaN"})
      CHECK_EQ(client.get(bad).dispatch().status, 404);  // not a match for {f}, as "/scale/abc"
  }

  section("problem titles: every status has one");
  {
    for (int status : {400, 401, 403, 404, 405, 406, 408, 409, 410, 412, 413, 415, 416, 422, 429, 431, 500, 501, 502,
                       503, 504, 206, 307, 308})
      CHECK(!detail::reason_phrase(status).empty());
    CHECK_EQ(detail::reason_phrase(416), std::string_view("Range Not Satisfiable"));
    CHECK_EQ(detail::reason_phrase(418), std::string_view("I'm a Teapot"));
    CHECK_EQ(detail::reason_phrase(431), std::string_view("Request Header Fields Too Large"));
    CHECK_EQ(detail::reason_phrase(499), std::string_view("Client Error"));  // unlisted: its class
    auto r = client.get("/hello/a/36").header("range", "bytes=0-1").dispatch();  // no ranges here: plain 200
    CHECK_EQ(r.status, 200);
  }

  section("ETags: only for bodies up to etag_max_bytes");
  {
    LogCapture quiet;
    Config small{.debug_routes = true};
    small.limits.etag_max_bytes = 16;
    Crocket capped = make_app(quiet, nullptr, small);
    LocalClient cc(capped);
    auto big = cc.get("/hello/Ada/36").dispatch();  // 29 bytes
    CHECK(big.status == 200 && !big.headers.contains("etag"));
    CHECK_EQ(cc.get("/hello/Ada/36").header("if-none-match", "\"x\"").dispatch().status, 200);
    auto small_body = cc.get("/scale/1").dispatch();  // "2"
    CHECK(small_body.headers.contains("etag"));
    Config off{.debug_routes = true};
    off.limits.etag_max_bytes = 0;
    Crocket none = make_app(quiet, nullptr, off);
    LocalClient nc(none);
    CHECK(!nc.get("/scale/1").dispatch().headers.contains("etag"));
  }

  section("conditional requests: ETag and Last-Modified");
  {
    auto first = client.get("/hello/Ada/36").dispatch();
    auto etag = std::string(first.headers.get("etag").value_or(""));
    CHECK_EQ(etag.size(), std::size_t(18));  // a quoted 64-bit hash
    CHECK(etag.starts_with('"') && etag.ends_with('"'));
    CHECK_EQ(std::string(*client.get("/hello/Ada/36").dispatch().headers.get("etag")), etag);  // stable
    CHECK(std::string(*client.get("/hello/Ada/37").dispatch().headers.get("etag")) != etag);
    CHECK_EQ(std::string(*client.head("/hello/Ada/36").dispatch().headers.get("etag")), etag);

    for (std::string inm : {etag, "W/" + etag, std::string("*"), "\"other\", " + etag}) {
      auto r = client.get("/hello/Ada/36").header("if-none-match", inm).dispatch();
      CHECK_EQ(r.status, 304);
      CHECK(r.body.empty());
      CHECK_EQ(std::string(*r.headers.get("etag")), etag);
    }
    CHECK_EQ(client.get("/hello/Ada/36").header("if-none-match", "\"other\"").dispatch().status, 200);
    // Only successful GET and HEAD get one.
    CHECK(!client.get("/nope").dispatch().headers.contains("etag"));
    CHECK(!client.post("/users").bearer("alice").json(R"({"email":"a@b.c"})").dispatch().headers.contains("etag"));

    auto doc = client.get("/doc").dispatch();
    CHECK_EQ(*doc.headers.get("last-modified"), std::string_view("Fri, 02 Jan 2026 03:00:00 GMT"));
    auto ims = [&](std::string_view since) { return client.get("/doc").header("if-modified-since", since).dispatch().status; };
    CHECK_EQ(ims("Fri, 02 Jan 2026 03:00:00 GMT"), 304);
    CHECK_EQ(ims("Sat, 03 Jan 2026 00:00:00 GMT"), 304);
    CHECK_EQ(ims("Thu, 01 Jan 2026 00:00:00 GMT"), 200);
    CHECK_EQ(ims("yesterday"), 200);
    // If-None-Match wins over If-Modified-Since.
    CHECK_EQ(client.get("/doc").header("if-none-match", "\"other\"")
                 .header("if-modified-since", "Sat, 03 Jan 2026 00:00:00 GMT").dispatch().status, 200);

    using namespace std::chrono;
    CHECK_EQ(http::date(sys_days(1994y / November / 6) + 8h + 49min + 37s), std::string("Sun, 06 Nov 1994 08:49:37 GMT"));
    CHECK(http::parse_date("Sun, 06 Nov 1994 08:49:37 GMT") == sys_days(1994y / November / 6) + 8h + 49min + 37s);
    CHECK(!http::parse_date("Sun, 31 Feb 1994 08:49:37 GMT"));
    CHECK(!http::parse_date("Sunday, 06-Nov-94 08:49:37 GMT"));
  }

  section("range requests");
  {
    auto range = [&](std::string_view r) { return client.get("/doc").header("range", r).dispatch(); };
    auto part = range("bytes=2-4");
    CHECK_EQ(part.status, 206);
    CHECK_EQ(part.body, std::string("234"));
    CHECK_EQ(*part.headers.get("content-range"), std::string_view("bytes 2-4/10"));
    CHECK_EQ(range("bytes=7-").body, std::string("789"));
    CHECK_EQ(range("bytes=-3").body, std::string("789"));
    CHECK_EQ(range("bytes=8-100").body, std::string("89"));
    auto whole = range("bytes=-20");
    CHECK_EQ(*whole.headers.get("content-range"), std::string_view("bytes 0-9/10"));
    auto past = range("bytes=10-");
    CHECK_EQ(past.status, 416);
    CHECK_EQ(past.error_code, std::string_view("range.unsatisfiable"));
    CHECK_EQ(*past.headers.get("content-range"), std::string_view("bytes */10"));
    CHECK_EQ(range("bytes=-0").status, 416);
    // Any payload, JSON included.
    auto json_part = client.get("/doc.json").header("range", "bytes=0-2").dispatch();
    CHECK_EQ(json_part.status, 206);
    CHECK_EQ(json_part.body, std::string("[1,"));
    CHECK(!client.get("/doc.json").dispatch().headers.contains("last-modified"));
    for (auto ignored : {"bytes=0-1,4-5", "bytes=5-2", "items=0-1", "bytes=x-y", "bytes=-"}) {
      auto r = range(ignored);
      CHECK_EQ(r.status, 200);
      CHECK_EQ(r.body, std::string("0123456789"));
    }
    // Only for responses that say they accept ranges.
    CHECK_EQ(client.get("/hello/Ada/36").header("range", "bytes=0-1").dispatch().status, 200);
    // If-Range: a range of the copy the client has, else the whole new one.
    auto etag = std::string(*client.get("/doc").dispatch().headers.get("etag"));
    CHECK_EQ(client.get("/doc").header("range", "bytes=0-0").header("if-range", etag).dispatch().status, 206);
    CHECK_EQ(client.get("/doc").header("range", "bytes=0-0").header("if-range", "\"stale\"").dispatch().status, 200);
    CHECK_EQ(client.get("/doc").header("range", "bytes=0-0")
                 .header("if-range", "Fri, 02 Jan 2026 03:00:00 GMT").dispatch().status, 206);
    CHECK_EQ(client.get("/doc").header("range", "bytes=0-0")
                 .header("if-range", "Thu, 01 Jan 2026 00:00:00 GMT").dispatch().status, 200);
    // A fresh copy beats a range.
    CHECK_EQ(client.get("/doc").header("range", "bytes=0-0").header("if-none-match", etag).dispatch().status, 304);
  }

  section("logging: message templates and request context");
  {
    LogCapture alog;
    Crocket app2 = make_app(alog);
    LocalClient c2(app2);
    (void)c2.get("/logs").bearer("alice").header("traceparent", "00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01")
        .header("user-agent", "curl/8.5.0").remote("203.0.113.9").dispatch();
    auto lines = alog.all();
    auto find = [&](std::string_view needle) {
      for (auto& l : lines)
        if (contains(l, needle)) return l;
      return std::string();
    };
    auto created = find("created user");
    CHECK(contains(created, R"({"ts":")"));
    CHECK(contains(created, R"("level":"info","msg":"created user 42 on plan pro","request_id":")"));
    CHECK(contains(created, R"("trace_id":"4bf92f3577b34da6a3ce929d0e0e4736","route":"/logs","handler":"api::logs")"));
    CHECK(contains(created, R"("user_id":42,"plan":"pro"})"));
    CHECK(find("not at level info").empty());
    // Redaction: by field name, in the message too, and inside structs.
    auto login = find("login for");
    CHECK(contains(login, R"("msg":"login for ada with [redacted]")"));
    CHECK(contains(login, R"("password":"[redacted]")"));
    CHECK(!contains(login, "hunter2"));
    auto plan = find("plan {");
    CHECK(contains(plan, R"("level":"error")"));
    CHECK(contains(plan, R"("details":{"name":"pro","api_token":"[redacted]","seats":5})"));
    CHECK(contains(plan, R"(and {braces})"));
    CHECK(!contains(plan, "abc123"));
    // The request line has the new fields.
    auto req = find(R"("msg":"request")");
    for (auto key : {R"("trace_id":"4bf92f3577b34da6a3ce929d0e0e4736")", R"("client":"203.0.113.9")",
                     R"("user_agent":"curl/8.5.0")", R"("route":"/logs")"})
      CHECK(contains(req, key));
    // A handler's own thread, given the context.
    (void)c2.get("/logs/thread").dispatch();
    lines = alog.all();
    CHECK(contains(find("from a thread"), R"("route":"/logs/thread")"));
    // The authenticated subject.
    (void)c2.post("/users").bearer("alice").json(R"({"email":"a@b.c"})").dispatch();
    CHECK(contains(alog.last(), R"("subject":"alice")"));
    // A malformed traceparent is ignored.
    (void)c2.get("/healthz").header("traceparent", "00-00000000000000000000000000000000-00f067aa0ba902b7-01").dispatch();
    CHECK(!contains(alog.last(), "trace_id"));
    // Outside a request: the last app to ignite, with no request fields.
    log::info("background job {job} finished", std::string_view("reindex"));
    app2.flush_logs();
    CHECK(contains(alog.last(), R"("msg":"background job reindex finished")"));
    CHECK(!contains(alog.last(), "request_id"));
    // Many threads: every line arrives, in the order the lines were logged.
    {
      std::mutex turn;
      int next = 0;
      std::vector<std::thread> loggers;
      for (int t = 0; t < 8; ++t)
        loggers.emplace_back([&] {
          for (int i = 0; i < 500; ++i) {
            std::lock_guard lk(turn);
            log::info("ordered {n}", next++);
          }
        });
      for (auto& t : loggers) t.join();
      app2.flush_logs();
      int seen = 0;
      bool in_order = true;
      constexpr std::string_view needle = R"("msg":"ordered )";
      for (auto& l : alog.all())
        if (auto at = l.find(needle); at != l.npos) in_order &= std::stoi(l.substr(at + needle.size())) == seen++;
      CHECK_EQ(seen, 4000);
      CHECK(in_order);
    }
  }

  section("logging: level, sampling and a full buffer");
  {
    LogCapture quiet;
    Config warn_only;
    warn_only.log.level = log::Level::warn;
    Crocket qa = make_app(quiet, nullptr, warn_only);
    LocalClient qc(qa);
    (void)qc.get("/healthz").dispatch();
    (void)qc.get("/logs").dispatch();
    (void)qc.get("/nope").dispatch();
    auto lines = quiet.all();
    CHECK(std::ranges::none_of(lines, [](auto& l) { return contains(l, R"("status":200)"); }));
    CHECK(std::ranges::any_of(lines, [](auto& l) { return contains(l, R"("status":404)"); }));
    CHECK(std::ranges::any_of(lines, [](auto& l) { return contains(l, "login for"); }));  // warn
    CHECK(std::ranges::none_of(lines, [](auto& l) { return contains(l, "created user"); }));  // info

    LogCapture sampled;
    Config none;
    none.log.sample = 0;
    Crocket sa = make_app(sampled, nullptr, none);
    LocalClient sc(sa);
    for (int i = 0; i < 20; ++i) (void)sc.get("/healthz").dispatch();
    (void)sc.get("/nope").dispatch();
    lines = sampled.all();
    CHECK(std::ranges::none_of(lines, [](auto& l) { return contains(l, R"("status":200)"); }));
    CHECK(std::ranges::any_of(lines, [](auto& l) { return contains(l, R"("status":404)"); }));  // errors always kept

    auto slow = [](LogCapture& cap) {
      return [inner = cap.sink()](std::string_view l) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        inner(l);
      };
    };
    // A full buffer, deterministically: the sink holds the writer on its first
    // line until the burst is over. The writer counts lines as written only
    // after a whole sweep, so all 50 lines stay pending against a buffer of 4,
    // however the threads are scheduled.
    LogCapture dropping;
    Config small;
    small.log.buffer = 4;
    Metrics dm;
    Config small_gated = small;
    auto gate = std::make_shared<std::promise<void>>();
    small_gated.log.sink = [inner = dropping.sink(), open = gate->get_future().share()](std::string_view l) {
      open.wait();
      inner(l);
    };
    Crocket db = make_app(dropping, &dm, small_gated);
    LocalClient dc(db);
    {
      // dispatch() flushes the log, so it runs aside while the gate is shut.
      std::thread burst([&] { (void)dc.get("/logs/burst").dispatch(); });
      auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
      while (contains(dm.render(), "crocket_log_lines_dropped_total 0\n") && std::chrono::steady_clock::now() < until)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      gate->set_value();
      burst.join();
    }
    db.flush_logs();
    // The drop warning rides on the writer's next sweep; with every later line
    // dropped too there may be none yet, so log one more line and flush again.
    (void)dc.get("/healthz").dispatch();
    db.flush_logs();
    lines = dropping.all();
    auto kept = std::ranges::count_if(lines, [](auto& l) { return contains(l, R"("msg":"line )"); });
    CHECK(kept < 50);
    CHECK(std::ranges::any_of(lines, [](auto& l) { return contains(l, "log lines dropped"); }));
    CHECK(contains(dm.render(), "crocket_log_lines_dropped_total "));
    CHECK(!contains(dm.render(), "crocket_log_lines_dropped_total 0\n"));

    LogCapture blocking;
    Config wait = small;
    wait.log.when_full = log::WhenFull::block;
    wait.log.sink = slow(blocking);
    Crocket ba = make_app(blocking, nullptr, wait);
    LocalClient bc(ba);
    (void)bc.get("/logs/burst").dispatch();
    lines = blocking.all();
    CHECK_EQ(std::ranges::count_if(lines, [](auto& l) { return contains(l, R"("msg":"line )"); }), 50);
  }

  section("logging: dev profile text");
  {
    LogCapture tlog;
    Crocket ta = make_app(tlog, nullptr, Config::dev());
    LocalClient tc(ta);
    (void)tc.get("/logs").dispatch();
    auto lines = tlog.all();
    CHECK(std::ranges::any_of(lines, [](auto& l) { return contains(l, " DEBUG not at level info 1 ["); }));
    CHECK(std::ranges::any_of(lines, [](auto& l) { return contains(l, " INFO  created user 42 on plan pro ["); }));
  }

  section("dev profile: details in error bodies only in dev");
  {
    // Release (the app above): the detail is logged, never sent.
    for (auto path : {"/boom", "/hello/Ada/400"}) {
      auto r = client.get(path).dispatch();
      CHECK(r.status >= 400);
      CHECK(!contains(r.body, R"("debug")"));
      CHECK(contains(log.last(), R"("detail":)"));
    }
    CHECK(Config{}.profile == Profile::Release);

    LogCapture dev_log;
    Crocket dev_app = make_app(dev_log, nullptr, Config::dev());
    LocalClient dev(dev_app);
    auto boom = dev.get("/boom").dispatch();
    CHECK_EQ(boom.status, 500);
    CHECK(contains(boom.body, R"x("debug":"uncaught exception in api::boom: secret database password in what()")x"));
    auto fwd = dev.get("/hello/Ada/400").dispatch();
    CHECK(contains(fwd.body, R"("debug":"api::hello: capture '{age}' did not parse")"));

    // Readable log lines, no JSON, no color for a custom sink.
    auto line = dev_log.last();
    CHECK(contains(line, " GET /hello/Ada/400 404 "));
    CHECK(contains(line, "api::hello path.invalid: api::hello: capture '{age}' did not parse ["));
    CHECK(contains(line, *fwd.headers.get("x-request-id")));
    CHECK(!contains(line, "{\"ts\""));
    CHECK(!contains(line, "\x1b["));
    CHECK_EQ(dev.get("/__routes").dispatch().status, 200);

    auto d = Config::dev();
    CHECK(d.debug_routes);
    CHECK_EQ(d.timeouts.request, std::chrono::milliseconds(std::chrono::hours(1)));
    CHECK_EQ(d.timeouts.drain, std::chrono::milliseconds(1000));
    CHECK_EQ(d.timeouts.linger, std::chrono::milliseconds(1000));
    CHECK_EQ(d.timeouts.idle, std::chrono::milliseconds(10'000));
    CHECK_EQ(d.timeouts.idle_trusted, std::chrono::milliseconds(620'000));
  }

  section("dev profile: CROCKET_PROFILE");
  {
    ::unsetenv("CROCKET_PROFILE");
    CHECK(Config::from_env().profile == Profile::Release);
    ::setenv("CROCKET_PROFILE", "release", 1);
    CHECK(Config::from_env().profile == Profile::Release);
    ::setenv("CROCKET_PROFILE", "dev", 1);
    CHECK(Config::from_env().profile == Profile::Dev);
    ::setenv("CROCKET_PROFILE", "prod", 1);
    std::string err;
    try {
      (void)Config::from_env();
    } catch (const std::invalid_argument& e) {
      err = e.what();
    }
    CHECK_EQ(err, std::string("CROCKET_PROFILE=prod: unknown profile (use dev or release)"));
    ::unsetenv("CROCKET_PROFILE");
  }

  section("Config::from_env: every CROCKET_* variable, strictly parsed");
  {
    auto env_error = [](const char* name, const char* value) {
      ::setenv(name, value, 1);
      std::string err;
      try {
        (void)Config::from_env();
      } catch (const std::invalid_argument& e) {
        err = e.what();
      }
      ::unsetenv(name);
      return err;
    };
    const char* vars[] = {"CROCKET_PROFILE", "CROCKET_HOST", "CROCKET_PORT", "CROCKET_LISTEN", "CROCKET_TLS_CERT",
                          "CROCKET_TLS_KEY", "CROCKET_HTTP2", "CROCKET_H2_PRIOR_KNOWLEDGE", "CROCKET_WORKERS",
                          "CROCKET_EVENT_LOOPS", "CROCKET_MAX_BODY_BYTES", "CROCKET_MAX_BODY_MEMORY",
                          "CROCKET_MAX_IN_FLIGHT", "CROCKET_MAX_HEADER_BYTES", "CROCKET_MAX_HEADER_COUNT",
                          "CROCKET_MAX_CONNECTIONS", "CROCKET_MAX_CONNECTIONS_PER_IP", "CROCKET_HTTP2_MAX_STREAMS",
                          "CROCKET_ETAG_MAX_BYTES", "CROCKET_REQUEST_TIMEOUT", "CROCKET_DRAIN_TIMEOUT",
                          "CROCKET_LINGER_TIMEOUT",
                          "CROCKET_IDLE_TIMEOUT", "CROCKET_IDLE_TRUSTED_TIMEOUT",
                          "CROCKET_TRUSTED_PROXIES", "CROCKET_PROXY_HEADER", "CROCKET_ALLOWED_HOSTS",
                          "CROCKET_DEBUG_ROUTES", "CROCKET_ADAPTIVE_PLACEMENT", "CROCKET_LOG_LEVEL"};
    for (auto* v : vars) ::unsetenv(v);

    ::setenv("CROCKET_HOST", "10.1.2.3", 1);
    ::setenv("CROCKET_PORT", "9090", 1);
    ::setenv("CROCKET_TLS_CERT", "/certs/tls.crt", 1);
    ::setenv("CROCKET_TLS_KEY", "/certs/tls.key", 1);
    ::setenv("CROCKET_HTTP2", "off", 1);
    ::setenv("CROCKET_H2_PRIOR_KNOWLEDGE", "true", 1);
    ::setenv("CROCKET_WORKERS", "16", 1);
    ::setenv("CROCKET_EVENT_LOOPS", "4", 1);
    ::setenv("CROCKET_MAX_BODY_BYTES", "2M", 1);
    ::setenv("CROCKET_MAX_BODY_MEMORY", "512MiB", 1);
    ::setenv("CROCKET_MAX_IN_FLIGHT", "4096", 1);
    ::setenv("CROCKET_MAX_HEADER_BYTES", "16K", 1);
    ::setenv("CROCKET_MAX_HEADER_COUNT", "64", 1);
    ::setenv("CROCKET_MAX_CONNECTIONS", "20000", 1);
    ::setenv("CROCKET_MAX_CONNECTIONS_PER_IP", "50", 1);
    ::setenv("CROCKET_HTTP2_MAX_STREAMS", "256", 1);
    ::setenv("CROCKET_ETAG_MAX_BYTES", "0", 1);
    ::setenv("CROCKET_REQUEST_TIMEOUT", "15", 1);
    ::setenv("CROCKET_DRAIN_TIMEOUT", "2500ms", 1);
    ::setenv("CROCKET_LINGER_TIMEOUT", "3s", 1);
    ::setenv("CROCKET_IDLE_TIMEOUT", "4s", 1);
    ::setenv("CROCKET_IDLE_TRUSTED_TIMEOUT", "90s", 1);
    ::setenv("CROCKET_TRUSTED_PROXIES", "10.0.0.0/8, fd00::/8,", 1);
    ::setenv("CROCKET_PROXY_HEADER", "Forwarded", 1);
    ::setenv("CROCKET_ALLOWED_HOSTS", "api.example.com,*.example.org", 1);
    ::setenv("CROCKET_DEBUG_ROUTES", "1", 1);
    ::setenv("CROCKET_ADAPTIVE_PLACEMENT", "no", 1);
    ::setenv("CROCKET_LOG_LEVEL", "WARN", 1);
    Config c = Config::from_env();
    CHECK_EQ(c.server.host, std::string("10.1.2.3"));
    CHECK_EQ(c.server.port, 9090);
    CHECK_EQ(c.server.tls_cert, std::string("/certs/tls.crt"));
    CHECK_EQ(c.server.tls_key, std::string("/certs/tls.key"));
    CHECK(!c.server.http2);
    CHECK(c.server.h2_prior_knowledge);
    CHECK_EQ(c.server.workers, 16u);
    CHECK_EQ(c.server.event_loops, 4u);
    CHECK_EQ(c.limits.max_body_bytes, std::size_t(2) << 20);
    CHECK_EQ(c.limits.max_body_memory, std::size_t(512) << 20);
    CHECK_EQ(c.limits.max_in_flight, std::size_t(4096));
    CHECK_EQ(c.limits.max_header_bytes, std::size_t(16) << 10);
    CHECK_EQ(c.limits.max_header_count, std::size_t(64));
    CHECK_EQ(c.limits.max_connections, 20000u);
    CHECK_EQ(c.limits.max_connections_per_ip, 50u);
    CHECK_EQ(c.limits.http2_max_streams, 256u);
    CHECK_EQ(c.limits.etag_max_bytes, std::size_t(0));
    CHECK_EQ(c.timeouts.request, std::chrono::milliseconds(15'000));
    CHECK_EQ(c.timeouts.drain, std::chrono::milliseconds(2'500));
    CHECK_EQ(c.timeouts.linger, std::chrono::milliseconds(3'000));
    CHECK_EQ(c.timeouts.idle, std::chrono::milliseconds(4'000));
    CHECK_EQ(c.timeouts.idle_trusted, std::chrono::milliseconds(90'000));
    CHECK_EQ(c.proxy.trusted.size(), std::size_t(2));
    CHECK_EQ(c.proxy.trusted.at(1), std::string("fd00::/8"));
    CHECK(c.proxy.header == ProxyHeader::Forwarded);
    CHECK_EQ(c.proxy.allowed_hosts.size(), std::size_t(2));
    CHECK(c.debug_routes);
    CHECK(!c.adaptive_placement);
    CHECK(c.log.level == log::Level::warn);
    for (auto* v : vars) ::unsetenv(v);

    // Precedence: defaults < base < profile < env < code.
    CHECK_EQ(Config::from_env().timeouts.request, std::chrono::milliseconds(30'000));
    CHECK_EQ(Config::from_env().timeouts.linger, std::chrono::milliseconds(10'000));
    CHECK_EQ(Config::from_env({.timeouts = {.request = std::chrono::seconds(10)}}).timeouts.request,
             std::chrono::milliseconds(10'000));
    ::setenv("CROCKET_PROFILE", "dev", 1);
    CHECK_EQ(Config::from_env({.timeouts = {.request = std::chrono::seconds(10)}}).timeouts.request,
             std::chrono::milliseconds(std::chrono::hours(1)));
    // Dev lengthens the deadline and shortens the drain. It leaves both idle timeouts.
    CHECK_EQ(Config::from_env({.timeouts = {.idle = std::chrono::seconds(3), .idle_trusted = std::chrono::seconds(8)}})
                 .timeouts.idle,
             std::chrono::milliseconds(3'000));
    CHECK_EQ(Config::from_env({.timeouts = {.idle = std::chrono::seconds(3), .idle_trusted = std::chrono::seconds(8)}})
                 .timeouts.idle_trusted,
             std::chrono::milliseconds(8'000));
    ::setenv("CROCKET_REQUEST_TIMEOUT", "2m", 1);
    ::setenv("CROCKET_IDLE_TIMEOUT", "6s", 1);
    ::setenv("CROCKET_IDLE_TRUSTED_TIMEOUT", "12s", 1);
    Config layered = Config::from_env();
    CHECK(layered.profile == Profile::Dev);
    CHECK(layered.debug_routes);  // from the profile
    CHECK_EQ(layered.timeouts.request, std::chrono::milliseconds(120'000));  // env beats profile
    CHECK_EQ(layered.timeouts.idle, std::chrono::milliseconds(6'000));
    CHECK_EQ(layered.timeouts.idle_trusted, std::chrono::milliseconds(12'000));
    layered.timeouts.request = std::chrono::seconds(5);  // code beats env
    CHECK_EQ(Crocket{layered}.config().timeouts.request, std::chrono::milliseconds(5'000));
    ::setenv("CROCKET_PORT", "7000", 1);
    CHECK_EQ(Config::from_env({.server = {.port = 50051}}).server.port, 7000);
    ::unsetenv("CROCKET_PORT");
    CHECK_EQ(Config::from_env({.server = {.port = 50051}}).server.port, 50051);
    ::unsetenv("CROCKET_PROFILE");
    ::unsetenv("CROCKET_REQUEST_TIMEOUT");
    ::unsetenv("CROCKET_IDLE_TIMEOUT");
    ::unsetenv("CROCKET_IDLE_TRUSTED_TIMEOUT");
    ::setenv("CROCKET_DEBUG_ROUTES", "0", 1);
    CHECK(!Config::from_env().debug_routes);
    ::unsetenv("CROCKET_DEBUG_ROUTES");
    ::setenv("CROCKET_PORT", "", 1);  // empty is unset
    CHECK_EQ(Config::from_env().server.port, 8000);
    ::unsetenv("CROCKET_PORT");

    CHECK_EQ(env_error("CROCKET_PORT", "tcp://10.43.0.12:8000"),
             std::string("CROCKET_PORT=tcp://10.43.0.12:8000: expected a whole number from 0 to 65535"));
    CHECK_EQ(env_error("CROCKET_PORT", "70000"), std::string("CROCKET_PORT=70000: expected a whole number from 0 to 65535"));
    CHECK_EQ(env_error("CROCKET_PORT", "80x"), std::string("CROCKET_PORT=80x: expected a whole number from 0 to 65535"));
    CHECK_EQ(env_error("CROCKET_PORT", "-1"), std::string("CROCKET_PORT=-1: expected a whole number from 0 to 65535"));
    CHECK(contains(env_error("CROCKET_WORKERS", "four"), "CROCKET_WORKERS=four: expected a whole number"));
    CHECK(contains(env_error("CROCKET_MAX_CONNECTIONS", "0"), "CROCKET_MAX_CONNECTIONS=0: expected a whole number from 1"));
    CHECK(contains(env_error("CROCKET_MAX_BODY_BYTES", "1T"), "CROCKET_MAX_BODY_BYTES=1T: expected a size in bytes"));
    CHECK(contains(env_error("CROCKET_REQUEST_TIMEOUT", "soon"), "CROCKET_REQUEST_TIMEOUT=soon: expected a duration"));
    CHECK(contains(env_error("CROCKET_REQUEST_TIMEOUT", "1.5s"), "CROCKET_REQUEST_TIMEOUT=1.5s: expected a duration"));
    CHECK(contains(env_error("CROCKET_IDLE_TIMEOUT", "soon"), "CROCKET_IDLE_TIMEOUT=soon: expected a duration"));
    CHECK(contains(env_error("CROCKET_IDLE_TRUSTED_TIMEOUT", "1.5s"),
                   "CROCKET_IDLE_TRUSTED_TIMEOUT=1.5s: expected a duration"));
    CHECK(contains(env_error("CROCKET_DEBUG_ROUTES", "maybe"), "CROCKET_DEBUG_ROUTES=maybe: expected true or false"));
    CHECK(contains(env_error("CROCKET_PROXY_HEADER", "x-real-ip"), "expected x-forwarded-for or forwarded"));
    CHECK(contains(env_error("CROCKET_LOG_LEVEL", "trace"), "expected debug, info, warn or error"));
    CHECK(contains(env_error("CROCKET_LISTEN", "http://0.0.0.0:80"), "CROCKET_LISTEN=http://0.0.0.0:80: expected host:port"));
    CHECK(contains(env_error("CROCKET_LISTEN", "::1:80"), "CROCKET_LISTEN=::1:80: expected host:port"));
  }

  section("launch({...}): listen and server overrides");
  {
    using detail::resolve_server;
    Config base;
    CHECK_EQ(resolve_server(base, {}).port, 8000);
    CHECK(resolve_server(base, {}).host.empty());
    CHECK_EQ(resolve_server(base, {.listen = "8080"}).port, 8080);
    CHECK_EQ(resolve_server(base, {.listen = ":8081"}).port, 8081);
    auto s = resolve_server(base, {.listen = "127.0.0.1:9000"});
    CHECK_EQ(s.host, std::string("127.0.0.1"));
    CHECK_EQ(s.port, 9000);
    s = resolve_server(base, {.listen = "[::1]:9001"});
    CHECK_EQ(s.host, std::string("::1"));
    CHECK_EQ(s.port, 9001);
    base.server.listen = "0.0.0.0:7000";
    base.server.workers = 3;
    s = resolve_server(base, {});
    CHECK_EQ(s.host, std::string("0.0.0.0"));
    CHECK_EQ(s.port, 7000);
    s = resolve_server(base, {.port = 7001, .workers = 8, .h2_prior_knowledge = true});
    CHECK_EQ(s.host, std::string("0.0.0.0"));  // kept from the Config
    CHECK_EQ(s.port, 7001);
    CHECK_EQ(s.workers, 8u);
    CHECK(s.h2_prior_knowledge);
    CHECK(s.http2);  // not overridden
    CHECK_EQ(resolve_server(base, {}).workers, 3u);
    // Workers follow a managed blocking pool unless set explicitly.
    using detail::resolve_workers;
    CHECK_EQ(resolve_workers(0, 2, 0), 4u);     // at least 4
    CHECK_EQ(resolve_workers(0, 8, 0), 8u);     // one per core
    CHECK_EQ(resolve_workers(0, 4, 16), 16u);   // raised to the pool
    CHECK_EQ(resolve_workers(0, 32, 16), 32u);  // never lowered
    CHECK_EQ(resolve_workers(0, 4, 100000), 1024u);
    CHECK_EQ(resolve_workers(3, 4, 16), 3u);    // explicit wins (CROCKET_WORKERS, Config, launch)
    {
      Crocket app{Config{}};
      CHECK_EQ(app.core().blocking_pool_size, std::size_t(0));
      app.manage(Pool<int>(24, [] { return 0; }));
      CHECK_EQ(app.core().blocking_pool_size, std::size_t(24));
    }
    std::string err;
    try {
      (void)resolve_server(Config{}, {.listen = "tcp://0.0.0.0:80"});
    } catch (const std::invalid_argument& e) {
      err = e.what();
    }
    CHECK_EQ(err, std::string("listen \"tcp://0.0.0.0:80\": expected host:port or a port, not a URL"));
    // A bad listen fails launch with a message instead of serving.
    Crocket bad{Config{}};
    CHECK_EQ(bad.launch({.listen = "eighty"}), 1);
  }

  std::fprintf(stderr, "\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
