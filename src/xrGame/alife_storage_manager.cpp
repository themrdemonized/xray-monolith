////////////////////////////////////////////////////////////////////////////
//	Module 		: alife_storage_manager.cpp
//	Created 	: 25.12.2002
//  Modified 	: 12.05.2004
//	Author		: Dmitriy Iassenev
//	Description : ALife Simulator storage manager
////////////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#include "alife_storage_manager.h"
#include "alife_simulator_header.h"
#include "alife_time_manager.h"
#include "alife_spawn_registry.h"
#include "alife_object_registry.h"
#include "alife_graph_registry.h"
#include "alife_group_registry.h"
#include "alife_registry_container.h"
#include "xrserver.h"
#include "level.h"
#include "../xrEngine/x_ray.h"
#include "saved_game_wrapper.h"
#include "string_table.h"
#include "../xrEngine/igame_persistent.h"
#include "autosave_manager.h"
//Alundaio
#ifdef ENGINE_LUA_ALIFE_STORAGE_MANAGER_CALLBACKS
#include "pch_script.h"
#include "../../xrServerEntities/script_engine.h"
#endif
//-Alundaio

extern XRCORE_API string_path g_bug_report_file;

using namespace ALife;
#ifdef ENGINE_LUA_ALIFE_STORAGE_MANAGER_CALLBACKS
//Alundaio
#endif

extern string_path g_last_saved_game;

CALifeStorageManager::~CALifeStorageManager()
{
    *g_last_saved_game = 0;
}

static HANDLE open_for_write(LPCSTR file)
{
    return CreateFile(file, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                      FILE_ATTRIBUTE_NORMAL, nullptr);
}

// Adds the size of the file to total_size, a missing file can be written
static bool can_write(LPCSTR file, u64& total_size)
{
    // Backup and sync programs hold a file for a moment
    for (u32 i = 0; i < 10; ++i)
    {
        const HANDLE handle = open_for_write(file);
        if (handle != INVALID_HANDLE_VALUE)
        {
            LARGE_INTEGER size;
            if (GetFileSizeEx(handle, &size))
                total_size += size.QuadPart;
            CloseHandle(handle);
            return true;
        }

        const DWORD error = GetLastError();
        if (error != ERROR_SHARING_VIOLATION)
            return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
        Sleep(30);
    }
    return false;
}

bool CALifeStorageManager::can_save(LPCSTR save_name) const
{
    // Room for a save that grew since the old one
    u64 needed = 8 * 1024 * 1024;

    // The scripts keep their part of the save in the .scoc file
    for (LPCSTR extension : {SAVE_EXTENSION, ".scoc"})
    {
        string_path file;
        strconcat(sizeof(file), file, save_name, extension);
        FS.update_path(file, "$game_saves$", file);
        if (!can_write(file, needed))
        {
            Msg("! Save failed: cannot write file '%s'", file);
            return false;
        }
    }

    LPCSTR game_saves_path = FS.get_path("$game_saves$")->m_Path;
    ULARGE_INTEGER available;
    if (GetDiskFreeSpaceEx(game_saves_path, &available, nullptr, nullptr) && available.QuadPart < needed)
    {
        Msg("! Save failed: not enough disk space in '%s'", game_saves_path);
        return false;
    }
    return true;
}

void CALifeStorageManager::save(LPCSTR save_name_no_check, bool update_name)
{
    PROF_EVENT(PROF_CAT(IO));
    LPCSTR game_saves_path = FS.get_path("$game_saves$")->m_Path;

    string_path save_name;
    strncpy_s(save_name, sizeof(save_name), save_name_no_check,
              sizeof(save_name) - 5 - xr_strlen(SAVE_EXTENSION) - xr_strlen(game_saves_path));

    m_last_save_ok = false;

    // The scripts replace their part of the save in the callback below
    if (!can_save(save_name))
        return;

    string_path save;
    xr_strcpy(save, m_save_name);
    if (save_name)
    {
        strconcat(sizeof(m_save_name), m_save_name, save_name, SAVE_EXTENSION);
    }
    else
    {
        if (!xr_strlen(m_save_name))
        {
            Log("There is no file name specified!");
            return;
        }
    }

    // A script can save under another name in the callbacks below
    string_path file_name;
    xr_strcpy(file_name, m_save_name);

    string_path temp;
    FS.update_path(temp, "$game_saves$", file_name);
    xr_strlwr(temp);

    //Alundaio: To get the savegame fname to make our own custom save states
#ifdef ENGINE_LUA_ALIFE_STORAGE_MANAGER_CALLBACKS
    ::luabind::functor<void> funct1;
    if (ai().script_engine().functor("alife_storage_manager.CALifeStorageManager_before_save", funct1))
        funct1((LPCSTR)file_name);
#endif
    //-Alundaio

    u32 source_count;
    u32 dest_count;
    void* dest_data;
    {
        CMemoryWriter stream;
        header().save(stream);
        time_manager().save(stream);
        spawns().save(stream);
        objects().save(stream);
        registry().save(stream);

        source_count = stream.tell();
        void* source_data = stream.pointer();
        dest_count = rtc_csize(source_count);
        dest_data = xr_malloc(dest_count);
        dest_count = rtc_compress(dest_data, dest_count, source_data, source_count);
    }

    const auto write_save = [&](LPCSTR file)
    {
        IWriter* writer = FS.w_open_optional(file);
        writer->w_u32(ALIFE_SAVE_MAGIC);
        writer->w_u32(ALIFE_VERSION);

        writer->w_u32(source_count);
        writer->w(dest_data, dest_count);
        bool written = FS.w_close(writer);

        // Put the data on the disk before the old save goes, a save that cannot be flushed has failed
        HANDLE handle = INVALID_HANDLE_VALUE;
        for (u32 i = 0; written && handle == INVALID_HANDLE_VALUE && i < 10; ++i)
        {
            if (i)
                Sleep(30);
            handle = open_for_write(file);
        }
        if (handle == INVALID_HANDLE_VALUE)
            return false;
        written = FlushFileBuffers(handle) != FALSE;
        CloseHandle(handle);
        return written;
    };

    // The old save stays until the new one is complete, and the new path is no longer than the old one
    string_path new_file;
    xr_strcpy(new_file, temp);
    xr_strcpy(strext(new_file), sizeof(".new"), ".new");
    const bool written = write_save(new_file);
    bool saved = false;
    // Backup and sync programs hold or map a file for a moment
    for (u32 i = 0; written && !saved && i < 10; ++i)
    {
        if (i)
            Sleep(30);
        saved = FS.file_rename(new_file, temp);
    }
    // A program that keeps the old save open stops the rename but not a write into the file
    if (written && !saved && write_save(temp))
    {
        FS.file_delete(new_file);
        saved = true;
    }
    xr_free(dest_data);

    // A save that a script made in the callback above must not decide this result
    m_last_save_ok = saved;
    if (!saved)
    {
        Msg("! Save failed: cannot write file '%s'", temp);
        if (written)
            Msg("! The new save is in '%s'", new_file);
        xr_strcpy(m_save_name, save);
        return;
    }

    xr_strcpy(g_last_saved_game, save_name);
#ifdef DEBUG
    Msg("* Game %s is successfully saved to file '%s' (%d bytes compressed to %d)", file_name, temp, source_count, dest_count + 4);
#else  // DEBUG
    Msg("* Game %s is successfully saved to file '%s'", file_name, temp);
#endif // DEBUG

    //Alundaio: To get the savegame fname to make our own custom save states
#ifdef ENGINE_LUA_ALIFE_STORAGE_MANAGER_CALLBACKS
    ::luabind::functor<void> funct2;
    if (ai().script_engine().functor("alife_storage_manager.CALifeStorageManager_save", funct2))
        funct2((LPCSTR)file_name);
#endif
    //-Alundaio

    // A script can save again in the callback, the result is still the one of this save
    m_last_save_ok = saved;

    xr_strcpy(m_save_name, update_name ? file_name : save);
}

void CALifeStorageManager::load(void* buffer, const u32& buffer_size, LPCSTR file_name)
{
    //Alundaio: So we can get the fname to make our own custom save states
#ifdef ENGINE_LUA_ALIFE_STORAGE_MANAGER_CALLBACKS
    ::luabind::functor<void> funct;
    if (ai().script_engine().functor("alife_storage_manager.CALifeStorageManager_load", funct))
        funct(file_name);
#endif
    //-Alundaio

    IReader source(buffer, buffer_size);
    header().load(source);
    time_manager().load(source);
    spawns().load(source, file_name);
    graph().on_load();
    objects().load(source);
    spawns().remap_legacy(objects().objects());

    VERIFY(can_register_objects());
    can_register_objects(false);
    CALifeObjectRegistry::OBJECT_REGISTRY::iterator B = objects().objects().begin();
    CALifeObjectRegistry::OBJECT_REGISTRY::iterator E = objects().objects().end();
    CALifeObjectRegistry::OBJECT_REGISTRY::iterator I;
    for (I = B; I != E; ++I)
    {
        ALife::_OBJECT_ID id = (*I).second->ID;
        (*I).second->ID = server().PerformIDgen(id);
        VERIFY(id == (*I).second->ID);
        register_object((*I).second, false);
    }

    registry().load(source);

    can_register_objects(true);

    for (I = B; I != E; ++I)
        (*I).second->on_register();

    if (!g_pGameLevel)
        return;

    Level().autosave_manager().on_game_loaded();
}

bool CALifeStorageManager::load(LPCSTR save_name_no_check)
{
    PROF_EVENT("CALifeStorageManager::load", PROF_CAT(IO));
    LPCSTR game_saves_path = FS.get_path("$game_saves$")->m_Path;

    string_path save_name;
    strncpy_s(save_name, sizeof(save_name), save_name_no_check,
              sizeof(save_name) - 5 - xr_strlen(SAVE_EXTENSION) - xr_strlen(game_saves_path));

    CTimer timer;
    timer.Start();

    string_path save;
    xr_strcpy(save, m_save_name);
    if (!save_name)
    {
        if (!xr_strlen(m_save_name))
            R_ASSERT2(false, "There is no file name specified!");
    }
    else
    {
        strconcat(sizeof(m_save_name), m_save_name, save_name, SAVE_EXTENSION);
    }
    string_path file_name;
    FS.update_path(file_name, "$game_saves$", m_save_name);

    xr_strcpy(g_last_saved_game, save_name);
    xr_strcpy(g_bug_report_file, file_name);

    IReader* stream;
    stream = FS.r_open(file_name);
    if (!stream)
    {
        Msg("* Cannot find saved game %s", file_name);
        xr_strcpy(m_save_name, save);
        return (false);
    }

    CHECK_OR_EXIT(CSavedGameWrapper::valid_saved_game(*stream),
                  make_string("%s\nSaved game version mismatch or saved game is corrupted", file_name));
    /*
        string512					temp;
        strconcat					(sizeof(temp),temp,CStringTable().translate("st_loading_saved_game").c_str()," \"",save_name,SAVE_EXTENSION,"\"");
        g_pGamePersistent->LoadTitle(temp);
    */
    g_pGamePersistent->LoadTitle();

    unload();
    reload(m_section);

    u32 source_count = stream->r_u32();
    void* source_data = xr_malloc(source_count);
    rtc_decompress(source_data, source_count, stream->pointer(), stream->length() - 3 * sizeof(u32));
    FS.r_close(stream);
    load(source_data, source_count, file_name);
    xr_free(source_data);

    groups().on_after_game_load();

    VERIFY(graph().actor());

    Msg("* Game %s is successfully loaded from file '%s' (%.3fs)", save_name, file_name, timer.GetElapsed_sec());

    return (true);
}

void CALifeStorageManager::save(NET_Packet& net_packet)
{
    PROF_EVENT(PROF_CAT(IO));
    prepare_objects_for_save();

    shared_str game_name;
    net_packet.r_stringZ(game_name);
    save(*game_name, !!net_packet.r_u8());
}

void CALifeStorageManager::prepare_objects_for_save()
{
    PROF_EVENT(PROF_CAT(IO));
    Level().ClientSend();
    Level().ClientSave();
}
