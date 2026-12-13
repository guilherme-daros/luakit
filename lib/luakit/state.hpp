// The per-interpreter control block: what an Interpreter keeps beside its
// lua_State, and what everything holding a registry reference consults before
// giving one back.
//
// Its own header because Ref needs it and Interpreter needs Ref, so it cannot
// live in either.

#pragma once

#include "luakit/core/api.hpp"

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <utility>

namespace luakit {

// Resource limits for an interpreter running code the host did not write.
//
// Choosing which standard libraries a plugin sees (Interpreter::openlib) says
// what it may reach for. This says how much it may use, which is the other
// half: without it, `while true do end` in a mod hangs the host, and a script
// appending to a table in a loop takes the process down with an allocation
// failure the host never gets to see.
//
// Zero means unlimited, and is the default for both.
struct Limits {
  // Bytes of Lua-allocated memory a script may bring the state to. Enforced by
  // the allocator while Lua code is loading or running, so exceeding it
  // surfaces as an ordinary Lua error ("not enough memory") that the host
  // catches as luakit::Error. The host's own writes are counted but never
  // refused: outside a protected call a refusal would abort the process.
  std::size_t memory = 0;

  // VM instructions per host-initiated call: one script(), one Function::call,
  // one Coroutine::resume. The budget is re-armed for each, so a handler that
  // is slow every frame is fine and a handler that never returns is not. A call
  // back into Lua made while another is still running shares its budget.
  //
  // Only Lua instructions are counted, so time spent inside one C function (a
  // huge string.rep, a backtracking pattern) is not bounded.
  unsigned long long instructions = 0;
};

// The block itself. Heap-allocated and shared, so it outlives the lua_State.
//
// That is the point of it. A Ref releases its registry key in its destructor,
// which touches the lua_State; hold one past lua_close -- a namespace-scope
// container of plugin callbacks, destroyed after main returns -- and that
// would be a use-after-free with nothing to detect it. The Interpreter marks
// the block closed *before* lua_close, and a Ref whose block is closed drops
// its key rather than giving it back. Releasing early is still tidier, and
// still what a host should do, but forgetting it cannot corrupt memory.
//
// It is also where the sandbox counters live: the allocator and the
// instruction hook each need somewhere per-state to keep a number, and this is
// the only per-state thing that exists before the state does.
struct StateHandle : std::enable_shared_from_this<StateHandle> {
  bool open = true;

  std::size_t used = 0;    // bytes currently allocated through our allocator
  std::size_t memory = 0;  // the cap, or 0

  unsigned long long instructions = 0;  // the per-call budget, or 0
  unsigned long long left = 0;          // what is left of it

  unsigned depth = 0;   // protected calls into Lua now running
  unsigned exempt = 0;  // host operations inside one, which the cap ignores
};

namespace detail {

// A distinct address, used as the registry key the block is recorded under.
inline auto handle_key() noexcept -> const void * {
  static const char key = 0;
  return &key;
}

// The main thread of L's state, which lives as long as the state does.
inline auto main_thread(core::State *L) noexcept -> core::State * {
  core::rawgeti(L, core::REGISTRYINDEX, core::RIDX_MAINTHREAD);
  core::State *m = core::tothread(L, -1);
  core::pop(L, 1);
  return m;
}

// The block for L, or null.
//
// Null is the ordinary answer for a lua_State luakit did not create -- a
// luaL_newstate in a test, or a host mixing luakit with hand-written C API
// code -- and everything that consults it falls back to the older behaviour,
// where the caller is responsible for ordering. Deliberately *not* read out of
// lua_getextraspace: Lua does not initialise that, so a foreign state hands
// back whatever was in the allocation and there is no way to tell.
inline auto handle_ptr(core::State *L) noexcept -> StateHandle * {
  if (core::rawgetp(L, core::REGISTRYINDEX, handle_key()) != core::TLIGHTUSERDATA) {
    core::pop(L, 1);
    return nullptr;
  }
  auto *raw = static_cast<StateHandle *>(core::touserdata(L, -1));
  core::pop(L, 1);
  return raw;
}

inline auto handle_of(core::State *L) noexcept -> std::shared_ptr<StateHandle> {
  StateHandle *raw = handle_ptr(L);
  return raw ? raw->shared_from_this() : nullptr;
}

// Records the block in L's registry. The registry is shared across an
// interpreter's threads, so a coroutine finds it too.
inline auto install_handle(core::State *L, StateHandle *h) -> void {
  core::pushlightuserdata(L, h);
  core::rawsetp(L, core::REGISTRYINDEX, handle_key());
}

// ------------------------------------------------------------- the cap
//
// Lua's allocator interface is also where a memory budget belongs: refusing an
// allocation is something Lua already knows how to survive. It unwinds and
// raises "not enough memory", which a protected call catches and the host sees
// as a luakit::Error -- rather than the abort a genuine malloc failure would
// be, deep inside whichever plugin happened to ask last.
//
// Accounting runs even when no cap is set, because it costs two additions and
// it is what Interpreter::memory_used reports.
inline auto limited_alloc(void *ud, void *ptr, std::size_t osize, std::size_t nsize) noexcept -> void * {
  auto *h = static_cast<StateHandle *>(ud);

  // When ptr is null Lua passes the *type* of the thing being allocated as
  // osize, not a size, so there is nothing to subtract.
  const std::size_t old = ptr ? osize : 0;

  if (nsize == 0) {
    h->used -= old;
    std::free(ptr);
    return nullptr;
  }

  const bool metered = h->depth != 0 && h->exempt == 0;
  if (metered && h->memory != 0 && nsize > old && h->used - old + nsize > h->memory) return nullptr;

  void *fresh = std::realloc(ptr, nsize);
  if (!fresh) return nullptr;

  h->used = h->used - old + nsize;
  return fresh;
}

// What luaL_newstate installs, reproduced because lua_newstate does not.
// Reached only when something raises outside any protected call, which is a
// bug in the host rather than in a script.
inline auto panic(core::State *L) noexcept -> int {
  const char *msg = core::tostring(L, -1);
  std::fprintf(stderr, "luakit: unprotected error: %s\n", msg ? msg : "(non-string error)");
  std::fflush(stderr);
  return 0;  // returning from a panic function aborts
}

// ------------------------------------------------------- the other cap
//
// How often the count hook fires. Small enough that a runaway loop is stopped
// promptly, large enough that the check does not show up in a profile.
inline constexpr int k_hook_step = 1000;

inline auto instruction_hook(core::State *L, core::Debug *) -> void {
  StateHandle *h = handle_ptr(L);
  if (!h || h->instructions == 0) return;

  const int step = core::gethookcount(L);
  if (h->left > static_cast<unsigned long long>(step)) {
    h->left -= static_cast<unsigned long long>(step);
    if (step != k_hook_step) core::sethook(L, &instruction_hook, core::MASKCOUNT, k_hook_step);
    return;
  }

  // Spent. Raising from a hook is allowed and is the only way to stop a script
  // that has no intention of returning. From here the hook fires on every
  // instruction, so a script that catches the error with pcall gets no further.
  // The next outermost call refills the budget, so one runaway call does not
  // disable the plugin.
  h->left = 0;
  core::sethook(L, &instruction_hook, core::MASKCOUNT, 1);
  core::aux::error(L, "luakit: instruction budget exhausted");
}

// Marks a stretch in which Lua code runs under the interpreter's limits. It
// goes around a protected operation only, so nothing longjmps past it.
//
// The outermost one refills the instruction budget. Per call rather than per
// interpreter on purpose: a tick handler that is merely slow should keep
// working every frame. A nested one shares what is left, or a script could
// refill its own budget by having the host call back into it.
class Sandboxed {
 public:
  explicit Sandboxed(core::State *L) noexcept : h_(handle_ptr(L)) {
    if (!h_) return;
    exempt_ = std::exchange(h_->exempt, 0U);
    if (h_->instructions != 0) {
      const bool outermost = h_->depth == 0;
      if (outermost) h_->left = h_->instructions;
      // Setting a hook restarts its count, so a nested call leaves one that is
      // already there alone.
      if (outermost || core::gethook(L) != &instruction_hook) {
        core::sethook(L, &instruction_hook, core::MASKCOUNT, k_hook_step);
      }
    }
    ++h_->depth;
  }
  ~Sandboxed() {
    if (!h_) return;
    --h_->depth;
    h_->exempt = exempt_;
  }

  Sandboxed(const Sandboxed &) = delete;
  auto operator=(const Sandboxed &) -> Sandboxed & = delete;

 private:
  StateHandle *h_;
  unsigned exempt_ = 0;
};

// Marks a host operation that allocates, which the memory cap must not refuse
// even when made from inside a running script.
class Unmetered {
 public:
  explicit Unmetered(core::State *L) noexcept : h_(handle_ptr(L)) {
    if (h_) ++h_->exempt;
  }
  ~Unmetered() {
    if (h_) --h_->exempt;
  }

  Unmetered(const Unmetered &) = delete;
  auto operator=(const Unmetered &) -> Unmetered & = delete;

 private:
  StateHandle *h_;
};

}  // namespace detail

}  // namespace luakit
