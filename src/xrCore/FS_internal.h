#ifndef FS_internalH
#define FS_internalH
#pragma once

#include "lzhuf.h"
#include <io.h>
#include <fcntl.h>
#include <sys\stat.h>
#include <share.h>

void* FileDownload(LPCSTR fn, u32* pdwSize = NULL);
void* FileDownloadOptional(LPCSTR fn, u32& size);
void FileCompress(const char* fn, const char* sign, void* data, u32 size);
void* FileDecompress(const char* fn, const char* sign, u32* size = NULL);

class CFileWriter : public IWriter
{
private:
    FILE* hf;
    bool optional;
    bool keep_failed;
    bool failed;

    void write_block(const void* ptr, size_t size)
    {
        if (fwrite(ptr, size, 1, hf) == 1)
            return;
        failed = true;
        R_ASSERT3(optional, "Can't write mem block to file. Disk maybe full.", _sys_errlist[errno]);
    }

public:
    // A failed write is fatal unless the file is optional, and an optional file it leaves incomplete is deleted unless kept
    CFileWriter(const char* name, bool exclusive, bool _optional = false, bool _keep_failed = false)
        : optional(_optional), keep_failed(_keep_failed), failed(false)
    {
        R_ASSERT(name && name[0]);
        fName = name;
        VerifyPath(fName.c_str());
        if (exclusive)
        {
            int handle = _sopen(fName.c_str(), _O_WRONLY | _O_TRUNC | _O_CREAT | _O_BINARY, SH_DENYWR);
            if (handle == -1)
                Msg("!Can't create file: '%s'. Error: '%s'.", fName.c_str(), _sys_errlist[errno]);
            hf = handle == -1 ? nullptr : _fdopen(handle, "wb");
        }
        else
        {
            hf = fopen(fName.c_str(), "wb");
            if (hf == 0)
                Msg("!Can't write file: '%s'. Error: '%s'.", fName.c_str(), _sys_errlist[errno]);
        }
    }

    virtual ~CFileWriter()
    {
        close();
    }

    // Closes the file and tells whether it was valid to the end, the close included
    bool close()
    {
        if (0 != hf)
        {
            if (fclose(hf) != 0)
                failed = true;
            const bool good = valid();
            hf = nullptr;
            if (failed)
                Msg("!Can't write all of file: '%s'. Disk maybe full.", fName.c_str());
            // release RO attrib
            DWORD dwAttr = GetFileAttributes(fName.c_str());
            if ((dwAttr != u32(-1)) && (dwAttr & FILE_ATTRIBUTE_READONLY))
            {
                dwAttr &= ~FILE_ATTRIBUTE_READONLY;
                SetFileAttributes(fName.c_str(), dwAttr);
            }
            if (failed && optional && !keep_failed)
                _unlink(fName.c_str());
            return good;
        }
        return false;
    }

    // kernel
    virtual void w(const void* _ptr, u32 count)
    {
        if ((0 != hf) && (0 != count))
        {
            const u32 mb_sz = 0x1000000;
            u8* ptr = (u8*)_ptr;
            int req_size;
            for (req_size = count; req_size > mb_sz; req_size -= mb_sz, ptr += mb_sz)
                write_block(ptr, mb_sz);
            if (req_size)
                write_block(ptr, req_size);
        }
    };
    virtual void seek(u32 pos)
    {
        if (0 != hf)
            fseek(hf, pos, SEEK_SET);
    };
    virtual u32 tell()
    {
        return (0 != hf) ? ftell(hf) : 0;
    };
    virtual bool valid()
    {
        return hf && !(optional && failed);
    }
    virtual void flush()
    {
        if (hf && fflush(hf) != 0)
            failed = true;
    };
};

// It automatically frees memory after destruction
class CTempReader : public IReader
{
public:
    CTempReader(void* _data, int _size, int _iterpos) : IReader(_data, _size, _iterpos)
    {
    }

    virtual ~CTempReader();
};

class CPackReader : public IReader
{
    void* base_address;

public:
    CPackReader(void* _base, void* _data, int _size) : IReader(_data, _size)
    {
        base_address = _base;
    }
    virtual ~CPackReader();
};

class XRCORE_API CFileReader : public IReader
{
public:
    CFileReader(const char* name);
    virtual ~CFileReader();
};

class CCompressedReader : public IReader
{
public:
    CCompressedReader(const char* name, const char* sign);
    virtual ~CCompressedReader();
};

class CVirtualFileReader : public IReader
{
private:
    void *hSrcFile, *hSrcMap;

public:
    CVirtualFileReader(const char* cFileName);
    virtual ~CVirtualFileReader();
};

#endif
