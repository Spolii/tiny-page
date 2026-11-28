#pragma once
#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "Scene.hpp"

extern "C" {
#include <lauxlib.h>
#include <lua.h>
#include <lualib.h>
}

// What the Inspector shows for a script
struct ScriptInfo {
    std::vector<Var> defaults;   // the public variables the script declares, in file order
    std::string      error;      // empty when the script loaded fine
};

// Runs the Lua script attached to each object while the editor is playing.
// A script is a .lua file with optional parts:
//   public("speed", 60)         -- a variable shown in the Inspector (number, true/false, text or object)
//   function start(self)        -- once, when Play starts
//   function update(self, dt)   -- every rendered frame, dt = seconds since the last frame
//   function fixed_update(self, dt)  -- a fixed 60 times a second (use it for movement and for Physics cameras)
// `self` has x, y, rotation, scale_x, scale_y, visible, flip_x, flip_y, z_index, alpha, zoom, name,
// look_x, look_y (the last two and name are read-only) and every public variable.
// find("Name") gives another object with the same fields, its public variables and its functions.
// Every object gets its own copy of its script, so state in `self` or in globals is per object.
class Scripting {
public:
    ~Scripting() { stop(); }

    // The public variables of a script, read without playing (cached until the file changes)
    const ScriptInfo& info(const std::string& folder, const std::string& script, fs::file_time_type stamp) {
        CacheEntry& entry = infoCache[script];
        if (!entry.valid || entry.stamp != stamp) {
            entry.info  = inspect(folder + "/" + script);
            entry.stamp = stamp;
            entry.valid = true;
        }
        return entry.info;
    }

    void start(Scene& sc, const std::string& folder) {
        stop();
        scene = &sc;
        L = luaL_newstate();
        luaL_openlibs(L);
        lua_register(L, "log", logFn);
        lua_register(L, "key_down", keyDownFn);
        bind("public", publicFn);
        bind("find", findFn);
        defineObjectMarker(L);
        makeProxyTables();

        const size_t n = sc.entities.size();
        instances.assign(n, Instance{});
        prevPose.assign(n, Pose{});
        currPose.assign(n, Pose{});
        for (size_t i = 0; i < n; ++i) {
            lua_newtable(L);                                   // `self`; every object has one
            instances[i].self = luaL_ref(L, LUA_REGISTRYINDEX);
            if (!sc.entities[i].script.empty()) load(instances[i], sc.entities[i], folder);
        }
        for (size_t i = 0; i < n; ++i) call(instances[i], sc.entities[i], "start", -1);
        for (size_t i = 0; i < n; ++i) prevPose[i] = currPose[i] = poseOf(sc.entities[i]);
    }

    // Once per fixed physics step
    void fixedUpdate(Scene& sc, float step) {
        if (!L) return;
        for (size_t i = 0; i < instances.size() && i < sc.entities.size(); ++i)
            call(instances[i], sc.entities[i], "fixed_update", step);
        for (size_t i = 0; i < instances.size() && i < sc.entities.size(); ++i)
            if (instances[i].fixed) {
                prevPose[i] = currPose[i];
                currPose[i] = poseOf(sc.entities[i]);
            }
    }

    // Once per rendered frame
    void update(Scene& sc, float dt) {
        if (!L) return;
        for (size_t i = 0; i < instances.size() && i < sc.entities.size(); ++i)
            call(instances[i], sc.entities[i], "update", dt);
    }

    // Puts every object that has a fixed_update between its last two physics steps
    // (alpha 0 = the previous step, 1 = the latest). Used for drawing only.
    void interpolate(std::vector<Entity>& list, float alpha) const {
        for (size_t i = 0; i < instances.size() && i < list.size(); ++i) {
            if (!instances[i].fixed) continue;
            const Pose& a = prevPose[i];
            const Pose& b = currPose[i];
            list[i].x        = a.x + (b.x - a.x) * alpha;
            list[i].y        = a.y + (b.y - a.y) * alpha;
            list[i].rotation = a.rotation + (b.rotation - a.rotation) * alpha;
            list[i].zoom     = a.zoom + (b.zoom - a.zoom) * alpha;
        }
    }

    void stop() {
        if (L) lua_close(L);
        L = nullptr;
        scene = nullptr;
        proxies = proxyMeta = LUA_NOREF;
        instances.clear();
        prevPose.clear();
        currPose.clear();
    }

private:
    struct Instance {
        int  env    = LUA_NOREF;   // the script's own global table
        int  self   = LUA_NOREF;   // the `self` table passed to start/update
        bool failed = false;       // after an error the script stops running
        bool fixed  = false;       // the script has a fixed_update
    };

    struct Pose { float x = 0, y = 0, rotation = 0, zoom = 1; };

    struct CacheEntry {
        bool               valid = false;
        fs::file_time_type stamp{};
        ScriptInfo         info;
    };

    static Pose poseOf(const Entity& e) { return {e.x, e.y, e.rotation, e.zoom}; }

    // The Lua C functions below never keep objects with destructors alive across a Lua error,
    // because a Lua error jumps out of the function (longjmp).

    // ---- the fields every object has, in scripts (the last three cannot be changed) ----
    static constexpr const char* fieldNames[] = {"x", "y", "rotation", "scale_x", "scale_y", "visible",
                                                 "flip_x", "flip_y", "z_index", "alpha", "zoom",
                                                 "name", "look_x", "look_y"};
    static constexpr int writableFields = 11;

    // Pushes the field called `key` and returns true, or returns false if there is no such field
    static bool pushField(lua_State* L, const Entity& e, const char* key) {
        if (!std::strcmp(key, "x"))            lua_pushnumber(L, e.x);
        else if (!std::strcmp(key, "y"))       lua_pushnumber(L, e.y);
        else if (!std::strcmp(key, "rotation")) lua_pushnumber(L, e.rotation);
        else if (!std::strcmp(key, "scale_x")) lua_pushnumber(L, e.sx);
        else if (!std::strcmp(key, "scale_y")) lua_pushnumber(L, e.sy);
        else if (!std::strcmp(key, "visible")) lua_pushboolean(L, e.visible);
        else if (!std::strcmp(key, "flip_x"))  lua_pushboolean(L, e.flipX);
        else if (!std::strcmp(key, "flip_y"))  lua_pushboolean(L, e.flipY);
        else if (!std::strcmp(key, "z_index")) lua_pushnumber(L, e.zIndex);
        else if (!std::strcmp(key, "alpha"))   lua_pushnumber(L, e.tint[3]);
        else if (!std::strcmp(key, "zoom"))    lua_pushnumber(L, e.zoom);
        else if (!std::strcmp(key, "name"))    lua_pushstring(L, e.name.c_str());
        else if (!std::strcmp(key, "look_x"))  lua_pushnumber(L, Scene::look(e).x);
        else if (!std::strcmp(key, "look_y"))  lua_pushnumber(L, Scene::look(e).y);
        else return false;
        return true;
    }

    // Sets the field called `key` from the Lua value at `idx` (ignored if it has the wrong type).
    // Returns true if `key` is a field that can be set.
    static bool setField(lua_State* L, Entity& e, const char* key, int idx) {
        const bool  num  = lua_isnumber(L, idx) && std::isfinite(lua_tonumber(L, idx));
        const float n    = num ? float(lua_tonumber(L, idx)) : 0.0f;
        const bool  flag = lua_isboolean(L, idx) != 0;
        const bool  b    = flag && lua_toboolean(L, idx);

        if (!std::strcmp(key, "x"))            { if (num) e.x = n; }
        else if (!std::strcmp(key, "y"))       { if (num) e.y = n; }
        else if (!std::strcmp(key, "rotation")) { if (num) e.rotation = n; }
        else if (!std::strcmp(key, "scale_x")) { if (num) e.sx = n; }
        else if (!std::strcmp(key, "scale_y")) { if (num) e.sy = n; }
        else if (!std::strcmp(key, "visible")) { if (flag) e.visible = b; }
        else if (!std::strcmp(key, "flip_x"))  { if (flag) e.flipX = b; }
        else if (!std::strcmp(key, "flip_y"))  { if (flag) e.flipY = b; }
        else if (!std::strcmp(key, "z_index")) { if (num) e.zIndex = int(std::lround(n)); }
        else if (!std::strcmp(key, "alpha"))   { if (num) e.tint[3] = std::clamp(n, 0.0f, 1.0f); }
        else if (!std::strcmp(key, "zoom"))    { if (num) e.zoom = std::clamp(n, 0.1f, 20.0f); }
        else return false;
        return true;
    }

    // ---- functions scripts can call ----
    static int logFn(lua_State* L) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "[script] %s", luaL_tolstring(L, 1, nullptr));
        return 0;
    }

    static int keyDownFn(lua_State* L) {
        const SDL_Scancode key = SDL_GetScancodeFromName(luaL_checkstring(L, 1));
        const bool* keys = SDL_GetKeyboardState(nullptr);
        lua_pushboolean(L, key != SDL_SCANCODE_UNKNOWN && keys[key]);
        return 1;
    }

    // 'n' number, 'b' true/false, 's' text, 'o' object (the global `object`), or 0 for anything else
    static char varKind(lua_State* L, int idx) {
        switch (lua_type(L, idx)) {
        case LUA_TNUMBER:  return 'n';
        case LUA_TBOOLEAN: return 'b';
        case LUA_TSTRING:  return 's';
        case LUA_TTABLE: {
            lua_getfield(L, idx, "__object");
            const bool marker = lua_toboolean(L, -1) != 0;
            lua_pop(L, 1);
            return marker ? 'o' : 0;
        }
        default: return 0;
        }
    }

    // The global `object`: public("target", object) declares a variable that holds another object
    static void defineObjectMarker(lua_State* L) {
        lua_newtable(L);
        lua_pushboolean(L, 1);
        lua_setfield(L, -2, "__object");
        lua_setglobal(L, "object");
    }

    // public("name", default) while playing: put the object's value (or the default) on `self`
    static int publicFn(lua_State* L) {
        auto*       s    = static_cast<Scripting*>(lua_touserdata(L, lua_upvalueindex(1)));
        const char* name = luaL_checkstring(L, 1);
        const char  kind = varKind(L, 2);
        if (!kind) return luaL_error(L, "public(\"%s\"): use a number, true/false, text or object", name);
        if (s->loadingSelf == LUA_NOREF) return 0;

        lua_rawgeti(L, LUA_REGISTRYINDEX, s->loadingSelf);   // [name, default, self]
        const Var* v = s->loadingVars ? findVar(*s->loadingVars, name) : nullptr;
        if (kind == 'o') {
            const int id = (v && (v->type == 'o' || v->type == 's')) ? s->indexOf(v->text.c_str()) : -1;
            if (id >= 0) s->pushProxy(L, id);
            else         lua_pushnil(L);
        } else if (v && v->type == kind) {
            if (kind == 'n')      lua_pushnumber(L, v->number);
            else if (kind == 'b') lua_pushboolean(L, v->number != 0);
            else                  lua_pushlstring(L, v->text.data(), v->text.size());
        } else {
            lua_pushvalue(L, 2);
        }
        lua_setfield(L, -2, name);
        return 0;
    }

    // public("name", default) while only inspecting a script: remember the declaration
    static int declareFn(lua_State* L) {
        auto*       defs = static_cast<std::vector<Var>*>(lua_touserdata(L, lua_upvalueindex(1)));
        const char* name = luaL_checkstring(L, 1);
        const char  kind = varKind(L, 2);
        if (!kind) return luaL_error(L, "public(\"%s\"): use a number, true/false, text or object", name);

        Var v;
        v.name = name;
        v.type = kind;
        if (kind == 'n')      v.number = float(lua_tonumber(L, 2));
        else if (kind == 'b') v.number = lua_toboolean(L, 2) ? 1.0f : 0.0f;
        else if (kind == 's') v.text = lua_tostring(L, 2);
        defs->push_back(std::move(v));
        return 0;
    }

    static int noopFn(lua_State*) { return 0; }

    static int falseFn(lua_State* L) {
        lua_pushboolean(L, 0);
        return 1;
    }

    // ---- other objects, as scripts see them ----
    // find("Name") gives a "proxy": a small table that reads and writes the real object.
    // proxy[1] holds the object's index in the scene; the metamethods do the rest.

    bool hasEntity(int id) const {
        return scene && id >= 0 && id < int(scene->entities.size()) && id < int(instances.size());
    }

    int indexOf(const char* name) const {
        if (!scene) return -1;
        for (int i = 0; i < int(scene->entities.size()); ++i)
            if (!std::strcmp(scene->entities[i].name.c_str(), name)) return i;
        return -1;
    }

    static int proxyId(lua_State* L) {
        lua_rawgeti(L, 1, 1);
        const int id = int(lua_tointeger(L, -1));
        lua_pop(L, 1);
        return id;
    }

    // proxy.key: a field of the object, then its script's variables, then its script's functions
    static int proxyIndexFn(lua_State* L) {
        auto*     s  = static_cast<Scripting*>(lua_touserdata(L, lua_upvalueindex(1)));
        const int id = proxyId(L);
        if (lua_type(L, 2) != LUA_TSTRING || !s->hasEntity(id)) { lua_pushnil(L); return 1; }
        const char* key = lua_tostring(L, 2);

        if (pushField(L, s->scene->entities[id], key)) return 1;

        lua_rawgeti(L, LUA_REGISTRYINDEX, s->instances[id].self);
        lua_pushvalue(L, 2);
        lua_rawget(L, -2);
        if (!lua_isnil(L, -1)) return 1;
        lua_pop(L, 2);

        if (s->instances[id].env != LUA_NOREF) {
            lua_rawgeti(L, LUA_REGISTRYINDEX, s->instances[id].env);
            lua_pushvalue(L, 2);
            lua_rawget(L, -2);
            return 1;
        }
        lua_pushnil(L);
        return 1;
    }

    // proxy.key = value: sets a field of the object, or keeps the value with the object's script
    static int proxyNewIndexFn(lua_State* L) {
        auto*     s  = static_cast<Scripting*>(lua_touserdata(L, lua_upvalueindex(1)));
        const int id = proxyId(L);
        if (lua_type(L, 2) != LUA_TSTRING || !s->hasEntity(id)) return 0;
        const char* key = lua_tostring(L, 2);

        if (setField(L, s->scene->entities[id], key, 3)) return 0;

        lua_rawgeti(L, LUA_REGISTRYINDEX, s->instances[id].self);
        lua_pushvalue(L, 2);
        lua_pushvalue(L, 3);
        lua_rawset(L, -3);
        return 0;
    }

    static int proxyToStringFn(lua_State* L) {
        auto*     s  = static_cast<Scripting*>(lua_touserdata(L, lua_upvalueindex(1)));
        const int id = proxyId(L);
        if (!s->hasEntity(id)) { lua_pushstring(L, "object (gone)"); return 1; }
        lua_pushfstring(L, "object '%s'", s->scene->entities[id].name.c_str());
        return 1;
    }

    static int findFn(lua_State* L) {
        auto*       s    = static_cast<Scripting*>(lua_touserdata(L, lua_upvalueindex(1)));
        const char* name = luaL_checkstring(L, 1);
        const int   id   = s->indexOf(name);
        if (id < 0) lua_pushnil(L);
        else        s->pushProxy(L, id);
        return 1;
    }

    // Registers a global function that can find this Scripting object again
    void bind(const char* name, lua_CFunction fn) {
        lua_pushlightuserdata(L, this);
        lua_pushcclosure(L, fn, 1);
        lua_setglobal(L, name);
    }

    void makeProxyTables() {
        lua_newtable(L);                                    // one proxy per object, made on demand
        proxies = luaL_ref(L, LUA_REGISTRYINDEX);

        lua_newtable(L);                                    // the metatable they all share
        const struct { const char* name; lua_CFunction fn; } meta[] = {
            {"__index", proxyIndexFn}, {"__newindex", proxyNewIndexFn}, {"__tostring", proxyToStringFn}};
        for (const auto& m : meta) {
            lua_pushlightuserdata(L, this);
            lua_pushcclosure(L, m.fn, 1);
            lua_setfield(L, -2, m.name);
        }
        proxyMeta = luaL_ref(L, LUA_REGISTRYINDEX);
    }

    // Pushes the proxy of object `id` (always the same table for the same object)
    void pushProxy(lua_State* state, int id) {
        lua_rawgeti(state, LUA_REGISTRYINDEX, proxies);     // [cache]
        lua_rawgeti(state, -1, id + 1);                     // [cache, proxy?]
        if (lua_istable(state, -1)) { lua_remove(state, -2); return; }
        lua_pop(state, 1);

        lua_newtable(state);                                // [cache, proxy]
        lua_pushinteger(state, id);
        lua_rawseti(state, -2, 1);
        lua_rawgeti(state, LUA_REGISTRYINDEX, proxyMeta);
        lua_setmetatable(state, -2);
        lua_pushvalue(state, -1);
        lua_rawseti(state, -3, id + 1);
        lua_remove(state, -2);                              // [proxy]
    }

    // Run a script's top level in a throwaway Lua state, just to see what it declares.
    // Only the basic libraries are loaded, so merely selecting a script cannot touch files.
    static ScriptInfo inspect(const std::string& path) {
        ScriptInfo out;
        lua_State* L = luaL_newstate();

        const luaL_Reg libs[] = {{"_G", luaopen_base}, {LUA_TABLIBNAME, luaopen_table},
                                 {LUA_STRLIBNAME, luaopen_string}, {LUA_MATHLIBNAME, luaopen_math},
                                 {nullptr, nullptr}};
        for (const luaL_Reg* lib = libs; lib->func; ++lib) {
            luaL_requiref(L, lib->name, lib->func, 1);
            lua_pop(L, 1);
        }

        lua_pushlightuserdata(L, &out.defaults);
        lua_pushcclosure(L, declareFn, 1);
        lua_setglobal(L, "public");
        lua_register(L, "log", noopFn);
        lua_register(L, "find", noopFn);
        lua_register(L, "key_down", falseFn);
        defineObjectMarker(L);

        if (luaL_dofile(L, path.c_str())) {
            const char* msg = lua_tostring(L, -1);
            out.error = msg ? msg : "unknown error";
            out.defaults.clear();
        }
        lua_close(L);
        return out;
    }

    // Pops the error message that is on top of the stack and logs it
    void report(const std::string& label) {
        const char* msg = lua_tostring(L, -1);
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "Script %s: %s", label.c_str(), msg ? msg : "unknown error");
        lua_pop(L, 1);
    }

    void load(Instance& in, const Entity& e, const std::string& folder) {
        if (luaL_loadfile(L, (folder + "/" + e.script).c_str()) != LUA_OK) { report(e.script); in.failed = true; return; }

        lua_newtable(L);                      // the script's environment ...
        lua_newtable(L);
        lua_pushglobaltable(L);
        lua_setfield(L, -2, "__index");       // ... which falls back to the normal globals
        lua_setmetatable(L, -2);
        lua_pushvalue(L, -1);
        in.env = luaL_ref(L, LUA_REGISTRYINDEX);
        lua_setupvalue(L, -2, 1);             // the file runs inside that environment

        loadingSelf = in.self;                // public(...) puts the variables on `self` while the file runs
        loadingVars = &e.vars;
        if (lua_pcall(L, 0, 0, 0) != LUA_OK) { report(e.script); in.failed = true; }
        loadingSelf = LUA_NOREF;
        loadingVars = nullptr;

        if (!in.failed) {                     // a fixed_update means the Game view can smooth this object
            lua_rawgeti(L, LUA_REGISTRYINDEX, in.env);
            lua_getfield(L, -1, "fixed_update");
            in.fixed = lua_isfunction(L, -1) != 0;
            lua_pop(L, 2);
        }
    }

    // Calls fn(self) or, when dt >= 0, fn(self, dt). `self` mirrors the object around the call.
    void call(Instance& in, Entity& e, const char* fn, float dt) {
        if (in.failed || in.env == LUA_NOREF || in.self == LUA_NOREF) return;

        lua_rawgeti(L, LUA_REGISTRYINDEX, in.env);    // [env]
        lua_rawgeti(L, LUA_REGISTRYINDEX, in.self);   // [env, self]
        for (const char* key : fieldNames) {          // the object's fields -> self
            pushField(L, e, key);
            lua_setfield(L, -2, key);
        }

        lua_getfield(L, -2, fn);                      // [env, self, function]
        if (lua_isfunction(L, -1)) {
            lua_pushvalue(L, -2);                     // argument: self
            int args = 1;
            if (dt >= 0) { lua_pushnumber(L, dt); args = 2; }
            if (lua_pcall(L, args, 0, 0) != LUA_OK) { report(e.script); in.failed = true; }

            for (int i = 0; i < writableFields; ++i) {   // self -> the object's fields
                lua_getfield(L, -1, fieldNames[i]);
                setField(L, e, fieldNames[i], -1);
                lua_pop(L, 1);
            }
        } else {
            lua_pop(L, 1);
        }
        lua_pop(L, 2);                                // env, self
    }

    lua_State*                        L = nullptr;
    Scene*                            scene = nullptr;   // the scene being played
    std::vector<Instance>             instances;         // one per object, same order as the scene
    std::vector<Pose>                 prevPose, currPose;   // the last two physics steps
    std::map<std::string, CacheEntry> infoCache;

    int                               proxies = LUA_NOREF, proxyMeta = LUA_NOREF;
    int                               loadingSelf = LUA_NOREF;   // set only while a script file is running
    const std::vector<Var>*           loadingVars = nullptr;
};