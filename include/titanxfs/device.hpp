#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <string>
#include <vector>
#include <span>
#include <memory>
#include <mutex>
#include <algorithm>
#include <limits>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/types.h>
#endif

namespace titanxfs {

// ============================================================================
// Abstract Block Device Interface (Direct On-Disk Storage Abstraction)
// ============================================================================
class IBlockDevice {
public:
    virtual ~IBlockDevice() = default;

    [[nodiscard]] virtual uint64_t getBlockSize() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getTotalBlocks() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getTotalBytes() const noexcept {
        return getTotalBlocks() * getBlockSize();
    }
    [[nodiscard]] virtual bool isOnline() const noexcept = 0;
    virtual void setOnline(bool online) noexcept = 0;
    [[nodiscard]] virtual bool isReadOnly() const noexcept { return false; }
    [[nodiscard]] virtual const std::string& getDeviceName() const noexcept = 0;

    virtual bool readBlock(uint64_t lba, std::span<uint8_t> dst) = 0;
    virtual bool writeBlock(uint64_t lba, std::span<const uint8_t> src) = 0;

    // Arbitrary byte-offset I/O (default implemented via readBlock/writeBlock bounce)
    virtual bool readBytes(uint64_t offset, size_t size, void* outBuf) {
        if (size == 0) return true;
        if (!outBuf || !isOnline()) return false;
        const uint64_t bs = getBlockSize();
        const uint64_t totalBytes = getTotalBytes();
        if (bs == 0 || offset > totalBytes || size > totalBytes - offset) return false;

        auto* dst = static_cast<uint8_t*>(outBuf);
        std::vector<uint8_t> blk(static_cast<size_t>(bs), 0);
        size_t done = 0;
        while (done < size) {
            const uint64_t cur = offset + done;
            const uint64_t lba = cur / bs;
            const size_t inBlk = static_cast<size_t>(cur % bs);
            const size_t chunk = std::min<size_t>(size - done, static_cast<size_t>(bs) - inBlk);
            if (!readBlock(lba, blk)) return false;
            std::memcpy(dst + done, blk.data() + inBlk, chunk);
            done += chunk;
        }
        return true;
    }

    virtual bool writeBytes(uint64_t offset, size_t size, const void* inBuf) {
        if (size == 0) return true;
        if (!inBuf || !isOnline() || isReadOnly()) return false;
        const uint64_t bs = getBlockSize();
        const uint64_t totalBytes = getTotalBytes();
        if (bs == 0 || offset > totalBytes || size > totalBytes - offset) return false;

        const auto* src = static_cast<const uint8_t*>(inBuf);
        std::vector<uint8_t> blk(static_cast<size_t>(bs), 0);
        size_t done = 0;
        while (done < size) {
            const uint64_t cur = offset + done;
            const uint64_t lba = cur / bs;
            const size_t inBlk = static_cast<size_t>(cur % bs);
            const size_t chunk = std::min<size_t>(size - done, static_cast<size_t>(bs) - inBlk);
            if (inBlk != 0 || chunk != static_cast<size_t>(bs)) {
                if (!readBlock(lba, blk)) return false;
            }
            std::memcpy(blk.data() + inBlk, src + done, chunk);
            if (!writeBlock(lba, blk)) return false;
            done += chunk;
        }
        return true;
    }

    virtual bool flush() = 0;
};

// ============================================================================
// In-Memory Block Device (Deterministic RAM Disk for Unit & Bit-Rot Testing)
// ============================================================================
class MemoryBlockDevice : public IBlockDevice {
public:
    MemoryBlockDevice(std::string name, uint64_t totalBlocks, uint64_t blockSize = 4096)
        : name_(std::move(name)), totalBlocks_(totalBlocks), blockSize_(blockSize ? blockSize : 4096) {
        if (blockSize_ > 0 && totalBlocks_ <= ((std::numeric_limits<size_t>::max)() / blockSize_)) {
            storage_.resize(static_cast<size_t>(totalBlocks_ * blockSize_), 0);
        } else {
            totalBlocks_ = 0;
            isOnline_ = false;
        }
    }

    [[nodiscard]] uint64_t getBlockSize() const noexcept override { return blockSize_; }
    [[nodiscard]] uint64_t getTotalBlocks() const noexcept override { return totalBlocks_; }
    [[nodiscard]] uint64_t getTotalBytes() const noexcept override { return static_cast<uint64_t>(storage_.size()); }
    [[nodiscard]] bool isOnline() const noexcept override { return isOnline_; }
    void setOnline(bool online) noexcept override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        isOnline_ = online;
    }
    [[nodiscard]] bool isReadOnly() const noexcept override { return readOnly_; }
    void setReadOnly(bool ro) noexcept {
        std::lock_guard<std::mutex> lock(ioMutex_);
        readOnly_ = ro;
    }
    [[nodiscard]] const std::string& getDeviceName() const noexcept override { return name_; }

    bool readBlock(uint64_t lba, std::span<uint8_t> dst) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_ || blockSize_ == 0 || lba >= totalBlocks_ || dst.size() < blockSize_) {
            return false;
        }
        std::memcpy(dst.data(), storage_.data() + static_cast<size_t>(lba * blockSize_), static_cast<size_t>(blockSize_));
        return true;
    }

    bool writeBlock(uint64_t lba, std::span<const uint8_t> src) override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_ || readOnly_ || blockSize_ == 0 || lba >= totalBlocks_ || src.size() < blockSize_) {
            return false;
        }
        std::memcpy(storage_.data() + static_cast<size_t>(lba * blockSize_), src.data(), static_cast<size_t>(blockSize_));
        return true;
    }

    bool readBytes(uint64_t offset, size_t size, void* outBuf) override {
        if (size == 0) return true;
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_ || !outBuf) return false;
        if (offset > storage_.size() || size > storage_.size() - static_cast<size_t>(offset)) {
            return false;
        }
        std::memcpy(outBuf, storage_.data() + static_cast<size_t>(offset), size);
        return true;
    }

    bool writeBytes(uint64_t offset, size_t size, const void* inBuf) override {
        if (size == 0) return true;
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_ || readOnly_ || !inBuf) return false;
        if (offset > storage_.size() || size > storage_.size() - static_cast<size_t>(offset)) {
            return false;
        }
        std::memcpy(storage_.data() + static_cast<size_t>(offset), inBuf, size);
        return true;
    }

    bool flush() override { return isOnline_; }

    // Direct raw storage access for bit-rot injection & forensic verification
    std::vector<uint8_t>& getRawStorage() noexcept { return storage_; }
    const std::vector<uint8_t>& getRawStorage() const noexcept { return storage_; }

private:
    mutable std::mutex ioMutex_;
    std::string name_;
    uint64_t totalBlocks_{0};
    uint64_t blockSize_{4096};
    bool isOnline_{true};
    bool readOnly_{false};
    std::vector<uint8_t> storage_;
};

// ============================================================================
// Win32 / POSIX File & Raw Physical Drive Block Device
// ============================================================================
class FileBlockDevice : public IBlockDevice {
public:
    // Opens an existing file/raw device, or creates/sizes a new image file if defaultSize > 0 and !readOnly.
    FileBlockDevice(std::string name, std::string filePath, uint64_t blockSize = 4096,
                    uint64_t defaultSize = 0, bool readOnly = false, bool truncateExisting = false)
        : name_(std::move(name)),
          filePath_(std::move(filePath)),
          blockSize_(blockSize ? blockSize : 4096),
          readOnly_(readOnly),
          ioMutex_(std::make_unique<std::mutex>()) {
        openFile(defaultSize, truncateExisting);
    }

    ~FileBlockDevice() override {
        closeFile();
    }

    FileBlockDevice(const FileBlockDevice&) = delete;
    FileBlockDevice& operator=(const FileBlockDevice&) = delete;

    FileBlockDevice(FileBlockDevice&& other) noexcept
        : ioMutex_(std::make_unique<std::mutex>()) {
        *this = std::move(other);
    }

    FileBlockDevice& operator=(FileBlockDevice&& other) noexcept {
        if (this != &other) {
            closeFile();
            name_ = std::move(other.name_);
            filePath_ = std::move(other.filePath_);
            blockSize_ = other.blockSize_;
            totalBlocks_ = other.totalBlocks_;
            totalBytes_ = other.totalBytes_;
            ioSectorSize_ = other.ioSectorSize_;
            isOnline_ = other.isOnline_;
            readOnly_ = other.readOnly_;
            isRawDevice_ = other.isRawDevice_;
            if (!ioMutex_) ioMutex_ = std::make_unique<std::mutex>();
#ifdef _WIN32
            handle_ = other.handle_;
            other.handle_ = INVALID_HANDLE_VALUE;
#else
            fd_ = other.fd_;
            other.fd_ = -1;
#endif
        }
        return *this;
    }

    [[nodiscard]] uint64_t getBlockSize() const noexcept override { return blockSize_; }
    [[nodiscard]] uint64_t getTotalBlocks() const noexcept override { return totalBlocks_; }
    [[nodiscard]] uint64_t getTotalBytes() const noexcept override { return totalBytes_; }
    [[nodiscard]] bool isOnline() const noexcept override { return isOnline_; }
    void setOnline(bool online) noexcept override {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        isOnline_ = online;
    }
    [[nodiscard]] bool isReadOnly() const noexcept override { return readOnly_; }
    [[nodiscard]] const std::string& getDeviceName() const noexcept override { return name_; }
    [[nodiscard]] const std::string& getFilePath() const noexcept { return filePath_; }

    bool readBlock(uint64_t lba, std::span<uint8_t> dst) override {
        if (blockSize_ == 0 || lba >= totalBlocks_ || dst.size() < blockSize_) return false;
        if (lba > (std::numeric_limits<uint64_t>::max)() / blockSize_) return false;
        return readBytes(lba * blockSize_, static_cast<size_t>(blockSize_), dst.data());
    }

    bool writeBlock(uint64_t lba, std::span<const uint8_t> src) override {
        if (blockSize_ == 0 || lba >= totalBlocks_ || src.size() < blockSize_) return false;
        if (lba > (std::numeric_limits<uint64_t>::max)() / blockSize_) return false;
        return writeBytes(lba * blockSize_, static_cast<size_t>(blockSize_), src.data());
    }

    bool readBytes(uint64_t offset, size_t size, void* outBuf) override {
        if (size == 0) return true;
        std::lock_guard<std::mutex> lock(*ioMutex_);
        if (!isOnline_ || !outBuf) return false;
        if (offset > (std::numeric_limits<uint64_t>::max)() - size) return false;
        if (totalBytes_ > 0 && (offset > totalBytes_ || size > totalBytes_ - offset)) return false;

#ifdef _WIN32
        if (handle_ == INVALID_HANDLE_VALUE) return false;
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        const bool unaligned = ((offset % sec) != 0) || ((size % sec) != 0);
        if (isRawDevice_ && unaligned) {
            return readBytesSectorAlignedLocked(offset, size, outBuf);
        }
        if (readFileOverlappedExactLocked(offset, size, outBuf)) {
            return true;
        }
        if (unaligned && GetLastError() == ERROR_INVALID_PARAMETER) {
            isRawDevice_ = true;
            return readBytesSectorAlignedLocked(offset, size, outBuf);
        }
        return false;
#else
        if (fd_ < 0) return false;
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t totalRead = 0;
        while (totalRead < size) {
            const ssize_t n = ::pread(fd_, dst + totalRead, size - totalRead,
                                      static_cast<off_t>(offset + totalRead));
            if (n <= 0) return false;
            totalRead += static_cast<size_t>(n);
        }
        return true;
#endif
    }

    bool writeBytes(uint64_t offset, size_t size, const void* inBuf) override {
        if (size == 0) return true;
        std::lock_guard<std::mutex> lock(*ioMutex_);
        if (!isOnline_ || readOnly_ || !inBuf) return false;
        if (offset > (std::numeric_limits<uint64_t>::max)() - size) return false;
        if (totalBytes_ > 0 && (offset > totalBytes_ || size > totalBytes_ - offset)) return false;

#ifdef _WIN32
        if (handle_ == INVALID_HANDLE_VALUE) return false;
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        const bool unaligned = ((offset % sec) != 0) || ((size % sec) != 0);
        if (isRawDevice_ && unaligned) {
            return writeBytesSectorAlignedLocked(offset, size, inBuf);
        }
        if (writeFileOverlappedExactLocked(offset, size, inBuf)) {
            return true;
        }
        if (unaligned && GetLastError() == ERROR_INVALID_PARAMETER) {
            isRawDevice_ = true;
            return writeBytesSectorAlignedLocked(offset, size, inBuf);
        }
        return false;
#else
        if (fd_ < 0) return false;
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t totalWritten = 0;
        while (totalWritten < size) {
            const ssize_t n = ::pwrite(fd_, src + totalWritten, size - totalWritten,
                                       static_cast<off_t>(offset + totalWritten));
            if (n <= 0) return false;
            totalWritten += static_cast<size_t>(n);
        }
        return true;
#endif
    }

    bool flush() override {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        if (!isOnline_) return false;
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE && !readOnly_) {
            return FlushFileBuffers(handle_) != FALSE;
        }
        return true;
#else
        if (fd_ >= 0 && !readOnly_) {
            return ::fdatasync(fd_) == 0;
        }
        return true;
#endif
    }

    void close() {
        closeFile();
    }

private:
#ifdef _WIN32
    bool readFileOverlappedExactLocked(uint64_t offset, size_t size, void* outBuf) {
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t totalRead = 0;
        while (totalRead < size) {
            const uint64_t curOff = offset + totalRead;
            const DWORD toRead = static_cast<DWORD>(std::min<size_t>(size - totalRead, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD bytesRead = 0;
            if (!ReadFile(handle_, dst + totalRead, toRead, &bytesRead, &ov) || bytesRead == 0) {
                return false;
            }
            totalRead += bytesRead;
        }
        return true;
    }

    bool writeFileOverlappedExactLocked(uint64_t offset, size_t size, const void* inBuf) {
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t totalWritten = 0;
        while (totalWritten < size) {
            const uint64_t curOff = offset + totalWritten;
            const DWORD toWrite = static_cast<DWORD>(std::min<size_t>(size - totalWritten, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD written = 0;
            if (!WriteFile(handle_, src + totalWritten, toWrite, &written, &ov) || written == 0) {
                return false;
            }
            totalWritten += written;
        }
        return true;
    }

    bool readBytesSectorAlignedLocked(uint64_t offset, size_t size, void* outBuf) {
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t done = 0;
        constexpr size_t MAX_BOUNCE = 1024 * 1024;
        std::vector<uint8_t> bounce;

        while (done < size) {
            const uint64_t curOff = offset + done;
            const uint64_t alignedStart = (curOff / sec) * sec;
            const size_t headPad = static_cast<size_t>(curOff - alignedStart);
            const size_t maxPayload = (MAX_BOUNCE > headPad) ? (MAX_BOUNCE - headPad) : static_cast<size_t>(sec);
            const size_t step = std::min<size_t>(size - done, maxPayload);
            const uint64_t alignedLen = ((headPad + step + sec - 1) / sec) * sec;

            if (bounce.size() < alignedLen) bounce.resize(static_cast<size_t>(alignedLen));
            if (!readFileOverlappedExactLocked(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            std::memcpy(dst + done, bounce.data() + headPad, step);
            done += step;
        }
        return true;
    }

    bool writeBytesSectorAlignedLocked(uint64_t offset, size_t size, const void* inBuf) {
        const uint64_t sec = ioSectorSize_ ? ioSectorSize_ : 512U;
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t done = 0;
        constexpr size_t MAX_BOUNCE = 1024 * 1024;
        std::vector<uint8_t> bounce;

        while (done < size) {
            const uint64_t curOff = offset + done;
            const uint64_t alignedStart = (curOff / sec) * sec;
            const size_t headPad = static_cast<size_t>(curOff - alignedStart);
            const size_t maxPayload = (MAX_BOUNCE > headPad) ? (MAX_BOUNCE - headPad) : static_cast<size_t>(sec);
            const size_t step = std::min<size_t>(size - done, maxPayload);
            const uint64_t alignedLen = ((headPad + step + sec - 1) / sec) * sec;

            if (bounce.size() < alignedLen) bounce.resize(static_cast<size_t>(alignedLen));
            if (!readFileOverlappedExactLocked(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            std::memcpy(bounce.data() + headPad, src + done, step);
            if (!writeFileOverlappedExactLocked(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            done += step;
        }
        return true;
    }
#endif

    void openFile(uint64_t defaultSize, bool truncateExisting) {
        std::lock_guard<std::mutex> lock(*ioMutex_);
        isOnline_ = false;
        totalBlocks_ = 0;
        totalBytes_ = 0;
        ioSectorSize_ = 512;

#ifdef _WIN32
        isRawDevice_ = (filePath_.rfind("\\\\.\\", 0) == 0 || filePath_.rfind("\\\\?\\", 0) == 0);
        DWORD access = GENERIC_READ | (readOnly_ ? 0U : GENERIC_WRITE);
        DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE;
        DWORD creation = OPEN_EXISTING;
        if (!readOnly_ && !isRawDevice_) {
            if (truncateExisting) {
                creation = CREATE_ALWAYS;
            } else if (defaultSize > 0) {
                creation = OPEN_ALWAYS;
            }
        }

        handle_ = CreateFileA(
            filePath_.c_str(),
            access,
            share,
            nullptr,
            creation,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
            nullptr
        );
        if (handle_ == INVALID_HANDLE_VALUE) {
            return;
        }

        LARGE_INTEGER liSize{};
        bool gotSize = (GetFileSizeEx(handle_, &liSize) != FALSE);
        if (gotSize && liSize.QuadPart > 0) {
            totalBytes_ = static_cast<uint64_t>(liSize.QuadPart);
        } else {
            GET_LENGTH_INFORMATION lenInfo{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(handle_, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                                &lenInfo, sizeof(lenInfo), &bytesReturned, nullptr) &&
                lenInfo.Length.QuadPart > 0) {
                totalBytes_ = static_cast<uint64_t>(lenInfo.Length.QuadPart);
            } else if (!readOnly_ && !isRawDevice_ && defaultSize > 0 &&
                       defaultSize <= static_cast<uint64_t>((std::numeric_limits<int64_t>::max)())) {
                LARGE_INTEGER targetSize{};
                targetSize.QuadPart = static_cast<LONGLONG>(defaultSize);
                if (SetFilePointerEx(handle_, targetSize, nullptr, FILE_BEGIN) && SetEndOfFile(handle_)) {
                    totalBytes_ = defaultSize;
                }
            }
        }

        if (!gotSize || isRawDevice_) {
            isRawDevice_ = true;
            DISK_GEOMETRY geom{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(handle_, IOCTL_DISK_GET_DRIVE_GEOMETRY, nullptr, 0,
                                &geom, sizeof(geom), &bytesReturned, nullptr)) {
                uint32_t bps = geom.BytesPerSector;
                if (bps >= 512 && bps <= 65536 && (bps & (bps - 1)) == 0) {
                    ioSectorSize_ = bps;
                }
            }
        }
#else
        int flags = readOnly_ ? O_RDONLY : O_RDWR;
        if (!readOnly_) {
            if (truncateExisting) {
                flags |= O_CREAT | O_TRUNC;
            } else if (defaultSize > 0) {
                flags |= O_CREAT;
            }
        }
        fd_ = ::open(filePath_.c_str(), flags, 0644);
        if (fd_ < 0) {
            return;
        }
        struct stat st{};
        if (::fstat(fd_, &st) == 0 && st.st_size > 0) {
            totalBytes_ = static_cast<uint64_t>(st.st_size);
        } else if (!readOnly_ && defaultSize > 0) {
            if (::ftruncate(fd_, static_cast<off_t>(defaultSize)) == 0) {
                totalBytes_ = defaultSize;
            }
        }
#endif
        totalBlocks_ = (blockSize_ > 0) ? (totalBytes_ / blockSize_) : 0;
        isOnline_ = (totalBytes_ > 0);
    }

    void closeFile() {
        if (!ioMutex_) return;
        std::lock_guard<std::mutex> lock(*ioMutex_);
        isOnline_ = false;
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
    }

    std::string name_;
    std::string filePath_;
    uint64_t blockSize_{4096};
    uint64_t totalBlocks_{0};
    uint64_t totalBytes_{0};
    uint32_t ioSectorSize_{512};
    bool isOnline_{false};
    bool readOnly_{false};
    bool isRawDevice_{false};
    std::unique_ptr<std::mutex> ioMutex_;
#ifdef _WIN32
    HANDLE handle_{INVALID_HANDLE_VALUE};
#else
    int fd_{-1};
#endif
};

} // namespace titanxfs
