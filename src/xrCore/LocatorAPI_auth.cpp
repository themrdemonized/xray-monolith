#include "stdafx.h"
#pragma hdrstop

#include "profiler.h"

struct auth_options
{
    xr_vector<shared_str> ignore;
    xr_vector<shared_str> important;
};

void auth_entry(void* p)
{
    PROF_EVENT(PROF_CAT(IO));

    FS.auth_runtime(p);
}

void CLocatorAPI::auth_generate(xr_vector<shared_str>& ignore, xr_vector<shared_str>& important)
{
    auth_options* _o = xr_new<auth_options>();
    _o->ignore = ignore;
    _o->important = important;

#if 1
    FS.auth_runtime(_o);
#else
    thread_spawn(auth_entry, "checksum", 0, _o);
#endif
}

u64 CLocatorAPI::auth_get()
{
    m_auth_lock.Enter();
    m_auth_lock.Leave();
    return m_auth_code;
}

void CLocatorAPI::auth_runtime(void* params)
{
    PROF_EVENT(PROF_CAT(IO));

    m_auth_lock.Enter();
    auth_options* _o = (auth_options*)params;

    CMemoryWriter writer;
    pSettingsAuth->save_as(writer);
    m_auth_code = crc32(writer.pointer(), writer.size());

    // Snapshot the files to hash under the shared lock, then hash with it
    // released: FS.r_open() takes m_files_lock itself and SRWLOCK isn't reentrant.
    xr_vector<xr_string> to_hash;
    {
        xrSRWLockGuard guard(m_files_lock, true);
        for (files_it it = m_files.begin(); it != m_files.end(); ++it)
        {
            const file& f = *it;

            // test for skip
            BOOL bSkip = FALSE;
            for (u32 s = 0; s < _o->ignore.size(); s++)
            {
                if (strstr(f.name, _o->ignore[s].c_str()))
                    bSkip = TRUE;
            }

            if (bSkip)
                continue;

            // test for important
            for (u32 s = 0; s < _o->important.size(); s++)
            {
                if ((f.size_real != 0) && strstr(f.name, _o->important[s].c_str()))
                    to_hash.push_back(f.name);
            }
        }
    }

    for (const xr_string& name : to_hash)
    {
        // crc for file
        IReader* r = FS.r_open(name.c_str());
        if (!r)
            break;
        u32 crc = crc32(r->pointer(), r->length());

        FS.r_close(r);
        m_auth_code ^= u64(crc);
    }

    xr_delete(_o);

    m_auth_lock.Leave();
}
