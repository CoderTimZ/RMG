/*
 * RMG's build of Lua (included before each of Lua's sources), which the Archipelago Lua host and the Game Mods share:
 * every machine in a netplay session has to run the Game Mods identically, so nothing in Lua may depend on the time,
 * on where things are in memory, or on the C library's math. (None of it changes what a BizHawk script can count on:
 * pairs() order and the order table.sort leaves equal elements in were never fixed, and ^ is correctly rounded.)
 */
#ifndef RMG_LUACONFIG_H
#define RMG_LUACONFIG_H

/* The string hash's seed (Lua mixes the time and the C stack's address into it otherwise). (The Game Mods'
 * pairs() goes through keys in sorted order anyway: see Sandbox.cpp.) */
#define luai_makeseed(L) 0x2545F491u

/* table.sort's pivot for big arrays (the clock and the time otherwise): elements that compare equal would end up in
 * a different order on each machine */
#define l_randomizePivot() 0u

/* The ^ operator: CORE-MATH's correctly rounded pow (the C library's can differ in the last bit between machines) */
#ifdef __cplusplus
extern "C" double cr_pow(double x, double y);
#else
double cr_pow(double x, double y);
#endif
#define luai_numpow(L, a, b) ((void)L, (b == 2) ? (a) * (a) : cr_pow(a, b))

#endif
