/* * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * * *
 *   Mupen64plus - file_storage.c                                          *
 *   Mupen64Plus homepage: https://mupen64plus.org/                        *
 *   Copyright (C) 2016 Bobby Smiles                                       *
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

#include "file_storage.h"

#include <stdlib.h>
#include <string.h>

#include "api/callbacks.h"
#include "api/m64p_types.h"
#include "backends/api/storage_backend.h"
#include "device/dd/dd_controller.h"
#include "main/util.h"
#include "main/netplay.h"
#include "main/netplay_new.h"

#ifdef USE_SDL3
#include <SDL3/SDL.h>
#else
#include <SDL.h>
#define SDL_Mutex SDL_mutex
#define SDL_Condition SDL_cond
#define SDL_CreateCondition SDL_CreateCond
#define SDL_DestroyCondition SDL_DestroyCond
#define SDL_SignalCondition SDL_CondSignal
#define SDL_WaitCondition SDL_CondWait
#define SDL_WaitConditionTimeout SDL_CondWaitTimeout
#endif

/* The emulation thread owns live cartridge memory. Only the pending copy
 * is shared, and the writer never holds the mutex during file I/O. */
struct save_writer {
    SDL_Thread* thread;
    SDL_Mutex* lock;
    SDL_Condition* wake;
    uint8_t* pending;
    uint8_t* snapshot;
    int dirty;
    int closing;
};

static int SDLCALL save_thread(void* arg)
{
    struct file_storage* storage = arg;
    struct save_writer* w = storage->writer;
    int first = 1;
    SDL_LockMutex(w->lock);
    for (;;) {
        while (!w->dirty && !w->closing)
            SDL_WaitCondition(w->wake, w->lock);
        if (!w->dirty)
            break;

        /* Bound the delay even for games that write every frame. */
        if (!w->closing)
            SDL_WaitConditionTimeout(w->wake, w->lock, 100);
        memcpy(w->snapshot, w->pending, storage->size);
        w->dirty = 0;
        SDL_UnlockMutex(w->lock);

        file_status_t err = first
            ? write_to_file(storage->filename, w->snapshot, storage->size)
            : write_chunk_to_file(storage->filename, w->snapshot, storage->size, 0);
        if (err != file_ok)
            DebugMessage(M64MSG_WARNING, "Failed to save '%s'", storage->filename);
        else
            first = 0;

        SDL_LockMutex(w->lock);
    }
    SDL_UnlockMutex(w->lock);
    return 0;
}

static void stop_writer(struct file_storage* storage)
{
    struct save_writer* w = storage->writer;
    if (!w)
        return;
    if (w->thread) {
        SDL_LockMutex(w->lock);
        w->closing = 1;
        SDL_SignalCondition(w->wake);
        SDL_UnlockMutex(w->lock);
        SDL_WaitThread(w->thread, NULL);
    }
    if (w->wake) SDL_DestroyCondition(w->wake);
    if (w->lock) SDL_DestroyMutex(w->lock);
    free(w->pending);
    free(w->snapshot);
    free(w);
    storage->writer = NULL;
}

static struct save_writer* start_writer(struct file_storage* storage)
{
    struct save_writer* w = calloc(1, sizeof(*w));
    if (!w)
        return NULL;
    storage->writer = w;
    w->pending = malloc(storage->size);
    w->snapshot = malloc(storage->size);
    w->lock = SDL_CreateMutex();
    w->wake = SDL_CreateCondition();
    if (w->pending && w->snapshot && w->lock && w->wake)
        w->thread = SDL_CreateThread(save_thread, "m64p-save", storage);
    if (!w->thread)
        stop_writer(storage);
    return storage->writer;
}

int open_file_storage(struct file_storage* fstorage, size_t size, const char* filename)
{
    /* ! Take ownership of filename ! */
    fstorage->filename = filename;
    fstorage->size = size;
    fstorage->writer = NULL;
    fstorage->first_access = 1;
    fstorage->keep_trailing_data = 0;

    /* allocate memory for holding data */
    fstorage->data = malloc(fstorage->size);
    if (fstorage->data == NULL) {
        return -1;
    }

    /* try to load storage file content */
    if (!netplay_is_init())
    {
        return read_from_file(fstorage->filename, fstorage->data, fstorage->size);
    }
    else
    {
        return netplay_read_storage(fstorage->filename, fstorage->data, fstorage->size);
    }
}

int open_rom_file_storage(struct file_storage* fstorage, const char* filename)
{
    fstorage->data = NULL;
    fstorage->size = 0;
    fstorage->filename = NULL;
    fstorage->writer = NULL;
    fstorage->first_access = 1;
    fstorage->keep_trailing_data = 0;

    file_status_t err = load_file(filename, (void**)&fstorage->data, &fstorage->size);

    if (err == file_ok) {
        /* ! take ownsership of filename ! */
        fstorage->filename = filename;
    }

    return err;
}

void close_file_storage(struct file_storage* fstorage)
{
    stop_writer(fstorage);
    free((void*)fstorage->data);
    free((void*)fstorage->filename);
}


static uint8_t* file_storage_data(const void* storage)
{
    struct file_storage* fstorage = (struct file_storage*)storage;
    return fstorage->data;
}

static size_t file_storage_size(const void* storage)
{
    struct file_storage* fstorage = (struct file_storage*)storage;
    return fstorage->size;
}

static void file_storage_save(void* storage, size_t start, size_t size)
{
    if (netplay_is_init() && netplay_get_controller(0) == -1)
        return;

    /* during the new netplay, only the host writes save files, and only
     * once the frames that changed them are final */
    if (!netplay_new_can_write_saves())
        return;
    if (netplay_new_defer_save(storage))
        return;

    struct file_storage* fstorage = (struct file_storage*)storage;

    file_status_t err;

    /* On first save access ignore start/size and write full storage content,
     * otherwise write only updated chunk */
    if (fstorage->first_access) {
        fstorage->first_access = 0;
        err = (fstorage->keep_trailing_data)
            ? write_chunk_to_file(fstorage->filename, fstorage->data, fstorage->size, 0)
            : write_to_file(fstorage->filename, fstorage->data, fstorage->size);
    }
    else {
        err = write_chunk_to_file(fstorage->filename, fstorage->data + start, size, start);
    }

    switch(err)
    {
    case file_open_error:
        DebugMessage(M64MSG_WARNING, "couldn't open storage file '%s' for writing", fstorage->filename);
        break;
    case file_write_error:
        DebugMessage(M64MSG_WARNING, "failed to write storage file '%s'", fstorage->filename);
        break;
    default:
        break;
    }
}

static void cartridge_save(void* storage, size_t start, size_t size)
{
    struct file_storage* s = storage;
    /* Netplay owns the timing and contents of confirmed saves. */
    if (netplay_is_init() || netplay_new_active() || !netplay_new_can_write_saves()) {
        file_storage_save(storage, start, size);
        return;
    }

    struct save_writer* w = s->writer;
    if (!w && s->first_access)
        w = start_writer(s);
    if (!w) {
        file_storage_save(storage, start, size);
        return;
    }

    SDL_LockMutex(w->lock);
    if (s->first_access) {
        memcpy(w->pending, s->data, s->size);
        s->first_access = 0;
    }
    else if (start < s->size) {
        if (size > s->size - start)
            size = s->size - start;
        memcpy(w->pending + start, s->data + start, size);
    }
    if (!w->dirty) {
        w->dirty = 1;
        SDL_SignalCondition(w->wake);
    }
    SDL_UnlockMutex(w->lock);
}

const struct storage_backend_interface g_icartridge_storage =
{
    file_storage_data,
    file_storage_size,
    cartridge_save
};

void file_storage_write_all(struct file_storage* fstorage, const uint8_t* data)
{
    file_status_t err = write_to_file(fstorage->filename, data, fstorage->size);
    fstorage->first_access = 0;

    if (err != file_ok) {
        DebugMessage(M64MSG_WARNING, "couldn't write storage file '%s'", fstorage->filename);
    }
}

static void file_storage_parent_save(void* storage, size_t start, size_t size)
{
    struct file_storage* fstorage = (struct file_storage*)storage;
    struct file_storage* fstorage_parent = (struct file_storage*)fstorage->filename;

    file_storage_save(fstorage_parent, fstorage->offset + start, size);
}

static void dummy_save(void* storage, size_t start, size_t size)
{
    /* do nothing */
}


const struct storage_backend_interface g_ifile_storage =
{
    file_storage_data,
    file_storage_size,
    file_storage_save
};


const struct storage_backend_interface g_ifile_storage_ro =
{
    file_storage_data,
    file_storage_size,
    dummy_save
};

const struct storage_backend_interface g_isubfile_storage =
{
    file_storage_data,
    file_storage_size,
    file_storage_parent_save
};
