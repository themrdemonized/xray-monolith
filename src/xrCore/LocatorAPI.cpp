// LocatorAPI.cpp: implementation of the CLocatorAPI class.
//
//////////////////////////////////////////////////////////////////////

#include "stdafx.h"
#pragma hdrstop

#pragma warning(disable : 4995)
#include <direct.h>
#include <fcntl.h>
#include <sys\stat.h>
#include <filesystem>
#include <thread>
#pragma warning(default : 4995)

#include "FS_internal.h"
#include "stream_reader.h"
#include "file_stream_reader.h"

const u32 BIG_FILE_READER_WINDOW_SIZE = 1024 * 1024;

//typedef void DUMMY_STUFF (const void*,const u32&,void*);
//XRCORE_API DUMMY_STUFF *g_temporary_stuff = 0;

#pragma warning(push)
#pragma warning(disable : 4995)
#include <malloc.h>
#pragma warning(pop)

CLocatorAPI* xr_FS = NULL;

#ifdef _EDITOR
#define FSLTX "fs.ltx"
#else
#define FSLTX "fsgame.ltx"
#endif

std::filesystem::path fsRoot;

struct _open_file
{
    union
    {
        IReader* _reader;
        CStreamReader* _stream_reader;
    };

    shared_str _fn;
    u32 _used;
};

template <typename T>
struct eq_pointer;

template <>
struct eq_pointer<IReader>
{
    IReader* _val;

    eq_pointer(IReader* p) : _val(p)
    {
    }

    bool operator()(_open_file& itm)
    {
        return (_val == itm._reader);
    }
};

template <>
struct eq_pointer<CStreamReader>
{
    CStreamReader* _val;

    eq_pointer(CStreamReader* p) : _val(p)
    {
    }

    bool operator()(_open_file& itm)
    {
        return (_val == itm._stream_reader);
    }
};

struct eq_fname_free
{
    shared_str _val;
    eq_fname_free(shared_str s)
    {
        _val = s;
    }

    bool operator()(_open_file& itm)
    {
        return (_val == itm._fn && itm._reader == NULL);
    }
};

struct eq_fname_check
{
    shared_str _val;
    eq_fname_check(shared_str s)
    {
        _val = s;
    }

    bool operator()(_open_file& itm)
    {
        return (_val == itm._fn && itm._reader != NULL);
    }
};

XRCORE_API xr_vector<_open_file> g_open_files;
static xrCriticalSection g_open_files_lock;

void _check_open_file(const shared_str& _fname)
{
    xr_vector<_open_file>::iterator it = std::find_if(g_open_files.begin(), g_open_files.end(), eq_fname_check(_fname));
    if (it != g_open_files.end())
        Log("file opened at least twice", _fname.c_str());
}

_open_file& find_free_item(const shared_str& _fname)
{
    xr_vector<_open_file>::iterator it = std::find_if(g_open_files.begin(), g_open_files.end(), eq_fname_free(_fname));
    if (it == g_open_files.end())
    {
        g_open_files.resize(g_open_files.size() + 1);
        _open_file& _of = g_open_files.back();
        _of._fn = _fname;
        _of._used = 0;
        return _of;
    }
    return *it;
}

void setup_reader(CStreamReader* _r, _open_file& _of)
{
    _of._stream_reader = _r;
}

void setup_reader(IReader* _r, _open_file& _of)
{
    _of._reader = _r;
}

template <typename T>
void _register_open_file(T* _r, LPCSTR _fname)
{
    g_open_files_lock.Enter();

    shared_str f = _fname;
    _check_open_file(f);

    _open_file& _of = find_free_item(_fname);
    setup_reader(_r, _of);
    _of._used += 1;

    g_open_files_lock.Leave();
}

template <typename T>
void _unregister_open_file(T* _r)
{
    g_open_files_lock.Enter();

    xr_vector<_open_file>::iterator it = std::find_if(g_open_files.begin(), g_open_files.end(), eq_pointer<T>(_r));
    VERIFY(it != g_open_files.end());
    _open_file& _of = *it;
    _of._reader = NULL;
    g_open_files_lock.Leave();
}

XRCORE_API void _dump_open_files(int mode)
{
    xr_vector<_open_file>::iterator it = g_open_files.begin();
    xr_vector<_open_file>::iterator it_e = g_open_files.end();

    bool bShow = false;
    if (mode == 1)
    {
        for (; it != it_e; ++it)
        {
            _open_file& _of = *it;
            if (_of._reader != NULL)
            {
                if (!bShow)
                    Log("----opened files");

                bShow = true;
                Msg("[%d] fname:%s", _of._used, _of._fn.c_str());
            }
        }
    }
    else
    {
        Log("----un-used");
        for (it = g_open_files.begin(); it != it_e; ++it)
        {
            _open_file& _of = *it;
            if (_of._reader == NULL)
                Msg("[%d] fname:%s", _of._used, _of._fn.c_str());
        }
    }
    if (bShow)
        Log("----total count=", g_open_files.size());
}

CLocatorAPI::CLocatorAPI()
#ifdef PROFILE_CRITICAL_SECTIONS
    : m_auth_lock(MUTEX_PROFILE_ID(CLocatorAPI::m_auth_lock))
#endif // PROFILE_CRITICAL_SECTIONS
{
    m_Flags.zero();
    // get page size
    SYSTEM_INFO sys_inf;
    GetSystemInfo(&sys_inf);
    dwAllocGranularity = sys_inf.dwAllocationGranularity;
    m_iLockRescan = 0;
    dwOpenCounter = 0;
}

CLocatorAPI::~CLocatorAPI()
{
    VERIFY(0 == m_iLockRescan);
    _dump_open_files(1);
}

// Set while this thread allocates with the exclusive file lock held
static thread_local bool file_add_allocates = false;

void CLocatorAPI::unlock_failed_file_add()
{
    if (!file_add_allocates)
        return;
    file_add_allocates = false;
    m_files_lock.ReleaseExclusive();
}

void CLocatorAPI::Register(LPCSTR name, u32 vfs, u32 crc, u32 ptr, u32 size_real, u32 size_compressed, u32 modif)
{
    //Msg("Register[%d] [%s]",vfs,name);
    string_path temp_file_name;
    xr_strcpy(temp_file_name, sizeof(temp_file_name), name);
    xr_strlwr(temp_file_name);

    // Register file
    file desc;
    // desc.name = xr_strlwr(xr_strdup(name));
    desc.name = temp_file_name;
    desc.vfs = vfs;
    desc.crc = crc;
    desc.ptr = ptr;
    desc.size_real = size_real;
    desc.size_compressed = size_compressed;
    desc.modif = modif & (~u32(0x3));
    // Msg("registering file %s - %d", name, size_real);
    // if file already exist - update info
    check_pathes();
    // Keep file and parent-folder registration atomic. Do not call exist()
    // here: it would acquire this nonrecursive SRW lock again.
    xrSRWLockGuard guard(m_files_lock);
    RegisterLocked(desc);
}

void CLocatorAPI::RegisterLocked(file desc)
{
    LPCSTR temp_file_name = desc.name;
    {
        files_it I = m_files.find(desc);
        if (I != m_files.end())
        {
            //. Msg("-- file already scanned [%s]", I->name);
            desc.name = I->name;

            // sad but true, performance option
            // correct way is to erase and then insert new record:
            const_cast<file&>(*I) = desc;
            return;
        }
        else
        {
            file_add_allocates = true;
            desc.name = xr_strdup(desc.name);
        }

        // otherwise insert file
        m_files.insert(desc);
    }

    // Try to register folder(s)
    string_path temp;
    xr_strcpy(temp, sizeof(temp), temp_file_name);
    string_path path;
    string_path folder;
    u32 vfs_id = desc.vfs;
    const bool init = !m_Flags.is(flReady);
    while (temp[0] && temp[1])
    {
        _splitpath_s(temp, path, sizeof(path), folder, sizeof(folder), nullptr, 0, nullptr, 0);
        xr_strcat(path, folder);
        if (file_find_it_nolock(path) == m_files.end())
        {
            desc.name = xr_strdup(path);
            desc.vfs = vfs_id;
            desc.ptr = 0;
            desc.size_real = 0;
            desc.size_compressed = 0;
            desc.modif = u32(-1);
            m_files.insert(desc);
        }
        // during FS init every registered folder already has its parents (later, file_rename and unloads can break that)
        else if (init && xr_strcmp(path, temp_file_name))
            break;
        xr_strcpy(temp, sizeof(temp), path);
        if (xr_strlen(temp))
            temp[xr_strlen(temp) - 1] = 0;
        vfs_id = 0xffffffff;
    }
    file_add_allocates = false;
}

IReader* open_chunk(void* ptr, u32 ID)
{
    BOOL res;
    u32 dwType, dwSize;
    DWORD read_byte;
    u32 pt = SetFilePointer(ptr, 0, 0, FILE_BEGIN);
    VERIFY(pt != INVALID_SET_FILE_POINTER);
    while (true)
    {
        res = ReadFile(ptr, &dwType, 4, &read_byte, 0);
        if (read_byte == 0)
            return NULL;
        //. VERIFY(res&&(read_byte==4));

        res = ReadFile(ptr, &dwSize, 4, &read_byte, 0);
        if (read_byte == 0)
            return NULL;
        //. VERIFY(res&&(read_byte==4));

        if ((dwType & (~CFS_CompressMark)) == ID)
        {
            u8* src_data = xr_alloc<u8>(dwSize);
            res = ReadFile(ptr, src_data, dwSize, &read_byte, 0);
            VERIFY(res && (read_byte == dwSize));
            if (dwType & CFS_CompressMark)
            {
                BYTE* dest;
                unsigned dest_sz;
                // if (g_temporary_stuff)
                // g_temporary_stuff (src_data,dwSize,src_data);
                _decompressLZ(&dest, &dest_sz, src_data, dwSize);
                xr_free(src_data);
                return xr_new<CTempReader>(dest, dest_sz, 0);
            }
            else
            {
                return xr_new<CTempReader>(src_data, dwSize, 0);
            }
        }
        else
        {
            pt = SetFilePointer(ptr, dwSize, 0, FILE_CURRENT);
            if (pt == INVALID_SET_FILE_POINTER)
                return 0;
        }
    }
    return 0;
};

void CLocatorAPI::LoadArchive(archive& A, LPCSTR entrypoint)
{
    // Create base path
    string_path fs_entry_point;
    fs_entry_point[0] = 0;
    if (A.header)
    {
        shared_str read_path = A.header->r_string("header", "entry_point");
        if (0 == stricmp(read_path.c_str(), "gamedata"))
        {
            read_path = "$fs_root$";
            PathPairIt P = pathes.find(read_path.c_str());
            if (P != pathes.end())
            {
                FS_Path* root = P->second;
                // R_ASSERT3 (root, "path not found ", read_path.c_str());
                xr_strcpy(fs_entry_point, sizeof(fs_entry_point), root->m_Path);
            }
            xr_strcat(fs_entry_point, "gamedata\\");
        }
        else
        {
            string256 alias_name;
            alias_name[0] = 0;
            R_ASSERT2(*read_path.c_str() == '$', read_path.c_str());

            int count = sscanf(read_path.c_str(), "%[^\\]s", alias_name);
            R_ASSERT2(count == 1, read_path.c_str());

            PathPairIt P = pathes.find(alias_name);

            if (P != pathes.end())
            {
                FS_Path* root = P->second;
                // R_ASSERT3 (root, "path not found ", alias_name);
                xr_strcpy(fs_entry_point, sizeof(fs_entry_point), root->m_Path);
            }
            xr_strcat(fs_entry_point, sizeof(fs_entry_point), read_path.c_str() + xr_strlen(alias_name) + 1);
        }
    }
    else
    {
        R_ASSERT2(0, "unsupported");
        xr_strcpy(fs_entry_point, sizeof(fs_entry_point), A.path.c_str());
        if (strext(fs_entry_point))
            *strext(fs_entry_point) = 0;
    }
    if (entrypoint)
        xr_strcpy(fs_entry_point, sizeof(fs_entry_point), entrypoint);

    // DUMMY_STUFF *g_temporary_stuff_subst = NULL;
    //
    // if(strstr(A.path.c_str(),".xdb"))
    // {
    // g_temporary_stuff_subst = g_temporary_stuff;
    // g_temporary_stuff = NULL;
    // }

    // Read FileSystem
    A.open();
    IReader* hdr = open_chunk(A.hSrcFile, 1);
    R_ASSERT(hdr);
    RStringVec fv;
    while (!hdr->eof())
    {
        string_path name, full;
        string1024 buffer_start;
        u16 buffer_size = hdr->r_u16();
        VERIFY(buffer_size < sizeof(name) + 4 * sizeof(u32));
        VERIFY(buffer_size < sizeof(buffer_start));
        u8* buffer = (u8*)&*buffer_start;
        hdr->r(buffer, buffer_size);

        u32 size_real = *(u32*)buffer;
        buffer += sizeof(size_real);

        u32 size_compr = *(u32*)buffer;
        buffer += sizeof(size_compr);

        u32 crc = *(u32*)buffer;
        buffer += sizeof(crc);

        u32 name_length = buffer_size - 4 * sizeof(u32);
        Memory.mem_copy(name, buffer, name_length);
        name[name_length] = 0;
        buffer += buffer_size - 4 * sizeof(u32);

        u32 ptr = *(u32*)buffer;
        buffer += sizeof(ptr);

        strconcat(sizeof(full), full, fs_entry_point, name);

        Register(full, A.vfs_idx, crc, ptr, size_real, size_compr, 0);
    }
    hdr->close();

    // if(g_temporary_stuff_subst)
    // g_temporary_stuff = g_temporary_stuff_subst;
}

void CLocatorAPI::archive::open()
{
    // Open the file
    if (hSrcFile && hSrcMap)
        return;

    hSrcFile = CreateFile(*path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, 0, OPEN_EXISTING, 0, 0);
    R_ASSERT(hSrcFile != INVALID_HANDLE_VALUE);
    hSrcMap = CreateFileMapping(hSrcFile, 0, PAGE_READONLY, 0, 0, 0);
    R_ASSERT(hSrcMap != NULL);
    mapping = xr_make_shared_with_deleter(hSrcMap, [](void* handle)
                                          {
                                              CloseHandle(handle);
                                          });
    size = GetFileSize(hSrcFile, 0);
    R_ASSERT(size > 0);
}

void CLocatorAPI::archive::close()
{
    hSrcMap = NULL;
    mapping.reset();
    CloseHandle(hSrcFile);
    hSrcFile = NULL;
}

void CLocatorAPI::ProcessArchive(LPCSTR _path)
{
    // find existing archive
    shared_str path = _path;

    for (archives_it it = m_archives.begin(); it != m_archives.end(); ++it)
        if (it->path == path)
            return;

    {
        xrSRWLockGuard guard(m_files_lock);
        m_archives.push_back(archive());
    }
    archive& A = m_archives.back();
    A.vfs_idx = m_archives.size() - 1;
    A.path = path;

    A.open();

    // Read header
    BOOL bProcessArchiveLoading = TRUE;

    // DUMMY_STUFF *g_temporary_stuff_subst = NULL;
    // g_temporary_stuff_subst = g_temporary_stuff;
    // g_temporary_stuff = NULL;

    IReader* hdr = open_chunk(A.hSrcFile, CFS_HeaderChunkID);
    if (hdr)
    {
        A.header = xr_new<CInifile>(hdr, "archive_header");
        hdr->close();
        bProcessArchiveLoading = A.header->r_bool("header", "auto_load");
    }
    // g_temporary_stuff = g_temporary_stuff_subst;

    if (bProcessArchiveLoading || Core.ParamsData.test(ECoreParams::auto_load_arch))
        LoadArchive(A);
    else
        A.close();
}

void CLocatorAPI::unload_archive(CLocatorAPI::archive& A)
{
    xr_vector<LPSTR> removed;
    {
        xrSRWLockGuard guard(m_files_lock);
        files_it I = m_files.begin();
        while (I != m_files.end())
        {
            if (I->vfs == A.vfs_idx)
            {
                removed.push_back(LPSTR(I->name));
                I = m_files.erase(I);
            }
            else
            {
                ++I;
            }
        }
        // In-flight opens and streams retain shared ownership of the mapping.
        A.close();
    }
    // Logging and freeing names need not block every file lookup.
    for (LPSTR name : removed)
    {
#ifndef MASTER_GOLD
        Msg("unregistering file [%s]", name);
#endif // #ifndef MASTER_GOLD
        xr_free(name);
    }
}

bool CLocatorAPI::load_all_unloaded_archives()
{
    archives_it it = m_archives.begin();
    archives_it it_e = m_archives.end();
    bool res = false;
    for (; it != it_e; ++it)
    {
        archive& A = *it;
        if (A.hSrcFile == NULL)
        {
            LoadArchive(A);
            res = true;
        }
    }
    return res;
}

IC bool pred_str_ff(const _finddata_t& x, const _finddata_t& y)
{
    return xr_strcmp(x.name, y.name) < 0;
}

bool ignore_name(const char* _name)
{
    // ignore windows hidden thumbs.db
    if (0 == strcmp(_name, "Thumbs.db"))
        return true;

    // ignore processing ".svn" folders
    return (_name[0] == '.' && _name[1] == 's' && _name[2] == 'v' && _name[3] == 'n' && _name[4] == 0);
}

// we need to check for file existance
// because Unicode file names can
// be interpolated by FindNextFile()

bool ignore_path(const char* _path)
{
    // FILE_FLAG_BACKUP_SEMANTICS: Windows doesn't open a folder without it, and the rescan would leave out every subfolder
    HANDLE h = CreateFile(_path, 0, 0, NULL, OPEN_EXISTING,
                          FILE_ATTRIBUTE_READONLY | FILE_FLAG_NO_BUFFERING | FILE_FLAG_BACKUP_SEMANTICS, NULL);

    if (h != INVALID_HANDLE_VALUE)
    {
        CloseHandle(h);
        return false;
    }
    else
        return true;
}

// the conversion _findfirst does
static __time64_t filetime_to_time_t(const FILETIME& ft)
{
    if (!ft.dwLowDateTime && !ft.dwHighDateTime)
        return -1;
    SYSTEMTIME utc, local;
    if (!FileTimeToSystemTime(&ft, &utc) || !SystemTimeToTzSpecificLocalTime(nullptr, &utc, &local))
        return -1;
    tm t = {};
    t.tm_year = local.wYear - 1900;
    t.tm_mon = local.wMonth - 1;
    t.tm_mday = local.wDay;
    t.tm_hour = local.wHour;
    t.tm_min = local.wMinute;
    t.tm_sec = local.wSecond;
    t.tm_isdst = -1;
    return _mktime64(&t);
}

namespace
{
    // Only read directories on workers. The caller still applies the sorted depth-first
    // order, including archive overrides, regardless of which listing finishes first.
    struct DirectoryScan
    {
        struct Folder
        {
            DirectoryScan* scan;
            xr_string path;
            std::vector<_finddata_t> files;
            std::vector<Folder> children;
            PTP_WORK work = nullptr;
            bool found = false;
            bool ignored = false;

            Folder(DirectoryScan* scan, LPCSTR path) : scan(scan), path(path) {}
        };

        const bool recursive;
        const bool check;
        PTP_POOL pool = nullptr;
        TP_CALLBACK_ENVIRON environment;

        DirectoryScan(bool recursive, bool check) : recursive(recursive), check(check) {}

        ~DirectoryScan()
        {
            if (pool)
            {
                DestroyThreadpoolEnvironment(&environment);
                CloseThreadpool(pool);
            }
        }

        static void CALLBACK readAhead(PTP_CALLBACK_INSTANCE, void* context, PTP_WORK)
        {
            auto& folder = *static_cast<Folder*>(context);
            folder.scan->read(folder);
        }

        void read(Folder& folder)
        {
            string_path pattern;
            strconcat(sizeof(pattern), pattern, folder.path.c_str(), "*.*");
            WIN32_FIND_DATAA fd;
            HANDLE handle = FindFirstFileExA(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
            if (handle == INVALID_HANDLE_VALUE)
                return;
            folder.found = true;
            do
            {
                if (!_stricmp(fd.cFileName, ".xrignore"))
                {
                    folder.ignored = true;
                    break;
                }
                const bool dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) || ignore_name(fd.cFileName) ||
                    (dir && (!recursive || !strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, ".."))))
                    continue;
                if (check)
                {
                    string1024 full;
                    strconcat(sizeof(full), full, folder.path.c_str(), fd.cFileName);
                    if (ignore_path(full))
                        continue;
                }
                auto& entry = folder.files.emplace_back();
                entry.attrib = fd.dwFileAttributes;
                entry.size = fd.nFileSizeLow;
                entry.time_write = filetime_to_time_t(fd.ftLastWriteTime);
                xr_strcpy(entry.name, sizeof(entry.name), fd.cFileName);
            } while (FindNextFileA(handle, &fd));
            FindClose(handle);
            if (folder.ignored)
                return;

            std::sort(folder.files.begin(), folder.files.end(), pred_str_ff);
            for (const auto& entry : folder.files)
            {
                if (!(entry.attrib & _A_SUBDIR))
                    continue;
                string_path child;
                strconcat(sizeof(child), child, folder.path.c_str(), entry.name, "\\");
                folder.children.emplace_back(this, xr_strlwr(child));
            }

            // Only the root creates the pool, before it submits the first work.
            if (!pool && !folder.children.empty() && !folder.work)
            {
                pool = CreateThreadpool(nullptr);
                if (pool)
                {
                    SetThreadpoolThreadMaximum(pool, std::clamp(std::thread::hardware_concurrency(), 2u, 8u));
                    InitializeThreadpoolEnvironment(&environment);
                    SetThreadpoolCallbackPool(&environment, pool);
                }
            }
            // No vector growth after publishing child addresses. Workers never wait for children.
            if (pool)
                for (auto& child : folder.children)
                {
                    child.work = CreateThreadpoolWork(readAhead, &child, &environment);
                    if (child.work)
                        SubmitThreadpoolWork(child.work);
                }
        }
    };
}

bool CLocatorAPI::Recurse(const char* path)
{
    DirectoryScan scan(!bNoRecurse, m_Flags.test(flNeedCheck) != 0);
    DirectoryScan::Folder root(&scan, path);
    struct LooseFile
    {
        xr_string name;
        u32 size, time;
    };
    std::vector<LooseFile> batch;
    batch.reserve(256);
    auto flush = [&]
    {
        if (batch.empty())
            return;
        check_pathes();
        xrSRWLockGuard guard(m_files_lock);
        for (const auto& f : batch)
            RegisterLocked({f.name.c_str(), 0xffffffff, 0, 0, f.size, f.size, f.time & ~3u});
        batch.clear();
    };
    auto add = [&](LPCSTR name, u32 size, u32 time)
    {
        batch.push_back({name, size, time});
        if (batch.size() == 256)
            flush();
    };

    auto visit = [&](auto& self, DirectoryScan::Folder& folder) -> void
    {
        const size_t archives = m_archives.size();
        if (folder.work)
        {
            WaitForThreadpoolWorkCallbacks(folder.work, FALSE);
            CloseThreadpoolWork(folder.work);
        }
        else
            scan.read(folder); // root or work allocation failed
        if (!folder.found || folder.ignored)
            return;

        auto child = folder.children.begin();
        for (const auto& entry : folder.files)
        {
            if (entry.attrib & _A_SUBDIR)
            {
                add(child->path.c_str(), entry.size, u32(entry.time_write));
                self(self, *child);
                ++child;
                continue;
            }

            string_path name;
            strconcat(sizeof(name), name, folder.path.c_str(), entry.name);
            xr_strlwr(name);
            LPCSTR ext = strext(name);
            if (ext && (!strncmp(ext, ".db", 3) || !strncmp(ext, ".xdb", 4)))
            {
                flush();
                ProcessArchive(name);
            }
            else
                add(name, entry.size, u32(entry.time_write));
        }
        if (!folder.path.empty())
        {
            string_path name;
            xr_strcpy(name, folder.path.c_str());
            add(xr_strlwr(name), 0, 0);
        }
        if (scan.recursive && !m_Flags.is(flReady))
            m_init_scanned[folder.path] = archives;
        std::vector<_finddata_t>().swap(folder.files);
        std::vector<DirectoryScan::Folder>().swap(folder.children);
    };
    visit(visit, root);
    flush();
    return root.found;
}

// true if an archive with index >= first_archive registered a file or folder under path (loose files then need a rescan to win again)
bool CLocatorAPI::archives_touch(LPCSTR path, size_t first_archive)
{
    if (first_archive >= m_archives.size())
        return false;
    string_path prefix;
    xr_strcpy(prefix, sizeof(prefix), path);
    xr_strlwr(prefix);
    const size_t len = xr_strlen(prefix);
    file desc;
    desc.name = prefix;
    xrSRWLockGuard guard(m_files_lock, true);
    for (files_it it = m_files.lower_bound(desc); it != m_files.end() && 0 == strncmp(it->name, prefix, len); ++it)
        if (it->vfs != 0xffffffff && it->vfs >= first_archive)
            return true;
    return false;
}

bool file_handle_internal(LPCSTR file_name, u32& size, int& file_handle);
void* FileDownload(LPCSTR file_name, const int& file_handle, u32& file_size);

/*void CLocatorAPI::setup_fs_path(LPCSTR fs_name, string_path& fs_path)
{
    xr_strcpy(fs_path, fs_name ? fs_name : "");
    LPSTR slash = strrchr(fs_path, '\\');
    if (!slash)
        slash = strrchr(fs_path, '/');
    if (!slash)
    {
        xr_strcpy(fs_path, "");
        return;
    }

    *(slash + 1) = 0;
}*/

static void searchForFsltx(const char* fs_name, string_path& fsltxPath)
{
    const char* realFsltxName = nullptr;
    if (fs_name)
    {
        realFsltxName = fs_name;
    }
    else
    {
        realFsltxName = FSLTX;
    }

    //try in working dir
    if (std::filesystem::exists(realFsltxName))
    {
        xr_strcpy(fsltxPath, realFsltxName);
        return;
    }

    auto tryPathFunc = [realFsltxName](std::filesystem::path possibleLocationFsltx,
                                       string_path& fsltxPath) -> bool
    {
        possibleLocationFsltx.append(realFsltxName);

        if (std::filesystem::exists(possibleLocationFsltx))
        {
            xr_strcpy(fsltxPath, possibleLocationFsltx.generic_string().c_str());
            return true;
        }
        return false;
    };

    //try parent directory
    if (tryPathFunc("../", fsltxPath))
        return;

    //same for application path (fix for launching the game from discord)
    if (tryPathFunc(Core.ApplicationPath, fsltxPath))
        return;

    //parent directory again
    std::filesystem::path test_path;
    test_path.assign(Core.ApplicationPath);
    test_path.append("../");

    if (tryPathFunc(test_path, fsltxPath))
        return;
}

IReader* CLocatorAPI::setup_fs_ltx(LPCSTR fs_name)
{
    string_path fs_path;
    memset(fs_path, 0, sizeof(fs_path));
    searchForFsltx(fs_name, fs_path);
    CHECK_OR_EXIT(fs_path[0] != 0,
                  make_string("Cannot find fsltx file: \"%s\"\nCheck your working directory", fs_name));
    xr_strlwr(fs_path);
    fsRoot = fs_path;
    fsRoot = std::filesystem::absolute(fsRoot);
    fsRoot = fsRoot.parent_path();

    Msg("using fs-ltx %s", fs_path);

    int file_handle;
    u32 file_size;
    IReader* result = nullptr;
    CHECK_OR_EXIT(file_handle_internal(fs_path, file_size, file_handle),
                  make_string("Cannot open file \"%s\".\nCheck your working folder.", fs_name));

    void* buffer = FileDownload(fs_path, file_handle, file_size);
    result = new CTempReader(buffer, (int)file_size, 0);

#ifdef DEBUG
    if (result && m_Flags.is(flBuildCopy | flReady))
        copy_file_to_build(result, fs_path);
#endif // DEBUG

    if (m_Flags.test(flDumpFileActivity))
        _register_open_file(result, fs_path);

    return (result);
}

void CLocatorAPI::_initialize(u32 flags, LPCSTR target_folder, LPCSTR fs_name)
{
    char _delimiter = '|'; //','
    if (m_Flags.is(flReady))
        return;
    CTimer t;
    t.Start();
    Log("Initializing File System...");
    size_t M1 = Memory.mem_usage();

    m_Flags.set(flags, TRUE);

    // scan root directory
    bNoRecurse = TRUE;
    string4096 buf;

    // append application path
    if (m_Flags.is(flScanAppRoot))
        append_path("$app_root$", Core.ApplicationPath, nullptr, FALSE);

    //-----------------------------------------------------------
    // append application data path
    // target folder
    if (m_Flags.is(flTargetFolderOnly))
    {
        append_path("$target_folder$", target_folder, nullptr, TRUE);
    }
    else
    {
        IReader* pFSltx = setup_fs_ltx(fs_name);
        // append all pathes
        string_path id, root, add, def, capt;
        const char *lp_add, *lp_def, *lp_capt;
        string16 b_v;
        string4096 temp;

        while (!pFSltx->eof())
        {
            pFSltx->r_string(buf, sizeof(buf));
            if (buf[0] == ';')
                continue;

            _GetItem(buf, 0, id, '=');

            if (!m_Flags.is(flBuildCopy) && (0 == xr_strcmp(id, "$build_copy$")))
                continue;

            _GetItem(buf, 1, temp, '=');
            int cnt = _GetItemCount(temp, _delimiter);
            R_ASSERT2(cnt >= 3, temp);
            u32 fl = 0;
            _GetItem(temp, 0, b_v, _delimiter);

            if (CInifile::IsBOOL(b_v))
                fl |= FS_Path::flRecurse;

            _GetItem(temp, 1, b_v, _delimiter);
            if (CInifile::IsBOOL(b_v))
                fl |= FS_Path::flNotif;

            _GetItem(temp, 2, root, _delimiter);
            _GetItem(temp, 3, add, _delimiter);
            _GetItem(temp, 4, def, _delimiter);
            _GetItem(temp, 5, capt, _delimiter);
            xr_strlwr(id);

            xr_strlwr(root);
            lp_add = (cnt >= 4) ? xr_strlwr(add) : nullptr;
            lp_def = (cnt >= 5) ? def : nullptr;
            lp_capt = (cnt >= 6) ? capt : nullptr;

            auto p_it = pathes.find(root);

            if (p_it == pathes.end() && xr_strcmp(root, "$fs_root$") == 0)
            {
                //Old good fsltx
                //replace root with predefined path
                //xr_strcpy(root, fsRoot.generic_string().c_str());
                FS_Path* P = new FS_Path(fsRoot.generic_string().c_str(), nullptr, nullptr, nullptr, 0);
                pathes.insert(std::make_pair(xr_strdup("$fs_root$"), P));
                p_it = pathes.find(root);
            }

            FS_Path* P = new FS_Path((p_it != pathes.end()) ? p_it->second->m_Path : root, lp_add, lp_def, lp_capt, fl);
            bNoRecurse = !(fl & FS_Path::flRecurse);
            // a folder already scanned recursively is not scanned again, unless an archive registered since its scan began has entries under it
            auto scanned = m_init_scanned.find(P->m_Path);
            if (scanned == m_init_scanned.end() || archives_touch(P->m_Path, scanned->second))
                Recurse(P->m_Path);
            auto I = pathes.insert(std::make_pair(xr_strdup(id), P));
#ifndef DEBUG
            m_Flags.set(flCacheFiles, FALSE);
#endif // DEBUG

            //CHECK_OR_EXIT		(I.second,"The file 'fsgame.ltx' is corrupted (it contains duplicated lines).\nPlease reinstall the game or fix the problem manually.");
        }
        r_close(pFSltx);
        R_ASSERT(path_exist("$app_data_root$"));
    };
    m_init_scanned.clear();

    Msg("File System Ready...");
    size_t M2 = Memory.mem_usage();
    if (M1 && M2)
        Msg("FS: %d files cached %d archives, %lldKb memory used.", m_files.size(), m_archives.size(), (M2 - M1) / 1024);
    else
        Msg("FS: %d files cached %d archives, memory used unavailable.", m_files.size(), m_archives.size());

    m_Flags.set(flReady, TRUE);

    Msg("Init FileSystem %f sec", t.GetElapsed_sec());
    //-----------------------------------------------------------
    if (Core.ParamsData.test(ECoreParams::overlaypath))
    {
        string1024 c_newAppPathRoot;
        sscanf(strstr(Core.Params, "-overlaypath ") + 13, "%[^ ] ", c_newAppPathRoot);
        FS_Path* pLogsPath = FS.get_path("$logs$");
        FS_Path* pAppdataPath = FS.get_path("$app_data_root$");

        if (pLogsPath)
            pLogsPath->_set_root(c_newAppPathRoot);
        if (pAppdataPath)
        {
            pAppdataPath->_set_root(c_newAppPathRoot);
            rescan_path(pAppdataPath->m_Path, pAppdataPath->m_Flags.is(FS_Path::flRecurse));
        }
    }

    //-----------------------------------------------------------

    if (!Core.ParamsData.test(ECoreParams::nolog))
    {
        xrLogger::OpenLogFile();
    }
}

void CLocatorAPI::_destroy()
{
    xrLogger::CloseLog();

    {
        xrSRWLockGuard guard(m_files_lock);
        for (files_it I = m_files.begin(); I != m_files.end(); I++)
        {
            char* str = LPSTR(I->name);
            xr_free(str);
        }
        m_files.clear();
    }
    for (PathPairIt p_it = pathes.begin(); p_it != pathes.end(); p_it++)
    {
        char* str = LPSTR(p_it->first);
        xr_free(str);
        xr_delete(p_it->second);
    }
    pathes.clear();
    for (archives_it a_it = m_archives.begin(); a_it != m_archives.end(); a_it++)
    {
        xr_delete(a_it->header);
        a_it->close();
    }
    m_archives.clear();
}

const CLocatorAPI::file* CLocatorAPI::exist(const char* fn)
{
    check_pathes();
    xrSRWLockGuard guard(m_files_lock, true);
    files_it it = file_find_it_nolock(fn);
    return (it != m_files.end()) ? &(*it) : 0;
}

const CLocatorAPI::file* CLocatorAPI::exist(const char* path, const char* name)
{
    string_path temp;
    update_path(temp, path, name);
    return exist(temp);
}

const CLocatorAPI::file* CLocatorAPI::exist(string_path& fn, LPCSTR path, LPCSTR name)
{
    update_path(fn, path, name);
    return exist(fn);
}

const CLocatorAPI::file* CLocatorAPI::exist(string_path& fn, LPCSTR path, LPCSTR name, LPCSTR ext)
{
    string_path nm;
    strconcat(sizeof(nm), nm, name, ext);
    update_path(fn, path, nm);
    return exist(fn);
}

xr_vector<char*>* CLocatorAPI::file_list_open(const char* initial, const char* folder, u32 flags)
{
    string_path N;
    R_ASSERT(initial && initial[0]);
    update_path(N, initial, folder);
    return file_list_open(N, flags);
}

xr_vector<char*>* CLocatorAPI::file_list_open(const char* _path, u32 flags)
{
    R_ASSERT(_path);
    VERIFY(flags);
    // проверить нужно ли пересканировать пути
    check_pathes();

    string_path N;

    if (path_exist(_path))
        update_path(N, _path, "");
    else
        xr_strcpy(N, sizeof(N), _path);

    file desc;
    desc.name = N;
    xrSRWLockGuard guard(m_files_lock, true);
    files_it I = m_files.find(desc);
    if (I == m_files.end())
        return 0;

    xr_vector<char*>* dest = xr_new<xr_vector<char*>>();

    size_t base_len = xr_strlen(N);
    for (++I; I != m_files.end(); I++)
    {
        const file& entry = *I;
        if (0 != strncmp(entry.name, N, base_len))
            break; // end of list
        const char* end_symbol = entry.name + xr_strlen(entry.name) - 1;
        if ((*end_symbol) != '\\')
        {
            // file
            if ((flags & FS_ListFiles) == 0)
                continue;

            const char* entry_begin = entry.name + base_len;
            if ((flags & FS_RootOnly) && strstr(entry_begin, "\\"))
                continue; // folder in folder
            dest->push_back(xr_strdup(entry_begin));
            LPSTR fname = dest->back();
            if (flags & FS_ClampExt)
                if (0 != strext(fname))
                    *strext(fname) = 0;
        }
        else
        {
            // folder
            if ((flags & FS_ListFolders) == 0)
                continue;
            const char* entry_begin = entry.name + base_len;

            if ((flags & FS_RootOnly) && (strstr(entry_begin, "\\") != end_symbol))
                continue; // folder in folder

            dest->push_back(xr_strdup(entry_begin));
        }
    }
    return dest;
}

void CLocatorAPI::file_list_close(xr_vector<char*>*& lst)
{
    if (lst)
    {
        for (xr_vector<char*>::iterator I = lst->begin(); I != lst->end(); I++)
            xr_free(*I);
        xr_delete(lst);
    }
}

int CLocatorAPI::file_list(FS_FileSet& dest, LPCSTR path, u32 flags, LPCSTR mask)
{
    R_ASSERT(path);
    VERIFY(flags);
    // проверить нужно ли пересканировать пути
    check_pathes();

    string_path N;
    if (path_exist(path))
        update_path(N, path, "");
    else
        xr_strcpy(N, sizeof(N), path);

    file desc;
    desc.name = N;
    xrSRWLockGuard guard(m_files_lock, true);
    files_it I = m_files.find(desc);
    if (I == m_files.end())
        return 0;

    SStringVec masks;
    _SequenceToList(masks, mask);
    BOOL b_mask = !masks.empty();

    size_t base_len = xr_strlen(N);
    for (++I; I != m_files.end(); ++I)
    {
        const file& entry = *I;
        if (0 != strncmp(entry.name, N, base_len))
            break; // end of list
        LPCSTR end_symbol = entry.name + xr_strlen(entry.name) - 1;
        if ((*end_symbol) != '\\')
        {
            // file
            if ((flags & FS_ListFiles) == 0)
                continue;
            LPCSTR entry_begin = entry.name + base_len;
            if ((flags & FS_RootOnly) && strstr(entry_begin, "\\"))
                continue; // folder in folder
            // check extension
            if (b_mask)
            {
                bool bOK = false;
                for (SStringVecIt it = masks.begin(); it != masks.end(); it++)
                {
                    if (PatternMatch(entry_begin, it->c_str()))
                    {
                        bOK = true;
                        break;
                    }
                }
                if (!bOK)
                    continue;
            }
            FS_File file;
            if (flags & FS_ClampExt)
                file.name = EFS.ChangeFileExt(entry_begin, "");
            else
                file.name = entry_begin;
            u32 fl = (entry.vfs != 0xffffffff ? FS_File::flVFS : 0);
            file.size = entry.size_real;
            file.time_write = entry.modif;
            file.attrib = fl;
            dest.insert(file);
        }
        else
        {
            // folder
            if ((flags & FS_ListFolders) == 0)
                continue;
            LPCSTR entry_begin = entry.name + base_len;

            if ((flags & FS_RootOnly) && (strstr(entry_begin, "\\") != end_symbol))
                continue; // folder in folder
            u32 fl = FS_File::flSubDir | (entry.vfs ? FS_File::flVFS : 0);
            dest.insert(FS_File(entry_begin, entry.size_real, entry.modif, fl));
        }
    }
    return dest.size();
}

void CLocatorAPI::check_cached_files(LPSTR fname, const u32& fname_size, const file& desc, LPCSTR& source_name)
{
    string_path fname_copy;
    if (pathes.size() <= 1)
        return;

    if (!path_exist("$server_root$"))
        return;

    LPCSTR path_base = get_path("$server_root$")->m_Path;
    u32 len_base = xr_strlen(path_base);
    LPCSTR path_file = fname;
    u32 len_file = xr_strlen(path_file);
    if (len_file <= len_base)
        return;

    if ((len_base == 1) && (*path_base == '\\'))
        len_base = 0;

    if (0 != memcmp(path_base, fname, len_base))
        return;

    BOOL bCopy = FALSE;

    string_path fname_in_cache;
    update_path(fname_in_cache, "$cache$", path_file + len_base);
    file cached_desc;
    bool cached = false;
    {
        check_pathes();
        xrSRWLockGuard guard(m_files_lock, true);
        files_it fit = file_find_it_nolock(fname_in_cache);
        if (fit != m_files.end())
        {
            cached_desc = *fit;
            cached_desc.name = fname_in_cache;
            cached = true;
        }
    }
    if (cached)
    {
        const file& fc = cached_desc;
        if ((fc.size_real == desc.size_real) && (fc.modif == desc.modif))
        {
            // use
        }
        else
        {
            // copy & use
            Msg("copy: db[%X],cache[%X] - '%s', ", desc.modif, fc.modif, fname);
            bCopy = TRUE;
        }
    }
    else
    {
        // copy & use
        bCopy = TRUE;
    }

    // copy if need
    if (bCopy)
    {
        IReader* _src;
        if (desc.size_real < 256 * 1024)
            _src = xr_new<CFileReader>(fname);
        else
            _src = xr_new<CVirtualFileReader>(fname);
        IWriter* _dst = xr_new<CFileWriter>(fname_in_cache, false);
        _dst->w(_src->pointer(), _src->length());
        xr_delete(_dst);
        xr_delete(_src);
        set_file_age(fname_in_cache, desc.modif);
        Register(fname_in_cache, 0xffffffff, 0, 0, desc.size_real, desc.size_real, desc.modif);
    }

    // Use
    source_name = &fname_copy[0];
    xr_strcpy(fname_copy, sizeof(fname_copy), fname);
    xr_strcpy(fname, fname_size, fname_in_cache);
}

void CLocatorAPI::file_from_cache_impl(IReader*& R, LPSTR fname, const file& desc)
{
    if (desc.size_real < 16 * 1024)
    {
        R = xr_new<CFileReader>(fname);
        return;
    }

    R = xr_new<CVirtualFileReader>(fname);
}

void CLocatorAPI::file_from_cache_impl(CStreamReader*& R, LPSTR fname, const file& desc)
{
    CFileStreamReader* r = xr_new<CFileStreamReader>();
    r->construct(fname, BIG_FILE_READER_WINDOW_SIZE);
    R = r;
}

template <typename T>
void CLocatorAPI::file_from_cache(T*& R, LPSTR fname, const u32& fname_size, const file& desc, LPCSTR& source_name)
{
#ifdef DEBUG
    if (m_Flags.is(flCacheFiles))
        check_cached_files(fname, fname_size, desc, source_name);
#endif // DEBUG

    file_from_cache_impl(R, fname, desc);
}

void CLocatorAPI::file_from_archive(IReader*& R, LPCSTR fname, const file_open_data& data)
{
    // Archived one
    const file& desc = data.desc;
    u32 start = (desc.ptr / dwAllocGranularity) * dwAllocGranularity;
    u32 end = (desc.ptr + desc.size_compressed) / dwAllocGranularity;
    if ((desc.ptr + desc.size_compressed) % dwAllocGranularity)
        end += 1;
    end *= dwAllocGranularity;
    if (end > data.archive_size)
        end = data.archive_size;
    u32 sz = (end - start);
    u8* ptr = (u8*)MapViewOfFile(data.mapping.get(), FILE_MAP_READ, 0, start, sz);
    VERIFY3(ptr, "cannot create file mapping on file", fname);

    string512 temp;
    xr_sprintf(temp, sizeof(temp), "%s:%s", data.archive_path, fname);

#ifdef FS_DEBUG
    register_file_mapping(ptr, sz, temp);
#endif // DEBUG

    u32 ptr_offs = desc.ptr - start;
    if (desc.size_real == desc.size_compressed)
    {
        R = xr_new<CPackReader>(ptr, ptr + ptr_offs, desc.size_real);
        return;
    }

    // Compressed
    u8* dest = xr_alloc<u8>(desc.size_real);
    rtc_decompress(dest, desc.size_real, ptr + ptr_offs, desc.size_compressed);
    R = xr_new<CTempReader>(dest, desc.size_real, 0);
    UnmapViewOfFile(ptr);

#ifdef FS_DEBUG
    unregister_file_mapping(ptr, sz);
#endif // DEBUG
}

void CLocatorAPI::file_from_archive(CStreamReader*& R, LPCSTR fname, const file_open_data& data)
{
    const file& desc = data.desc;
    R_ASSERT2(
        desc.size_compressed == desc.size_real,
        make_string(
            "cannot use stream reading for compressed data %s, do not compress data to be streamed",
            fname));

    R = xr_new<CStreamReader>();
    R->construct(
        data.mapping.get(),
        desc.ptr,
        desc.size_compressed,
        data.archive_size,
        BIG_FILE_READER_WINDOW_SIZE,
        data.mapping);
}

void CLocatorAPI::copy_file_to_build(IWriter* W, IReader* r)
{
    W->w(r->pointer(), r->length());
}

void CLocatorAPI::copy_file_to_build(IWriter* W, CStreamReader* r)
{
    u32 buffer_size = r->length();
    u8* buffer = xr_alloc<u8>(buffer_size);
    r->r(buffer, buffer_size);
    W->w(buffer, buffer_size);
    xr_free(buffer);
    r->seek(0);
}

template <typename T>
void CLocatorAPI::copy_file_to_build(T*& r, LPCSTR source_name)
{
    string_path cpy_name;
    string_path e_cpy_name;
    FS_Path* P;
    //if (!(source_name==strstr(source_name,(P=get_path("$server_root$"))->m_Path)||
    // source_name==strstr(source_name,(P=get_path("$server_data_root$"))->m_Path)))
    // return;

    string_path fs_root;
    update_path(fs_root, "$fs_root$", "");
    LPCSTR const position = strstr(source_name, fs_root);
    if (position == source_name)
        update_path(cpy_name, "$build_copy$", source_name + xr_strlen(fs_root));
    else
        update_path(cpy_name, "$build_copy$", source_name);

    IWriter* W = w_open(cpy_name);
    if (!W)
    {
        Log("!Can't build:", source_name);
        return;
    }

    copy_file_to_build(W, r);
    w_close(W);
    set_file_age(cpy_name, get_file_age(source_name));
    if (!m_Flags.is(flEBuildCopy))
        return;

    LPCSTR ext = strext(cpy_name);
    if (!ext)
        return;

    IReader* R = 0;
    if (0 == xr_strcmp(ext, ".dds"))
    {
        P = get_path("$game_textures$");
        update_path(e_cpy_name, "$textures$", source_name + xr_strlen(P->m_Path));
        // tga
        *strext(e_cpy_name) = 0;
        xr_strcat(e_cpy_name, ".tga");
        r_close(R = r_open(e_cpy_name));
        // thm
        *strext(e_cpy_name) = 0;
        xr_strcat(e_cpy_name, ".thm");
        r_close(R = r_open(e_cpy_name));
        return;
    }

    if (0 == xr_strcmp(ext, ".ogg"))
    {
        P = get_path("$game_sounds$");
        update_path(e_cpy_name, "$sounds$", source_name + xr_strlen(P->m_Path));
        // wav
        *strext(e_cpy_name) = 0;
        xr_strcat(e_cpy_name, ".wav");
        r_close(R = r_open(e_cpy_name));
        // thm
        *strext(e_cpy_name) = 0;
        xr_strcat(e_cpy_name, ".thm");
        r_close(R = r_open(e_cpy_name));
        return;
    }

    if (0 == xr_strcmp(ext, ".object"))
    {
        xr_strcpy(e_cpy_name, sizeof(e_cpy_name), source_name);
        // object thm
        *strext(e_cpy_name) = 0;
        xr_strcat(e_cpy_name, ".thm");
        R = r_open(e_cpy_name);
        if (R)
            r_close(R);
    }
}

bool CLocatorAPI::check_for_file(LPCSTR path, LPCSTR _fname, string_path& fname, file_open_data& data)
{
    // проверить нужно ли пересканировать пути
    check_pathes();

    // correct path
    xr_strcpy(fname, _fname);
    xr_strlwr(fname);
    if (path && path[0])
        update_path(fname, path, fname);

    // Search entry
    file desc_f;
    desc_f.name = fname;

    xrSRWLockGuard guard(m_files_lock, true);
    files_it I = m_files.find(desc_f);
    if (I == m_files.end())
        return (false);

    data.desc = *I;
    // Bind the name to the caller's buffer, not to storage owned by the index.
    data.desc.name = fname;
    if (data.desc.vfs != 0xffffffff)
    {
        const archive& A = m_archives[data.desc.vfs];
        data.mapping = A.mapping;
        data.archive_size = A.size;
        xr_strcpy(data.archive_path, *A.path);
    }
    dwOpenCounter.fetch_add(1, std::memory_order_relaxed);
    return (true);
}

#include "..\xrGame\Actor_Flags.h"

template <typename T>
T* CLocatorAPI::r_open_impl(LPCSTR path, LPCSTR _fname)
{
    PROF_EVENT("r_open_impl", PROF_CAT(IO));
    T* R = 0;
    string_path fname;
    file_open_data data;
    LPCSTR source_name = &fname[0];

    if (!check_for_file(path, _fname, fname, data))
    {
        if (m_Flags.test(flPrintLTX))
            Log("Warning : Unable to find", _fname);
        return (0);
    }

    // OK, analyse
    if (0xffffffff == data.desc.vfs)
        file_from_cache(R, fname, sizeof(fname), data.desc, source_name);
    else
        file_from_archive(R, fname, data);

#ifdef DEBUG
    if (R && m_Flags.is(flBuildCopy | flReady))
        copy_file_to_build(R, source_name);
#endif // DEBUG

    if (m_Flags.test(flDumpFileActivity))
        _register_open_file(R, fname);

    return (R);
}

CStreamReader* CLocatorAPI::rs_open(LPCSTR path, LPCSTR _fname)
{
    return (r_open_impl<CStreamReader>(path, _fname));
}

IReader* CLocatorAPI::r_open(LPCSTR path, LPCSTR _fname)
{
    return (r_open_impl<IReader>(path, _fname));
}

IReader* CLocatorAPI::r_open_optional(LPCSTR _fname)
{
    string_path fname;
    file_open_data data;
    if (!check_for_file(0, _fname, fname, data))
        return (0);

    IReader* R = 0;
    if (0xffffffff != data.desc.vfs)
        file_from_archive(R, fname, data);
    else
    {
        u32 size;
        if (void* buffer = FileDownloadOptional(fname, size))
            R = xr_new<CTempReader>(buffer, size, 0);
    }

    if (R && m_Flags.test(flDumpFileActivity))
        _register_open_file(R, fname);

    return (R);
}

void CLocatorAPI::r_close(IReader*& fs)
{
    if (m_Flags.test(flDumpFileActivity))
        _unregister_open_file(fs);

    xr_delete(fs);
}

void CLocatorAPI::r_close(CStreamReader*& fs)
{
    if (m_Flags.test(flDumpFileActivity))
        _unregister_open_file(fs);

    fs->close();
}

IWriter* CLocatorAPI::w_open(LPCSTR path, LPCSTR _fname)
{
    string_path fname;
    xr_strcpy(fname, _fname);
    xr_strlwr(fname); //,".$");
    if (path && path[0])
        update_path(fname, path, fname);
    CFileWriter* W = xr_new<CFileWriter>(fname, false);
#ifdef _EDITOR
    if (!W->valid())
        xr_delete(W);
#endif
    return W;
}

IWriter* CLocatorAPI::w_open_optional(LPCSTR _fname, bool keep_failed)
{
    string_path fname;
    xr_strcpy(fname, _fname);
    xr_strlwr(fname);
    return xr_new<CFileWriter>(fname, false, true, keep_failed);
}

IWriter* CLocatorAPI::w_open_ex(LPCSTR path, LPCSTR _fname)
{
    string_path fname;
    xr_strcpy(fname, _fname);
    xr_strlwr(fname); //,".$");
    if (path && path[0])
        update_path(fname, path, fname);
    CFileWriter* W = xr_new<CFileWriter>(fname, true);
#ifdef _EDITOR
    if (!W->valid())
        xr_delete(W);
#endif
    return W;
}

bool CLocatorAPI::w_close(IWriter*& S)
{
    if (S)
    {
        R_ASSERT(S->fName.size());
        string_path fname;
        xr_strcpy(fname, sizeof(fname), S->fName.c_str());
        S->flush();
        // Only a CFileWriter has a file name
        const bool bReg = static_cast<CFileWriter*>(S)->close();
        xr_delete(S);

        struct _stat st;
        if (bReg && _stat(fname, &st) == 0)
        {
            Register(fname, 0xffffffff, 0, 0, st.st_size, st.st_size, (u32)st.st_mtime);
            return true;
        }

        // A failed write can delete the file, a file inside an archive stays listed
        if (!bReg && _stat(fname, &st) != 0 && errno == ENOENT)
        {
            xrSRWLockGuard guard(m_files_lock);
            const files_it I = file_find_it_nolock(fname);
            if (I != m_files.end() && I->vfs == 0xffffffff)
            {
                char* str = LPSTR(I->name);
                m_files.erase(I);
                xr_free(str);
            }
        }
    }
    return false;
}

CLocatorAPI::files_it CLocatorAPI::file_find_it_nolock(LPCSTR fname)
{
    file desc_f;
    string_path file_name;
    VERIFY(xr_strlen(fname) * sizeof(char) < sizeof(file_name));
    xr_strcpy(file_name, sizeof(file_name), fname);
    desc_f.name = file_name;
    // desc_f.name = xr_strlwr(xr_strdup(fname));
    files_it I = m_files.find(desc_f);
    // xr_free (desc_f.name);
    return (I);
}

BOOL CLocatorAPI::dir_delete(LPCSTR path, LPCSTR nm, BOOL remove_files)
{
    string_path fpath;
    if (path && path[0])
        update_path(fpath, path, nm);
    else
        xr_strcpy(fpath, sizeof(fpath), nm);

    files_set folders;
    files_it I;
    check_pathes();
    xrSRWLockGuard guard(m_files_lock);
    // remove files
    I = file_find_it_nolock(fpath);
    if (I != m_files.end())
    {
        size_t base_len = xr_strlen(fpath);
        for (; I != m_files.end();)
        {
            files_it cur_item = I;
            const file& entry = *cur_item;
            I = cur_item;
            I++;
            if (0 != strncmp(entry.name, fpath, base_len))
                break; // end of list
            const char* end_symbol = entry.name + xr_strlen(entry.name) - 1;
            if ((*end_symbol) != '\\')
            {
                // const char* entry_begin = entry.name+base_len;
                if (!remove_files)
                    return FALSE;
                unlink(entry.name);
                m_files.erase(cur_item);
            }
            else
            {
                folders.insert(entry);
            }
        }
    }
    // remove folders
    files_set::reverse_iterator r_it = folders.rbegin();
    for (; r_it != folders.rend(); r_it++)
    {
        const char* end_symbol = r_it->name + xr_strlen(r_it->name) - 1;
        if ((*end_symbol) == '\\')
        {
            _rmdir(r_it->name);
            m_files.erase(*r_it);
        }
    }
    return TRUE;
}

void CLocatorAPI::file_delete(LPCSTR path, LPCSTR nm)
{
    string_path fname;
    if (path && path[0])
        update_path(fname, path, nm);
    else
        xr_strcpy(fname, sizeof(fname), nm);

    check_pathes();
    xrSRWLockGuard guard(m_files_lock);
    const files_it I = file_find_it_nolock(fname);
    if (I != m_files.end())
    {
        // remove file
        unlink(I->name);
        char* str = LPSTR(I->name);
        m_files.erase(I);
        xr_free(str);
    }
}

void CLocatorAPI::file_copy(LPCSTR src, LPCSTR dest)
{
    if (exist(src))
    {
        IReader* S = r_open(src);
        if (S)
        {
            IWriter* D = w_open(dest);
            if (D)
            {
                D->w(S->pointer(), S->length());
                w_close(D);
            }
            r_close(S);
        }
    }
}

bool CLocatorAPI::file_rename(LPCSTR src, LPCSTR dest, bool bOwerwrite)
{
    check_pathes();
    xrSRWLockGuard guard(m_files_lock);
    files_it S = file_find_it_nolock(src);
    if (S == m_files.end())
        return false;

    files_it D = file_find_it_nolock(dest);
    if (D != m_files.end() && !bOwerwrite)
        return false;

    // physically rename file
    VerifyPath(dest);
    if (!MoveFileEx(src, dest, MOVEFILE_COPY_ALLOWED | (bOwerwrite ? MOVEFILE_REPLACE_EXISTING : 0)))
        return false;

    if (D != m_files.end())
    {
        char* str = LPSTR(D->name);
        m_files.erase(D);
        xr_free(str);
    }

    file new_desc = *S;
    // remove existing item
    char* str = LPSTR(S->name);
    m_files.erase(S);
    xr_free(str);
    // insert updated item
    file_add_allocates = true;
    new_desc.name = xr_strlwr(xr_strdup(dest));
    m_files.insert(new_desc);
    file_add_allocates = false;
    return true;
}

int CLocatorAPI::file_length(LPCSTR src)
{
    check_pathes();
    xrSRWLockGuard guard(m_files_lock, true);
    files_it I = file_find_it_nolock(src);
    return (I != m_files.end()) ? I->size_real : -1;
}

bool CLocatorAPI::path_exist(LPCSTR path)
{
    PathPairIt P = pathes.find(path);
    return (P != pathes.end());
}

FS_Path* CLocatorAPI::append_path(LPCSTR path_alias, LPCSTR root, LPCSTR add, BOOL recursive)
{
    VERIFY(root /**&&root[0]/**/);
    VERIFY(false == path_exist(path_alias));
    FS_Path* P = xr_new<FS_Path>(root, add, LPCSTR(0), LPCSTR(0), 0);
    bNoRecurse = !recursive;
    Recurse(P->m_Path);
    pathes.insert(mk_pair(xr_strdup(path_alias), P));
    return P;
}

FS_Path* CLocatorAPI::get_path(LPCSTR path)
{
    PathPairIt P = pathes.find(path);
    R_ASSERT2(P != pathes.end(), path);
    return P->second;
}

LPCSTR CLocatorAPI::update_path(string_path& dest, LPCSTR initial, LPCSTR src)
{
    return get_path(initial)->_update(dest, src);
}

/*
void CLocatorAPI::update_path(xr_string& dest, LPCSTR initial, LPCSTR src)
{
return get_path(initial)->_update(dest,src);
}*/

u32 CLocatorAPI::get_file_age(LPCSTR nm)
{
    // проверить нужно ли пересканировать пути
    check_pathes();

    xrSRWLockGuard guard(m_files_lock, true);
    files_it I = file_find_it_nolock(nm);
    return (I != m_files.end()) ? I->modif : u32(-1);
}

void CLocatorAPI::set_file_age(LPCSTR nm, u32 age)
{
    // проверить нужно ли пересканировать пути
    check_pathes();

    // set file
    _utimbuf tm;
    tm.actime = age;
    tm.modtime = age;
    int res = _utime(nm, &tm);
    if (0 != res)
    {
        Msg("!Can't set file age: '%s'. Error: '%s'", nm, _sys_errlist[errno]);
    }
    else
    {
        // update record
        xrSRWLockGuard guard(m_files_lock);
        files_it I = file_find_it_nolock(nm);
        if (I != m_files.end())
        {
            file& F = (file&)*I;
            F.modif = age;
        }
    }
}

void CLocatorAPI::rescan_path(LPCSTR full_path, BOOL bRecurse)
{
    file desc;
    desc.name = full_path;
    {
        // Released before Recurse(), which re-enters via Register()
        xrSRWLockGuard guard(m_files_lock);
        files_it I = m_files.lower_bound(desc);
        if (I == m_files.end())
            return;

        size_t base_len = xr_strlen(full_path);
        for (; I != m_files.end();)
        {
            files_it cur_item = I;
            const file& entry = *cur_item;
            I = cur_item;
            I++;
            if (0 != strncmp(entry.name, full_path, base_len))
                break; // end of list
            if (entry.vfs != 0xFFFFFFFF)
                continue;
            const char* entry_begin = entry.name + base_len;
            if (!bRecurse && strstr(entry_begin, "\\"))
                continue;
            // erase item
            char* str = LPSTR(cur_item->name);
            m_files.erase(cur_item);
            xr_free(str);
        }
    }
    bNoRecurse = !bRecurse;
    Recurse(full_path);
}

void CLocatorAPI::rescan_pathes()
{
    m_Flags.set(flNeedRescan, FALSE);
    for (PathPairIt p_it = pathes.begin(); p_it != pathes.end(); p_it++)
    {
        FS_Path* P = p_it->second;
        if (P->m_Flags.is(FS_Path::flNeedRescan))
        {
            rescan_path(P->m_Path, P->m_Flags.is(FS_Path::flRecurse));
            P->m_Flags.set(FS_Path::flNeedRescan, FALSE);
        }
    }
}

void CLocatorAPI::lock_rescan()
{
    m_iLockRescan++;
}

void CLocatorAPI::unlock_rescan()
{
    m_iLockRescan--;
    VERIFY(m_iLockRescan >= 0);
    if ((0 == m_iLockRescan) && m_Flags.is(flNeedRescan))
        rescan_pathes();
}

void CLocatorAPI::check_pathes()
{
    if (m_Flags.is(flNeedRescan) && (0 == m_iLockRescan))
    {
        lock_rescan();
        rescan_pathes();
        unlock_rescan();
    }
}

BOOL CLocatorAPI::can_write_to_folder(LPCSTR path)
{
    if (path && path[0])
    {
        string_path temp;
        LPCSTR fn = "$!#%TEMP%#!$.$$$";
        strconcat(sizeof(temp), temp, path, path[xr_strlen(path) - 1] != '\\' ? "\\" : "", fn);
        FILE* hf = fopen(temp, "wb");
        if (hf == 0)
            return FALSE;
        else
        {
            fclose(hf);
            unlink(temp);
            return TRUE;
        }
    }
    else
    {
        return FALSE;
    }
}

BOOL CLocatorAPI::can_write_to_alias(LPCSTR path)
{
    string_path temp;
    update_path(temp, path, "");
    return can_write_to_folder(temp);
}

BOOL CLocatorAPI::can_modify_file(LPCSTR fname)
{
    FILE* hf = fopen(fname, "r+b");
    if (hf)
    {
        fclose(hf);
        return TRUE;
    }
    else
    {
        return FALSE;
    }
}

BOOL CLocatorAPI::can_modify_file(LPCSTR path, LPCSTR name)
{
    string_path temp;
    update_path(temp, path, name);
    return can_modify_file(temp);
}
