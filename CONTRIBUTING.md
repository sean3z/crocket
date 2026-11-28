# Contributing

Issues and pull requests are welcome. Report a vulnerability in private, as
[SECURITY.md](SECURITY.md) describes, not in a public issue and not in a pull
request. Questions go to
[GitHub Discussions](https://github.com/sean3z/crocket/discussions/categories/q-a).
The code of conduct is [CODE_OF_CONDUCT.md](CODE_OF_CONDUCT.md).

## Build

crocket is C++26. The supported compiler is GCC 16.2 or later. The `crocket`
target sets C++26 and, for GCC, adds `-freflection` as a public compile option,
so a program that links `crocket::crocket` does not repeat those flags. The
flags are `-std=c++26 -freflection`.

Ubuntu 26.04's packaged `g++-16` snapshot is not usable. The README explains
why, and [Building from source](README.md#building-from-source) is how to
install packages and build GCC 16.2 on that release. `./dev` then picks the
compiler in this order: `$CROCKET_CXX`, GCC 16.2 under `~/.local/gcc-16.2`,
then `g++-16`.

Bloomberg's [clang-p2996](https://github.com/bloomberg/clang-p2996) is
experimental. For Clang, the target also adds `-fexpansion-statements`,
`-fannotation-attributes`, and `-fparameter-reflection`. CI runs that fork
as an experimental job. GCC 16.2 remains the supported compiler. A Clang
that does not implement P2996 cannot build crocket. See
[docs/STABILITY.md](docs/STABILITY.md).

`./dev` is the entry point for working on crocket. It needs CMake 3.29 or
later (what [CMakePresets.json](CMakePresets.json) requires) and Ninja. With
GCC 16.2 on your path:

```bash
./dev help
./dev check
./dev test -R cpus
```

`./dev check` configures the release tree in `build/` and runs the full
`ctest` suite. Run it before you call a change done. `./dev test` is that
suite on the debug tree in `build-dev/`. Arguments after `test` go to `ctest`,
so `./dev test -R cpus` runs the `cpus` test.

The `db` test skips unless `CROCKET_TEST_DATABASE_URL` points at Postgres.
`tls_h2` and `grpc_h2` need `curl` and `openssl`. `logging` needs `curl`. The
README's [Tests](README.md#tests) table is the list of what each one covers.

## Style

Follow [docs/style.md](docs/style.md) for new code and for the lines you
touch. Don't reformat a file to match it, and don't rename a public API for
style. There is no `.clang-format`. clang-format mangles the reflection syntax
this tree uses (`[[= ...]]`, `template for`, `[: ... :]`).

The language is C++26. Functions use a trailing return type. `main` in the
examples and tests is `int main()`, as in `examples/hello.cpp`:

```cpp
[[= http::get("/hello/{name}/{age}")]]
auto hello(std::string_view name, std::uint8_t age) -> std::string {
  return std::format("Hello, {} year old named {}!", age, name);
}

int main() {
  return build(Config::from_env())
      .mount("/", reflect_routes<^^api>())
      .launch();
}
```

American English in comments, docs, and identifiers you choose. A protocol
token stays as published (`Cancelled` in gRPC).

## Commits and pull requests

Pull requests target `main` and need a maintainer review.

A commit subject is an imperative sentence, capitalized, without a trailing
period: `Fix SIGTERM teardown on the loop that owns the sockets`. The body
says why. Match the commits already on `main`.

A user-visible change gets an entry under `## [Unreleased]` in
[CHANGELOG.md](CHANGELOG.md), in the same style as the entries already there,
including a link to the pull request. A change with no user-visible effect
does not need one.

Don't bump the version in `CMakeLists.txt`, don't push a tag, and don't publish
a GitHub Release. A release is cut by the maintainer pushing an `X.Y.Z` tag.

A change that touches the request path should be compared with
`./dev bench --compare`, as the README's [Benchmarks](README.md#benchmarks)
section describes. Parser changes should keep the fuzz corpus in mind; see
[Fuzzing](README.md#fuzzing).
