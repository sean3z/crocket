#pragma once
// Task<T>: a lazy coroutine type handlers may return instead of T.
//
// A handler returning Task<T> runs on its connection's event loop: it must not
// block, and while it waits the loop serves other connections. Code in a Task
// always runs on that loop (in LocalClient, on a worker), with the request's
// context (log lines, Deadline): an awaitable from another library that resumes
// on its own thread is followed by a hop back.

#include <atomic>
#include <coroutine>
#include <exception>
#include <optional>
#include <semaphore>
#include <thread>
#include <type_traits>
#include <utility>

namespace crocket {

template <class T = void>
class Task;

namespace detail {

class Exchange;
/// The request this thread is running (null outside a request).
Exchange* current_exchange() noexcept;
/// Resumes `h` on a crocket worker with `ex`'s request context; with no
/// request, on a small pool of its own.
void resume_on_worker(Exchange* ex, std::coroutine_handle<> h);

/// Awaitables that resume on a crocket worker themselves (sleep_for, callback):
/// a Task awaits them as they are.
template <class A>
concept ResumesOnWorker = requires { std::remove_cvref_t<A>::crocket_resumes_on_worker; };

template <class T>
class Hop;
template <class T> inline constexpr bool is_task_v = false;
template <class T> inline constexpr bool is_task_v<Task<T>> = true;
template <class T> inline constexpr bool is_task_v<Hop<T>> = true;

/// sync_wait's stack gate. The ramp sets ramp_done only after it has returned,
/// so a worker must not resume that frame before then: final_suspend destroys it.
struct SyncGate {
  std::atomic<bool> ramp_done{false};
  std::atomic<bool> ready{false};
  std::binary_semaphore sem{0};
  std::thread::id owner{std::this_thread::get_id()};

  void wait_for_ramp() noexcept {
    if (std::this_thread::get_id() == owner) return;
    while (!ramp_done.load(std::memory_order_acquire)) ramp_done.wait(false, std::memory_order_acquire);
  }
};

inline thread_local SyncGate* t_sync_gate = nullptr;

inline auto current_sync_gate() noexcept -> SyncGate* { return t_sync_gate; }

struct SyncGateInstall {
  SyncGate* prev;
  explicit SyncGateInstall(SyncGate* g) noexcept : prev(std::exchange(t_sync_gate, g)) {}
  ~SyncGateInstall() { t_sync_gate = prev; }
  SyncGateInstall(const SyncGateInstall&) = delete;
};

struct TaskPromiseBase {
  std::coroutine_handle<> continuation = std::noop_coroutine();
  SyncGate* gate = nullptr;
  std::exception_ptr error;

  std::suspend_always initial_suspend() noexcept { return {}; }
  struct FinalAwaiter {
    bool await_ready() noexcept { return false; }
    template <class P>
    auto await_suspend(std::coroutine_handle<P> h) noexcept -> std::coroutine_handle<> {
      // The continuation may be sync_wait's frame. Resume it only after that
      // call has returned and finished writing the frame.
      if (auto* gate = h.promise().gate) gate->wait_for_ramp();
      return h.promise().continuation;
    }
    void await_resume() noexcept {}
  };
  FinalAwaiter final_suspend() noexcept { return {}; }
  void unhandled_exception() noexcept { error = std::current_exception(); }
};

/// Every co_await in a Task: crocket's own awaitables as they are, anything
/// else through hop() so the task continues on a worker.
template <class A>
decltype(auto) worker_await(A&& a);

template <class T>
struct TaskPromise : TaskPromiseBase {
  std::optional<T> value;
  Task<T> get_return_object() noexcept;
  template <class A>
  decltype(auto) await_transform(A&& a) { return worker_await(std::forward<A>(a)); }
  template <class U = T>
  void return_value(U&& v) { value.emplace(std::forward<U>(v)); }
  T take() {
    if (error) std::rethrow_exception(error);
    return std::move(*value);
  }
};

template <>
struct TaskPromise<void> : TaskPromiseBase {
  Task<void> get_return_object() noexcept;
  template <class A>
  decltype(auto) await_transform(A&& a) { return worker_await(std::forward<A>(a)); }
  void return_void() noexcept {}
  void take() {
    if (error) std::rethrow_exception(error);
  }
};

}  // namespace detail

template <class T>
class [[nodiscard]] Task {
 public:
  using promise_type = detail::TaskPromise<T>;
  using value_type = T;

  explicit Task(std::coroutine_handle<promise_type> h) noexcept : h_(h) {}
  Task(Task&& o) noexcept : h_(std::exchange(o.h_, {})) {}
  Task& operator=(Task&& o) noexcept {
    if (this != &o) { reset(); h_ = std::exchange(o.h_, {}); }
    return *this;
  }
  ~Task() { reset(); }

  bool await_ready() const noexcept { return !h_ || h_.done(); }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
    h_.promise().continuation = caller;
    h_.promise().gate = detail::current_sync_gate();
    return h_;
  }
  T await_resume() { return h_.promise().take(); }

 private:
  void reset() {
    if (h_) h_.destroy();
    h_ = {};
  }
  std::coroutine_handle<promise_type> h_;
};

namespace detail {

/// Hop<T>: what hop() returns; a Task without the await rewrite (it is the rewrite).
template <class T>
struct HopPromise : TaskPromiseBase {
  std::optional<T> value;
  Hop<T> get_return_object() noexcept;
  template <class U = T>
  void return_value(U&& v) { value.emplace(std::forward<U>(v)); }
  T take() {
    if (error) std::rethrow_exception(error);
    return std::move(*value);
  }
};
template <>
struct HopPromise<void> : TaskPromiseBase {
  Hop<void> get_return_object() noexcept;
  void return_void() noexcept {}
  void take() {
    if (error) std::rethrow_exception(error);
  }
};

template <class T>
class [[nodiscard]] Hop {
 public:
  using promise_type = HopPromise<T>;
  explicit Hop(std::coroutine_handle<promise_type> h) noexcept : h_(h) {}
  Hop(Hop&& o) noexcept : h_(std::exchange(o.h_, {})) {}
  ~Hop() {
    if (h_) h_.destroy();
  }
  bool await_ready() const noexcept { return false; }
  std::coroutine_handle<> await_suspend(std::coroutine_handle<> caller) noexcept {
    h_.promise().continuation = caller;
    h_.promise().gate = current_sync_gate();
    return h_;
  }
  T await_resume() { return h_.promise().take(); }

 private:
  std::coroutine_handle<promise_type> h_;
};
template <class T>
Hop<T> HopPromise<T>::get_return_object() noexcept {
  return Hop<T>(std::coroutine_handle<HopPromise<T>>::from_promise(*this));
}
inline Hop<void> HopPromise<void>::get_return_object() noexcept {
  return Hop<void>(std::coroutine_handle<HopPromise<void>>::from_promise(*this));
}

/// Back onto a worker of the request's app.
struct ToWorker {
  Exchange* ex;
  bool await_ready() const noexcept { return false; }
  void await_suspend(std::coroutine_handle<> h) const { resume_on_worker(ex, h); }
  void await_resume() const noexcept {}
};

template <class T>
Task<T> TaskPromise<T>::get_return_object() noexcept {
  return Task<T>(std::coroutine_handle<TaskPromise<T>>::from_promise(*this));
}
inline Task<void> TaskPromise<void>::get_return_object() noexcept {
  return Task<void>(std::coroutine_handle<TaskPromise<void>>::from_promise(*this));
}

/// Anything with await_ready/await_suspend/await_resume.
template <class A>
concept Awaiter = requires(A a, std::coroutine_handle<> h) {
  { a.await_ready() } -> std::convertible_to<bool>;
  a.await_suspend(h);
  a.await_resume();
};
template <class A>
concept Awaitable = Awaiter<A> || requires(A a) { { std::move(a).operator co_await() } -> Awaiter; };

template <class A>
using await_result_t = decltype([] {
  if constexpr (Awaiter<A>) return std::type_identity<decltype(std::declval<A&>().await_resume())>{};
  else return std::type_identity<decltype(std::declval<A>().operator co_await().await_resume())>{};
}())::type;

/// Awaits `a`; if it resumed on another thread (its library's), moves back to a
/// worker before the task continues.
template <class A>
Hop<await_result_t<std::remove_cvref_t<A>>> hop(A&& a) {
  Exchange* ex = current_exchange();
  auto before = std::this_thread::get_id();
  if constexpr (std::is_void_v<await_result_t<std::remove_cvref_t<A>>>) {
    co_await std::forward<A>(a);
    if (std::this_thread::get_id() != before) co_await ToWorker{ex};
  } else {
    auto v = co_await std::forward<A>(a);
    if (std::this_thread::get_id() != before) co_await ToWorker{ex};
    co_return v;
  }
}

template <class A>
decltype(auto) worker_await(A&& a) {
  using U = std::remove_cvref_t<A>;
  if constexpr (is_task_v<U> || ResumesOnWorker<U> || !Awaitable<U>) return std::forward<A>(a);
  else return hop(std::forward<A>(a));
}

struct SyncWaitDriver {
  struct promise_type {
    SyncGate* gate;
    // The first coroutine parameter is the gate the waiter blocks on.
    template <class... Rest>
    explicit promise_type(SyncGate& g, Rest&...) noexcept : gate(&g) {}
    auto get_return_object() noexcept -> SyncWaitDriver { return {}; }
    auto initial_suspend() noexcept -> std::suspend_never { return {}; }
    auto final_suspend() noexcept {
      struct Signal {
        SyncGate* gate;
        auto await_ready() noexcept -> bool { return false; }
        auto await_suspend(std::coroutine_handle<> h) noexcept -> void {
          // Copy first: destroy() frees this awaiter along with the frame.
          // The ramp has already returned (workers wait on ramp_done), so the
          // frame is not being written on the caller anymore.
          auto* g = gate;
          g->ready.store(true, std::memory_order_release);
          h.destroy();
          g->sem.release();
        }
        auto await_resume() noexcept -> void {}
      };
      return Signal{gate};
    }
    auto return_void() noexcept -> void {}
    auto unhandled_exception() noexcept -> void { std::terminate(); }
  };
};

template <class R, class A, class Out>
auto sync_wait_run(SyncGate& gate, A& a, std::exception_ptr& err, Out& out) -> SyncWaitDriver {
  (void)gate;
  try {
    if constexpr (std::is_void_v<R>) {
      co_await std::move(a);
      out.emplace('\0');
    } else {
      out.emplace(co_await std::move(a));
    }
  } catch (...) {
    err = std::current_exception();
  }
}
}  // namespace detail

/// Blocks the calling thread until the awaitable completes. If the awaitable
/// completes synchronously everything runs inline on this thread.
template <detail::Awaitable A>
auto sync_wait(A&& awaitable) -> detail::await_result_t<std::remove_cvref_t<A>> {
  using R = detail::await_result_t<std::remove_cvref_t<A>>;
  detail::SyncGate gate;
  detail::SyncGateInstall install{&gate};
  std::exception_ptr error;
  std::optional<std::conditional_t<std::is_void_v<R>, char, std::remove_reference_t<R>>> result;
  detail::sync_wait_run<R>(gate, awaitable, error, result);
  // The call has returned, so workers may resume and destroy its frame.
  gate.ramp_done.store(true, std::memory_order_release);
  gate.ramp_done.notify_all();
  gate.sem.acquire();
  (void)gate.ready.load(std::memory_order_acquire);
  if (error) std::rethrow_exception(error);
  if constexpr (!std::is_void_v<R>) return std::move(*result);
}

}  // namespace crocket
