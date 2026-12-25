# crocket

[![CI](https://github.com/sean3z/crocket/actions/workflows/ci.yml/badge.svg?branch=main)](https://github.com/sean3z/crocket/actions/workflows/ci.yml) [![CodeQL](https://github.com/sean3z/crocket/actions/workflows/codeql.yml/badge.svg?branch=main)](https://github.com/sean3z/crocket/actions/workflows/codeql.yml) [![Fuzz](https://github.com/sean3z/crocket/actions/workflows/fuzz.yml/badge.svg?branch=main)](https://github.com/sean3z/crocket/actions/workflows/fuzz.yml) [![Latest release](https://img.shields.io/github/v/release/sean3z/crocket)](https://github.com/sean3z/crocket/releases/latest) [![License](https://img.shields.io/github/license/sean3z/crocket)](https://github.com/sean3z/crocket/blob/main/LICENSE) [![C++26](https://img.shields.io/badge/C%2B%2B-26-blue)](#building) ![GCC 16.2+](https://img.shields.io/badge/GCC-16.2%2B-blue)

A C++ web framework in the same spirit as [Rocket](https://rocket.rs) for Rust. Not a port.

Handlers are functions. Path captures and extractors are arguments. The return value is the response. Routes are declared with C++26 annotations and discovered with reflection. The wire layer is [h2o](https://github.com/h2o/h2o) (HTTP/1.1, HTTP/2, TLS).

```cpp
namespace api {

[[= http::get("/hello/{name}/{age}")]]
auto hello(std::string_view name, std::uint8_t age) -> std::string;

}  // namespace api

crocket::build()
  .attach(Logger{})
  .mount("/", reflect_routes<^^api>())
  .launch({.listen = "0.0.0.0:8000"});
```

Routes, typed path parameters, JSON and query binding, OpenAPI and gRPC all come from the same function signatures, checked at compile time. Its parsers are fuzzed ([Fuzzing](#fuzzing)), and conditional and range requests follow RFC 9110 ([Caching and ranges](#caching-and-ranges)).

## Why reflection?

Most C++ web frameworks bind routes with runtime registration (`app.get("/x", lambda)`), macros or a code generator. crocket uses C++26 static reflection instead. Routes are ordinary functions: the annotation is a normal C++ value, and `reflect_routes<^^api>()` reads the functions, their annotations and their parameters at compile time. That buys a few things:

- **Nothing to register or keep in sync.** Mounting a namespace or class picks up every annotated function in it; you can't forget to add a route to a list. Unannotated helpers are ignored.
- **Mistakes are compile errors, in your words.** Reflection can see parameter *names*, which templates alone cannot. A path capture is matched to its parameter by name, so a mismatch fails the build with a message naming both identifiers ("did you mean parameter 'years'?"). The same applies to a type that can't be parsed from a path, an unknown extractor, or a return type that isn't a responder.
- **No runtime cost.** Reflection runs only in the compiler. Each route becomes a plain function pointer to a generated invoker, with no string lookups, RTTI or type erasure per argument on the request path.
- **The signature is the configuration.** Which state a route needs, whether it reads the body, and how its errors are counted are all derived from the parameter types. That is how a missing `.manage(...)` is caught at ignite rather than on the first request.
- **One mechanism, no boilerplate.** The same reflection maps JSON bodies and query strings onto your structs, with no derive macros or field lists.
- **The API describes itself.** The same signatures and structs produce an [OpenAPI document](#openapi) and a `.proto`, which can't drift from the code because they are read from it.
- **Handlers stay testable.** Because they are plain functions, you can call them directly in unit tests, step into them in a debugger, and navigate to them in an IDE.

The trade-off is toolchain reach and build time. You need GCC 16.2 or later, and heavily annotated translation units compile more slowly than hand-registered routes.

See [docs/DESIGN.md](docs/DESIGN.md) for crocket's goals, non-goals and principles, and
[docs/ENGINE.md](docs/ENGINE.md) for how the wire engine works.

### Compared with Crow and Drogon

The same route, `GET /hello/{name}/{age}`, in each framework:

<table>
<tr><th>crocket</th><th>Crow</th><th>Drogon</th></tr>
<tr><td>

```cpp
namespace api {
[[= http::get("/hello/{name}/{age}")]]
auto hello(std::string_view name,
           std::uint8_t age) -> std::string {
  return std::format("Hello, {} year old named {}!",
                     age, name);
}
}

crocket::build()
  .mount("/", reflect_routes<^^api>())
  .launch({.port = 8000});
```

</td><td>

```cpp
crow::SimpleApp app;

CROW_ROUTE(app, "/hello/<string>/<int>")
([](std::string name, int age) {
  return std::format("Hello, {} year old named {}!",
                     age, name);
});

app.port(8000).multithreaded().run();
```

</td><td>

```cpp
drogon::app().registerHandler(
  "/hello/{name}/{age}",
  [](const drogon::HttpRequestPtr&,
     std::function<void(const drogon::HttpResponsePtr&)>&& cb,
     const std::string& name, int age) {
    auto resp = drogon::HttpResponse::newHttpResponse();
    resp->setBody(std::format(
      "Hello, {} year old named {}!", age, name));
    cb(resp);
  },
  {drogon::Get});

drogon::app().addListener("0.0.0.0", 8000).run();
```

</td></tr>
</table>

In crocket the route is a plain, named function: no macro, no registration call, and no callback. Captures bind to parameters by name, so a typo in `{age}` is a compile error, and `age` out of `std::uint8_t` range is a 404 before the handler runs. Crow matches captures by position through `<int>`/`<string>` in the macro; Drogon by position in the lambda's parameter list.

## Using crocket

Add crocket to a CMake project with FetchContent:

```cmake
include(FetchContent)
FetchContent_Declare(crocket
  GIT_REPOSITORY https://github.com/sean3z/crocket.git
  GIT_TAG 0.5.3)  # the current stable release
FetchContent_MakeAvailable(crocket)

target_link_libraries(my_app PRIVATE crocket::crocket)
```

`0.5.3` is the current stable release. To update, change `GIT_TAG` to a newer release
from [CHANGELOG.md](CHANGELOG.md). For the bleeding edge, opt in to `GIT_TAG main`
(the latest channel); for reproducible builds off `main`, pin a full commit SHA.

### Install

Install crocket, then point another build at the prefix. The consumer does not
set a C++ standard or the reflection flags, and it does not fetch h2o:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++-16.2
cmake --build build
cmake --install build --prefix /opt/crocket
```

```cmake
cmake_minimum_required(VERSION 3.28)
project(hello_app CXX)

find_package(crocket CONFIG REQUIRED)  # -DCMAKE_PREFIX_PATH=/opt/crocket

add_executable(hello_app main.cpp)
target_link_libraries(hello_app PRIVATE crocket::crocket)
```

`find_package(crocket 0.5 CONFIG)` accepts any 0.5.x and rejects 0.6. While
crocket is 0.x, a minor bump may break the API and a patch release may not.
The package file uses CMake's `SameMinorVersion` for that rule.

`pg`, `client`, and `auth` are optional components. A component resolves only
when that library was built:

```cmake
find_package(crocket CONFIG REQUIRED COMPONENTS pg)
target_link_libraries(my_app PRIVATE crocket::pg)  # needs libpqxx
```

h2o is not a separate package. The prefix contains the pinned `libh2o-evloop`
static library (picotls and quicly are already inside it), linked privately
from `crocket::crocket`. h2o headers are not installed. Loading the package
finds OpenSSL, zlib, and Threads for that link. `CROCKET_INSTALL` is ON when
crocket is the top-level project and OFF when it is added with FetchContent,
so installing an application does not also install this package.

### Quick start: hello world in your own project

`CMakeLists.txt`:

```cmake
cmake_minimum_required(VERSION 3.28)
project(hello_app CXX)

include(FetchContent)
FetchContent_Declare(crocket
  GIT_REPOSITORY https://github.com/sean3z/crocket.git
  GIT_TAG 0.5.3)
FetchContent_MakeAvailable(crocket)

add_executable(hello_app main.cpp)
target_link_libraries(hello_app PRIVATE crocket::crocket)
```

`main.cpp`:

```cpp
#include <crocket/crocket.hpp>

#include <string>
#include <string_view>

using namespace crocket;

namespace api {

[[= http::get("/hello/{name}")]]
auto hello(std::string_view name) -> std::string {
  return "Hello, " + std::string(name) + "!\n";
}

}  // namespace api

int main() {
  return build(Config::from_env())
      .attach(Logger{})
      .mount("/", reflect_routes<^^api>())
      .launch();
}
```

Build and run it with GCC 16.2:

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_CXX_COMPILER=g++-16.2
cmake --build build
./build/hello_app                 # listens on 0.0.0.0:8000; CROCKET_PORT=... to change
curl localhost:8000/hello/Ada     # Hello, Ada!
```

The binary needs GCC 16.2's `libstdc++` at run time. If the system one is older
(`GLIBCXX_3.4.35 not found`), point `LD_LIBRARY_PATH` at GCC's `lib64`, or link with
`-Wl,-rpath` to it. `./dev` adds that rpath. The [toolchain image](#docker) does
too, and registers the directory with the dynamic linker.

## Try it

**Docker, no toolchain needed:**

```sh
docker run --rm -p 8000:8000 ghcr.io/sean3z/crocket-hello:stable
curl localhost:8000/hello/Rocketeer/42   # Hello, 42 year old named Rocketeer!
```

**In your browser:** [annotations plus reflected routes on Compiler Explorer](https://godbolt.org/z/Gdes8Kbdq)
(GCC 16.2, `-std=c++26 -freflection`; a single-file sketch, [examples/godbolt.cpp](examples/godbolt.cpp), without h2o).

**As a dev container:** `ghcr.io/sean3z/crocket-toolchain:gcc-16.2` is Ubuntu 26.04 with every
`./dev setup` package, GCC 16.2, h2o's build dependencies, and libpqxx already built, the same image CI runs in. Point
`.devcontainer/devcontainer.json` at it (`{"image": "ghcr.io/sean3z/crocket-toolchain:gcc-16.2"}`),
or run it by hand:

```sh
docker run --rm -it -v "$PWD:/src" -e CROCKET_HOST=0.0.0.0 -p 127.0.0.1:8000:8000 ghcr.io/sean3z/crocket-toolchain:gcc-16.2 ./dev run hello
```

`./dev run` binds to loopback by default. `CROCKET_HOST` lets Docker reach the server
inside the container, while `-p` keeps the published port local to the host.

## Rocket, in C++

If you know [Rocket](https://rocket.rs), almost every concept carries over. The table maps Rocket 0.5 concepts to crocket.

| Rocket | crocket |
|---|---|
| `#[get("/hello/<name>/<age>")]` | `[[= http::get("/hello/{name}/{age}")]]` |
| `routes![a, b, c]` | `reflect_routes<^^api>()`: every annotated function in a namespace or class |
| `rocket::build().mount("/", ...)` | `crocket::build().mount("/", ...)` |
| `#[launch]` | `.launch({...})` |
| `FromParam` | `crocket::FromParam<T>` |
| Forwarding and `rank = N` | Forwarding and `{.rank = N}` |
| Request guards (`FromRequest`) | Extractors: `crocket::FromRequest<T>` |
| Data guards (`FromData`), `Json<T>` | `Json<T>` (and any extractor with `consumes_body = true`) |
| Query params / `FromForm` for queries | `Query<T>` |
| `Responder` | `crocket::Responder<T>` |
| `Option<T>`, `Result<T, E>`, `status::Created` | `std::optional<T>`, `std::expected<T, E>`, `Created<T>` |
| `.manage(x)` and `&State<T>` | `.manage(x)` and `State<T>` |
| Sentinels (`State<T>` aborts launch if unmanaged) | Ignite checks (same guarantee, plus route conflicts and fairing checks) |
| Fairings (`on_ignite`, `on_request`, `on_response`, `on_shutdown`) | Fairings, same names, as plain structs |
| `async fn` handlers | Handlers returning `Task<T>` |
| `rocket::local::blocking::Client` | `LocalClient` |
| `Shutdown` and grace period | SIGINT/SIGTERM drain with `drain_timeout` |

Four things crocket adds that Rocket has no direct equivalent for:
- **Controllers:** classes whose member functions are routes, run on a managed instance.
- **OpenAPI from the code:** the document, and an interactive docs page, generated from
  the handlers and structs themselves (see [OpenAPI](#openapi)).
- **gRPC:** unary methods next to your HTTP routes, with protobuf messages that are
  plain structs and a `.proto` generated from them (see [gRPC and protobuf](#grpc-and-protobuf)).
- **A production kit in the box:** request ids, structured logs, Prometheus metrics,
  `/healthz` and `/readyz`, deadlines with cancellation, and resource pools.

Things Rocket has that crocket does not (yet) are listed at the end of this section.

### Routing and dynamic parameters

A route is a function with exactly one route annotation. Each `{capture}` in the path
binds to the parameter with the same name. That parameter's type decides whether the
segment is acceptable. If parsing fails, the handler is not called.

```cpp
namespace api {

[[= http::get("/hello/{name}/{age}")]]
auto hello(std::string_view name, std::uint8_t age) -> std::string {
  return std::format("Hello, {} year old named {}!", age, name);
}

}  // namespace api
```

`/hello/Ada/36` calls `hello`. `/hello/Ada/400` does not, because 400 isn't a
`uint8_t`. It returns 404 `path.invalid` instead. A floating-point capture must be a
finite number: `nan` and `inf` don't match.

Paths are split on `/` before they are decoded, so a capture can hold any character:
`/hello/a%2Fb/36` calls `hello` with `name` = `a/b`, and can't be routed as
`/hello/a/b/36`. Dot segments (`.` and `..`, encoded or not) are removed first, and never
climb above `/`. A path that decodes to a NUL byte is 400. `LocalClient` routes exactly
as the server does.

A mismatch between the path and the signature is a **compile error**, not a runtime
surprise:

```
error: static assertion failed: crocket: handler bad::hello [GET /hello/{name}/{age}]:
  path capture '{age}' has no parameter named 'age'; did you mean parameter 'years'?
  (parameters: name, years)
```

Built-in path types are `std::string_view`, `std::string`, `bool`, all integer types
(range-checked) and floating-point types. Add your own by specializing `FromParam`:

```cpp
struct Hex { std::uint32_t value; };

template <>
struct crocket::FromParam<Hex> {
  static std::optional<Hex> parse(std::string_view s) {
    std::uint32_t v{};
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
    if (s.empty() || ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
    return Hex{v};
  }
};

[[= http::get("/color/{rgb}")]]
auto color(Hex rgb) -> std::string;   // /color/ff8000 -> 200, /color/xyz -> 404
```

Routes for every method: `http::get`, `head`, `post`, `put`, `patch`, `del`, `options`.

- **HEAD** falls back to the GET route and drops the body.
- **Wrong method** on a path that exists gets 405 with an `Allow` header.

### Forwarding and ranks

As in Rocket, a path that fails to parse doesn't stop routing; the request is
*forwarded* to the next candidate route. Candidates are tried in this order:

1. Lower `rank` first.
2. Within a rank, literal segments before captures.
3. Then mount order.

If every candidate forwards, the response is 404 `path.invalid`.

```cpp
[[= http::get("/user/{id}", {.rank = 1})]]
auto user_by_id(std::uint64_t id) -> std::string;            // /user/42

[[= http::get("/user/{name}", {.rank = 2})]]
auto user_by_name(std::string_view name) -> std::string;     // /user/ada
```

Two routes with the same method, path shape and rank are a conflict. They fail at
ignite with both handlers named.

Routes are compiled at ignite into a tree keyed by path segment, so finding the
candidates takes the same time with 10 routes or 1,000 and allocates nothing. A route
may have up to 64 segments and 16 captures; longer paths are 404.

### Request guards: extractors

Every parameter that isn't a path capture is an **extractor**. Extractors are
crocket's request guards. They run before the handler, and if one fails, its
`ApiError` becomes the response and the handler never runs.

| Extractor | Gives you | Fails with |
|---|---|---|
| `Json<T>` | Request body decoded into `T` via reflection (see [JSON](#json)) | 415 `json.unsupported_media_type`, 422 `json.invalid` / `json.validation` / `json.unknown_field` / `json.duplicate_key` / `json.limit_exceeded` / `json.path_mismatch` / `json.read_only` |
| `Query<T>` | Query string mapped onto the members of `T` | 422 `query.invalid` |
| `Header<"name", T>` | Header `name` parsed as `T` (default `std::string`; `std::optional<U>` if it may be absent) | 400 `header.missing` / `header.invalid` |
| `Auth<>` / `Auth<T>` | Bearer token verified by the managed `Authenticator` ([Authentication](#authentication)) | 401 `auth.missing` / `auth.invalid` / `auth.expired` / `auth.not_yet_valid` / `auth.unknown_key` / `auth.claims`, 403 `auth.forbidden` |
| `State<T>` | The managed `T` | (checked at ignite, never at request time) |
| `Deadline` | Absolute deadline plus a `std::stop_token` | (none) |
| `RequestId` | The request's id | (none) |
| `Client` | The client's address and scheme (see [Behind a proxy](#behind-a-proxy)) | (none) |
| `const Request&` / `Response&` | Raw access, when you need it | (none) |

A custom guard is a `FromRequest` specialization. This is Rocket's `ApiKey` example in
crocket:

```cpp
struct ApiKey { std::string value; };

template <>
struct crocket::FromRequest<ApiKey> {
  static constexpr std::string_view kind = "api_key";   // label in metrics
  static constexpr bool consumes_body = false;
  static std::expected<ApiKey, ApiError> extract(Request& rq) {
    auto key = rq.header("x-api-key");
    if (!key) return std::unexpected(ApiError::unauthorized("api_key.missing", "x-api-key header required"));
    if (*key != "s3cret") return std::unexpected(ApiError::forbidden("api_key.invalid", "unknown API key"));
    return ApiKey{std::string(*key)};
  }
};

[[= http::get("/sensitive")]]
auto sensitive(ApiKey key) -> std::string;   // 401 without the header, 403 with a wrong one
```

A parameter type that is neither a path type nor an extractor is a compile error that
names the parameter and its type. The same applies to a handler with two body-consuming
extractors.

Failures are counted per route and extractor kind in
`crocket_extractor_failures_total{route,kind}`.

### Body data and queries

```cpp
struct NewUser { std::string email; std::optional<std::string> name; };
struct Page    { int page = 1; std::optional<std::string> q; };

[[= http::post("/users")]]
auto create(Json<NewUser> body, Auth<> auth) -> Result<Created<User>, ApiError>;

[[= http::get("/search")]]
auto search(Query<Page> p) -> std::string {           // /search?page=2&q=rust
  return std::format("page {} of results for {}", p->page, p->q.value_or("*"));
}
```

Single headers are read the same way, by name in the type:

```cpp
[[= http::get("/reports")]]
auto reports(Header<"x-tenant"> tenant,                       // required: 400 header.missing
             Header<"x-page-size", std::optional<int>> size)  // optional, parsed like a path value
    -> std::string {
  return std::format("{} {}", *tenant, size->value_or(50));
}
```

Every request header reaches the handler, over HTTP/1.1 and HTTP/2 alike.

### JSON

Any plain struct works as JSON as it is, with no annotations, derive macros or
registration:

```cpp
struct NewUser {
  std::string email;                // required
  std::optional<std::string> name;  // may be absent or null
  int age = 0;                      // may be absent: keeps its default
};

[[= http::post("/users")]]
auto create(Json<NewUser> body) -> Json<NewUser> { return body; }
```

By default, JSON names are the member names, a member is required unless it is
`optional` or has a default initializer, unknown fields are ignored, and empty optionals
are written as `null`. [Annotations](#annotations) change those defaults where you need
to, and [validation](#validation) adds checks, but neither is required.

`Json<T>` reads the body straight into `T`, with no document tree in between, and a
responder writes `T` back out. The strict reading rules below apply to every struct,
annotated or not.

| C++ | JSON |
|---|---|
| `bool`, integers, floating point | `true`/`false`, number (NaN and infinity are written as `null`) |
| `std::string` | string |
| an enum | string: the enumerator's name |
| an aggregate struct | object, one member per data member |
| `std::optional<T>` | `T` or `null` |
| `std::vector<T>`, `std::array<T, N>` | array (`std::array`: exactly `N` elements) |
| `std::map<std::string, T>` | object |
| `std::variant<T...>` | untagged by default; see `json::tag` |
| `std::chrono::sys_time<D>` | RFC 3339 `"2026-10-05T14:03:07.250Z"`, with digits for `D`'s precision; `"2026-10-05"` when `D` is days |
| `std::chrono::year_month_day` | `"2026-10-05"` |
| `std::chrono::duration<R, P>` | number of ticks |
| `json::Value` | any JSON |

Errors name the field with a JSON Pointer:
`field '/items/2/qty': expected integer, got string`.

Reading is strict, because a lenient parser is one that disagrees with the next one in
line:

- **UTF-8 is checked.** Overlong forms, surrogates and stray bytes are 422 `json.invalid`.
  Output is always valid UTF-8: a `std::string` holding invalid bytes is written with
  U+FFFD in their place.
- **Duplicate keys are rejected** (422 `json.duplicate_key`) in every object, including
  ones the struct ignores. `{"a":1,"\u0061":2}` counts as a duplicate.
- **Every dimension is limited** by `Config::json` (`json::ReadOptions`): nesting depth
  (64), string length (1 MiB), members per object (1024) and elements per array
  (100,000). Exceeding one is 422 `json.limit_exceeded`.
- **Integers keep every bit.** `std::uint64_t` reads all 64 bits, and a value that does
  not fit the member's type is an error, never a rounded number.

#### Annotations

```cpp
struct [[= json::rename_all(json::camel_case), = json::deny_unknown_fields]] Signup {
  std::string display_name;                                      // "displayName"
  [[= json::rename("e-mail")]] std::string email;
  [[= json::as_string]] std::uint64_t referrer_id = 0;           // "9007199254740993"
  [[= json::omit_null]] std::optional<std::string> note;         // left out when empty
  [[= json::unix_seconds]] std::chrono::sys_seconds joined{};    // 1759672987
  [[= json::tag("type")]] std::variant<Card, BankTransfer> payment;
};
```

| Annotation | On | Effect |
|---|---|---|
| `json::rename("name")` | member, enumerator, struct | The JSON name. On a struct, it is the struct's `json::tag` value. |
| `json::rename_all(json::camel_case)` | struct, enum | Names for every member or enumerator without a `rename`: `snake_case`, `camel_case`, `pascal_case`, `kebab_case` or `screaming_snake_case`. |
| `json::deny_unknown_fields` | struct | A member `T` does not have is 422 `json.unknown_field` instead of being ignored. `Config::json.deny_unknown_fields` turns this on for `Json<T>` request bodies. `Auth<T>` does not use that setting. Annotate the claims struct to reject an unknown claim. |
| `json::omit_null` | optional member, struct | An empty optional is left out instead of written as `null`. |
| `json::as_string` | integer member, struct | Written as a string, so JavaScript clients (exact only up to 2^53) see every digit. Reading accepts a string or a number. |
| `json::unix_seconds`, `json::unix_millis` | `sys_time` member | An integer timestamp instead of RFC 3339. |
| `json::tag("type")` | `std::variant` of structs | An internally tagged union: `{"type":"Card","number":"…"}`. The tag can be anywhere in the object. |

An untagged `std::variant` reads the first alternative whose JSON type fits and that
reads without error, so `std::variant<std::int64_t, std::string>` takes `5` or `"5"`.
`std::monostate` is `null`. An alternative that fails is re-read as the next one, and
when struct alternatives nest inside each other, the re-reading multiplies with depth.
Re-reading is capped at 8 times the body's size, and beyond that the request is 422
`json.limit_exceeded`. Use `json::tag` for unions of structs, especially recursive ones.

Two members with the same JSON name, or an annotation on a member it cannot apply to,
are compile errors.

#### Validation

```cpp
struct NewUser {
  [[= json::email]] std::string email;
  [[= json::min_len(1), = json::max_len(64)]] std::string name;
  [[= json::pattern("^[a-z0-9_]{3,20}$")]] std::string handle;
  [[= json::min(13), = json::max(130)]] std::optional<int> age;
  [[= json::max_len(10)]] std::vector<std::string> tags = {};
};
```

| Annotation | On | Checks |
|---|---|---|
| `json::min(n)`, `json::max(n)` | numbers | Inclusive bounds. |
| `json::min_len(n)`, `json::max_len(n)` | strings, arrays, maps | Length in code points (strings) or elements. |
| `json::pattern("re")` | strings | A regular expression that must match somewhere; anchor it with `^…$`. |
| `json::email` | strings | An address of the form `local@domain.tld`, within RFC 5321's lengths. |

Checks on an `optional` apply when it holds a value. A failing check does not stop
reading. Every failure is collected and returned as one 422 `json.validation`, with an
`errors` entry per field:

```json
{"title":"Unprocessable Content","status":422,
 "detail":"field '/email': must be an email address; field '/age': must be at least 13",
 "code":"json.validation","request_id":"5f0c…",
 "errors":[{"pointer":"/email","detail":"must be an email address"},
           {"pointer":"/age","detail":"must be at least 13"}]}
```

`json::pattern` compiles the expression when the program compiles, so a bad pattern is a
compile error. It matches in time linear in the input, without backtracking, so no
request can make it slow. The syntax is a subset of ECMAScript's: classes, `\d \w \s`,
anchors, groups, `|` and the usual quantifiers, but no backreferences or lookaround (see
[`detail/regex.hpp`](include/crocket/detail/regex.hpp)). `json::validate(value)` runs the
same checks on a value built in code.

Outside a handler, `json::read(text, value)`, `json::from_string<T>(text)` and
`json::to_string(value)` do the same mapping, and `json::parse(text)` returns a
`json::Value` when the shape is not known.

### One struct for create and update: `json::from_path`

A resource's id is usually assigned by the server on `POST /users` and named by the URL
on `PUT /users/{id}`. Instead of writing two structs, mark the id with
`[[= json::from_path]]`:

```cpp
struct User {
  [[= json::from_path]] std::optional<std::uint64_t> id;
  std::string email;
  std::optional<std::string> name;
};

[[= http::post("/users")]]
auto create(Json<User> body, State<Db> db) -> Created<Json<User>>;        // body->id is empty

[[= http::put("/users/{id}")]]
auto replace(std::uint64_t id, Json<User> body, State<Db> db) -> Json<User>;   // body->id == id
```

`Json<T>` applies the rule per route, after decoding:

| Route | Body `id` | Result |
|---|---|---|
| Has an `{id}` capture (PUT, PATCH) | Absent or `null` | Filled from the URL |
| | Same value as the URL | Accepted, so a client can PUT back what it GOT |
| | Different value | 422 `json.path_mismatch` |
| No `{id}` capture (POST) | Absent or `null` | Stays empty for the server to assign |
| | Any value | 422 `json.read_only` |

The field is matched to the capture by name, and responses encode it like any other
member.

Some constraints are checked at compile time. The member must be:
- `std::optional<P>`, because it is absent on routes without the capture;
- of a type `P` that can be parsed from a path segment (any `FromParam` type, e.g. a
  string slug);
- equality-comparable, so it can be checked against the URL.

Only members of the top-level body struct are checked. Nested structs and the elements
of `Json<std::vector<T>>` bodies are decoded as usual.

### Responders

The return type is the response. Built-in responders:

| Return type | Response |
|---|---|
| `std::string`, `std::string_view`, `const char*` | 200 `text/plain; charset=utf-8` |
| A struct `T`, `std::vector<T>`, any JSON-encodable value | 200 `application/json`, as if wrapped in `Json<T>` |
| `Json<T>` | 200 `application/json`, explicitly |
| `Proto<T>` | 200 `application/x-protobuf` (the [protobuf](#grpc-and-protobuf) encoding of `T`) |
| `std::optional<T>` | `T`, or 404 `not_found` when empty |
| `std::expected<T, ApiError>` (alias `Result<T>`) | `T`, or the error as a problem+json body |
| `Result<void>` / `void` | 204 |
| `Created<T>`, `Accepted<T>`, `Teapot<T>` | 201 / 202 / 418, with an optional `Location` header |
| `Status<T>` | Runtime status plus payload |
| `NoContent` | 204 |
| `Cacheable<T>` | `T` with `Last-Modified` and byte ranges (see [Caching and ranges](#caching-and-ranges)) |
| `Response` | Exactly what you built |
| `Task<T>` | Any of the above, produced asynchronously |

`T` can be any responder or any JSON-encodable type, so `std::optional<Hero>`,
`std::vector<Hero>` and `Created<Hero>` need no `Json<...>` around the struct. A return
type that is neither is a compile error. On a [gRPC](#grpc-and-protobuf) route the same
plain `T` is sent as protobuf instead; there `Proto<T>` says so explicitly and `Json<T>`
replies with JSON (`application/grpc+json`). OpenAPI describes each one as it is sent.

```cpp
[[= http::post("/items")]]
auto add(Json<Message> msg, State<Store> db) -> Created<Json<Message>> {
  auto id = db->insert(msg->contents);
  return {Json<Message>{*msg}, std::format("/items/{}", id)};   // 201, location: /items/1
}

[[= http::get("/items/{id}")]]
auto item(std::uint64_t id, State<Store> db) -> std::optional<Json<Message>>;   // 404 if absent

[[= http::get("/teapot")]]
auto teapot() -> Status<std::string> { return {418, "short and stout"}; }
```

Custom responders are a `Responder` specialization:

```cpp
struct Csv { std::vector<std::vector<std::string>> rows; };

template <>
struct crocket::Responder<Csv> {
  static void respond(Csv&& csv, const Request&, Response& rs) {
    for (auto& row : csv.rows) {
      for (std::size_t i = 0; i < row.size(); ++i) rs.body += (i ? "," : "") + row[i];
      rs.body += '\n';
    }
    rs.set_content_type("text/csv");
  }
};

[[= http::get("/report.csv")]]
auto report() -> Csv { return {{{"name", "age"}, {"Ada", "36"}}}; }
```

### Caching and ranges

Every `200` answer to `GET` or `HEAD` carries an `ETag`, a hash of the body, unless the
handler set its own. A client that sends it back in `If-None-Match` gets `304 Not
Modified` with no body, so unchanged responses cost no bandwidth. Nothing needs
configuring.

Wrap the payload in `Cacheable` for the rest:

```cpp
[[= http::get("/reports/{id}")]]
auto report(std::uint64_t id, State<Store> store) -> Cacheable<std::string> {
  auto r = store->find(id);
  return {r.contents, {.last_modified = r.updated_at, .ranges = true}};
}
```

- **`last_modified`** is sent as `Last-Modified`, and answers `If-Modified-Since` with
  304 when the client's copy is as new. `If-None-Match`, when sent, decides instead.
- **`ranges`** serves one byte range (`Range: bytes=0-499`, `500-` or
  `-500`) as `206 Partial Content`. A range past the end is 416 `range.unsatisfiable`,
  and a request for several ranges gets the whole body. `If-Range` makes the range
  conditional on the client still having the current version.

### Static files

`.mount(prefix, files{...})` serves a directory, or bytes embedded in the binary, under
that URL prefix. Routes match before files, whether you mount the routes first or the
files first, so a handler never waits on the filesystem. A path no route claims and no
file covers is the ordinary 404 (`not_found`), which is how `/` can serve a frontend
next to an API without swallowing `/api/...` or `/healthz`.

```cpp
crocket::build()
    .attach(Shield{}.set("content-security-policy", "default-src 'self'"))
    .mount("/", files{.root = "web"})
    .mount("/api", reflect_routes<^^api>())
    .launch();
```

The same struct serves `#embed` bytes. `asset()` points at the array. The path and the
bytes have to outlive the process, which a constexpr array does. A string literal's
trailing NUL would be part of the file, so embed the file rather than quoting it.

```cpp
static constexpr unsigned char index_html[] = {
#embed "web/index.html"
};
static constexpr unsigned char app_js[] = {
#embed "web/app.js"
};

.mount("/", files{.assets = {
    asset("index.html", index_html),
    asset("app.js", app_js),
}})
```

`examples/files.cpp` (`crocket_files`) does both: embedded by default, or the directory
in `WEB_ROOT` when that is set.

- The mount's first argument is the URL prefix. `/static` matches `/static` and
  `/static/...`, not   `/staticfile`. The longest matching prefix is tried first. A miss is a 404
  unless that mount sets `.fallthrough`. A route at the same path wins even when
  the files were mounted first.
- **`root`** is a directory, opened at ignite and held for the life of the process.
  Files added inside it show up on the next request. Replacing the directory inode
  (remove it and create another at the same path) doesn't retarget the server.
  **`assets`** is the embedded list. Set one of them.
- **`index`** defaults to `index.html`. A directory URL that ends in `/` serves it.
  Without the slash the response is `308` to the path with a slash appended. An empty
  `index` means a directory isn't a file.
- **`dotfiles`** is off. A segment that starts with `.` is a miss, same as a missing file.
- **`spa`** serves the mount's index for a GET or HEAD that missed and whose last
  segment has no `.`, which is a client-side route. A missing `app.js` stays a 404.
  Routes, including `/healthz`, still win. `spa` requires the index to exist at ignite.
- **`cache_control`** is the `Cache-Control` used when no `.cache` rule matches. Empty
  means `no-cache` (revalidate, don't keep a stale copy).
- **`cache`** is an ordered list of `{glob, Cache-Control}`. The first glob that
  matches the path relative to the mount wins. `*` matches any run of characters
  except `/`, so `*.html` is `index.html` and not `dir/index.html`.
- **`precompressed`** (off by default) serves a sibling `name.br`, then `name.gz`,
  when `Accept-Encoding` allows it (`br` before `gzip`; `q=0` rejects that
  coding; a missing header stays uncompressed). The response keeps the original
  file's `Content-Type`, sets `Content-Encoding` and `Vary: Accept-Encoding`, and
  uses a different `ETag` for each encoding. `Range` is not applied to a
  compressed response: the encoded bytes are sent whole, and `Accept-Ranges` is
  left off. An uncompressed response from the same mount still honors one range.
- **`fallthrough`** (off by default) tries the next files mount whose prefix
  matches when this one has no file. The longest prefix is still tried first.
  A dotfile, a `..` segment, or a symlink that leaves the root doesn't continue.
- **`headers`** is an ordered list of `{glob, headers}`. The first matching rule
  sets those fields on the file response (not on a directory redirect). Shield
  leaves a header the response already carries, so a rule can replace Shield's
  `Content-Security-Policy` for `*.html` and leave every other response on
  Shield's default.
- **`max_bytes`** defaults to 32 MiB. A larger file on disk is `500 static.too_large`.
  A larger embedded asset fails ignite.
- **`memory`** (on by default) keeps small disk files in memory so a repeat hit can
  run on the event loop. **`memory_file`** is the largest file it holds (256 KiB)
  and **`memory_bytes`** is the cap for the whole mount (8 MiB). The key is the
  path relative to the mount plus the encoding, so a `.br` sibling is not the
  plain file. A hit newer than **`memory_revalidate`** (1 second) is served with
  no syscall. After that, one `fstat` compares size and mtime: a match refreshes
  the entry and skips the read, and a mismatch or a missing file drops it.
  Inside the window a changed or deleted file can still be served. That window
  is the tradeoff against inotify. inotify is prompt on a local directory, but
  an editor's temp-file-and-rename leaves a watch on the old inode quiet, and
  NFS doesn't deliver inotify. `fstat` sees the directory entry the next open
  would see. `memory_revalidate` of 0 fstats on every request. A write that
  changes neither size nor mtime is the same file, which is also what the ETag
  means. The dev profile ignores these fields and reads the disk every time.
- **`types`** adds or replaces a content type by extension (`{{"weba", "audio/webm"}}`).
  No leading dot. The built-in list covers the usual web types, and text types include
  `charset=utf-8`. `application/json` doesn't, matching crocket's other JSON responses.
  Unknown extensions are `application/octet-stream`.

The request path is normalized before this runs. Each segment is then percent-decoded
once, which is the same text a path capture would see, and that name has to be one
component. `%2e%2e%2f` decodes to `../`, so it's a miss. The decoded text is never
concatenated onto the root: a name that is empty, `.`, `..`, or that contains `/`,
`\`, or NUL doesn't reach `openat`. A symlink is followed only when the file it names
stays inside the root. An absolute link, a `..` that climbs out, and a link to
somewhere like `/etc/passwd` are misses. Paths are case-sensitive, like the filesystem.
Only GET and HEAD are served. Anything else falls through, so it's a 404 when no route
matches, or a 405 when some other method has one.

Disk files send a strong `ETag` of size and mtime (with nanoseconds) and a
`Last-Modified`. A precompressed sibling uses that tag with `-br` or `-gzip` before
the closing quote, so `If-None-Match` for the plain file does not match the encoded
one. Embedded files send a strong `ETag`, the same hash crocket generates
for other bodies, and no `Last-Modified`, because an embed has no mtime. `If-None-Match`
and `If-Modified-Since` answer `304`. Outside the dev profile that decision is the
size and mtime from `fstat`: the body is not read, and a compressed sibling is not
opened. The dev profile reads the file on every request, then applies the same
validators, so an edit is in the next response. One `Range` is `206` once the file
fits in `max_bytes`, since the body is already a buffer. Several ranges in one
request get the whole file, as they do for `Cacheable`. `HEAD` never sends a
body. Outside dev, `Content-Length` comes from the stat and the file is not
read. In dev, `HEAD` still reads the file, so `Content-Length`, `ETag`, and
`Last-Modified` match that read, and the body is then dropped. Embedded files
and the SPA index do the same. An `ETag` built from size and mtime doesn't
change if the bytes change without either of those changing.

A disk open runs on a worker, so a slow disk doesn't stall an event loop. A fresh
`memory` hit does not: `loop_route` is true, and the request stays on the loop.
A request that wants `br` while only the plain file is cached still takes a
worker, so a `.br` sibling added later is picked up on that request. Embedded
files are already in memory and run on the loop. Logs and metrics use one label
per mount, `/static/{path}` or `/{path}`, not each file's path.

`Shield`'s default content security policy is `default-src 'none'`, which blocks a
page from loading its own scripts and styles. Attach a `Shield` with the policy the
page needs (`default-src 'self'` is the usual start) when these files are a browser
app. Security headers, CORS, metrics, logging, and allowed hosts apply to the response
the same way they apply to a handler.

h2o's own file handler isn't used. It answers on `h2o_req_t`, before this pipeline, it
follows symlinks, and it can't serve embedded bytes. That code stays out of the binary.
[docs/ENGINE.md](docs/ENGINE.md) has the detail.

### Managed state and sentinels

`manage` a value once and ask for it with `State<T>` anywhere. As with Rocket's
sentinels, a route that needs state nobody manages **fails at ignite**, before the
server accepts a single connection:

```cpp
crocket::build().mount("/", reflect_routes<^^api>()).ignite();
```
```
ignite failed:
  - GET /items/{id} (api::item) requires State<Store>, but Store is not managed; add .manage(Store{...})
```

Ignite also rejects conflicting routes and anything a fairing's `on_ignite` flags.
`launch` adds one more check: TLS certificate and key files must exist and be readable.
Every problem is reported at once, not just the first.

Managed state is destroyed in reverse `manage` order at shutdown, after requests have
drained. A managed type with a `bool ready() const` member, such as `Pool<T>`, is
automatically part of `/readyz`.

```cpp
Pool<Conn> pool(8, [&] { return Conn{table}; }, {.max_wait = 2s});

[[= http::get("/users/{id}")]]
auto get_user(std::uint64_t id, State<Pool<Conn>> db, Deadline d) -> Result<std::optional<Json<User>>> {
  auto conn = db->checkout(d);             // waits until the deadline; 503 db.busy after that
  if (!conn) return std::unexpected(conn.error());
  /* ... */
}
```

### Authentication

Link `crocket::auth` (`target_link_libraries(app PRIVATE crocket::crocket crocket::auth)`)
and manage one `auth::Jwt`. It is the `Authenticator` the `Auth<>` extractor already
calls. `#include <crocket/auth.hpp>` is not pulled in by `crocket.hpp`, and a program
that does not link `crocket::auth` does not get the JWT code. CMake builds it when
OpenSSL 3 is found (`-DCROCKET_AUTH=AUTO`, the default). `ON` fails configure without
OpenSSL, and it also fails when `crocket::client` is off, because JWKS and discovery
use that client. With both options left on `AUTO`, turning the client off turns auth
off. `OFF` skips auth.

```cpp
#include <crocket/auth.hpp>

return crocket::build(Config::from_env())
    .manage(auth::Jwt{
        .issuer = "https://login.example.com/",
        .audience = "orders-api",
        .jwks = "https://login.example.com/.well-known/jwks.json",
    })
    .mount("/", reflect_routes<^^api>())
    .launch();
```

`auth::Jwt::oidc(issuer, audience)` leaves `jwks` empty and loads
`{issuer}/.well-known/openid-configuration` instead. The document's `issuer` must
match the string you configured, character for character, and its `jwks_uri` is what
gets fetched. `auth::Jwt::from_env()` (or `auth::Jwt::from(cfg.auth)`) reads the
variables below.

If the issuer or the JWKS URL is down at startup, the process still starts.
`GET /readyz` stays not ready until the first JWKS document has loaded (for OIDC,
discovery has to succeed too). A later failed refresh keeps the keys already in
memory. An unknown `kid` does not wait: the request fails at once with 401
`auth.unknown_key`, and at most one refresh is started per 30 seconds.

JWKS and discovery are GETs through [`crocket::client`](#outbound-http-crocketclient).
Each call times out at 5 seconds, keeps at most 1 MiB, and does not retry; the
refresh loop is what tries again. TLS is 1.2 or newer. The certificate must
chain to the default trust store, or to `.tls_ca_file`, and it must name the
host. `crocket::auth` links `crocket::client`. A program that does not link
auth does not link the client for this. The fetch does not run on a server
thread. It starts when the verifier is managed, which is before `launch` enters
its event loop, so that first call uses the client's own loop when no server
loop is up yet. Later client calls in the process share that loop.

Algorithms are RS256, ES256 and EdDSA (Ed25519 and Ed448). That is the default
`.algorithms`. `none` is rejected. HS256, HS384 and HS512 stay off that list:
set `.secret` and add `auth::HS256` (or `HS384` / `HS512`) to `.algorithms`.
Without `.secret`, every HMAC algorithm is rejected even if it is listed.
`Jwt::from` / `from_env` add HS256 when `auth.secret` is set, because the
environment has no algorithms list. The HMAC key is only `.secret`. A JWK is
never used as that key: treating an RSA or EC public key as an HMAC secret is
the alg-confusion attack, and a token signed that way does not verify.
`.leeway` defaults to 60 seconds, `.roles_claim` to `"roles"`, `.refresh` to
10 minutes, `.subject_claim` to `"sub"`.

`Auth<>` is the untyped principal: `subject` and `scopes` (the space-separated
`scope` claim, or an array of strings). `Auth<T>` adds `T claims`, filled from the
verified payload the same way `Json<T>` reads a body, including `[[= json::rename]]`.
A claim `T` does not declare (`iat`, `nbf`, `jti`, `azp`, `scope`, and any custom
claim) is ignored. `Config::json.deny_unknown_fields` does not apply here, so
turning it on does not reject a valid token. `[[= json::deny_unknown_fields]]` on
`T` still rejects an unknown claim. A missing or mistyped required field is 401
`auth.claims`: the token is valid, but it is not the token this route expects.
The payload is verified once per request. JWKS and OpenID discovery documents are
read as JSON values. Extra fields stay in the document and are not used.

Roles come from `.roles_claim`: a string array, a space-separated string, or a
dotted path such as `"realm_access.roles"`. On the route, a second annotation needs
the leading `=` C++ uses for another annotation in the same list. `requires` is a
keyword, so the AND form is `auth::require`:

```cpp
struct OrderClaims {
  std::string tenant;
  std::vector<std::string> roles;
  std::optional<std::string> email;
};

[[= http::get("/orders")]]
auto list(Auth<OrderClaims> auth) -> Json<std::vector<Order>>;

[[= http::get("/admin/users"), = auth::require("admin")]]
auto admin_users() -> Json<std::vector<User>>;          // no Auth<> parameter needed

[[= http::get("/staff"), = auth::any_of("admin", "ops")]]
auto staff() -> std::string;                            // one of these roles
```

`auth::require("a", "b")` means both roles. `auth::any_of(...)` means one of them.
A missing or invalid token is 401. A valid token without the role is 403
`auth.forbidden`. OpenAPI records the bearer scheme, an `x-required-roles` list,
`x-required-roles-match` of `"all"` or `"any"`, and a 403 response. gRPC maps the
same errors to `UNAUTHENTICATED` and `PERMISSION_DENIED`.

401 responses for a rejected token carry `WWW-Authenticate: Bearer error="invalid_token"`
(RFC 6750). A missing token is just `Bearer`. 403 carries `error="insufficient_scope"`.
The body says what failed in one stable code. Why a signature failed stays in the
log line's `detail`.

Verified tokens are cached on each worker until `exp` (1,024 entries; `.cache_entries = 0`
turns that off). There is no introspection, so a token revoked at the issuer stays
accepted until it expires. `Authorization`, `Proxy-Authorization` and `Cookie` are
removed from log lines and from error text.

| Env | Config | Default |
|---|---|---|
| `CROCKET_AUTH_ISSUER` | `auth.issuer` | unset |
| `CROCKET_AUTH_AUDIENCE` | `auth.audience` | unset (the `aud` check is skipped) |
| `CROCKET_AUTH_JWKS` | `auth.jwks` | discovered from the issuer |
| `CROCKET_AUTH_SECRET` | `auth.secret` | unset (HMAC off; `from_env` adds HS256 when set) |
| `CROCKET_AUTH_LEEWAY` | `auth.leeway` | `60s` |
| `CROCKET_AUTH_ROLES_CLAIM` | `auth.roles_claim` | `roles` |
| `CROCKET_AUTH_JWKS_REFRESH` | `auth.jwks_refresh` | `10min` |

A failed refresh is counted in `crocket_auth_jwks_refresh_failures_total`.

**Try it.** `examples/auth.cpp` builds as `crocket_auth_example` when `crocket::auth`
is on. `GET /me` takes `Auth<>`, `GET /profile` takes `Auth<UserClaims>`, `GET /admin`
requires the `admin` role, and `GET /staff` accepts `admin` or `ops`.

```bash
CROCKET_AUTH_ISSUER=https://login.example/ \
CROCKET_AUTH_AUDIENCE=orders-api \
CROCKET_AUTH_JWKS=https://login.example/jwks.json \
./build/crocket_auth_example
curl -s localhost:8000/me -H "Authorization: Bearer $TOKEN"
curl -s localhost:8000/admin -H "Authorization: Bearer $TOKEN"   # role admin
curl -s localhost:8000/staff -H "Authorization: Bearer $TOKEN"   # admin or ops
```

Leave `CROCKET_AUTH_JWKS` unset and the issuer is used for OIDC discovery. The
process still starts if that fetch fails; `GET /readyz` stays not ready until the
keys load. HS256 stays off unless you also set `CROCKET_AUTH_SECRET`.

`./dev bench auth` (or `./build/crocket_bench_auth`) times `me(Auth<>)` in process:
no `Auth` parameter, a cache hit, and a cache miss (`cache_entries = 0`), for
RS256, ES256 and EdDSA. Keys are generated in the process, so nothing waits on
the network.

**Custom verifiers** still work, and they are the only choice when the token is not
a JWT. Manage one `Authenticator`; managing it and `auth::Jwt` both fails at ignite.

```cpp
app.manage(Authenticator{[](std::string_view token) -> std::expected<Auth<>, ApiError> {
  if (token == "alice") return Auth<>{"alice", {"users:write"}};
  return std::unexpected(ApiError::unauthorized("auth.invalid", "unknown token"));
}});
```

The function may set `roles` on the `Auth<>` it returns; `auth::require` reads those.
It does not run a JWKS fetch. Client certificates are not part of this.

### Controllers

A class can be a route scope. Static members are ordinary handlers. Non-static members
run on the instance you `manage`, and ignite checks that you did.

```cpp
class Info {
 public:
  explicit Info(std::string version) : version_(std::move(version)) {}

  [[= http::get("/version")]]
  auto version() const -> std::string { return version_; }

 private:
  std::string version_;
};

app.manage(Info{"1.4.2"}).mount("/", reflect_routes<^^Info>());
```

### Async handlers

Return `Task<T>` from the same annotations. A plain function and a `Task` differ in where
they run:

- **A plain function may block**: a synchronous database call, a file read, a lock. It
  starts on a worker, so the network threads carry on meanwhile. See
  [adaptive placement](#adaptive-placement) for the fast ones.
- **A `Task` runs on the event loop of its connection**, with no handoff to a worker, so
  it is the fastest kind of handler. While it waits on a `co_await`, the loop serves
  other connections. **It must not block.** It awaits instead, because blocking a loop
  stalls every connection on it. This is the same rule as async code in Rocket, Node
  and FastAPI.

```cpp
[[= http::get("/quote/{sym}")]]
auto quote(std::string sym, State<PriceClient> prices) -> Task<Json<Quote>> {
  auto [price, resolve] = callback<double>();
  prices->fetch(sym, [resolve](double p) { resolve(p); });   // any callback-based client
  co_return Json{Quote{sym, co_await std::move(price)}};
}
```

- **`co_await sleep_for(d)`** waits without holding a thread. It ends early when the
  request is canceled (deadline, client gone, shutdown), so check `Deadline::expired()`
  afterwards when that matters.
- **`callback<T>()`** adapts a library that reports results through a callback: call
  `resolve(value)` once, from any thread. If every `resolve` is destroyed unused, the
  `co_await` throws and the request is a 500.
- **Other awaitables** work too: another `Task`, or an async client's own awaitable.
- **Code in a task always runs on its connection's event loop.** If a library resumes
  the task on its own thread, it moves back to the loop before continuing. So log lines
  keep their request context, and `Deadline` keeps working.
- **Extractors and `on_request` fairings run on the loop too** for a `Task` route, so an
  `Authenticator` that verifies a token must not block either.
- **Blocking inside a `Task` is reported.** A task that holds its loop for more than
  10 ms is named in a `warn` log line, once, so a synchronous call that slipped in is
  found: `api::quote held its event loop for 48 ms, stalling the other connections on
  it`. Move blocking work into a plain function, or await it.
- **A mutex must not be held across a `co_await`.**

If an `on_request` fairing rewrites a request bound for a `Task` route so that it reaches
a plain function, that request moves to a worker before the function runs. `LocalClient`
waits for an async handler like any other.

### Adaptive placement

A plain function that turns out to be fast doesn't need a worker. Crocket times every
run, and moves a route to the event loops once 1,000 runs in a row have each taken under
100 µs. There it skips the handoff to a worker and back, as a `Task` does. When it turns
out to block there, it moves back to workers: one run over 50 ms does it, and so do 8 runs
over 1 ms within a second. A single run over 1 ms is not enough, because a run's time also
counts moments when the operating system gave the thread's core to something else. It can
try the loops again after 10 s, then 20 s, and so on, so a route that is only sometimes
slow settles on workers. Both moves are logged:

```
INFO  api::get_user runs on the event loops from now on: 1000 runs in a row each took under 100 us
WARN  api::get_user blocked its event loop (48 ms, after 8 slow runs within 1 s), stalling the other connections on it, so it runs on workers again; it may move back after 10 s of fast runs
```

- **Routes that may wait never move.** A route taking a `State<Pool<T>>` stays on workers
  however fast it is, because a checkout is quick until the pool runs dry. A managed type
  of your own can say the same with `static constexpr bool crocket_may_block = true;`.
- **The stalls it allows** are the runs that get a route moved back: a route that has
  been fast 1,000 times and then blocks holds its loop once for a long call, or up to
  8 times for short ones.
- **`GET /__routes`** shows where each route runs now (`"runs_on"`).
- **`Config::adaptive_placement = false`** keeps every plain function on workers.

Timing a run costs two clock reads, about 40 ns.

### OpenAPI

```cpp
app.attach(OpenApi{{.title = "Orders", .version = "1.4.0", .docs = "/docs"}});
```

`GET /openapi.json` then serves an OpenAPI 3.1 document for every HTTP route, built at
ignite from the handlers themselves, and `GET /docs` an interactive page (Swagger UI,
loaded from cdn.jsdelivr.net) to read and try it. Nothing is written twice:

| In the handler | In the document |
|---|---|
| `{id}` and its parameter's type | A required path parameter: `integer` with the type's range, `number`, `boolean` or `string` |
| `Query<T>` | One query parameter per member; required unless optional or defaulted |
| `Header<"x-tenant">`, `Header<"x-page-size", std::optional<int>>` | Header parameters, required unless optional |
| `Json<T>` | A required `application/json` body; 415 and 422 responses |
| `Auth<>` | A bearer security requirement; a 401 response |
| `T`, `Json<T>`, `std::string`, `NoContent`, `Created<T>`, `std::optional<T>`, `Result<T>`, `Cacheable<T>`, `Task<T>` | The success response: status, media type and schema; 404 for an optional, 304 for a cacheable |
| Any failure | `default`: `application/problem+json` with the shared `Problem` schema |

Structs become schemas in `components/schemas`, following exactly what `Json<T>` reads
and writes: `json::rename` and `rename_all`, `as_string`, time formats,
enums as their names, maps, recursion, untagged variants (`anyOf`) and `json::tag`
variants (`oneOf` with a `discriminator`). Validation annotations become their JSON
Schema keywords (`minimum`, `maxLength`, `minItems`, `pattern`, `format: email`), and
`json::from_path` members are `readOnly`. A member is `required` when a request must send
it: neither `std::optional` nor given a default. Two structs with the same name get
qualified names (`billing.Order`).

Each operation has its handler's name as `operationId` (`shop.create_order`), its scope as
the tag, and a summary from the function name ("Create order"). gRPC methods are left
out (their contract is the `.proto`), as is `/__routes`.

To write the document at build time instead, or to check it into a repository:

```cpp
if (argc > 1 && argv[1] == "--openapi"sv) {
  std::cout << crocket::openapi_document(app, {.title = "Orders", .version = "1.4.0"});
  return 0;
}
```

### gRPC and protobuf

Unary gRPC methods are functions too. Messages are plain structs, encoded as proto3 by
reflection, so the C++ declarations are the schema: there is no `.proto` to keep in sync
and no generated code.

```cpp
struct HelloRequest {
  std::string name;                                     // field 1
  std::optional<std::string> title;                     // field 2
  [[= proto::field(4)]] std::vector<std::string> tags;  // field 4 (3 was retired)
};
struct HelloReply { std::string message; };

namespace greeter {

[[= grpc::rpc]]
auto say_hello(HelloRequest req, Auth<> auth) -> Result<HelloReply> {
  if (req.name.empty()) return std::unexpected(ApiError::bad_request("hello.name", "name is required"));
  return HelloReply{"Hello, " + req.name};
}

}  // namespace greeter

crocket::build()
    .mount("helloworld", reflect_routes<^^greeter>(), Mode::Grpc)  // POST /helloworld.Greeter/SayHello
    .mount("/api", reflect_routes<^^api>())                         // HTTP routes on the same port
    .launch({.port = 50051, .h2_prior_knowledge = true});  // or CROCKET_* via Config::from_env()
```

- **Mounting:** `Mode::Grpc` makes the first argument of `mount` a protobuf package
  (`"helloworld"`, `"acme.v1"`, or `""` for none) instead of a path. The service is the
  namespace or class and the method the function, both in PascalCase
  (`greeter::say_hello` is `helloworld.Greeter/SayHello`). Mounting gRPC methods without
  `Mode::Grpc`, or HTTP routes with it, fails ignite.
- **Field numbers** follow declaration order from 1. `[[= proto::field(n)]]` pins a member
  to `n`, and the members after it continue from `n + 1`. Duplicate or reserved numbers
  are compile errors. Renumbering breaks existing clients, so pin numbers before
  reordering or removing members.
- **Types:** `bool`, `intN_t`, `uintN_t`, `float`, `double`, `std::string`, `proto::Bytes`,
  enums, nested structs, and `std::optional`, `std::vector` and `std::map` of those.
  Unknown fields are skipped when decoding.
- **Parameters:** at most one request message (none means `google.protobuf.Empty`), plus
  any extractor that does not read the body: `Auth<>`, `State<T>`, `Deadline`, `Header<...>`
  and so on.
- **Returns:** a message, `Result<T>`, `std::optional<T>` (empty is `NOT_FOUND`), `void`
  (`Empty`), or a `Task` of one of those. Only unary calls are supported: no streaming.
- **Errors:** an `ApiError` becomes a gRPC status derived from its HTTP status (401
  `UNAUTHENTICATED`, 404 `NOT_FOUND`, 422 `INVALID_ARGUMENT`, 504 `DEADLINE_EXCEEDED`, ...),
  with `message` in `grpc-message` and the dotted code in a `crocket-error-code` trailer.
  `grpc::error(grpc::Code::AlreadyExists, "user.exists", "...")` picks the code exactly.
  Extractor failures, limits and deadlines map the same way, and an unknown method is
  `UNIMPLEMENTED`.
- **Deadlines:** a `grpc-timeout` header can shorten `timeouts.request` but not extend it.
- **Metadata:** custom metadata arrives as request headers, so `Header<"x-...">` reads it.

gRPC needs HTTP/2. Over TLS it is negotiated with ALPN. A gRPC client on an insecure
channel speaks h2 without TLS, which `server.h2_prior_knowledge` serves. The
same port keeps serving HTTP/1.1.

The `.proto` for clients in other languages comes from the same declarations:

```cpp
std::fputs(grpc::proto_file<^^greeter>("helloworld").c_str(), stdout);
```

It prints a `service Greeter` block and every message and enum the methods use. Enum
values get their enum's prefix, as proto3 requires (`Mood::grumpy` is `MOOD_GRUMPY`), and
a missing zero value is added as `<ENUM>_UNSPECIFIED`. `examples/grpc.cpp` is a complete
service: `crocket_grpc --proto` prints its schema, and grpcurl can call it.

To test without sockets, `LocalClient::grpc` sends one framed message and
`grpc::read_reply<T>` decodes the answer:

```cpp
auto res = client.grpc("/helloworld.Greeter/SayHello", proto::encode(HelloRequest{.name = "Ada"})).dispatch();
assert(grpc::read_reply<HelloReply>(res)->message == "Hello, Ada");
assert(grpc::status_of(client.grpc("/helloworld.Greeter/Nope", "").dispatch()).code == grpc::Code::Unimplemented);
```

### Testing

`LocalClient` dispatches requests through the full pipeline without sockets: fairings,
routing, extractors, responders and error mapping. It plays the role of Rocket's
`local::blocking::Client`.

```cpp
Crocket app = make_app();
LocalClient client(app);

auto res = client.post("/users").bearer("alice").json(R"({"email":"a@example.com"})").dispatch();
assert(res.status == 201);
assert(*res.headers.get("location") == "/users/1");

auto bad = client.get("/hello/Ada/400").dispatch();
assert(bad.status == 404 && bad.error_code == "path.invalid");
```

`tests/acceptance.cpp` is a larger example. Compile-time guarantees are tested too:
`tests/compile_fail/` contains programs that must not compile, each checked for the
expected diagnostic.

## Configuration

Everything about configuring a server: `Config`, the dev profile, proxies and the `CROCKET_*` environment variables.

### Launching

```cpp
Config cfg = Config::from_env();      // CROCKET_PROFILE, CROCKET_PORT, ... (see below)
cfg.timeouts.request      = 10s;      // 504 deadline.exceeded
cfg.timeouts.drain        = 5s;       // graceful shutdown budget
cfg.timeouts.idle         = 10s;      // idle connection, not from proxy.trusted
cfg.timeouts.idle_trusted = 620s;     // idle connection from proxy.trusted
cfg.limits.max_body_bytes = 1 << 20;  // 413 body.too_large
cfg.limits.max_in_flight = 1024;      // 503 server.busy
cfg.debug_routes         = true;      // GET /__routes lists every route

return crocket::build(cfg)
    .manage(std::move(pool))
    .attach(Logger{})
    .attach(Metrics{})
    .mount("/api", reflect_routes<^^api>())
    .launch({.listen = "8443", .tls_cert = "cert.pem", .tls_key = "key.pem"});   // h2 via ALPN
```

One `Config` holds everything, in groups: `server` (listen or host and port, TLS,
HTTP/2, threads), `limits`, `timeouts` and `proxy`, plus `profile`, `debug_routes`,
`json`, `log` and `adaptive_placement`. It is applied in layers, each beating the one
before: the defaults, the [dev profile](#dev-profile), the
[environment](#environment-variables), your code, and last whatever you pass to
`launch({...})`. `launch()` with no argument serves on `cfg.server`; `launch({...})`
overrides just the server fields you name, and `.listen` takes `"8080"`, `":8080"`,
`"0.0.0.0:8080"` or `"[::1]:8080"`. To give your program its own defaults that the
environment can still override, pass them to `from_env`:
`Config::from_env({.server = {.port = 50051}})`.

What you get:

- **Protocols:** HTTP/1.1, HTTPS, and HTTP/2 when the client negotiates it over TLS.
  Unary gRPC over HTTP/2, either with TLS or on a plain-text port with
  `h2_prior_knowledge = true`.
- **Built-in routes:** `GET /healthz` and `GET /readyz` (see [Health checks](#health-checks)).
- **Request ids:** an `x-request-id` on every response, honoring the client's value
  when valid.
- **`Date`:** an IMF-fixdate `date` on every response (RFC 9110), unless the
  handler set one. The value is cached per event loop and refreshed at most
  once a second.
- **Graceful shutdown on SIGINT/SIGTERM:** stop accepting, drain in-flight requests,
  run `on_shutdown`, then destroy managed state.
- **Certificate rotation without a restart:** with TLS on, crocket loads the certificate
  and key again on SIGHUP, and by itself when either file changes (as cert-manager and
  ACME clients replace them), once the files have stayed the same for a second. New
  connections get the new certificate; open ones keep theirs. A certificate that does not
  load, or does not match its key, is logged and the previous one stays in use.

Network I/O runs on one event loop per physical core (`server.event_loops`), each
with its own listening socket on the port. Hyperthreads of a core don't get a loop each:
two loops sharing a core compete for it, and a loop that waits for a CPU stalls every
connection it owns. CPUs outside the process's affinity mask (a container's cpuset,
`taskset`) are not counted. `Task<T>` handlers run on the loops, and plain functions
on a pool of `server.workers` threads, or on the loops once they have proved fast
(see [adaptive placement](#adaptive-placement)).

#### Limits

Every resource a client can make the server hold has a bound. The defaults follow h2o's
(for connections and HTTP/2) and Rocket's (for a JSON body):

| Limit | Default | Past it |
|---|---|---|
| `limits.max_connections` | 1024 | New connections wait in the kernel's accept queue until one closes; they are not refused |
| `limits.max_connections_per_ip` | 0 (none) | A new connection from that address is closed at once. Off by default: behind a load balancer every connection comes from the balancer's address. Set it when clients connect directly |
| `limits.http2_max_streams` | 100 | Concurrent requests on one HTTP/2 connection, as advertised in its SETTINGS |
| `limits.max_header_bytes`, `max_header_count` | 8 KiB, 100 | 431 `headers.too_large` |
| `limits.max_body_bytes` | 1 MiB | 413 `body.too_large` |
| `limits.max_body_memory` | 256 MiB | 503 `server.busy`: request bodies held in memory, every request together |
| `limits.etag_max_bytes` | 1 MiB | Bodies longer than this get no automatic ETag (hashing is about a microsecond per 10 KiB); set one yourself, or 0 for none |
| `limits.max_in_flight` | 1024 | 503 `server.busy` |
| `timeouts.request` | 30 s | 504 `deadline.exceeded` |
| `timeouts.idle` | 10 s | Idle HTTP/2 connection, and the time HTTP/1.1 allows a request to arrive, when the peer is not in `proxy.trusted`. A request in progress is not cut off. A silent HTTP/1.1 connection also ends after 5 s with no bytes, so it closes at the shorter of the two |
| `timeouts.idle_trusted` | 620 s | The same, for a peer in `proxy.trusted`, including that 5 s gap, so a load balancer's idle timeout fires first |
| A request arriving slowly | 5 s between reads | An ordinary connection is closed. A peer in `proxy.trusted` uses `timeouts.idle_trusted` for this gap |

`Metrics` reports `crocket_connections`, `crocket_connections_per_ip_closed_total` and
`crocket_request_body_bytes` (bodies held now). The threading model is in
[docs/ENGINE.md](docs/ENGINE.md).

### Dev profile

`Config::dev()` is for running on your own machine. Choose it in code, or read
`CROCKET_PROFILE` with `Config::from_env()`, which gives `dev()` for `dev`, the release
defaults when unset or `release`, and throws `std::invalid_argument` for anything else
(it reads the [other variables](#environment-variables) too):

```cpp
return crocket::build(Config::from_env()) // CROCKET_PROFILE=dev ./my_app
    .attach(Logger{})
    .mount("/", reflect_routes<^^api>())
    .launch();
```

Compared with the release defaults, the dev profile:

- **Error bodies carry `debug`** (`ApiError::detail`), including an uncaught exception's `what()`, so you
  see the cause in the client without reading logs. Release never sends it.
- **Logs are readable lines**, colored on a terminal unless `NO_COLOR` is set, and
  `debug` lines are on: `14:02:11.504 GET /hello/Ada/400 404 0.21ms api::hello path.invalid: …`.
- **`launch()` prints every route** before it starts.
- **`GET /__routes` is on**, the request deadline is an hour (room for a debugger
  breakpoint), and the drain on shutdown is one second.
- **An empty `server.host` binds `127.0.0.1`** instead of `0.0.0.0`.
- **`allowed_hosts` also accepts `localhost`, `127.0.0.1` and `::1`**, so a server
  configured for its public name still answers locally.

### Behind a proxy

The `Client` extractor describes the client: its address, and whether it connected with
`https` or `http`. Behind a load balancer, list the proxies you run so crocket takes both
from the headers they add:

```cpp
Config cfg;
cfg.proxy.trusted = {"10.0.0.0/8"};               // addresses or CIDR ranges
cfg.proxy.header = ProxyHeader::XForwardedFor;    // the default; or ProxyHeader::Forwarded (RFC 7239)
cfg.proxy.allowed_hosts = {"api.example.com", "*.example.com"};

[[= http::get("/whoami")]]
auto whoami(Client client) -> std::string { return client.addr + " " + std::string(client.scheme); }
```

- **Only trusted proxies are believed.** A request from any other address keeps its
  own address and scheme, whatever headers it sends. Behind a chain of trusted proxies,
  the client is the first address that no trusted proxy is behind, so a value the
  client wrote into `X-Forwarded-For` itself is never picked.
- **Idle timeout follows the peer.** A connection from anyone else closes after
  `timeouts.idle` (10 seconds; a silent HTTP/1.1 connection also ends after 5 seconds
  with no bytes). A connection from `proxy.trusted` stays up for
  `timeouts.idle_trusted` (620 seconds). 620 seconds is just past GCP's 600 second
  idle timeout and well past an AWS ALB's 60, so the load balancer is the side that
  closes. If crocket closed first, the balancer can send the next request on that
  connection while the close is still in flight, and the client gets a 502. Setting
  `proxy.trusted` is all most deployments need. A request that is running is not cut
  off by either timeout.
- **Only the configured header is read.** Set `proxy.header` to the one your proxies
  write. The other is ignored, so a client cannot supply it.
- **`allowed_hosts`** lists the host names the server answers to. Any other `Host`
  (`:authority` in HTTP/2) is 400 `host.invalid` before routing, which stops
  host-header injection in links and redirects. Ports are not compared, and
  `*.example.com` matches subdomains but not `example.com` itself. An empty list
  allows every host.
- Malformed entries in either list fail ignite.

In tests, `LocalClient` sets the peer with `.remote()`:

```cpp
auto r = client.get("/whoami").remote("10.0.0.5").header("x-forwarded-for", "203.0.113.9").dispatch();
```

### Environment variables

`Config::from_env()` reads these, on top of the profile. Unset or empty leaves the
setting alone; a value that does not parse throws `std::invalid_argument` naming the
variable (`CROCKET_PORT=tcp://10.43.0.12:8000: expected a whole number from 0 to 65535`),
so a typo stops the program at startup instead of being ignored. Sizes take `K`, `M` or
`G` (powers of 1024); durations take `ms`, `s`, `m` or `h`, and a bare number is seconds;
booleans are `true`/`false`, `1`/`0`, `yes`/`no` or `on`/`off`; lists are comma-separated.

| Variable | Sets | Default |
|---|---|---|
| `CROCKET_PROFILE` | `dev` or `release` | `release` |
| `CROCKET_LISTEN` | `server.listen`: `host:port`, `:port` or `port` (replaces host and port) | unset |
| `CROCKET_HOST` | `server.host` | `0.0.0.0` (`127.0.0.1` in dev) |
| `CROCKET_PORT` | `server.port` | `8000` |
| `CROCKET_TLS_CERT`, `CROCKET_TLS_KEY` | `server.tls_cert`, `server.tls_key`; TLS needs both | unset |
| `CROCKET_HTTP2` | `server.http2` | `true` |
| `CROCKET_H2_PRIOR_KNOWLEDGE` | `server.h2_prior_knowledge` | `false` |
| `CROCKET_WORKERS` | `server.workers` | one per core (at least 4), raised to the largest managed pool's size (`database.pool_size` with `crocket::db`) |
| `CROCKET_EVENT_LOOPS` | `server.event_loops` | one per physical core |
| `CROCKET_MAX_BODY_BYTES` | `limits.max_body_bytes` | `1M` |
| `CROCKET_MAX_BODY_MEMORY` | `limits.max_body_memory` | `256M` |
| `CROCKET_MAX_IN_FLIGHT` | `limits.max_in_flight` | `1024` |
| `CROCKET_MAX_HEADER_BYTES` | `limits.max_header_bytes` | `8K` |
| `CROCKET_MAX_HEADER_COUNT` | `limits.max_header_count` | `100` |
| `CROCKET_MAX_CONNECTIONS` | `limits.max_connections` | `1024` |
| `CROCKET_MAX_CONNECTIONS_PER_IP` | `limits.max_connections_per_ip` | `0` (none) |
| `CROCKET_HTTP2_MAX_STREAMS` | `limits.http2_max_streams` | `100` |
| `CROCKET_ETAG_MAX_BYTES` | `limits.etag_max_bytes` | `1M` |
| `CROCKET_REQUEST_TIMEOUT` | `timeouts.request` | `30s` (an hour in dev) |
| `CROCKET_DRAIN_TIMEOUT` | `timeouts.drain` | `10s` (`1s` in dev) |
| `CROCKET_IDLE_TIMEOUT` | `timeouts.idle` | `10s` |
| `CROCKET_IDLE_TRUSTED_TIMEOUT` | `timeouts.idle_trusted` | `620s` |
| `CROCKET_TRUSTED_PROXIES` | `proxy.trusted` | none |
| `CROCKET_PROXY_HEADER` | `proxy.header`: `x-forwarded-for` or `forwarded` | `x-forwarded-for` |
| `CROCKET_ALLOWED_HOSTS` | `proxy.allowed_hosts` | any host |
| `CROCKET_DEBUG_ROUTES` | `debug_routes` (`GET /__routes`) | `false` (`true` in dev) |
| `CROCKET_ADAPTIVE_PLACEMENT` | `adaptive_placement` | `true` |
| `CROCKET_LOG_LEVEL` | `log.level`: `debug`, `info`, `warn` or `error` | `info` (`debug` in dev) |
| `CROCKET_LOG_SAMPLE` | `log.sample`: the share of successful requests Logger writes a line for (errors and slow requests are always written) | `1` (every request) |
| `CROCKET_LOG_SLOW` | `log.slow`: with a sample below 1, requests at least this long are written anyway; `0` turns that off | `500ms` |
| `CROCKET_LOG_BUFFER` | `log.buffer`: lines waiting for the log writer before new ones are dropped (or wait, with `when_full = block`) | `10000` |
| `CROCKET_AUTH_ISSUER` | `auth.issuer`, for [`crocket::auth`](#authentication) | unset |
| `CROCKET_AUTH_AUDIENCE` | `auth.audience` | unset (no `aud` check) |
| `CROCKET_AUTH_JWKS` | `auth.jwks` | discovered from the issuer |
| `CROCKET_AUTH_SECRET` | `auth.secret` | unset (HMAC off) |
| `CROCKET_AUTH_LEEWAY` | `auth.leeway` | `60s` |
| `CROCKET_AUTH_ROLES_CLAIM` | `auth.roles_claim` | `roles` |
| `CROCKET_AUTH_JWKS_REFRESH` | `auth.jwks_refresh` | `10min` |
| `CROCKET_DATABASE_URL` | `database.url`, for [`crocket::db`](#databases-crocketdb) | unset (libpq's `PG*` variables) |
| `CROCKET_DATABASE_POOL_SIZE` | `database.pool_size` | `8` |
| `CROCKET_DATABASE_POOL_WAIT` | `database.pool_wait` | `5s` |

`CROCKET_METRICS_LABELS` is read by `Metrics`. `crocket_serve`
uses `Config::from_env()` as is, with a 10 s request deadline and 5 s drain as its own
defaults.

## Databases: `crocket::db`

The `crocket::db` API (`Db&`, `db::Pool`, `find`, `insert`, `where`, ...) is generic;
each database is a backend you link. Today there is one, **`crocket::pg`**, for Postgres
on [libpqxx](https://github.com/jtv/libpqxx). It is built when libpqxx is found
(`apt install libpqxx-dev`): `target_link_libraries(app PRIVATE crocket::pg)`.
libpqxx 7.10 and 8.x both work; CI tests each.
`-DCROCKET_PG=OFF` skips it and `-DCROCKET_PG=ON` makes a missing libpqxx an error.
Programs that link only `crocket::crocket` are unaffected. Handlers name `Db&`, never
the backend. Another backend is not in this tree.
`db::Pool` opens `pool_size` connections concurrently when it is constructed and throws if it
cannot, so a database that is down at startup stops the process. Any connection that did
open is closed before the exception leaves the constructor. After that,
`GET /readyz` runs `select 1` and returns 503 while the check fails or while the
server is draining. A handler that cannot check out a connection gets 503 `db.busy`.

Your structs stay plain: no annotations and no base class.

```cpp
#include <crocket/db.hpp>

struct Hero {
  std::int64_t id;                    // the key: the member named id
  std::string name;                   // "Barry Allen"
  std::string alias;                  // "The Flash"
  std::optional<std::string> mentor;  // NULL when empty
};

[[= http::get("/heroes/{id}")]]
auto get(Db& db, std::int64_t id) -> std::optional<Hero> {
  return db.find<Hero>(id);           // nullopt: 404
}

[[= http::post("/heroes")]]
auto create(Db& db, Json<Hero> body) -> Created<Hero> {
  return {db.insert(*body)};          // fills in id; a unique violation is 409 db.conflict
}

[[= http::get("/robins")]]
auto robins(Db& db) -> std::vector<Hero> {
  return db.where(&Hero::mentor, "Bruce Wayne").order_by(&Hero::id);
}

int main() {
  auto cfg = Config::from_env();      // CROCKET_DATABASE_URL, CROCKET_DATABASE_POOL_SIZE, ...
  return build(cfg)
      .manage(db::Pool(cfg.database))
      .attach(Logger{}).attach(Metrics{})
      .mount("/", reflect_routes<^^api>())
      .launch();
}
```

Reflection reads the struct while compiling:

- **The table** is the type's name in plural snake_case: `Hero` is `heroes`, `HeroTeam`
  is `hero_teams`, `Category` is `categories`. To use another name, specialize
  `table_name` next to the struct:
  `template <> constexpr auto crocket::db::table_name<Hero> = "justice_league";`
- **The columns** are the data members, by name and in declaration order. The member
  named `id` is the key; the database fills it in on insert.
- **`std::optional<T>`** members read and write `NULL`.
- **`id` may be left out of a JSON body** (`{"name":"Barry Allen","alias":"The Flash"}`):
  it reads as 0, `insert()` never sends it, and the stored row comes back with the id
  the database assigned. An `id` a client does send is ignored on insert. OpenAPI does
  not list `id` as required. (The core hook is `json::omittable<T>`.)

| Call | Does |
|---|---|
| `db.find<Hero>(id)` | `std::optional<Hero>` |
| `db.insert(hero)` | inserts every member but `id`, sets `hero.id`, returns the stored `Hero` |
| `db.update(hero)` | writes every member to the row with `hero.id`; `false` if there is none |
| `db.erase<Hero>(id)` | deletes it; `false` if there was none |
| `db.where(&Hero::mentor, "Bruce Wayne")` | equality; `std::nullopt` is `IS NULL` |
| `db.where(&Hero::alias, db::like("Robin%"))` | also `db::ilike`, `ne`, `lt`, `le`, `gt`, `ge`, `db::in({...})` |
| `.where(...)`, `.order_by(&Hero::id, db::desc)`, `.limit(1)`, `.offset(n)` | chain them (conditions are ANDed) |
| `.all()`, `.first()`, `.count()` | run it; a range-for or converting to `std::vector<Hero>` runs it too |
| `db.all<Hero>()` | every row, to chain from |
| `db.sql<Hero>("select ... where ...", args...)` | the escape hatch: any SQL, columns decoded into `Hero` by position |
| `db.exec("update ...", args...)`, `db.connection()` | raw `pqxx::result`, and the libpqxx connection itself (transactions, `COPY`) |

Filters name columns with member pointers, so a typo does not compile. The SQL for
`find`, `insert`, `update` and `erase` is built while compiling; every statement is
prepared once per connection and rows are decoded straight into the members.

`Db& db` is managed state like any other: a route that takes it fails at ignite
without a `db::Pool`, and stays on workers, since it may wait for a connection. The
connection is checked out at the request's first query (waiting at most
`database.pool_wait` and the request's deadline, then 503 `db.busy`) and returned
when the handler ends. Outside a request, `pool.handle()` gives you a `Db` for
seeding, migrations and jobs. The pool is part of `/readyz` (`select 1`).

**Workers follow the pool.** A query blocks the worker running its handler, so
crocket can only have as many queries in flight as it has workers. Unless you set
the worker count yourself, crocket raises it to the pool size: with
`CROCKET_DATABASE_POOL_SIZE=16` on a 4-core machine you get 16 workers, not 4, and
all 16 connections can be busy at once. Idle workers sleep on a condition
variable, so the extra threads cost about 8 MB of virtual (not resident) stack
each and no CPU while idle. A count you set (`CROCKET_WORKERS`, `server.workers`
or `launch({.workers = n})`) is used as is, even when it is smaller than the pool.
That makes sense when only some routes use the database. The same rule applies to a
managed `Pool<T>` of your own. The worker count is capped at 1,024.

What it tells you, with no code of your own:

- `crocket_db_seconds{table,op}`, a histogram of query time (decoding included) per
  table and operation (`find`, `insert`, `update`, `erase`, `where`, `count`, `sql`),
  `crocket_db_pool_connections{state="idle"|"in_use"}`, `crocket_db_pool_size` and a
  `crocket_db_pool_wait_seconds` histogram (time spent waiting for a connection), in
  `Metrics`. The pool's in-use share feeds `crocket_dependency_saturation`, which
  lowers `crocket_saturation` when the database is what is full;
- `db_ms`, `db_wait_ms` (waiting for a pool connection) and `db_queries` on the
  request's `Logger` line, so `duration_ms - db_ms` is time spent outside the database.

Each query is timed with two `steady_clock` reads and three relaxed atomic adds,
about 70 ns, against a database round trip of tens of microseconds. Routes that never
take `Db&` pay nothing. See `examples/heroes.cpp` for a full CRUD API.

## Outbound HTTP: `crocket::client`

Link `crocket::client` (`target_link_libraries(app PRIVATE crocket::client)`).
`#include <crocket/client.hpp>` is not pulled in by `crocket.hpp`, and a program
that does not link `crocket::client` does not get the client. CMake builds it when
OpenSSL 3 is found (`-DCROCKET_CLIENT=AUTO`, the default). `ON` fails configure
without OpenSSL; `OFF` skips it. `crocket_hello` does not link it. The engine has a null check for the
client's loop hooks; in a stripped build that check fits in the existing
padding, so the hello binary is the same size.

The transport is h2o's HTTP client, on one of the server's event loops (the same
threads that read and write connections). There is no second network stack and no
blocking call: every method returns `Task`. A process that calls out before the
server is listening, or with no server at all, gets one loop of its own.

```cpp
#include <crocket/client.hpp>

using namespace std::chrono_literals;

return crocket::build(cfg)
    .manage(http::Client{{
        .base = "https://billing.internal",
        .timeout = 2s,
        .pool = 64,                              // connections to that host
        .retry = retry::idempotent(3),           // default
        .breaker = breaker::consecutive(5, 30s), // default
    }})
    .mount("/", reflect_routes<^^api>())
    .launch();
```

`base` is an absolute `http` or `https` URL. A path on it is a prefix:
`get("invoices/3")` joins it, `get("/invoices/3")` replaces it. `name` is the
Prometheus label (`upstream`). Leave it empty and the host is used, never the URL.
`pool` defaults to 64. `timeout` defaults to 2 seconds and `connect_timeout` to
500 ms. TLS verifies the peer against the default trust store unless
`verify_tls` is false; `ca_file` replaces that store. Response bodies are kept
up to `max_body` (1 MiB).

```cpp
[[= http::get("/heroes/{id}/invoice")]]
auto invoice(std::string id, State<http::Client> billing) -> Task<std::expected<Json<Invoice>, ApiError>> {
  auto r = co_await billing->get("/invoices/" + id);
  if (!r) co_return std::unexpected(r.error());          // timeout, connect, or open circuit
  if (r->status != 200)
    co_return std::unexpected(ApiError{502, "upstream.status", "billing rejected the invoice", {}});
  auto parsed = http::json<Invoice>(*r);
  if (!parsed) co_return std::unexpected(parsed.error());
  co_return Json<Invoice>{std::move(*parsed)};
}
```

`http::for_log` is the form to log. Header values whose names contain
`password`, `secret`, `token`, `authorization`, `cookie`, or `api_key` (and
`Idempotency-Key`) are `[redacted]`. `-` and `_` match. A call or a response
log counts the body and does not include it. `ClientOptions` logs as scheme,
host, and port; a set `ca_file` is `true` rather than a path. The headers and
body actually sent are unchanged. Logging a raw header string under a field
name that does not match the list above still prints it.

`co_await` yields `std::expected<Response, ApiError>`. An HTTP response, including
a 4xx or 5xx, is the success side: you still have the status and the body.
`http::json<T>` decodes that body the same way `Json<T>` reads a request, and
does not look at the status. Transport failures are the error side:

| Code | Status | When |
|---|---|---|
| `upstream.timeout` | 504 | The call's budget ran out, or the inbound request was canceled |
| `upstream.unavailable` | 503 | Connect, DNS, or a response body over `max_body` |
| `upstream.circuit_open` | 503 | The breaker is open; the call was not sent |

Returning that error from a handler sends it as-is.

**Deadline.** Inside a request the budget is `min(client timeout, Deadline.remaining() - 25ms)`.
The margin is so the handler can still write its response. A per-call `.timeout`
can only shorten that. The call stops when the request's `stop_token` fires
(the client went away, or the deadline did).

**Request id.** If the inbound request carried `x-request-id`, the upstream call
sends that same value. An id crocket generated itself is not sent, and
`traceparent` is not sent either. Set `propagate_request_id = false` on the
client to send neither.

**Retries** are on. `retry::idempotent(3)` is three more tries after the first
(four in all). Only GET, HEAD, PUT, DELETE, and OPTIONS are retried, plus any
call that sets `Idempotency-Key` (the `.idempotency_key` field, or the header).
POST and PATCH are not retried otherwise. The retry happens on a connect
failure, on 502, 503, or 504, or on 429. A 429 or 503 with `Retry-After` waits
that long instead of the backoff; the wait is full-jitter exponential otherwise
(20 ms, doubling, capped at 1 second) via `sleep_for`, so the worker is free and
cancellation still wins. Nothing sleeps past the deadline.

A **retry budget** keeps retries from multiplying. Over the last 10 seconds,
retries stay under 20% of calls to that upstream (`retry::Policy::budget`), with
at least 3 retries allowed so a quiet upstream can still retry
(`budget_min`). Past the budget, the call returns what it already has.

**Circuit breaker**, one per client, is on. `breaker::consecutive(5, 30s)` opens
after 5 failures in a row (connect errors, timeouts, 500, 502, 503, 504 — not
429, which means the upstream is up). While it is open, calls fail immediately
with `upstream.circuit_open`. After 30 seconds one probe goes through. Success
closes it. Another failure opens it again for twice as long, up to 5 minutes.
`breaker::rate(0.5, 20, 30s)` opens when half of the last 20 calls failed,
once 10 of them have been seen.

Turn either off for one call. These are aggregates, so designated initializers
are the opt-out:

```cpp
auto r = co_await billing->post("/charges", {.body = "{}", .retry = retry::none});
auto raw = co_await billing->get("/once", {.retry = retry::none, .breaker = breaker::none});
```

`retry::none` is a single try. `breaker::none` neither checks nor updates the
breaker. Any other per-call breaker value still uses the client's thresholds.

500 does not retry (it is the upstream's answer) but it does count toward the
breaker. 502, 503, and 504 do both.

**Metrics**, on the `Metrics` fairing, labeled by the client's `name`:

- `crocket_client_requests_total{upstream,method,status}` — one sample per call,
  after retries. `status` is the HTTP code, or `timeout`, `error`, `circuit_open`.
- `crocket_client_request_duration_seconds{upstream,method}` — the whole call.
- `crocket_client_breaker_state{upstream}` — 0 closed, 1 half-open, 2 open.

**Two services are two clients.** Managed state is one value per type, so a
second `.manage(http::Client)` fails at ignite. `.with_state<Tag>()` moves the
client into `State<http::Client::For<Tag>>`. `.name` is the Prometheus
`upstream` label; leave it empty and the host from `.base` is used.

```cpp
struct Billing;
struct Payments;

.manage(http::Client{{.base = "http://billing.internal", .name = "billing"}}.with_state<Billing>())
.manage(http::Client{{.base = "http://payments.internal", .name = "payments"}}.with_state<Payments>());

auto checkout(State<http::Client::For<Billing>> billing, State<http::Client::For<Payments>> payments)
    -> Task<std::expected<std::string, ApiError>>;
```

`examples/client_multi.cpp` builds as `crocket_client_multi_example`.
`BILLING_BASE` and `PAYMENTS_BASE` default to `http://127.0.0.1:9` and
`http://127.0.0.1:8`.

**Try it.** `examples/client.cpp` builds as `crocket_client_example`. It reads
`UPSTREAM_BASE` (default `http://127.0.0.1:9`, which refuses the connection).

```bash
UPSTREAM_BASE=http://127.0.0.1:9 ./build/crocket_client_example
```

`./dev bench client` times one localhost GET. gRPC outbound is not in this
client; that waits for 1.x.

## Production features

The pieces you turn on to run crocket in production: fairings (including `Shield` security headers and CORS), health checks, metrics, deadlines, and how errors are reported and logged.

### Fairings

Fairings are crocket's structured middleware, with Rocket's hook names. A fairing is
any movable type that has one or more of these members; there is no trait to implement
and no `info()`:

| Hook | When | Can |
|---|---|---|
| `void on_ignite(Ignite&)` | During `ignite()`, in attach order | Inspect state, config and routes; `ig.fail("...")` aborts launch |
| `void on_request(Request&)` | Before routing, in attach order | Rewrite the request |
| `std::optional<Response> on_request(Request&)` | Same | Also answer immediately and stop the chain |
| `void on_response(const Request&, Response&)` | After the response exists, in **reverse** attach order | Rewrite the response |
| `void on_shutdown()` | After the drain, in reverse attach order, before state is destroyed | Flush, close, say goodbye |

Differences from Rocket:

- **`on_request` can answer the request.** Returning a `Response` stops the chain, which
  is useful for maintenance mode and CORS preflights. Rocket's request fairings can only
  modify the request.
- **`on_response` runs in reverse attach order.** Fairings nest like layers: the first
  attached sees the request first and the response last.
- **`on_response` runs on every response, early rejections included.** That covers the
  engine's 413, 503 and 504, so logs and metrics never miss a request.

A response timer (compare Rocket's `RequestTimer`):

```cpp
struct Timer {
  void on_response(const Request& rq, Response& rs) {
    auto us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - rq.received).count();
    rs.headers.set("x-response-time", std::format("{} us", us));
  }
};
```

Maintenance mode, answering early:

```cpp
struct Maintenance {
  std::shared_ptr<std::atomic<bool>> on = std::make_shared<std::atomic<bool>>(false);

  std::optional<Response> on_request(Request& rq) {
    if (!*on || rq.path == "/healthz") return std::nullopt;   // carry on
    Response rs;
    rs.status = 503;
    rs.headers.set("retry-after", "120");
    rs.body = "down for maintenance\n";
    return rs;                                               // handler never runs
  }
};
```

Launch checks and cleanup:

```cpp
struct RequireKeyInProd {
  bool prod;
  void on_ignite(Ignite& ig) {
    if (prod && !ig.state<ApiKey>()) ig.fail("RequireKeyInProd: production needs a managed ApiKey");
  }
  void on_shutdown() { std::puts("bye"); }
};
```

A custom 404 page, standing in for a Rocket `#[catch(404)]`:

```cpp
struct NotFoundPage {
  void on_response(const Request& rq, Response& rs) {
    if (rs.status == 404 && !rq.header("accept").value_or("").contains("json")) {
      rs.body = "<h1>404</h1><p>Nothing here.</p>";
      rs.set_content_type("text/html; charset=utf-8");
    }
  }
};

crocket::build().attach(Timer{}).attach(Maintenance{}).attach(RequireKeyInProd{false}).attach(NotFoundPage{});
```

Fairings run concurrently on worker threads, so keep any shared state thread-safe.
`Maintenance` above uses an atomic behind a `shared_ptr` so you can keep a handle to
flip it.

Built-in fairings:

- **`Logger`:** one line per request with the request and trace ids, method, route
  template (never the raw path), handler, status, error code, duration, bytes in and
  out, protocol, client address, user agent, authenticated subject and log-only detail.
  Also lines at ignite and shutdown. See [Logging](#logging) for where lines go.
- **`Cors`:** deny-by-default CORS.
  - `Cors::allow_origins({...})` with `allow_methods`, `allow_headers`,
    `expose_headers`, `allow_credentials` and `max_age`.
  - Answers preflights itself, or 403 `cors.denied` for origins not on the list.
  - Refuses at ignite to combine credentials with `*`.
- **`Shield`:** security headers on every response, attached by default:
  `X-Content-Type-Options: nosniff`, `X-Frame-Options: DENY`,
  `Content-Security-Policy: default-src 'none'; frame-ancestors 'none'` and
  `Referrer-Policy: no-referrer`, plus `Strict-Transport-Security: max-age=31536000` on
  https (never for localhost). A header the handler set itself is left alone. Attach
  your own to change it, or `Shield::none()` to send nothing:
  ```cpp
  app.attach(Shield{}.set("content-security-policy", "default-src 'self'").remove("x-frame-options"));
  ```
- **`Metrics`:** Prometheus text at `GET /metrics`. See [Metrics](#metrics).
- **`OpenApi`:** the OpenAPI document at `GET /openapi.json`, and with `.docs`, a page to
  try the API. See [OpenAPI](#openapi).

### Health checks

Every app gets two built-in routes, `GET /healthz` and `GET /readyz`.

- **`/healthz`** answers 200 `{"status":"ok"}` while the process is serving. Use it for liveness.
- **`/readyz`** answers 200 `{"status":"ready","checks":{...}}` when every readiness
  check passes, and 503 `not_ready` when one fails. The checks are each managed type with
  a `bool ready() const` member, such as `Pool<T>` (see
  [Managed state and sentinels](#managed-state-and-sentinels)), and the `crocket::db` pool
  (`select 1`). During the drain on shutdown it answers 503 `server.draining`.

### Metrics

The `Metrics` fairing serves Prometheus text at `GET /metrics`, labeled by route template.

- `crocket_http_requests_total` and a duration histogram.
- `crocket_http_requests_in_flight`.
- `crocket_extractor_failures_total`.
- `crocket_connections`, `crocket_connections_per_ip_closed_total` and
  `crocket_request_body_bytes` (see [Limits](#limits)).
- `crocket_workers`, `crocket_workers_busy` and `crocket_workers_stuck` (still running
  after their request's deadline), and `crocket_requests_abandoned_total`. See
  [Deadlines and cancellation](#deadlines-and-cancellation).
- `crocket_build_info{version,commit,compiler,hostname} 1`, which says what is running where.
- **Capacity and autoscaling signals**, which say how close this instance is to its
  ceiling (see [Autoscaling on crocket_saturation](#autoscaling-on-crocket_saturation)):
  - `crocket_worker_busy_seconds_total` (counter, all workers together) and
    `crocket_worker_busy_ratio` (0..1, share of worker time spent in handlers since the
    previous scrape). CPU percent misleads for crocket, whose time is mostly kernel
    I/O; this counts handler time directly.
  - `crocket_request_queue_wait_seconds`, a histogram of how long requests waited for a
    worker after they were ready. Rising queue wait means the workers are full.
  - `crocket_event_loop_lag_seconds`, a histogram of how late each event loop's
    100 ms tick fires. It catches handlers that hold the loop and CPU throttling from
    container limits.
  - `crocket_requests_shed_total{reason="max_in_flight"|"max_body_memory"}`, requests
    answered 503 `server.busy` before a handler ran (see [Limits](#limits)). With
    `crocket_requests_abandoned_total` and 504s in `crocket_http_requests_total`, these
    say you scaled too late.
  - `crocket_pod_saturation` (0..1), pod-owned pressure: handler time that was not
    blocked on a dependency, queue wait, and event loop lag.
  - `crocket_dependency_saturation` (0..1), downstream pressure: the database pool,
    time workers spent blocked on a dependency, and dependency timeouts.
  - `crocket_saturation`, one 0..1 gauge, pod saturation times one minus dependency
    saturation, for HPA or KEDA. It asks whether another pod would help.
  - With `crocket::db`: `crocket_db_pool_size` and `crocket_db_pool_wait_seconds` (see
    [Databases](#databases-crocketdb)).
  - With `crocket::client`: `crocket_client_requests_total`,
    `crocket_client_request_duration_seconds`, and `crocket_client_breaker_state`
    (see [Outbound HTTP](#outbound-http-crocketclient)).

  Each worker job adds two `steady_clock` reads and a few relaxed stores to memory only
  that worker writes; each request handed to a worker adds one more clock read. No new
  locks or shared counters are on the request path.
- **Constant labels** on every series from `CROCKET_METRICS_LABELS`, a comma-separated
  `name=value` list (or pass them: `Metrics{"/metrics", {{"pod", "web-1"}}}`). In
  Kubernetes, fill it from the Downward API:
  ```yaml
  env:
    - name: POD_NAME
      valueFrom: {fieldRef: {fieldPath: metadata.name}}
    - name: CROCKET_METRICS_LABELS
      value: pod=$(POD_NAME)
  ```
- **Scrape each pod directly**, never through a load balancer or Service: each scrape
  would land on a different instance, so counters jump between them and `rate()` sees
  fake resets. Prometheus' Kubernetes service discovery (or a ServiceMonitor) scrapes pod
  IPs and adds `instance`/`pod` itself. Keep `/metrics` off the public listener, or
  behind auth.

### Autoscaling on crocket_saturation

`crocket_saturation` answers one question: will another pod help right now?

```
crocket_saturation = crocket_pod_saturation * (1 - crocket_dependency_saturation)
```

Each gauge is clamped to 0..1, and so is the product. A saturated dependency drives
it to 0, so an autoscaler does not add pods onto a database or upstream that is
already the limit. With no dependency pressure it equals `crocket_pod_saturation`,
which is what a service without a database scales on.

`crocket_pod_saturation` is the largest of:

| Input | Counts as 1.0 at |
| --- | --- |
| pod worker busy: `(worker busy time - dependency blocking time) / (window * workers)` | every worker busy for the whole window, not counting time blocked on a dependency |
| mean `crocket_request_queue_wait_seconds` in the window / 25 ms | 25 ms average wait for a worker |
| mean `crocket_event_loop_lag_seconds` in the window / 50 ms | loops 50 ms late on average |

`crocket_worker_busy_ratio` still reports handler time with dependency blocking left
in. Pod saturation uses the handler time that is left after that blocking is removed.

`crocket_dependency_saturation` is the largest of:

| Input | Counts as 1.0 at |
| --- | --- |
| database pool connections in use / `crocket_db_pool_size` (with `crocket::db`) | every connection checked out |
| dependency blocking time / `(window * workers)` | every worker blocked inside a dependency for the whole window |
| dependency deadlines in the window | one or more |

A dependency deadline is a pool acquire that gave up, a statement the database
canceled (SQLSTATE 57014, such as `statement_timeout`), or an outbound
`crocket::client` call that timed out. One in the scrape window counts as 1 even
when the pool still has free connections: the dependency already failed to answer
in time. None is 0. The signal does not depend on how long the window is.

The window is the time since the previous scrape of that `/metrics`, so scrape each
pod from one Prometheus (two scrapers would each see half windows). The pool share
is read at scrape time. Each input is capped at 1.

A busy pod and a healthy database (pod about 0.9, dependency about 0.05) gives
about 0.85: scale up. A slow or full database (dependency 1, pod about 0.02) gives
0: do not add pods. A long queue does not change that while the dependency is
saturated, because the queue is workers stuck downstream. Target about 0.7 to leave
headroom for spikes. Compare `crocket_db_pool_wait_seconds` and
`crocket_dependency_saturation` with the database's own CPU before scaling the
database out.

Outbound client calls suspend instead of blocking a worker, so their wait is not
dependency blocking time. A client timeout is a dependency deadline, which lowers
`crocket_saturation`.

With [prometheus-adapter](https://github.com/kubernetes-sigs/prometheus-adapter),
expose it as a pods metric and point an HPA at it:

```yaml
# prometheus-adapter rules
rules:
  - seriesQuery: 'crocket_saturation{namespace!="",pod!=""}'
    resources: {overrides: {namespace: {resource: namespace}, pod: {resource: pod}}}
    metricsQuery: 'max_over_time(crocket_saturation{<<.LabelMatchers>>}[1m])'
---
apiVersion: autoscaling/v2
kind: HorizontalPodAutoscaler
metadata: {name: heroes}
spec:
  scaleTargetRef: {apiVersion: apps/v1, kind: Deployment, name: heroes}
  minReplicas: 2
  maxReplicas: 20
  metrics:
    - type: Pods
      pods:
        metric: {name: crocket_saturation}
        target: {type: AverageValue, averageValue: "700m"}   # 0.7
```

Or with [KEDA](https://keda.sh), straight from Prometheus:

```yaml
apiVersion: keda.sh/v1alpha1
kind: ScaledObject
metadata: {name: heroes}
spec:
  scaleTargetRef: {name: heroes}
  minReplicaCount: 2
  maxReplicaCount: 20
  triggers:
    - type: prometheus
      metadata:
        serverAddress: http://prometheus.monitoring:9090
        query: sum(avg_over_time(crocket_saturation{app="heroes"}[1m]))
        threshold: "0.7"   # per replica: KEDA divides the sum by the target
```

Useful PromQL alongside it:

```promql
# Worker busy share over 5 minutes, independent of scrape timing
sum by (pod) (rate(crocket_worker_busy_seconds_total[5m])) / sum by (pod) (crocket_workers)
# p95 wait for a worker
histogram_quantile(0.95, sum by (le) (rate(crocket_request_queue_wait_seconds_bucket[5m])))
# Already late: requests shed or abandoned per second
sum(rate(crocket_requests_shed_total[5m])) + sum(rate(crocket_requests_abandoned_total[5m]))
```

Handlers crocket places on the event loop (async ones, or fast plain functions) never use
a worker, so an app that runs entirely on the loops shows up in event loop lag rather
than in the busy ratio.

### Deadlines and cancellation

Every request has a deadline (`timeouts.request`, default 30 s) and a stop
token. The token fires when the deadline passes or the client disconnects.

- **Extractors and pools** such as `Pool::checkout` honor the token automatically.
- **Handlers doing long work** can take a `Deadline` parameter and poll `expired()`.
- **At the deadline** the client gets 504 `deadline.exceeded` regardless of what the
  handler is doing.
- **A request still waiting for a worker** when its deadline passes, or when its client
  goes away (an HTTP/2 stream reset included), is dropped there: its handler never runs.
  `crocket_requests_abandoned_total` counts these.
- **A handler that ignores its deadline** keeps its worker until it returns. While it
  runs late, `crocket_workers_stuck` counts it. When it returns, crocket logs a warning
  naming the route and how late it was.

### Logging

`log::debug`, `log::info`, `log::warn` and `log::error` work anywhere: in a handler, in
code it calls, in a fairing, or outside any request.

```cpp
[[= http::post("/users")]]
auto create(Json<NewUser> body, Auth<> auth, State<Db> db) -> Result<Created<User>> {
  auto user = db->insert(*body);
  log::info("created user {user_id} on plan {plan}", user.id, body->plan);
  return Created<User>{user, std::format("/users/{}", user.id)};
}
```

```json
{"ts":"2026-10-05T14:03:07.250Z","level":"info","msg":"created user 42 on plan pro",
 "request_id":"5f0c…","trace_id":"4bf92f35…","route":"/users","handler":"api::create",
 "subject":"alice","user_id":42,"plan":"pro"}
```

- **Each `{name}` is a field as well as part of the text.** Arguments may be anything
  JSON can encode, structs included. A count that does not match the placeholders, a
  repeated name, or a name crocket writes itself (`request_id`, `msg`, ...) is a compile
  error. Write `{{` and `}}` for literal braces.
- **The request comes along by itself.** While crocket runs a handler and its fairings,
  every line carries that request's id, trace id (from a W3C `traceparent` header),
  route, handler and authenticated subject, at any depth of the call stack. Outside a
  request, lines carry none of these. A thread the handler starts takes the context
  with it explicitly:
  ```cpp
  auto ctx = log::context();
  std::thread([ctx] { log::Scope scope{ctx}; log::info("indexing {count} rows", n); }).detach();
  ```
- **Lines are written by a background thread**, so a slow terminal or log shipper never
  holds up a request. Under load it collects lines in batches, about a millisecond
  apart, and writes them in the order they were logged across all threads.
  `LocalClient` waits for a request's lines before `dispatch()` returns, and
  `app.flush_logs()` waits for everything so far.

`Config::log` controls everything:

```cpp
cfg.log.level = log::Level::debug;           // default info; Config::dev() uses debug
cfg.log.sample = 0.1;                        // keep 10% of successful request lines
cfg.log.slow = std::chrono::milliseconds{500}; // with sampling, always keep requests this slow
cfg.log.redact = {"password", "card"};       // fields shown as "[redacted]"
cfg.log.buffer = 10'000;                     // lines waiting for the writer
cfg.log.when_full = log::WhenFull::drop;     // or block
cfg.log.sink = [](std::string_view line) { ship(line); };   // default: stderr
```

| Option | Default | Meaning |
|---|---|---|
| `level` | `info` | Lines below it are skipped, request lines included (successes are `info`, 4xx `warn`, 5xx `error`). |
| `sample` | `1.0` | Share of request lines kept for responses below 400, chosen by request id, so the same request is kept on every instance. Errors are always kept, and so are requests slower than `slow`. Env: `CROCKET_LOG_SAMPLE`. |
| `slow` | `500ms` | With `sample` below 1, a request taking at least this long is logged whatever the sample decides; `0` turns that off. Env: `CROCKET_LOG_SLOW`. |
| `redact` | `password`, `secret`, `token`, `authorization`, `cookie`, `api_key` | A field whose name contains one of these is written as `"[redacted]"`, in the message too and inside structs. Case does not matter, and `-` and `_` are the same character, so `X-Api-Key` matches `api_key`. A string logged under some other name, such as `{value}`, is not scanned. |
| `buffer` | `10'000` | Lines waiting for the writer. Env: `CROCKET_LOG_BUFFER`. |
| `when_full` | `drop` | `drop` discards new lines while the buffer is full, then writes a warning with the count and adds it to `crocket_log_lines_dropped_total`. `block` makes the logging thread wait instead. |
| `sink` | stderr | Called on the writer thread with each line. |

Two mechanisms, and neither changes the bytes on the wire.

- **Field names.** The table above is what `log::info` and the other levels apply to arguments and to struct fields. `http::for_log` uses the same names and also treats `Idempotency-Key` as sensitive. A secret placed in a value whose name does not match is kept. That is the eager scrub already in place; it is not deferred.
- **Request header values.** While a request is current, every line passed to the log writer has the raw `Authorization`, `Proxy-Authorization`, and `Cookie` values replaced with `[redacted]` wherever those exact bytes appear. If `Authorization` is `Bearer` plus more than 16 characters, that token is replaced too, so it cannot show up as the subject or inside an error detail. A shorter bearer token is not stripped on its own: a short opaque value is often the subject, and the line is supposed to keep the subject. This does not look at other headers.

In the dev profile, lines are readable text instead of JSON:
`14:03:07.250 INFO  created user 42 on plan pro [5f0c…]`.

### Errors

Every error, whether from an extractor, a responder, the router or an exception, is an
[RFC 9457](https://www.rfc-editor.org/rfc/rfc9457) problem (`application/problem+json`)
and carries the request id:

```json
{"title":"Unprocessable Content","status":422,"detail":"email must contain '@'",
 "code":"user.email","request_id":"5f0c…"}
```

`ApiError{status, code, message, detail}` is the type behind it:

- `message` is the problem's `detail`, written for the client.
- `code` is a stable, dotted identifier that clients can switch on.
- `errors` lists failing fields as `{"pointer", "detail"}` pairs. `Json<T>` fills it
  from validation and decoding errors.
- `type` is an optional problem-type URI. It is left out when empty, which RFC 9457
  reads as `about:blank`, and `title` is the status's reason phrase.
- `detail` goes to the logs only, never to the client. The one exception is the
  [dev profile](#dev-profile), which adds it to error bodies as `debug`.
- An uncaught exception becomes 500 `internal`. Its `what()` is logged, never sent.
- A response header with CR, LF or NUL in its value, or an invalid name, also becomes
  500 `internal`, so a `Location` built from user input cannot inject headers. If an
  `on_response` fairing adds such a header, the engine drops it and reports it on stderr.

## Deployment

### Docker

Published images, from the [channels](#versions-and-channels) table:

- `ghcr.io/sean3z/crocket-hello`: the hello example, tagged `:0.5.3`, `:0.5` and
  `:stable` (the stable release), `:latest` and `:sha-<short>` (`main`). Pin `:0.5.3`
  in anything you deploy.
- `ghcr.io/sean3z/crocket-toolchain:gcc-16.2` and `:gcc-16.2-pg` are the same image:
  Ubuntu 26.04, GCC 16.2, h2o's build dependencies (OpenSSL, zlib, pkg-config), and
  libpqxx built with that GCC in C++26. CI uses `:gcc-16.2-pg`. `gcc` and `cc` are
  GCC 16.2, so CMake finds a C compiler with no `-DCMAKE_C_COMPILER`. Postgres apps
  link this libpqxx; Ubuntu's `libpqxx-dev` is built with another compiler, and the
  two ABIs do not match.

A minimal Dockerfile for the [quick start](#quick-start-hello-world-in-your-own-project)
app. The build fetches crocket `0.5.3` and h2o from GitHub. The toolchain image
links CMake binaries with an rpath to `/opt/gcc-16.2/lib64` and registers that
directory with the dynamic linker, so nothing sets `LD_LIBRARY_PATH`.

The runtime image is not the toolchain. Copy `/opt/gcc-16.2/runtime/` (the real
`libstdc++.so.6` and `libgcc_s.so.1`, not the linker symlinks) onto that rpath,
and install the shared libraries the binary still links: OpenSSL, zlib, and libpq
when the app uses `crocket::pg`
([docker/toolchain.Dockerfile](docker/toolchain.Dockerfile)).
[docker/hello.Dockerfile](docker/hello.Dockerfile) is the other way: it runs the
hello example inside the toolchain image, which already has those libraries.

```dockerfile
FROM ghcr.io/sean3z/crocket-toolchain:gcc-16.2 AS build
COPY . /src
WORKDIR /src
RUN cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
 && cmake --build build \
 && install -m755 build/hello_app /usr/local/bin/hello_app

FROM ubuntu:26.04
RUN apt-get update && apt-get install -y --no-install-recommends \
      libssl3t64 zlib1g ca-certificates \
 && rm -rf /var/lib/apt/lists/*
COPY --from=build /opt/gcc-16.2/runtime/ /opt/gcc-16.2/lib64/
COPY --from=build /usr/local/bin/hello_app /usr/local/bin/hello_app
EXPOSE 8000
CMD ["hello_app"]
```

An app that links `crocket::pg` adds `libpq5` to that `apt-get install`. The
release profile listens on `0.0.0.0:8000`; every `CROCKET_*`
[environment variable](#environment-variables) applies.

### Kubernetes

A Deployment using the built-in [health checks](#health-checks) and
[metrics](#metrics):

```yaml
apiVersion: apps/v1
kind: Deployment
metadata:
  name: hello
spec:
  replicas: 2
  selector:
    matchLabels: {app: hello}
  template:
    metadata:
      labels: {app: hello}
    spec:
      enableServiceLinks: false          # see below
      terminationGracePeriodSeconds: 30  # > preStop + drain + slowest request
      containers:
        - name: hello
          image: ghcr.io/sean3z/crocket-hello:0.5.3
          ports:
            - {name: http, containerPort: 8000}
          env:
            - name: POD_NAME
              valueFrom: {fieldRef: {fieldPath: metadata.name}}
            - name: CROCKET_METRICS_LABELS
              value: pod=$(POD_NAME)
            - name: CROCKET_EVENT_LOOPS  # match the CPU limit
              value: "2"
            - name: CROCKET_DRAIN_TIMEOUT
              value: 10s
          resources:
            requests: {cpu: "2", memory: 128Mi}
            limits: {cpu: "2", memory: 256Mi}
          livenessProbe:
            httpGet: {path: /healthz, port: http}
          readinessProbe:
            httpGet: {path: /readyz, port: http}
          lifecycle:
            preStop:
              exec: {command: ["sleep", "5"]}
```

- **Probes:** `/healthz` for liveness and `/readyz` for readiness. `/readyz` turns 503
  as soon as the drain starts, and while a managed pool or the database is down.
- **Shutdown:** on SIGTERM crocket stops accepting, answers its in-flight requests
  with `Connection: close`, and drains them for up to `timeouts.drain`
  (`CROCKET_DRAIN_TIMEOUT`, 10 s by default). The `preStop` sleep keeps the pod serving
  until the Service has stopped sending it new connections. Keep
  `terminationGracePeriodSeconds` above `preStop` + the drain + your slowest request.
- **CPU:** set `CROCKET_EVENT_LOOPS` to the CPU limit. crocket counts the CPUs in its
  affinity mask, which a CPU quota doesn't change.
- **Service links:** a Service named `crocket` makes Kubernetes inject
  `CROCKET_PORT=tcp://...`, which crocket refuses to start with. Set
  `enableServiceLinks: false`, or name the Service something else.
- **Metrics:** the image above runs the hello example, which doesn't attach `Metrics`;
  your app does. Scrape each pod directly (see [Metrics](#metrics)), with the Prometheus
  Operator a ServiceMonitor on port `http`, path `/metrics`, or Prometheus' Kubernetes
  pod discovery.

## Versions and channels

crocket uses [Semantic Versioning](https://semver.org/). While on 0.x, a minor bump
(0.1 → 0.2) may break the API, and patch releases are fixes and additions only. Each
release is in [CHANGELOG.md](CHANGELOG.md) and on
[GitHub Releases](https://github.com/sean3z/crocket/releases). 1.0 is not released.
There is no compatibility shim: for each minor you cross, read that version's
Changed section and rebuild. Pin a tag or a commit for a vendored copy. `main` moves.
The API stability and support policy is [docs/STABILITY.md](docs/STABILITY.md).

| Channel | Git ref | Docker tags (`ghcr.io/sean3z/crocket-hello`) | For |
|---|---|---|---|
| **stable** (default) | the latest `X.Y.Z` tag, now `0.5.3` | `:0.5.3`, `:0.5`, `:stable` | Everyone |
| latest (opt-in) | `main`, every merge | `:latest`, `:sha-<short>` | Trying what's next |
| experimental (opt-in) | `X.Y.Z-rc.N` pre-release tags | `:X.Y.Z-rc.N`, `:experimental` | Testing risky changes |

Every tag of `ghcr.io/sean3z/crocket-hello` is signed with Sigstore, keyless, by
the release workflow. A stable or experimental release also attaches a CycloneDX
and an SPDX software bill of materials to the GitHub Release.
[SECURITY.md](SECURITY.md#signed-images-and-sboms) has the commands to check a
signature and to fetch the bill of materials.

The version is in `<crocket/version.hpp>` (included by `<crocket/crocket.hpp>`):
`crocket::version::string` (`"0.5.3"`), `major`/`minor`/`patch`, `commit` (the short git
commit at configure time, or `-DCROCKET_GIT_COMMIT=...`) and `compiler`.

For a vendored copy or a git submodule, use
`FetchContent_Declare(crocket SOURCE_DIR path/to/crocket)` instead.

Linking `crocket::crocket` adds C++26 and `-freflection` to your target. crocket's
own examples and tests are not built, and h2o stays private: it is not in your
headers or your CMake cache. An installed tree is used with
`find_package(crocket CONFIG)`; see [Install](#install).

You need:

- **GCC 16.2 or later, on Linux.** That is the only supported compiler.
  Ubuntu 26.04's `g++-16` package is too old (see [Building](#building) and
  [docs/STABILITY.md](docs/STABILITY.md)).
- **CMake 3.28 or later**, and Ninja or Make.
- **OpenSSL and zlib development headers** (`libssl-dev`, `zlib1g-dev`), and `perl`,
  which h2o's build runs to generate a header.
- **Network access on the first configure**, to fetch h2o (a 7 MB tarball) from GitHub.
  Set `FETCHCONTENT_SOURCE_DIR_H2O` to a local checkout to build offline.

`cmake --install` installs the CMake package described under [Install](#install).

## Building

The toolchain used for development is GCC 16.2, CMake 4.2 and Ninja on Ubuntu 26.04.
`-std=c++26 -freflection` is a `PUBLIC` compile option of the `crocket` target.
You also need OpenSSL and
zlib development headers and `perl` for h2o (`./dev setup` installs them).

GCC 16.2 or later is required. Ubuntu 26.04's `g++-16` package is a pre-release
snapshot (`16-20260322`) whose reflection bugs break any translation unit that mounts
routes. Its errors start with `accessing uninitialized member 'crocket::detail::Binding::kind'`.

CMake links with lld when it can, then mold, then the default linker. Each candidate
is tried with a real test link, because mold 2.40 cannot link with GCC 16.

h2o is pinned to a commit in `cmake/h2o.cmake`, because it has had no release tag since
2019. `./dev h2o-update` moves the pin to the newest h2o and runs the full test suite;
see [docs/ENGINE.md](docs/ENGINE.md#updating-h2o). An application that links with
`-Wl,--gc-sections` drops the parts of h2o crocket never calls, about 300 KB.

Options:

- `CROCKET_BUILD_EXAMPLES` builds `crocket_hello`, `crocket_serve`, `crocket_grpc`, `crocket_auth_example` when `crocket::auth` is on, and `crocket_client_example` and `crocket_client_multi_example` when `crocket::client` is on. `CROCKET_BUILD_TESTS` builds the tests. Both are ON when crocket is the top-level project and OFF when it is a dependency.
- `CROCKET_CLIENT` is `AUTO` (build the outbound HTTP client when OpenSSL 3 is present), `ON`, or `OFF`.
- `CROCKET_AUTH` is `AUTO`, `ON`, or `OFF` for JWT. `ON` fails without OpenSSL 3 or without the client. Left on `AUTO`, auth is off when the client is off.
- `CROCKET_PG` is `AUTO`, `ON`, or `OFF` for `crocket::pg`. `ON` fails when libpqxx is missing. 7.10 and 8.x both work.
- `CROCKET_INSTALL` installs the CMake package (`find_package(crocket)`). ON when crocket is the top-level project, OFF when it is a dependency.

## Working on crocket

`./dev` is the entry point for developing crocket itself. Applications using crocket
don't need it.

```bash
./dev setup        # apt packages (asks for sudo)
./dev gcc          # build GCC 16.2 into ~/.local/gcc-16.2 (about 10 minutes on 32 cores)
./dev watch hello  # run an example; rebuild and restart it on every save
./dev check        # release build plus the full ctest, before calling a change done
```

`./dev help` lists every command. CI (`.github/workflows/ci.yml`) runs `./dev check`
in `ghcr.io/sean3z/crocket-toolchain:gcc-16.2-pg` on every push to `main` and every
pull request. The image already has GCC 16.2 and libpqxx, so the job does not run
`./dev setup` or `./dev gcc`. It caches ccache, not a compiler build. A second job
builds libpqxx 8 and runs the database test.
[`.github/workflows/consumer.yml`](.github/workflows/consumer.yml) uses the same image:
it installs crocket into a prefix and builds `tests/consumer` with `find_package`. Builds go to `build-dev/` (Debug), `build/`
(release) and `build-fuzz/` (see [Fuzzing](#fuzzing)), configured from `CMakePresets.json`. `./dev` picks the compiler in this
order: `$CROCKET_CXX`, GCC 16.2 in `~/.local/gcc-16.2`, then `g++-16`.

### Building from source

```bash
git clone https://github.com/sean3z/crocket && cd crocket
./dev setup     # apt packages for Ubuntu 26.04 (asks for sudo once)
./dev gcc       # builds GCC 16.2 into ~/.local/gcc-16.2 (the slow part)
./dev check     # release build plus the full test suite
./build/crocket_hello
curl localhost:8000/hello/Rocketeer/42   # Hello, 42 year old named Rocketeer!
```

### Benchmarks

```bash
./dev bench --save main          # on main: load and micro benchmarks, kept as a baseline
./dev bench --compare main       # on a branch: the change from main; exits 1 if >10% worse
./dev bench micro                # in-process only (seconds)
./dev bench load router wait     # chosen load scenarios
./dev bench --vs-h2o load        # and against h2o alone: what crocket adds per request
./dev bench auth                 # me(Auth<>): off, cache hit, cache miss
./dev bench client               # one localhost GET through http::Client
```

`load` runs [h2load](https://nghttp2.org/documentation/h2load-howto.html) against
`crocket_bench` ([bench/server.cpp](bench/server.cpp)) over HTTP/1.1 and h2c, and reports
requests per second, p50 and p99 latency, non-2xx responses, and the server's CPU time per
request (`server_us_per_req`: user plus kernel, all threads):

| Scenario | Request | Measures |
|---|---|---|
| `plaintext` | `GET /plaintext` | The pipeline with the least work |
| `json` | `GET /json` | Encoding a small struct |
| `orders` | `POST /orders` | Decoding and encoding a 1 KB order |
| `router` | `GET /api/v39/users/7/orders/9` | A route matched last among about 200 |
| `wait` | `GET /wait` | A handler that blocks its worker for 20 ms |
| `wait_async` | `GET /wait_async` | A handler that suspends for 20 ms without holding a worker |
| `plaintext_async`, `json_async`, `orders_async`, `router_async` | the same under `/async` | The same handlers as `Task<T>`, which run on the event loop with no handoff |

`micro` ([bench/micro.cpp](bench/micro.cpp)) times routing, the in-process request
pipeline and JSON, and counts heap allocations per operation. `./dev bench auth`
([bench/auth.cpp](bench/auth.cpp)) is separate: it times `me(Auth<>)` with no auth
parameter, a verified-token cache hit, and a cache miss, for RS256, ES256 and
EdDSA. Results are saved in `bench/results/`, which git ignores: numbers compare
only on the same machine, with the same load on it. The load generator shares the
machine with the server, so treat differences of a few percent as noise.

When h2load itself runs out of CPU, requests per second measures the client, not the
server, and `./dev bench` warns: `h2load's threads were 98% busy, so req/s is the client's
limit`. CPU per request does not depend on the client, so compare that instead. `--duration`, `--clients` and `--threads` (h2load's) change the load. `--realistic`
attaches `Logger` and `Metrics` to the server, as most production apps do.

Cross-framework comparisons (Rocket, Axum, Fastify, Spring Boot, FastAPI, Drogon and
others) live in [crocket-bench](https://github.com/sean3z/crocket-bench), and the published
results are at [crocket.dev/benchmarks](https://crocket.dev/benchmarks/).

`--vs-h2o` runs [bench/h2o.cpp](bench/h2o.cpp), h2o with crocket's engine setup (one event
loop per physical core, the same listeners, h2c with prior knowledge) and a handler that
answers from constants with only a `content-type` header. It covers the `plaintext`,
`json`, `orders` and `router` scenarios and their `_async` twins, over HTTP/1.1 and h2c.
The last column, crocket's CPU per request minus h2o's, is what crocket adds to a request:
routing, extractors, JSON, fairings, and the headers it sends by default (`date`,
`x-request-id`, an ETag and `Shield`'s four).

### Fuzzing

```bash
./dev fuzz                         # every target, 60 s each
./dev fuzz request --seconds 600   # one target, for longer
./dev fuzz json --save             # keep inputs that reach new code in tests/fuzz/corpus
./dev fuzz h2 --replay build-fuzz/crashes/crash-h2-…   # run one input again
./dev fuzz json --seconds 30 --seed 1                  # the same mutations again
```

A fuzzer feeds generated inputs to code that parses untrusted bytes, looking for
crashes, memory errors, hangs and broken invariants. [tests/fuzz](tests/fuzz) has a
target per parser:

| Target | Input | Also checks |
|---|---|---|
| `json` | Any JSON document | It writes out and parses back to the same text |
| `json_typed` | JSON read into a struct with every kind of member, annotation and variant | It writes out and reads back the same |
| `proto` | A protobuf message with every field kind | It encodes the same twice |
| `query` | Query strings and percent-encoding | Decoding never lengthens the text |
| `route` | Paths against a route table, and the same text as a template | A literal template matches its own path |
| `request` | Whole requests (method, target, headers, body, client address) through the pipeline, with every extractor, `Cors`, `Metrics`, trusted proxies, conditional and range requests, and gRPC | Status is 100–599, response headers are valid, JSON bodies parse |
| `h2` | HTTP/2 frame sequences sent to a running server over h2c: bodies with and without content-length, padding, `CONTINUATION`, window updates, resets, settings | The server keeps answering, and no request is left in flight |

Each target starts from its seed inputs in `tests/fuzz/corpus/<target>/` and mutates
them. `./dev fuzz` builds `build-fuzz/` with AddressSanitizer and coverage
instrumentation, so an input that reaches new code is kept and mutated further. (crocket
is GCC 16.2+ only, so libFuzzer, which needs Clang, is out; the harness in `tests/fuzz/fuzz.cpp`
does the same job.) A problem leaves the input in `build-fuzz/crashes/` (`crash-<target>-<hash>`
or `hang-<target>-<hash>`). Replay it with `./dev fuzz <target> --replay` on that file.
When the fix is in, copy the file into `tests/fuzz/corpus/<target>/` under a name you
choose and commit that copy. `ctest` runs every file in the corpus before it mutates,
so the crash stays fixed. `--save` is the only switch that writes new inputs into the
corpus; leave it off unless you mean to review and commit them.

In `ctest`, each target runs its corpus and two seconds of mutations, without coverage.
That is what pull-request CI runs. A separate job,
[`.github/workflows/fuzz.yml`](.github/workflows/fuzz.yml), runs `./dev fuzz` with
AddressSanitizer and coverage once a day and when someone starts it by hand. Each
target gets at most 90 seconds (45 by default). `all` is that budget per target, about
eight targets, plus `jwt` when `crocket::auth` was built. The job stops at 30 minutes.
It does not pass `--save`, and it does not commit. A crash or a hang fails the job
and uploads `build-fuzz/crashes/` (the input, `run.txt` with the seed, and `fuzz.log`)
for 14 days. Download that directory and replay the file locally, as above, then
promote it into the corpus yourself. A crash is a vulnerability: report it as
[SECURITY.md](SECURITY.md) describes.

### Tests

| Test | What it checks |
|---|---|
| `acceptance` | The request pipeline in-process via `LocalClient`, with no sockets. Covers [acceptance criteria](docs/DESIGN.md#acceptance-criteria) 1–4 and 6, plus routing, responders, request ids, log lines, application logging (templates, context, redaction, sampling, levels, a full buffer), metrics, health checks, CORS, pools, the dev profile, header validation, trusted proxies, allowed hosts, `Shield`, ETags, 304s and ranges. |
| `json` | JSON in-process: round trips, field paths, the 64-bit range and `as_string`, UTF-8 checking and repair, duplicate keys, limits, every annotation, chrono, variants, validation, the regex engine (including inputs that make backtracking engines hang) and problem+json bodies from `Json<T>`. |
| `cpus` | The default number of event loops: physical cores from CPU topology, counting hyperthread siblings once, honoring the affinity mask, and falling back when topology is missing. |
| `placement` | Adaptive placement with durations handed in, not a live clock: 1,000 fast samples promote and log it, a sample at the 100 µs limit resets the streak, one slow sample on a loop stays, eight inside the window demote and log why, one stall demotes at once, the retry hold blocks the next promotion, and a `Pool` route stays on workers. |
| `router` | The route tree against a linear scan of every route, over 2,000 random route tables: the same candidates in the same order, the same captures, HEAD falling back to GET, and the same methods for 405. |
| `static` | Static files in-process: a directory and `#embed` bytes, content types, index files, SPA fallback, routes winning, dotfiles, symlink and path-traversal misses, conditional requests, ranges, and fairings (Shield, CORS, metrics, allowed hosts). |
| `async` | `Task<T>` handlers in-process: suspension and resumption, request context after a resume, the hop back from a foreign library's thread, `callback<T>()` (later, now, twice, abandoned), exceptions after a resume, async gRPC methods, and 200 concurrent sleeping handlers. |
| `compile_fail.*` | Programs that must not compile. Covers acceptance item 5, where the `{age}` vs `years` diagnostic must name both identifiers, plus other misuses and a control file that must compile. |
| `consumer` | `tests/consumer`, a small application that adds crocket with FetchContent, builds with only `crocket::crocket` linked (no C++ standard of its own), and serves one request. It also fails if crocket's targets or h2o's options leak into the application's cache. The same project, driven by `find_package` after `cmake --install`, is [`.github/workflows/consumer.yml`](.github/workflows/consumer.yml). |
| `tls_h2` | Real sockets, self-signed TLS, ALPN h2 and http/1.1, and the handler suite over both, including custom headers, `Date`, `X-Request-Id`, CORS preflight, 431 for oversized headers and too many headers, a 304 for a matching `If-None-Match`, security headers, 20 async handlers sharing 2 workers, and a deadline waking a sleeping task, requests queued past their deadline never running their handler, and `crocket_workers_stuck` for handlers that ignore the deadline. Also adaptive placement on the socket: a plain route starts on workers, and a `Pool` route stays there. Promotion, a single slow sample, and demotion are `placement`, which feeds the durations in, because a shared runner cannot promise 1,000 wall-clock samples under 100 µs. Also h2 bodies larger than the flow-control window, chunked uploads, a 413 that keeps the h1 connection, a handler longer than the h2 idle timeout, TLS certificate reload (a replaced file, a broken one, SIGHUP, a request in flight across it), connection limits (waiting at `max_connections`, closed past `max_connections_per_ip`), `http2_max_streams` in SETTINGS, `max_body_memory`, and graceful drain (acceptance item 7). Needs `openssl` and a curl built with HTTP/2. Uses ports 18443 and 8000. |
| `grpc` | Protobuf encoding byte for byte, decode errors, unary calls, status mapping, the generated `.proto` and mount validation, in-process. |
| `openapi` | The OpenAPI document for an API using every parameter, body and return type, checked piece by piece (schemas for every member kind and annotation, variants, recursion, name clashes, every `$ref` resolving), and served by the `OpenApi` fairing with its docs page. |
| `db` | `crocket::db` against a real Postgres: table names, the generated SQL, insert, find, update, erase, every filter, the escape hatch, 409 on a unique violation, a `table_name` override, and `Db&` in handlers with its log fields, metrics and `/readyz`. Needs `CROCKET_TEST_DATABASE_URL`; skipped without it. |
| `client` | `crocket::client`: retry and breaker decisions, designated-initializer call shapes, a localhost GET/POST (retries, `Idempotency-Key`, `Retry-After`, budget, circuit open, timeout), deadline and `x-request-id` propagation from a handler, and the client metrics. `client_not_in_core` checks those strings are absent from `crocket_hello`. |
| `fuzz.*` | Each [fuzz target](#fuzzing): its corpus, then two seconds of mutations. |
| `grpc_h2` | `crocket_grpc` over real sockets, driven by curl: h2 with prior knowledge and over TLS, trailers, trailers-only errors, custom metadata, HTTP/1.1 on the h2 port, and 300 KB requests and replies with and without `Content-Length`. Uses ports 18551 and 18552. |
| `idle` | Real sockets. An idle connection from an untrusted peer closes at `timeouts.idle`; one from a `proxy.trusted` address stays open past it and takes another request. Covers HTTP/1.1 keep-alive and HTTP/2 prior knowledge, and a handler longer than the short idle timeout. |

## Roadmap

What's planned on the way to 1.0, including features not in crocket yet, is tracked in
[Roadmap to 1.0](https://github.com/sean3z/crocket/issues/37).

## Contributing

How to build, test, and open a pull request is [CONTRIBUTING.md](CONTRIBUTING.md).
The code of conduct is [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md).

Issues and pull requests are welcome. Report a vulnerability in private, as
[SECURITY.md](SECURITY.md) describes, not in a public issue. Style for new and touched code is [docs/style.md](docs/style.md). To get a working tree, follow
[Building from source](#building-from-source): `./dev setup`, `./dev gcc`, then
`./dev check` runs the release build and the full test suite. [Working on crocket](#working-on-crocket)
covers the rest of `./dev`, [Benchmarks](#benchmarks) (`./dev bench --compare main`
for a change that touches the request path), [Fuzzing](#fuzzing) and [Tests](#tests).
Changes are listed in [CHANGELOG.md](CHANGELOG.md).

## License

crocket is released under the [MIT license](LICENSE).

It links [h2o](https://github.com/h2o/h2o) statically into your program. h2o is
MIT-licensed, and so are the libraries it bundles into it (picotls, quicly,
picohttpparser, hiredis, libyrmcds, libgkc and cloexec). A binary you distribute must
include their notices: `LICENSE` in the h2o source, and each library's license under
its `deps/` directory. OpenSSL is linked dynamically under the Apache License 2.0, and
zlib under the zlib license.
