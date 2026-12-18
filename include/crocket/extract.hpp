#pragma once
// Two kinds of handler parameters:
//
//   * Path parameters: `{name}` in the route binds to the parameter `name`.
//     Its type must specialize FromParam<T>. A parse failure forwards to the
//     next ranked route, and ends in 404 path.invalid if none accepts.
//
//   * Extractors: every other parameter. Its type must specialize
//     FromRequest<T>:
//       static constexpr std::string_view kind;        // "json", "auth", ...
//       static constexpr bool consumes_body;            // at most one per route
//       static std::expected<T, ApiError> extract(Request&);
//       static void state_deps(std::vector<detail::StateDep>&);   // optional
//     Declared state dependencies are verified at ignite.

#include "crocket/json.hpp"
#include "crocket/request.hpp"
#include "crocket/state.hpp"

#include <charconv>
#include <cmath>
#include <concepts>
#include <expected>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace crocket {

// ---- path parameters --------------------------------------------------------

template <class T>
struct FromParam;  // undefined: type cannot bind to a path capture

template <>
struct FromParam<std::string_view> {
  // Views into Request::path, which outlives the handler call.
  static std::optional<std::string_view> parse(std::string_view s) { return s; }
};
template <>
struct FromParam<std::string> {
  static std::optional<std::string> parse(std::string_view s) { return std::string(s); }
};
template <>
struct FromParam<bool> {
  static std::optional<bool> parse(std::string_view s) {
    if (s == "true") return true;
    if (s == "false") return false;
    return std::nullopt;
  }
};
template <class T>
  requires(std::is_integral_v<T> && !std::is_same_v<T, bool>)
struct FromParam<T> {
  // Parsed as a number even for 8-bit types: "/age/7" means 7, not '7'.
  static std::optional<T> parse(std::string_view s) {
    using Wide = std::conditional_t<std::is_signed_v<T>, long long, unsigned long long>;
    if (s.empty() || s.front() == '+') return std::nullopt;
    Wide w{};
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), w);
    if (ec != std::errc() || p != s.data() + s.size()) return std::nullopt;
    if (w < static_cast<Wide>(std::numeric_limits<T>::min()) ||
        w > static_cast<Wide>(std::numeric_limits<T>::max()))
      return std::nullopt;
    return static_cast<T>(w);
  }
};
template <class T>
  requires std::is_floating_point_v<T>
struct FromParam<T> {
  static std::optional<T> parse(std::string_view s) {
    T v{};
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || ec != std::errc() || p != s.data() + s.size()) return std::nullopt;
    if (!std::isfinite(v)) return std::nullopt;  // from_chars takes "nan" and "inf"; a path or query value may not
    return v;
  }
};

template <class T>
concept PathParam = requires(std::string_view s) {
  { FromParam<T>::parse(s) } -> std::same_as<std::optional<T>>;
};

// ---- extractors -------------------------------------------------------------

template <class T>
struct FromRequest;  // undefined: unknown parameter types do not compile

template <class T>
concept Extractor = requires(Request& r) {
  { FromRequest<T>::extract(r) } -> std::same_as<std::expected<T, ApiError>>;
  { FromRequest<T>::kind } -> std::convertible_to<std::string_view>;
  { FromRequest<T>::consumes_body } -> std::convertible_to<bool>;
};

namespace detail {
template <class T>
void collect_state_deps(std::vector<StateDep>& out) {
  if constexpr (requires { FromRequest<T>::state_deps(out); }) FromRequest<T>::state_deps(out);
}
inline bool is_json_media_type(std::string_view ct) {
  auto semi = ct.find(';');
  auto mt = ct.substr(0, semi);
  while (!mt.empty() && mt.back() == ' ') mt.remove_suffix(1);
  if (Headers::iequals(mt, "application/json")) return true;
  return mt.size() > 5 && Headers::iequals(mt.substr(mt.size() - 5), "+json");
}
}  // namespace detail

/// State<T>: managed singleton. Missing .manage(T) fails at ignite.
template <class T>
struct FromRequest<State<T>> {
  static constexpr std::string_view kind = "state";
  static constexpr bool consumes_body = false;
  /// A handler taking it may wait (a Pool's checkout): it stays on workers
  /// (see Config::adaptive_placement). Types opt in with `crocket_may_block`.
  static constexpr bool may_block = requires { T::crocket_may_block; };
  static std::expected<State<T>, ApiError> extract(Request& r) {
    // Ignite guarantees presence; the null check guards misuse outside Crocket.
    T* p = r.state_registry ? r.state_registry->template get<T>() : nullptr;
    if (!p) return std::unexpected(ApiError::internal("State<T> requested but not managed"));
    return State<T>(*p);
  }
  static void state_deps(std::vector<detail::StateDep>& out) { out.push_back(detail::state_dep<T>()); }
};

/// Json<T>: parses the body. 415 on a non-JSON content type, 422 json.invalid
/// on missing/malformed JSON or a shape mismatch.
namespace detail {

consteval bool has_from_path(std::meta::info member) {
  return !std::meta::annotations_of_with_type(member, ^^json::FromPath).empty();
}

/// Applies [[= json::from_path]] members of the top-level body struct T.
template <class T>
std::expected<void, ApiError> apply_from_path(const Request& rq, T& value) {
  if constexpr (std::is_class_v<T> && std::is_aggregate_v<T>) {
    constexpr auto ctx = std::meta::access_context::current();
    template for (constexpr auto m : std::define_static_array(std::meta::nonstatic_data_members_of(^^T, ctx))) {
      if constexpr (has_from_path(m)) {
        using M = [:std::meta::remove_cvref(std::meta::type_of(m)):];
        constexpr std::string_view name = std::meta::identifier_of(m);
        static_assert(json::is_optional<M>::value,
                      std::string("crocket: [[= json::from_path]] member '") + std::string(name) + "' of " +
                          std::string(std::meta::display_string_of(^^T)) +
                          " must be std::optional<P>: it is absent on routes without a {" + std::string(name) +
                          "} capture");
        using P = typename M::value_type;
        static_assert(PathParam<P>, std::string("crocket: [[= json::from_path]] member '") + std::string(name) +
                                        "' has type " + std::string(std::meta::display_string_of(^^P)) +
                                        ", which cannot be parsed from a path segment (no FromParam)");
        static_assert(std::equality_comparable<P>,
                      std::string("crocket: [[= json::from_path]] member '") + std::string(name) +
                          "' must be equality-comparable to check it against the URL");

        auto& field = value.[:m:];
        if (auto raw = rq.capture(name)) {
          auto from_url = FromParam<P>::parse(*raw);
          if (!from_url)
            return std::unexpected(ApiError{404, "path.invalid", "not found",
                                            "capture {" + std::string(name) + "} = '" + std::string(*raw) +
                                                "' is not a valid value for body field '" + std::string(name) + "'"});
          if (field && !(*field == *from_url))
            return std::unexpected(ApiError::unprocessable(
                "json.path_mismatch", "field '" + std::string(name) + "' in the body does not match {" +
                                          std::string(name) + "} in the URL"));
          field = std::move(*from_url);
        } else if (field) {
          return std::unexpected(ApiError::unprocessable(
              "json.read_only", "field '" + std::string(name) + "' is assigned by the server and must not be sent"));
        }
      }
    }
  }
  return {};
}

}  // namespace detail

template <class T>
struct FromRequest<Json<T>> {
  static constexpr std::string_view kind = "json";
  static constexpr bool consumes_body = true;
  static std::expected<Json<T>, ApiError> extract(Request& r) {
    if (auto ct = r.header("content-type"); ct && !detail::is_json_media_type(*ct))
      return std::unexpected(ApiError{415, "json.unsupported_media_type",
                                      "expected content-type application/json", std::string(*ct)});
    if (r.body.empty())
      return std::unexpected(ApiError::unprocessable("json.invalid", "request body is empty; expected JSON"));
    Json<T> out{};
    if (auto ok = json::read(r.body, out.value, r.json_options); !ok) return std::unexpected(to_api_error(ok.error()));
    if (auto ok = detail::apply_from_path(r, out.value); !ok) return std::unexpected(std::move(ok.error()));
    return out;
  }

  static ApiError to_api_error(json::Error& e) {
    using enum json::Errc;
    std::string_view code = e.code == unknown_field   ? "json.unknown_field"
                            : e.code == duplicate_key ? "json.duplicate_key"
                            : e.code == limit         ? "json.limit_exceeded"
                            : e.code == validation    ? "json.validation"
                                                      : "json.invalid";
    ApiError err = ApiError::unprocessable(code, e.describe());
    if (e.code == validation) err.errors = std::move(e.errors);
    else if (e.code != syntax) err.errors.push_back({std::move(e.pointer), std::move(e.message)});
    return err;
  }
};

namespace detail {
inline bool string_in(const std::vector<std::string>& v, std::string_view s) {
  for (auto& x : v)
    if (x == s) return true;
  return false;
}
inline std::uint64_t token_fingerprint(std::string_view s) {
  std::uint64_t h = 14695981039346656037ull;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h == 0 ? 1 : h;
}
}  // namespace detail

/// Authenticated principal. Write `Auth<>` (that is, `Auth<void>`): subject and
/// scopes, as before. `Auth<T>` also carries `claims`, read from the verified
/// token payload with the same reflection as `Json<T>`. A claim `T` does not
/// declare is ignored, including when `Config::json.deny_unknown_fields` is on:
/// a token is not a request body. `[[= json::deny_unknown_fields]]` on `T` still
/// rejects an unknown claim. A class template needs the `<>` in a parameter.
/// Requires a managed Authenticator.
template <class Claims = void>
struct Auth {
  std::string subject;
  std::vector<std::string> scopes = {};
  /// Roles the verifier took from its roles claim. `auth::require` reads these.
  /// A custom Authenticator may set them; an empty list means no roles.
  std::vector<std::string> roles = {};
  [[nodiscard]] bool has_scope(std::string_view s) const { return detail::string_in(scopes, s); }
  [[nodiscard]] bool has_role(std::string_view s) const { return detail::string_in(roles, s); }
};

template <class Claims>
  requires(!std::is_void_v<Claims>)
struct Auth<Claims> {
  std::string subject;
  std::vector<std::string> scopes = {};
  std::vector<std::string> roles = {};
  Claims claims{};
  [[nodiscard]] bool has_scope(std::string_view s) const { return detail::string_in(scopes, s); }
  [[nodiscard]] bool has_role(std::string_view s) const { return detail::string_in(roles, s); }
};

/// Verifies bearer tokens. Manage one: `.manage(Authenticator{verify_fn})`.
/// The verifier returns Auth, or an ApiError (401 auth.expired, auth.invalid,
/// and the codes crocket::auth adds). It runs on the worker thread. A verifier
/// that waits on the network blocks that worker; crocket::auth does not.
class Authenticator {
 public:
  using Verify = std::function<std::expected<Auth<>, ApiError>(std::string_view token)>;
  /// A verifier that also hands back the payload object, so Auth<T> can read claims.
  /// `claims_json` empty means this principal has no structured claims.
  struct Verified {
    Auth<> auth;
    std::string claims_json;
  };
  using VerifyClaims = std::function<std::expected<Verified, ApiError>(std::string_view token)>;

  explicit Authenticator(Verify v) : verify_(std::move(v)) {}
  explicit Authenticator(VerifyClaims v) : claims_(std::move(v)) {}

  [[nodiscard]] std::expected<Auth<>, ApiError> verify(std::string_view token) const {
    auto full = verify_claims(token);
    if (!full) return std::unexpected(std::move(full.error()));
    return std::move(full->auth);
  }
  [[nodiscard]] std::expected<Verified, ApiError> verify_claims(std::string_view token) const {
    if (claims_) return claims_(token);
    auto auth = verify_(token);
    if (!auth) return std::unexpected(std::move(auth.error()));
    return Verified{std::move(*auth), {}};
  }

 private:
  Verify verify_;
  VerifyClaims claims_;
};

namespace detail {
inline std::expected<std::string_view, ApiError> bearer_token(const Request& r) {
  auto h = r.header("authorization");
  if (!h || h->empty()) return std::unexpected(ApiError::unauthorized("auth.missing", "missing bearer token"));
  constexpr std::string_view scheme = "bearer ";
  if (h->size() <= scheme.size() || !Headers::iequals(h->substr(0, scheme.size()), scheme))
    return std::unexpected(ApiError::unauthorized("auth.invalid", "authorization must use the Bearer scheme"));
  return h->substr(scheme.size());
}

/// Verifies the request's bearer token once and caches the principal on it.
inline std::expected<void, ApiError> load_bearer(Request& r) {
  auto token = bearer_token(r);
  if (!token) return std::unexpected(std::move(token.error()));
  auto fp = token_fingerprint(*token);
  if (r.bearer_material.fingerprint == fp && r.bearer_material.token_size == token->size()) {
    r.subject = r.bearer_material.subject;
    return {};
  }
  auto* verifier = r.state_registry ? r.state_registry->get<Authenticator>() : nullptr;
  if (!verifier) return std::unexpected(ApiError::internal("Auth used without a managed Authenticator"));
  auto full = verifier->verify_claims(*token);
  if (!full) return std::unexpected(std::move(full.error()));
  r.bearer_material.fingerprint = fp;
  r.bearer_material.token_size = token->size();
  r.bearer_material.subject = full->auth.subject;
  r.bearer_material.scopes = std::move(full->auth.scopes);
  r.bearer_material.roles = std::move(full->auth.roles);
  r.bearer_material.claims_json = std::move(full->claims_json);
  r.subject = r.bearer_material.subject;
  return {};
}
}  // namespace detail

template <class Claims>
struct FromRequest<Auth<Claims>> {
  static constexpr std::string_view kind = "auth";
  static constexpr bool consumes_body = false;
  static std::expected<Auth<Claims>, ApiError> extract(Request& r) {
    if (auto ok = detail::load_bearer(r); !ok) return std::unexpected(std::move(ok.error()));
    Auth<Claims> out;
    out.subject = r.bearer_material.subject;
    out.scopes = r.bearer_material.scopes;
    out.roles = r.bearer_material.roles;
    if constexpr (!std::is_void_v<Claims>) {
      if (r.bearer_material.claims_json.empty()) {
        ApiError e = ApiError::unauthorized("auth.claims", "token claims do not match this route");
        e.detail = "verifier did not provide claim JSON";
        return std::unexpected(std::move(e));
      }
      // iss, exp, scope and the issuer's own claims are not a request body.
      // Config::json.deny_unknown_fields stays off. An annotation on Claims,
      // including on a nested struct, still rejects unknown members. The other
      // ReadOptions (depth, sizes) still come from the request.
      auto opts = r.json_options;
      opts.deny_unknown_fields = false;
      if (auto ok = json::read(r.bearer_material.claims_json, out.claims, opts); !ok) {
        ApiError e = ApiError::unauthorized("auth.claims", "token claims do not match this route");
        e.detail = ok.error().describe();
        return std::unexpected(std::move(e));
      }
    }
    return out;
  }
  static void state_deps(std::vector<detail::StateDep>& out) { out.push_back(detail::state_dep<Authenticator>()); }
};

namespace auth {

/// Roles a route demands. Produced by auth::require (every role) and auth::any_of
/// (any one role). `packed` is the names separated by newlines, in static storage.
struct RoleCheck {
  const char* packed = nullptr;
  unsigned count = 0;
  bool all = true;
  constexpr bool operator==(const RoleCheck&) const = default;
};

template <class F>
void for_each_role(const RoleCheck& check, F&& fn) {
  if (!check.packed || check.count == 0) return;
  std::string_view s = check.packed;
  for (unsigned i = 0; i < check.count && !s.empty(); ++i) {
    auto nl = s.find('\n');
    fn(s.substr(0, nl));
    if (nl == std::string_view::npos) break;
    s.remove_prefix(nl + 1);
  }
}

namespace detail {
template <std::size_t... N>
consteval RoleCheck make_role_check(bool all, const char (&...name)[N]) {
  std::string packed;
  unsigned count = 0;
  auto add = [&](std::string_view role) {
    if (role.empty() || role.find('\n') != std::string_view::npos)
      throw std::meta::exception(u8"crocket: a role name must be one non-empty line", ^^RoleCheck);
    if (count) packed += '\n';
    packed += role;
    ++count;
  };
  (add(std::string_view(name, N - 1)), ...);
  return RoleCheck{std::define_static_string(packed), count, all};
}
}  // namespace detail

/// Every listed role must be on the token (`auth::require("admin", "ops")`).
/// `requires` is a C++ keyword, so the annotation is spelled `require`.
/// No arguments means any authenticated caller.
template <std::size_t... N>
consteval RoleCheck require(const char (&...name)[N]) {
  return detail::make_role_check(true, name...);
}

/// At least one listed role (`auth::any_of("admin", "ops")`).
template <std::size_t... N>
consteval RoleCheck any_of(const char (&...name)[N]) {
  return detail::make_role_check(false, name...);
}

/// 403 auth.forbidden when a verified principal lacks the route's roles.
/// nullopt when the check passes (including a check that names no roles).
inline std::optional<ApiError> denied(const Auth<>& auth, const RoleCheck& need) {
  if (need.count == 0) return std::nullopt;
  bool matched = false;
  unsigned seen = 0;
  std::string missing;
  for_each_role(need, [&](std::string_view role) {
    ++seen;
    if (auth.has_role(role)) matched = true;
    else if (missing.empty()) missing = std::string(role);
  });
  if (seen == 0) return std::nullopt;
  if (need.all) {
    if (missing.empty()) return std::nullopt;
  } else if (matched) {
    return std::nullopt;
  }
  ApiError e = ApiError::forbidden("auth.forbidden", "missing required role");
  e.detail = need.all ? "missing role " + missing : "none of the roles in auth::any_of";
  return e;
}

}  // namespace auth

namespace detail {
/// Runs the route's auth::require / auth::any_of annotation, if it has one.
/// The caller skips the call when the function has no such annotation.
template <std::meta::info Fn>
std::optional<ApiError> role_gate(Request& rq) {
  constexpr auto anns = std::define_static_array(std::meta::annotations_of_with_type(Fn, ^^auth::RoleCheck));
  if constexpr (anns.size() == 0) {
    return std::nullopt;
  } else {
    constexpr auth::RoleCheck need = std::meta::extract<auth::RoleCheck>(anns[0]);
    auto auth = FromRequest<Auth<>>::extract(rq);
    if (!auth) return std::move(auth.error());
    return auth::denied(*auth, need);
  }
}
}  // namespace detail

/// Deadline / cancellation for blocking work in handlers.
template <>
struct FromRequest<Deadline> {
  static constexpr std::string_view kind = "deadline";
  static constexpr bool consumes_body = false;
  static std::expected<Deadline, ApiError> extract(Request& r) { return r.deadline; }
};

/// The request id (from X-Request-Id, or generated).
struct RequestId {
  std::string value;
};
template <>
struct FromRequest<RequestId> {
  static constexpr std::string_view kind = "request_id";
  static constexpr bool consumes_body = false;
  static std::expected<RequestId, ApiError> extract(Request& r) { return RequestId{r.request_id}; }
};

/// The client: its address and the scheme it connected with, as trusted
/// proxies report them (Config::trusted_proxies); otherwise the connection's.
struct Client {
  std::string addr;         // "203.0.113.9"
  std::string_view scheme;  // "https" or "http"
};
template <>
struct FromRequest<Client> {
  static constexpr std::string_view kind = "client";
  static constexpr bool consumes_body = false;
  static std::expected<Client, ApiError> extract(Request& r) { return Client{r.remote_addr, r.scheme}; }
};

/// Query<T>: maps query parameters onto the public members of aggregate T by
/// name. Members parse with FromParam; std::optional members may be absent.
/// Failures are 422 query.invalid.
template <class T>
struct Query {
  T value;
  T* operator->() { return &value; }
  const T* operator->() const { return &value; }
  T& operator*() { return value; }
};

/// A string literal as a template argument: Header<"x-api-key">.
template <std::size_t N>
struct FixedString {
  char data[N]{};
  consteval FixedString(const char (&s)[N]) {
    for (std::size_t i = 0; i < N; ++i) data[i] = s[i];
  }
  [[nodiscard]] constexpr std::string_view view() const { return {data, N - 1}; }
};

namespace detail {
consteval bool is_header_name(std::string_view s) {
  if (s.empty()) return false;
  for (char c : s) {  // RFC 9110 token characters
    bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
              std::string_view("!#$%&'*+-.^_`|~").contains(c);
    if (!ok) return false;
  }
  return true;
}
}  // namespace detail

/// Header<"name", T>: the value of request header `name` (case-insensitive),
/// parsed with FromParam<T>. T = std::optional<U> makes the header optional.
/// A missing required header is 400 header.missing; a value that does not
/// parse is 400 header.invalid.
template <FixedString Name, class T = std::string>
struct Header {
  static_assert(detail::is_header_name(Name.view()), "crocket: Header<\"name\">: not a valid HTTP header name");
  static constexpr std::string_view name = Name.view();

  T value;
  T* operator->() { return &value; }
  const T* operator->() const { return &value; }
  T& operator*() { return value; }
  const T& operator*() const { return value; }
};

template <FixedString Name, class T>
struct FromRequest<Header<Name, T>> {
  static constexpr std::string_view kind = "header";
  static constexpr bool consumes_body = false;
  static std::expected<Header<Name, T>, ApiError> extract(Request& r) {
    constexpr std::string_view name = Name.view();
    auto raw = r.header(name);
    if constexpr (json::is_optional<T>::value) {
      using Inner = typename T::value_type;
      static_assert(PathParam<Inner>, "Header<\"name\", T> type must be parseable with FromParam");
      if (!raw) return Header<Name, T>{std::nullopt};
      auto v = FromParam<Inner>::parse(*raw);
      if (!v) return bad(*raw);
      return Header<Name, T>{std::move(*v)};
    } else {
      static_assert(PathParam<T>, "Header<\"name\", T> type must be parseable with FromParam");
      if (!raw)
        return std::unexpected(
            ApiError::bad_request("header.missing", "missing required header '" + std::string(name) + "'"));
      auto v = FromParam<T>::parse(*raw);
      if (!v) return bad(*raw);
      return Header<Name, T>{std::move(*v)};
    }
  }

 private:
  static std::unexpected<ApiError> bad(std::string_view raw) {
    return std::unexpected(ApiError{400, "header.invalid",
                                    "header '" + std::string(Name.view()) + "' is not valid",
                                    "value: '" + std::string(raw) + "'"});
  }
};

template <class T>
  requires std::is_aggregate_v<T>
struct FromRequest<Query<T>> {
  static constexpr std::string_view kind = "query";
  static constexpr bool consumes_body = false;
  static std::expected<Query<T>, ApiError> extract(Request& r) {
    Query<T> out{};
    constexpr auto ctx = std::meta::access_context::current();
    template for (constexpr auto m : std::define_static_array(std::meta::nonstatic_data_members_of(^^T, ctx))) {
      using M = [:std::meta::type_of(m):];
      constexpr std::string_view name = std::meta::identifier_of(m);
      auto raw = r.query_param(name);
      if constexpr (json::is_optional<M>::value) {
        using Inner = typename M::value_type;
        static_assert(PathParam<Inner>, "Query<T> member type must be parseable with FromParam");
        if (raw) {
          auto v = FromParam<Inner>::parse(*raw);
          if (!v) return bad(name);
          out.value.[:m:] = std::move(*v);
        }
      } else {
        static_assert(PathParam<M>, "Query<T> member type must be parseable with FromParam");
        if (!raw) {
          if constexpr (!std::meta::has_default_member_initializer(m))
            return std::unexpected(ApiError::unprocessable(
                "query.invalid", "missing query parameter '" + std::string(name) + "'"));
        } else {
          auto v = FromParam<M>::parse(*raw);
          if (!v) return bad(name);
          out.value.[:m:] = std::move(*v);
        }
      }
    }
    return out;
  }

 private:
  static std::unexpected<ApiError> bad(std::string_view name) {
    return std::unexpected(
        ApiError::unprocessable("query.invalid", "query parameter '" + std::string(name) + "' is not valid"));
  }
};

}  // namespace crocket
