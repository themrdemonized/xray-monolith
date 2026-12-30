// LocatorAPI.h: interface for the CLocatorAPI class.
//
//////////////////////////////////////////////////////////////////////

#ifndef LocatorAPIH
#define LocatorAPIH
#pragma once

#pragma warning(push)
#pragma warning(disable : 4995)
#include <io.h>
#pragma warning(pop)

#include "LocatorAPI_defs.h"

class XRCORE_API CStreamReader;

class XRCORE_API CLocatorAPI
{
    friend class FS_Path;

public:
    struct file
    {
        LPCSTR name;         // low-case name
        u32 vfs;             // 0xffffffff - standart file
        u32 crc;             // contents CRC
        u32 ptr;             // pointer inside vfs
        u32 size_real;       //
        u32 size_compressed; // if (size_real==size_compressed) - uncompressed
        u32 modif;           // for editor
    };

    struct archive
    {
        shared_str path;
        void *hSrcFile, *hSrcMap;
        // Readers retain this mapping after the archive is unmounted.
        xr_shared_ptr<void> mapping;
        u32 size;
        CInifile* header;
        u32 vfs_idx;

        archive() : hSrcFile(NULL), hSrcMap(NULL), header(NULL), size(0), vfs_idx(u32(-1))
        {
        }

        void open();
        void close();
    };

    DEFINE_VECTOR(archive, archives_vec, archives_it);
    archives_vec m_archives;
    void LoadArchive(archive& A, LPCSTR entrypoint = NULL);

private:
    struct file_pred
    {
        IC bool operator()(const file& x, const file& y) const
        {
            return xr_strcmp(x.name, y.name) < 0;
        }
    };

    DEFINE_MAP_PRED(LPCSTR, FS_Path*, PathMap, PathPairIt, pred_str);
    PathMap pathes;

    DEFINE_SET_PRED(file, files_set, files_it, file_pred);

    DEFINE_VECTOR(_finddata_t, FFVec, FFIt);
    FFVec rec_files;
    xr_map<xr_string, size_t> m_init_scanned; // FS init only: recursively scanned folder -> archive count when its scan began

    int m_iLockRescan;
    void check_pathes();

    files_set m_files;
    mutable xrSRWLock m_files_lock;
    BOOL bNoRecurse;

    xrCriticalSection m_auth_lock;
    u64 m_auth_code;

    void Register(LPCSTR name, u32 vfs, u32 crc, u32 ptr, u32 size_real, u32 size_compressed, u32 modif);
    void ProcessArchive(LPCSTR path);
    void ProcessOne(LPCSTR path, const _finddata_t& entry);
    bool Recurse(LPCSTR path);
    bool archives_touch(LPCSTR path, size_t first_archive);

    // Caller must hold m_files_lock (shared for reads, exclusive if it mutates)
    files_it file_find_it_nolock(LPCSTR n);

public:
    enum
    {
        flNeedRescan = (1 << 0),
        flBuildCopy = (1 << 1),
        flReady = (1 << 2),
        flEBuildCopy = (1 << 3),
        flEventNotificator = (1 << 4),
        flTargetFolderOnly = (1 << 5),
        flCacheFiles = (1 << 6),
        flScanAppRoot = (1 << 7),
        flNeedCheck = (1 << 8),
        flDumpFileActivity = (1 << 9),
        flPrintLTX = (1 << 10),
    };

    Flags32 m_Flags;
    u32 dwAllocGranularity;
    xr_atomic_u32 dwOpenCounter;

private:
    void check_cached_files(LPSTR fname, const u32& fname_size, const file& desc, LPCSTR& source_name);

    void file_from_cache_impl(IReader*& R, LPSTR fname, const file& desc);
    void file_from_cache_impl(CStreamReader*& R, LPSTR fname, const file& desc);
    template <typename T>
    void file_from_cache(T*& R, LPSTR fname, const u32& fname_size, const file& desc, LPCSTR& source_name);

    struct file_open_data
    {
        file desc;
        xr_shared_ptr<void> mapping;
        u32 archive_size = 0;
        string_path archive_path;
    };

    void file_from_archive(IReader*& R, LPCSTR fname, const file_open_data& data);
    void file_from_archive(CStreamReader*& R, LPCSTR fname, const file_open_data& data);

    void copy_file_to_build(IWriter* W, IReader* r);
    void copy_file_to_build(IWriter* W, CStreamReader* r);
    template <typename T>
    void copy_file_to_build(T*& R, LPCSTR source_name);

    bool check_for_file(LPCSTR path, LPCSTR _fname, string_path& fname, file_open_data& data);

    template <typename T>
    IC T* r_open_impl(LPCSTR path, LPCSTR _fname);

private:
    void setup_fs_path(LPCSTR fs_name, string_path& fs_path);
    void setup_fs_path(LPCSTR fs_name);
    IReader* setup_fs_ltx(LPCSTR fs_name);

public:
    CLocatorAPI();
    ~CLocatorAPI();
    void _initialize(u32 flags, LPCSTR target_folder = 0, LPCSTR fs_name = 0);
    void _destroy();
    // Frees the lock when the calling thread ran out of memory while adding a file and will not return there
    void unlock_failed_file_add();

    CStreamReader* rs_open(LPCSTR initial, LPCSTR N);
    IReader* r_open(LPCSTR initial, LPCSTR N);
    IC IReader* r_open(LPCSTR N)
    {
        return r_open(0, N);
    }
    // For files the engine can do without, a failed read gives 0
    // A failed write is only logged and its file deleted unless kept
    IReader* r_open_optional(LPCSTR N);
    IWriter* w_open_optional(LPCSTR N, bool keep_failed = false);
    void r_close(IReader*& S);
    void r_close(CStreamReader*& fs);

    IWriter* w_open(LPCSTR initial, LPCSTR N);
    IC IWriter* w_open(LPCSTR N)
    {
        return w_open(0, N);
    }
    IWriter* w_open_ex(LPCSTR initial, LPCSTR N);
    IC IWriter* w_open_ex(LPCSTR N)
    {
        return w_open_ex(0, N);
    }
    // False when the file is missing or an optional one could not be written in full
    bool w_close(IWriter*& S);

    // Borrowed metadata for the legacy script API; invalidated by index mutation.
    // File opens take their own metadata and mapping snapshots instead.
    const file* exist(LPCSTR N);
    const file* exist(LPCSTR path, LPCSTR name);
    const file* exist(string_path& fn, LPCSTR path, LPCSTR name);
    const file* exist(string_path& fn, LPCSTR path, LPCSTR name, LPCSTR ext);

    BOOL can_write_to_folder(LPCSTR path);
    BOOL can_write_to_alias(LPCSTR path);
    BOOL can_modify_file(LPCSTR fname);
    BOOL can_modify_file(LPCSTR path, LPCSTR name);

    BOOL dir_delete(LPCSTR path, LPCSTR nm, BOOL remove_files);
    BOOL dir_delete(LPCSTR full_path, BOOL remove_files)
    {
        return dir_delete(0, full_path, remove_files);
    }
    void file_delete(LPCSTR path, LPCSTR nm);
    void file_delete(LPCSTR full_path)
    {
        file_delete(0, full_path);
    }
    void file_copy(LPCSTR src, LPCSTR dest);
    // A failed rename leaves both files as they were
    bool file_rename(LPCSTR src, LPCSTR dest, bool bOwerwrite = true);
    int file_length(LPCSTR src);

    u32 get_file_age(LPCSTR nm);
    void set_file_age(LPCSTR nm, u32 age);

    xr_vector<LPSTR>* file_list_open(LPCSTR initial, LPCSTR folder, u32 flags = FS_ListFiles);
    xr_vector<LPSTR>* file_list_open(LPCSTR path, u32 flags = FS_ListFiles);
    void file_list_close(xr_vector<LPSTR>*& lst);

    bool path_exist(LPCSTR path);
    FS_Path* get_path(LPCSTR path);
    FS_Path* append_path(LPCSTR path_alias, LPCSTR root, LPCSTR add, BOOL recursive);
    LPCSTR update_path(string_path& dest, LPCSTR initial, LPCSTR src);

    int file_list(FS_FileSet& dest, LPCSTR path, u32 flags = FS_ListFiles, LPCSTR mask = 0);

    bool load_all_unloaded_archives();
    void unload_archive(archive& A);

    void auth_generate(xr_vector<shared_str>& ignore, xr_vector<shared_str>& important);
    u64 auth_get();
    void auth_runtime(void*);

    void rescan_path(LPCSTR full_path, BOOL bRecurse);
    // editor functions
    void rescan_pathes();
    void lock_rescan();
    void unlock_rescan();
};

extern XRCORE_API CLocatorAPI* xr_FS;
#define FS (*xr_FS)

#endif // LocatorAPIH
