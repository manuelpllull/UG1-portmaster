// Files on Linux: the game's paths ignore case (Windows), the card's file system does not, so each lower-cased path is
// matched against the folders' entries without regard to case.

#include <platform/filesystem.h>
#include <platform/sync.h>
#include <dirent.h>
#include <sys/statvfs.h>
#include <strings.h>
#include <unordered_map>
#include <vector>

namespace pf
{

namespace
{

// Entries of each folder looked at, by host path ending in '/'; read again when a name is not found in them, since
// the game creates files and folders.
std::unordered_map<std::string, std::vector<std::string>>& folders()
{
    static std::unordered_map<std::string, std::vector<std::string>> s_folders;
    return s_folders;
}

LwMutex& foldersLock()
{
    static LwMutex s_lock("fs_case");
    return s_lock;
}

const std::vector<std::string>& readFolder(const std::string& folder)
{
    std::vector<std::string>& names = folders()[folder];
    names.clear();
    if (DIR* dir = opendir(folder.c_str()))
    {
        while (dirent* entry = readdir(dir))
        {
            if (entry->d_name[0] == '.' && (!entry->d_name[1] || (entry->d_name[1] == '.' && !entry->d_name[2])))
                continue;
            names.push_back(entry->d_name);
        }
        closedir(dir);
    }
    return names;
}

const std::string* findName(const std::vector<std::string>& names, const std::string& name)
{
    for (const std::string& n : names)
        if (n.size() == name.size() && !strcasecmp(n.c_str(), name.c_str()))
            return &n;
    return nullptr;
}

}

std::string resolveCase(const std::string& root, const std::string& path)
{
    LwLockGuard guard(foldersLock());
    std::string resolved;
    std::string folder = root;
    size_t start = 0;
    bool missing = false;
    while (start <= path.size())
    {
        size_t end = path.find('/', start);
        if (end == std::string::npos)
            end = path.size();
        const std::string part = path.substr(start, end - start);
        std::string name = part;
        if (!missing && !part.empty())
        {
            auto it = folders().find(folder);
            const std::string* found = it != folders().end() ? findName(it->second, part) : nullptr;
            if (!found)
                found = findName(readFolder(folder), part);
            if (found)
                name = *found;
            else
                missing = true;     // the rest does not exist yet: kept as given
        }
        resolved += name;
        folder += name;
        if (end < path.size())
        {
            resolved += '/';
            folder += '/';
        }
        start = end + 1;
    }
    return resolved;
}

bool diskSpace(const std::string& folder, uint64_t* total, uint64_t* free)
{
    struct statvfs info;
    if (statvfs(folder.c_str(), &info) != 0)
        return false;
    *total = uint64_t(info.f_blocks) * info.f_frsize;
    *free = uint64_t(info.f_bavail) * info.f_frsize;
    return true;
}

}
