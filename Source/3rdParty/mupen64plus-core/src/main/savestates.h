/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - savestates.h                                            *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2012 CasualJames                                        *
 *   Copyright (C) 2009 Olejl Tillin9                                      *
 *   Copyright (C) 2008 Richard42 Tillin9                                  *
 *   Copyright (C) 2002 Hacktarux                                          *
 *                                                                         *
 *   This program is free software; you can redistribute it and/or modify  *
 *   it under the terms of the GNU General Public License as published by  *
 *   the Free Software Foundation; either version 2 of the License, or     *
 *   (at your option) any later version.                                   *
 *                                                                         *
 *   This program is distributed in the hope that it will be useful,       *
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of        *
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the         *
 *   GNU General Public License for more details.                          *
 *                                                                         *
 *   You should have received a copy of the GNU General Public License     *
 *   along with this program; if not, write to the                         *
 *   Free Software Foundation, Inc.,                                       *
 *   51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.          *
 * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * */

#ifndef __SAVESTAVES_H__
#define __SAVESTAVES_H__

#include <stddef.h>

typedef enum _savestates_job
{
    savestates_job_nothing,
    savestates_job_load,
    savestates_job_save
} savestates_job;

typedef enum _savestates_type
{
    savestates_type_unknown,
    savestates_type_m64p,
    savestates_type_pj64_zip,
    savestates_type_pj64_unc
} savestates_type;

savestates_job savestates_get_job(void);
void savestates_set_job(savestates_job j, savestates_type t, const char *fn);
void savestates_init(void);
void savestates_deinit(void);

int savestates_load(void);
int savestates_save(void);

/* In-memory states for the new netplay's rollback, in the m64p format
 * without compression and without the TLB lookup tables. Saving and loading
 * happen where savestates do, at the end of gen_interrupt. Loading copies
 * and invalidates only the parts of RDRAM that changed. */
size_t savestates_rollback_size(void);
void savestates_rollback_save(unsigned char* buffer);
void savestates_rollback_load(unsigned char* buffer);

/* For the new netplay's desync diagnostics: saves the machine to an m64p
 * savestate file now, as a savestate slot is saved (the file is written in
 * the background), but without moving on to the next slot. Returns 0 if it
 * couldn't. */
int savestates_save_m64p_file(const char* filepath);

/* For the new netplay's host loading a state during a game: reads the m64p
 * savestate that loading the current slot (filepath NULL) or the file would
 * load into memory, uncompressed, and checks it like loading it would.
 * Returns NULL if there's none or it can't be loaded, after telling the user
 * why; otherwise a buffer to free(), with the state's Game Mods section.
 * savestates_load_m64p_memory loads such a state into the machine as
 * loading the file would (handing the mods their section), and
 * returns 0 if it can't. */
unsigned char* savestates_read_m64p(const char* filepath, size_t* size);
int savestates_load_m64p_memory(const void* data, size_t size);

void savestates_select_slot(unsigned int s);
unsigned int savestates_get_slot(void);
void savestates_set_autoinc_slot(int b);
void savestates_inc_slot(void);

#endif /* __SAVESTAVES_H__ */

