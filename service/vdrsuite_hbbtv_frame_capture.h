#pragma once

#include "vdrsuite_hbbtv_presentation_service.h"
#include "../qoi.h"

#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <memory>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

// The Thrift structs are supplied by the caller; keep capture independent of
// VDR's native OSD so the real transport logic can be exercised headlessly.
namespace VdrSuiteHbbtvFrameCapture {

inline bool ValidPlane(int width, int height) {
    return width > 0 && width <= 3840 && height > 0 && height <= 2160;
}

template<class Rect>
bool ValidRect(int width, int height, const Rect& r) {
    return ValidPlane(width, height) && r.x >= 0 && r.y >= 0 &&
        r.width > 0 && r.height > 0 &&
        r.width <= width && r.height <= height &&
        r.x <= width - r.width && r.y <= height - r.height;
}

template<class Frame>
bool CaptureFrame(const Frame& frame) {
    if (!ValidPlane(frame.render_width, frame.render_height)) return false;
    std::vector<std::unique_ptr<void, decltype(&std::free)>> decoded;
    std::vector<VdrSuiteHbbtvBgraRegion> regions;
    decoded.reserve(frame.rects.size());
    regions.reserve(frame.rects.size());
    for (const auto& r : frame.rects) {
        if (!ValidRect(frame.render_width, frame.render_height, r)) return false;
        const size_t bytes = static_cast<size_t>(r.width) * r.height * 4;
        const std::uint8_t* pixels = reinterpret_cast<const std::uint8_t*>(r.data.data());
        if (frame.qoi) {
            // Check encoded geometry before qoi_decode allocates its output.
            if (r.data.size() < 22 || r.data.size() > bytes / 4 * 5 + 22)
                return false;
            const auto dimension = [&](size_t offset) {
                std::uint32_t value = 0;
                for (size_t i = offset; i < offset + 4; ++i)
                    value = (value << 8) | static_cast<unsigned char>(r.data[i]);
                return value;
            };
            if (dimension(4) != static_cast<unsigned>(r.width) ||
                dimension(8) != static_cast<unsigned>(r.height))
                return false;
            qoi_desc desc{};
            decoded.emplace_back(qoi_decode(r.data.data(),
                static_cast<int>(r.data.size()), &desc, 4), &std::free);
            if (!decoded.back()) return false;
            pixels = static_cast<const std::uint8_t*>(decoded.back().get());
        } else if (r.data.size() != bytes) {
            return false;
        }
        regions.push_back({pixels, r.x, r.y, r.width, r.height});
    }
    return VdrSuiteHbbtvPresentationStore::ApplyBgraRegions(
        frame.render_width, frame.render_height, regions);
}

// Read only dirty rows from the existing browser-owned shm file. Unlike mmap,
// pread returns a short read if a concurrent browser restart truncates the file.
inline bool ReadExact(int fd, std::uint8_t* dest, size_t length, off_t offset) {
    while (length) {
        const auto n = pread(fd, dest, length, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        dest += n;
        offset += n;
        length -= static_cast<size_t>(n);
    }
    return true;
}

template<class Frame>
bool CaptureShmFrame(const Frame& frame) {
    if (!ValidPlane(frame.render_width, frame.render_height) ||
        frame.name.empty() || frame.name[0] == '.' ||
        frame.name.find('/') != std::string::npos ||
        frame.name.find('\0') != std::string::npos)
        return false;
    struct Descriptor {
        int fd;
        ~Descriptor() { if (fd >= 0) close(fd); }
    } file{open(("/dev/shm/" + frame.name).c_str(),
        O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
    if (file.fd < 0) return false;
    struct stat st{};
    const auto stride = static_cast<size_t>(frame.render_width) * 4;
    if (fstat(file.fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < static_cast<off_t>(stride * frame.render_height))
        return false;

    std::vector<std::vector<std::uint8_t>> copied;
    std::vector<VdrSuiteHbbtvBgraRegion> regions;
    copied.reserve(frame.rects.size());
    regions.reserve(frame.rects.size());
    for (const auto& r : frame.rects) {
        if (!ValidRect(frame.render_width, frame.render_height, r)) return false;
        const auto rowBytes = static_cast<size_t>(r.width) * 4;
        copied.emplace_back(rowBytes * r.height);
        auto& data = copied.back();
        for (int y = 0; y < r.height; ++y) {
            const auto offset = static_cast<off_t>(
                static_cast<size_t>(r.y + y) * stride + static_cast<size_t>(r.x) * 4);
            if (!ReadExact(file.fd, data.data() + y * rowBytes, rowBytes, offset))
                return false;
        }
        regions.push_back({data.data(), r.x, r.y, r.width, r.height});
    }
    return VdrSuiteHbbtvPresentationStore::ApplyBgraRegions(
        frame.render_width, frame.render_height, regions);
}
} // namespace VdrSuiteHbbtvFrameCapture
