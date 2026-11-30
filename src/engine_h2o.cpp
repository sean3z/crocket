// The wire engine: h2o (libh2o-evloop) on several event-loop threads, each with
// its own listening socket on the port, and handlers on a shared worker pool.
// This is the only translation unit in libcrocket that includes h2o.
// crocket::client (src/client.cpp) includes it too, and only when that
// library is linked. The two crocket_client_loop_* hooks below are weak so a
// binary that does not link the client pays for a null check and nothing else.
//
// Flow per HTTP transaction (an h1 request or an h2 stream; h2o gives each its
// own h2o_req_t):
//
//   on_req              build Request from h2o's parsed request, arm the deadline,
//                       reject early (431 / 413 / 400), else take the body
//   on_body             (write_req.cb) append, enforce max_body_bytes, ask h2o for
//                       more with proceed_req; dispatch at the end of the body
//   (worker)            Crocket::handle -> h2o_multithread message
//   on_completions      write status, headers, body, and trailers over h2
//   on_deadline         deadline hit: cancel token, answer 504
//   dispose_session     h2o freed the request (response sent or client gone):
//                       cancel token, forget the session
//
// See docs/ENGINE.md.

#include "engine.hpp"
#include "cpus.hpp"
#include "identity.hpp"
#include "crocket/grpc.hpp"

#include <h2o.h>
#include <h2o/http1.h>
#include <h2o/http2.h>
#include <h2o/httpclient.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <deque>
#include <functional>
#include <latch>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace crocket::detail {
namespace {

using namespace std::chrono_literals;

/// After answering early (413, 504, ...) an h1 connection keeps reading and
/// dropping the rest of the body, one piece at a time, until it ends, so the
/// connection can be reused. When it cannot (Connection: close, a request h2o
/// rejects, or drain), h2o half-closes instead: the response is flushed,
/// shutdown(SHUT_WR) lets the client read it, and unread bytes are discarded
/// until EOF or timeouts.linger. The bytes are not stored. HTTP/2 and upgraded
/// connections (WebSocket) are not lingered.

std::atomic<bool> g_stop{false};
std::atomic<bool> g_reload{false};  // SIGHUP: load the TLS certificate and key again
constexpr std::size_t kMaxLoops = 256;
std::array<std::atomic<int>, kMaxLoops> g_wake_fds{};  // each loop's eventfd, -1 when unused
std::atomic<std::size_t> g_wake_count{0};

extern "C" void on_hangup(int) { g_reload.store(true); }

extern "C" void on_signal(int) {
  g_stop.store(true);
  // write() is async-signal-safe; each event loop reads its eventfd and wakes.
  for (std::size_t i = 0, n = g_wake_count.load(); i < n; ++i)
    if (int fd = g_wake_fds[i].load(); fd >= 0) {
      std::uint64_t one = 1;
      (void)!::write(fd, &one, sizeof one);
    }
}

enum class Phase : std::uint8_t { Body, Running, Writing };

class Loop;
struct Session;

/// An h2o timer that knows its session. h2o hands back the h2o_timer_t*, which
/// is the first member of this standard-layout struct.
struct TimerRef {
  h2o_timer_t timer;
  Session* s;
};

struct Session {
  Loop* loop = nullptr;
  h2o_req_t* req = nullptr;  // valid until dispose_session
  std::uint64_t txn = 0;     // 0 once the request no longer waits for a worker
  Phase phase = Phase::Body;
  Request meta;  // the request without its body, for early/late rejections
  std::string body;
  std::size_t body_held = 0;  // counted in Stats::body_bytes (max_body_memory) until the session ends
  bool head_only = false;
  bool discarding = false;  // answered before the body was in: read and drop the rest
  std::size_t discarded = 0;
  // h2o handed over a piece of the body (req->entity) that proceed_req has not
  // released yet. h2o allows exactly one proceed_req(req, nullptr) per piece.
  bool piece_held = false;
  std::stop_source stop;  // tokens handed out keep its state alive past the session
  Response res;          // kept here until h2o has sent it
  TimerRef deadline{};   // request_timeout -> 504
  TimerRef kick{};       // the next proceed_req, run outside h2o's own callbacks
};

/// Lives in the request's memory pool; h2o calls dispose_session when it frees
/// the request, whether the response was sent or the client went away.
struct SessionRef {
  Session* s;
};

struct Receiver {
  h2o_multithread_receiver_t rx;
  Loop* loop;
};

/// A finished handler, posted from a worker to the event loop.
struct Done {
  h2o_multithread_message_t msg;
  std::uint64_t txn;
  Response* res;
};

/// A job for the event loop itself: an async handler to resume there.
struct LoopJob {
  h2o_multithread_message_t msg;
  std::move_only_function<void()> run;
};

h2o_generator_t g_generator = {nullptr, nullptr};  // the whole body goes in one h2o_send

const h2o_iovec_t kHttp1Alpn[] = {{const_cast<char*>("http/1.1"), 8}, {nullptr, 0}};

constexpr bool status_has_body(int st) { return !(st < 200 || st == 204 || st == 304); }

std::string_view view(h2o_iovec_t v) { return {v.base ? v.base : "", v.len}; }

class Loop;

/// What every event loop shares: h2o's configuration, TLS, the worker pool and
/// its queues, and the counts the drain waits on.
class Engine final : public Executor {
 public:
  Engine(Crocket& app, const ServerConfig& opts) : app_(app), opts_(opts), cfg_(app.config()) {}

  int run();

  /// Executor: resumes a suspended handler on a worker. Ahead of new requests,
  /// and kept at shutdown (unlike requests that have not started).
  void post(std::move_only_function<void()> job) override {
    {
      std::lock_guard lk(jobs_m_);
      resumes_.push_back(std::move(job));
    }
    jobs_cv_.notify_one();
  }

  static int on_req_cb(h2o_handler_t* self, h2o_req_t* req);

 private:
  friend class Loop;

  bool setup_tls();
  /// A TLS context from the certificate and key files, or nullptr.
  SSL_CTX* load_tls() const;
  /// Loads the certificate again and hands it to every loop for new connections;
  /// on failure, keeps the current one and logs why.
  void reload_tls(const char* why);
  /// What the certificate and key files are now (inode, mtime, size), to notice a change.
  struct TlsFiles {
    std::uint64_t cert_ino;
    std::int64_t cert_mtime, cert_size;
    std::uint64_t key_ino;
    std::int64_t key_mtime, key_size;
    bool operator==(const TlsFiles&) const = default;
  };
  TlsFiles tls_files() const;
  /// A bound socket on the port: listening, or with `probe` only bound (to
  /// check that nobody else holds the port).
  int open_listener(std::uint16_t port, bool reuse_port, bool probe = false);
  /// One h2o configuration. `trusted_peer` is the long-idle context: its HTTP/1
  /// read gap matches `idle`, because h2o arms that gap while a keep-alive
  /// connection waits for the next request. Ordinary peers keep h2o's 5 s gap.
  auto init_config(h2o_globalconf_t& config, std::uint64_t idle, bool trusted_peer) -> void;

  // --- worker side ---------------------------------------------------------------
  void start_workers(unsigned n);
  void worker_loop(unsigned index);
  bool wait_workers_idle(Clock::time_point until);
  void stop_workers();
  void queue_job(std::move_only_function<void()> job) {
    {
      std::lock_guard lk(jobs_m_);
      jobs_.push_back(std::move(job));
    }
    jobs_cv_.notify_one();
  }

  Crocket& app_;
  const ServerConfig& opts_;
  const Config& cfg_;

  h2o_globalconf_t config_{};
  h2o_globalconf_t config_trusted_{};
  bool trusted_conf_ = false;  // config_trusted_ was initialized (proxy.trusted is set)
  SSL_CTX* ssl_ = nullptr;  // the current one; each loop holds a reference of its own
  bool tls_ = false;
  TlsFiles tls_files_{};
  std::vector<std::unique_ptr<Loop>> loops_;

  std::mutex jobs_m_;
  std::condition_variable jobs_cv_;
  std::condition_variable idle_cv_;
  std::deque<std::move_only_function<void()>> jobs_;     // new requests
  std::deque<std::move_only_function<void()>> resumes_;  // suspended handlers to continue
  unsigned busy_ = 0;
  bool stopping_ = false;
  std::vector<std::thread> workers_;
  std::atomic<std::size_t> outstanding_{0};  // dispatched, response not yet delivered

  // --- connection limits ----------------------------------------------------------
  friend void on_connection_close(void* data);
  friend void on_ip_connection_close(void* data);
  /// Counts a new connection, or false at max_connections.
  bool admit_connection();
  /// A connection closed: below the limit again, so loops that paused accepting resume.
  void connection_closed();
  /// Counts a connection from `ip`, or false at max_connections_per_ip.
  bool admit_ip(const std::string& ip);
  void ip_closed(const std::string& ip);
  std::atomic<unsigned> paused_loops_{0};
  std::mutex ip_m_;
  std::unordered_map<std::string, unsigned> per_ip_;  // only with max_connections_per_ip
  /// Disposing an h2o context unregisters that configuration's proxy socket-pool
  /// timer. Every loop shares each pool's one timer, so loops dispose one at a time.
  std::mutex dispose_m_;

  // Shutdown, in phases the loops and run() take in turn.
  std::optional<std::latch> loops_drained_;
  std::atomic<bool> workers_stopped_{false};
};

/// One event loop: an h2o context (and a second one for proxy.trusted peers,
/// when any are configured), its own listening socket (SO_REUSEPORT spreads
/// connections across loops), and every request on its connections. Everything
/// here runs on the loop's thread, except the completion messages workers post to it.
class Loop final : public Executor {
 public:
  Loop(Engine& e, int listen_fd);
  ~Loop() override;

  /// Executor: runs `job` on this loop's thread (async handlers resume here).
  void post(std::move_only_function<void()> job) override {
    h2o_multithread_send_message(&jobs_rx_.rx, &(new LoopJob{{}, std::move(job)})->msg);
  }

  /// The loop's thread: serve until stop, then drain and close (see Engine::run).
  void serve();
  [[nodiscard]] auto drained() const noexcept -> bool { return drained_.load(std::memory_order_acquire); }
  [[nodiscard]] bool cleaned_up() const { return cleaned_up_; }
  [[nodiscard]] int wake_fd() const { return wake_fd_; }
  /// New connections use `fresh` (whose reference this loop takes over).
  void use_tls(SSL_CTX* fresh);
  /// At max_connections: stop taking connections, so they wait in the kernel's
  /// queue; resume_accepting() starts again once one has closed.
  void pause_accepting();
  void resume_accepting();
  [[nodiscard]] bool paused() const { return paused_.load(); }

  // h2o callbacks (C function pointers into the loop).
  int on_req(h2o_req_t* req);
  static int on_body_cb(void* ctx, int is_end_stream) {
    auto* s = static_cast<Session*>(ctx);
    return s->loop->on_body(s, is_end_stream != 0);
  }
  static void on_deadline_cb(h2o_timer_t* t) {
    auto* s = reinterpret_cast<TimerRef*>(t)->s;
    s->loop->on_deadline(s);
  }
  static void on_kick_cb(h2o_timer_t* t) {
    auto* s = reinterpret_cast<TimerRef*>(t)->s;
    s->loop->on_kick(s);
  }
  static void dispose_session(void* p) {
    auto* s = static_cast<SessionRef*>(p)->s;
    s->loop->forget(s);
  }
  static void on_completions_cb(h2o_multithread_receiver_t* rx, h2o_linklist_t* messages) {
    reinterpret_cast<Receiver*>(rx)->loop->on_completions(messages);
  }
  static void on_jobs_cb(h2o_multithread_receiver_t*, h2o_linklist_t* messages) {
    while (!h2o_linklist_is_empty(messages)) {
      auto* j = reinterpret_cast<LoopJob*>(messages->next);
      h2o_linklist_unlink(&j->msg.link);
      std::unique_ptr<LoopJob> owned(j);
      owned->run();
    }
  }
  static void on_accept_cb(h2o_socket_t* listener, const char* err) {
    static_cast<Loop*>(listener->data)->on_accept(listener, err);
  }
  static void on_wake_cb(h2o_socket_t* sock, const char*) { h2o_buffer_consume(&sock->input, sock->input->size); }
  static void on_lag_tick_cb(h2o_timer_t* t) { reinterpret_cast<LagTick*>(t)->loop->on_lag_tick(); }

 private:
  int on_body(Session* s, bool end);
  void on_deadline(Session* s);
  void on_kick(Session* s);
  void on_completions(h2o_linklist_t* messages);
  void complete(std::uint64_t txn, Response&& res);
  void on_accept(h2o_socket_t* listener, const char* err);
  /// The peer is in proxy.trusted, so the connection takes the long-idle context.
  [[nodiscard]] auto from_trusted_peer(h2o_socket_t* sock) const -> bool;
  void forget(Session* s);
  /// Records how late the lag tick fired (crocket_event_loop_lag_seconds) and links the next.
  void on_lag_tick();
  void link_lag_tick();

  Request build_request(h2o_req_t* req, std::size_t& header_bytes, std::size_t& header_count) const;
  bool take_body(Session* s, h2o_iovec_t chunk);
  void dispatch(Session* s);
  void reject(Session* s, const ApiError& err) { respond(s, app_.reject(s->meta, err)); }
  void respond(Session* s, Response res);
  void kick(Session* s) {
    if (!h2o_timer_is_linked(&s->kick.timer)) h2o_timer_link(ctx_.loop, 0, &s->kick.timer);
  }
  [[nodiscard]] std::size_t open_connections() const {
    auto count = [](const h2o_context_t& ctx) {
      auto& n = ctx._conns.num_conns;
      return n.idle + n.active + n.shutdown;
    };
    return count(ctx_) + (trusted_ ? count(trusted_ctx_) : 0);
  }

  Engine& e_;
  Crocket& app_;
  const ServerConfig& opts_;
  const Config& cfg_;

  h2o_context_t ctx_{};
  h2o_accept_ctx_t accept_ctx_{};
  h2o_context_t trusted_ctx_{};
  h2o_accept_ctx_t trusted_accept_{};
  bool trusted_ = false;  // trusted_ctx_ is initialized
  h2o_socket_t* listener_ = nullptr;
  h2o_socket_t* wake_ = nullptr;
  int wake_fd_ = -1;
  Receiver done_rx_{};
  Receiver jobs_rx_{};
  std::atomic<bool> drained_{false};  // release on this loop, acquire in Engine::run
  bool cleaned_up_ = false;
  bool disposed_ = false;  // h2o context and evloop freed on this loop's thread
  std::atomic<bool> paused_{false};  // not accepting: at max_connections

  std::uint64_t next_txn_ = 1;
  std::unordered_map<std::uint64_t, Session*> live_;

  /// A timer every kLagTick: how much later than due it fires is how long
  /// something held the loop (a handler placed on it, a burst of I/O).
  struct LagTick {
    h2o_timer_t timer;  // first: h2o hands back its address
    Loop* loop;
    Clock::time_point due;
  } lag_{};
  static constexpr std::chrono::milliseconds kLagTick{100};
};

/// The loop that runs on this thread (h2o calls one handler for every context).
thread_local Loop* t_loop = nullptr;
/// This worker's slot in Stats::worker_deadline.
thread_local std::atomic<std::int64_t>* t_worker_deadline = nullptr;
/// This worker's busy time and queue wait, and when its current job started.
thread_local WorkerUsage* t_worker_usage = nullptr;
thread_local std::int64_t t_job_start_ns = 0;
/// Nested dependency calls on this worker. Only the outermost sets dep_since_ns.
thread_local int t_dep_depth = 0;
std::atomic<std::uint64_t> g_dependency_deadlines{0};

std::int64_t steady_ns(Clock::time_point t) {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

int Engine::on_req_cb(h2o_handler_t*, h2o_req_t* req) { return t_loop->on_req(req); }

// ---- request construction ---------------------------------------------------------

Request Loop::build_request(h2o_req_t* req, std::size_t& header_bytes, std::size_t& header_count) const {
  Request rq;
  rq.protocol = req->version >= 0x200 ? std::string_view("h2") : std::string_view("http/1.1");
  rq.tls = e_.tls_;  // TLS or not for every listener, whatever :scheme claims
  rq.method_text = std::string(view(req->method));
  rq.method = http::parse_method(rq.method_text);

  // From the raw target, not h2o's path_normalized: that decodes %2F into a
  // '/' before splitting, so "/files/a%2Fb" would route as three segments.
  auto raw = view(req->path);
  auto query_at = raw.find('?');
  rq.path = normalize_path(raw.substr(0, query_at)).value_or(std::string());  // "": a NUL, rejected below
  if (query_at != std::string_view::npos) rq.query = parse_query(raw.substr(query_at + 1));

  header_bytes = req->method.len + req->path.len;
  header_count = req->headers.size;
  for (std::size_t i = 0; i < req->headers.size; ++i) {
    const h2o_header_t& h = req->headers.entries[i];
    rq.headers.add(view(*h.name), view(h.value));
    header_bytes += h.name->len + h.value.len;
  }
  // h2 carries the host in :authority, which h2o keeps out of the header list.
  if (!rq.headers.contains("host") && req->input.authority.len) rq.headers.add("host", view(req->input.authority));

  sockaddr_storage ss{};
  if (socklen_t n = req->conn->callbacks->get_peername(req->conn, reinterpret_cast<sockaddr*>(&ss)); n) {
    char host[NI_MAXHOST];
    if (std::size_t len = h2o_socket_getnumerichost(reinterpret_cast<sockaddr*>(&ss), n, host); len != SIZE_MAX)
      rq.peer_addr.assign(host, len);
  }
  rq.received = Clock::now();
  return rq;
}

// ---- event loop handlers -------------------------------------------------------------

int Loop::on_req(h2o_req_t* req) {
  auto* s = new Session;
  s->loop = this;
  s->req = req;
  s->txn = next_txn_++;
  h2o_timer_init(&s->deadline.timer, on_deadline_cb);
  s->deadline.s = s;
  h2o_timer_init(&s->kick.timer, on_kick_cb);
  s->kick.s = s;
  auto* ref = static_cast<SessionRef*>(h2o_mem_alloc_shared(&req->pool, sizeof(SessionRef), dispose_session));
  ref->s = s;
  live_.emplace(s->txn, s);
  // With the body still arriving, the part in req->entity is held until proceed_req.
  s->piece_held = req->proceed_req != nullptr;

  std::size_t header_bytes = 0, header_count = 0;
  s->meta = build_request(req, header_bytes, header_count);
  s->meta.deadline.stop = s->stop.get_token();
  app_.prepare(s->meta);  // request id + deadline, fixed before anything can fail
  s->head_only = s->meta.method == http::Method::Head;

  // From the time the request arrived (read once, in build_request), not a fresh clock read.
  auto left = s->meta.deadline.at > s->meta.received ? s->meta.deadline.at - s->meta.received : Clock::duration::zero();
  auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(left).count();
  h2o_timer_link(ctx_.loop, std::uint64_t(std::max<std::int64_t>(1, ms)), &s->deadline.timer);

  if (header_bytes > cfg_.limits.max_header_bytes || header_count > cfg_.limits.max_header_count) {
    reject(s, {431, "headers.too_large", "request headers too large", {}});
    return 0;
  }
  if (s->meta.path.empty()) {
    reject(s, {400, "http.invalid", "invalid request path", {}});
    return 0;
  }
  if (req->content_length != SIZE_MAX && req->content_length > cfg_.limits.max_body_bytes) {
    reject(s, {413, "body.too_large", "request body too large", {}});
    return 0;
  }
  if (!take_body(s, req->entity)) return 0;
  if (!req->proceed_req) {  // the whole body (if any) arrived with the headers
    dispatch(s);
    return 0;
  }
  // The body is still arriving: h2o hands it over in pieces through on_body.
  req->write_req.cb = on_body_cb;
  req->write_req.ctx = s;
  kick(s);
  return 0;
}

/// Appends a piece of the body, or answers 413 when it goes past the limit.
bool Loop::take_body(Session* s, h2o_iovec_t chunk) {
  if (s->body.size() + chunk.len > cfg_.limits.max_body_bytes) {
    reject(s, {413, "body.too_large", "request body too large", {}});
    return false;
  }
  if (chunk.len) {
    auto& held = app_.core().stats.body_bytes;
    if (held.fetch_add(std::int64_t(chunk.len)) + std::int64_t(chunk.len) > std::int64_t(cfg_.limits.max_body_memory)) {
      held.fetch_sub(std::int64_t(chunk.len));
      app_.core().stats.shed_body_memory.fetch_add(1, std::memory_order_relaxed);
      reject(s, {503, "server.busy", "too many request bodies in memory; try again shortly", {}});
      return false;
    }
    s->body_held += chunk.len;
  }
  s->body.append(chunk.base ? chunk.base : "", chunk.len);
  return true;
}

int Loop::on_body(Session* s, bool end) {
  h2o_iovec_t chunk = s->req->entity;
  s->piece_held = !end;  // the last piece needs no proceed_req
  if (s->discarding) {
    s->discarded += chunk.len;
    if (!end) kick(s);
    return 0;
  }
  if (s->phase != Phase::Body || !take_body(s, chunk)) return 0;
  if (end) dispatch(s);
  else kick(s);
  return 0;
}

/// Releases the piece of the body h2o handed over and asks for the next one.
/// Runs from a zero-delay timer, so never inside one of h2o's own callbacks.
void Loop::on_kick(Session* s) {
  h2o_req_t* req = s->req;
  if (!req->proceed_req) return;
  // Answered already. h2 ends the request body so the stream resets with
  // NO_ERROR once the response is out (RFC 9113). h1 keeps pulling pieces and
  // dropping them until the body ends: stopping early and closing the socket
  // while the client is still writing unread bytes makes the kernel send RST,
  // which drops the 413 before a write-then-read client can see it.
  bool h2 = s->meta.protocol == std::string_view("h2");
  if (s->discarding && h2) {
    s->piece_held = false;
    req->proceed_req(req, h2o_httpclient_error_is_eos);
  } else if (s->piece_held) {
    s->piece_held = false;
    req->proceed_req(req, nullptr);
  }
}

void Loop::dispatch(Session* s) {
  if (e_.outstanding_.load() >= cfg_.limits.max_in_flight) {
    app_.core().stats.shed_in_flight.fetch_add(1, std::memory_order_relaxed);
    reject(s, {503, "server.busy", "server is at capacity", {}});
    return;
  }
  s->phase = Phase::Running;
  Request rq = s->meta;
  rq.body = std::move(s->body);
  e_.outstanding_.fetch_add(1);
  std::uint64_t txn = s->txn;
  if (app_.loop_route(rq.method, rq.path, rq.header("accept-encoding").value_or(""))) {
    // An async handler (or a plain function proved fast) runs here, on the loop, with no handoff. The response
    // comes back here: now, or when the task finishes (as a loop job).
    app_.handle_async(std::move(rq), [this, txn](Response&& res) {
      e_.outstanding_.fetch_sub(1);
      if (t_loop == this) complete(txn, std::move(res));
      else h2o_multithread_send_message(&done_rx_.rx, &(new Done{{}, txn, new Response(std::move(res))})->msg);
    }, this);
    return;
  }
  e_.queue_job([this, txn, rq = std::move(rq), queued = Clock::now()]() mutable {
    note_queue_wait(queued);
    if (rq.deadline.expired()) {
      // Past its deadline (the loop answers 504, if it has not yet) or nobody
      // is waiting: whatever the handler did would be thrown away.
      app_.core().stats.abandoned.fetch_add(1, std::memory_order_relaxed);
      e_.outstanding_.fetch_sub(1);
      return;
    }
    note_worker_deadline(rq.deadline.at);
    // The response comes back to this loop, from this worker or, when an async
    // handler finishes, from another.
    auto deliver = [this, txn](Response&& res) {
      h2o_multithread_send_message(&done_rx_.rx, &(new Done{{}, txn, new Response(std::move(res))})->msg);
      e_.outstanding_.fetch_sub(1);
    };
    try {
      app_.handle_async(std::move(rq), deliver);
    } catch (...) {  // handle_async maps handler exceptions; this is a last resort
      Response res;
      res.status = 500;
      res.body = R"({"title":"Internal Server Error","status":500,"detail":"internal error","code":"internal"})";
      res.set_content_type("application/problem+json");
      deliver(std::move(res));
    }
  });
}

void Loop::on_completions(h2o_linklist_t* messages) {
  while (!h2o_linklist_is_empty(messages)) {
    auto* d = reinterpret_cast<Done*>(messages->next);
    h2o_linklist_unlink(&d->msg.link);
    std::unique_ptr<Response> res(d->res);
    std::uint64_t txn = d->txn;
    delete d;
    complete(txn, std::move(*res));
  }
}

void Loop::complete(std::uint64_t txn, Response&& res) {
  auto it = live_.find(txn);
  // Not found: the client went away, or the deadline already answered 504.
  if (it != live_.end() && it->second->phase == Phase::Running) respond(it->second, std::move(res));
}

void Loop::on_deadline(Session* s) {
  if (s->phase == Phase::Writing) return;
  s->stop.request_stop();
  if (s->phase == Phase::Running) {
    // The worker keeps running until it notices the token; its late result is
    // discarded because the txn no longer maps to a waiting session.
    live_.erase(s->txn);
    s->txn = 0;
  }
  reject(s, {504, "deadline.exceeded", "request deadline exceeded", {}});
}

/// Adds `fields` to an h2o header list. The values point into Session::res,
/// which outlives the request.
void add_headers(h2o_req_t* req, h2o_headers_t* out, const Headers& fields, const Request& rq) {
  for (auto& [k, v] : fields) {
    if (k == "content-length" || k == "connection" || k == "transfer-encoding" || k == "keep-alive") continue;
    // Crocket::finish rejects these; a fairing's on_response runs after it, so check again.
    if (!http::valid_header_name(k) || !http::valid_header_value(v)) {
      std::fprintf(stderr, "crocket: request %s: dropped a response header with a character not allowed in HTTP "
                   "headers (set by an on_response fairing)\n", rq.request_id.c_str());
      continue;
    }
    h2o_add_header_by_str(&req->pool, out, k.data(), k.size(), 1, nullptr, v.data(), v.size());
  }
}

void Loop::respond(Session* s, Response res) {
  if (s->phase == Phase::Writing) return;
  if (h2o_timer_is_linked(&s->deadline.timer)) h2o_timer_unlink(&s->deadline.timer);
  s->phase = Phase::Writing;
  s->res = std::move(res);
  Response& r = s->res;
  h2o_req_t* req = s->req;

  // gRPC carries its outcome in grpc-status; HTTP status is always 200.
  auto ct = r.headers.get("content-type");
  bool grpc = ct && grpc::is_grpc_content_type(*ct);
  int status = grpc ? 200 : r.status;
  bool body_allowed = status_has_body(status);
  if (!body_allowed) r.body.clear();
  bool h2 = s->meta.protocol == std::string_view("h2");
  bool trailers = h2 && !r.trailers.empty();  // HTTP/1.1 clients get none

  req->res.status = status;
  req->res.reason = reason_phrase(status).data();  // string literals
  add_headers(req, &req->res.headers, r.headers, s->meta);
  // RFC 9110 §6.6.1. h2o_resp_add_date_header reads h2o_get_timestamp, which
  // keeps one IMF-fixdate on this loop's context and rebuilds it when the
  // second changes. The header points at that string. HTTP/1.1 and HTTP/2
  // both send from here. A Date a handler or fairing already set is kept.
  if (!r.headers.contains("date")) h2o_resp_add_date_header(req);
  if (trailers) add_headers(req, &req->res.trailers, r.trailers, s->meta);
  // Without a length the stream stays open for the trailers (and gRPC always
  // sends them). HEAD reports the GET body's length and sends no body. A static
  // HEAD sets content-length and leaves the body empty, so the header wins.
  if (body_allowed && !grpc && !trailers) {
    req->res.content_length = r.body.size();
    if (s->head_only && r.body.empty()) {
      if (auto cl = r.headers.get("content-length")) {
        unsigned long long n = 0;
        auto parsed = std::from_chars(cl->data(), cl->data() + cl->size(), n);
        if (parsed.ec == std::errc() && parsed.ptr == cl->data() + cl->size()) req->res.content_length = n;
      }
    }
  }
  if (!h2 && app_.core().stats.draining.load()) req->http1_is_persistent = 0;

  if (req->proceed_req) {  // answered before the body was in
    s->discarding = true;
    req->write_req.cb = on_body_cb;
    req->write_req.ctx = s;
    kick(s);
  }

  h2o_start_response(req, &g_generator);
  if (s->head_only || r.body.empty()) {
    h2o_send(req, nullptr, 0, H2O_SEND_STATE_FINAL);
  } else {
    h2o_iovec_t body = h2o_iovec_init(r.body.data(), r.body.size());
    h2o_send(req, &body, 1, H2O_SEND_STATE_FINAL);
  }
}

void Loop::forget(Session* s) {
  s->stop.request_stop();  // the client is gone (or done): cancel blocking extractors
  if (s->body_held) app_.core().stats.body_bytes.fetch_sub(std::int64_t(s->body_held));
  if (h2o_timer_is_linked(&s->deadline.timer)) h2o_timer_unlink(&s->deadline.timer);
  if (h2o_timer_is_linked(&s->kick.timer)) h2o_timer_unlink(&s->kick.timer);
  if (s->txn) live_.erase(s->txn);
  delete s;
}

/// What a connection's on_close needs when max_connections_per_ip is on.
struct IpConnection {
  Engine* engine;
  std::string ip;
};

void on_connection_close(void* data) { static_cast<Engine*>(data)->connection_closed(); }

void on_ip_connection_close(void* data) {
  auto* c = static_cast<IpConnection*>(data);
  c->engine->ip_closed(c->ip);
  c->engine->connection_closed();
  delete c;
}

/// The peer's address as 16 bytes (IPv4 as IPv4-mapped IPv6), for per-IP counts.
std::string peer_key(h2o_socket_t* sock) {
  sockaddr_storage ss{};
  if (h2o_socket_getpeername(sock, reinterpret_cast<sockaddr*>(&ss)) == 0) return {};
  std::string key(16, '\0');
  if (ss.ss_family == AF_INET6) {
    std::memcpy(key.data(), &reinterpret_cast<sockaddr_in6*>(&ss)->sin6_addr, 16);
  } else if (ss.ss_family == AF_INET) {
    key[10] = key[11] = char(0xff);
    std::memcpy(key.data() + 12, &reinterpret_cast<sockaddr_in*>(&ss)->sin_addr, 4);
  }
  return key;
}

void Loop::on_accept(h2o_socket_t* listener, const char* err) {
  if (err) return;
  for (int i = 0; i < 64; ++i) {  // take what is queued, a bounded batch per wakeup
    if (!e_.admit_connection()) {
      pause_accepting();
      return;
    }
    h2o_socket_t* sock = h2o_evloop_socket_accept(listener);
    if (!sock) {
      e_.connection_closed();
      return;
    }
    if (cfg_.limits.max_connections_per_ip) {
      auto ip = peer_key(sock);
      if (!e_.admit_ip(ip)) {
        app_.core().stats.connections_per_ip_closed.fetch_add(1, std::memory_order_relaxed);
        h2o_socket_close(sock);  // nothing was sent: the client sees the connection close
        e_.connection_closed();
        continue;
      }
      sock->on_close.cb = on_ip_connection_close;
      sock->on_close.data = new IpConnection{&e_, std::move(ip)};
    } else {
      sock->on_close.cb = on_connection_close;
      sock->on_close.data = &e_;
    }
    // Chosen before the protocol: h2o reads the idle timeout from the context,
    // and an h2 upgrade (prior knowledge) stays on the context that accepted.
    h2o_accept(from_trusted_peer(sock) ? &trusted_accept_ : &accept_ctx_, sock);
  }
}

auto Loop::from_trusted_peer(h2o_socket_t* sock) const -> bool {
  if (!trusted_) return false;
  return address_trusted(app_.core().trusted_proxies, peer_key(sock));
}

void Loop::pause_accepting() {
  if (!listener_ || paused_.exchange(true)) return;
  h2o_socket_read_stop(listener_);
  e_.paused_loops_.fetch_add(1);
  // A connection may have closed between the count and the pause: look again.
  if (app_.core().stats.connections.load() < std::int64_t(cfg_.limits.max_connections)) resume_accepting();
}

void Loop::resume_accepting() {
  if (!paused_.exchange(false)) return;
  e_.paused_loops_.fetch_sub(1);
  if (listener_) h2o_socket_read_start(listener_, on_accept_cb);
}

bool Engine::admit_connection() {
  auto& n = app_.core().stats.connections;
  if (n.fetch_add(1) >= std::int64_t(cfg_.limits.max_connections)) {
    n.fetch_sub(1);
    return false;
  }
  return true;
}

void Engine::connection_closed() {
  app_.core().stats.connections.fetch_sub(1);
  if (paused_loops_.load() == 0) return;
  for (auto& l : loops_)  // each resumes on its own thread
    if (l->paused()) l->post([loop = l.get()] { loop->resume_accepting(); });
}

bool Engine::admit_ip(const std::string& ip) {
  std::lock_guard lk(ip_m_);
  auto& n = per_ip_[ip];
  if (n >= cfg_.limits.max_connections_per_ip) {
    if (n == 0) per_ip_.erase(ip);
    return false;
  }
  ++n;
  return true;
}

void Engine::ip_closed(const std::string& ip) {
  std::lock_guard lk(ip_m_);
  if (auto it = per_ip_.find(ip); it != per_ip_.end() && --it->second == 0) per_ip_.erase(it);
}

// ---- workers ----------------------------------------------------------------------------

void Engine::start_workers(unsigned n) {
  // Workers never take SIGINT/SIGTERM/SIGHUP; Engine::run's thread does.
  sigset_t block, old;
  sigemptyset(&block);
  sigaddset(&block, SIGINT);
  sigaddset(&block, SIGTERM);
  sigaddset(&block, SIGHUP);
  pthread_sigmask(SIG_BLOCK, &block, &old);
  auto& stats = app_.core().stats;
  stats.workers.store(0);  // nobody reads the old slots while they are replaced
  stats.worker_deadline = std::make_unique<std::atomic<std::int64_t>[]>(n);
  stats.worker_usage = std::make_unique<WorkerUsage[]>(n);
  stats.workers.store(n);
  for (unsigned i = 0; i < n; ++i) workers_.emplace_back([this, i] { worker_loop(i); });
  pthread_sigmask(SIG_SETMASK, &old, nullptr);
}

void Engine::worker_loop(unsigned index) {
  auto& deadline = app_.core().stats.worker_deadline[index];
  t_worker_deadline = &deadline;
  auto& usage = app_.core().stats.worker_usage[index];
  t_worker_usage = &usage;
  for (;;) {
    std::move_only_function<void()> job;
    {
      std::unique_lock lk(jobs_m_);
      jobs_cv_.wait(lk, [&] { return stopping_ || !jobs_.empty() || !resumes_.empty(); });
      auto& q = !resumes_.empty() ? resumes_ : jobs_;  // finish started requests first
      if (q.empty()) return;  // stopping and drained
      job = std::move(q.front());
      q.pop_front();
      ++busy_;
    }
    // Busy, with no deadline until the job names its request's.
    deadline.store(std::numeric_limits<std::int64_t>::max(), std::memory_order_relaxed);
    auto start = steady_ns(Clock::now());
    t_job_start_ns = start;
    usage.since_ns.store(start, std::memory_order_relaxed);
    job();
    auto took = steady_ns(Clock::now()) - start;
    deadline.store(0, std::memory_order_relaxed);
    // Busy time first, then idle: a scrape in between counts this job twice for
    // a moment (Metrics clamps the ratio), never not at all.
    usage.busy_ns.store(usage.busy_ns.load(std::memory_order_relaxed) + took, std::memory_order_relaxed);
    usage.since_ns.store(0, std::memory_order_relaxed);
    {
      std::lock_guard lk(jobs_m_);
      --busy_;
    }
    idle_cv_.notify_all();
  }
}

bool Engine::wait_workers_idle(Clock::time_point until) {
  std::unique_lock lk(jobs_m_);
  // Suspended handlers count: they are not on a worker, but their request is
  // open. They may finish on an event loop, which does not notify idle_cv_, so
  // look again every few milliseconds.
  auto idle = [&] { return busy_ == 0 && jobs_.empty() && resumes_.empty() && app_.core().stats.in_flight.load() == 0; };
  while (!idle()) {
    if (Clock::now() >= until) return false;
    idle_cv_.wait_for(lk, 5ms);
  }
  return true;
}

void Engine::stop_workers() {
  {
    std::lock_guard lk(jobs_m_);
    stopping_ = true;
  }
  jobs_cv_.notify_all();
  for (auto& w : workers_) w.join();
  workers_.clear();
  app_.core().stats.workers.store(0);
}

// ---- lifecycle -------------------------------------------------------------------------

SSL_CTX* Engine::load_tls() const {
  SSL_CTX* ctx = SSL_CTX_new(TLS_server_method());
  if (!ctx) return nullptr;
  SSL_CTX_set_min_proto_version(ctx, TLS1_2_VERSION);
  SSL_CTX_set_options(ctx, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
  if (SSL_CTX_use_certificate_chain_file(ctx, opts_.tls_cert.c_str()) != 1 ||
      SSL_CTX_use_PrivateKey_file(ctx, opts_.tls_key.c_str(), SSL_FILETYPE_PEM) != 1 ||
      SSL_CTX_check_private_key(ctx) != 1) {
    SSL_CTX_free(ctx);
    return nullptr;
  }
  h2o_ssl_register_alpn_protocols(ctx, opts_.http2 ? h2o_alpn_protocols : kHttp1Alpn);
  return ctx;
}

bool Engine::setup_tls() {
  ssl_ = load_tls();
  if (!ssl_)
    std::fprintf(stderr, "crocket: could not load TLS certificate %s and key %s\n", opts_.tls_cert.c_str(),
                 opts_.tls_key.c_str());
  tls_files_ = tls_files();
  return ssl_ != nullptr;
}

Engine::TlsFiles Engine::tls_files() const {
  TlsFiles out{};
  auto sig = [](const std::string& path, struct stat& st) { return ::stat(path.c_str(), &st) == 0; };
  struct stat c{}, k{};
  if (!sig(opts_.tls_cert, c) || !sig(opts_.tls_key, k)) return out;  // all zero: missing for now
  out = {std::uint64_t(c.st_ino), std::int64_t(c.st_mtim.tv_sec) * 1'000'000'000 + c.st_mtim.tv_nsec,
         std::int64_t(c.st_size), std::uint64_t(k.st_ino),
         std::int64_t(k.st_mtim.tv_sec) * 1'000'000'000 + k.st_mtim.tv_nsec, std::int64_t(k.st_size)};
  return out;
}

void Engine::reload_tls(const char* why) {
  SSL_CTX* fresh = load_tls();
  if (!fresh) {
    log::error("TLS certificate not reloaded ({why}): could not load {cert} and {key}, or they do not match; "
               "still serving the previous one",
               std::string_view(why), std::string_view(opts_.tls_cert), std::string_view(opts_.tls_key));
    return;
  }
  // Each loop takes its own reference and drops the old one; a connection
  // holds its context until it closes, so nothing open is disturbed.
  for (auto& loop : loops_) {
    SSL_CTX_up_ref(fresh);
    loop->post([l = loop.get(), fresh] { l->use_tls(fresh); });
  }
  SSL_CTX_free(ssl_);
  ssl_ = fresh;
  log::info("TLS certificate reloaded ({why}): {cert}", std::string_view(why), std::string_view(opts_.tls_cert));
}

int Engine::open_listener(std::uint16_t listen_port, bool reuse_port, bool probe) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
  addrinfo* found = nullptr;
  auto port = std::to_string(listen_port);
  if (int rc = getaddrinfo(opts_.host.empty() ? nullptr : opts_.host.c_str(), port.c_str(), &hints, &found); rc != 0) {
    std::fprintf(stderr, "crocket: cannot resolve %s: %s\n", opts_.host.c_str(), gai_strerror(rc));
    return -1;
  }
  int fd = -1;
  for (addrinfo* ai = found; ai && fd < 0; ai = ai->ai_next) {
    fd = ::socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC, ai->ai_protocol);
    if (fd < 0) continue;
    int on = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof on) != 0 ||
        (reuse_port && setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &on, sizeof on) != 0) ||
        ::bind(fd, ai->ai_addr, ai->ai_addrlen) != 0 || (!probe && ::listen(fd, SOMAXCONN) != 0)) {
      ::close(fd);
      fd = -1;
    }
  }
  freeaddrinfo(found);
  if (fd < 0)
    std::fprintf(stderr, "crocket: could not listen on %s:%u: %s\n", opts_.host.c_str(), unsigned(listen_port),
                 errno == EADDRINUSE ? "address already in use (is another server, or another copy of this one, running?)"
                                     : std::strerror(errno));
  return fd;
}

// ---- one event loop ------------------------------------------------------------------

Loop::Loop(Engine& e, int listen_fd) : e_(e), app_(e.app_), opts_(e.opts_), cfg_(e.cfg_) {
  wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  h2o_evloop_t* loop = h2o_evloop_create();
  h2o_context_init(&ctx_, loop, &e_.config_);
  accept_ctx_.ctx = &ctx_;
  accept_ctx_.hosts = e_.config_.hosts;
  accept_ctx_.ssl_ctx = e_.ssl_;
  if (e_.ssl_) SSL_CTX_up_ref(e_.ssl_);  // dropped in ~Loop, or for a reloaded one (use_tls)
  // A second context on this loop, only when some peer is trusted. h2o's idle
  // timers are read from the context's configuration each time they are armed,
  // so the long timeout has to live on its own configuration.
  if (e_.trusted_conf_) {
    h2o_context_init(&trusted_ctx_, loop, &e_.config_trusted_);
    trusted_accept_.ctx = &trusted_ctx_;
    trusted_accept_.hosts = e_.config_trusted_.hosts;
    trusted_ = true;
    if (e_.ssl_) {
      SSL_CTX_up_ref(e_.ssl_);
      trusted_accept_.ssl_ctx = e_.ssl_;
    }
  }
  done_rx_.loop = this;
  h2o_multithread_register_receiver(ctx_.queue, &done_rx_.rx, on_completions_cb);
  jobs_rx_.loop = this;
  h2o_multithread_register_receiver(ctx_.queue, &jobs_rx_.rx, on_jobs_cb);
  listener_ = h2o_evloop_socket_create(ctx_.loop, listen_fd, H2O_SOCKET_FLAG_DONT_READ);
  listener_->data = this;
  h2o_socket_read_start(listener_, on_accept_cb);
  wake_ = h2o_evloop_socket_create(ctx_.loop, wake_fd_, 0);
  h2o_socket_read_start(wake_, on_wake_cb);
}

Loop::~Loop() {
  // serve() disposes a fully drained loop on its own thread. A connection that
  // is still open owns a request h2o has not freed; tearing that loop down
  // (or dropping its TLS context) is not safe, so it is left to exit.
  if (!disposed_ && !cleaned_up_) return;
  if (accept_ctx_.ssl_ctx) SSL_CTX_free(accept_ctx_.ssl_ctx);
  if (trusted_accept_.ssl_ctx) SSL_CTX_free(trusted_accept_.ssl_ctx);
  if (disposed_) return;
  h2o_multithread_unregister_receiver(ctx_.queue, &done_rx_.rx);
  h2o_multithread_unregister_receiver(ctx_.queue, &jobs_rx_.rx);
  h2o_evloop_t* loop = ctx_.loop;
  h2o_context_dispose(&ctx_);
  if (trusted_) h2o_context_dispose(&trusted_ctx_);
  h2o_evloop_destroy(loop);
}

void Loop::use_tls(SSL_CTX* fresh) {
  SSL_CTX* old = std::exchange(accept_ctx_.ssl_ctx, fresh);
  if (old) SSL_CTX_free(old);
  if (!trusted_) return;
  SSL_CTX_up_ref(fresh);
  SSL_CTX* told = std::exchange(trusted_accept_.ssl_ctx, fresh);
  if (told) SSL_CTX_free(told);
}

void Loop::link_lag_tick() {
  lag_.due = Clock::now() + kLagTick;
  h2o_timer_link(ctx_.loop, std::uint64_t(kLagTick.count()), &lag_.timer);
}

void Loop::on_lag_tick() {
  app_.core().stats.loop_lag.record_shared(steady_ns(Clock::now()) - steady_ns(lag_.due));
  link_lag_tick();
}

// Defined by crocket::client when that library is linked. Weak and absent
// otherwise, so the check is a no-op in binaries that don't make outbound calls.
extern "C" {
void crocket_client_loop_enter(void* evloop, void* queue) __attribute__((weak));
void crocket_client_loop_leave(void* evloop) __attribute__((weak));
}

void Loop::serve() {
  if (crocket_client_loop_enter) crocket_client_loop_enter(ctx_.loop, ctx_.queue);
  t_loop = this;
  lag_.loop = this;
  h2o_timer_init(&lag_.timer, on_lag_tick_cb);
  link_lag_tick();
  while (!g_stop.load()) h2o_evloop_run(ctx_.loop, INT32_MAX);
  if (h2o_timer_is_linked(&lag_.timer)) h2o_timer_unlink(&lag_.timer);

  // 1. Stop accepting and drain this loop's requests (Engine::run waits for every loop).
  h2o_socket_read_stop(listener_);
  h2o_socket_close(listener_);  // new connections are refused from here on
  listener_ = nullptr;
  // h2o half-closes an h1 connection whose response is already out. The linger
  // timer is timeouts.linger, and during this shutdown it is also capped at
  // timeouts.drain (http2.graceful_shutdown_timeout), read on the loop thread.
  h2o_context_request_shutdown(&ctx_);  // GOAWAY on h2; h1 with a response out half-closes
  if (trusted_) h2o_context_request_shutdown(&trusted_ctx_);
  auto drain_until = Clock::now() + cfg_.timeouts.drain;
  while ((!live_.empty() || e_.outstanding_.load() > 0) && Clock::now() < drain_until) h2o_evloop_run(ctx_.loop, 50);
  drained_.store(live_.empty() && e_.outstanding_.load() == 0, std::memory_order_release);
  for (auto& [txn, s] : live_) s->stop.request_stop();  // what is left is told to stop
  e_.loops_drained_->count_down();

  // 2. Engine::run waits for the handlers and stops the workers; keep delivering meanwhile.
  while (!e_.workers_stopped_.load()) h2o_evloop_run(ctx_.loop, 10);

  // 3. Deliver the last completions (dropped: nobody waits), let h2o finish
  // writing, and close what is left.
  auto close_until = Clock::now() + 1s;
  do {
    h2o_context_close_idle_connections(&ctx_, SIZE_MAX, 0);
    if (trusted_) h2o_context_close_idle_connections(&trusted_ctx_, SIZE_MAX, 0);
    h2o_evloop_run(ctx_.loop, 10);
  } while (open_connections() > 0 && Clock::now() < close_until);
  h2o_socket_read_stop(wake_);
  h2o_socket_close(wake_);
  wake_ = nullptr;
  cleaned_up_ = open_connections() == 0 && live_.empty();
  if (crocket_client_loop_leave) crocket_client_loop_leave(ctx_.loop);

  // h2o_socket_close only queues the socket. The next turn frees it and returns
  // its buffer to this thread's recycle pool. Do that here, then dispose the
  // context (the queue socket too) before clearing the pools: h2o's recyclers
  // are thread-local, and crocket used to clear them and free the sockets on
  // two different threads.
  h2o_evloop_run(ctx_.loop, 0);

  if (cleaned_up_) {
    std::lock_guard lk(e_.dispose_m_);
    h2o_multithread_unregister_receiver(ctx_.queue, &done_rx_.rx);
    h2o_multithread_unregister_receiver(ctx_.queue, &jobs_rx_.rx);
    h2o_evloop_t* loop = ctx_.loop;
    h2o_context_dispose(&ctx_);  // closes the queue socket on this thread
    if (trusted_) h2o_context_dispose(&trusted_ctx_);
    h2o_evloop_destroy(loop);
    ctx_.loop = nullptr;
    disposed_ = true;
  }
  // Now nothing on this thread still points into the recyclers.
  h2o_cleanup_thread(0, nullptr);
  t_loop = nullptr;
}

// ---- the engine ------------------------------------------------------------------------

auto Engine::init_config(h2o_globalconf_t& config, std::uint64_t idle, bool trusted_peer) -> void {
  h2o_config_init(&config);
  config.server_name = h2o_iovec_init(H2O_STRLIT(""));  // no Server header
  // crocket enforces max_body_bytes itself, so that the 413 carries its error body.
  config.max_request_entity_size = SIZE_MAX;
  // Plain-text HTTP/2 (prior knowledge or Upgrade: h2c) only when asked for.
  config.http1.upgrade_to_http2 = opts_.h2_prior_knowledge ? 1 : 0;
  config.http1.req_timeout = idle;
  // 0 closes immediately. A positive value is how long h2o discards unread
  // request bytes after shutting down the write side. See lib/http1.c.
  config.http1.lingering_timeout = std::uint64_t(std::max<std::int64_t>(0, cfg_.timeouts.linger.count()));
  // h2o arms req_io_timeout while waiting for the next HTTP/1 request, so the
  // 5 s default would close a trusted keep-alive connection before idle_trusted.
  // Ordinary peers keep that 5 s gap: it is the slow-client limit, and a silent
  // HTTP/1 connection ends at whichever of it and `idle` is shorter.
  if (trusted_peer) config.http1.req_io_timeout = idle;
  config.http2.max_streams = std::max(1u, cfg_.limits.http2_max_streams);  // advertised in SETTINGS
  config.http2.max_concurrent_requests_per_connection = config.http2.max_streams;
  // After GOAWAY, connections still open when the drain ends are closed.
  config.http2.graceful_shutdown_timeout = std::uint64_t(std::max<std::int64_t>(1, cfg_.timeouts.drain.count()));
  config.http2.idle_timeout = idle;
  config.http3.idle_timeout = idle;  // no QUIC listener today; the value is ready if one is added
  h2o_hostconf_t* host = h2o_config_register_host(&config, h2o_iovec_init(H2O_STRLIT("default")), 65535);
  h2o_pathconf_t* path = h2o_config_register_path(host, "/", 0);
  auto* handler = h2o_create_handler(path, sizeof(h2o_handler_t));
  handler->on_req = on_req_cb;
  handler->supports_request_streaming = 1;  // see on_req: crocket reads the body itself
}

int Engine::run() {
  bool tls = !opts_.tls_cert.empty() && !opts_.tls_key.empty();

  auto ms = [](std::chrono::milliseconds d) -> std::uint64_t {
    auto n = d.count();
    return n < 1 ? std::uint64_t(1) : std::uint64_t(n);
  };
  init_config(config_, ms(cfg_.timeouts.idle), false);
  if (!app_.core().trusted_proxies.empty()) {
    init_config(config_trusted_, ms(cfg_.timeouts.idle_trusted), true);
    trusted_conf_ = true;
  }

  auto fail = [&](std::vector<int> fds) {
    for (int fd : fds) ::close(fd);
    if (ssl_) SSL_CTX_free(ssl_);
    h2o_config_dispose(&config_);
    if (trusted_conf_) h2o_config_dispose(&config_trusted_);
    shut_down(app_);
    return 1;
  };
  tls_ = tls;
  if (tls && !setup_tls()) return fail({});

  // One listening socket per event loop, all on the same port (SO_REUSEPORT):
  // the kernel spreads new connections across them.
  unsigned cores = std::max(1u, std::thread::hardware_concurrency());
  unsigned n_loops = std::min<unsigned>(opts_.event_loops ? opts_.event_loops : default_event_loops(), kMaxLoops);
  std::vector<int> fds;
  std::uint16_t port = opts_.port;
  if (n_loops > 1 && port != 0) {
    // SO_REUSEPORT would let these sockets join another process's on the same
    // port and silently take a share of its connections. A plain bind first
    // fails with "address in use" if anyone listens there.
    int probe = open_listener(port, false, true);
    if (probe < 0) return fail(fds);
    ::close(probe);
  }
  for (unsigned i = 0; i < n_loops; ++i) {
    int fd = open_listener(port, n_loops > 1);
    if (fd < 0) return fail(fds);
    fds.push_back(fd);
    if (port == 0) {  // an ephemeral port: the other loops take the same one
      sockaddr_storage ss{};
      socklen_t len = sizeof ss;
      getsockname(fd, reinterpret_cast<sockaddr*>(&ss), &len);
      port = ntohs(ss.ss_family == AF_INET6 ? reinterpret_cast<sockaddr_in6*>(&ss)->sin6_port
                                            : reinterpret_cast<sockaddr_in*>(&ss)->sin_port);
    }
  }

  unsigned n_workers = detail::resolve_workers(opts_.workers, cores, app_.core().blocking_pool_size);
  start_workers(n_workers);
  app_.core().executor.store(this);

  for (int fd : fds) loops_.push_back(std::make_unique<Loop>(*this, fd));
  loops_drained_.emplace(std::ptrdiff_t(n_loops));
  workers_stopped_.store(false);
  g_stop.store(false);
  for (std::size_t i = 0; i < loops_.size(); ++i) g_wake_fds[i].store(loops_[i]->wake_fd());
  g_wake_count.store(loops_.size());

  // SIGINT and SIGTERM stay blocked everywhere but in sigsuspend below: the
  // event loops and workers never take them.
  sigset_t block, old_mask;
  sigemptyset(&block);
  sigaddset(&block, SIGINT);
  sigaddset(&block, SIGTERM);
  sigaddset(&block, SIGHUP);
  pthread_sigmask(SIG_BLOCK, &block, &old_mask);
  std::vector<std::thread> threads;
  for (auto& loop : loops_) threads.emplace_back([l = loop.get()] { l->serve(); });

  struct sigaction sa{};
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  struct sigaction old_int{}, old_term{}, old_hup{}, old_pipe{}, ignore{}, hup{};
  sigaction(SIGINT, &sa, &old_int);
  sigaction(SIGTERM, &sa, &old_term);
  // SIGHUP reloads the TLS certificate. Handled, not left to its default (exit),
  // on a thread of the application's own that has it unblocked as well.
  hup.sa_handler = on_hangup;
  sigemptyset(&hup.sa_mask);
  sigaction(SIGHUP, &hup, &old_hup);
  ignore.sa_handler = SIG_IGN;
  sigaction(SIGPIPE, &ignore, &old_pipe);  // a peer closing mid-write is an error code, not a signal

  const char* h2 = tls && opts_.http2 ? ", h2 via ALPN" : !tls && opts_.h2_prior_knowledge ? ", h2 with prior knowledge" : "";
  std::fprintf(stderr, "crocket: listening on %s://%s:%u (%u event loops, %u workers%s)\n", tls ? "https" : "http",
               opts_.host.c_str(), unsigned(opts_.port), n_loops, n_workers, h2);

  // Until SIGINT or SIGTERM: wait for signals, a second at a time. With TLS,
  // SIGHUP reloads the certificate and key, and so does a change to either
  // file (cert-manager and ACME clients replace them in place), once the
  // files have stayed the same for a second: not half-written.
  sigset_t signals;
  sigemptyset(&signals);
  sigaddset(&signals, SIGINT);
  sigaddset(&signals, SIGTERM);
  sigaddset(&signals, SIGHUP);
  TlsFiles seen = tls_files_;
  while (!g_stop.load()) {
    timespec tick{1, 0};
    int sig = sigtimedwait(&signals, nullptr, &tick);
    if (sig == SIGINT || sig == SIGTERM) on_signal(sig);  // sets g_stop and wakes the loops
    if (sig == SIGHUP) g_reload.store(true);
    if (g_stop.load() || !tls) {
      g_reload.store(false);
      continue;
    }
    TlsFiles now = tls_files();
    if (g_reload.exchange(false)) {
      reload_tls("SIGHUP");
      tls_files_ = seen = now;
    } else if (now != tls_files_ && now == seen && now != TlsFiles{}) {
      reload_tls("the certificate or key file changed");
      tls_files_ = now;
    }
    seen = now;
  }
  pthread_sigmask(SIG_SETMASK, &old_mask, nullptr);
  app_.core().stats.draining.store(true);
  loops_drained_->wait();
  bool drained = std::ranges::all_of(loops_, [](auto& l) { return l->drained(); });
  {
    std::lock_guard lk(jobs_m_);
    jobs_.clear();  // never started: their sessions go with their connections
  }
  if (!wait_workers_idle(Clock::now() + 1s)) {
    std::fprintf(stderr, "crocket: handlers still running after drain timeout; exiting without destroying state\n");
    std::fflush(stderr);
    std::quick_exit(1);
  }
  app_.core().executor.store(nullptr);
  stop_workers();
  workers_stopped_.store(true);
  for (auto& t : threads) t.join();

  g_wake_count.store(0);
  sigaction(SIGINT, &old_int, nullptr);
  sigaction(SIGTERM, &old_term, nullptr);
  sigaction(SIGHUP, &old_hup, nullptr);
  sigaction(SIGPIPE, &old_pipe, nullptr);
  bool all_clean = std::ranges::all_of(loops_, [](auto& l) { return l->cleaned_up(); });
  loops_.clear();  // a loop with connections still open is left as it is (see ~Loop)
  if (all_clean) {
    h2o_config_dispose(&config_);
    if (trusted_conf_) h2o_config_dispose(&config_trusted_);
  }
  if (ssl_) SSL_CTX_free(ssl_);

  shut_down(app_);
  if (!drained) std::fprintf(stderr, "crocket: drain timeout reached with requests still open\n");
  return drained ? 0 : 2;
}

}  // namespace

void note_worker_deadline(Clock::time_point at) {
  if (t_worker_deadline)
    t_worker_deadline->store(std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count(),
                             std::memory_order_relaxed);
}

void note_queue_wait(Clock::time_point queued) {
  if (t_worker_usage) t_worker_usage->queue_wait.record(t_job_start_ns - steady_ns(queued));
}

void dependency_call_begin() noexcept {
  if (!t_worker_usage) return;
  if (t_dep_depth++ == 0) t_worker_usage->dep_since_ns.store(steady_ns(Clock::now()), std::memory_order_relaxed);
}

void dependency_call_end() noexcept {
  if (!t_worker_usage || t_dep_depth == 0) return;
  if (--t_dep_depth != 0) return;
  auto since = t_worker_usage->dep_since_ns.load(std::memory_order_relaxed);
  auto now = steady_ns(Clock::now());
  // Add before clearing: a scrape in between counts this call twice for a
  // moment (Metrics clamps the ratio), never not at all. Same as busy_ns.
  if (since && now > since) {
    auto& w = t_worker_usage->dep_wait_ns;
    w.store(w.load(std::memory_order_relaxed) + (now - since), std::memory_order_relaxed);
  }
  t_worker_usage->dep_since_ns.store(0, std::memory_order_relaxed);
}

void note_dependency_deadline() noexcept { g_dependency_deadlines.fetch_add(1, std::memory_order_relaxed); }

std::uint64_t dependency_deadlines() noexcept { return g_dependency_deadlines.load(std::memory_order_relaxed); }

int run_engine(Crocket& app, const ServerConfig& opts) {
  Engine engine(app, opts);
  return engine.run();
}

}  // namespace crocket::detail
