#include "request_clock.hpp"
#include "crocket/app.hpp"
#include "crocket/fairings.hpp"
#include "crocket/grpc.hpp"
#include "crocket/responder.hpp"
#include "engine.hpp"
#include "conditional.hpp"
#include "identity.hpp"
#include "log_hub.hpp"
#include "router.hpp"
#include "static.hpp"

#include <algorithm>
#include <thread>
#include <semaphore>
#include <mutex>
#include <deque>
#include <condition_variable>
#include <charconv>
#include <cstdio>
#include <cctype>
#include <cstdlib>
#include <limits>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <tuple>

namespace crocket {

namespace {
void apply_dev(Config& c) {
  c.profile = Profile::Dev;
  c.debug_routes = true;
  c.timeouts.request = std::chrono::hours(1);
  c.log.level = log::Level::debug;
  c.timeouts.drain = std::chrono::seconds(1);
  c.timeouts.linger = std::chrono::seconds(1);
}
}  // namespace

Config Config::dev() {
  Config c;
  apply_dev(c);
  return c;
}

namespace {

[[noreturn]] void bad_env(std::string_view name, std::string_view value, std::string_view expected) {
  throw std::invalid_argument(std::string(name) + "=" + std::string(value) + ": " + std::string(expected));
}

std::string trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return std::string(s);
}

/// A whole unsigned decimal number, nothing before or after it.
std::optional<std::uint64_t> parse_uint(std::string_view s) {
  if (s.empty() || s.size() > 19) return std::nullopt;
  std::uint64_t v = 0;
  for (char ch : s) {
    if (ch < '0' || ch > '9') return std::nullopt;
    v = v * 10 + std::uint64_t(ch - '0');
  }
  return v;
}

/// An env lookup; unset and empty are the same: not set.
std::optional<std::string> env_of(const char* name) {
  const char* v = std::getenv(name);
  if (!v || !*v) return std::nullopt;
  return std::string(v);
}

template <class T>
void env_uint(const char* name, T& out, std::uint64_t min = 0) {
  auto v = env_of(name);
  if (!v) return;
  auto n = parse_uint(trim(*v));
  if (!n || *n < min || *n > std::uint64_t(std::numeric_limits<T>::max()))
    bad_env(name, *v,
            "expected a whole number from " + std::to_string(min) + " to " +
                std::to_string(std::uint64_t(std::numeric_limits<T>::max())));
  out = T(*n);
}

/// Bytes: a number with an optional K, M or G (powers of 1024, KiB/MiB/GiB too).
void env_bytes(const char* name, std::size_t& out) {
  auto v = env_of(name);
  if (!v) return;
  std::string s = trim(*v);
  std::size_t i = 0;
  while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
  auto n = parse_uint(std::string_view(s).substr(0, i));
  std::string unit = s.substr(i);
  for (auto& ch : unit) ch = char(std::toupper(static_cast<unsigned char>(ch)));
  int shift = unit.empty() || unit == "B" ? 0
              : unit == "K" || unit == "KB" || unit == "KIB" ? 10
              : unit == "M" || unit == "MB" || unit == "MIB" ? 20
              : unit == "G" || unit == "GB" || unit == "GIB" ? 30
                                                              : -1;
  if (!n || shift < 0 || *n > (std::numeric_limits<std::size_t>::max() >> shift))
    bad_env(name, *v, "expected a size in bytes, such as 1048576, 512K, 256M or 1G");
  out = std::size_t(*n) << shift;
}

/// A duration: "30s", "500ms", "2m", "1h"; a bare number is seconds.
void env_duration(const char* name, std::chrono::milliseconds& out) {
  auto v = env_of(name);
  if (!v) return;
  std::string s = trim(*v);
  std::size_t i = 0;
  while (i < s.size() && s[i] >= '0' && s[i] <= '9') ++i;
  auto n = parse_uint(std::string_view(s).substr(0, i));
  std::string unit = s.substr(i);
  std::uint64_t ms_per = unit.empty() || unit == "s" ? 1000
                         : unit == "ms"              ? 1
                         : unit == "m"               ? 60'000
                         : unit == "h"               ? 3'600'000
                                                     : 0;
  if (!n || ms_per == 0 || *n > std::uint64_t(1) << 40)
    bad_env(name, *v, "expected a duration such as 30s, 500ms, 2m or 1h (a bare number is seconds)");
  out = std::chrono::milliseconds(std::int64_t(*n * ms_per));
}

void env_bool(const char* name, bool& out) {
  auto v = env_of(name);
  if (!v) return;
  std::string s = trim(*v);
  for (auto& ch : s) ch = char(std::tolower(static_cast<unsigned char>(ch)));
  if (s == "1" || s == "true" || s == "yes" || s == "on") out = true;
  else if (s == "0" || s == "false" || s == "no" || s == "off") out = false;
  else bad_env(name, *v, "expected true or false (1/0, yes/no, on/off)");
}

void env_string(const char* name, std::string& out) {
  if (auto v = env_of(name)) out = trim(*v);
}

/// A comma-separated list; empty items are dropped.
void env_list(const char* name, std::vector<std::string>& out) {
  auto v = env_of(name);
  if (!v) return;
  out.clear();
  std::string_view s = *v;
  while (!s.empty()) {
    auto comma = s.find(',');
    auto item = trim(s.substr(0, comma));
    if (!item.empty()) out.push_back(std::move(item));
    if (comma == std::string_view::npos) break;
    s.remove_prefix(comma + 1);
  }
}

}  // namespace

namespace detail {

void parse_listen(std::string_view listen, std::string& host, std::uint16_t& port) {
  auto fail = [&](std::string_view why) -> void {
    throw std::invalid_argument("listen \"" + std::string(listen) + "\": " + std::string(why));
  };
  std::string_view h, p = listen;
  if (listen.find("://") != std::string_view::npos) fail("expected host:port or a port, not a URL");
  if (!listen.empty() && listen.front() == '[') {
    auto close = listen.find(']');
    if (close == std::string_view::npos || close + 1 >= listen.size() || listen[close + 1] != ':')
      fail("expected [v6-address]:port");
    h = listen.substr(1, close - 1);
    p = listen.substr(close + 2);
  } else if (auto colon = listen.rfind(':'); colon != std::string_view::npos) {
    if (listen.find(':') != colon) fail("an IPv6 address needs brackets: [::1]:8080");
    h = listen.substr(0, colon);
    p = listen.substr(colon + 1);
  }
  auto n = parse_uint(p);
  if (!n || *n > 65535) fail("expected a port from 0 to 65535");
  host = std::string(h);
  port = std::uint16_t(*n);
}

unsigned resolve_workers(unsigned configured, unsigned cores, std::size_t blocking_pool_size) {
  if (configured) return configured;
  return std::max<unsigned>({4u, cores, unsigned(std::min<std::size_t>(blocking_pool_size, 1024))});
}

ServerConfig resolve_server(const Config& cfg, const ServerOverrides& o) {
  ServerConfig s = cfg.server;
  if (!s.listen.empty()) parse_listen(s.listen, s.host, s.port);
  if (o.host) s.host = *o.host;
  if (o.port) s.port = *o.port;
  if (!o.listen.empty()) parse_listen(o.listen, s.host, s.port);
  if (o.tls_cert) s.tls_cert = *o.tls_cert;
  if (o.tls_key) s.tls_key = *o.tls_key;
  if (o.http2) s.http2 = *o.http2;
  if (o.h2_prior_knowledge) s.h2_prior_knowledge = *o.h2_prior_knowledge;
  if (o.workers) s.workers = *o.workers;
  if (o.event_loops) s.event_loops = *o.event_loops;
  s.listen.clear();
  return s;
}

}  // namespace detail

Config Config::from_env() { return from_env(Config{}); }

Config Config::from_env(Config base) {
  Config c = std::move(base);
  if (auto p = env_of("CROCKET_PROFILE")) {
    if (*p == "dev") apply_dev(c);
    else if (*p != "release") bad_env("CROCKET_PROFILE", *p, "unknown profile (use dev or release)");
  }
  auto& s = c.server;
  env_string("CROCKET_HOST", s.host);
  env_uint("CROCKET_PORT", s.port);
  env_string("CROCKET_LISTEN", s.listen);
  if (!s.listen.empty()) {
    try {
      std::string h;
      std::uint16_t port = 0;
      detail::parse_listen(s.listen, h, port);
    } catch (const std::invalid_argument&) {
      bad_env("CROCKET_LISTEN", s.listen, "expected host:port, :port or a port, such as 0.0.0.0:8080 or 8080");
    }
  }
  env_string("CROCKET_TLS_CERT", s.tls_cert);
  env_string("CROCKET_TLS_KEY", s.tls_key);
  env_bool("CROCKET_HTTP2", s.http2);
  env_bool("CROCKET_H2_PRIOR_KNOWLEDGE", s.h2_prior_knowledge);
  env_uint("CROCKET_WORKERS", s.workers);
  env_uint("CROCKET_EVENT_LOOPS", s.event_loops);

  auto& l = c.limits;
  env_bytes("CROCKET_MAX_BODY_BYTES", l.max_body_bytes);
  env_bytes("CROCKET_MAX_BODY_MEMORY", l.max_body_memory);
  env_uint("CROCKET_MAX_IN_FLIGHT", l.max_in_flight, 1);
  env_bytes("CROCKET_MAX_HEADER_BYTES", l.max_header_bytes);
  env_uint("CROCKET_MAX_HEADER_COUNT", l.max_header_count, 1);
  env_uint("CROCKET_MAX_CONNECTIONS", l.max_connections, 1);
  env_uint("CROCKET_MAX_CONNECTIONS_PER_IP", l.max_connections_per_ip);
  env_uint("CROCKET_HTTP2_MAX_STREAMS", l.http2_max_streams, 1);
  env_bytes("CROCKET_ETAG_MAX_BYTES", l.etag_max_bytes);

  env_duration("CROCKET_REQUEST_TIMEOUT", c.timeouts.request);
  env_duration("CROCKET_DRAIN_TIMEOUT", c.timeouts.drain);
  env_duration("CROCKET_LINGER_TIMEOUT", c.timeouts.linger);
  env_duration("CROCKET_IDLE_TIMEOUT", c.timeouts.idle);
  env_duration("CROCKET_IDLE_TRUSTED_TIMEOUT", c.timeouts.idle_trusted);

  env_list("CROCKET_TRUSTED_PROXIES", c.proxy.trusted);
  if (auto v = env_of("CROCKET_PROXY_HEADER")) {
    std::string h = trim(*v);
    for (auto& ch : h) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (h == "x-forwarded-for") c.proxy.header = ProxyHeader::XForwardedFor;
    else if (h == "forwarded") c.proxy.header = ProxyHeader::Forwarded;
    else bad_env("CROCKET_PROXY_HEADER", *v, "expected x-forwarded-for or forwarded");
  }
  env_list("CROCKET_ALLOWED_HOSTS", c.proxy.allowed_hosts);

  env_string("CROCKET_DATABASE_URL", c.database.url);
  env_uint("CROCKET_DATABASE_POOL_SIZE", c.database.pool_size, 1);
  env_duration("CROCKET_DATABASE_POOL_WAIT", c.database.pool_wait);

  env_bool("CROCKET_DEBUG_ROUTES", c.debug_routes);
  env_bool("CROCKET_ADAPTIVE_PLACEMENT", c.adaptive_placement);
  if (auto v = env_of("CROCKET_LOG_LEVEL")) {
    std::string lv = trim(*v);
    for (auto& ch : lv) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (lv == "debug") c.log.level = log::Level::debug;
    else if (lv == "info") c.log.level = log::Level::info;
    else if (lv == "warn") c.log.level = log::Level::warn;
    else if (lv == "error") c.log.level = log::Level::error;
    else bad_env("CROCKET_LOG_LEVEL", *v, "expected debug, info, warn or error");
  }
  if (auto v = env_of("CROCKET_LOG_SAMPLE")) {
    std::string t = trim(*v);
    double d = 0;
    auto r = std::from_chars(t.data(), t.data() + t.size(), d);
    if (t.empty() || r.ec != std::errc() || r.ptr != t.data() + t.size() || !(d >= 0 && d <= 1))
      bad_env("CROCKET_LOG_SAMPLE", *v, "expected a share from 0 to 1, such as 0.1 (1 logs every request)");
    c.log.sample = d;
  }
  env_duration("CROCKET_LOG_SLOW", c.log.slow);
  env_uint("CROCKET_LOG_BUFFER", c.log.buffer, 1);

  env_string("CROCKET_AUTH_ISSUER", c.auth.issuer);
  env_string("CROCKET_AUTH_AUDIENCE", c.auth.audience);
  env_string("CROCKET_AUTH_JWKS", c.auth.jwks);
  env_string("CROCKET_AUTH_SECRET", c.auth.secret);
  env_duration("CROCKET_AUTH_LEEWAY", c.auth.leeway);
  env_string("CROCKET_AUTH_ROLES_CLAIM", c.auth.roles_claim);
  env_duration("CROCKET_AUTH_JWKS_REFRESH", c.auth.jwks_refresh);
  return c;
}

Crocket::Crocket(Config cfg) : core_(std::make_unique<detail::Core>()) {
  core_->config = std::move(cfg);
  core_->log = std::make_shared<log::detail::Hub>(core_->config.log, core_->config.profile == Profile::Dev,
                                                  &core_->stats.log_dropped);
}
Crocket::Crocket(Crocket&&) noexcept = default;
Crocket& Crocket::operator=(Crocket&&) noexcept = default;
Crocket::~Crocket() {
  if (core_) log::detail::clear_default(core_->log.get());
}

void Crocket::flush_logs() const {
  if (core_ && core_->log) core_->log->flush();
}

Crocket& Crocket::mount(std::string_view base, Routes routes, Mode mode) & {
  if (core_->ignited)
    core_->build_errors.push_back("mount(\"" + std::string(base) + "\") after ignite");
  core_->mounts.push_back({std::string(base), std::move(routes), mode});
  return *this;
}

Crocket& Crocket::mount(std::string_view base, files spec) & {
  if (core_->ignited)
    core_->build_errors.push_back("mount(\"" + std::string(base) + "\") after ignite");
  else
    core_->static_files.push_back({std::string(base), std::move(spec)});
  return *this;
}

Crocket& Crocket::configure(Config cfg) & {
  core_->config = std::move(cfg);
  return *this;
}

namespace {

/// The trace id of a W3C traceparent ("00-<32 hex>-<16 hex>-<2 hex>"), or "".
std::string trace_id_of(std::string_view tp) {
  auto hex = [](std::string_view s) {
    return std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
  };
  if (tp.size() < 55 || tp[2] != '-' || tp[35] != '-' || tp[52] != '-') return {};
  auto version = tp.substr(0, 2), trace = tp.substr(3, 32), parent = tp.substr(36, 16), flags = tp.substr(53, 2);
  if (!hex(version) || version == "ff" || !hex(trace) || !hex(parent) || !hex(flags)) return {};
  if (version == "00" && tp.size() != 55) return {};
  if (trace.find_first_not_of('0') == std::string_view::npos || parent.find_first_not_of('0') == std::string_view::npos)
    return {};
  return std::string(trace);
}

}  // namespace

namespace {

bool valid_request_id(std::string_view id) {
  if (id.empty() || id.size() > 128) return false;
  for (char c : id) {
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
              c == '_' || c == '.' || c == ':';
    if (!ok) return false;
  }
  return true;
}

std::string describe(const RouteDef& r) {
  return std::string(http::method_name(r.method)) + " " + r.path + " (" + std::string(r.handler) + ")";
}

/// The dev profile's launch banner: every route, aligned, on stderr.
void print_banner(const Routes& routes) {
  std::size_t width = 0;
  for (auto& r : routes) width = std::max(width, r.path.size());
  std::fprintf(stderr, "crocket: dev profile (error bodies include details; not for production)\n");
  for (auto& r : routes) {
    auto rank = r.rank ? " (rank " + std::to_string(r.rank) + ")" : std::string();
    std::fprintf(stderr, "  %-7s %-*s  %.*s%s\n", http::method_name(r.method).data(), int(width), r.path.c_str(),
                 int(r.handler.size()), r.handler.data(), rank.c_str());
  }
}

/// "helloworld", "acme.billing.v1", or "" (no package).
bool valid_package(std::string_view p) {
  if (p.empty()) return true;
  bool start = true;
  for (char c : p) {
    if (c == '.') {
      if (start) return false;
      start = true;
      continue;
    }
    bool alpha = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    if (!alpha && !(c >= '0' && c <= '9' && !start)) return false;
    start = false;
  }
  return !start;
}

/// gRPC's Timeout: up to 8 digits and a unit (H, M, S, m, u, n).
std::optional<Clock::duration> parse_grpc_timeout(std::string_view t) {
  if (t.size() < 2 || t.size() > 9) return std::nullopt;
  std::int64_t n = 0;
  auto digits = t.substr(0, t.size() - 1);
  auto [p, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), n);
  if (ec != std::errc{} || p != digits.data() + digits.size() || n < 0) return std::nullopt;
  using namespace std::chrono;
  switch (t.back()) {
    case 'H': return duration_cast<Clock::duration>(hours(n));
    case 'M': return duration_cast<Clock::duration>(minutes(n));
    case 'S': return duration_cast<Clock::duration>(seconds(n));
    case 'm': return duration_cast<Clock::duration>(milliseconds(n));
    case 'u': return duration_cast<Clock::duration>(microseconds(n));
    case 'n': return duration_cast<Clock::duration>(nanoseconds(n));
    default: return std::nullopt;
  }
}

RouteDef builtin_route(std::string path, std::string_view handler, detail::Builtin b) {
  RouteDef d;
  d.method = http::Method::Get;
  d.path = std::move(path);
  d.handler = handler;
  d.builtin = b;
  return d;
}

}  // namespace

std::expected<void, IgniteError> Crocket::ignite() {
  auto& c = *core_;
  if (c.ignited) return {};
  std::vector<std::string> errors = c.build_errors;

  // 1. Assemble the route table: mount prefixes + built-ins.
  Routes routes;
  for (auto& [base_in, list, mode] : c.mounts) {
    if (mode == Mode::Grpc) {
      const std::string& package = base_in;
      if (!valid_package(package)) {
        errors.push_back("gRPC mount \"" + package + "\": the first argument of a Mode::Grpc mount is a protobuf "
                         "package such as \"helloworld\" or \"acme.v1\" (or \"\" for none), not a path");
        continue;
      }
      for (auto r : list) {
        if (r.mode != Mode::Grpc) {
          errors.push_back(describe(r) + " is an HTTP route mounted with Mode::Grpc; mount its scope without Mode::Grpc");
          continue;
        }
        r.path = "/" + (package.empty() ? std::string() : package + ".") + std::string(r.service) + "/" +
                 std::string(r.rpc);
        routes.push_back(std::move(r));
      }
      continue;
    }
    std::string base = base_in;
    if (base.empty() || base.front() != '/') {
      errors.push_back("mount base \"" + base + "\" must start with '/'");
      continue;
    }
    if (base.find_first_of("{}") != std::string::npos) {
      errors.push_back("mount base \"" + base + "\" must not contain captures");
      continue;
    }
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    for (auto r : list) {
      if (r.mode == Mode::Grpc) {
        errors.push_back(std::string(r.handler) + " is a [[= grpc::rpc]] method; mount its scope with Mode::Grpc: "
                         ".mount(\"<package>\", reflect_routes<...>(), crocket::Mode::Grpc)");
        continue;
      }
      if (base != "/") r.path = r.path == "/" ? base : base + r.path;
      std::vector<http::Segment> segs;
      if (auto err = http::parse_template(r.path, segs); !err.empty())
        errors.push_back(describe(r) + ": " + err);
      else if (segs.size() > detail::Router::kMaxSegments)
        errors.push_back(describe(r) + ": more than " + std::to_string(detail::Router::kMaxSegments) + " path segments");
      else if (std::ranges::count_if(segs, &http::Segment::capture) > std::ptrdiff_t(Captures::capacity))
        errors.push_back(describe(r) + ": more than " + std::to_string(Captures::capacity) + " captures");
      routes.push_back(std::move(r));
    }
  }
  routes.push_back(builtin_route("/healthz", "crocket::healthz", detail::Builtin::Healthz));
  routes.push_back(builtin_route("/readyz", "crocket::readyz", detail::Builtin::Readyz));
  if (c.config.debug_routes)
    routes.push_back(builtin_route("/__routes", "crocket::routes", detail::Builtin::Routes));

  // 2. Proxies and hosts must be well-formed.
  c.trusted_proxies.clear();
  for (auto& p : c.config.proxy.trusted) {
    if (auto r = detail::parse_ip_range(p)) c.trusted_proxies.push_back(*r);
    else errors.push_back("trusted_proxies entry \"" + p + "\" is not an IP address or CIDR range (\"10.0.0.0/8\")");
  }
  for (auto& h : c.config.proxy.allowed_hosts)
    if (auto why = detail::host_pattern_problem(h); !why.empty())
      errors.push_back("allowed_hosts entry \"" + h + "\" " + why);

  // 3. Every State<T> a route needs must be managed.
  std::set<std::string> seen;
  for (auto& r : routes)
    for (auto& need : r.needs)
      if (!c.state.find(need.key)) {
        auto msg = describe(r) + " requires State<" + std::string(need.name) + ">, but " + std::string(need.name) +
                   " is not managed; add .manage(" + std::string(need.name) + "{...})";
        if (seen.insert(msg).second) errors.push_back(std::move(msg));
      }

  // 4. Same method + same shape + same rank can never be disambiguated.
  std::map<std::tuple<http::Method, std::string, int>, const RouteDef*> shapes;
  for (auto& r : routes) {
    auto key = std::make_tuple(r.method, detail::Router::shape(r.path), r.rank);
    auto [it, inserted] = shapes.emplace(key, &r);
    if (!inserted)
      errors.push_back("route conflict: " + describe(*it->second) + " and " + describe(r) +
                       " match the same requests at rank " + std::to_string(r.rank) +
                       "; give one of them a different rank");
  }

  c.routes = std::move(routes);
  c.placement = std::make_unique<detail::Placement[]>(c.routes.size());
  detail::prepare_static(c, errors);

  // 5. Fairings get the last word. Shield is on unless one is attached already
  // (Shield::none() turns it off); attached last, its on_response runs first.
  if (!std::ranges::any_of(c.fairings, [](auto& f) { return dynamic_cast<detail::FairingModel<Shield>*>(f.get()); }))
    c.fairings.push_back(std::make_unique<detail::FairingModel<Shield>>(Shield{}));
  Ignite ig(c, errors);
  for (auto& f : c.fairings) {
    try {
      f->on_ignite(ig);
    } catch (const std::exception& e) {
      errors.push_back("fairing " + std::string(f->name()) + " threw during ignite: " + e.what());
    }
  }

  if (!errors.empty()) {
    c.routes.clear();
    return std::unexpected(IgniteError{std::move(errors)});
  }
  c.router = std::make_shared<detail::Router>(c.routes);
  c.ignited = true;
  log::detail::set_default(c.log);  // lines logged outside a request go here
  return {};
}

void Crocket::prepare(Request& req) const {
  if (req.request_id.empty()) {
    auto hdr = req.header("x-request-id");
    req.request_id = (hdr && valid_request_id(*hdr)) ? std::string(*hdr) : detail::generate_request_id();
  }
  if (req.trace_id.empty())
    if (auto tp = req.header("traceparent")) req.trace_id = trace_id_of(*tp);
  if (req.deadline.at == Clock::time_point::max()) {
    req.deadline.at = req.received + core_->config.timeouts.request;
    // A gRPC client's deadline can only shorten the configured one.
    if (auto t = req.header("grpc-timeout"))
      if (auto d = parse_grpc_timeout(*t)) req.deadline.at = std::min(req.deadline.at, req.received + *d);
  }
  if (req.scheme.empty()) {  // once: the engine prepares before handle()
    req.remote_addr = req.peer_addr;
    req.scheme = req.tls ? "https" : "http";
    if (!core_->trusted_proxies.empty())
      detail::resolve_client(req, core_->trusted_proxies, core_->config.proxy.header);
  }
  req.state_registry = &core_->state;
  req.dev_profile = core_->config.profile == Profile::Dev;
  req.json_options = core_->config.json;
}

namespace detail {
namespace {

thread_local Exchange* t_exchange = nullptr;

/// Marks the request this thread runs, for current_exchange().
struct ExchangeScope {
  Exchange* prev;
  explicit ExchangeScope(Exchange* ex) : prev(std::exchange(t_exchange, ex)) {}
  ~ExchangeScope() { t_exchange = prev; }
};

/// Resumes tasks when no engine is running (LocalClient, tasks outside requests).
class FallbackPool final : public Executor {
 public:
  FallbackPool() {
    for (int i = 0; i < 4; ++i) threads_.emplace_back([this] { loop(); });
  }
  ~FallbackPool() override {
    {
      std::lock_guard lk(mu_);
      stop_ = true;
    }
    cv_.notify_all();
    for (auto& t : threads_) t.join();
  }
  void post(std::move_only_function<void()> job) override {
    {
      std::lock_guard lk(mu_);
      jobs_.push_back(std::move(job));
    }
    cv_.notify_one();
  }

 private:
  void loop() {
    for (;;) {
      std::move_only_function<void()> job;
      {
        std::unique_lock lk(mu_);
        cv_.wait(lk, [&] { return stop_ || !jobs_.empty(); });
        if (jobs_.empty()) return;
        job = std::move(jobs_.front());
        jobs_.pop_front();
      }
      job();
    }
  }
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<std::move_only_function<void()>> jobs_;
  std::vector<std::thread> threads_;
  bool stop_ = false;
};

Executor& fallback_pool() {
  // Never destroyed: at exit, the sleep_for timer thread may still post to it,
  // and static destructors run in no order the two could agree on.
  static auto* pool = new FallbackPool;
  return *pool;
}

}  // namespace

Executor& fallback_executor() { return fallback_pool(); }

Exchange* current_exchange() noexcept { return t_exchange; }

LoopHold::~LoopHold() {
  auto held = std::chrono::steady_clock::now() - since;
  if (!report || held < kLoopHoldWarning) return;
  // Once per handler: the point is to find it, not to flood the log.
  static std::mutex mu;
  static std::set<std::string_view> warned;
  {
    std::lock_guard lk(mu);
    if (!warned.insert(handler).second) return;
  }
  log::warn("{blocking_handler} held its event loop for {ms} ms, stalling the other connections on it; an async "
            "handler must await, not block (a plain function runs on a worker and may block)",
            handler.empty() ? std::string_view("a fairing") : handler,
            std::chrono::duration_cast<std::chrono::milliseconds>(held).count());
}

void resume_on_worker(Exchange* ex, std::coroutine_handle<> h) {
  if (ex) ex->post(h);
  else fallback_pool().post([h] { h.resume(); });
}

void Exchange::post(std::coroutine_handle<> h) {
  Executor* ex = loop ? loop : app_.core_->executor.load();
  (ex ? *ex : fallback_pool()).post([this, h] {
    // Declared first, so it reports after the scopes end: resume() may finish
    // the request, and then nothing here may touch it.
    std::optional<LoopHold> hold;
    if (loop) hold.emplace(req.handler);
    ExchangeScope current{this};
    log::detail::RequestScope scope{app_.core_->log, &req};
    note_worker_deadline(req.deadline.at);
    h.resume();
  });
}

void Exchange::handler_done() {
  int expected = Running;
  if (state_.compare_exchange_strong(expected, FinishedEarly)) return;  // the pipeline completes it
  app_.complete(this);
}

void respond_exception(std::exception_ptr e, Request& rq, Response& rs) {
  rs = Response{};
  try {
    std::rethrow_exception(e);
  } catch (const ApiError& err) {
    write_error(err, rq, rs);
  } catch (const std::exception& err) {
    write_error(ApiError::internal(std::string("uncaught exception in ") + std::string(rq.handler) + ": " + err.what()),
                rq, rs);
  } catch (...) {
    write_error(ApiError::internal("uncaught non-std exception in " + std::string(rq.handler)), rq, rs);
  }
}

void async_handler_done(Request& rq) { rq.exchange->handler_done(); }

}  // namespace detail

void Crocket::handle_async(Request&& req, std::move_only_function<void(Response&&)> done, detail::Executor* loop) {
  run(new detail::Exchange(*this, std::move(req), std::move(done), loop));
}

bool Crocket::loop_route(http::Method method, std::string_view path, std::string_view accept_encoding) const {
  if (!core_->ignited) return false;
  auto candidates = core_->router->match(method, path);
  if (candidates.empty()) {
    // A disk file can block in open(); embedded bytes can't. A fresh small-file
    // cache hit does not. Matched routes never get here.
    if (detail::static_wants_worker(*core_, method, path, accept_encoding)) return false;
    return true;
  }
  for (const auto* c : candidates)
    if (!runs_on_loop(*c->def)) return false;
  return true;
}

bool Crocket::runs_on_loop(const RouteDef& def) const {
  if (def.builtin != detail::Builtin::None) return false;
  if (def.async) return true;
  if (!core_->config.adaptive_placement || def.may_block) return false;
  return core_->placement[std::size_t(&def - core_->routes.data())].on_loop.load(std::memory_order_relaxed);
}

void detail::Placement::note_worker(std::string_view handler, std::chrono::steady_clock::duration took) {
  if (on_loop.load(std::memory_order_relaxed)) return;
  if (std::chrono::steady_clock::now().time_since_epoch().count() < retry_at.load(std::memory_order_relaxed)) return;
  if (took >= kFast) {
    if (fast_runs.load(std::memory_order_relaxed)) fast_runs.store(0, std::memory_order_relaxed);
    return;
  }
  if (fast_runs.fetch_add(1, std::memory_order_relaxed) + 1 != kPromoteAfter) return;
  on_loop.store(true, std::memory_order_relaxed);
  log::info("{function} runs on the event loops from now on: {runs} runs in a row each took under {limit_us} us",
            handler, kPromoteAfter, std::chrono::microseconds(kFast).count());
}

void detail::Placement::note_loop(std::string_view handler, std::chrono::steady_clock::duration took) {
  if (took <= kSlow) return;  // the common case: nothing to record
  if (took <= kStall) {
    // Slow, but maybe only descheduled: a strike. Enough of them close together is blocking.
    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto since = strikes_since.load(std::memory_order_relaxed);
    if (now - since > std::chrono::steady_clock::duration(kStrikeWindow).count() &&
        strikes_since.compare_exchange_strong(since, now, std::memory_order_relaxed)) {
      strikes.store(1, std::memory_order_relaxed);
      return;
    }
    if (strikes.fetch_add(1, std::memory_order_relaxed) + 1 < kStrikes) return;
  }
  if (!on_loop.exchange(false, std::memory_order_relaxed)) return;  // demoted already
  strikes.store(0, std::memory_order_relaxed);
  auto n = demotions.fetch_add(1, std::memory_order_relaxed) + 1;
  auto wait = kRetryAfter * (1u << std::min(n - 1, 8u));  // 10 s, 20 s, ... about 43 minutes
  fast_runs.store(0, std::memory_order_relaxed);
  retry_at.store((std::chrono::steady_clock::now() + wait).time_since_epoch().count(), std::memory_order_relaxed);
  log::warn("{function} blocked its event loop ({ms} ms, after {slow_runs} slow runs within {window_s} s), stalling "
            "the other connections on it, so it runs on workers again; it may move back after {retry_s} s of fast runs",
            handler, std::chrono::duration_cast<std::chrono::milliseconds>(took).count(),
            took > kStall ? 1u : kStrikes, std::chrono::duration_cast<std::chrono::seconds>(kStrikeWindow).count(),
            std::chrono::duration_cast<std::chrono::seconds>(wait).count());
}

void Crocket::ran_on_worker(const RouteDef& def, std::chrono::steady_clock::duration took) {
  auto& p = core_->placement[std::size_t(&def - core_->routes.data())];
  p.note_worker(def.handler, took);
}

void Crocket::ran_on_loop(const RouteDef& def, std::chrono::steady_clock::duration took) {
  auto& p = core_->placement[std::size_t(&def - core_->routes.data())];
  p.note_loop(def.handler, took);
}

Response Crocket::handle(Request req) {
  // Usually the response is back before handle_async returns: no waiting then.
  enum : int { Pending, Waiting, Delivered };
  std::atomic<int> state{Pending};
  std::binary_semaphore ready{0};
  Response out;
  handle_async(std::move(req), [&](Response&& res) {
    out = std::move(res);
    if (state.exchange(Delivered) == Waiting) ready.release();
  });
  if (state.exchange(Waiting) != Delivered) ready.acquire();
  return out;
}

void Crocket::run(detail::Exchange* ex) {
  Request& req = ex->req;
  Response& res = ex->res;
  req.exchange = ex;
  prepare(req);
  detail::ExchangeScope current{ex};
  log::detail::RequestScope scope{core_->log, &req};  // log lines from here on carry this request
  std::optional<detail::LoopHold> hold;
  if (ex->loop) hold.emplace();
  core_->stats.in_flight.fetch_add(1, std::memory_order_relaxed);

  bool finished = false;
  if (auto host = req.header("host").value_or("");
      !detail::host_allowed(host, core_->config.proxy.allowed_hosts, req.dev_profile)) {
    write_error({400, "host.invalid", "host not allowed", "Host: '" + std::string(host) + "'"}, req, res);
    finished = true;
  }
  for (auto& f : core_->fairings) {
    if (finished) break;
    try {
      if (auto early = f->on_request(req)) {
        res = std::move(*early);
        finished = true;
        break;
      }
    } catch (const std::exception& e) {
      write_error(ApiError::internal("fairing " + std::string(f->name()) + " on_request threw: " + e.what()), req, res);
      finished = true;
      break;
    }
  }
  // Install the request's ramp gate before the handler starts, and publish
  // ramp_done when this call returns. drive()'s frame is still being written
  // until then; a worker that finishes the handler must not resume it yet.
  struct Ramp {
    detail::SyncGate& gate;
    detail::SyncGateInstall installed;
    explicit Ramp(detail::SyncGate& g) : gate(g), installed(&g) {
      gate.owner = std::this_thread::get_id();
      gate.ramp_done.store(false, std::memory_order_relaxed);
    }
    ~Ramp() {
      gate.ramp_done.store(true, std::memory_order_release);
      gate.ramp_done.notify_all();
    }
    Ramp(const Ramp&) = delete;
  };
  bool suspended = false;
  {
    Ramp ramp(ex->ramp);
    suspended = !finished && run_routes(req, res);
  }
  if (!suspended && !finished) warn_if_late(req);
  if (hold) {  // reported now, while the request is certainly alive
    hold->handler = req.handler;
    hold->report = !ex->loop_hold_reported;
    hold.reset();
  }
  if (ex->reroute) {  // after the last use of req here: the worker takes it over
    ex->reroute = false;
    detail::Executor* workers = core_->executor.load();
    (workers ? *workers : detail::fallback_executor()).post([this, ex, queued = Clock::now()] {
      detail::note_queue_wait(queued);
      detail::ExchangeScope current{ex};
      log::detail::RequestScope scope{core_->log, &ex->req};
      if (ex->req.deadline.expired()) {  // nobody would see what the handler did
        core_->stats.abandoned.fetch_add(1, std::memory_order_relaxed);
        label_route(ex->req);
        write_error({504, "deadline.exceeded", "request deadline exceeded", {}}, ex->req, ex->res);
        ex->handler_done();
        return;
      }
      detail::note_worker_deadline(ex->req.deadline.at);
      bool async = false;
      {
        Ramp ramp(ex->ramp);
        async = run_routes(ex->req, ex->res);
      }
      if (async) return;  // its async handler finishes it
      warn_if_late(ex->req);
      ex->handler_done();
    });
  }
  if (suspended && ex->suspend()) return;  // the handler completes it
  complete(ex);
}

void Crocket::label_route(Request& req) const {
  if (req.route || !core_->ignited || req.path.empty()) return;
  auto candidates = core_->router->match(req.method, req.path);
  for (const auto* c : candidates) {
    req.route_template = c->def->path;
    req.route = c->def;
    req.handler = c->def->handler;
    return;
  }
}

void Crocket::warn_if_late(const Request& req) const {
  auto now = Clock::now();
  if (now <= req.deadline.at || req.deadline.at == Clock::time_point::max()) return;
  // The client already has a 504: the handler's thread was busy for nothing.
  auto late = std::chrono::duration_cast<std::chrono::milliseconds>(now - req.deadline.at).count();
  log::warn("the handler returned {late_ms} ms after its request's deadline; long work should stop once "
            "Deadline::expired() (or its stop_token) says so",
            std::int64_t(late));
}

void Crocket::complete(detail::Exchange* ex) {
  std::unique_ptr<detail::Exchange> owned(ex);
  finish(ex->req, ex->res);
  core_->stats.in_flight.fetch_sub(1, std::memory_order_relaxed);
  auto done = std::move(ex->done_);
  Response res = std::move(ex->res);
  owned.reset();  // the request goes before the response is delivered
  done(std::move(res));
}

Response Crocket::reject(Request& req, const ApiError& err) {
  prepare(req);
  // A deadline can pass before (or while) the request is routed: label it with
  // the route it was headed for, not "<unmatched>", so metrics and logs see it.
  if (err.status == 504) label_route(req);
  log::detail::RequestScope scope{core_->log, &req};
  Response res;
  write_error(err, req, res);
  finish(req, res);
  return res;
}

void Crocket::finish(const Request& req, Response& res) {
  // A header built from untrusted input must not split the response.
  auto bad_header = [&]() -> std::optional<std::string> {
    for (auto* hs : {&res.headers, &res.trailers})
      for (auto& [k, v] : *hs)
        if (!http::valid_header_name(k) || !http::valid_header_value(v))
          return http::valid_header_name(k) ? "response header '" + k + "'" : std::string("a response header name");
    return std::nullopt;
  }();
  if (bad_header) {
    res = Response{};
    write_error(ApiError::internal(*bad_header + " contains a character not allowed in HTTP headers (CR, LF, NUL, ...)"),
                req, res);
  }
  if (!detail::stamped(req)) detail::stamp_request(req, Clock::now());
  res.headers.set("x-request-id", req.request_id);
  detail::conditional(req, res, core_->config.limits.etag_max_bytes);
  auto& fs = core_->fairings;
  for (auto it = fs.rbegin(); it != fs.rend(); ++it) {
    try {
      (*it)->on_response(req, res);
    } catch (const std::exception& e) {
      log::error("fairing {fairing} on_response threw: {error}", (*it)->name(), std::string_view(e.what()));
    }
  }
}

bool Crocket::run_routes(Request& req, Response& res) {
  if (!core_->ignited) {
    write_error(ApiError::internal("request handled before ignite"), req, res);
    return false;
  }
  auto candidates = core_->router->match(req.method, req.path);
  bool forwarded = false;
  std::string forward_detail;
  for (const auto* cand : candidates) {
    const RouteDef& def = *cand->def;
    if (req.exchange && req.exchange->loop && !runs_on_loop(def)) {
      // On an event loop, but this handler may block (a fairing rewrote the
      // request, or an async candidate forwarded): run() routes it again on a worker.
      req.exchange->loop = nullptr;
      req.exchange->reroute = true;
      return true;
    }
    req.route_template = def.path;
    req.route = &def;
    req.handler = def.handler;
    req.captures = candidates.captures(*cand);
    // A segment keeps '/' and '%' escaped (normalize_path); the handler gets the text.
    if (req.decoded_captures) req.decoded_captures->clear();
    for (std::size_t i = 0; i < req.captures.size(); ++i) {
      if (req.captures[i].find('%') == std::string_view::npos) continue;
      if (!req.decoded_captures) {
        req.decoded_captures = std::make_shared<std::vector<std::string>>();
        req.decoded_captures->reserve(Captures::capacity);  // never reallocates under the views
      }
      req.decoded_captures->push_back(detail::percent_decode(req.captures[i], false));
      req.captures.set(i, req.decoded_captures->back());
    }
    if (def.builtin != detail::Builtin::None) {
      res = builtin(def.builtin, req);
      return false;
    }

    res = Response{};
    try {
      // A plain function is timed, to learn where it should run (adaptive placement).
      bool timed = core_->config.adaptive_placement && !def.async && !def.may_block;
      auto started = timed ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
      auto out = def.invoke(req, res);
      if (timed && out.kind != detail::Outcome::Forward) {
        auto ended = std::chrono::steady_clock::now();
        detail::stamp_request(req, ended);  // Logger and Metrics time the request with this read
        auto took = ended - started;
        if (req.exchange && req.exchange->loop) {
          req.exchange->loop_hold_reported = true;  // ran_on_loop reports a slow run
          ran_on_loop(def, took);
        } else {
          ran_on_worker(def, took);
        }
      }
      if (out.kind == detail::Outcome::Async) return true;
      if (out.kind == detail::Outcome::Done) return false;
      if (out.kind == detail::Outcome::Forward) {
        forwarded = true;
        forward_detail = std::string(req.handler) + ": " + out.detail;
        continue;
      }
      res = Response{};
      write_error(out.error, req, res);
      res.failure_kind = out.failure_kind;
      return false;
    } catch (...) {
      detail::respond_exception(std::current_exception(), req, res);
      return false;
    }
  }

  res = Response{};
  if (forwarded) {
    write_error(ApiError{404, "path.invalid", "not found", forward_detail}, req, res);
    res.failure_kind = "path";
    return false;
  }
  req.route_template = {};
  req.route = nullptr;
  req.handler = {};
  if (grpc::is_grpc_request(req)) {
    write_error(grpc::error(grpc::Code::Unimplemented, "grpc.unimplemented", "unknown method " + req.path), req, res);
    return false;
  }
  auto allowed = core_->router->allowed(req.path);
  if (!allowed.empty()) {
    std::string allow;
    for (auto m : allowed) {
      if (!allow.empty()) allow += ", ";
      allow += http::method_name(m);
    }
    write_error(ApiError{405, "method.not_allowed", "method not allowed", {}}, req, res);
    res.headers.set("allow", allow);
    return false;
  }
  if (req.method == http::Method::Get || req.method == http::Method::Head) {
    // On an event loop, a disk mount has to move to a worker before open().
    // loop_route usually did that already; a fairing may have rewritten the path since.
    if (req.exchange && req.exchange->loop &&
        detail::static_wants_worker(*core_, req.method, req.path, req.header("accept-encoding").value_or(""))) {
      req.exchange->loop = nullptr;
      req.exchange->reroute = true;
      return true;
    }
    if (detail::serve_static(*core_, req, res)) return false;
  }
  write_error(ApiError::not_found(), req, res);
  return false;
}

Response Crocket::builtin(detail::Builtin b, Request& /*req*/) {
  Response res;
  res.set_content_type("application/json");
  res.headers.set("cache-control", "no-store");
  switch (b) {
    case detail::Builtin::Healthz:
      res.body = R"({"status":"ok"})";
      break;
    case detail::Builtin::Readyz: {
      if (core_->stats.draining.load()) {
        res.status = 503;
        res.error_code = "server.draining";
        res.body = R"({"status":"draining"})";
        break;
      }
      bool ok = true;
      std::string checks;
      for (auto& rc : core_->ready_checks) {
        bool pass = false;
        try {
          pass = rc.check(core_->state.find(rc.key));
        } catch (...) {
        }
        ok = ok && pass;
        if (!checks.empty()) checks += ',';
        json::write_string(checks, rc.name);
        checks += pass ? R"(:"ok")" : R"(:"fail")";
      }
      res.status = ok ? 200 : 503;
      if (!ok) res.error_code = "not_ready";
      res.body = std::string(R"({"status":)") + (ok ? R"("ready")" : R"("not_ready")") + R"(,"checks":{)" + checks + "}}";
      break;
    }
    case detail::Builtin::Routes: {
      std::string& o = res.body;
      o = "[";
      bool first = true;
      for (auto& r : core_->routes) {
        if (!first) o += ',';
        first = false;
        o += R"({"method":)";
        json::write_string(o, http::method_name(r.method));
        o += R"(,"path":)";
        json::write_string(o, r.path);
        o += R"(,"handler":)";
        json::write_string(o, r.handler);
        o += R"(,"rank":)" + std::to_string(r.rank);
        o += R"(,"runs_on":)";
        o += runs_on_loop(r) ? R"("event loop")" : R"("workers")";
        o += R"(,"params":[)";
        for (std::size_t i = 0; i < r.params.size(); ++i) {
          if (i) o += ',';
          o += R"({"name":)";
          json::write_string(o, r.params[i].name);
          o += R"(,"source":)";
          json::write_string(o, r.params[i].source);
          o += R"(,"type":)";
          json::write_string(o, r.params[i].type);
          o += '}';
        }
        o += "]}";
      }
      o += ']';
      break;
    }
    case detail::Builtin::None:
      break;
  }
  return res;
}

int Crocket::launch(ServerOverrides overrides) {
  auto ig = ignite();
  std::vector<std::string> problems = ig ? std::vector<std::string>{} : ig.error().problems;
  ServerConfig opts;
  try {
    opts = detail::resolve_server(core_->config, overrides);
  } catch (const std::invalid_argument& e) {
    problems.push_back(e.what());
  }
  bool tls = !opts.tls_cert.empty() || !opts.tls_key.empty();
  if (tls) {
    if (opts.tls_cert.empty() || opts.tls_key.empty())
      problems.push_back("TLS needs both tls_cert and tls_key");
    for (auto* f : {&opts.tls_cert, &opts.tls_key})
      if (!f->empty() && !std::ifstream(*f).good()) problems.push_back("TLS file not readable: " + *f);
  }
  if (!problems.empty()) {
    std::fprintf(stderr, "%s\n", IgniteError{problems}.message().c_str());
    return 1;
  }
  bool dev = core_->config.profile == Profile::Dev;
  if (opts.host.empty()) opts.host = dev ? "127.0.0.1" : "0.0.0.0";
  if (dev) print_banner(core_->routes);
  return detail::run_engine(*this, opts);
}

namespace detail {
void shut_down(Crocket& app) {
  auto& fs = app.core().fairings;
  for (auto it = fs.rbegin(); it != fs.rend(); ++it) {
    try {
      (*it)->on_shutdown();
    } catch (const std::exception& e) {
      std::fprintf(stderr, "crocket: fairing on_shutdown threw: %s\n", e.what());
    }
  }
  app.core().state.clear();
  app.flush_logs();
}
}  // namespace detail

// ---- LocalClient -------------------------------------------------------------

LocalClient::LocalClient(Crocket& app) : app_(app) {
  if (auto r = app_.ignite(); !r) throw std::runtime_error(r.error().message());
}

LocalClient::Call LocalClient::grpc(std::string_view path, std::string_view message) {
  Call c{app_, http::Method::Post, path};
  c.header("content-type", "application/grpc").header("te", "trailers").body(grpc::frame(message));
  return c;
}

LocalClient::Call::Call(Crocket& app, http::Method m, std::string_view target) : app_(app) {
  req_.method = m;
  req_.method_text = http::method_name(m);
  auto q = target.find('?');
  req_.path = detail::normalize_path(target.substr(0, q)).value_or(std::string());  // "": 400, as the engine
  if (q != std::string_view::npos) req_.query = detail::parse_query(target.substr(q + 1));
  req_.received = Clock::now();
}

}  // namespace crocket
