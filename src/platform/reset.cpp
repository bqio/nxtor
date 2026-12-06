#include "reset.hpp"

#include "catalog/catalog.hpp"

#include <switch.h>

#include <algorithm>
#include <string>
#include <strings.h>
#include <vector>

bool reset_application_data(const char *executable)
{
    constexpr char directory[] = "/switch/nxtor";
    auto *sd = fsdevGetDeviceFileSystem("sdmc");
    if (!sd)
        return false;

    std::string running_name;
    if (executable && strcasecmp(application_directory(executable).c_str(), "sdmc:/switch/nxtor/") == 0)
    {
        std::string path = executable;
        std::replace(path.begin(), path.end(), '\\', '/');
        running_name = path.substr(path.find_last_of('/') + 1);
        if (running_name.size() < 5 || strcasecmp(running_name.c_str() + running_name.size() - 4, ".nro") != 0)
            running_name.clear();
    }

    FsDir dir{};
    if (R_FAILED(fsFsOpenDirectory(sd, directory,
                                  FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles | FsDirOpenMode_NoFileSize, &dir)))
        return false;

    // Snapshot the names before deleting entries so the directory cursor stays valid.
    std::vector<FsDirectoryEntry> entries;
    FsDirectoryEntry batch[8]{};
    for (;;)
    {
        s64 count = 0;
        if (R_FAILED(fsDirRead(&dir, &count, 8, batch)))
        {
            fsDirClose(&dir);
            return false;
        }
        if (count == 0)
            break;
        entries.insert(entries.end(), batch, batch + count);
    }
    fsDirClose(&dir);

    bool success = true;
    for (const auto &entry : entries)
    {
        const std::string name = entry.name;
        if (name == "." || name == "..")
            continue;
        if (name.empty() || name.find_first_of("/\\:") != std::string::npos)
        {
            success = false;
            continue;
        }
        if (strcasecmp(name.c_str(), "nxtor.nro") == 0 || strcasecmp(name.c_str(), "nxtor.json") == 0
            || strcasecmp(name.c_str(), "cacert.pem") == 0
            || (!running_name.empty() && strcasecmp(name.c_str(), running_name.c_str()) == 0))
            continue;

        const auto path = std::string(directory) + "/" + name;
        const Result result = entry.type == FsDirEntryType_Dir
            ? fsFsDeleteDirectoryRecursively(sd, path.c_str())
            : fsFsDeleteFile(sd, path.c_str());
        if (R_FAILED(result))
            success = false;
    }
    return success;
}
