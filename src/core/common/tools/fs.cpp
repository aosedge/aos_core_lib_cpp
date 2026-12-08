/*
 * Copyright (C) 2025 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <core/common/crypto/cryptoutils.hpp>

#include "fs.hpp"
#include "logger.hpp"
#include "memory.hpp"

namespace aos::fs {

/***********************************************************************************************************************
 * Static
 **********************************************************************************************************************/

namespace {

int StatNoFollow(const char* path, struct stat* st) // NOSONAR cpp:M23_058 - POSIX lstat result type
{
#if defined(__ZEPHYR__)
    // Zephyr doesn't provide lstat, its file systems don't support symlinks.
    return stat(path, st);
#else
    return lstat(path, st);
#endif
}

} // namespace

/***********************************************************************************************************************
 * DirIterator implementation
 **********************************************************************************************************************/

DirIterator::DirIterator(const String& path)
    : mDir(opendir(path.CStr()))
    , mRoot(path)
{
}

DirIterator::DirIterator(DirIterator&& other) noexcept
    : mDir(other.mDir)
    , mEntry(other.mEntry)
    , mRoot(other.mRoot)
{
    other.mDir = nullptr;
}

DirIterator& DirIterator::operator=(DirIterator&& other) noexcept
{
    if (this != &other) {
        mDir   = other.mDir;
        mEntry = other.mEntry;
        mRoot  = other.mRoot;

        other.mDir = nullptr;
    }

    return *this;
}

DirIterator::~DirIterator()
{
    if (mDir) {
        (void)closedir(mDir);
    }
}

bool DirIterator::Next()
{
    if (mDir == nullptr) {
        return false;
    }

    const struct dirent* entry = nullptr;

    while ((entry = readdir(mDir)) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        auto        path = JoinPath(mRoot, entry->d_name);
        struct stat entryStat;

        if (StatNoFollow(path.CStr(), &entryStat) == -1) {
            return false;
        }

        mEntry.mPath  = entry->d_name;
        mEntry.mIsDir = S_ISDIR(entryStat.st_mode);

        return true;
    }

    return false;
}

/***********************************************************************************************************************
 * FileInfoProvider implementation
 **********************************************************************************************************************/

Error FileInfoProvider::Init(AllocatorItf& allocator, crypto::HasherItf& hashProvider)
{
    mAllocator    = &allocator;
    mHashProvider = &hashProvider;

    return ErrorEnum::eNone;
}

Error FileInfoProvider::GetFileInfo(const String& path, FileInfo& info, const crypto::Hash& hashAlg)
{
    auto [size, err] = CalculateSize(*mAllocator, path);
    if (!err.IsNone()) {
        return err;
    }

    info.mSize = size;

    return crypto::CalculateFileHash(path, hashAlg, *mHashProvider, info.mCheckSum);
}

/***********************************************************************************************************************
 * fs functions implementation
 **********************************************************************************************************************/

StaticString<cFilePathLen> Dir(const String& path)
{
    StaticString<cFilePathLen> dir;

    auto it = path.end();

    while (it != path.begin()) {
        it--;

        if (*it == '/') {
            break;
        }
    }

    (void)dir.Insert(dir.end(), path.begin(), it);

    return dir;
}

RetWithError<bool> DirExist(const String& path)
{
    auto dir = opendir(path.CStr());
    if (dir == nullptr) {
        if (errno == ENOENT) {
            return false;
        }

        return {false, errno};
    }

    (void)closedir(dir);

    return true;
}

RetWithError<bool> FileExist(const String& path)
{
    struct stat s;

    if (auto ret = stat(path.CStr(), &s); ret != 0) {
        if (errno == ENOENT) {
            return false;
        }

        return {false, errno};
    }

    if (S_ISREG(s.st_mode)) {
        return true;
    }

    return false;
}

Error MakeDir(const String& path)
{
    if (auto ret = mkdir(path.CStr(), S_IRWXU | S_IRWXG | S_IRWXO); // NOSONAR cpp:S2612 - restricted by umask
        ret != 0 && errno != EEXIST) {
        return errno;
    }

    return ErrorEnum::eNone;
}

Error MakeDirAll(const String& path)
{
    auto it = path.begin();

    while (it != path.end()) {
        if (*it == '/') {
            it++;
        }

        while (it != path.end() && *it != '/') {
            it++;
        }

        if (it == path.end()) {
            break;
        }

        StaticString<cFilePathLen> parentPath;

        auto err = parentPath.Insert(parentPath.end(), path.begin(), it);
        if (!err.IsNone()) {
            return err;
        }

        err = MakeDir(parentPath);
        if (!err.IsNone()) {
            return err;
        }
    }

    if (auto err = MakeDir(path); !err.IsNone()) {
        return err;
    }

    return ErrorEnum::eNone;
}

Error ClearDir(const String& path)
{
    auto dir = opendir(path.CStr());
    if (dir == nullptr) {
        if (errno == ENOENT) {
            return MakeDirAll(path);
        }

        return errno;
    }

    const dirent* entry = nullptr;

    while ((entry = readdir(dir)) != nullptr) {
        auto entryName = String(entry->d_name);

        if (entryName == "." || entryName == "..") {
            continue;
        }

        StaticString<cFilePathLen> entryPath = JoinPath(path, entryName);
#if defined(__ZEPHYR__) && defined(CONFIG_POSIX_API)
        // TODO: zephyr doesn't provide possibility to check if dir entry is file or dir. As WA, try to clear or
        // unlink any item.

        auto ret = unlink(entryPath.CStr());
        if (ret != 0) {
            if (errno != ENOTEMPTY && errno != EACCES) {
                return errno;
            }

            auto err = ClearDir(entryPath);
            if (!err.IsNone()) {
                return err;
            }

            ret = unlink(entryPath.CStr());
            if (ret != 0) {
                return errno;
            }
        }
#else
        if (entry->d_type == DT_DIR) {
            if (auto err = ClearDir(entryPath); !err.IsNone()) {
                return err;
            }

            auto ret = rmdir(entryPath.CStr());
            if (ret != 0) {
                return errno;
            }
        } else {
            auto ret = unlink(entryPath.CStr());
            if (ret != 0) {
                return errno;
            }
        }
#endif
    }

    (void)closedir(dir);

    return ErrorEnum::eNone;
}

Error Remove(const String& path)
{
#if defined(__ZEPHYR__) && defined(CONFIG_POSIX_API)
    auto ret = unlink(path.CStr());
    if (ret != 0 && errno != ENOENT) {
        return errno;
    }
#else
    struct stat s;

    auto ret = stat(path.CStr(), &s);
    if (ret != 0) {
        if (errno == ENOENT) {
            return ErrorEnum::eNone;
        }

        return errno;
    }

    if (S_ISDIR(s.st_mode)) {
        ret = rmdir(path.CStr());
    } else {
        ret = unlink(path.CStr());
    }
    if (ret != 0) {
        return errno;
    }

#endif

    return ErrorEnum::eNone;
}

Error RemoveAll(const String& path)
{
#if defined(__ZEPHYR__) && defined(CONFIG_POSIX_API)
    auto ret = unlink(path.CStr());
    if (ret != 0) {
        if (errno == ENOENT) {
            return ErrorEnum::eNone;
        }

        if (errno != ENOTEMPTY && errno != EACCES) {
            return errno;
        }

        auto err = ClearDir(path);
        if (!err.IsNone()) {
            return err;
        }

        ret = unlink(path.CStr());
        if (ret != 0) {
            return errno;
        }
    }
#else
    struct stat s;

    auto ret = stat(path.CStr(), &s);
    if (ret != 0) {
        if (errno == ENOENT) {
            return ErrorEnum::eNone;
        }

        return errno;
    }

    if (S_ISDIR(s.st_mode)) {
        if (auto err = ClearDir(path); !err.IsNone()) {
            return err;
        }

        ret = rmdir(path.CStr());
    } else {
        ret = unlink(path.CStr());
    }
    if (ret != 0) {
        return errno;
    }

#endif
    return ErrorEnum::eNone;
}

Error Rename(const String& oldPath, const String& newPath)
{
    if (auto ret = rename(oldPath.CStr(), newPath.CStr()); ret != 0) {
        return errno;
    }

    return ErrorEnum::eNone;
}

Error CopyFile(AllocatorItf& allocator, const String& srcPath, const String& dstPath)
{
    auto buffer = MakeUnique<StaticArray<uint8_t, 16 * 1024>>(&allocator);
    if (!buffer) {
        return ErrorEnum::eNoMemory;
    }

    File source;
    if (auto err = source.Open(srcPath, File::Mode::Read); !err.IsNone()) {
        return err;
    }

    File destination;
    if (auto err = destination.Open(dstPath, File::Mode::Write); !err.IsNone()) {
        return err;
    }

    bool copied  = false;
    auto cleanup = DeferRelease(&copied, [&destination, &dstPath](const bool* complete) {
        if (!*complete) {
            if (auto err = destination.Close(); !err.IsNone()) {
                LOG_ERR() << "Failed to close incomplete copy: err=" << AOS_ERROR_WRAP(err);
            }

            if (auto err = Remove(dstPath); !err.IsNone()) {
                LOG_ERR() << "Failed to remove incomplete copy: err=" << AOS_ERROR_WRAP(err);
            }
        }
    });

    while (true) {
        auto err = source.ReadBlock(*buffer);
        if (!err.IsNone() && err != ErrorEnum::eEOF) {
            return err;
        }

        if (auto writeErr = destination.WriteBlock(*buffer); !writeErr.IsNone()) {
            return writeErr;
        }

        if (err == ErrorEnum::eEOF) {
            break;
        }
    }

    if (auto err = destination.Close(); !err.IsNone()) {
        return err;
    }

    copied = true;

    return ErrorEnum::eNone;
}

Error FileErrnoToError(int32_t code, const char* msg)
{
    // The errno is kept as the error code, so it is shown when the error is formatted.
    switch (code) {
    case EIO:
    case EBADMSG:
        return Error(ErrorEnum::eIntegrity, code, msg);

    case ENOENT:
        return Error(ErrorEnum::eNotFound, code, msg);

    default:
        return Error(code, msg);
    }
}

Error ReadFile(const String& fileName, Array<uint8_t>& buff)
{
    auto fd = open(fileName.CStr(), O_RDONLY); // NOSONAR cppsecurity:S2083 - path is local device config, not
                                               // attacker-controlled
    if (fd < 0) {
        return FileErrnoToError(errno);
    }

    auto closeFile = DeferRelease(&fd, [](const int32_t* fd) { (void)close(*fd); });

    auto size = lseek(fd, 0, SEEK_END);
    if (size < 0) {
        return FileErrnoToError(errno);
    }

    auto pos = lseek(fd, 0, SEEK_SET);
    if (pos < 0) {
        return FileErrnoToError(errno);
    }

    if (auto err = buff.Resize(size); !err.IsNone()) {
        return err;
    }

    while (pos < size) {
        auto count = read(fd, buff.Get() + pos, buff.Size() - pos);
        if (count < 0) {
            return FileErrnoToError(errno);
        }

        // The file was truncated after its size had been taken: return the content that is left.
        if (count == 0) {
            break;
        }

        pos += count;
    }

    return buff.Resize(pos);
}

Error ReadFileToString(const String& fileName, String& text)
{
    (void)text.Resize(text.MaxSize());

    auto buff = Array<uint8_t>(reinterpret_cast<uint8_t*>(text.Get()), text.Size());

    if (auto err = ReadFile(fileName, buff); !err.IsNone()) {
        return err;
    }

    return text.Resize(buff.Size());
}

Error ReadLine(int32_t fd, size_t pos, String& line, const String& delimiter)
{
    if (lseek(fd, pos, SEEK_SET) < 0) {
        return Error(errno);
    }

    (void)line.Resize(line.MaxSize());

    ssize_t bytes = read(fd, line.Get(), line.MaxSize());
    if (bytes < 0) {
        return Error(errno);
    }

    if (auto err = line.Resize(bytes); !err.IsNone()) {
        return err;
    }

    auto [eolPos, err] = line.FindAny(0, delimiter);
    if (!err.IsNone()) {
        return err;
    }

    return line.Resize(eolPos);
}

Error WriteFile(const String& fileName, const Array<uint8_t>& data, uint32_t perm)
{
    Error err;
    int   fd = -1; // NOSONAR cpp:M23_058 - POSIX file descriptor type

#ifndef __ZEPHYR__
    // Truncate existing file in place to keep its inode, owner and group.
    fd = open(fileName.CStr(), O_CREAT | O_WRONLY | O_TRUNC, perm);
    if (fd < 0 && errno != EACCES) {
        return Error(errno);
    }
#endif

    if (fd < 0) {
        // zephyr doesn't support O_TRUNC flag and existing file may be not writable. This is WA to trunc file.
        if (err = Remove(fileName); !err.IsNone()) {
            return err;
        }

        fd = open(fileName.CStr(), O_CREAT | O_WRONLY, perm);
        if (fd < 0) {
            return Error(errno);
        }
    }

    size_t pos = 0;
    while (pos < data.Size()) {
        auto chunkSize = write(fd, data.Get() + pos, data.Size() - pos);
        if (chunkSize < 0) {
            err = errno;

            (void)close(fd);

            return Error(err);
        }

        pos += chunkSize;
    }

    if (close(fd) != 0) {
        return Error(errno);
    }

// Zephyr doesn't implement chmod
#ifndef __ZEPHYR__
    if (chmod(fileName.CStr(), perm) != 0) {
        return Error(errno);
    }
#endif

    return ErrorEnum::eNone;
}

Error WriteStringToFile(const String& fileName, const String& text, uint32_t perm)
{
    const auto buff = Array<uint8_t>(reinterpret_cast<const uint8_t*>(text.Get()), text.Size());

    return WriteFile(fileName, buff, perm);
}

RetWithError<size_t> CalculateSize(AllocatorItf& allocator, const String& path)
{
    struct stat st;

    if (auto ret = StatNoFollow(path.CStr(), &st); ret != 0) {
        return {0, AOS_ERROR_WRAP(FileErrnoToError(errno))};
    }

    if (!S_ISDIR(st.st_mode)) {
        return {static_cast<size_t>(st.st_size)};
    }

    size_t size = 0;

    auto dirIterators = MakeUnique<DirIteratorArray>(&allocator);
    if (!dirIterators) {
        return {0, AOS_ERROR_WRAP(ErrorEnum::eNoMemory)};
    }

    if (auto err = dirIterators->EmplaceBack(path); !err.IsNone()) {
        return {0, AOS_ERROR_WRAP(err)};
    }

    while (!dirIterators->IsEmpty()) {
        bool  stepIntoSubdir = false;
        auto& dirIt          = dirIterators->Back();

        while (dirIt.Next()) {
            const auto fullPath = JoinPath(dirIt.GetRootPath(), dirIt->mPath);

            // Symlinks are not followed: they may point outside the path or to the content counted elsewhere.
            if (auto ret = StatNoFollow(fullPath.CStr(), &st); ret != 0) {
                return {0, AOS_ERROR_WRAP(FileErrnoToError(errno))};
            }

            if (!S_ISDIR(st.st_mode)) {
                size += st.st_size;

                continue;
            }

            if (auto err = dirIterators->EmplaceBack(fullPath); !err.IsNone()) {
                return {0, AOS_ERROR_WRAP(err)};
            }

            stepIntoSubdir = true;

            break;
        }

        if (stepIntoSubdir) {
            continue;
        }

        (void)dirIterators->Erase(&dirIt);
    }

    return {size};
}

RetWithError<Time> GetFileMTime(const String& path)
{
    struct stat st;

    if (auto ret = stat(path.CStr(), &st); ret != 0) {
        return {Time(), AOS_ERROR_WRAP(Error(errno))};
    }

    return {Time::Unix(st.st_mtim.tv_sec, st.st_mtim.tv_nsec)};
}

Error SetFileMTime(const String& path, const Time& time)
{
    const timespec times[2] = {time.UnixTime(), time.UnixTime()};

    if (auto ret = utimensat(AT_FDCWD, path.CStr(), times, 0); ret != 0) {
        return AOS_ERROR_WRAP(Error(errno));
    }

    return ErrorEnum::eNone;
}

/***********************************************************************************************************************
 * File implementation
 **********************************************************************************************************************/

File::~File()
{
    (void)Close();
}

Error File::Open(const String& path, Mode mode, uint32_t perm)
{
    if (auto err = Close(); !err.IsNone()) {
        return err;
    }

    int32_t flags = O_RDONLY;

    if (mode == Mode::Write) {
        flags = O_WRONLY | O_CREAT | O_TRUNC;
    } else if (mode == Mode::WriteNew) {
        flags = O_WRONLY | O_CREAT | O_EXCL;
// Zephyr has no symlinks and doesn't implement O_NOFOLLOW
#ifndef __ZEPHYR__
        flags |= O_NOFOLLOW;
#endif
    } else {
        // Mode::Read: nothing to add
    }

    mFd = open(path.CStr(), flags, perm);
    if (mFd < 0) {
        return FileErrnoToError(errno);
    }

    return ErrorEnum::eNone;
}

Error File::Close()
{
    if (mFd >= 0) {
        if (close(mFd) < 0) {
            return Error(errno, "file close failed");
        }

        mFd = -1;
    }

    return ErrorEnum::eNone;
}

Error File::ReadBlock(Array<uint8_t>& buffer) const
{
    if (mFd < 0) {
        return ErrorEnum::eWrongState;
    }

    auto blockSize = buffer.MaxSize();
    (void)buffer.Resize(blockSize);

    bool   eof       = false;
    size_t totalRead = 0;

    while (totalRead < blockSize) {
        ssize_t result = read(mFd, buffer.Get() + totalRead, blockSize - totalRead);
        if (result < 0) {
            return FileErrnoToError(errno);
        } else if (result == 0) {
            eof = true;
            break; // EOF
        } else {
            // normal read, handled below
        }

        totalRead += result;
    }

    (void)buffer.Resize(totalRead);

    return eof ? ErrorEnum::eEOF : ErrorEnum::eNone;
}

Error File::WriteBlock(const Array<uint8_t>& buffer) const
{
    if (mFd < 0) {
        return ErrorEnum::eWrongState;
    }

    size_t blockSize    = buffer.Size();
    size_t totalWritten = 0;

    while (totalWritten < blockSize) {
        ssize_t result = write(mFd, buffer.Get() + totalWritten, // NOSONAR cppsecurity:S2083 - mislabeled, "buffer" is
                                                                 // data not a path
            blockSize - totalWritten);
        if (result < 0) {
            return Error(errno, "file write failed");
        }

        totalWritten += result;
    }

    return ErrorEnum::eNone;
}

Error BaseName(const String& path, String& base)
{
    if (auto err = base.Assign(path); !err.IsNone()) {
        return err;
    }

    if (base.IsEmpty()) {
        base = ".";

        return ErrorEnum::eNone;
    }

    (void)base.RightTrim("/");

    if (base.IsEmpty()) {
        base = "/";
        return ErrorEnum::eNone;
    }

    size_t lastSlashPos = base.Size();

    for (size_t i = base.Size(); i > 0; --i) {
        if (base[i - 1] == '/') {
            lastSlashPos = i - 1;

            break;
        }
    }

    if (lastSlashPos < base.Size()) {
        return base.Remove(base.Get(), base.Get() + lastSlashPos + 1);
    }

    return ErrorEnum::eNone;
}

Error ParentPath(const String& path, String& parent)
{
    if (auto err = parent.Assign(path); !err.IsNone()) {
        return err;
    }

    if (parent.IsEmpty()) {
        return ErrorEnum::eNone;
    }

    (void)parent.RightTrim("/");

    if (parent.IsEmpty()) {
        parent = "/";

        return ErrorEnum::eNone;
    }

    size_t lastSlash = parent.Size();

    for (size_t i = parent.Size(); i > 0; --i) {
        if (parent[i - 1] == '/') {
            lastSlash = i - 1;

            break;
        }
    }

    if (lastSlash == parent.Size()) {
        parent.Clear();

        return ErrorEnum::eNone;
    }

    if (lastSlash == 0) {
        return parent.Resize(1);
    }

    if (auto err = parent.Resize(lastSlash); !err.IsNone()) {
        return err;
    }

    (void)parent.RightTrim("/");

    if (parent.IsEmpty()) {
        parent = "/";
    }

    return ErrorEnum::eNone;
}

} // namespace aos::fs
