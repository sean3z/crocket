# API stability and support

crocket 1.0 is not released. A release before 1.0 follows the 0.x rules on
this page. The rules under "From 1.0" apply once 1.0 is released. This is
the public API freeze described in the
[roadmap](https://github.com/sean3z/crocket/issues/37).

## Public API

The public API is the names in namespace `crocket` that are not in
`crocket::detail`, declared in the headers under `include/crocket/` other than
`include/crocket/detail/`.

`<crocket/crocket.hpp>` is the umbrella. It includes `app.hpp`, `async.hpp`,
`extract.hpp`, `fairings.hpp`, `files.hpp`, `grpc.hpp`, `http.hpp`, `json.hpp`,
`pool.hpp`, `proto.hpp`, `reflect.hpp`, `request.hpp`, `responder.hpp`,
`state.hpp`, `task.hpp`, and the generated `<crocket/version.hpp>`. `app.hpp`
includes `log.hpp`, so `crocket::log` is part of the same surface.

These headers are public too, and the umbrella does not include them. Each one
belongs to an optional target. The target is off when its dependency is
missing, unless the matching `CROCKET_*` option is `ON`, in which case
configure fails:

| Header | Target | Built when |
|---|---|---|
| `client.hpp` | `crocket::client` | `CROCKET_CLIENT` is not `OFF`, and OpenSSL 3 is found |
| `auth.hpp` | `crocket::auth` | `CROCKET_AUTH` is not `OFF`, OpenSSL 3 is found, and `crocket::client` is on |
| `db.hpp` | `crocket::pg` | `CROCKET_PG` is not `OFF`, and libpqxx is found |

`crocket::db` is the API those callers use. `crocket::pg` is the Postgres
backend. libpqxx 7.10 and 8.x are the versions the tests build. `db.hpp`
includes libpqxx because that API returns `pqxx` types.

Also public, as documented in the README for a given release:

- The fields of `Config` and the `CROCKET_*` environment variables in
  [Environment variables](../README.md#environment-variables).
- The CMake options `CROCKET_CLIENT`, `CROCKET_AUTH`, `CROCKET_PG`,
  `CROCKET_BUILD_EXAMPLES`, `CROCKET_BUILD_TESTS`, and `CROCKET_INSTALL`, and
  the target names in the table above, including `crocket::crocket`.
- `find_package(crocket CONFIG)` after `cmake --install`, when
  `CROCKET_INSTALL` is on (the default for a top-level build).
  `crocket::crocket` is always exported. `pg`, `client`, and `auth` are
  optional components and are present only when that library was built.
  C++26 and `-freflection` travel with the target. Compatibility is
  `SameMinorVersion`. The installed h2o static library is private to the
  package. See the README section [Install](../README.md#install).
- `crocket::version::string`, `major`, `minor`, and `patch` in the generated
  `<crocket/version.hpp>`.

`version::commit` and `version::compiler` record the build. They are not a
stable value across builds.

crocket is a static library. There is no ABI promise. A release can add a
field to a public type and require every application to rebuild, which 0.4.0
and 0.5.1 already did. Compile against the headers from the same commit as
the static library you link.

## Not public

- `crocket::detail` and everything under `include/crocket/detail/`, including
  when a public header includes it.
- Headers and functions under `src/`, including `engine.hpp` and `router.hpp`.
- h2o: its headers, its types, and the commit pinned in `cmake/h2o.cmake`.
  The pin moves when the engine is updated. It is not an API an application
  includes. `crocket.hpp` does not include it.
- `./dev`, `tests/`, `examples/`, `bench/`, and the wording of the docs. The
  behavior the README documents for a release is what that release does. The
  sentences can be edited.
- The text of a compiler diagnostic, except where the README shows the
  diagnostic a misuse is meant to produce.
- Features listed as not built yet on the
  [1.0 roadmap](https://github.com/sean3z/crocket/issues/37), including
  streaming, OpenTelemetry, and rate limiting. Their absence is not a
  compatibility break.
- Redaction of an arbitrary application string. What is redacted is the
  behavior [SECURITY.md](../SECURITY.md) and the README describe.

## Versioning before 1.0

crocket uses [Semantic Versioning](https://semver.org/). While the version is
0.x, a minor bump may break the public API. A patch release is fixes and
additions only. There is no compatibility shim: read that version's Changed
section and rebuild. `0.2.0` removed `LaunchOptions` in the minor that
introduced `Config`. There was no deprecation release in between. 0.x has
no deprecation window.

`main` moves and is not a release. An `X.Y.Z-rc.N` tag is a pre-release, not
a stable release. Pin a tag or a commit.

## From 1.0

These rules apply once 1.0 is released. They do not apply to 0.x.

- Semantic versioning applies to the public API above. A breaking change
  bumps the major version. A compatible addition bumps the minor. A fix that
  does not break that API bumps the patch.
- A public name is deprecated in the changelog, and kept, for at least one
  minor release. Deprecated APIs are removed only in a major. A patch
  release does not remove public API. The notice is the changelog entry. A
  `[[deprecated]]` attribute may be added on the declaration.

## Compilers

GCC 16.2 or later on Linux is the only supported compiler. The language is
C++26, with `-std=c++26 -freflection`. The `crocket` target adds
`-freflection`. Ubuntu 26.04's packaged `g++-16` snapshot (`16-20260322`)
is not supported. Its reflection bugs break a translation unit that mounts
routes.

Clang will be supported once mainline Clang ships C++26 reflection (P2996).

## Platforms

Supported: Linux, as tested on Ubuntu 26.04 with GCC 16.2, CMake 3.29 or
later, and Ninja. That is the configuration the test suite runs in.

macOS, Windows, and other distributions are not part of this support promise.
A program may build elsewhere. This policy does not say it will.

## Security fixes

Security fixes ship on the latest minor and the previous minor. Today that
is 0.5.x and 0.4.x. A fix on a line ships as a new patch of that minor.
When a newer minor is released, the older of those two lines stops
receiving fixes. `main` and `X.Y.Z-rc.N` tags are not supported releases.
Minors older than the previous one are not maintained.

This is the same rule as [SECURITY.md](../SECURITY.md). How to report a
vulnerability, what is in scope, and the response targets (acknowledge
within 3 business days, a confirmation within 10, a fix or mitigation
within 90 of confirmation) are in that file.

Reports go through the
[GitHub private security advisory form](https://github.com/sean3z/crocket/security/advisories/new)
only. This repository does not publish a security email address.
