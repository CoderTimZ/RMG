/*
 * RMG-GameMods - the scripts' data as bytes, and back: the same bytes for the same data on every machine
 *
 * Rollback, save states and netplay all carry the scripts' `state` (and the host's own data about them) as these bytes,
 * so they have to be exactly the same on every machine for the same data: a table's keys are written in a fixed order
 * (numbers in increasing order, then strings in byte order), never in the order the table happens to keep them.
 *
 * What can be in it: nil (only as a whole value), booleans, integers, floats, strings, and tables of those whose keys
 * are numbers or strings, with no metatables, nested at most MaxDepth deep on first visit. Shared and cyclic tables
 * keep their identity within each value. Functions, coroutines and userdata can't be in it.
 */
#ifndef RMG_GAMEMODS_SERIALIZER_HPP
#define RMG_GAMEMODS_SERIALIZER_HPP

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct lua_State;

namespace Serializer
{
constexpr int MaxDepth = 64;

// Appends the value at index to out. False (with why in error, naming where in the value it is, from `name`) if it
// can't be written; out then has a part of it.
bool Write(lua_State* L, int index, std::vector<uint8_t>& out, std::string& error, const char* name = "state");

// Reuse an identical table at the top of the stack between netplay checks.
class Cache
{
  public:
    bool Append(lua_State* L, std::vector<uint8_t>& out, std::string& error, const char* name);

  private:
    std::vector<uint8_t> layout, encoded;
    bool hasReferences = false;
};

// Reads a value Write wrote from data (at most size bytes), pushing it. Returns how many bytes it took, or 0 (pushing
// nothing) if they aren't one.
size_t Read(lua_State* L, const uint8_t* data, size_t size, std::string& error);

// Little-endian numbers, and lengths as 7-bit groups (also for the host's data around the values)
void PutU64(std::vector<uint8_t>& out, uint64_t v);
void PutU32(std::vector<uint8_t>& out, uint32_t v);
void PutLength(std::vector<uint8_t>& out, uint64_t v);
void PutBytes(std::vector<uint8_t>& out, const std::string& bytes);

// Reads those, moving at forward; false if they run past end (at is then end)
class Reader
{
  public:
    Reader(const uint8_t* data, size_t size) : at(data), end(data + size) {}
    bool U64(uint64_t& v);
    bool U32(uint32_t& v);
    bool Length(uint64_t& v);
    bool Bytes(std::string& v);
    bool Value(lua_State* L, std::string& error); // (a value Write wrote, pushed)
    bool Done() const { return at == end; }
    const uint8_t* at;
    const uint8_t* end;
};
} // namespace Serializer

#endif
