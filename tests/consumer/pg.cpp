// Links crocket::pg. Does not connect to Postgres: the point is that the
// installed component compiles and links, headers and libpqxx included.
#include <crocket/db.hpp>

#include <cstddef>

int main() {
  using size_fn = std::size_t (crocket::db::Pool::*)() const;
  size_fn fn = &crocket::db::Pool::size;
  return fn == nullptr ? 1 : 0;
}
