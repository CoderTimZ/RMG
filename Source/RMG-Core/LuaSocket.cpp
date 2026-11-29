/*
 * Rosalie's Mupen GUI - https://github.com/Rosalie241/RMG
 *  Copyright (C) 2020-2026 Rosalie Wanders <rosalie@mailbox.org>
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License version 3.
 *  You should have received a copy of the GNU General Public License
 *  along with this program. If not, see <https://www.gnu.org/licenses/>.
 */

// RMG's stand-in for LuaSocket's TCP part, for Lua scripts written for BizHawk
// (Archipelago ships LuaSocket's DLL for BizHawk's Lua; RMG doesn't load it).
// It behaves like LuaSocket where the scripts can tell: the same function names,
// return values and error strings ("timeout", "closed", "address already in use").
// One difference: when receive times out, LuaSocket hands back the bytes of a
// line it has so far as the third value and drops them, but this keeps them for
// the next receive (and gives "" instead), so a line that arrives in pieces isn't
// lost by a script that ignores the partial result, as Archipelago's do.

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif // _WIN32

#include "LuaSocket.hpp"

#include "lua.h"
#include "lauxlib.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <new>
#include <string>
#include <thread>

//
// Local Defines
//

#ifdef _WIN32
typedef SOCKET l_SocketHandle;
#define L_INVALID_SOCKET INVALID_SOCKET
#else
typedef int l_SocketHandle;
#define L_INVALID_SOCKET (-1)
#endif // _WIN32

#define L_TCP_METATABLE "RMG.tcp"

//
// Local Structures
//

struct l_Tcp
{
    l_SocketHandle Handle = L_INVALID_SOCKET;
    // seconds a call waits, below 0 for as long as it takes (LuaSocket's default)
    double Timeout = -1;
    // received bytes no receive has returned yet
    std::string Buffer;
    bool Destroyed = false;
};

//
// Local Functions
//

static int last_socket_error(void)
{
#ifdef _WIN32
    return WSAGetLastError();
#else
    return errno;
#endif // _WIN32
}

static bool is_would_block(int error)
{
#ifdef _WIN32
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS;
#else
    return error == EWOULDBLOCK || error == EAGAIN || error == EINPROGRESS;
#endif // _WIN32
}

// LuaSocket's messages for the errors scripts check for
static std::string socket_error_string(int error)
{
    switch (error)
    {
#ifdef _WIN32
    case WSAEADDRINUSE:
        return "address already in use";
    case WSAECONNREFUSED:
        return "connection refused";
    case WSAEISCONN:
        return "already connected";
    case WSAEACCES:
        return "permission denied";
    case WSAECONNABORTED:
    case WSAECONNRESET:
    case WSAENOTCONN:
        return "closed";
    case WSAETIMEDOUT:
        return "timeout";
    case WSAEADDRNOTAVAIL:
        return "address not available";
#else
    case EADDRINUSE:
        return "address already in use";
    case ECONNREFUSED:
        return "connection refused";
    case EISCONN:
        return "already connected";
    case EACCES:
        return "permission denied";
    case ECONNABORTED:
    case ECONNRESET:
    case ENOTCONN:
    case EPIPE:
        return "closed";
    case ETIMEDOUT:
        return "timeout";
    case EADDRNOTAVAIL:
        return "address not available";
#endif // _WIN32
    default:
        return "socket error " + std::to_string(error);
    }
}

static void close_handle(l_SocketHandle handle)
{
#ifdef _WIN32
    closesocket(handle);
#else
    close(handle);
#endif // _WIN32
}

static bool set_non_blocking(l_SocketHandle handle)
{
#ifdef _WIN32
    u_long mode = 1;
    return ioctlsocket(handle, FIONBIO, &mode) == 0;
#else
    int flags = fcntl(handle, F_GETFL, 0);
    return flags != -1 && fcntl(handle, F_SETFL, flags | O_NONBLOCK) == 0;
#endif // _WIN32
}

// waits until the socket can be read (or written), for timeout seconds or, below 0,
// as long as it takes: 1 when it can, 0 when the time ran out, -1 on an error
static int wait_socket(l_SocketHandle handle, bool write, double timeout)
{
    fd_set set;
    FD_ZERO(&set);
    FD_SET(handle, &set);

    timeval time = {};
    timeval* timePtr = nullptr;
    if (timeout >= 0)
    {
        time.tv_sec  = static_cast<long>(timeout);
        time.tv_usec = static_cast<long>((timeout - static_cast<double>(time.tv_sec)) * 1000000.0);
        timePtr = &time;
    }

    int ret = select(static_cast<int>(handle) + 1, write ? nullptr : &set, write ? &set : nullptr, nullptr, timePtr);
    return ret > 0 ? 1 : (ret == 0 ? 0 : -1);
}

// "localhost" is 127.0.0.1 (LuaSocket's tcp4), "*" any address
static bool resolve_address(const char* host, unsigned short port, sockaddr_in& address)
{
    std::memset(&address, 0, sizeof(address));
    address.sin_family = AF_INET;
    address.sin_port   = htons(port);

    if (std::strcmp(host, "*") == 0 || std::strcmp(host, "0.0.0.0") == 0)
    {
        address.sin_addr.s_addr = htonl(INADDR_ANY);
        return true;
    }
    if (std::strcmp(host, "localhost") == 0)
    {
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        return true;
    }
    if (inet_pton(AF_INET, host, &address.sin_addr) == 1)
    {
        return true;
    }

    addrinfo hints = {};
    hints.ai_family   = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* result  = nullptr;
    if (getaddrinfo(host, nullptr, &hints, &result) != 0 || result == nullptr)
    {
        return false;
    }
    address.sin_addr = reinterpret_cast<sockaddr_in*>(result->ai_addr)->sin_addr;
    freeaddrinfo(result);
    return true;
}

static double seconds_since(std::chrono::steady_clock::time_point start)
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

// the time left of timeout seconds since start (below 0: no limit)
static double time_left(double timeout, std::chrono::steady_clock::time_point start)
{
    return timeout < 0 ? -1 : std::max(0.0, timeout - seconds_since(start));
}

static int push_error(lua_State* L, const std::string& error)
{
    lua_pushnil(L);
    lua_pushstring(L, error.c_str());
    return 2;
}

static l_Tcp* new_tcp(lua_State* L, l_SocketHandle handle)
{
    void* memory = lua_newuserdatauv(L, sizeof(l_Tcp), 0);
    l_Tcp* tcp   = new (memory) l_Tcp();
    tcp->Handle  = handle;
    luaL_setmetatable(L, L_TCP_METATABLE);
    return tcp;
}

static l_Tcp* check_tcp(lua_State* L)
{
    return static_cast<l_Tcp*>(luaL_checkudata(L, 1, L_TCP_METATABLE));
}

//
// Socket Methods
//

static int tcp_bind(lua_State* L)
{
    l_Tcp* tcp       = check_tcp(L);
    const char* host = luaL_checkstring(L, 2);
    lua_Integer port = luaL_checkinteger(L, 3);
    sockaddr_in address;

    if (tcp->Handle == L_INVALID_SOCKET)
    {
        return push_error(L, "closed");
    }
    if (port < 0 || port > 65535 || !resolve_address(host, static_cast<unsigned short>(port), address))
    {
        return push_error(L, "host not found");
    }
    if (bind(tcp->Handle, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
    {
        return push_error(L, socket_error_string(last_socket_error()));
    }

    lua_pushinteger(L, 1);
    return 1;
}

static int tcp_listen(lua_State* L)
{
    l_Tcp* tcp          = check_tcp(L);
    lua_Integer backlog = luaL_optinteger(L, 2, 32);

    if (tcp->Handle == L_INVALID_SOCKET)
    {
        return push_error(L, "closed");
    }
    if (listen(tcp->Handle, static_cast<int>(backlog)) != 0)
    {
        return push_error(L, socket_error_string(last_socket_error()));
    }

    lua_pushinteger(L, 1);
    return 1;
}

static int tcp_accept(lua_State* L)
{
    l_Tcp* tcp = check_tcp(L);
    auto start = std::chrono::steady_clock::now();

    if (tcp->Handle == L_INVALID_SOCKET)
    {
        return push_error(L, "closed");
    }

    while (true)
    {
        l_SocketHandle client = accept(tcp->Handle, nullptr, nullptr);
        if (client != L_INVALID_SOCKET)
        {
            set_non_blocking(client);
            new_tcp(L, client);
            return 1;
        }

        int error = last_socket_error();
        if (!is_would_block(error))
        {
            return push_error(L, socket_error_string(error));
        }

        double left = time_left(tcp->Timeout, start);
        if (left == 0 || wait_socket(tcp->Handle, false, left) <= 0)
        {
            return push_error(L, "timeout");
        }
    }
}

static int tcp_connect(lua_State* L)
{
    l_Tcp* tcp       = check_tcp(L);
    const char* host = luaL_checkstring(L, 2);
    lua_Integer port = luaL_checkinteger(L, 3);
    sockaddr_in address;

    if (tcp->Handle == L_INVALID_SOCKET)
    {
        return push_error(L, "closed");
    }
    if (port < 0 || port > 65535 || !resolve_address(host, static_cast<unsigned short>(port), address))
    {
        return push_error(L, "host not found");
    }

    if (connect(tcp->Handle, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0)
    {
        int error = last_socket_error();
        if (!is_would_block(error))
        {
            return push_error(L, socket_error_string(error));
        }
        if (wait_socket(tcp->Handle, true, tcp->Timeout) <= 0)
        {
            return push_error(L, "timeout");
        }

        int socketError = 0;
        socklen_t length = sizeof(socketError);
        getsockopt(tcp->Handle, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&socketError), &length);
        if (socketError != 0)
        {
            return push_error(L, socket_error_string(socketError));
        }
    }

    lua_pushinteger(L, 1);
    return 1;
}

static int tcp_settimeout(lua_State* L)
{
    l_Tcp* tcp = check_tcp(L);
    tcp->Timeout = lua_isnoneornil(L, 2) ? -1 : luaL_checknumber(L, 2);
    if (tcp->Timeout < 0)
    {
        tcp->Timeout = -1;
    }
    lua_pushinteger(L, 1);
    return 1;
}

// receive([pattern [, prefix]]): "*l" (the default) a line without its LF (CRs left
// out), "*a" everything until the other side closes, or a number of bytes
static int tcp_receive(lua_State* L)
{
    l_Tcp* tcp  = check_tcp(L);
    bool line   = true;
    bool all    = false;
    size_t size = 0;
    std::string prefix = luaL_optstring(L, 3, "");
    auto start  = std::chrono::steady_clock::now();

    if (lua_type(L, 2) == LUA_TNUMBER)
    {
        line = false;
        size = static_cast<size_t>(std::max<lua_Integer>(0, luaL_checkinteger(L, 2)));
    }
    else if (!lua_isnoneornil(L, 2))
    {
        std::string pattern = luaL_checkstring(L, 2);
        if (pattern == "*a" || pattern == "a")
        {
            line = false;
            all  = true;
        }
        else if (pattern != "*l" && pattern != "l")
        {
            return luaL_argerror(L, 2, "invalid receive pattern");
        }
    }

    if (tcp->Handle == L_INVALID_SOCKET)
    {
        lua_pushnil(L);
        lua_pushstring(L, "closed");
        lua_pushstring(L, "");
        return 3;
    }

    while (true)
    {
        // what's already here
        if (line)
        {
            size_t end = tcp->Buffer.find('\n');
            if (end != std::string::npos)
            {
                std::string result = tcp->Buffer.substr(0, end);
                tcp->Buffer.erase(0, end + 1);
                result.erase(std::remove(result.begin(), result.end(), '\r'), result.end());
                result = prefix + result;
                lua_pushlstring(L, result.data(), result.size());
                return 1;
            }
        }
        else if (!all && tcp->Buffer.size() >= size)
        {
            std::string result = prefix + tcp->Buffer.substr(0, size);
            tcp->Buffer.erase(0, size);
            lua_pushlstring(L, result.data(), result.size());
            return 1;
        }

        char data[4096];
        int received = recv(tcp->Handle, data, sizeof(data), 0);
        if (received > 0)
        {
            tcp->Buffer.append(data, static_cast<size_t>(received));
            continue;
        }

        int error = (received == 0) ? 0 : last_socket_error();
        if (received < 0 && is_would_block(error))
        {
            double left = time_left(tcp->Timeout, start);
            if (left > 0 || left < 0)
            {
                int ready = wait_socket(tcp->Handle, false, left);
                if (ready > 0)
                {
                    continue;
                }
            }

            // the bytes so far wait for the next receive (see the top of this file)
            lua_pushnil(L);
            lua_pushstring(L, "timeout");
            lua_pushstring(L, "");
            return 3;
        }

        // the other side closed (or the connection broke): what came is the result
        std::string rest = prefix + tcp->Buffer;
        tcp->Buffer.clear();
        if (all && (received == 0))
        {
            lua_pushlstring(L, rest.data(), rest.size());
            return 1;
        }

        lua_pushnil(L);
        lua_pushstring(L, received == 0 ? "closed" : socket_error_string(error).c_str());
        lua_pushlstring(L, rest.data(), rest.size());
        return 3;
    }
}

// send(data [, i [, j]]): the index of the last byte sent
static int tcp_send(lua_State* L)
{
    l_Tcp* tcp       = check_tcp(L);
    size_t length    = 0;
    const char* data = luaL_checklstring(L, 2, &length);
    lua_Integer i    = luaL_optinteger(L, 3, 1);
    lua_Integer j    = luaL_optinteger(L, 4, -1);
    auto start       = std::chrono::steady_clock::now();

    // Lua's string.sub positions
    if (i < 0) i = std::max<lua_Integer>(1, static_cast<lua_Integer>(length) + i + 1);
    if (i < 1) i = 1;
    if (j < 0) j = static_cast<lua_Integer>(length) + j + 1;
    if (j > static_cast<lua_Integer>(length)) j = static_cast<lua_Integer>(length);

    size_t sent  = static_cast<size_t>(i - 1);
    size_t until = (j < i) ? sent : static_cast<size_t>(j);

    if (tcp->Handle == L_INVALID_SOCKET)
    {
        lua_pushnil(L);
        lua_pushstring(L, "closed");
        lua_pushinteger(L, static_cast<lua_Integer>(sent));
        return 3;
    }

    // a script sends a reply after a receive with a timeout of 0, so this waits a
    // little for room to send even then, instead of cutting the reply short
    double timeout = tcp->Timeout < 0 ? -1 : std::max(tcp->Timeout, 2.0);

    while (sent < until)
    {
#ifdef _WIN32
        int ret = ::send(tcp->Handle, data + sent, static_cast<int>(until - sent), 0);
#else
        int ret = static_cast<int>(::send(tcp->Handle, data + sent, until - sent, MSG_NOSIGNAL));
#endif // _WIN32
        if (ret > 0)
        {
            sent += static_cast<size_t>(ret);
            continue;
        }

        int error = last_socket_error();
        if (ret < 0 && is_would_block(error))
        {
            double left = time_left(timeout, start);
            if (left != 0 && wait_socket(tcp->Handle, true, left) > 0)
            {
                continue;
            }
            lua_pushnil(L);
            lua_pushstring(L, "timeout");
            lua_pushinteger(L, static_cast<lua_Integer>(sent));
            return 3;
        }

        lua_pushnil(L);
        lua_pushstring(L, socket_error_string(error).c_str());
        lua_pushinteger(L, static_cast<lua_Integer>(sent));
        return 3;
    }

    lua_pushinteger(L, static_cast<lua_Integer>(sent));
    return 1;
}

static int tcp_close(lua_State* L)
{
    l_Tcp* tcp = check_tcp(L);
    if (tcp->Handle != L_INVALID_SOCKET)
    {
        close_handle(tcp->Handle);
        tcp->Handle = L_INVALID_SOCKET;
    }
    tcp->Buffer.clear();
    lua_pushinteger(L, 1);
    return 1;
}

static int tcp_gc(lua_State* L)
{
    l_Tcp* tcp = static_cast<l_Tcp*>(luaL_checkudata(L, 1, L_TCP_METATABLE));
    if (tcp->Destroyed)
    {
        return 0;
    }
    if (tcp->Handle != L_INVALID_SOCKET)
    {
        close_handle(tcp->Handle);
        tcp->Handle = L_INVALID_SOCKET;
    }
    // (an empty string holds no memory of its own, so nothing else needs destroying)
    std::string().swap(tcp->Buffer);
    tcp->Destroyed = true;
    return 0;
}

static int push_address(lua_State* L, const sockaddr_in& address)
{
    char ip[INET_ADDRSTRLEN] = {0};
    inet_ntop(AF_INET, &address.sin_addr, ip, sizeof(ip));
    lua_pushstring(L, ip);
    lua_pushinteger(L, ntohs(address.sin_port));
    lua_pushstring(L, "inet");
    return 3;
}

static int tcp_getsockname(lua_State* L)
{
    l_Tcp* tcp = check_tcp(L);
    sockaddr_in address = {};
    socklen_t length = sizeof(address);
    if (tcp->Handle == L_INVALID_SOCKET ||
        getsockname(tcp->Handle, reinterpret_cast<sockaddr*>(&address), &length) != 0)
    {
        return push_error(L, "closed");
    }
    return push_address(L, address);
}

static int tcp_getpeername(lua_State* L)
{
    l_Tcp* tcp = check_tcp(L);
    sockaddr_in address = {};
    socklen_t length = sizeof(address);
    if (tcp->Handle == L_INVALID_SOCKET ||
        getpeername(tcp->Handle, reinterpret_cast<sockaddr*>(&address), &length) != 0)
    {
        return push_error(L, "closed");
    }
    return push_address(L, address);
}

static int tcp_setoption(lua_State* L)
{
    l_Tcp* tcp         = check_tcp(L);
    std::string option = luaL_checkstring(L, 2);
    int value          = lua_toboolean(L, 3) ? 1 : 0;

    if (tcp->Handle == L_INVALID_SOCKET)
    {
        return push_error(L, "closed");
    }

    if (option == "tcp-nodelay")
    {
        setsockopt(tcp->Handle, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&value), sizeof(value));
    }
    else if (option == "keepalive")
    {
        setsockopt(tcp->Handle, SOL_SOCKET, SO_KEEPALIVE, reinterpret_cast<const char*>(&value), sizeof(value));
    }
    else if (option == "reuseaddr")
    {
#ifndef _WIN32
        // (on Windows SO_REUSEADDR lets another program bind the same port
        // while this one listens on it, so it's left out there)
        setsockopt(tcp->Handle, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&value), sizeof(value));
#endif // _WIN32
    }

    lua_pushinteger(L, 1);
    return 1;
}

static int tcp_shutdown(lua_State* L)
{
    l_Tcp* tcp = check_tcp(L);
    if (tcp->Handle != L_INVALID_SOCKET)
    {
#ifdef _WIN32
        shutdown(tcp->Handle, SD_BOTH);
#else
        shutdown(tcp->Handle, SHUT_RDWR);
#endif // _WIN32
    }
    lua_pushinteger(L, 1);
    return 1;
}

static int tcp_dirty(lua_State* L)
{
    lua_pushboolean(L, !check_tcp(L)->Buffer.empty());
    return 1;
}

static int tcp_getfd(lua_State* L)
{
    l_Tcp* tcp = check_tcp(L);
    lua_pushinteger(L, tcp->Handle == L_INVALID_SOCKET ? -1 : static_cast<lua_Integer>(tcp->Handle));
    return 1;
}

static int tcp_tostring(lua_State* L)
{
    lua_pushfstring(L, "tcp{RMG}: %p", lua_touserdata(L, 1));
    return 1;
}

//
// Module Functions
//

static int socket_tcp(lua_State* L)
{
    l_SocketHandle handle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (handle == L_INVALID_SOCKET)
    {
        return push_error(L, socket_error_string(last_socket_error()));
    }
    set_non_blocking(handle);
    new_tcp(L, handle);
    return 1;
}

static int socket_gettime(lua_State* L)
{
    auto now = std::chrono::system_clock::now().time_since_epoch();
    lua_pushnumber(L, std::chrono::duration<double>(now).count());
    return 1;
}

static int socket_sleep(lua_State* L)
{
    double seconds = luaL_checknumber(L, 1);
    if (seconds > 0)
    {
        std::this_thread::sleep_for(std::chrono::duration<double>(std::min(seconds, 10.0)));
    }
    return 0;
}

// LuaSocket's socket.bind(host, port [, backlog]): a listening socket
static int socket_bind(lua_State* L)
{
    lua_settop(L, 3);
    if (socket_tcp(L) != 1)
    {
        return 2;
    }
    int tcpIndex = lua_gettop(L);

    // tcp:setoption("reuseaddr", true), tcp:bind(host, port), tcp:listen(backlog)
    lua_pushcfunction(L, tcp_setoption);
    lua_pushvalue(L, tcpIndex);
    lua_pushstring(L, "reuseaddr");
    lua_pushboolean(L, 1);
    lua_call(L, 3, 0);

    lua_pushcfunction(L, tcp_bind);
    lua_pushvalue(L, tcpIndex);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_call(L, 3, 2);
    if (lua_isnil(L, -2))
    {
        return 2;
    }
    lua_pop(L, 2);

    lua_pushcfunction(L, tcp_listen);
    lua_pushvalue(L, tcpIndex);
    if (lua_isnil(L, 3))
    {
        lua_pushinteger(L, 32);
    }
    else
    {
        lua_pushvalue(L, 3);
    }
    lua_call(L, 2, 2);
    if (lua_isnil(L, -2))
    {
        return 2;
    }
    lua_pop(L, 2);

    lua_pushvalue(L, tcpIndex);
    return 1;
}

// LuaSocket's socket.connect(address, port): a connected socket
static int socket_connect(lua_State* L)
{
    lua_settop(L, 2);
    if (socket_tcp(L) != 1)
    {
        return 2;
    }
    int tcpIndex = lua_gettop(L);

    lua_pushcfunction(L, tcp_connect);
    lua_pushvalue(L, tcpIndex);
    lua_pushvalue(L, 1);
    lua_pushvalue(L, 2);
    lua_call(L, 3, 2);
    if (lua_isnil(L, -2))
    {
        return 2;
    }
    lua_pop(L, 2);

    lua_pushvalue(L, tcpIndex);
    return 1;
}

static void push_functions(lua_State* L)
{
    static const luaL_Reg functions[] =
    {
        {"tcp",     socket_tcp},
        {"tcp4",    socket_tcp},
        {"gettime", socket_gettime},
        {"sleep",   socket_sleep},
        {"bind",    socket_bind},
        {"connect", socket_connect},
        {nullptr,   nullptr}
    };
    luaL_newlib(L, functions);
    lua_pushstring(L, "LuaSocket 3.0.0 (RMG)");
    lua_setfield(L, -2, "_VERSION");
}

//
// Exported Functions
//

int CoreLuaOpenSocket(lua_State* L)
{
#ifdef _WIN32
    static bool initialized = false;
    if (!initialized)
    {
        WSADATA data;
        initialized = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
#endif // _WIN32

    static const luaL_Reg methods[] =
    {
        {"bind",        tcp_bind},
        {"listen",      tcp_listen},
        {"accept",      tcp_accept},
        {"connect",     tcp_connect},
        {"settimeout",  tcp_settimeout},
        {"receive",     tcp_receive},
        {"send",        tcp_send},
        {"close",       tcp_close},
        {"getsockname", tcp_getsockname},
        {"getpeername", tcp_getpeername},
        {"setoption",   tcp_setoption},
        {"shutdown",    tcp_shutdown},
        {"dirty",       tcp_dirty},
        {"getfd",       tcp_getfd},
        {nullptr,       nullptr}
    };

    if (luaL_newmetatable(L, L_TCP_METATABLE))
    {
        luaL_newlib(L, methods);
        lua_setfield(L, -2, "__index");
        lua_pushcfunction(L, tcp_gc);
        lua_setfield(L, -2, "__gc");
        lua_pushcfunction(L, tcp_gc);
        lua_setfield(L, -2, "__close");
        lua_pushcfunction(L, tcp_tostring);
        lua_setfield(L, -2, "__tostring");
    }
    lua_pop(L, 1);

    // the module: the helpers, and the core module as .socket
    push_functions(L);
    push_functions(L);
    lua_setfield(L, -2, "socket");
    return 1;
}
