// Tencent is pleased to support the open source community by making LuaPanda available.
// Copyright (C) 2019 THL A29 Limited, a Tencent company. All rights reserved.
// Licensed under the BSD 3-Clause License (the "License"); you may not use this file except in compliance with the License. You may obtain a copy of the License at
// https://opensource.org/licenses/BSD-3-Clause
// Unless required by applicable law or agreed to in writing, software distributed under the License is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the License for the specific language governing permissions and limitations under the License.

#include "luapanda.h"
#include <ctime>
#include <map>
#include <string>
#include <unordered_map>

// LuaJIT's lualib.h defines LUA_JITLIBNAME, PUC Lua's doesn't (see stop_line_repeated).
#ifdef LUA_JITLIBNAME
#define LUAPANDA_LUAJIT 1
#else
#define LUAPANDA_LUAJIT 0
#endif

//using namespace std;
static int cur_run_state = 0;       //当前运行状态， c 和 lua 都可能改变这个状态，要保持同步
static int cur_hook_state = 0;      //当前hook状态， c 和 lua 都可能改变这个状态
static int logLevel = 1;            //日志等级（从lua同步）
static int pathCaseSensitivity = 1; //大小写敏感标志位（从lua同步）
//static int autoPathMode = 0;        //自动路径标是否开启志位
static int BPhit = 0;               //BP命中标志位
// Stack depth (lua_getstack levels) where the game last stopped. Step over / step out compare the
// current depth with it: counting CALL/RETURN events doesn't work under LuaJIT, which reports no
// return for a function that ends in a tail call ("return f()").
static int stop_stack_depth = 0;
// The thread (coroutine) the game last stopped in. LuaJIT hooks are global, so LINE events of
// every coroutine reach the hook, and a depth is only comparable within one thread. Compared as
// a pointer only, never dereferenced (its status is read through the anchor: stop_thread_state).
// nullptr while a step over / step out continues after the stepped thread's bottom function
// returned (any thread's next line stops it). record_stop also keeps the thread itself in the
// registry (STOP_THREAD_KEY): while stop_thread is set, the thread can't be collected and its
// address can't be reused by another coroutine. release_stop_thread and clear_stop_state drop the
// anchor with stop_thread; otherwise it keeps the last stopped thread alive until the next stop
// (it still identifies the stopped frame for stop_line_repeated after a continue).
static lua_State* stop_thread = nullptr;
static const char* const STOP_THREAD_KEY = "LuaPanda_stop_thread";
// The line the game last stopped on. Step over doesn't stop on it again in the same frame right
// after a call: LuaJIT reports the line of a call again after a Lua callee or a metamethod returns
// to it (its line hook compares the PC with a saved PC that the callee changed), which is not a new
// line. A jump back to the line without a call in between (a loop written on one line) is a new
// iteration and stops. stop_source / stop_def_line identify the stopped function (compared only),
// so a different function that runs next at the same depth isn't mistaken for the stopped one.
static int stop_line = 0;
static const char* stop_source = nullptr;
static int stop_def_line = 0;
// A function was called in the stepped thread since the last line event of the stopped frame.
static int stop_line_called = 0;
// The C function the stepped thread's bottom function tail-called ("return table.sort(t, cmp)")
// during a step over / step out, compared as a pointer only; nullptr otherwise. LuaJIT reports no
// return for a C function, so the step can't see the thread end: lines of that thread whose
// bottom frame is still this C function come from its callbacks and are skipped, and so are lines
// of other threads while the stepped thread is still in the call (stop_thread_state), or suspended
// in it ("return coroutine.yield()": the step waits for the resume, as past any yield). A line of
// this thread without that C function below it, or of another thread once the stepped thread
// is done, means it returned: the step then stops there, as when the bottom function returns.
static const void* stop_ending_func = nullptr;
// A function returned at the stop's depth (a RETURN event with no frame at level stop_stack_depth):
// the stopped frame returned normally. A function called at that depth afterwards (the next call
// of a callback that a C function makes, e.g. table.sort's comparator) is a new call, not a tail
// call: LuaJIT reports no RETURN for a frame that a tail call replaces (stop_thread_call).
static int stop_frame_returned = 0;
// The stop's depth before a Lua tail call moved the step over to the caller (stop_thread_call);
// 0 otherwise. When the tail callee returns at that depth, the step goes back to it, as after a
// plain return of the stopped frame (stop_frame_returned): a callback that a C function calls
// again ("return impl(a, b)" in table.sort's comparator) stops in its next call.
static int stop_tail_depth = 0;
static char hookLog[1024] = { 0 };
// The paths synced from Lua are copied: the Lua strings they come from aren't kept alive by anything
// the hook controls (and die with the Lua state: CScriptStorage::reinit).
static std::string debug_file_path;             //debugger的文件路径
static std::string tools_file_path;             //tools的文件路径
char config_ext[32] = "";             //后缀（从lua同步）
static std::string config_cwd;             //cwd(从lua同步)
static std::string config_tempfile_path;
time_t recvMsgSeconds = 0;
// The chunk name of the last hooked event: the Lua string itself, compared as a pointer only
// (record_stop), and a copy (last_source_copy, valid when has_last_source) for what reads it later,
// after the function it came from may have been collected (sync_breakpoints, get_last_source).
static const char* last_source = nullptr;
static std::string last_source_copy;
static int has_last_source = 0;
int ar_current_line = 0;
int ar_def_line = 0;
int ar_lastdef_line = 0;
int bp_twice_check_res = 1;
int lua_debugger_ver = 0;             // luapanda.lua的版本，便于做向下兼容
struct breakpoint;
// 路径缓存 getinfo -> format (a hash map: getPath runs for every hook event)
std::unordered_map<std::string, std::string> getinfo_to_format_cache;
// 存放断点map，key为source
std::map<std::string, std::map<int, breakpoint>> all_breakpoint_map;

enum run_state
{
    DISCONNECT = 0,
    WAIT_CMD = 1,
    STOP_ON_ENTRY = 2,
    RUN = 3,
    STEPOVER = 4,
    STEPIN = 5,
    STEPOUT = 6,
    STEPOVER_STOP = 7,
    STEPIN_STOP = 8,
    STEPOUT_STOP = 9,
    HIT_BREAKPOINT = 10
};

enum hook_state
{
    DISCONNECT_HOOK = 0,
    LITE_HOOK = 1,              //全局无断点
    MID_HOOK = 2,               //全局有断点，本文件无断点
    ALL_HOOK = 3,
};

enum hook_event
{
    CALL = 0,
    RETURN = 1,
    LINE = 2,
    TAILRET = 4
};

enum breakpoint_type
{
    CONDITION_BREAKPOINT = 0,
    LOG_POINT,
    LINE_BREAKPOINT
};

// 断点信息
struct breakpoint {
    breakpoint_type type;
    std::string info;
};

struct debug_auto_stack
{
    explicit debug_auto_stack(lua_State* l) {
        this->L = l;
        this->top = lua_gettop(L);
    }
    ~debug_auto_stack() {
        lua_settop(this->L, this->top);
    }
    lua_State* L;
    int top;
};

//内部方法声明
void debug_hook_c(lua_State* L, lua_Debug* ar);
void check_hook_state(lua_State* L, const char* source, int current_line, int def_line, int last_line, int event = -1);
void print_to_vscode(lua_State* L, const char* msg, int level = 0);
void load(lua_State* L);
static void clear_stop_state(lua_State* L);
static void clear_caller_breakpoint_cache();

//打印断点信息
void print_all_breakpoint_map(lua_State* L, int print_level = 0) {
    if (print_level < logLevel) {
        return;
    }
    std::map<std::string, std::map<int, breakpoint>>::iterator iter1;
    std::map<int, breakpoint>::iterator iter2;
    std::string log_message = "[breakpoints in chook:]\n";
    for (iter1 = all_breakpoint_map.begin(); iter1 != all_breakpoint_map.end(); ++iter1) {
        log_message += iter1->first;
        log_message += '\n';
        for (iter2 = iter1->second.begin(); iter2 != iter1->second.end(); ++iter2) {
            log_message += std::string("    line: ");
            log_message += std::to_string(iter2->first);
            log_message += std::string("  type: ");
            switch (iter2->second.type) {
            case CONDITION_BREAKPOINT:
                log_message += std::string("condition breakpoint  info: ");
                log_message += iter2->second.info;
                break;

            case LOG_POINT:
                log_message += std::string("log point  info: ");
                log_message += iter2->second.info;
                break;

            case LINE_BREAKPOINT:
                log_message += std::string("line breakpoint  info: ");
                log_message += iter2->second.info;
                break;

            default:
                log_message += std::string("Invalid breakpoint type!");
                log_message += std::to_string(iter2->second.type);
                break;
            }
            log_message += '\n';
        }
    }
    print_to_vscode(L, log_message.c_str(), print_level);
}

//push_arg Template
template <typename T>
void push_arg(lua_State* L, T value);

template <>
void push_arg(lua_State* L, int value) {
    lua_pushnumber(L, value);
}

template <>
void push_arg(lua_State* L, double value) {
    lua_pushnumber(L, value);
}

template <>
void push_arg(lua_State* L, const char* value) {
    lua_pushstring(L, value);
}

void push_args(lua_State* L) {}
//push_arg Template End

template <typename T>
void push_arg(lua_State* L, T value) {
    push_arg<T>(L, value);
}

template <typename T, typename ... ARGS>
void push_args(lua_State* L, T value, ARGS... args) {
    push_arg<T>(L, value);
    push_args(L, std::forward<ARGS>(args) ...);
}
//push_args End

template <typename ... ARGS>
int call_lua_function(lua_State* L, const char* lua_function_name, int retCount, ARGS... args) {
    lua_getglobal(L, LUA_DEBUGGER_NAME);
    if (!lua_istable(L, -1)) {
        const char* err_msg = "[C Module Error]:call_lua_function Get LUA_DEBUGGER_NAME error.\n";
        print_to_vscode(L, err_msg, 2);
        return -1;
    }

    lua_getfield(L, -1, lua_function_name);
    if (!lua_isfunction(L, -1)) {
        char err_msg[100];
        snprintf(err_msg, sizeof(err_msg), "[C Module Error]:call_lua_function Get lua function '%s' error\n.", lua_function_name);
        print_to_vscode(L, err_msg, 2);
        return -1;
    }

    push_args(L, args...);
    int err_code = lua_pcall(L, sizeof...(args), retCount, 0);
    if (err_code) {
        char err_msg[1024];
        const char* lua_error = lua_tostring(L, -1);
        snprintf(err_msg, sizeof(err_msg), "[C Module Error]:call_lua_function Call '%s' error. ErrorCode: %d, ErrorMessage: %s.\n", lua_function_name, err_code, lua_error);
        print_to_vscode(L, err_msg, 2);
        lua_pop(L, 1);
        return err_code;
    }

    return 0;
}


//------------Lua同步数据接口------------
//lua层主动清除路径缓存
extern "C" int clear_pathcache(lua_State * L)
{
    getinfo_to_format_cache.clear();
    clear_caller_breakpoint_cache();
    return 0;
}

//lua主动调用从c获取current_hook_state状态
extern "C" int get_libhook_state(lua_State * L)
{
    lua_pushnumber(L, cur_hook_state);
    return 1;
}

//lua主动调用从c获取last_source
extern "C" int get_last_source(lua_State * L)
{
    if (has_last_source) {
        lua_pushstring(L, last_source_copy.c_str());
    }
    else {
        lua_pushnil(L);
    }
    return 1;
}

//同步luapanda.lua的版本号
extern "C" int sync_lua_debugger_ver(lua_State * L)
{
    lua_debugger_ver = static_cast<int>(luaL_checkinteger(L, 1));
    return 0;
}

//同步断点命中标识
extern "C" int sync_bp_hit(lua_State * L) {
    if (cur_hook_state == DISCONNECT_HOOK) {
        //返回参数个数
        return 0;
    }

    BPhit = static_cast<int>(luaL_checkinteger(L, 1));
    return 0;
}

//同步设置 -- 日志等级, 是否debug代码段, 是否使用忽略大小写
extern "C" int sync_config(lua_State * L) {
    logLevel = static_cast<int>(luaL_checkinteger(L, 1));
    pathCaseSensitivity = static_cast<int>(luaL_checkinteger(L, 2));
    //    autoPathMode = static_cast<int>(luaL_optinteger(L, 3, 0));
    return 0;
}

//同步临时文件路径
extern "C" int sync_tempfile_path(lua_State * L) {
    config_tempfile_path.assign(luaL_checkstring(L, 1));
    return 0;
}


//同步临时文件路径
extern "C" int set_bp_twice_check_res(lua_State * L) {
    bp_twice_check_res = (int)luaL_checknumber(L, 1);
    return 0;
}

//lua 获取版本号
extern "C" int sync_getLibVersion(lua_State * L) {
    lua_pushstring(L, HOOK_LIB_VERSION);
    lua_pushnumber(L, LUA_VERSION_NUM);
    return 2;
}

//同步文件后缀
extern "C" int sync_file_ext(lua_State * L) {
    const char* ext = luaL_checkstring(L, 1);
    snprintf(config_ext, sizeof(config_ext), ".%s", ext);
    return 0;
}

//debugger路径
extern "C" int sync_debugger_path(lua_State * L) {
    debug_file_path.assign(luaL_checkstring(L, 1));
    return 0;
}

//tools路径
extern "C" int sync_tools_path(lua_State * L) {
    tools_file_path.assign(luaL_checkstring(L, 1));
    return 0;
}

//cwd
extern "C" int sync_cwd(lua_State * L) {
    config_cwd.assign(luaL_checkstring(L, 1));
    return 0;
}

//同步运行状态给Lua C->lua
void sync_runstate_toLua(lua_State* L, int state) {
    debug_auto_stack _tt(L);
    cur_run_state = state;
    call_lua_function(L, "changeRunState", 0, state, 1);
    return;
}

//这个接口给lua调用，用来同步状态 lua->C
extern "C" int lua_set_runstate(lua_State * L) {
    cur_run_state = static_cast<int>(luaL_checkinteger(L, 1));
    return 0;
}

//根据运行状态修改hook状态
void sethookstate(lua_State* L, int state) {
    cur_hook_state = state;
    switch (state) {
    case DISCONNECT_HOOK:
        lua_sethook(L, debug_hook_c, LUA_MASKRET, 1000000);
        break;
    case LITE_HOOK:
        lua_sethook(L, debug_hook_c, LUA_MASKRET, 0);
        break;
    case MID_HOOK:
        lua_sethook(L, debug_hook_c, LUA_MASKCALL | LUA_MASKRET, 0);
        break;
    case ALL_HOOK:
        lua_sethook(L, debug_hook_c, LUA_MASKCALL | LUA_MASKRET | LUA_MASKLINE, 0);
        break;
    }
}

//这个接口给lua调用，用来同步hook状态 lua->C
extern "C" int lua_set_hookstate(lua_State * L) {
    cur_hook_state = static_cast<int>(luaL_checkinteger(L, 1));
    sethookstate(L, cur_hook_state);
    if (cur_hook_state == DISCONNECT_HOOK) {
        // the debugger disconnected (attach mode keeps a hook to reconnect): see clear_stop_state
        clear_stop_state(L);
    }
    return 0;
}

void print_to_vscode(lua_State* L, const char* msg, int level) {
    if (DISCONNECT != cur_run_state && level >= logLevel) {
        //打印
        call_lua_function(L, "printToVSCode", 0, msg, level);
    }
}

//获取路径(带缓存)
const char* getPath(lua_State* L, const char* source) {
    debug_auto_stack _tt(L);

    if (source == nullptr) {
        print_to_vscode(L, "[C Module Error]: getPath Exception: source == nullptr", 2);
        return "";
    }

    //检查缓存
    auto cached = getinfo_to_format_cache.find(source);
    if (cached != getinfo_to_format_cache.end()) {
        return cached->second.c_str();
    }

    //若缓存中没有，到lua中转换
    int lua_ret = call_lua_function(L, "getPath", 1, source);
    if (lua_ret != 0) {
        return "";
    }
    const char* retSource = lua_tostring(L, -1);
    //加入缓存,返回 (the cached copy: the Lua string is popped when this function returns)
    auto added = getinfo_to_format_cache.emplace(source, retSource ? retSource : "");
    return added.first->second.c_str();
}

// Number of stack levels (Lua and C frames) below the running function, as lua_getstack sees them.
static int lua_stack_depth(lua_State* L) {
    lua_Debug d;
    int level = 0;
    while (lua_getstack(L, level, &d)) {
        level++;
    }
    return level;
}

// Is there a frame at stack level `level`, i.e. is the stack deeper than `level`? One lua_getstack
// call. lua_getstack walks the frames from the top down to the level it is asked for, so
// lua_stack_depth costs O(depth^2): it runs when the debugger stops, and per line only while a
// step waits for a C tail call to return (stop_ending_func); this one runs on every event.
static int lua_stack_has_level(lua_State* L, int level) {
    lua_Debug d;
    return lua_getstack(L, level, &d);
}

// Remember where the game stops: the thread and its stack depth, for step over / step out.
static void record_stop(lua_State* L) {
    stop_stack_depth = lua_stack_depth(L);
    stop_thread = L;
    lua_pushthread(L);
    lua_setfield(L, LUA_REGISTRYINDEX, STOP_THREAD_KEY);
    stop_line = ar_current_line;
    stop_source = last_source;
    stop_def_line = ar_def_line;
    stop_line_called = 0;
    stop_ending_func = nullptr;
    stop_frame_returned = 0;
    stop_tail_depth = 0;
}

// The stepped thread is done (its bottom function returned, it died with an error, or the C
// function its bottom function tail-called returned): a step over / step out stops at the next
// line of any thread. The thread's registry anchor goes too: nothing reads it without stop_thread
// (a rejected breakpoint hit puts back both together: breakpoint_process).
static void release_stop_thread(lua_State* L) {
    stop_thread = nullptr;
    stop_ending_func = nullptr;
    lua_pushnil(L);
    lua_setfield(L, LUA_REGISTRYINDEX, STOP_THREAD_KEY);
}

// Forget the last stop entirely (the debugger disconnects: endHook, or the hook goes to
// DISCONNECT_HOOK). Without the anchor the stopped thread can be collected and its address reused
// by a new coroutine, so no stop state may outlive it into the next connection.
static void clear_stop_state(lua_State* L) {
    stop_stack_depth = 0;
    stop_line = 0;
    stop_source = nullptr;
    stop_def_line = 0;
    stop_line_called = 0;
    stop_frame_returned = 0;
    stop_tail_depth = 0;
    release_stop_thread(L);
}

// Is the function of `ar` (a frame of L) a C function made with lua_pushcclosure? Not a LuaJIT
// fast function (math.abs, tostring, coroutine.yield): those have no lua_CFunction.
static int is_plain_cfunction(lua_State* L, lua_Debug* ar) {
    if (!lua_getinfo(L, "f", ar)) {
        return 0;
    }
    int plain = lua_tocfunction(L, -1) != nullptr;
    lua_pop(L, 1);
    return plain;
}

// A function is called in the thread the game last stopped in (a CALL event, the callee at stack
// level 0; is_lua: a Lua function, else a C or fast function).
// - The callee is at the stop's depth or above (no frame at level stop_stack_depth): the stopped
//   frame is gone. Its line can't come again, so the repeat state is dropped. Without a RETURN at
//   that depth since the stop (stop_frame_returned), the stopped frame ended in a tail call
//   ("return f()"), which LuaJIT reports as a plain CALL whose callee took over the caller's stack
//   level (no tail-call marker, no RETURN for the replaced frame). A step over then continues as
//   if the stopped frame had returned: it stops at the next line in the caller (stop_stack_depth
//   - 1), not in the callee. A callee called by the stopped frame is one level deeper, so it can't
//   be mistaken for one. At the thread's bottom (depth 1 -> 0) no line of the thread stops the
//   step any more: it ends with the callee's RETURN at the bottom (step_process) or a C tail call
//   (stop_ending_func).
// - Otherwise the stopped frame (or a deeper one) calls a function: see stop_line_called. Step over
//   counts every call. Step in and breakpoints count only Lua functions and C functions (luabind
//   methods and their metamethods), after which LuaJIT reports the line again. Fast functions
//   differ: some are followed by the repeated line (math.abs), some aren't (one that returns
//   through LuaJIT's fallback path), and counting one that isn't would swallow the next iteration
//   of a loop written on one line.
// Only step over moves stop_stack_depth; for the others nothing is left to do once the stopped
// frame is gone (stop_source == nullptr).
static void stop_thread_call(lua_State* L, lua_Debug* ar, int is_lua) {
    if (L != stop_thread || (cur_run_state != STEPOVER && stop_source == nullptr)) {
        return;
    }
    if (stop_stack_depth > 0 && !lua_stack_has_level(L, stop_stack_depth)) {
        stop_source = nullptr;
        stop_line_called = 0;
        if (is_lua && cur_run_state == STEPOVER && !stop_frame_returned
            && lua_stack_has_level(L, stop_stack_depth - 1)) {
            stop_tail_depth = stop_stack_depth;
            stop_stack_depth--;
        }
        return;
    }
    if (cur_run_state == STEPOVER) {
        stop_line_called = 1;
    }
    else if (stop_source != nullptr && !stop_line_called && (is_lua || is_plain_cfunction(L, ar))) {
        stop_line_called = 1;
    }
}

// Is this LINE event the stopped line reported again after a call? LuaJIT reports the line of a
// call again when a call returns to the middle of it (its line hook compares the PC with a saved
// PC, which the call hook clears and a Lua callee changes), which is not a new line: step over /
// step in don't stop on it and a breakpoint doesn't hit again. Only in the stopped frame (same
// thread, same depth, same function) right after a call; any line event of that frame ends the
// repeat window. A jump back to the line with no call in between (a loop written on one line) is
// a new iteration. LuaJIT only: PUC Lua 5.1 doesn't report the line again after a call, so there
// every iteration of a one-line loop with a call ("while true do print(1) end") would be taken
// for a repeat and skipped.
static int stop_line_repeated(lua_State* L, lua_Debug* ar) {
#if LUAPANDA_LUAJIT
    if (L != stop_thread || stop_source == nullptr || stop_stack_depth <= 0
        || lua_stack_has_level(L, stop_stack_depth) || !lua_stack_has_level(L, stop_stack_depth - 1)) {
        return 0;
    }
    int repeated = stop_line_called && ar->currentline == stop_line
        && ar->source == stop_source && ar->linedefined == stop_def_line;
    stop_line_called = 0;
    return repeated;
#else
    (void)L;
    (void)ar;
    return 0;
#endif
}

// What the stepped thread is doing while another thread runs (stop_thread_state).
enum { STOP_THREAD_ACTIVE, STOP_THREAD_YIELDED, STOP_THREAD_DONE };

// Seen from a line of another thread: is the stepped thread still in a call (it resumed this
// thread, or a C function of it runs Lua here: ACTIVE), suspended in a yield (YIELDED), or done
// (DONE: it died with an error, or it returned with no RETURN event, e.g. after a C function
// called back into Lua, as a breakpoint in table.sort's comparator in "return table.sort(t, cmp)",
// and returned)? LuaJIT unwinds a coroutine that raises an error without RETURN events, so
// step_process can't see it end; its status and its frames say so. Only read through the registry
// anchor (record_stop), which keeps the thread alive. A breakpoint hit that the adapter rejects as
// fake (breakpoint_process) puts back stop_thread and its anchor together; without the anchor the
// thread counts as ACTIVE (the step waits, as before).
static int stop_thread_state(lua_State* L) {
    lua_getfield(L, LUA_REGISTRYINDEX, STOP_THREAD_KEY);
    lua_State* co = lua_tothread(L, -1);
    lua_pop(L, 1);
    if (co == nullptr || co != stop_thread) {
        return STOP_THREAD_ACTIVE;
    }
    int status = lua_status(co);
    if (status == LUA_YIELD) {
        return STOP_THREAD_YIELDED;
    }
    return status == 0 && lua_stack_has_level(co, 0) ? STOP_THREAD_ACTIVE : STOP_THREAD_DONE;
}

// Does the caller of the running function (stack level 1) belong to a file with breakpoints?
// LuaJIT reports no return when a function ends in a tail call of a C function ("return f()",
// e.g. _g.script's time_global()), so a function with breakpoints can get control back from a
// callee while only CALL/RETURN are hooked, and its next lines would be missed. Keeping LINE
// events in the direct callees of such functions avoids that, and so does checking the caller of
// a C function when it is called: a callee that lost its LINE events (its own callee returned
// to it unreported) and ends in "return f()" with f a C function hands its caller's frame to f.
// It runs on every C function call in MID_HOOK, so its answer is cached per chunk name: keyed by
// the name's pointer (LuaJIT interns it), with a copy of the name to check that the pointer still
// names the same chunk (a collected name's address can be reused). A hit costs a hash lookup and a
// strcmp, no allocation. Cleared whenever the breakpoints or the path cache change.
struct caller_breakpoint_entry {
    std::string source;
    int has_breakpoint;
};
static std::unordered_map<const char*, caller_breakpoint_entry> caller_breakpoint_cache;

static void clear_caller_breakpoint_cache() {
    caller_breakpoint_cache.clear();
}

static int caller_has_breakpoint(lua_State* L) {
    lua_Debug car;
    if (all_breakpoint_map.empty() || !lua_getstack(L, 1, &car) || !lua_getinfo(L, "S", &car)) {
        return 0;
    }
    if (car.source == nullptr || car.what == nullptr || !strcmp(car.what, "C")) {
        return 0;
    }
    auto cached = caller_breakpoint_cache.find(car.source);
    if (cached != caller_breakpoint_cache.end() && !strcmp(cached->second.source.c_str(), car.source)) {
        return cached->second.has_breakpoint;
    }
    const char* src = getPath(L, car.source);
    // no path: count it as having breakpoints, as checkHasBreakpoint does (ALL_HOOK)
    int has_breakpoint = src[0] == '\0'
        || all_breakpoint_map.find(std::string(src)) != all_breakpoint_map.end();
    // cache only an answer from a cached path: getPath returns "" without caching it when the
    // Lua side fails, and asks again next time
    if (getinfo_to_format_cache.find(car.source) != getinfo_to_format_cache.end()) {
        caller_breakpoint_cache[car.source] = caller_breakpoint_entry{ car.source, has_breakpoint };
    }
    return has_breakpoint;
}

// 向 lua 中 checkRealHitBreakpoint 查询是否在缓存中，以判断是否真正命中断点
const int checkRealHitBreakpoint(lua_State* L, const char* source, int line) {
    debug_auto_stack _tt(L);

    if (source == nullptr) {
        print_to_vscode(L, "[C Module Error]: checkRealHitBreakpoint Exception: source == nullptr", 2);
        return 0;
    }

    //若缓存中没有，到lua中转换
    int lua_ret = call_lua_function(L, "checkRealHitBreakpoint", 1, source, line);
    if (lua_ret != 0) {
        return 0;
    }
    int realHit = lua_toboolean(L, -1);
    return realHit;
}

//供lua调用,把断点列表同步给c端
// (a lua_CFunction returns its number of results: 0 on the error paths too, never -1)
extern "C" int sync_breakpoints(lua_State * L) {
    debug_auto_stack _tt(L);
    //取数组
    lua_getglobal(L, LUA_DEBUGGER_NAME);     //-1 LuaPanda
    if (!lua_istable(L, -1)) {
        print_to_vscode(L, "[C Module Error] debug_ishit_bk get LUA_DEBUGGER_NAME error", 2);
        return 0;
    }

    lua_getfield(L, -1, "breaks");
    if (!lua_istable(L, -1)) {
        print_to_vscode(L, "[C Module Error] debug_ishit_bk get breaks error", 2);
        return 0;
    }

    //遍历breaks
    all_breakpoint_map.clear();
    clear_caller_breakpoint_cache();
    lua_pushnil(L);//breaks nil
    while (lua_next(L, -2)) {
        //breaks   k（string）   v(table)
        const char* source = luaL_checkstring(L, -2);

        std::map<int, breakpoint> file_breakpoint_map;
        lua_pushnil(L);//k，v, nil
        while (lua_next(L, -2)) {
            if (lua_debugger_ver >= 30150) {
                lua_pushnil(L);//k，v, nil
                while (lua_next(L, -2)) {
                    //k,v,k,v
                    lua_getfield(L, -1, "line");            //k,v,k,v,line
                    int line = (int)lua_tointeger(L, -1);
                    lua_pop(L, 1); // line

                    lua_getfield(L, -1, "type");
                    int type = (int)lua_tointeger(L, -1);
                    lua_pop(L, 1); // type

                    struct breakpoint bp;
                    switch (type) {
                    case CONDITION_BREAKPOINT: {
                        bp.type = CONDITION_BREAKPOINT;

                        lua_getfield(L, -1, "condition");
                        const char* condition = luaL_checkstring(L, -1);
                        lua_pop(L, 1); // condition
                        bp.info = condition;
                        break;
                    }

                    case LOG_POINT: {
                        bp.type = LOG_POINT;

                        lua_getfield(L, -1, "logMessage");
                        const char* log_message = luaL_checkstring(L, -1);
                        lua_pop(L, 1); // logMessage
                        bp.info = log_message;
                        break;
                    }

                    case LINE_BREAKPOINT:
                        bp.type = LINE_BREAKPOINT;

                        bp.info = std::to_string(line);
                        break;

                    default:
                        print_to_vscode(L, "[C Module Error] Invalid breakpoint type!", 2);
                        return 0;
                    }

                    file_breakpoint_map[line] = bp;

                    lua_pop(L, 1);//value
                    //k,v,k
                }
                lua_pop(L, 1);//value
            }
            else {
                // 兼容 < 3.1.5 版本的luapanda.lua

                //k,v,k,v
                lua_getfield(L, -1, "line");            //k,v,k,v,line
                int line = (int)lua_tointeger(L, -1);
                lua_pop(L, 1); // line

                lua_getfield(L, -1, "type");
                int type = (int)lua_tointeger(L, -1);
                lua_pop(L, 1); // type

                struct breakpoint bp;
                switch (type) {
                case CONDITION_BREAKPOINT: {
                    bp.type = CONDITION_BREAKPOINT;

                    lua_getfield(L, -1, "condition");
                    const char* condition = luaL_checkstring(L, -1);
                    lua_pop(L, 1); // condition
                    bp.info = condition;
                    break;
                }

                case LOG_POINT: {
                    bp.type = LOG_POINT;

                    lua_getfield(L, -1, "logMessage");
                    const char* log_message = luaL_checkstring(L, -1);
                    lua_pop(L, 1); // logMessage
                    bp.info = log_message;
                    break;
                }

                case LINE_BREAKPOINT:
                    bp.type = LINE_BREAKPOINT;

                    bp.info = std::to_string(line);
                    break;

                default:
                    print_to_vscode(L, "[C Module Error] Invalid breakpoint type!", 2);
                    return 0;
                }

                file_breakpoint_map[line] = bp;

                lua_pop(L, 1);//value

            }
        }
        all_breakpoint_map[std::string(source)] = file_breakpoint_map;
        //k,v
        lua_pop(L, 1);//外部每次循环
        //k
    }
    lua_pop(L, 1);//外部每次循环

    print_all_breakpoint_map(L);
    check_hook_state(L, has_last_source ? last_source_copy.c_str() : nullptr, ar_current_line, ar_def_line,
        ar_lastdef_line);
    return 0;
}

//断点命中判断
int debug_ishit_bk(lua_State* L, const char* curPath, int current_line) {
    debug_auto_stack _tt(L);
    // 获取标准路径[文件名.后缀]
    const char* standardPath = getPath(L, curPath);
    // 判断是否存在同名文件
    std::map<std::string, std::map<int, struct breakpoint>>::const_iterator const_iter1 = all_breakpoint_map.find(std::string(standardPath));
    if (const_iter1 == all_breakpoint_map.end()) {
        return 0;
    }

    // c++ all_breakpoint_map 的数据结构保持不变，和lua不一样
    // 根据是否存在相同行号
    std::map<int, struct breakpoint>::const_iterator const_iter2 = const_iter1->second.find(current_line);
    if (const_iter2 == const_iter1->second.end()) {
        return 0;
    }

    if (lua_debugger_ver >= 30160) {
        // luapanda.lua >= 3.1.6 才会调用
        // 初步命中，到lua层中检测是否真正命中，以及断点类型
        int lua_ret = call_lua_function(L, "isHitBreakpoint", 1, standardPath, curPath, current_line);
        if (lua_ret != 0) {
            // 调用出错时，按命中处理
            return 1;
        }

        int realHit = lua_toboolean(L, -1);
        return realHit;
    }
    else {
        // 兼容旧版本
        // 条件断点
        if (const_iter2->second.type == CONDITION_BREAKPOINT) {
            std::string condition = const_iter2->second.info;
            int lua_ret = call_lua_function(L, "IsMeetCondition", 1, condition.c_str());
            if (lua_ret != 0) {
                return 0;
            }
            // if (!lua_isboolean(L, -1)) {
            //     print_to_vscode(L, "[Debug Lib Error] debug_ishit_bk process condition expression result error!", 2);
            //     return 0;
            // }
            int is_meet_condition = lua_toboolean(L, -1);
            lua_pop(L, 1);
            return is_meet_condition;
        }

        // 记录点
        if (const_iter2->second.type == LOG_POINT) {
            std::string log_message = "[log point output]: ";
            log_message.append(const_iter2->second.info);
            print_to_vscode(L, log_message.c_str(), 1);
            return 0;
        }
        return 1;
    }
}

//判断字符串是否匹配[string "
int isCodeSection(char* str) {
    if (strlen(str) > 9) {
        if (str[0] == '[' && str[7] == ' ' && str[8] == '"') {
            return 1;
        }
    }
    return 0;
}

//断点命中判断 retuen : is_hit
// repeated: the stopped line reported again after a call (stop_line_repeated), not a new hit
int breakpoint_process(lua_State* L, lua_Debug* ar, int repeated) {
    int is_hit = 0;
    if (ar->event == LINE) {
        if (!repeated) {
            is_hit = debug_ishit_bk(L, ar->source, ar->currentline);
        }
        // 同名文件可能会命中假断点 folder1/a.lua 和 folder2/a.lua 截取文件名都是 a.lua, 可能导致命中混淆
        if (is_hit && lua_debugger_ver >= 30160) {
            // luapanda.lua >= 3.1.6 版本才会调用
            is_hit = checkRealHitBreakpoint(L, ar->source, ar->currentline);
        }

        if (is_hit == 1 || BPhit) {
            print_to_vscode(L, "[C Module] Breakpoint hit!");
            int record_cur_run_state = cur_run_state;
            int record_stop_stack_depth = stop_stack_depth;
            lua_State* record_stop_thread = stop_thread;
            int record_stop_line = stop_line;
            const char* record_stop_source = stop_source;
            int record_stop_def_line = stop_def_line;
            int record_stop_line_called = stop_line_called;
            const void* record_stop_ending_func = stop_ending_func;
            int record_stop_frame_returned = stop_frame_returned;
            int record_stop_tail_depth = stop_tail_depth;
            // record_stop moves the registry anchor (STOP_THREAD_KEY) to this thread. Keep the old one
            // on the stack (whatever call_lua_function leaves above it) to put back if the hit is
            // rejected: it keeps a stepped thread alive while the step waits, and stop_thread_state
            // reads that thread's status through it.
            lua_getfield(L, LUA_REGISTRYINDEX, STOP_THREAD_KEY);
            int record_anchor = lua_gettop(L);
            record_stop(L);
            sync_runstate_toLua(L, HIT_BREAKPOINT);
            bp_twice_check_res = 1;
            //c层掌握 STEPOVER 计数器，状态机放在lua层，c主要去读（毕竟C作为lua的扩展）
            //通知lua层,lua层阻塞，发消息
            if (BPhit) {
                BPhit = 0;
                // a stop like a breakpoint's: debug_hook_c then skips step_process for this line,
                // which would take a step command given at this stop as done on the same line
                is_hit = 1;
                call_lua_function(L, "SendMsgWithStack", 0, "stopOnCodeBreakpoint");
            }
            else {
                call_lua_function(L, "SendMsgWithStack", 0, "stopOnBreakpoint");
                if (bp_twice_check_res == 0) {
                    is_hit = 0;
                    stop_stack_depth = record_stop_stack_depth;
                    stop_thread = record_stop_thread;
                    stop_line = record_stop_line;
                    stop_source = record_stop_source;
                    stop_def_line = record_stop_def_line;
                    stop_line_called = record_stop_line_called;
                    stop_ending_func = record_stop_ending_func;
                    stop_frame_returned = record_stop_frame_returned;
                    stop_tail_depth = record_stop_tail_depth;
                    lua_pushvalue(L, record_anchor);
                    lua_setfield(L, LUA_REGISTRYINDEX, STOP_THREAD_KEY);
                    sync_runstate_toLua(L, record_cur_run_state);
                }
            }
            lua_remove(L, record_anchor);
        }
    }
    return is_hit;
}

//单步处理
// Step over stops at the next line at the stop's stack depth or above (not a repeat of the stopped
// line after a call: stop_line), step out at the next line
// above it (stop_stack_depth), step in at the next line anywhere. A depth, not a CALL/RETURN
// counter: LuaJIT reports no return for a frame that ends in a tail call. Step over / step out
// only look at the thread they started in: lines of other coroutines (one the stepped code
// resumes, or another resumed meanwhile) neither stop nor end the step. A step past a yield
// continues until that coroutine runs again (like a step over an await) or a breakpoint hits.
// When the stepped thread's bottom function returns (a coroutine ends, or the main thread
// returns to the engine), or the stepped coroutine dies with an error or returns unreported
// (stop_thread_state), nothing more can come from
// that thread: the step then stops at the next line of any thread, normally in the resumer.
// A tail call from the stopped frame continues the step in its caller (stop_thread_call).
// repeated: the stopped line reported again after a call (stop_line_repeated): step over and step
// in don't stop on it.
void step_process(lua_State* L, lua_Debug* ar, int repeated) {
    if ((cur_run_state == STEPOVER || cur_run_state == STEPOUT) && ar->event == RETURN
        && L == stop_thread && !lua_stack_has_level(L, 1)) {
        release_stop_thread(L);
        return;
    }
    if (ar->event == CALL) {
        stop_thread_call(L, ar, 1);
    }
    // a Lua tail callee returns at the depth the step over was moved from: see stop_tail_depth
    if (ar->event == RETURN && L == stop_thread && stop_tail_depth > 0
        && !lua_stack_has_level(L, stop_tail_depth)) {
        stop_stack_depth = stop_tail_depth;
        stop_tail_depth = 0;
    }
    // a function returns at the stop's depth: see stop_frame_returned
    if (ar->event == RETURN && L == stop_thread && stop_stack_depth > 0
        && !lua_stack_has_level(L, stop_stack_depth)) {
        stop_frame_returned = 1;
        stop_source = nullptr;
        stop_line_called = 0;
    }
    if (ar->event != LINE) {
        return;
    }
    if ((cur_run_state == STEPOVER || cur_run_state == STEPOUT) && stop_ending_func != nullptr) {
        // The stepped thread's bottom function tail-called a C function. A line of that thread
        // with the C function still at the bottom of its stack is one of its callbacks (table.sort's
        // comparator): skip it. So is a line of another thread while the stepped thread is still in
        // that call ("return coroutine.resume(co)", or a luabind method whose engine callbacks run
        // on the main lua_State) or suspended in it ("return coroutine.yield()": the step waits for
        // the next resume, as past an ordinary yield below). Anything else means the C function
        // returned.
        if (L == stop_thread) {
            lua_Debug bottom;
            if (lua_getstack(L, lua_stack_depth(L) - 1, &bottom) && lua_getinfo(L, "f", &bottom)) {
                const void* func = lua_topointer(L, -1);
                lua_pop(L, 1);
                if (func == stop_ending_func) {
                    return;
                }
            }
        }
        else if (stop_thread_state(L) != STOP_THREAD_DONE) {
            return;
        }
        release_stop_thread(L);
    }
    if ((cur_run_state == STEPOVER || cur_run_state == STEPOUT) && stop_thread != nullptr
        && L != stop_thread) {
        if (stop_thread_state(L) != STOP_THREAD_DONE) {
            return;
        }
        // the stepped coroutine died with an error, or returned unreported: stop here, as when it
        // ends
        release_stop_thread(L);
    }
    if (cur_run_state == STEPOVER) {
        // depth <= stop_stack_depth: there is no frame at level stop_stack_depth
        if (stop_thread == nullptr || !lua_stack_has_level(L, stop_stack_depth)) {
            if (repeated) {
                return;
            }
            record_stop(L);
            sync_runstate_toLua(L, STEPOVER_STOP);
            call_lua_function(L, "SendMsgWithStack", 0, "stopOnStep");
        }
    }
    else if (cur_run_state == STEPIN) {
        if (repeated) {
            return;
        }
        record_stop(L);
        sync_runstate_toLua(L, STEPIN_STOP);
        call_lua_function(L, "SendMsgWithStack", 0, "stopOnStepIn");
    }
    else if (cur_run_state == STEPOUT) {
        // depth < stop_stack_depth: there is no frame at level stop_stack_depth - 1 (never true
        // at depth 0, where level -1 doesn't exist either)
        if (stop_thread == nullptr
            || (stop_stack_depth > 0 && !lua_stack_has_level(L, stop_stack_depth - 1))) {
            record_stop(L);
            sync_runstate_toLua(L, STEPOUT_STOP);
            call_lua_function(L, "SendMsgWithStack", 0, "stopOnStepOut");
        }
    }
}

// 无需reconnect返回1 ，需要重连时返回0
int hook_process_reconnect(lua_State* L) {
    time_t currentSecs = time(static_cast<time_t*>(nullptr));
    if (cur_hook_state == DISCONNECT_HOOK) {
        if (currentSecs - recvMsgSeconds > 1) {
            call_lua_function(L, "reConnect", 0);
            recvMsgSeconds = currentSecs;
        }
        return 0;
    }
    return 1;
}

void litehook_recv_message(lua_State* L) {
    time_t currentSecs = time(static_cast<time_t*>(nullptr));
    //2.定时接收消息 -- 这里的状态不只是run
    if (cur_hook_state == LITE_HOOK && currentSecs - recvMsgSeconds > 1) {
        call_lua_function(L, "debugger_wait_msg", 0);
        recvMsgSeconds = currentSecs;
    }
}

void hook_process_recv_message(lua_State* L) {
    time_t currentSecs = time(static_cast<time_t*>(nullptr));
    if ((cur_run_state == RUN ||
        cur_run_state == STEPOVER ||
        cur_run_state == STEPIN ||
        cur_run_state == STEPOUT)
        && currentSecs - recvMsgSeconds > 1) {
        call_lua_function(L, "debugger_wait_msg", 0);
        recvMsgSeconds = currentSecs;
    }
}

int hook_process_cfunction(lua_State* L, lua_Debug* ar) {
    if (!(strcmp(ar->what, "C"))) {
        return 0;
    }
    if (ar->currentline < 0) {
        // Lua 5.1 tail returns have no line. So does every CALL event of a Lua function under
        // LuaJIT, which runs the call hook before the callee has a PC: keep those, or MID_HOOK
        // never switches to ALL_HOOK when entering a function with breakpoints.
        if (ar->event != CALL) {
            return 0;
        }
    }
    return 1;
}

int hook_process_code_section(lua_State* L, lua_Debug* ar) {
    //测试[string ...]形式的路径
    int isCodeSec = isCodeSection(ar->short_src);
    if (isCodeSec == 1) {
        //short_src是[string ]开头
        if (strchr(ar->source, '\n') || strchr(ar->source, ';') || strchr(ar->source, '=')) {
            print_to_vscode(L, "hook jump Code String");
            return 0;
        }
    }
    return 1;
}

//检查函数中是否有断点。int check_has_breakpoint  0:全局无断点  , 1:全局有断点但本文件中无断点 , 2:本文件中有断点 , 3:函数中有断点
int checkHasBreakpoint(lua_State* L, const char* src1, int current_line, int sline, int eline) {
    debug_auto_stack tt(L);

    const char* src = getPath(L, src1);
    if (!strcmp(src, "")) {
        // 路径完全一致
        return ALL_HOOK;
    }

    if (all_breakpoint_map.empty() == true) {
        // 全局没有断点
        return LITE_HOOK;
    }

    std::map<std::string, std::map<int, breakpoint>>::iterator iter1;
    for (iter1 = all_breakpoint_map.begin(); iter1 != all_breakpoint_map.end(); ++iter1) {
        if (iter1->first == std::string(src)) {
            // compare()
            return ALL_HOOK;
        }
    }

    //文件没有断点,MIDHOOK
    return MID_HOOK;
}

void check_hook_state(lua_State* L, const char* source, int current_line, int def_line, int last_line, int event) {
    if (source == nullptr) {
        return;
    }
    if (cur_run_state == RUN && cur_hook_state != DISCONNECT_HOOK) {
        int stats = checkHasBreakpoint(L, source, current_line, def_line, last_line);
        // from a hook event (event != -1): keep LINE events in direct callees of a function with
        // breakpoints (see caller_has_breakpoint)
        if (stats == MID_HOOK && event != -1 && caller_has_breakpoint(L)) {
            stats = ALL_HOOK;
        }
        if (stats == LITE_HOOK) {
            sethookstate(L, LITE_HOOK);
        }
        else if (stats == MID_HOOK) {
            sethookstate(L, MID_HOOK);
        }
        else if (stats == ALL_HOOK) {
            sethookstate(L, ALL_HOOK);
        }

        if ((event == RETURN || event == TAILRET) && cur_hook_state == MID_HOOK) {
            sethookstate(L, ALL_HOOK);
        }
    }
}

//这个函数要获取的消息  当前状态，断点列表
void debug_hook_c(lua_State* L, lua_Debug* ar) {
    debug_auto_stack _tt(L);
    if (!hook_process_reconnect(L)) return;
    if (cur_hook_state == LITE_HOOK) {
        litehook_recv_message(L);
        return;
    }

    hook_process_recv_message(L);

    if (lua_getinfo(L, "Slf", ar) != 0) {
        //if in c function , return
        if (!hook_process_cfunction(L, ar)) {
            // A C function called by "return f()" replaces its caller's frame and returns to the
            // caller's caller unreported (see caller_has_breakpoint). If that function has
            // breakpoints, it is the C function's caller now: turn its line events on before it
            // gets control back in MID_HOOK.
            if (ar->event == CALL && !strcmp(ar->what, "C") && cur_run_state == RUN
                && cur_hook_state == MID_HOOK && caller_has_breakpoint(L)) {
                sethookstate(L, ALL_HOOK);
            }
            // a C function called in the stopped thread (a metamethod, too): see stop_thread_call
            if (ar->event == CALL) {
                stop_thread_call(L, ar, 0);
            }
            // The same with the stepped thread's bottom function: there is no RETURN event for it,
            // and the thread is done when the C function returns (or yields), which isn't reported
            // either. Releasing the step here would stop it in the C function's callbacks (the
            // comparator of "return table.sort(t, cmp)"): remember the C function instead, and
            // release the step when a line runs without it below (step_process).
            if (ar->event == CALL && !strcmp(ar->what, "C")
                && (cur_run_state == STEPOVER || cur_run_state == STEPOUT) && L == stop_thread
                && stop_ending_func == nullptr && !lua_stack_has_level(L, 1)
                && lua_getinfo(L, "f", ar)) {
                stop_ending_func = lua_topointer(L, -1);
                lua_pop(L, 1);
                stop_stack_depth = 0;
                stop_source = nullptr;
                stop_line_called = 0;
            }
            return;
        }
        //if in debugger , return	
        size_t source_len = strlen(ar->source);
        // (an empty path never matches: before the paths are synced, both are empty)
        if (debug_file_path.size() == source_len && source_len != 0) {
            if (!memcmp(debug_file_path.data(), ar->source, source_len))	return;
        }
        if (tools_file_path.size() == source_len && source_len != 0) {
            if (!memcmp(tools_file_path.data(), ar->source, source_len))	return;
        }
        //slua "temp buffer"
        if (11 == source_len) {
            if (!strcmp("temp buffer", ar->source))	return;
        }
        //xlua "chunk"
        if (5 == source_len) {
            if (!strcmp("chunk", ar->source))	return;
        }

        //code section
        if (!hook_process_code_section(L, ar)) return;

        //output debug info
        if (logLevel == 0) {
            snprintf(hookLog, sizeof(hookLog), "[hook state] event:%d | source: %s | short_src: %s | line:%d | defined:%d | laseDefined:%d | currentState:%d | currentHookState:%d \n", ar->event, ar->source, ar->short_src, ar->currentline, ar->linedefined, ar->lastlinedefined, cur_run_state, cur_hook_state);
            print_to_vscode(L, hookLog);
        }

        //hook_state
        last_source = ar->source;
        last_source_copy.assign(ar->source, source_len);   // reuses its buffer (allocates only for a longer name)
        has_last_source = 1;
        ar_def_line = ar->linedefined;
        ar_lastdef_line = ar->lastlinedefined;
        ar_current_line = ar->currentline;

        // before breakpoint_process: it resets the repeat window
        int repeated = ar->event == LINE ? stop_line_repeated(L, ar) : 0;
        int is_hit = breakpoint_process(L, ar, repeated);  //断点命中标记位 //line + 预判

        //STOP_ON_ENTRY
        int stop_on_entry = 0;
        if (cur_run_state == STOP_ON_ENTRY && is_hit != 1) {
            //STOP_ON_ENTRY
            if (ar->event == LINE) {
                //命中
                stop_on_entry = 1;
                record_stop(L);
                call_lua_function(L, "SendMsgWithStack", 0, "stopOnEntry");
            }
        }
        if (is_hit == 1 || stop_on_entry == 1) {
            return;
        }
        step_process(L, ar, repeated);
        check_hook_state(L, last_source, ar_current_line, ar_def_line, ar_lastdef_line, ar->event);
    }
}

//结束hook
extern "C" int endHook(lua_State * L)
{
    cur_hook_state = DISCONNECT_HOOK;
    lua_sethook(L, nullptr, 0, 0);
    all_breakpoint_map.clear();
    clear_caller_breakpoint_cache();
    clear_stop_state(L);
    return 0;
}

static luaL_Reg libpdebug[] = {
    { "sync_breakpoints", sync_breakpoints },     //lua同步断点给c，同步发生在新增、删除断点，连接开始时
    { "lua_set_hookstate", lua_set_hookstate },   //lua设置hook状态。lua中发生状态切换时，同步到C
    { "lua_set_runstate", lua_set_runstate },     //同步运行状态
    { "sync_debugger_path", sync_debugger_path }, //同步debugger文件路径
    { "sync_tools_path", sync_tools_path }, //同步debugger文件路径
    { "sync_config", sync_config },               //同步日志等级
    { "sync_cwd", sync_cwd },                     //同步cwd
    { "sync_file_ext", sync_file_ext },           //同步文件后缀
    { "sync_getLibVersion", sync_getLibVersion },   //hook version
    { "sync_bp_hit", sync_bp_hit },                 //set BP lua向C同步状态
    { "sync_tempfile_path", sync_tempfile_path },   //sync_tempfile_path
    { "endHook", endHook },                       //结束hook，停止调试
    { "get_libhook_state", get_libhook_state },
    { "get_last_source", get_last_source },
    { "clear_pathcache", clear_pathcache },
    { "set_bp_twice_check_res", set_bp_twice_check_res },
    { "sync_lua_debugger_ver", sync_lua_debugger_ver },
    { nullptr, nullptr }
};

#ifdef USE_SOURCE_CODE
// Back to the state of a fresh process. The engine calls pdebug_init for every new Lua state, and
// closes the old one without endHook (CScriptStorage::reinit): its stop state, breakpoints, caches
// and synced paths would otherwise carry over into the new state, whose LuaPanda.lua syncs
// everything again when it connects. The new state's registry has no stop anchor yet, so only the
// C side is reset (not clear_stop_state, which writes the registry).
static void reset_hook_globals() {
    cur_run_state = DISCONNECT;
    cur_hook_state = DISCONNECT_HOOK;
    logLevel = 1;
    pathCaseSensitivity = 1;
    BPhit = 0;
    stop_stack_depth = 0;
    stop_thread = nullptr;
    stop_line = 0;
    stop_source = nullptr;
    stop_def_line = 0;
    stop_line_called = 0;
    stop_ending_func = nullptr;
    stop_frame_returned = 0;
    stop_tail_depth = 0;
    debug_file_path.clear();
    tools_file_path.clear();
    config_ext[0] = '\0';
    config_cwd.clear();
    config_tempfile_path.clear();
    recvMsgSeconds = 0;
    last_source = nullptr;
    last_source_copy.clear();
    has_last_source = 0;
    ar_current_line = 0;
    ar_def_line = 0;
    ar_lastdef_line = 0;
    bp_twice_check_res = 1;
    lua_debugger_ver = 0;
    getinfo_to_format_cache.clear();
    clear_caller_breakpoint_cache();
    all_breakpoint_map.clear();
}

extern "C" void pdebug_init(lua_State * L) {
    reset_hook_globals();
    debug_auto_stack _tt(L);
    //把libhook压入_G，里面方法填上
    lua_newtable(L);
    for (size_t i = 0; i < sizeof(libpdebug) / sizeof(luaL_Reg); i++) {
        if (libpdebug[i].name == nullptr) {
            break;
        }
        lua_pushcfunction(L, libpdebug[i].func);
        lua_setfield(L, -2, libpdebug[i].name);
    }
    lua_setglobal(L, "luapanda_chook");
}
#else // !USE_SOURCE_CODE

#ifdef _WIN32
#define DEBUG_API extern "C" __declspec(dllexport)
#else
#define DEBUG_API extern "C"
#endif

DEBUG_API int luaopen_libpdebug(lua_State* L)
{
#ifdef _WIN32
    load(L);
#endif

#ifdef _WIN32

#if LUA_VERSION_NUM == 501
    // 在windows平台编译时，luaL_register等是函数指针，运行时查找。
    if (luaL_register != nullptr) {
        luaL_register(L, "libpdebug", libpdebug);
    }
#elif LUA_VERSION_NUM > 501
    if (lua_createtable != nullptr && luaL_setfuncs != nullptr) {
        lua_newtable(L);
        luaL_setfuncs(L, libpdebug, 0);
    }
#endif // LUA_VERSION_NUM

#else // !defined(_WIN32))

#if LUA_VERSION_NUM == 501
    // 在macOS编译时，luaL_register等是函数，定义在lua.h中。
    luaL_register(L, "libpdebug", libpdebug);
#elif LUA_VERSION_NUM > 501
    lua_newtable(L);
    luaL_setfuncs(L, libpdebug, 0);
#endif // LUA_VERSION_NUM

#endif // ifdef _WIN32

    return 1;
}

#endif // USE_SOURCE_CODE

//WIN32下函数处理方法
#if !defined(USE_SOURCE_CODE) && defined(_WIN32)
//slua-ue template function
#if LUA_VERSION_NUM > 501
template<typename T, typename RET>
RET callLuaFunction(lua_State* L) {
    return getInter()->T(L);
}

template<typename T, T>
struct Invoker;

template<typename T, typename RET, typename... ARGS, RET(T::* F)(ARGS...)>
struct Invoker<RET(T::*)(ARGS...), F> {

    static RET invoke(const ARGS&... args) {
        return (getInter()->*F)(args...);
    }

};

template<typename T, typename... ARGS, void(T::* F)(ARGS...)>
struct Invoker<void(T::*)(ARGS...), F> {

    static void invoke(const ARGS&... args) {
        return (getInter()->*F)(args...);
    }

};

template<typename T, T t>
struct LuaCppBinding;

template<typename T, typename RET, typename... ARGS, RET(T::* F)(ARGS...)>
struct LuaCppBinding<RET(T::*)(ARGS...), F> {
    static RET luaCFunction(ARGS... args) {
        return Invoker<decltype(F), F>::invoke(args...);
    }
};

template<typename T, typename... ARGS, void(T::* F)(ARGS...)>
struct LuaCppBinding<void(T::*)(ARGS...), F> {

    static void luaCFunction(ARGS... args) {
        return Invoker<decltype(F), F>::invoke(args...);
    }
};
#endif // LUA_VERSION_NUM > 501

void Slua_UE_find_function()
{		//slua - ue Lua 5.3
#if LUA_VERSION_NUM > 501
#define SLUABINDING(f) LuaCppBinding<decltype(f), f>::luaCFunction;
    lua_version = SLUABINDING(&slua::LuaInterface::lua_version);
    lua_pushstring = SLUABINDING(&slua::LuaInterface::lua_pushstring);
    lua_gettop = (luaDLL_gettop)SLUABINDING(&slua::LuaInterface::lua_gettop);
    lua_settop = (luaDLL_settop)SLUABINDING(&slua::LuaInterface::lua_settop);
    lua_pcallk = SLUABINDING(&slua::LuaInterface::lua_pcallk);
    lua_pushnumber = (luaDLL_pushnumber)SLUABINDING(&slua::LuaInterface::lua_pushnumber);
    luaL_checklstring = SLUABINDING(&slua::LuaInterface::luaL_checklstring);
    lua_tolstring = (luaDLL_tolstring)SLUABINDING(&slua::LuaInterface::lua_tolstring);
    lua_type = (luaDLL_type)SLUABINDING(&slua::LuaInterface::lua_type);
    lua_tointegerx = (luaDLL_tointegerx)SLUABINDING(&slua::LuaInterface::lua_tointegerx);
    lua_pushnil = (luaDLL_pushnil)SLUABINDING(&slua::LuaInterface::lua_pushnil);
    lua_getfield = (luaDLL_getfield)SLUABINDING(&slua::LuaInterface::lua_getfield);
    lua_next = (luaDLL_next)SLUABINDING(&slua::LuaInterface::lua_next);
    lua_getinfo = (luaDLL_getinfo)SLUABINDING(&slua::LuaInterface::lua_getinfo);
    lua_sethook = (luaDLL_sethook)SLUABINDING(&slua::LuaInterface::lua_sethook);
    luaL_checknumber = SLUABINDING(&slua::LuaInterface::luaL_checknumber);
    lua_createtable = (luaDLL_createtable)SLUABINDING(&slua::LuaInterface::lua_createtable);
    luaL_setfuncs = SLUABINDING(&slua::LuaInterface::luaL_setfuncs);
    lua_getglobal = SLUABINDING(&slua::LuaInterface::lua_getglobal);
    lua_toboolean = (luaDLL_toboolean)SLUABINDING(&slua::LuaInterface::lua_toboolean);
#endif
}

void general_find_function() {
    //slua, xlua
#if LUA_VERSION_NUM == 501
    luaL_register = (luaLDLL_register)GetProcAddress(hInstLibrary, "luaL_register");//501
    lua_pcall = (luaDLL_pcall)GetProcAddress(hInstLibrary, "lua_pcall");//501
    lua_tointeger = (luaDLL_tointeger)GetProcAddress(hInstLibrary, "lua_tointeger");//501
#endif
    luaL_checkinteger = (luaDLL_checkinteger)GetProcAddress(hInstLibrary, "luaL_checkinteger");
    lua_version = (luaDLL_version)GetProcAddress(hInstLibrary, "lua_version");
    lua_pushstring = (luaDLL_pushstring)GetProcAddress(hInstLibrary, "lua_pushstring");
    lua_gettop = (luaDLL_gettop)GetProcAddress(hInstLibrary, "lua_gettop");
    lua_settop = (luaDLL_settop)GetProcAddress(hInstLibrary, "lua_settop");
    lua_pushnumber = (luaDLL_pushnumber)GetProcAddress(hInstLibrary, "lua_pushnumber");
    luaL_checklstring = (luaDLL_checklstring)GetProcAddress(hInstLibrary, "luaL_checklstring");
    lua_tolstring = (luaDLL_tolstring)GetProcAddress(hInstLibrary, "lua_tolstring");
    lua_type = (luaDLL_type)GetProcAddress(hInstLibrary, "lua_type");
    lua_pushnil = (luaDLL_pushnil)GetProcAddress(hInstLibrary, "lua_pushnil");
    lua_getfield = (luaDLL_getfield)GetProcAddress(hInstLibrary, "lua_getfield");
    lua_next = (luaDLL_next)GetProcAddress(hInstLibrary, "lua_next");
    lua_getinfo = (luaDLL_getinfo)GetProcAddress(hInstLibrary, "lua_getinfo");
    lua_sethook = (luaDLL_sethook)GetProcAddress(hInstLibrary, "lua_sethook");
    luaL_checknumber = (luaDLL_checknumber)GetProcAddress(hInstLibrary, "luaL_checknumber");
    lua_pushinteger = (luaDLL_pushinteger)GetProcAddress(hInstLibrary, "lua_pushinteger");
    lua_toboolean = (luaDLL_toboolean)GetProcAddress(hInstLibrary, "lua_toboolean");
    //5.3
#if LUA_VERSION_NUM > 501
    lua_pcallk = (luaDLL_pcallk)GetProcAddress(hInstLibrary, "lua_pcallk");
    lua_tointegerx = (luaDLL_tointegerx)GetProcAddress(hInstLibrary, "lua_tointegerx");
    lua_createtable = (luaDLL_createtable)GetProcAddress(hInstLibrary, "lua_createtable");
    luaL_setfuncs = (luaDLL_setfuncs)GetProcAddress(hInstLibrary, "luaL_setfuncs");
    lua_getglobal = (luaDLL_getglobal)GetProcAddress(hInstLibrary, "lua_getglobal");
#endif
}

void load(lua_State* L)
{

    HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, 0);
    if (INVALID_HANDLE_VALUE == hSnapshot)
    {
        //load fail
        return;
    }
    MODULEENTRY32 mi;
    mi.dwSize = sizeof(MODULEENTRY32);
    BOOL bRet = Module32First(hSnapshot, &mi);
    while (bRet)
    {
#if LUA_VERSION_NUM > 501
        // find slua-ue dll
        dll_GetLuaInterface interPtr = (dll_GetLuaInterface)GetProcAddress(mi.hModule, "GetLuaInterface");
        if (interPtr != nullptr) {
            hInstLibrary = mi.hModule;
            getInter = interPtr;
            Slua_UE_find_function();
            break;
        }
#endif
        // find general lua dll
        void* versionPtr = (luaDLL_sethook)GetProcAddress(mi.hModule, "lua_sethook");
        if (versionPtr != nullptr) {
            hInstLibrary = mi.hModule;
            general_find_function();
            break;
        }

        //travel next dll
        bRet = Module32Next(hSnapshot, &mi);
    }
}
#endif
