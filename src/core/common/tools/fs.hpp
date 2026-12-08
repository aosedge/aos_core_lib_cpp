/*
 * Copyright (C) 2023 Renesas Electronics Corporation.
 * Copyright (C) 2023 EPAM Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef AOS_CORE_COMMON_TOOLS_FS_HPP_
#define AOS_CORE_COMMON_TOOLS_FS_HPP_

#include <dirent.h>

#include <core/common/consts.hpp>
#include <core/common/crypto/itf/hash.hpp>
#include <core/common/types/common.hpp>

#include "config.hpp"
#include "memory.hpp"
#include "noncopyable.hpp"
#include "string.hpp"

namespace aos {

/**
 * Directory iterator max count.
 */
constexpr auto cDirIteratorMaxSize = AOS_CONFIG_FS_DIR_ITERATOR_MAX_COUNT;

namespace fs {
/**
 * File system platform interface.
 */
class FSPlatformItf {
public:
    /**
     * Destructor.
     */
    virtual ~FSPlatformItf() = default;

    /**
     * Gets mount point for the given directory.
     *
     * @param dir directory path.
     * @return RetWithError<StaticString<cFilePathLen>>.
     */
    virtual RetWithError<StaticString<cFilePathLen>> GetMountPoint(const String& dir) const = 0;

    /**
     * Gets total size of the file system.
     *
     * @param dir directory path.
     * @return RetWithError<size_t>.
     */
    virtual RetWithError<size_t> GetTotalSize(const String& dir) const = 0;

    /**
     * Gets directory size.
     *
     * @param dir directory path.
     * @return RetWithError<size_t>.
     */
    virtual RetWithError<size_t> GetDirSize(const String& dir) const = 0;

    /**
     * Gets available size.
     *
     * @param dir directory path.
     * @return RetWithError<size_t>.
     */
    virtual RetWithError<size_t> GetAvailableSize(const String& dir) const = 0;

    /**
     * Sets user quota for the given path.
     *
     * @param path path to set quota for.
     * @param uid user ID.
     * @param quota quota size in bytes.
     * @return Error.
     */
    virtual Error SetUserQuota(const String& path, uid_t uid, size_t quota) const = 0;

    /**
     * Changes the owner of a file or directory.
     *
     * @param path path to the file or directory.
     * @param uid new user ID.
     * @param gid new group ID.
     * @return Error.
     */
    virtual Error ChangeOwner(const String& path, uint32_t uid, uint32_t gid) const = 0;

    /**
     * Gets block device for the given path.
     *
     * @param path path to file or directory.
     * @return RetWithError<StaticString<cDeviceNameLen>>.
     */
    virtual RetWithError<StaticString<cDeviceNameLen>> GetBlockDevice(const String& path) const = 0;

    /**
     * Flushes pending changes to the storage.
     *
     * @param path path to file or directory.
     * @param syncFS if true (default), flushes the whole file system containing the path, otherwise flushes the file
     * only.
     * @return Error.
     */
    virtual Error Sync(const String& path, bool syncFS = true) const = 0;
};

/**
 * FS event type.
 */
class FSEventType {
public:
    enum class Enum {
        eAccess,
        eModify,
        eClose,
        eCreate,
        eDelete,
    };

    static Array<const char* const> GetStrings()
    {
        static const char* const sStrings[] = {
            "access",
            "modify",
            "close",
            "create",
            "delete",
        };

        return Array<const char* const>(sStrings, ArraySize(sStrings));
    };
};

using FSEventEnum = FSEventType::Enum;
using FSEvent     = EnumStringer<FSEventType>;

/**
 * Interface to receive file system events.
 */
class FSEventSubscriberItf {
public:
    /**
     * Destructor.
     */
    virtual ~FSEventSubscriberItf() = default;

    /**
     * Called when file system event occurs for a specified path.
     *
     * @param path path to the file or directory that triggered the event.
     * @param events array of events that occurred.
     */
    virtual void OnFSEvent(const String& path, const Array<FSEvent>& events) = 0;
};

/**
 * Interface to watch file system events.
 */
class FSWatcherItf {
public:
    /**
     * Destructor.
     */
    virtual ~FSWatcherItf() = default;

    /**
     * Subscribes subscriber on fs events for the specified path.
     *
     * @param path path to watch.
     * @param subscriber subscriber object.
     * @return Error.
     */
    virtual Error Subscribe(const String& path, FSEventSubscriberItf& subscriber) = 0;

    /**
     * Unsubscribes subscriber.
     *
     * @param path path to unsubscribe from.
     * @param subscriber subscriber to unsubscribe.
     * @return Error.
     */
    virtual Error Unsubscribe(const String& path, FSEventSubscriberItf& subscriber) = 0;
};

/**
 * Directory iterator.
 * The iteration order is unspecified, except that each directory entry is visited only once.
 */
class DirIterator : public NonCopyable {
public:
    /**
     * Directory entry.
     */
    struct Entry {
        StaticString<cFilePathLen> mPath;
        bool                       mIsDir = false;
    };

    /**
     * Constructor.
     *
     * @param path directory path.
     */
    explicit DirIterator(const String& path);

    /**
     * Move constructor.
     *
     * @param other iterator to move from.
     */
    DirIterator(DirIterator&& other) noexcept;

    /**
     * Move assignment.
     *
     * @param other iterator to move from.
     * @return DirIterator&.
     */
    DirIterator& operator=(DirIterator&& other) noexcept;

    /**
     * Destructor.
     */
    ~DirIterator();

    /**
     * Moves to the next entry. The special pathnames dot and dot-dot are skipped.
     *
     * @return bool.
     */
    bool Next();

    /**
     * Returns root path.
     *
     * @return String.
     */
    String GetRootPath() const { return mRoot; } // NOSONAR cpp:S5912 - String serves as a view over StaticString

    /**
     * Returns current entry reference.
     *
     * @return const Dir&.
     */
    const Entry& operator*() const { return mEntry; }

    /**
     * Returns current entry pointer.
     *
     * @return const DirEntry*.
     */
    const Entry* operator->() const { return &mEntry; }

private:
    DIR*                       mDir = nullptr;
    Entry                      mEntry;
    StaticString<cFilePathLen> mRoot;
};

/**
 * File info.
 */
struct FileInfo {
    /**
     * Constructor.
     */
    FileInfo() = default;

    StaticArray<uint8_t, Max(crypto::cSHA256Size, crypto::cSHA384Size, crypto::cSHA512Size)> mCheckSum;
    size_t                                                                                   mSize {};
};

/**
 * File info provider.
 */
class FileInfoProviderItf {
public:
    /**
     * Destructor.
     */
    virtual ~FileInfoProviderItf() = default;

    /**
     * Gets file info.
     *
     * @param path file path.
     * @param[out] info file info.
     * @return Error.
     */
    virtual Error GetFileInfo(
        const String& path, FileInfo& info, const crypto::Hash& hashAlg = crypto::HashEnum::eSHA256)
        = 0;
};

/**
 * File info provider implementation.
 */
class FileInfoProvider : public FileInfoProviderItf {
public:
    /**
     * Initializes file info provider.
     *
     * @param allocator allocator to use for temporary objects.
     * @param hashProvider hash provider.
     * @return Error.
     */
    Error Init(AllocatorItf& allocator, crypto::HasherItf& hashProvider);

    /**
     * Gets file info.
     *
     * @param path file path.
     * @param[out] info file info.
     * @return Error.
     */
    Error GetFileInfo(
        const String& path, FileInfo& info, const crypto::Hash& hashAlg = crypto::HashEnum::eSHA256) override;

private:
    AllocatorItf*      mAllocator {};
    crypto::HasherItf* mHashProvider {};
};

using DirIteratorArray = StaticArray<DirIterator, cDirIteratorMaxSize>;

/**
 * Appends path to string.
 */
template <typename... Args>
String& AppendPath(String& path, const Args&... args)
{
    auto AppendPathEntry = [](String& path, const String& item) -> String& {
        if (path.IsEmpty() || *(path.end() - 1) == '/') {
            (void)path.Append(item);
        } else {
            (void)path.Append("/").Append(item);
        }

        return path;
    };

    (void)(AppendPathEntry(path, args), ...);

    return path;
}

/**
 * Joins path items.
 */
template <typename... Args>
StaticString<cFilePathLen> JoinPath(const Args&... args)
{
    StaticString<cFilePathLen> path;

    (void)AppendPath(path, args...);

    return path;
}

/**
 * Returns directory part of path.
 *
 * @param path path for find directory.
 * @return StaticString<cFilePathLen>.
 */
StaticString<cFilePathLen> Dir(const String& path);

/**
 * Checks if directory exists.
 *
 * @param path directory path.
 * @return Error
 */
RetWithError<bool> DirExist(const String& path);

/**
 * Checks if file exists.
 *
 * @param path file path.
 * @return Error
 */
RetWithError<bool> FileExist(const String& path);

/**
 * Creates one directory.
 *
 * @param path directory path.
 * @param parents indicates if parent dirs should be created.
 * @return Error
 */

Error MakeDir(const String& path);

/**
 * Creates directory including parents.
 *
 * @param path directory path.
 * @param parents indicates if parent dirs should be created.
 * @return Error
 */

Error MakeDirAll(const String& path);

/**
 * Clears directory.
 *
 * @param path directory path.
 * @return Error.
 */
Error ClearDir(const String& path);

/**
 * Removes file or directory which must be empty.
 *
 * @param path path to file or directory
 * @return Error
 */
Error Remove(const String& path);

/**
 * Removes file or directory.
 *
 * @param path path to file or directory
 * @return Error
 */
Error RemoveAll(const String& path);

/**
 * Renames file or directory.
 *
 * @param oldPath old path.
 * @param newPath new path.
 * @return Error.
 */
Error Rename(const String& oldPath, const String& newPath);

/**
 * Copies a file, including between different file systems. Removes an incomplete destination on failure.
 * Source and destination must refer to different files. The destination is overwritten with mode 0644 for new files.
 *
 * @param allocator allocator for the copy buffer.
 * @param srcPath source file path.
 * @param dstPath destination file path.
 * @return Error.
 */
Error CopyFile(AllocatorItf& allocator, const String& srcPath, const String& dstPath);

/**
 * Converts errno of a file operation to error.
 *
 * EIO and EBADMSG are returned as ErrorEnum::eIntegrity, ENOENT as ErrorEnum::eNotFound, any other errno as is. The
 * errno is kept as the error code.
 *
 * @param code errno.
 * @param msg error message.
 * @return Error.
 */
Error FileErrnoToError(int32_t code, const char* msg = nullptr);

/**
 * Reads content of the file named by fileName into the buffer.
 *
 * Open and read errors are returned as follows: EIO and EBADMSG as ErrorEnum::eIntegrity, ENOENT as
 * ErrorEnum::eNotFound, any other errno as is. The errno is kept as the error code.
 *
 * @param fileName file name.
 * @param[out] buff destination buffer.
 * @return Error.
 */
Error ReadFile(const String& fileName, Array<uint8_t>& buff);

/**
 * Reads content of the file named by fileName into the given string.
 *
 * Open and read errors are returned as follows: EIO and EBADMSG as ErrorEnum::eIntegrity, ENOENT as
 * ErrorEnum::eNotFound, any other errno as is. The errno is kept as the error code.
 *
 * @param fileName file name.
 * @param[out] text result string.
 * @return Error.
 */
Error ReadFileToString(const String& fileName, String& text);

/**
 * Reads line from file.
 *
 * @param fd file descriptor.
 * @param pos position in the file.
 * @param line line to read.
 * @param delimiter line delimiter.
 * @return Error.
 */
Error ReadLine(int32_t fd, size_t pos, String& line, const String& delimiter = "\n\0");

/**
 * Overwrites file with a specified data.
 *
 * @param fileName file name.
 * @param data input data.
 * @param perm permissions.
 * @return Error.
 */
Error WriteFile(const String& fileName, const Array<uint8_t>& data, uint32_t perm);

/**
 * Overwrites file with a specified text.
 *
 * @param fileName file name.
 * @param text input text.
 * @param perm permissions.
 * @return Error.
 */
Error WriteStringToFile(const String& fileName, const String& text, uint32_t perm);

/**
 * Calculates size of the file or directory.
 *
 * @param allocator allocator to use for temporary objects.
 * @param path file or directory path.
 * @return RetWithError<size_t>: eNotFound if the path doesn't exist, eIntegrity on EIO or EBADMSG, otherwise
 *         errno as is. The errno is kept as the error code.
 */
RetWithError<size_t> CalculateSize(AllocatorItf& allocator, const String& path);

/**
 * Returns file modification time.
 *
 * @param path file path.
 * @return RetWithError<Time>.
 */
RetWithError<Time> GetFileMTime(const String& path);

/**
 * Sets file modification time.
 *
 * @param path file path.
 * @param time modification time.
 * @return Error.
 */
Error SetFileMTime(const String& path, const Time& time);

/**
 * File class.
 */
class File : private NonCopyable {
public:
    /**
     * File open mode.
     *
     * Read     - opens an existing file for reading.
     * Write    - creates the file or truncates an existing one.
     * WriteNew - creates a new file, fails if the path already exists. The last path component is never followed if
     *            it is a symlink. Parent directories are resolved as usual, so they must be trusted.
     */
    enum class Mode { Read, Write, WriteNew };

    /**
     * Destructor.
     */
    ~File();

    /**
     * Opens a file in the specified mode.
     *
     * @param path path to the file.
     * @param mode open mode.
     * @param perm permissions of a created file (before the process umask is applied).
     * @return Error: EIO and EBADMSG as ErrorEnum::eIntegrity, ENOENT as ErrorEnum::eNotFound, any other errno as is.
     * The errno is kept as the error code.
     */
    Error Open(const String& path, Mode mode, uint32_t perm = 0644);

    /**
     * Closes the file if open.
     *
     * @return Error.
     */
    Error Close();

    /**
     * Reads a block from the file.
     *
     * @param[out] buffer destination buffer.
     * @return Error: eEOF at the end of the file, EIO and EBADMSG as ErrorEnum::eIntegrity, any other errno as is.
     * The errno is kept as the error code.
     */
    Error ReadBlock(Array<uint8_t>& buffer) const;

    /**
     * Writes a block to the file.
     *
     * @param[out] buffer source buffer.
     * @return Error.
     */
    Error WriteBlock(const Array<uint8_t>& buffer) const;

private:
    int32_t mFd = -1;
};

/**
 * Returns base name of the path.
 *
 * @param path path.
 * @param[out] base base name.
 * @return Error.
 */
Error BaseName(const String& path, String& base);

/**
 * Returns parent path of the given path.
 *
 * @param path path.
 * @param[out] parent parent path.
 * @return Error.
 */
Error ParentPath(const String& path, String& parent);

} // namespace fs
} // namespace aos

#endif
