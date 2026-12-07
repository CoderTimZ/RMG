/*
 * RMG-GameMods - the part of the host API written in Lua: views of the game's structs in RDRAM, hooks on their
 * fields, and small helpers. Every game's scripts have it (as globals).
 *
 * A struct type, a view and an array are host objects: empty tables whose metatable (locked, so the scripts can't get
 * at it) has what they are. So the scripts can't change them, Freeze (Sandbox.hpp) leaves them alone, and the
 * serializer refuses them (a view can't be in `state`: keep the address there instead, and make the view as needed).
 * The chunk gets a getmetatable that sees through the lock and Lua's own setmetatable as its arguments (the scripts'
 * getmetatable only sees "struct", "view" or "array").
 */
extern const char* GameModsLibrary;

const char* GameModsLibrary = R"lua(
local getmt, setmt = ...
local error, type, tostring, mathtype = error, type, tostring, math.type

-- Scalar types: size, read, write
local scalars = {
  u8  = {1, mem.u8,  mem.set_u8},
  s8  = {1, mem.s8,  mem.set_u8},
  u16 = {2, mem.u16, mem.set_u16},
  s16 = {2, mem.s16, mem.set_u16},
  u32 = {4, mem.u32, mem.set_u32},
  s32 = {4, mem.s32, mem.set_u32},
  f32 = {4, mem.f32, mem.set_f32},
}

local function readOnly() error("a struct type can't be changed", 2) end

local TypeIndex = function(t, k)
  if k == "size" then return getmt(t).size end
  error("a struct type has only a size", 2)
end

local function isType(t)
  local mt = type(t) == "table" and getmt(t)
  return mt and mt.kind == "struct"
end

local function sizeOf(ty)
  if type(ty) == "string" then return scalars[ty][1] end
  return getmt(ty).size
end

-- A struct type: struct{ name = {offset, type[, count]}, ..., size = bytes }. A type is a scalar's name ("u8", "s8",
-- "u16", "s16", "u32", "s32", "f32") or another struct type; with a count the field is an array of them.
function struct(def)
  if type(def) ~= "table" then error("struct{...} takes a table of fields", 2) end
  local fields = {}
  for name, f in pairs(def) do
    if name ~= "size" then
      if type(name) ~= "string" then error("a field's name has to be a string", 2) end
      if type(f) ~= "table" or mathtype(f[1]) ~= "integer" then
        error("field " .. name .. ": {offset, type[, count]}", 2)
      end
      local ty = f[2]
      if not (scalars[ty] or isType(ty)) then error("field " .. name .. ": no type " .. tostring(ty), 2) end
      if f[3] ~= nil and (mathtype(f[3]) ~= "integer" or f[3] < 0) then
        error("field " .. name .. ": its count has to be an integer", 2)
      end
      fields[name] = {offset = f[1], type = ty, count = f[3]}
    end
  end
  return setmt({}, {__metatable = "struct", __index = TypeIndex, __newindex = readOnly, kind = "struct",
                    fields = fields, size = def.size or 0})
end

local View, Array = {}, {}

-- A view of a struct at an address: view.field reads the game's memory, view.field = x writes it
function at(t, addr)
  if not isType(t) then error("at(type, address): no struct type", 2) end
  if mathtype(addr) ~= "integer" then error("at(type, address): the address has to be an integer", 2) end
  return setmt({}, {__metatable = "view", __index = View.index, __newindex = View.newindex, kind = "view",
                    fields = getmt(t).fields, type = t, addr = addr})
end

-- Fields at fixed addresses: globals{ name = {address, type[, count]}, ... }
function globals(def)
  return at(struct(def), 0)
end

-- An array of a type in memory, indexed from 0 as the game does: arr[i], #arr
function array(ty, count, addr)
  if not (scalars[ty] or isType(ty)) then error("array(type, count, address): no type " .. tostring(ty), 2) end
  if mathtype(count) ~= "integer" or mathtype(addr) ~= "integer" then
    error("array(type, count, address): count and address have to be integers", 2)
  end
  return setmt({}, {__metatable = "array", __index = Array.index, __newindex = Array.newindex, __len = Array.len,
                    kind = "array", type = ty, count = count, addr = addr, step = sizeOf(ty)})
end

local function element(ty, count, a)
  if count then return array(ty, count, a) end
  if type(ty) ~= "string" then return at(ty, a) end
  return scalars[ty][2](a)
end

function View.index(v, k)
  local mt = getmt(v)
  local f = mt.fields[k]
  if not f then error("no field " .. tostring(k), 2) end
  return element(f.type, f.count, mt.addr + f.offset)
end

function View.newindex(v, k, value)
  local mt = getmt(v)
  local f = mt.fields[k]
  if not f or f.count or type(f.type) ~= "string" then error("can't set " .. tostring(k), 2) end
  scalars[f.type][3](mt.addr + f.offset, value)
end

function Array.len(a) return getmt(a).count end

function Array.index(a, i)
  local mt = getmt(a)
  if mathtype(i) ~= "integer" or i < 0 or i >= mt.count then error("index " .. tostring(i) .. " out of range", 2) end
  return element(mt.type, nil, mt.addr + i * mt.step)
end

function Array.newindex(a, i, value)
  local mt = getmt(a)
  if mathtype(i) ~= "integer" or i < 0 or i >= mt.count or type(mt.type) ~= "string" then
    error("can't set " .. tostring(i), 2)
  end
  scalars[mt.type][3](mt.addr + i * mt.step, value)
end

-- A field's (or an array element's) address and scalar type
local function fieldOf(v, k, level)
  local mt = type(v) == "table" and getmt(v)
  if mt and mt.kind == "array" then
    if type(mt.type) ~= "string" then error("an element of a struct array isn't a scalar", level) end
    if mathtype(k) ~= "integer" or k < 0 or k >= mt.count then error("index " .. tostring(k) .. " out of range", level) end
    return mt.addr + k * mt.step, mt.type
  end
  if not mt or mt.kind ~= "view" then error("not a view or an array", level) end
  local f = mt.fields[k]
  if not f or f.count or type(f.type) ~= "string" then error("no scalar field " .. tostring(k), level) end
  return mt.addr + f.offset, f.type
end

-- The address of a view's field, of an array's element, or (with no field) of the view or array itself
function addr_of(v, k)
  if k == nil then
    local mt = type(v) == "table" and getmt(v)
    if not mt or (mt.kind ~= "view" and mt.kind ~= "array") then error("not a view or an array", 2) end
    return mt.addr
  end
  return (fieldOf(v, k, 3))
end

-- on_read(view, field, handler, ...) or on_read(addr, type, handler, ...): handler(value, ...) when the game reads
-- the field (value as the field's type) or the type at addr ("u8", "s8", "u16", "s16", "u32", "s32" or "f32");
-- what it returns (if not nil) is what the game gets. on_write: the same for the game's writes (what it returns is
-- what's written). They return the hook's id (for remove_hook).
local readHook, writeHook = on_read, on_write

function on_read(v, k, handler, ...)
  if mathtype(v) ~= "integer" then v, k = fieldOf(v, k, 3) end
  return readHook(v, k, handler, ...)
end

function on_write(v, k, handler, ...)
  if mathtype(v) ~= "integer" then v, k = fieldOf(v, k, 3) end
  return writeHook(v, k, handler, ...)
end
)lua";
