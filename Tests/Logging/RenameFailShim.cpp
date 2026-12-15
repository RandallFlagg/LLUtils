#include <cerrno>
#include <cstdlib>
#include <dlfcn.h>

// LD_PRELOAD shim for the rename-failure sink test: when LLUTILS_FAIL_RENAME is set in the
// environment, every rename variant fails with EXDEV instead of moving the segment file.
namespace
{
    bool FailRequested() { return std::getenv("LLUTILS_FAIL_RENAME") != nullptr; }
}  // namespace

extern "C" int rename(const char* oldPath, const char* newPath)
{
    if (FailRequested())
    {
        errno = EXDEV;
        return -1;
    }
    using Function = int (*)(const char*, const char*);
    static auto* real = reinterpret_cast<Function>(dlsym(RTLD_NEXT, "rename"));
    return real(oldPath, newPath);
}

extern "C" int renameat(int oldDir, const char* oldPath, int newDir, const char* newPath)
{
    if (FailRequested())
    {
        errno = EXDEV;
        return -1;
    }
    using Function = int (*)(int, const char*, int, const char*);
    static auto* real = reinterpret_cast<Function>(dlsym(RTLD_NEXT, "renameat"));
    return real(oldDir, oldPath, newDir, newPath);
}

extern "C" int renameat2(int oldDir, const char* oldPath, int newDir, const char* newPath, unsigned flags)
{
    if (FailRequested())
    {
        errno = EXDEV;
        return -1;
    }
    using Function = int (*)(int, const char*, int, const char*, unsigned);
    static auto* real = reinterpret_cast<Function>(dlsym(RTLD_NEXT, "renameat2"));
    return real(oldDir, oldPath, newDir, newPath, flags);
}
