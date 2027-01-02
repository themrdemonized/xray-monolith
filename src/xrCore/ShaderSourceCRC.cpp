#include "stdafx.h"
#include "ShaderSourceCRC.h"

namespace
{
    struct ShaderInclude
    {
        LPCSTR name;
        const ShaderInclude* parent;
    };

    struct Source
    {
        xr_vector<char> bytes;
        xr_vector<xr_string> includes;
        bool found = false;
    };

    // Node-based maps keep references valid as recursive includes add more entries.
    using Sources = xr_map<xr_string, Source>;
    xr_map<xr_string, Sources> folders;
    xrCriticalSection sourceLock;
    unsigned cacheDepth = 0;

    IReader* openShaderInclude(LPCSTR shaderPath, LPCSTR includeName)
    {
        string_path includePath;
        strconcat(sizeof(includePath), includePath, shaderPath ? shaderPath : "", includeName);

        IReader* reader = FS.r_open("$game_shaders$", includePath);
        if (reader)
            return reader;

        return FS.r_open("$game_shaders$", includeName);
    }

    bool getIncludeName(LPCSTR sourceLine, string_path& includeName)
    {
        string4096 line;
        xr_strcpy(line, sourceLine);
        _Trim(line);

        if (!line[0] || line[0] != '#' || !strstr(line, "#include"))
            return false;

        if (!_GetItem(line, 1, includeName, '"'))
            return false;

        xr_strlwr(includeName);
        return true;
    }

    void parseShaderIncludes(const char* sourceData, u32 sourceSize, xr_vector<xr_string>& names)
    {
        const char* cursor = sourceData;
        const char* const sourceEnd = sourceData + sourceSize;

        while (cursor < sourceEnd)
        {
            const char* const lineBegin = cursor;
            while (cursor < sourceEnd && *cursor != '\r' && *cursor != '\n')
                ++cursor;

            const size_t lineLength = cursor - lineBegin;

            while (cursor < sourceEnd && (*cursor == '\r' || *cursor == '\n'))
                ++cursor;

            if (lineLength >= sizeof(string4096))
                continue;

            string4096 line;
            CopyMemory(line, lineBegin, lineLength);
            line[lineLength] = 0;

            string_path includeName;
            if (getIncludeName(line, includeName))
                names.emplace_back(includeName);
        }
    }

    void addIncludes(Sources& sources, LPCSTR path, const xr_vector<xr_string>& names, const ShaderInclude* parent, u32& crc)
    {
        for (const auto& name : names)
        {
            // Skip cycles only. Repeated includes still contribute in the original order.
            const ShaderInclude* open = parent;
            while (open && xr_strcmp(open->name, name.c_str()))
                open = open->parent;
            if (open)
                continue;

            auto [it, inserted] = sources.try_emplace(name);
            Source& source = it->second;
            if (inserted)
            {
                if (IReader* reader = openShaderInclude(path, name.c_str()))
                {
                    if (reader->length())
                    {
                        const char* data = reinterpret_cast<const char*>(reader->pointer());
                        source.bytes.assign(data, data + reader->length());
                        parseShaderIncludes(data, reader->length(), source.includes);
                    }
                    source.found = true;
                    FS.r_close(reader);
                }
            }
            if (!source.found)
            {
                Msg("! Shader source CRC: can't find include '%s', skipping it for cache validation", name.c_str());
                continue;
            }

            if (!source.bytes.empty())
                crc = crc32(source.bytes.data(), source.bytes.size(), crc);
            const ShaderInclude include = {name.c_str(), parent};
            addIncludes(sources, path, source.includes, &include, crc);
        }
    }
} // namespace

void beginShaderSourceCache()
{
    xrCriticalSectionGuard guard(sourceLock);
    ++cacheDepth;
}

void endShaderSourceCache()
{
    xrCriticalSectionGuard guard(sourceLock);
    VERIFY(cacheDepth);
    if (--cacheDepth == 0)
        folders.clear();
}

u32 getShaderSourceCrc32(const void* sourceData, u32 sourceSize, LPCSTR shaderPath)
{
    u32 crc = crc32(sourceData, sourceSize, 0);
    xr_vector<xr_string> names;
    parseShaderIncludes(static_cast<const char*>(sourceData), sourceSize, names);
    if (names.empty())
        return crc;

    xrCriticalSectionGuard guard(sourceLock);
    if (cacheDepth)
        addIncludes(folders[shaderPath ? shaderPath : ""], shaderPath, names, nullptr, crc);
    else
    {
        Sources local;
        addIncludes(local, shaderPath, names, nullptr, crc);
    }
    return crc;
}
