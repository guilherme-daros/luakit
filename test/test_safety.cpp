// Ways a script or an ordinary host call could once crash the process, get past
// a limit, or be handed a wrong answer.
//
// Several of these read freed memory inside liblua when broken, which only a
// Lua built with AddressSanitizer reports. CI has a job that does that.

#include "check.hpp"

#include "luakit/callback.hpp"
#include "luakit/coroutine.hpp"
#include "luakit/function.hpp"
#include "luakit/interpreter.hpp"
#include "luakit/property.hpp"
#include "luakit/table.hpp"

#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace core = luakit::core;

namespace {

struct Entity {
  int hp = 100;
  virtual ~Entity() = default;
};
struct Creature : Entity {
  int fangs = 2;
};

}  // namespace

template <>
struct luakit::Metatable<Entity> {
  static constexpr const char *k_name = "safety.Entity";
};
template <>
struct luakit::Metatable<Creature> {
  static constexpr const char *k_name = "safety.Creature";
  using bases = luakit::Bases<Entity>;
};

namespace {

luakit::Table kept;
auto keep(luakit::Table t) -> void {
  kept = std::move(t);
}
auto join(std::vector<std::string_view> parts) -> std::string {
  std::string out;
  for (auto p : parts) out += p;
  return out;
}
auto join_keys(std::map<std::string_view, int> m) -> std::string {
  std::string out;
  for (const auto &entry : m) out += entry.first;
  return out;
}
auto count_of(std::shared_ptr<Entity> p) -> int {
  return static_cast<int>(p.use_count());
}
auto narrow(unsigned char v) -> int {
  return v;
}
auto small(signed char v) -> int {
  return v;
}
auto wide(unsigned long long v) -> unsigned long long {
  return v;
}
auto call_back(luakit::Function f) -> void {
  f.call<void>();
}
auto big_string() -> std::string {
  return std::string(1 << 20, 'z');
}
auto host_write(luakit::Table t) -> void {
  // A host write made while a script runs, past the cap.
  t.set("blob", std::string(4 << 20, 'h'));
}

auto setup(luakit::Interpreter &lua) -> void {
  lua.openlibs();
  // Liveness is checked through hp, which every handle has. Without RTTI a
  // base pointer stays base-typed, so fangs is only there when pushed as such.
  const luakit::PropertyReg entity_props[] = {luakit::prop<&Entity::hp>("hp"), luakit::prop_end};
  luakit::Userdata<Entity>::register_class(lua.raw(), nullptr, nullptr, entity_props);
  const luakit::PropertyReg props[] = {luakit::prop<&Creature::fangs>("fangs"), luakit::prop_end};
  luakit::Userdata<Creature>::register_class(lua.raw(), nullptr, nullptr, props);

  core::State *L = lua.raw();
  auto add = [L](const char *name, core::CFunction f) {
    core::pushcfunction(L, f);
    core::setglobal(L, name);
  };
  add("keep", luakit::fn<keep>);
  add("join", luakit::fn<join>);
  add("join_keys", luakit::fn<join_keys>);
  add("count_of", luakit::fn<count_of>);
  add("narrow", luakit::fn<narrow>);
  add("small", luakit::fn<small>);
  add("wide", luakit::fn<wide>);
  add("call_back", luakit::fn<call_back>);
  add("big_string", luakit::fn<big_string>);
  add("host_write", luakit::fn<host_write>);
}

auto set_top_as(luakit::Interpreter &lua, const char *name) -> void {
  core::setglobal(lua.raw(), name);
}

auto failure(luakit::Interpreter &lua, const char *code) -> std::string {
  try {
    lua.script(code);
  } catch (const luakit::Error &e) {
    return e.what();
  }
  return {};
}

auto contains(const std::string &hay, const char *needle) -> bool {
  return hay.find(needle) != std::string::npos;
}

auto test_invalidate_through_any_spelling() -> void {
  t::section("invalidate severs a handle however it was pushed");
  luakit::Interpreter lua;
  setup(lua);
  core::State *L = lua.raw();

  // Derived object, pushed and invalidated through the base.
  auto a = std::make_unique<Creature>();
  luakit::Userdata<Entity>::push_ref(L, a.get());
  set_top_as(lua, "a");
  luakit::Userdata<Entity>::invalidate(L, a.get());
  CHECK(contains(failure(lua, "return a.hp"), "after finalization"));

  // Pushed as the derived class, invalidated through the base.
  auto b = std::make_unique<Creature>();
  luakit::Userdata<Creature>::push_ref(L, b.get());
  set_top_as(lua, "b");
  luakit::Userdata<Entity>::invalidate(L, b.get());
  CHECK(contains(failure(lua, "return b.hp"), "after finalization"));

  // And the other way round.
  auto c = std::make_unique<Creature>();
  luakit::Userdata<Entity>::push_ref(L, c.get());
  set_top_as(lua, "c");
  luakit::Userdata<Creature>::invalidate(L, c.get());
  CHECK(contains(failure(lua, "return c.hp"), "after finalization"));

  // The address is free for a new handle afterwards.
  luakit::Userdata<Entity>::push_ref(L, c.get());
  set_top_as(lua, "d");
  CHECK_OK(lua.script("assert(d.hp == 100 and d ~= c)"));
}

auto test_handles_made_in_a_coroutine() -> void {
  t::section("a handle made inside a coroutine outlives it");
  luakit::Interpreter lua;
  setup(lua);
  lua.script("coroutine.wrap(function() keep({a = 1}) end)()");
  lua.script("collectgarbage() collectgarbage()");
  CHECK_EQ(kept.get<int>("a"), 1);
  CHECK(kept.state() == lua.raw());
  kept.reset();
}

auto test_coroutine_after_close() -> void {
  t::section("resuming after close is an error");
  luakit::Interpreter lua;
  setup(lua);
  lua.script("function f() coroutine.yield() end");
  luakit::Coroutine co(lua, "f");
  lua.close();

  bool said_so = false;
  try {
    co.resume();
  } catch (const luakit::Error &e) {
    said_so = contains(e.what(), "closed");
  }
  CHECK(said_so);
  CHECK(co.raw() == nullptr);
}

auto test_metatable_is_hidden() -> void {
  t::section("a script cannot reach a class metatable");
  luakit::Interpreter lua;
  setup(lua);
  Creature c;
  luakit::Userdata<Creature>::push_ref(lua.raw(), &c);
  set_top_as(lua, "c");
  CHECK_OK(lua.script("assert(getmetatable(c) == 'safety.Creature')"));
  CHECK_OK(lua.script("assert(not pcall(setmetatable, c, {}))"));
}

auto test_borrowing_containers() -> void {
  t::section("a container of views refuses numbers");
  luakit::Interpreter lua;
  setup(lua);
  CHECK_OK(lua.script("assert(join({'a', 'b'}) == 'ab')"));
  CHECK(contains(failure(lua, "join({'a', 2.5})"), "element 2"));
  CHECK_OK(lua.script("assert(join_keys({x = 1}) == 'x')"));
  CHECK(contains(failure(lua, "join_keys({[7.5] = 1})"), "is not a"));
}

auto test_unique_refusal_is_safe() -> void {
  t::section("a refused unique_ptr leaves no dangling handle");
  luakit::Interpreter lua;
  setup(lua);
  core::State *L = lua.raw();

  auto *p = new Creature;
  luakit::Userdata<Entity>::push_ref(L, p);
  set_top_as(lua, "x");

  bool threw = false;
  try {
    luakit::Userdata<Entity>::push_unique(L, std::unique_ptr<Entity>(p));
  } catch (const std::exception &) {
    threw = true;
  }
  CHECK(threw);
  CHECK(contains(failure(lua, "return x.hp"), "after finalization"));
}

auto test_sharing() -> void {
  t::section("shared and unique pushes keep one identity per object");
  luakit::Interpreter lua;
  setup(lua);
  core::State *L = lua.raw();

  auto held = std::make_shared<Creature>();
  luakit::Userdata<Entity>::push_shared(L, held);
  set_top_as(lua, "a");
  luakit::Userdata<Entity>::push_ref(L, held.get());
  set_top_as(lua, "b");
  CHECK_OK(lua.script("assert(a == b and a.hp == 100)"));
  CHECK_OK(lua.script("assert(count_of(a) >= 3)"));  // host, handle, parameter

  auto *raw = new Creature;
  luakit::Userdata<Entity>::push_unique(L, std::unique_ptr<Entity>(raw));
  set_top_as(lua, "u");
  luakit::Userdata<Creature>::push_ref(L, raw);
  set_top_as(lua, "v");
#if LUAKIT_HAS_RTTI
  // Only RTTI can tell that the two spellings are one object.
  CHECK_OK(lua.script("assert(u == v and u.fangs == 2 and a.fangs == 2)"));
#endif

  t::section("sharing an object already lent takes a share of it");
  auto late = std::make_shared<Creature>();
  luakit::Userdata<Creature>::push_ref(L, late.get());
  set_top_as(lua, "l");
  luakit::Userdata<Creature>::push_shared(L, late);
  core::pop(L, 1);
  CHECK_EQ(late.use_count(), 2);
  late.reset();
  CHECK_OK(lua.script("assert(l.fangs == 2 and count_of(l) >= 2)"));

  t::section("a shared_ptr parameter refuses an unshared object");
  Entity local;
  luakit::Userdata<Entity>::push_ref(L, &local);
  set_top_as(lua, "n");
  CHECK(contains(failure(lua, "count_of(n)"), "not held by shared_ptr"));
}

auto test_integer_range() -> void {
  t::section("an integer that does not fit is refused");
  luakit::Interpreter lua;
  setup(lua);
  CHECK_OK(lua.script("assert(narrow(255) == 255 and small(-128) == -128)"));
  CHECK(contains(failure(lua, "narrow(257)"), "out of range"));
  CHECK(contains(failure(lua, "narrow(-1)"), "out of range"));
  CHECK(contains(failure(lua, "small(128)"), "out of range"));
  CHECK_OK(lua.script("assert(wide(-1) == -1)"));  // same width: bits round-trip
}

auto test_budget_has_no_way_out() -> void {
  t::section("the instruction budget cannot be caught, deferred or refilled");
  luakit::Interpreter lua(luakit::Limits{.instructions = 100000});
  setup(lua);

  const char *runaways[] = {
      "while true do pcall(function() while true do end end) end",
      "while true do coroutine.resume(coroutine.create(function() while true do end end)) end",
      "xpcall(function() while true do end end, function() while true do end end)",
      "while true do call_back(function() end) end",
      "call_back(function() while true do end end)",
      "while true do pcall(call_back, function() while true do end end) end",
  };
  for (const char *code : runaways) {
    CHECK(contains(failure(lua, code), "instruction budget"));
    CHECK_OK(lua.script("for i = 1, 1000 do end"));
  }

  CHECK(contains(failure(lua, "setmetatable({}, {__gc = function() while true do end end})"), "__gc"));
  CHECK_OK(lua.script("local t = setmetatable({}, {__index = function() return 1 end}) assert(t.x == 1)"));
  CHECK_OK(lua.script("local ok, m = xpcall(error, function(e) return 'saw ' .. e end, 'x') assert(m == 'saw x')"));
  CHECK_OK(lua.script(R"LUA(
    local co = coroutine.wrap(function()
      xpcall(function() coroutine.yield(1) end, print)
      return 2
    end)
    assert(co() == 1 and co() == 2)
  )LUA"));
  CHECK_OK(lua.script("assert(not load(string.dump(function() end)))"));
}

auto test_memory_cap_never_aborts_the_host() -> void {
  t::section("host writes past the cap are not refused");
  luakit::Interpreter lua(luakit::Limits{.memory = 2u << 20});
  setup(lua);
  CHECK(contains(failure(lua, "t = {} local i = 0 while true do i = i + 1 t[i] = string.rep('x', 100) .. i end"),
                 "memory"));

  CHECK_OK(lua.set_global("cfg", std::string(1 << 20, 'y')));
  auto table = lua.globals();
  CHECK_OK(table.set("more", std::string(1 << 20, 'y')));

  // Still a limit for the script itself.
  CHECK(contains(failure(lua, "local s = string.rep('x', 100000)"), "memory"));

  // No chunk can load past the cap, so the host frees what it needs to.
  for (const char *name : {"t", "cfg", "more"}) table.erase(name);
  lua.gc().collect();
  CHECK_OK(lua.script("host_write({})"));
  CHECK(contains(failure(lua, "local a = {} while true do a[#a + 1] = big_string() .. #a end"), "memory"));
}

auto test_sandbox_environment() -> void {
  t::section("a restricted environment stays restricted");
  luakit::Interpreter lua;
  setup(lua);

  auto env = lua.make_env({"assert", "string", "load", "getmetatable", "pcall"});
  lua.script_in(env, "string.format = function() return 'hijacked' end");
  CHECK_OK(lua.script("assert(string.format('%d', 1) == '1')"));
  CHECK_OK(lua.script_in(env, "assert(getmetatable('') == nil)"));
  CHECK_OK(lua.script_in(env, "planted = 1 assert(load('return planted')() == 1)"));
  CHECK_OK(lua.script_in(env, "assert(load('return os')() == nil)"));
  CHECK_OK(lua.script_in(env, "assert(load('return x', 'c', 't', {x = 5})() == 5)"));

  lua.script("bytes = string.dump(function() end)");
  const auto bytes = lua.global<std::string>("bytes");
  env.set("bytes", bytes);
  CHECK_OK(lua.script_in(env, "assert(not load(bytes)) assert(not load(bytes, 'c', 'b'))"));

  bool refused = false;
  try {
    lua.script_in(env, bytes);
  } catch (const luakit::Error &) {
    refused = true;
  }
  CHECK(refused);
}

}  // namespace

auto main() -> int {
  test_invalidate_through_any_spelling();
  test_handles_made_in_a_coroutine();
  test_coroutine_after_close();
  test_metatable_is_hidden();
  test_borrowing_containers();
  test_unique_refusal_is_safe();
  test_sharing();
  test_integer_range();
  test_budget_has_no_way_out();
  test_memory_cap_never_aborts_the_host();
  test_sandbox_environment();
  return t::summary();
}
