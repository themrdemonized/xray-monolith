// r5_vfs.cpp : the shader VFS of the offline validator, and .s script parsing.

#include "r5_validator.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>

namespace fs = std::filesystem;

namespace r5v
{

std::string ToLowerSlash(const std::string& s)
{
    std::string r;
    r.reserve(s.size());
    for (char c : s)
        r.push_back(c == '\\' ? '/' : char(std::tolower((unsigned char)c)));
    size_t p = 0;
    while (r.compare(p, 2, "./") == 0)
        p += 2;
    return r.substr(p);
}

bool ReadFile(const std::string& path, std::string& out)
{
    out.clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f)
        return false;
    char buf[65536];
    size_t got;
    while ((got = fread(buf, 1, sizeof(buf), f)) > 0)
        out.append(buf, got);
    const bool ok = ferror(f) == 0;
    fclose(f);
    return ok;
}

bool EndsWith(const std::string& s, const char* suffix)
{
    const size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

// The shaders root is the directory holding r1/ r2/ r3/. Accept it directly,
// or one or two levels above it.
static std::string ResolveShadersRoot(const std::string& dir)
{
    std::error_code ec;
    const fs::path candidates[] = {fs::path(dir), fs::path(dir) / "shaders", fs::path(dir) / "gamedata" / "shaders"};
    for (const fs::path& c : candidates)
        if (fs::is_directory(c / "r3", ec) || fs::is_directory(c / "r2", ec) || fs::is_directory(c / "r1", ec))
            return c.string();
    return dir;
}

void Vfs::AddTree(const std::string& root, uint32_t& counter)
{
    std::error_code ec;
    fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec);
    const fs::recursive_directory_iterator end;
    for (; !ec && it != end; it.increment(ec))
    {
        std::error_code fec;
        if (!it->is_regular_file(fec))
            continue;
        const std::string rel = fs::relative(it->path(), fs::path(root), fec).generic_string();
        if (fec || rel.empty())
            continue;
        m_files[ToLowerSlash(rel)] = it->path().string();
        ++counter;
    }
}

bool Vfs::AddBase(const std::string& dir, VfsStats& st, std::string& err)
{
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
    {
        err = "base directory not found: " + dir;
        return false;
    }
    AddTree(ResolveShadersRoot(dir), st.baseFiles);
    if (st.baseFiles == 0)
    {
        err = "base directory holds no files: " + dir;
        return false;
    }
    return true;
}

bool Vfs::AddOverlay(const std::string& dir, VfsStats& st, std::string& err)
{
    std::error_code ec;
    if (!fs::is_directory(dir, ec))
    {
        err = "overlay directory not found: " + dir;
        return false;
    }
    AddTree(ResolveShadersRoot(dir), st.overlayFiles);
    return true;
}

bool Vfs::AddVfsTxt(const std::string& vfsPath, const std::string& modsDir, VfsStats& st, std::string& err)
{
    std::string text;
    if (!ReadFile(vfsPath, text))
    {
        err = "cannot read vfs file: " + vfsPath;
        return false;
    }

    static const char prefix[] = "data/gamedata/shaders/";
    const size_t prefixLen = sizeof(prefix) - 1;
    const std::string overwriteDir = (fs::path(modsDir).parent_path() / "overwrite").string();

    std::error_code ec;
    size_t pos = 0;
    while (pos < text.size())
    {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos)
            eol = text.size();
        std::string line = text.substr(pos, eol - pos);
        pos = eol + 1;
        if (!line.empty() && line.back() == '\r')
            line.pop_back();

        const size_t tab = line.find('\t');
        if (tab == std::string::npos)
            continue;
        const std::string path = line.substr(0, tab);
        const std::string key = ToLowerSlash(path);
        if (key.compare(0, prefixLen, prefix) != 0)
            continue;

        std::string owner = line.substr(tab + 1);
        const size_t open = owner.find('(');
        const size_t close = owner.rfind(')');
        if (open == std::string::npos || close == std::string::npos || close <= open)
            continue;
        owner = owner.substr(open + 1, close - open - 1);

        ++st.vfsEntries;
        if (owner == "data")
            continue; // base game file: the --base tree already holds it

        const std::string rel = key.substr(prefixLen);
        const std::string root = (owner == "overwrite") ? overwriteDir : (modsDir + "/" + owner);
        std::string real = root + "/gamedata/shaders/" + ToLowerSlash(path).substr(prefixLen);
        // the on-disk spelling may not be lower case; Windows is case-insensitive
        if (fs::is_regular_file(real, ec))
        {
            m_files[rel] = real;
            ++st.fromMods;
        }
        else
        {
            ++st.missing;
            if (st.missingSample.size() < 12)
                st.missingSample.push_back(owner + ": " + rel);
        }
    }
    return true;
}

const std::string* Vfs::Find(const std::string& key) const
{
    const auto it = m_files.find(key);
    return it == m_files.end() ? nullptr : &it->second;
}

bool Vfs::Read(const std::string& key, std::string& out, std::string* realPath) const
{
    const std::string* real = Find(key);
    if (!real)
        return false;
    if (realPath)
        *realPath = *real;
    return ReadFile(*real, out);
}

bool Vfs::ResolveInclude(const std::string& includeName, std::string& outKey) const
{
    // The top-level blob is unnamed, so DXC hands every include over as
    // ".\name" (more than one prefix for nested includes). Strip them, as the
    // engine's include handler does.
    const std::string name = ToLowerSlash(includeName);
    const std::string r3 = "r3/" + name;
    if (m_files.count(r3))
    {
        outKey = r3;
        return true;
    }
    if (m_files.count(name))
    {
        outKey = name;
        return true;
    }
    return false;
}

std::vector<std::string> Vfs::KeysWithExt(const char* const* exts, size_t extCount) const
{
    std::vector<std::string> keys;
    for (const auto& kv : m_files)
    {
        for (size_t i = 0; i < extCount; ++i)
        {
            if (EndsWith(kv.first, exts[i]))
            {
                keys.push_back(kv.first);
                break;
            }
        }
    }
    std::sort(keys.begin(), keys.end());
    return keys;
}

// ---------------------------------------------------------------------------
// .s scripts (Lua). Only shader:begin("vs", "ps"[, "gs"]) matters: it names
// the stage files of one pass.
// ---------------------------------------------------------------------------
void ParseScriptPairs(const std::string& scriptKey, const std::string& text, std::vector<PassPair>& out)
{
    // blank "--" line comments outside string literals so a commented-out
    // begin() is not read
    std::string t = text;
    bool inString = false;
    char quote = 0;
    for (size_t i = 0; i < t.size(); ++i)
    {
        const char c = t[i];
        if (inString)
        {
            if (c == '\\')
                ++i;
            else if (c == quote)
                inString = false;
            continue;
        }
        if (c == '"' || c == '\'')
        {
            inString = true;
            quote = c;
        }
        else if (c == '-' && i + 1 < t.size() && t[i + 1] == '-')
        {
            while (i < t.size() && t[i] != '\n')
                t[i++] = ' ';
        }
    }

    auto skip_ws = [&](size_t p) {
        while (p < t.size() && (t[p] == ' ' || t[p] == '\t' || t[p] == '\r' || t[p] == '\n'))
            ++p;
        return p;
    };

    size_t at = 0;
    while ((at = t.find("begin", at)) != std::string::npos)
    {
        const size_t word = at;
        at += 5;

        // "<obj>:begin" or "<obj>.begin"
        size_t b = word;
        while (b > 0 && (t[b - 1] == ' ' || t[b - 1] == '\t'))
            --b;
        if (b == 0 || (t[b - 1] != ':' && t[b - 1] != '.'))
            continue;

        size_t p = skip_ws(at);
        if (p >= t.size() || t[p] != '(')
            continue;
        ++p;

        std::vector<std::string> args;
        while (true)
        {
            p = skip_ws(p);
            if (p >= t.size() || (t[p] != '"' && t[p] != '\''))
                break;
            const char q = t[p++];
            std::string s;
            while (p < t.size() && t[p] != q && t[p] != '\n')
            {
                if (t[p] == '\\' && p + 1 < t.size())
                    ++p; // "\\" -> '\'
                s.push_back(t[p++]);
            }
            if (p >= t.size() || t[p] != q)
                break;
            ++p;
            args.push_back(s);
            p = skip_ws(p);
            if (p < t.size() && t[p] == ',')
            {
                ++p;
                continue;
            }
            break;
        }
        if (args.size() < 2)
            continue;

        PassPair pp;
        pp.script = scriptKey;
        pp.vs = args[0];
        pp.ps = args[1];
        if (args.size() > 2)
            pp.gs = args[2];
        pp.line = 1 + uint32_t(std::count(t.begin(), t.begin() + std::ptrdiff_t(word), '\n'));
        out.push_back(pp);
    }
}

} // namespace r5v
